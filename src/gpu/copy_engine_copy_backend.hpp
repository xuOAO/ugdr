#pragma once

#include "gpu/copy_engine.hpp"
#include "worker/copy_backend.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ugdr::gpu {

constexpr std::size_t kCopyEngineCopyBackendMaxBatch = 64;
constexpr std::size_t kCopyEngineCopyBackendMaxSlots = 32;
constexpr std::size_t kCopyEngineCopyBackendDefaultSlots = 16;
constexpr std::size_t kCopyEngineCopyBackendMaxChannels = 4;
constexpr std::size_t kCopyEngineCopyBackendDefaultChannels = 2;
constexpr std::size_t kCopyEngineCopyBackendPendingCapacity = 512;
constexpr std::size_t kCopyEngineCopyBackendOutstandingCapacity =
    kCopyEngineCopyBackendPendingCapacity * 4;
constexpr std::uint32_t kCopyEngineStripeShift = 15U;  // 32 KiB per stripe

struct CopyEngineCopyBackendConfig {
    std::uint32_t device_ordinal = 0;
    std::size_t max_batch = kCopyEngineCopyBackendMaxBatch;
    std::size_t slot_count = kCopyEngineCopyBackendDefaultSlots;
    std::size_t channel_count = kCopyEngineCopyBackendDefaultChannels;
    CopyEngineContext *external_context = nullptr;
};

int validate_copy_engine_copy_backend_config(const CopyEngineCopyBackendConfig &config) noexcept;

class CopyEngineRuntime {
  public:
    virtual ~CopyEngineRuntime() = default;

    virtual int initialize(const CopyEngineCopyBackendConfig &config,
                           std::size_t *active_channels) noexcept = 0;
    virtual int submit_batch(std::size_t channel_index, const CopyEngineCopyDescriptor *descriptors,
                             std::size_t count, std::uint32_t *sequence) noexcept = 0;
    [[nodiscard]] virtual std::uint32_t
    poll_completed_seq(std::size_t channel_index) const noexcept = 0;
    virtual void shutdown() noexcept = 0;
};

class HardwareCopyEngineRuntime final : public CopyEngineRuntime {
  public:
    ~HardwareCopyEngineRuntime() override;

    int initialize(const CopyEngineCopyBackendConfig &config,
                   std::size_t *active_channels) noexcept override;
    int submit_batch(std::size_t channel_index, const CopyEngineCopyDescriptor *descriptors,
                     std::size_t count, std::uint32_t *sequence) noexcept override;
    [[nodiscard]] std::uint32_t
    poll_completed_seq(std::size_t channel_index) const noexcept override;
    void shutdown() noexcept override;

  private:
    CopyEngineContext owned_context_;
    CopyEngineContext *active_context_ = nullptr;
    bool owns_context_ = false;
    std::vector<std::unique_ptr<CopyEngineChannel>> channels_;
};

enum class CopyEngineCopyBackendState : std::uint32_t {
    stopped = 0,
    accepting = 1,
    draining = 2,
};

class CopyEngineCopyBackend final : public worker::CopyBackend {
  public:
    CopyEngineCopyBackend() noexcept;
    explicit CopyEngineCopyBackend(CopyEngineRuntime *runtime) noexcept;
    ~CopyEngineCopyBackend() override;

    CopyEngineCopyBackend(const CopyEngineCopyBackend &) = delete;
    CopyEngineCopyBackend &operator=(const CopyEngineCopyBackend &) = delete;

    int start(const CopyEngineCopyBackendConfig &config = {}) noexcept;
    bool try_submit(const worker::BackendRequest &request) noexcept override;
    std::size_t try_submit_batch(const worker::BackendRequest *requests,
                                 std::size_t request_count) noexcept override;
    bool flush_submissions() noexcept override;
    bool try_pop_completion(worker::BackendCompletion &completion) noexcept override;
    std::size_t try_pop_completion_batch(worker::BackendCompletion *completions,
                                         std::size_t completion_capacity) noexcept override;
    int request_stop() noexcept;
    int wait() noexcept;

    [[nodiscard]] CopyEngineCopyBackendState state() const noexcept;
    [[nodiscard]] std::size_t active_channels() const noexcept;
    [[nodiscard]] std::size_t pending_tasks() const noexcept;
    [[nodiscard]] std::size_t in_flight_batches() const noexcept;
    [[nodiscard]] std::size_t outstanding_tasks() const noexcept;
    [[nodiscard]] std::uint64_t submitted_batches() const noexcept;
    [[nodiscard]] std::uint64_t submitted_payloads() const noexcept;
    [[nodiscard]] std::uint64_t doorbell_rings() const noexcept;
    [[nodiscard]] std::uint64_t semaphore_polls() const noexcept;
    [[nodiscard]] int last_error() const noexcept;

  private:
    struct BatchSlot {
        std::array<CopyEngineCopyDescriptor, kCopyEngineCopyBackendMaxBatch> descriptors{};
        std::array<worker::BackendRequest, kCopyEngineCopyBackendMaxBatch> requests{};
        std::size_t count = 0;
        std::uint32_t sequence = 0;
        bool cross_stripe = false;
    };

    struct ChannelState {
        std::vector<BatchSlot> slots;
        std::size_t head = 0;
        std::size_t count = 0;
        std::uint64_t last_parent_id = 0;
        bool has_last_parent = false;
        std::size_t cross_stripe_inflight = 0;
    };

    void progress() noexcept;
    void poll_channels() noexcept;
    void dispatch_pending() noexcept;
    void fail_pending() noexcept;
    bool is_cross_stripe(const worker::BackendRequest &request) const noexcept;
    std::size_t channel_for_request(const worker::BackendRequest &request) const noexcept;
    [[nodiscard]] bool all_channels_empty() const noexcept;
    const worker::BackendRequest &pending_at(std::size_t offset) const noexcept;
    void pop_pending(std::size_t count) noexcept;
    bool enqueue_completion(const worker::BackendRequest &request,
                            worker::DatagramResult result) noexcept;
    void reset_state() noexcept;

    HardwareCopyEngineRuntime owned_runtime_;
    CopyEngineRuntime *runtime_ = nullptr;
    CopyEngineCopyBackendConfig config_{};
    std::array<ChannelState, kCopyEngineCopyBackendMaxChannels> channels_{};
    std::array<worker::BackendRequest, kCopyEngineCopyBackendPendingCapacity> pending_{};
    std::array<worker::BackendCompletion, kCopyEngineCopyBackendOutstandingCapacity> completions_{};
    std::size_t active_channels_ = 0;
    std::size_t pending_head_ = 0;
    std::size_t pending_count_ = 0;
    std::size_t completion_head_ = 0;
    std::size_t completion_count_ = 0;
    std::size_t in_flight_batches_ = 0;
    std::size_t outstanding_count_ = 0;
    std::uint64_t submitted_batches_ = 0;
    std::uint64_t submitted_payloads_ = 0;
    std::uint64_t doorbell_rings_ = 0;
    std::uint64_t semaphore_polls_ = 0;
    CopyEngineCopyBackendState state_ = CopyEngineCopyBackendState::stopped;
    int last_error_ = 0;
};

}  // namespace ugdr::gpu
