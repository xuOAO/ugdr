#pragma once

#include "gpu/cuda_ipc_memory.hpp"

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ugdr::gpu {

struct CopyEngineCopyDescriptor {
    std::uint64_t source_va = 0;
    std::uint64_t target_va = 0;
    std::uint32_t length = 0;
    bool pipelined = true;
};

struct CopyEngineMemoryRegion {
    std::uint32_t rm_memory_handle = 0;
    std::uint64_t gpu_va = 0;
    std::uint64_t size = 0;
    std::uint64_t mapped_va_size = 0;
    void *cpu_address = nullptr;
    int mmap_fd = -1;
    bool owned = false;
};

class CopyEngineContext {
  public:
    static constexpr std::uint64_t kDefaultVaPoolBytes = UINT64_C(4) << 30U;

    CopyEngineContext() = default;
    ~CopyEngineContext();

    CopyEngineContext(const CopyEngineContext &) = delete;
    CopyEngineContext &operator=(const CopyEngineContext &) = delete;

    int initialize(std::uint32_t device_ordinal = 0,
                   std::uint64_t va_pool_bytes = kDefaultVaPoolBytes) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool initialized() const noexcept;
    [[nodiscard]] std::uint32_t device_ordinal() const noexcept;
    [[nodiscard]] std::uint32_t ce_class() const noexcept;
    [[nodiscard]] std::uint32_t root_handle() const noexcept;
    [[nodiscard]] std::uint32_t device_handle() const noexcept;
    [[nodiscard]] std::uint32_t vaspace_handle() const noexcept;
    [[nodiscard]] volatile std::uint32_t *doorbell_mmio() const noexcept;

    int allocate_vram_mr(std::uint64_t size, CopyEngineMemoryRegion *region) noexcept;
    int allocate_host_mr(std::uint64_t size, bool write_combine,
                         CopyEngineMemoryRegion *region) noexcept;
    int register_cuda_posix_fd_mr(int posix_fd, std::uint64_t size,
                                  CopyEngineMemoryRegion *region) noexcept;
    int deregister_mr(CopyEngineMemoryRegion *region) noexcept;

    std::vector<std::uint32_t> probe_copy_engines() noexcept;

    std::uint32_t allocate_handle() noexcept;
    int rm_alloc(std::uint32_t parent_handle, std::uint32_t new_handle, std::uint32_t object_class,
                 void *params, std::uint32_t params_size,
                 std::uint32_t *allocated_handle = nullptr) const noexcept;
    int rm_control(std::uint32_t object_handle, std::uint32_t command, void *params,
                   std::uint32_t params_size) const noexcept;
    void rm_free(std::uint32_t parent_handle, std::uint32_t object_handle) const noexcept;

  private:
    struct VaRange {
        std::uint64_t base = 0;
        std::uint64_t size = 0;
    };

    std::uint64_t alloc_va_locked(std::uint64_t size, std::uint64_t *mapped_size) noexcept;
    void free_va_locked(std::uint64_t base, std::uint64_t size) noexcept;
    int dma_map_locked(std::uint32_t memory_handle, std::uint64_t gpu_va, std::uint64_t length,
                       std::uint32_t flags) const noexcept;
    void dma_unmap_locked(std::uint32_t memory_handle, std::uint64_t gpu_va,
                          std::uint64_t length) const noexcept;
    int rm_alloc_raw(std::uint32_t root_handle, std::uint32_t parent_handle,
                     std::uint32_t new_handle, std::uint32_t object_class, void *params,
                     std::uint32_t params_size, std::uint32_t *allocated_handle) const noexcept;

    mutable std::mutex mutex_;
    int ctl_fd_ = -1;
    int dev_fd_ = -1;
    int doorbell_fd_ = -1;
    std::uint32_t device_ordinal_ = 0;
    std::uint32_t root_handle_ = 0;
    std::uint32_t device_handle_ = 0;
    std::uint32_t subdevice_handle_ = 0;
    std::uint32_t vaspace_handle_ = 0;
    std::uint32_t usermode_handle_ = 0;
    std::uint32_t virt_handle_ = 0;
    std::uint32_t ce_class_ = 0;
    std::uint32_t next_handle_ = 0x10001U;
    volatile std::uint32_t *doorbell_mmio_ = nullptr;
    std::vector<VaRange> free_va_ranges_;
    bool initialized_ = false;
};

class CopyEngineChannel {
  public:
    static constexpr std::uint32_t kGpfifoEntries = 4096U;
    static constexpr std::uint32_t kGpfifoMask = kGpfifoEntries - 1U;
    static constexpr std::uint32_t kPushbufferDwords = 4U * 1024U * 1024U;
    static constexpr std::uint32_t kPushbufferGuardDwords = 4096U;

    CopyEngineChannel() = default;
    ~CopyEngineChannel();

    CopyEngineChannel(const CopyEngineChannel &) = delete;
    CopyEngineChannel &operator=(const CopyEngineChannel &) = delete;

    int initialize(CopyEngineContext *context, std::uint32_t engine_type,
                   bool write_combine_pushbuffer = false) noexcept;
    void destroy() noexcept;

    void begin_batch() noexcept;
    void post_copy(const CopyEngineCopyDescriptor &descriptor) noexcept;
    std::uint32_t commit_batch(bool emit_semaphore = true) noexcept;

    [[nodiscard]] std::uint32_t poll_completed_seq() const noexcept;
    [[nodiscard]] bool is_completed(std::uint32_t seq) const noexcept;
    void wait_seq(std::uint32_t seq) const noexcept;

    [[nodiscard]] std::uint32_t engine_type() const noexcept;
    [[nodiscard]] bool initialized() const noexcept;

  private:
    struct VolatileUserd {
        std::uint32_t ignored00[0x10];
        std::uint32_t put;
        std::uint32_t get;
        std::uint32_t reference;
        std::uint32_t put_hi;
        std::uint32_t ignored01[2];
        std::uint32_t top_level_get;
        std::uint32_t top_level_get_hi;
        std::uint32_t get_hi;
        std::uint32_t ignored02[9];
        std::uint32_t gp_get;
        std::uint32_t gp_put;
    };

    CopyEngineContext *context_ = nullptr;
    std::uint32_t engine_type_ = 0;
    CopyEngineMemoryRegion ctrl_mr_{};
    CopyEngineMemoryRegion error_mr_{};
    CopyEngineMemoryRegion pushbuffer_mr_{};
    volatile VolatileUserd *userd_ = nullptr;
    volatile std::uint32_t *semaphore_ = nullptr;
    std::uint64_t *gpfifo_ = nullptr;
    std::uint32_t *pushbuffer_ = nullptr;
    std::uint64_t semaphore_gpu_va_ = 0;
    std::uint64_t gpfifo_gpu_va_ = 0;
    std::uint64_t pushbuffer_gpu_va_ = 0;
    volatile std::uint32_t *doorbell_reg_ = nullptr;
    std::uint32_t work_submit_token_ = 0;
    std::uint32_t tsg_handle_ = 0;
    std::uint32_t ctxshare_handle_ = 0;
    std::uint32_t channel_handle_ = 0;
    std::uint32_t ce_handle_ = 0;
    std::uint32_t pushbuffer_cursor_ = 0;
    std::uint32_t batch_start_ = 0;
    std::uint32_t gp_put_ = 0;
    std::uint32_t submitted_seq_ = 0;
};

class CopyEngineMemoryBackend final : public CudaIpcMemoryBackend {
  public:
    explicit CopyEngineMemoryBackend(CopyEngineContext *context) noexcept;
    explicit CopyEngineMemoryBackend(std::uint32_t device_ordinal = 0) noexcept;
    ~CopyEngineMemoryBackend() override;

    CopyEngineMemoryBackend(const CopyEngineMemoryBackend &) = delete;
    CopyEngineMemoryBackend &operator=(const CopyEngineMemoryBackend &) = delete;

    [[nodiscard]] int initialization_status() const noexcept;
    [[nodiscard]] CopyEngineContext *context() noexcept;
    int open(const ExportedCudaMemory &memory, CudaIpcMapping *mapping) override;
    int close(const CudaIpcMapping &mapping) noexcept override;

  private:
    CopyEngineContext owned_context_;
    CopyEngineContext *context_ = nullptr;
    int initialization_status_ = 0;
    std::mutex mutex_;
    std::unordered_map<std::uint64_t, CopyEngineMemoryRegion> regions_;
};

}  // namespace ugdr::gpu
