#include "gpu/copy_engine.hpp"
#include "gpu/copy_engine_copy_backend.hpp"
#include "gpu/cuda_ipc_memory.hpp"

#include <cuda.h>
#include <cuda_runtime_api.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <random>
#include <vector>

namespace {

using ugdr::gpu::CopyEngineCopyBackend;
using ugdr::gpu::CopyEngineCopyBackendConfig;
using ugdr::gpu::CopyEngineMemoryBackend;
using ugdr::gpu::CudaIpcMapping;
using ugdr::gpu::CudaMemoryHandleKind;
using ugdr::gpu::ExportedCudaMemory;
using ugdr::worker::BackendCompletion;
using ugdr::worker::BackendRequest;
using ugdr::worker::DatagramResult;

class VmmBuffer {
  public:
    ~VmmBuffer() {
        release();
    }

    bool allocate(std::size_t bytes) {
        release();
        if (cuInit(0) != CUDA_SUCCESS) {
            return false;
        }
        CUdevice device = 0;
        if (cuDeviceGet(&device, 0) != CUDA_SUCCESS) {
            return false;
        }
        CUmemAllocationProp prop{};
        prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
        prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
        prop.location.id = device;
        prop.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;

        std::size_t granularity = 0;
        if (cuMemGetAllocationGranularity(&granularity, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM) !=
                CUDA_SUCCESS ||
            granularity == 0) {
            return false;
        }
        const std::size_t aligned = ((bytes + granularity - 1) / granularity) * granularity;
        if (cuMemCreate(&handle_, aligned, &prop, 0) != CUDA_SUCCESS) {
            return false;
        }
        if (cuMemAddressReserve(&ptr_, aligned, granularity, 0, 0) != CUDA_SUCCESS) {
            (void)cuMemRelease(handle_);
            handle_ = 0;
            return false;
        }
        if (cuMemMap(ptr_, aligned, 0, handle_, 0) != CUDA_SUCCESS) {
            (void)cuMemAddressFree(ptr_, aligned);
            (void)cuMemRelease(handle_);
            ptr_ = 0;
            handle_ = 0;
            return false;
        }
        CUmemAccessDesc access{};
        access.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
        access.location.id = device;
        access.flags = CU_MEM_ACCESS_FLAGS_PROT_READWRITE;
        if (cuMemSetAccess(ptr_, aligned, &access, 1) != CUDA_SUCCESS) {
            release();
            return false;
        }
        size_ = aligned;
        return true;
    }

    void release() {
        if (ptr_ != 0) {
            (void)cuMemUnmap(ptr_, size_);
            (void)cuMemAddressFree(ptr_, size_);
            ptr_ = 0;
        }
        if (handle_ != 0) {
            (void)cuMemRelease(handle_);
            handle_ = 0;
        }
        size_ = 0;
    }

    [[nodiscard]] void *data() const noexcept {
        return reinterpret_cast<void *>(ptr_);
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

  private:
    CUmemGenericAllocationHandle handle_ = 0;
    CUdeviceptr ptr_ = 0;
    std::size_t size_ = 0;
};

bool run_and_drain(CopyEngineCopyBackend &backend, const std::vector<BackendRequest> &requests) {
    std::size_t submitted = 0;
    std::size_t completed = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (completed < requests.size()) {
        if (submitted < requests.size()) {
            submitted +=
                backend.try_submit_batch(requests.data() + submitted, requests.size() - submitted);
            if (!backend.flush_submissions()) {
                return false;
            }
        }
        std::array<BackendCompletion, 64> batch{};
        const std::size_t count = backend.try_pop_completion_batch(batch.data(), batch.size());
        for (std::size_t index = 0; index < count; ++index) {
            if (batch[index].result != DatagramResult::success) {
                return false;
            }
        }
        completed += count;
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    int device_count = 0;
    if (cudaGetDeviceCount(&device_count) != cudaSuccess || device_count <= 0) {
        (void)cudaGetLastError();
        return 77;
    }

    CopyEngineMemoryBackend memory_backend(0U);
    if (memory_backend.initialization_status() != 0) {
        return 77;
    }

    constexpr std::size_t kBufferBytes = 4 * 1024 * 1024;
    VmmBuffer source_buf;
    VmmBuffer target_buf;
    if (!source_buf.allocate(kBufferBytes) || !target_buf.allocate(kBufferBytes)) {
        return 77;
    }

    std::vector<std::uint8_t> source_host(kBufferBytes);
    std::vector<std::uint8_t> observed(kBufferBytes, 0);
    for (std::size_t idx = 0; idx < source_host.size(); ++idx) {
        source_host[idx] = static_cast<std::uint8_t>((idx * 131U + 17U) & 0xFFU);
    }
    if (cudaMemcpy(source_buf.data(), source_host.data(), source_host.size(),
                   cudaMemcpyHostToDevice) != cudaSuccess ||
        cudaMemset(target_buf.data(), 0, kBufferBytes) != cudaSuccess ||
        cudaDeviceSynchronize() != cudaSuccess) {
        return 1;
    }

    ExportedCudaMemory exported_source;
    ExportedCudaMemory exported_target;
    if (ugdr::gpu::export_cuda_memory(source_buf.data(), kBufferBytes, &exported_source) != 0 ||
        ugdr::gpu::export_cuda_memory(target_buf.data(), kBufferBytes, &exported_target) != 0) {
        ugdr::gpu::close_exported_cuda_memory(&exported_source);
        ugdr::gpu::close_exported_cuda_memory(&exported_target);
        return 2;
    }
    if (exported_source.handle_kind != CudaMemoryHandleKind::vmm_posix_fd ||
        exported_target.handle_kind != CudaMemoryHandleKind::vmm_posix_fd) {
        ugdr::gpu::close_exported_cuda_memory(&exported_source);
        ugdr::gpu::close_exported_cuda_memory(&exported_target);
        return 3;
    }

    CudaIpcMapping source_mapping;
    CudaIpcMapping target_mapping;
    const int open_src = memory_backend.open(exported_source, &source_mapping);
    const int open_dst = memory_backend.open(exported_target, &target_mapping);
    ugdr::gpu::close_exported_cuda_memory(&exported_source);
    ugdr::gpu::close_exported_cuda_memory(&exported_target);
    if (open_src != 0 || open_dst != 0) {
        return 4;
    }

    CopyEngineCopyBackend backend;
    CopyEngineCopyBackendConfig config;
    config.device_ordinal = 0;
    config.channel_count = 2;
    config.external_context = memory_backend.context();
    if (backend.start(config) != 0) {
        (void)memory_backend.close(target_mapping);
        (void)memory_backend.close(source_mapping);
        return 5;
    }

    int exit_code = 0;
    std::uint64_t parent_id = 1;

    // 1. Test 1, 63, 64, and 65 x 8 KiB payloads (exercises multi-PCE striping + batch boundaries)
    for (const std::size_t payload_count :
         {std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{65}}) {
        constexpr std::uint32_t kPayloadBytes = 8192U;
        const std::size_t total_bytes = payload_count * kPayloadBytes;
        if (cudaMemset(target_buf.data(), 0, total_bytes) != cudaSuccess ||
            cudaDeviceSynchronize() != cudaSuccess) {
            exit_code = 10;
            break;
        }
        std::vector<BackendRequest> requests;
        requests.reserve(payload_count);
        const std::uint64_t pid = parent_id++;
        for (std::uint32_t idx = 0; idx < payload_count; ++idx) {
            const std::uint64_t offset = static_cast<std::uint64_t>(idx) * kPayloadBytes;
            requests.push_back(BackendRequest{
                pid, total_bytes, offset, source_mapping.daemon_base_address + offset,
                target_mapping.daemon_base_address + offset, kPayloadBytes, idx,
                static_cast<std::uint32_t>(payload_count)});
        }
        if (!run_and_drain(backend, requests) ||
            cudaMemcpy(observed.data(), target_buf.data(), total_bytes, cudaMemcpyDeviceToHost) !=
                cudaSuccess ||
            !std::equal(source_host.begin(), source_host.begin() + total_bytes, observed.begin())) {
            exit_code = 11;
            break;
        }
    }

    // 2. Test unaligned cross-stripe offset (4096 + 8192 crosses 32 KiB boundary)
    if (exit_code == 0) {
        constexpr std::size_t kUnalignedOffset = 4096;
        constexpr std::size_t kCount = 16;
        constexpr std::uint32_t kChunk = 8192U;
        const std::size_t total_bytes = kCount * kChunk;
        if (cudaMemset(target_buf.data(), 0, kUnalignedOffset + total_bytes) != cudaSuccess ||
            cudaDeviceSynchronize() != cudaSuccess) {
            exit_code = 12;
        } else {
            std::vector<BackendRequest> requests;
            const std::uint64_t pid = parent_id++;
            for (std::uint32_t idx = 0; idx < kCount; ++idx) {
                const std::uint64_t offset = static_cast<std::uint64_t>(idx) * kChunk;
                requests.push_back(
                    BackendRequest{pid, total_bytes, offset,
                                   source_mapping.daemon_base_address + kUnalignedOffset + offset,
                                   target_mapping.daemon_base_address + kUnalignedOffset + offset,
                                   kChunk, idx, static_cast<std::uint32_t>(kCount)});
            }
            if (!run_and_drain(backend, requests) ||
                cudaMemcpy(observed.data(), target_buf.data(), kUnalignedOffset + total_bytes,
                           cudaMemcpyDeviceToHost) != cudaSuccess ||
                !std::equal(source_host.begin() + kUnalignedOffset,
                            source_host.begin() + kUnalignedOffset + total_bytes,
                            observed.begin() + kUnalignedOffset)) {
                exit_code = 13;
            }
        }
    }

    // 3. Test 256-block random scatter-gather (2 MiB of 8 KiB blocks)
    if (exit_code == 0) {
        constexpr std::size_t kBlockBytes = 8192;
        constexpr std::size_t kBlocks = 256;
        std::vector<std::uint32_t> src_perm(kBlocks);
        std::vector<std::uint32_t> dst_perm(kBlocks);
        std::iota(src_perm.begin(), src_perm.end(), 0U);
        std::iota(dst_perm.begin(), dst_perm.end(), 0U);
        std::mt19937 rng(0x12345678U);
        std::shuffle(src_perm.begin(), src_perm.end(), rng);
        std::shuffle(dst_perm.begin(), dst_perm.end(), rng);

        if (cudaMemset(target_buf.data(), 0, kBlocks * kBlockBytes) != cudaSuccess ||
            cudaDeviceSynchronize() != cudaSuccess) {
            exit_code = 14;
        } else {
            std::vector<BackendRequest> requests;
            requests.reserve(kBlocks);
            const std::uint64_t pid = parent_id++;
            for (std::uint32_t idx = 0; idx < kBlocks; ++idx) {
                const std::uint64_t src_off =
                    static_cast<std::uint64_t>(src_perm[idx]) * kBlockBytes;
                const std::uint64_t dst_off =
                    static_cast<std::uint64_t>(dst_perm[idx]) * kBlockBytes;
                requests.push_back(BackendRequest{
                    pid, kBlocks * kBlockBytes, static_cast<std::uint64_t>(idx) * kBlockBytes,
                    source_mapping.daemon_base_address + src_off,
                    target_mapping.daemon_base_address + dst_off, kBlockBytes, idx, kBlocks});
            }
            if (!run_and_drain(backend, requests) ||
                cudaMemcpy(observed.data(), target_buf.data(), kBlocks * kBlockBytes,
                           cudaMemcpyDeviceToHost) != cudaSuccess) {
                exit_code = 15;
            } else {
                for (std::size_t idx = 0; idx < kBlocks; ++idx) {
                    const std::size_t src_off =
                        static_cast<std::size_t>(src_perm[idx]) * kBlockBytes;
                    const std::size_t dst_off =
                        static_cast<std::size_t>(dst_perm[idx]) * kBlockBytes;
                    if (!std::equal(source_host.begin() + src_off,
                                    source_host.begin() + src_off + kBlockBytes,
                                    observed.begin() + dst_off)) {
                        exit_code = 16;
                        break;
                    }
                }
            }
        }
    }

    // 4. Test WAW parent ordering: parent A writes pattern A, parent B immediately overwrites
    // the exact same target region with pattern B; target must strictly end up with pattern B.
    if (exit_code == 0) {
        constexpr std::size_t kRegionBytes = 64 * 1024;
        constexpr std::uint32_t kChunk = 8192U;
        constexpr std::size_t kChunks = kRegionBytes / kChunk;
        std::vector<BackendRequest> requests;
        const std::uint64_t pid_a = parent_id++;
        const std::uint64_t pid_b = parent_id++;
        for (std::uint32_t idx = 0; idx < kChunks; ++idx) {
            const std::uint64_t off = static_cast<std::uint64_t>(idx) * kChunk;
            requests.push_back(
                BackendRequest{pid_a, kRegionBytes, off, source_mapping.daemon_base_address + off,
                               target_mapping.daemon_base_address + off, kChunk, idx, kChunks});
        }
        for (std::uint32_t idx = 0; idx < kChunks; ++idx) {
            const std::uint64_t off = static_cast<std::uint64_t>(idx) * kChunk;
            requests.push_back(BackendRequest{
                pid_b, kRegionBytes, off, source_mapping.daemon_base_address + kRegionBytes + off,
                target_mapping.daemon_base_address + off, kChunk, idx, kChunks});
        }
        if (!run_and_drain(backend, requests) ||
            cudaMemcpy(observed.data(), target_buf.data(), kRegionBytes, cudaMemcpyDeviceToHost) !=
                cudaSuccess ||
            !std::equal(source_host.begin() + kRegionBytes, source_host.begin() + 2 * kRegionBytes,
                        observed.begin())) {
            exit_code = 17;
        }
    }

    if (backend.request_stop() != 0) {
        exit_code = exit_code == 0 ? 18 : exit_code;
    } else {
        while (backend.wait() == EAGAIN) {
            BackendCompletion ignored{};
            (void)backend.try_pop_completion(ignored);
        }
    }

    (void)memory_backend.close(target_mapping);
    (void)memory_backend.close(source_mapping);
    return exit_code;
}
