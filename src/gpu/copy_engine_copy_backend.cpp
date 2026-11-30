#include "gpu/copy_engine_copy_backend.hpp"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <thread>

namespace ugdr::gpu {
namespace {

bool valid_request(const worker::BackendRequest &request) noexcept {
    if (request.parent_request_id == 0 || request.parent_total_length == 0 ||
        request.payload_length == 0 || request.payload_count == 0 ||
        request.payload_index >= request.payload_count ||
        request.payload_offset > request.parent_total_length ||
        request.payload_length > request.parent_total_length - request.payload_offset ||
        request.source_daemon_address == 0 || request.target_daemon_address == 0) {
        return false;
    }
    const std::uint64_t max_u64 = std::numeric_limits<std::uint64_t>::max();
    return request.source_daemon_address <= max_u64 - request.payload_length &&
           request.target_daemon_address <= max_u64 - request.payload_length;
}

}  // namespace

int validate_copy_engine_copy_backend_config(const CopyEngineCopyBackendConfig &config) noexcept {
    if (config.max_batch == 0 || config.max_batch > kCopyEngineCopyBackendMaxBatch ||
        config.slot_count == 0 || config.slot_count > kCopyEngineCopyBackendMaxSlots ||
        config.channel_count == 0 || config.channel_count > kCopyEngineCopyBackendMaxChannels) {
        return EINVAL;
    }
    return 0;
}

HardwareCopyEngineRuntime::~HardwareCopyEngineRuntime() {
    shutdown();
}

int HardwareCopyEngineRuntime::initialize(const CopyEngineCopyBackendConfig &config,
                                          std::size_t *active_channels) noexcept {
    if (active_channels == nullptr) {
        return EINVAL;
    }
    shutdown();

    if (config.external_context != nullptr) {
        if (!config.external_context->initialized()) {
            return EINVAL;
        }
        active_context_ = config.external_context;
        owns_context_ = false;
    } else {
        const int init_status = owned_context_.initialize(config.device_ordinal);
        if (init_status != 0) {
            return init_status;
        }
        active_context_ = &owned_context_;
        owns_context_ = true;
    }

    const std::vector<std::uint32_t> engines = active_context_->probe_copy_engines();
    if (engines.empty()) {
        shutdown();
        return ENODEV;
    }

    const std::size_t count = std::min(config.channel_count, engines.size());
    try {
        channels_.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            auto channel = std::make_unique<CopyEngineChannel>();
            const int status = channel->initialize(active_context_, engines[index], false);
            if (status != 0) {
                shutdown();
                return status;
            }
            channels_.push_back(std::move(channel));
        }
    } catch (...) {
        shutdown();
        return ENOMEM;
    }

    *active_channels = channels_.size();
    return 0;
}

int HardwareCopyEngineRuntime::submit_batch(std::size_t channel_index,
                                            const CopyEngineCopyDescriptor *descriptors,
                                            std::size_t count, std::uint32_t *sequence) noexcept {
    if (channel_index >= channels_.size() || descriptors == nullptr || count == 0 ||
        sequence == nullptr) {
        return EINVAL;
    }
    CopyEngineChannel &channel = *channels_[channel_index];
    channel.begin_batch();
    for (std::size_t index = 0; index < count; ++index) {
        channel.post_copy(descriptors[index]);
    }
    *sequence = channel.commit_batch(true);
    return 0;
}

std::uint32_t
HardwareCopyEngineRuntime::poll_completed_seq(std::size_t channel_index) const noexcept {
    if (channel_index >= channels_.size()) {
        return 0;
    }
    return channels_[channel_index]->poll_completed_seq();
}

void HardwareCopyEngineRuntime::shutdown() noexcept {
    channels_.clear();
    if (owns_context_) {
        owned_context_.shutdown();
        owns_context_ = false;
    }
    active_context_ = nullptr;
}

CopyEngineCopyBackend::CopyEngineCopyBackend() noexcept : runtime_(&owned_runtime_) {
}

CopyEngineCopyBackend::CopyEngineCopyBackend(CopyEngineRuntime *runtime) noexcept
    : runtime_(runtime != nullptr ? runtime : &owned_runtime_) {
}

CopyEngineCopyBackend::~CopyEngineCopyBackend() {
    if (state_ == CopyEngineCopyBackendState::accepting) {
        (void)request_stop();
    }
    if (state_ == CopyEngineCopyBackendState::draining) {
        for (std::size_t iteration = 0;
             state_ == CopyEngineCopyBackendState::draining && iteration < 1'000'000; ++iteration) {
            worker::BackendCompletion discarded;
            while (try_pop_completion(discarded)) {
            }
            if (wait() != EAGAIN) {
                break;
            }
            std::this_thread::yield();
        }
        if (state_ != CopyEngineCopyBackendState::stopped) {
            runtime_->shutdown();
            reset_state();
        }
    }
}

int CopyEngineCopyBackend::start(const CopyEngineCopyBackendConfig &config) noexcept {
    if (state_ != CopyEngineCopyBackendState::stopped) {
        return EALREADY;
    }
    const int config_status = validate_copy_engine_copy_backend_config(config);
    if (config_status != 0) {
        return config_status;
    }
    reset_state();

    std::size_t active_channels = 0;
    const int init_status = runtime_->initialize(config, &active_channels);
    if (init_status != 0) {
        return init_status;
    }
    if (active_channels == 0 || active_channels > kCopyEngineCopyBackendMaxChannels) {
        runtime_->shutdown();
        return EIO;
    }

    try {
        for (std::size_t ch = 0; ch < active_channels; ++ch) {
            channels_[ch].slots.assign(config.slot_count, BatchSlot{});
            channels_[ch].head = 0;
            channels_[ch].count = 0;
            channels_[ch].last_parent_id = 0;
            channels_[ch].has_last_parent = false;
            channels_[ch].cross_stripe_inflight = 0;
        }
    } catch (...) {
        runtime_->shutdown();
        reset_state();
        return ENOMEM;
    }

    config_ = config;
    active_channels_ = active_channels;
    state_ = CopyEngineCopyBackendState::accepting;
    return 0;
}

bool CopyEngineCopyBackend::try_submit(const worker::BackendRequest &request) noexcept {
    if (state_ != CopyEngineCopyBackendState::accepting || last_error_ != 0 ||
        !valid_request(request)) {
        return false;
    }
    if (pending_count_ >= kCopyEngineCopyBackendPendingCapacity ||
        outstanding_count_ >= kCopyEngineCopyBackendOutstandingCapacity) {
        progress();
        if (pending_count_ >= kCopyEngineCopyBackendPendingCapacity ||
            outstanding_count_ >= kCopyEngineCopyBackendOutstandingCapacity || last_error_ != 0) {
            return false;
        }
    }
    const std::size_t tail =
        (pending_head_ + pending_count_) % kCopyEngineCopyBackendPendingCapacity;
    pending_[tail] = request;
    ++pending_count_;
    ++outstanding_count_;
    if (pending_count_ >= config_.max_batch * active_channels_) {
        progress();
    }
    return true;
}

std::size_t CopyEngineCopyBackend::try_submit_batch(const worker::BackendRequest *requests,
                                                    std::size_t request_count) noexcept {
    if (requests == nullptr || request_count == 0 ||
        state_ != CopyEngineCopyBackendState::accepting || last_error_ != 0) {
        return 0;
    }
    std::size_t accepted = 0;
    while (accepted < request_count) {
        if (!valid_request(requests[accepted])) {
            break;
        }
        if (pending_count_ >= kCopyEngineCopyBackendPendingCapacity ||
            outstanding_count_ >= kCopyEngineCopyBackendOutstandingCapacity) {
            progress();
            if (pending_count_ >= kCopyEngineCopyBackendPendingCapacity ||
                outstanding_count_ >= kCopyEngineCopyBackendOutstandingCapacity ||
                last_error_ != 0) {
                break;
            }
        }
        const std::size_t tail =
            (pending_head_ + pending_count_) % kCopyEngineCopyBackendPendingCapacity;
        pending_[tail] = requests[accepted];
        ++pending_count_;
        ++outstanding_count_;
        ++accepted;
    }
    if (pending_count_ >= config_.max_batch * active_channels_) {
        progress();
    }
    return accepted;
}

bool CopyEngineCopyBackend::flush_submissions() noexcept {
    if (state_ == CopyEngineCopyBackendState::stopped) {
        return false;
    }
    progress();
    return last_error_ == 0;
}

bool CopyEngineCopyBackend::try_pop_completion(worker::BackendCompletion &completion) noexcept {
    if (state_ == CopyEngineCopyBackendState::stopped) {
        return false;
    }
    if (completion_count_ == 0) {
        progress();
    }
    if (completion_count_ == 0) {
        return false;
    }
    completion = completions_[completion_head_];
    completion_head_ = (completion_head_ + 1) % kCopyEngineCopyBackendOutstandingCapacity;
    --completion_count_;
    --outstanding_count_;
    return true;
}

std::size_t
CopyEngineCopyBackend::try_pop_completion_batch(worker::BackendCompletion *completions,
                                                std::size_t completion_capacity) noexcept {
    if (completions == nullptr || completion_capacity == 0 ||
        state_ == CopyEngineCopyBackendState::stopped) {
        return 0;
    }
    progress();
    std::size_t popped = 0;
    while (popped < completion_capacity && completion_count_ != 0) {
        completions[popped++] = completions_[completion_head_];
        completion_head_ = (completion_head_ + 1) % kCopyEngineCopyBackendOutstandingCapacity;
        --completion_count_;
        --outstanding_count_;
    }
    return popped;
}

int CopyEngineCopyBackend::request_stop() noexcept {
    if (state_ == CopyEngineCopyBackendState::stopped) {
        return EINVAL;
    }
    if (state_ == CopyEngineCopyBackendState::accepting) {
        state_ = CopyEngineCopyBackendState::draining;
        progress();
    }
    return 0;
}

int CopyEngineCopyBackend::wait() noexcept {
    if (state_ == CopyEngineCopyBackendState::stopped) {
        return last_error_;
    }
    if (state_ != CopyEngineCopyBackendState::draining) {
        return EINVAL;
    }
    progress();
    if (pending_count_ != 0 || in_flight_batches_ != 0 || completion_count_ != 0) {
        return EAGAIN;
    }
    const int final_error = last_error_;
    const std::size_t final_channels = active_channels_;
    const std::uint64_t final_batches = submitted_batches_;
    const std::uint64_t final_payloads = submitted_payloads_;
    const std::uint64_t final_doorbells = doorbell_rings_;
    const std::uint64_t final_polls = semaphore_polls_;
    runtime_->shutdown();
    reset_state();
    active_channels_ = final_channels;
    submitted_batches_ = final_batches;
    submitted_payloads_ = final_payloads;
    doorbell_rings_ = final_doorbells;
    semaphore_polls_ = final_polls;
    last_error_ = final_error;
    return final_error;
}

CopyEngineCopyBackendState CopyEngineCopyBackend::state() const noexcept {
    return state_;
}

std::size_t CopyEngineCopyBackend::active_channels() const noexcept {
    return active_channels_;
}

std::size_t CopyEngineCopyBackend::pending_tasks() const noexcept {
    return pending_count_;
}

std::size_t CopyEngineCopyBackend::in_flight_batches() const noexcept {
    return in_flight_batches_;
}

std::size_t CopyEngineCopyBackend::outstanding_tasks() const noexcept {
    return outstanding_count_;
}

std::uint64_t CopyEngineCopyBackend::submitted_batches() const noexcept {
    return submitted_batches_;
}

std::uint64_t CopyEngineCopyBackend::submitted_payloads() const noexcept {
    return submitted_payloads_;
}

std::uint64_t CopyEngineCopyBackend::doorbell_rings() const noexcept {
    return doorbell_rings_;
}

std::uint64_t CopyEngineCopyBackend::semaphore_polls() const noexcept {
    return semaphore_polls_;
}

int CopyEngineCopyBackend::last_error() const noexcept {
    return last_error_;
}

void CopyEngineCopyBackend::progress() noexcept {
    poll_channels();
    if (last_error_ != 0) {
        fail_pending();
        return;
    }
    dispatch_pending();
    if (last_error_ != 0) {
        fail_pending();
    }
}

void CopyEngineCopyBackend::poll_channels() noexcept {
    for (std::size_t ch = 0; ch < active_channels_; ++ch) {
        ChannelState &channel = channels_[ch];
        if (channel.count == 0) {
            continue;
        }
        const std::uint32_t completed_seq = runtime_->poll_completed_seq(ch);
        ++semaphore_polls_;
        while (channel.count > 0) {
            const BatchSlot &slot = channel.slots[channel.head];
            if (static_cast<std::int32_t>(completed_seq - slot.sequence) < 0) {
                break;
            }
            if (kCopyEngineCopyBackendOutstandingCapacity - completion_count_ < slot.count) {
                break;
            }
            for (std::size_t index = 0; index < slot.count; ++index) {
                (void)enqueue_completion(slot.requests[index], worker::DatagramResult::success);
            }
            if (slot.cross_stripe && channel.cross_stripe_inflight > 0) {
                --channel.cross_stripe_inflight;
            }
            channel.head = (channel.head + 1) % config_.slot_count;
            --channel.count;
            --in_flight_batches_;
        }
    }
}

void CopyEngineCopyBackend::dispatch_pending() noexcept {
    while (pending_count_ > 0 && last_error_ == 0) {
        const worker::BackendRequest &front = pending_at(0);
        if (is_cross_stripe(front)) {
            if (!all_channels_empty()) {
                return;
            }
            ChannelState &channel = channels_[0];
            const std::size_t slot_index = (channel.head + channel.count) % config_.slot_count;
            BatchSlot &slot = channel.slots[slot_index];
            slot.count = 0;
            slot.cross_stripe = true;

            while (slot.count < config_.max_batch && slot.count < pending_count_) {
                const worker::BackendRequest &req = pending_at(slot.count);
                if (!is_cross_stripe(req)) {
                    break;
                }
                const bool pipelined =
                    channel.has_last_parent && channel.last_parent_id == req.parent_request_id;
                slot.descriptors[slot.count] =
                    CopyEngineCopyDescriptor{req.source_daemon_address, req.target_daemon_address,
                                             req.payload_length, pipelined};
                slot.requests[slot.count] = req;
                channel.last_parent_id = req.parent_request_id;
                channel.has_last_parent = true;
                ++slot.count;
            }

            std::uint32_t seq = 0;
            const int status = runtime_->submit_batch(0, slot.descriptors.data(), slot.count, &seq);
            if (status != 0) {
                last_error_ = status;
                return;
            }
            slot.sequence = seq;
            ++channel.count;
            ++channel.cross_stripe_inflight;
            ++in_flight_batches_;
            ++submitted_batches_;
            ++doorbell_rings_;
            submitted_payloads_ += slot.count;
            pop_pending(slot.count);
            return;
        }

        if (channels_[0].cross_stripe_inflight > 0) {
            return;
        }

        std::array<BatchSlot *, kCopyEngineCopyBackendMaxChannels> staging{};
        std::array<std::size_t, kCopyEngineCopyBackendMaxChannels> counts{};
        for (std::size_t ch = 0; ch < active_channels_; ++ch) {
            if (channels_[ch].count < config_.slot_count) {
                const std::size_t slot_index =
                    (channels_[ch].head + channels_[ch].count) % config_.slot_count;
                staging[ch] = &channels_[ch].slots[slot_index];
                staging[ch]->count = 0;
                staging[ch]->cross_stripe = false;
            }
        }

        std::size_t consumed = 0;
        while (consumed < pending_count_) {
            const worker::BackendRequest &req = pending_at(consumed);
            if (is_cross_stripe(req)) {
                break;
            }
            const std::size_t ch = channel_for_request(req);
            if (staging[ch] == nullptr || counts[ch] >= config_.max_batch) {
                break;
            }
            ChannelState &channel = channels_[ch];
            const bool pipelined =
                channel.has_last_parent && channel.last_parent_id == req.parent_request_id;
            staging[ch]->descriptors[counts[ch]] =
                CopyEngineCopyDescriptor{req.source_daemon_address, req.target_daemon_address,
                                         req.payload_length, pipelined};
            staging[ch]->requests[counts[ch]] = req;
            channel.last_parent_id = req.parent_request_id;
            channel.has_last_parent = true;
            ++counts[ch];
            ++consumed;
        }

        if (consumed == 0) {
            return;
        }

        std::size_t failed_channel_start = active_channels_;
        for (std::size_t ch = 0; ch < active_channels_; ++ch) {
            if (counts[ch] == 0) {
                continue;
            }
            BatchSlot &slot = *staging[ch];
            slot.count = counts[ch];
            std::uint32_t seq = 0;
            const int status =
                runtime_->submit_batch(ch, slot.descriptors.data(), slot.count, &seq);
            if (status != 0) {
                last_error_ = status;
                failed_channel_start = ch;
                break;
            }
            slot.sequence = seq;
            ++channels_[ch].count;
            ++in_flight_batches_;
            ++submitted_batches_;
            ++doorbell_rings_;
            submitted_payloads_ += slot.count;
        }

        if (failed_channel_start < active_channels_) {
            for (std::size_t ch = failed_channel_start; ch < active_channels_; ++ch) {
                for (std::size_t index = 0; index < counts[ch]; ++index) {
                    (void)enqueue_completion(staging[ch]->requests[index],
                                             worker::DatagramResult::backend_error);
                }
            }
        }
        pop_pending(consumed);
    }
}

void CopyEngineCopyBackend::fail_pending() noexcept {
    while (pending_count_ > 0 && completion_count_ < kCopyEngineCopyBackendOutstandingCapacity) {
        const worker::BackendRequest &req = pending_at(0);
        if (!enqueue_completion(req, worker::DatagramResult::backend_error)) {
            break;
        }
        pop_pending(1);
    }
}

bool CopyEngineCopyBackend::is_cross_stripe(const worker::BackendRequest &request) const noexcept {
    if (active_channels_ <= 1) {
        return false;
    }
    const std::uint64_t start_stripe = request.target_daemon_address >> kCopyEngineStripeShift;
    const std::uint64_t end_address =
        request.target_daemon_address + static_cast<std::uint64_t>(request.payload_length) - 1ULL;
    const std::uint64_t end_stripe = end_address >> kCopyEngineStripeShift;
    return start_stripe != end_stripe;
}

std::size_t
CopyEngineCopyBackend::channel_for_request(const worker::BackendRequest &request) const noexcept {
    if (active_channels_ <= 1) {
        return 0;
    }
    const std::uint64_t stripe = request.target_daemon_address >> kCopyEngineStripeShift;
    return static_cast<std::size_t>(stripe % active_channels_);
}

bool CopyEngineCopyBackend::all_channels_empty() const noexcept {
    for (std::size_t ch = 0; ch < active_channels_; ++ch) {
        if (channels_[ch].count != 0) {
            return false;
        }
    }
    return true;
}

const worker::BackendRequest &CopyEngineCopyBackend::pending_at(std::size_t offset) const noexcept {
    return pending_[(pending_head_ + offset) % kCopyEngineCopyBackendPendingCapacity];
}

void CopyEngineCopyBackend::pop_pending(std::size_t count) noexcept {
    pending_head_ = (pending_head_ + count) % kCopyEngineCopyBackendPendingCapacity;
    pending_count_ -= count;
}

bool CopyEngineCopyBackend::enqueue_completion(const worker::BackendRequest &request,
                                               worker::DatagramResult result) noexcept {
    if (completion_count_ >= kCopyEngineCopyBackendOutstandingCapacity) {
        return false;
    }
    const std::size_t tail =
        (completion_head_ + completion_count_) % kCopyEngineCopyBackendOutstandingCapacity;
    completions_[tail] =
        worker::BackendCompletion{request.parent_request_id, request.payload_index, result};
    ++completion_count_;
    return true;
}

void CopyEngineCopyBackend::reset_state() noexcept {
    for (auto &channel : channels_) {
        channel.slots.clear();
        channel.head = 0;
        channel.count = 0;
        channel.last_parent_id = 0;
        channel.has_last_parent = false;
        channel.cross_stripe_inflight = 0;
    }
    active_channels_ = 0;
    pending_head_ = 0;
    pending_count_ = 0;
    completion_head_ = 0;
    completion_count_ = 0;
    in_flight_batches_ = 0;
    outstanding_count_ = 0;
    submitted_batches_ = 0;
    submitted_payloads_ = 0;
    doorbell_rings_ = 0;
    semaphore_polls_ = 0;
    state_ = CopyEngineCopyBackendState::stopped;
    last_error_ = 0;
}

}  // namespace ugdr::gpu
