#include "gpu/copy_engine_copy_backend.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using ugdr::gpu::CopyEngineCopyBackend;
using ugdr::gpu::CopyEngineCopyBackendConfig;
using ugdr::gpu::CopyEngineCopyBackendState;
using ugdr::gpu::CopyEngineCopyDescriptor;
using ugdr::gpu::CopyEngineRuntime;
using ugdr::gpu::validate_copy_engine_copy_backend_config;
using ugdr::worker::BackendCompletion;
using ugdr::worker::BackendRequest;
using ugdr::worker::DatagramResult;

struct RecordedBatch {
    std::size_t channel = 0;
    std::uint32_t sequence = 0;
    std::vector<CopyEngineCopyDescriptor> descriptors;
};

class FakeCopyEngineRuntime final : public CopyEngineRuntime {
  public:
    int init_status = 0;
    std::size_t reported_channels = 2;
    int fail_submit_on_call = -1;
    int fail_submit_status = EIO;
    bool auto_complete = false;
    int submit_calls = 0;
    int shutdown_calls = 0;
    std::array<std::uint32_t, 4> next_seq{1, 1, 1, 1};
    std::array<std::uint32_t, 4> completed_seq{0, 0, 0, 0};
    std::vector<RecordedBatch> batches;

    int initialize(const CopyEngineCopyBackendConfig &config,
                   std::size_t *active_channels) noexcept override {
        if (init_status != 0) {
            return init_status;
        }
        *active_channels = std::min(config.channel_count, reported_channels);
        return 0;
    }

    int submit_batch(std::size_t channel_index, const CopyEngineCopyDescriptor *descriptors,
                     std::size_t count, std::uint32_t *sequence) noexcept override {
        const int call_number = submit_calls++;
        if (fail_submit_on_call == call_number) {
            return fail_submit_status;
        }
        const std::uint32_t seq = next_seq[channel_index]++;
        *sequence = seq;
        RecordedBatch batch;
        batch.channel = channel_index;
        batch.sequence = seq;
        batch.descriptors.assign(descriptors, descriptors + count);
        batches.push_back(std::move(batch));
        if (auto_complete) {
            completed_seq[channel_index] = seq;
        }
        return 0;
    }

    std::uint32_t poll_completed_seq(std::size_t channel_index) const noexcept override {
        return completed_seq[channel_index];
    }

    void shutdown() noexcept override {
        ++shutdown_calls;
    }
};

BackendRequest make_request(std::uint64_t parent_id, std::uint32_t payload_index,
                            std::uint32_t payload_count, std::uint64_t src_addr,
                            std::uint64_t dst_addr, std::uint32_t length) {
    BackendRequest request;
    request.parent_request_id = parent_id;
    request.parent_total_length = static_cast<std::uint64_t>(payload_count) * length;
    request.payload_offset = static_cast<std::uint64_t>(payload_index) * length;
    request.source_daemon_address = src_addr;
    request.target_daemon_address = dst_addr;
    request.payload_length = length;
    request.payload_index = payload_index;
    request.payload_count = payload_count;
    return request;
}

int test_config_validation() {
    CopyEngineCopyBackendConfig valid;
    if (validate_copy_engine_copy_backend_config(valid) != 0) {
        return 1;
    }
    CopyEngineCopyBackendConfig bad_batch = valid;
    bad_batch.max_batch = 0;
    if (validate_copy_engine_copy_backend_config(bad_batch) != EINVAL) {
        return 2;
    }
    bad_batch.max_batch = ugdr::gpu::kCopyEngineCopyBackendMaxBatch + 1;
    if (validate_copy_engine_copy_backend_config(bad_batch) != EINVAL) {
        return 3;
    }
    CopyEngineCopyBackendConfig bad_slots = valid;
    bad_slots.slot_count = 0;
    if (validate_copy_engine_copy_backend_config(bad_slots) != EINVAL) {
        return 4;
    }
    CopyEngineCopyBackendConfig bad_channels = valid;
    bad_channels.channel_count = ugdr::gpu::kCopyEngineCopyBackendMaxChannels + 1;
    if (validate_copy_engine_copy_backend_config(bad_channels) != EINVAL) {
        return 5;
    }
    return 0;
}

int test_striping_and_pipelining() {
    FakeCopyEngineRuntime runtime;
    CopyEngineCopyBackend backend(&runtime);
    CopyEngineCopyBackendConfig config;
    config.channel_count = 2;
    config.max_batch = 64;
    if (backend.start(config) != 0 || backend.active_channels() != 2 ||
        backend.state() != CopyEngineCopyBackendState::accepting) {
        return 10;
    }

    // Parent 100 writes 64 KiB (8 x 8 KiB) starting at 0x200000:
    // payloads 0..3 -> stripe 0 -> channel 0; payloads 4..7 -> stripe 1 -> channel 1.
    constexpr std::uint64_t kSrcBase = 0x100000ULL;
    constexpr std::uint64_t kDstBase = 0x200000ULL;
    constexpr std::uint32_t kChunk = 8192U;
    std::vector<BackendRequest> batch;
    for (std::uint32_t idx = 0; idx < 8; ++idx) {
        batch.push_back(
            make_request(100, idx, 8, kSrcBase + idx * kChunk, kDstBase + idx * kChunk, kChunk));
    }
    // Parent 101 writes to the exact same addresses; its first descriptor on each channel
    // must be NON_PIPELINED (pipelined == false), while remaining descriptors of 101 are pipelined.
    for (std::uint32_t idx = 0; idx < 8; ++idx) {
        batch.push_back(
            make_request(101, idx, 8, kSrcBase + idx * kChunk, kDstBase + idx * kChunk, kChunk));
    }

    if (backend.try_submit_batch(batch.data(), batch.size()) != batch.size() ||
        !backend.flush_submissions()) {
        return 11;
    }
    if (runtime.batches.size() != 2 || backend.submitted_batches() != 2 ||
        backend.submitted_payloads() != 16 || backend.doorbell_rings() != 2) {
        return 12;
    }

    for (std::size_t ch = 0; ch < 2; ++ch) {
        const RecordedBatch &recorded = runtime.batches[ch];
        if (recorded.channel != ch || recorded.descriptors.size() != 8) {
            return 13;
        }
        // Descriptor 0 (first ever on channel) and descriptor 4 (first of parent 101)
        // must be non-pipelined; descriptors 1..3 and 5..7 must be pipelined.
        if (recorded.descriptors[0].pipelined || !recorded.descriptors[1].pipelined ||
            !recorded.descriptors[2].pipelined || !recorded.descriptors[3].pipelined ||
            recorded.descriptors[4].pipelined || !recorded.descriptors[5].pipelined ||
            !recorded.descriptors[6].pipelined || !recorded.descriptors[7].pipelined) {
            return 14;
        }
    }

    // Complete channel 1 first, verify 8 completions arrive; then complete channel 0.
    runtime.completed_seq[1] = runtime.batches[1].sequence;
    std::array<BackendCompletion, 16> completions{};
    if (backend.try_pop_completion_batch(completions.data(), completions.size()) != 8) {
        return 15;
    }
    runtime.completed_seq[0] = runtime.batches[0].sequence;
    if (backend.try_pop_completion_batch(completions.data(), completions.size()) != 8) {
        return 16;
    }
    if (backend.outstanding_tasks() != 0 || backend.in_flight_batches() != 0) {
        return 17;
    }

    if (backend.request_stop() != 0 || backend.wait() != 0 ||
        backend.state() != CopyEngineCopyBackendState::stopped || runtime.shutdown_calls != 1) {
        return 18;
    }
    return 0;
}

int test_cross_stripe_barrier() {
    FakeCopyEngineRuntime runtime;
    CopyEngineCopyBackend backend(&runtime);
    CopyEngineCopyBackendConfig config;
    config.channel_count = 2;
    if (backend.start(config) != 0) {
        return 20;
    }

    // Request 0 -> stripe 1 (ch 1)
    // Request 1 -> crosses 32 KiB boundary [28 KiB .. 36 KiB) -> must wait for ch 1 to drain!
    // Request 2 -> stripe 1 (ch 1) -> must wait for cross-stripe batch on ch 0 to drain!
    const BackendRequest req0 = make_request(200, 0, 1, 0x100000ULL, 0x208000ULL, 8192U);
    const BackendRequest req1 = make_request(201, 0, 1, 0x100000ULL, 0x207000ULL, 8192U);
    const BackendRequest req2 = make_request(202, 0, 1, 0x100000ULL, 0x208000ULL, 8192U);
    if (!backend.try_submit(req0) || !backend.try_submit(req1) || !backend.try_submit(req2) ||
        !backend.flush_submissions()) {
        return 21;
    }
    // Only req0 should have been submitted so far.
    if (runtime.batches.size() != 1 || runtime.batches[0].channel != 1 ||
        backend.pending_tasks() != 2) {
        return 22;
    }

    // Drain req0 -> req1 (cross-stripe) should now dispatch onto channel 0, while req2 waits.
    runtime.completed_seq[1] = runtime.batches[0].sequence;
    BackendCompletion comp{};
    if (!backend.try_pop_completion(comp) || comp.parent_request_id != 200 ||
        runtime.batches.size() != 2 || runtime.batches[1].channel != 0 ||
        backend.pending_tasks() != 1) {
        return 23;
    }

    // Drain req1 -> req2 should now dispatch onto channel 1.
    runtime.completed_seq[0] = runtime.batches[1].sequence;
    if (!backend.try_pop_completion(comp) || comp.parent_request_id != 201 ||
        runtime.batches.size() != 3 || runtime.batches[2].channel != 1 ||
        backend.pending_tasks() != 0) {
        return 24;
    }

    runtime.completed_seq[1] = runtime.batches[2].sequence;
    if (!backend.try_pop_completion(comp) || comp.parent_request_id != 202) {
        return 25;
    }
    if (backend.request_stop() != 0 || backend.wait() != 0) {
        return 26;
    }
    return 0;
}

int test_submit_failure_and_drain() {
    FakeCopyEngineRuntime runtime;
    runtime.fail_submit_on_call = 1;
    runtime.fail_submit_status = EIO;
    CopyEngineCopyBackend backend(&runtime);
    CopyEngineCopyBackendConfig config;
    config.channel_count = 2;
    if (backend.start(config) != 0) {
        return 30;
    }

    // Submit 1 payload on ch 0 (succeeds on call 0) and 1 payload on ch 1 (fails on call 1).
    const BackendRequest req0 = make_request(300, 0, 2, 0x100000ULL, 0x200000ULL, 8192U);
    const BackendRequest req1 = make_request(300, 1, 2, 0x108000ULL, 0x208000ULL, 8192U);
    if (!backend.try_submit(req0) || !backend.try_submit(req1)) {
        return 31;
    }
    if (backend.flush_submissions() || backend.last_error() != EIO) {
        return 32;
    }

    // Failed ch 1 payload must produce deterministic transport_error completion.
    BackendCompletion comp{};
    if (!backend.try_pop_completion(comp) || comp.parent_request_id != 300 ||
        comp.payload_index != 1 || comp.result != DatagramResult::backend_error) {
        return 33;
    }
    // Further submits must be rejected once runtime error is recorded.
    if (backend.try_submit(req0)) {
        return 34;
    }
    // Request stop -> wait returns EAGAIN while ch 0 is still inflight.
    if (backend.request_stop() != 0 || backend.wait() != EAGAIN) {
        return 35;
    }
    runtime.completed_seq[0] = runtime.batches[0].sequence;
    if (!backend.try_pop_completion(comp) || comp.parent_request_id != 300 ||
        comp.payload_index != 0 || comp.result != DatagramResult::success) {
        return 36;
    }
    // Final wait completes shutdown and returns the recorded runtime error.
    if (backend.wait() != EIO || backend.state() != CopyEngineCopyBackendState::stopped) {
        return 37;
    }
    return 0;
}

}  // namespace

int main() {
    if (const int status = test_config_validation(); status != 0) {
        return status;
    }
    if (const int status = test_striping_and_pipelining(); status != 0) {
        return status;
    }
    if (const int status = test_cross_stripe_barrier(); status != 0) {
        return status;
    }
    if (const int status = test_submit_failure_and_drain(); status != 0) {
        return status;
    }
    return 0;
}
