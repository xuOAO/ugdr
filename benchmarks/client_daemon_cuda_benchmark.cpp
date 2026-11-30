#include "control/qp.hpp"
#include "gpu/copy_engine.hpp"
#include "gpu/copy_engine_copy_backend.hpp"
#include "gpu/cuda_batch_copy_backend.hpp"
#include "gpu/cuda_ipc_memory.hpp"
#include "gpu/persistent_copy_backend.hpp"
#include "ipc/ipc.hpp"
#include "ugdr/api.hpp"
#include "worker/local_transport.hpp"
#include "worker/worker.hpp"

#include <cuda.h>
#include <cuda_runtime_api.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kPayloadBytes = 8 * 1024;
constexpr std::uint32_t kSinglePayloadWrBytes = 8 * 1024;
constexpr std::uint32_t kLatencyLargeWrBytes = 64 * 1024;
constexpr std::uint32_t kMaxWrBytes = 64 * 1024 * 1024;
constexpr std::size_t kQueueDepth = 64;
constexpr std::size_t kRequestCapacity = 512;
constexpr std::size_t kResponseCapacity = kQueueDepth;
constexpr std::size_t kBackendCapacity = 1024;
constexpr std::uint64_t kDefaultWarmupBytes = UINT64_C(512) * 1024 * 1024;
constexpr std::uint64_t kDefaultMeasuredBytes = UINT64_C(4) * 1024 * 1024 * 1024;
constexpr std::uint64_t kDefaultLatencyWarmup = 100;
constexpr std::uint64_t kDefaultLatencyIterations = 5000;
constexpr std::uint64_t kDefaultMaxBatchDelayNanoseconds = 50'000;
constexpr std::chrono::seconds kCompletionTimeout{30};
constexpr std::uint64_t kControlPollInterval = 1024;
constexpr std::uint64_t kDeadlineCheckInterval = UINT64_C(1) << 20U;
constexpr std::array<std::uint32_t, 14> kBandwidthWrSizes{
    8 * 1024,        16 * 1024,        32 * 1024,        64 * 1024,       128 * 1024,
    256 * 1024,      512 * 1024,       1024 * 1024,      2 * 1024 * 1024, 4 * 1024 * 1024,
    8 * 1024 * 1024, 16 * 1024 * 1024, 32 * 1024 * 1024, 64 * 1024 * 1024};

enum class BackendKind {
    persistent,
    cuda_batch,
    copy_engine,
};

const char *backend_name(BackendKind backend) {
    switch (backend) {
    case BackendKind::cuda_batch:
        return "cuda-batch";
    case BackendKind::copy_engine:
        return "copy-engine";
    case BackendKind::persistent:
    default:
        return "persistent";
    }
}

std::size_t backend_batch_size(BackendKind backend) {
    switch (backend) {
    case BackendKind::cuda_batch:
        return ugdr::gpu::kCudaBatchCopyBackendMaxBatch;
    case BackendKind::copy_engine:
        return ugdr::gpu::kCopyEngineCopyBackendMaxBatch;
    case BackendKind::persistent:
    default:
        return ugdr::gpu::kPersistentCudaCopyBackendHostBatch;
    }
}

std::size_t backend_slot_count(BackendKind backend) {
    switch (backend) {
    case BackendKind::cuda_batch:
        return ugdr::gpu::kCudaBatchCopyBackendSlotCount;
    case BackendKind::copy_engine:
        return ugdr::gpu::kCopyEngineCopyBackendDefaultSlots;
    case BackendKind::persistent:
    default:
        return 0;
    }
}

std::size_t backend_queue_capacity(BackendKind backend) {
    switch (backend) {
    case BackendKind::cuda_batch:
        return ugdr::gpu::kCudaBatchCopyBackendPendingCapacity;
    case BackendKind::copy_engine:
        return ugdr::gpu::kCopyEngineCopyBackendPendingCapacity;
    case BackendKind::persistent:
    default:
        return kBackendCapacity;
    }
}

class ClientVmmAllocation {
  public:
    ~ClientVmmAllocation() {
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
        if (cuMemGetAllocationGranularity(&granularity, &prop,
                                          CU_MEM_ALLOC_GRANULARITY_MINIMUM) != CUDA_SUCCESS ||
            granularity == 0) {
            return false;
        }
        const std::size_t aligned = ((bytes + granularity - 1) / granularity) * granularity;
        CUmemGenericAllocationHandle handle = 0;
        if (cuMemCreate(&handle, aligned, &prop, 0) != CUDA_SUCCESS) {
            return false;
        }
        CUdeviceptr ptr = 0;
        if (cuMemAddressReserve(&ptr, aligned, granularity, 0, 0) != CUDA_SUCCESS) {
            (void)cuMemRelease(handle);
            return false;
        }
        if (cuMemMap(ptr, aligned, 0, handle, 0) != CUDA_SUCCESS) {
            (void)cuMemAddressFree(ptr, aligned);
            (void)cuMemRelease(handle);
            return false;
        }
        CUmemAccessDesc access{};
        access.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
        access.location.id = device;
        access.flags = CU_MEM_ACCESS_FLAGS_PROT_READWRITE;
        if (cuMemSetAccess(ptr, aligned, &access, 1) != CUDA_SUCCESS) {
            (void)cuMemUnmap(ptr, aligned);
            (void)cuMemAddressFree(ptr, aligned);
            (void)cuMemRelease(handle);
            return false;
        }
        handle_ = handle;
        ptr_ = ptr;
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

  private:
    CUmemGenericAllocationHandle handle_ = 0;
    CUdeviceptr ptr_ = 0;
    std::size_t size_ = 0;
};

struct Options {
    std::uint64_t warmup_batches = 0;
    std::uint64_t bandwidth_batches = 0;
    std::uint64_t latency_warmup = kDefaultLatencyWarmup;
    std::uint64_t latency_iterations = kDefaultLatencyIterations;
    std::uint64_t max_batch_delay_nanoseconds = kDefaultMaxBatchDelayNanoseconds;
    std::uint32_t wr_bytes = 0;
    std::size_t copy_engine_channels = ugdr::gpu::kCopyEngineCopyBackendDefaultChannels;
    BackendKind backend = BackendKind::persistent;
    std::string daemon_path;
};

struct BandwidthResult {
    std::uint32_t wr_bytes = 0;
    std::uint64_t warmup_batches = 0;
    std::uint64_t measured_batches = 0;
    double warmup_seconds = 0.0;
    double elapsed_seconds = 0.0;
};

struct LatencyResult {
    std::uint32_t wr_bytes = 0;
    double elapsed_seconds = 0.0;
    std::vector<double> samples_us;
};

class ClientDaemonDataService final : public ugdr::control::ControlService {
  public:
    ClientDaemonDataService(BackendKind backend_kind, std::uint64_t max_batch_delay_nanoseconds,
                            std::size_t copy_engine_channels)
        : cuda_memory_backend_(backend_kind == BackendKind::copy_engine
                                   ? nullptr
                                   : std::make_unique<ugdr::gpu::RuntimeCudaIpcMemoryBackend>()),
          copy_engine_memory_backend_(backend_kind == BackendKind::copy_engine
                                          ? std::make_unique<ugdr::gpu::CopyEngineMemoryBackend>(0U)
                                          : nullptr),
          memory_backend_(
              backend_kind == BackendKind::copy_engine
                  ? static_cast<ugdr::gpu::CudaIpcMemoryBackend *>(
                        copy_engine_memory_backend_.get())
                  : static_cast<ugdr::gpu::CudaIpcMemoryBackend *>(cuda_memory_backend_.get())),
          service_(*memory_backend_), transport_(kRequestCapacity, kResponseCapacity),
          backend_kind_(backend_kind),
          backend_(backend_kind == BackendKind::cuda_batch
                       ? static_cast<ugdr::worker::CopyBackend *>(&cuda_batch_backend_)
                       : (backend_kind == BackendKind::copy_engine
                              ? static_cast<ugdr::worker::CopyBackend *>(&copy_engine_backend_)
                              : static_cast<ugdr::worker::CopyBackend *>(&persistent_backend_))),
          max_batch_delay_nanoseconds_(max_batch_delay_nanoseconds),
          copy_engine_channels_(copy_engine_channels) {
    }

    [[nodiscard]] int memory_initialization_status() const noexcept {
        return backend_kind_ == BackendKind::copy_engine
                   ? copy_engine_memory_backend_->initialization_status()
                   : cuda_memory_backend_->initialization_status();
    }

    ugdr::control::ControlServiceResult
    handle(ugdr::ipc::SessionId session_id, ugdr::control::DecodedControlRequest request) override {
        const auto method = static_cast<ugdr::control::ControlMethod>(request.value.method);
        ugdr::gpu::ExportedCudaMemory source_registration;
        const bool registering_stage_buffer =
            method == ugdr::control::ControlMethod::register_mr &&
            request.value.access == ugdr::control::kAccessLocalWrite &&
            ugdr::control::decode_mr_registration(request.value.opaque, request.value.length,
                                                  &source_registration) == 0;
        const std::uint64_t registration_pd = request.value.object_identity;
        auto result = service_.handle(session_id, std::move(request));
        if (result.response.status == 0 && registering_stage_buffer) {
            ugdr::control::MrRegistrationResult registration_result;
            std::uint64_t daemon_address = 0;
            if (ugdr::control::decode_mr_registration_result(result.response.opaque,
                                                             &registration_result) != 0 ||
                service_.resolve_lkey(session_id, registration_pd, registration_result.lkey,
                                      source_registration.client_address,
                                      source_registration.length, &daemon_address) != 0) {
                backend_status_ = EPROTO;
            } else {
                stage_buffer_base_ = daemon_address;
                stage_buffer_bytes_ = source_registration.length;
            }
        }
        if (result.response.status == 0 && method == ugdr::control::ControlMethod::connect_qp) {
            ++connected_qps_;
            make_workers_if_ready();
        }
        return result;
    }

    void on_disconnect(ugdr::ipc::SessionId session_id) noexcept override {
        service_.on_disconnect(session_id);
    }

    void progress() {
        if (service_.qp_count() == 0) {
            progress_backend_shutdown();
            return;
        }
        if (!workers_ready()) {
            return;
        }
        (void)requester_->progress_once();
        (void)responder_->progress_once();
        (void)responder_->progress_once();
        (void)requester_->progress_once();
    }

    [[nodiscard]] bool workers_ready() const noexcept {
        return requester_ != nullptr && responder_ != nullptr;
    }

    [[nodiscard]] bool finished() const noexcept {
        return backend_status_ == 0 &&
               backend_stopped() &&
               workers_ready() && service_.qp_count() == 0 && service_.cq_count() == 0 &&
               service_.mr_count() == 0 && service_.pd_count() == 0 &&
               service_.context_count() == 0;
    }

    [[nodiscard]] int status() const noexcept {
        return backend_status_;
    }

    void print_backend_metrics() const {
        if (backend_kind_ == BackendKind::copy_engine) {
            const std::uint64_t batches = copy_engine_backend_.submitted_batches();
            const double occupancy =
                batches == 0
                    ? 0.0
                    : static_cast<double>(copy_engine_backend_.submitted_payloads()) /
                          static_cast<double>(batches * ugdr::gpu::kCopyEngineCopyBackendMaxBatch);
            std::printf(
                "benchmark=client_daemon_cuda_e2e phase=backend_metrics backend=copy-engine "
                "batch_size=%zu slot_count=%zu active_channels=%zu submitted_batches=%llu "
                "submitted_payloads=%llu batch_occupancy=%.6f doorbell_rings=%llu "
                "semaphore_polls=%llu profile_sm_active=0.000 profile_copy_engine=userspace_rm\n",
                ugdr::gpu::kCopyEngineCopyBackendMaxBatch,
                ugdr::gpu::kCopyEngineCopyBackendDefaultSlots,
                copy_engine_backend_.active_channels(),
                static_cast<unsigned long long>(copy_engine_backend_.submitted_batches()),
                static_cast<unsigned long long>(copy_engine_backend_.submitted_payloads()),
                occupancy, static_cast<unsigned long long>(copy_engine_backend_.doorbell_rings()),
                static_cast<unsigned long long>(copy_engine_backend_.semaphore_polls()));
            std::fflush(stdout);
            return;
        }
        if (backend_kind_ != BackendKind::cuda_batch) {
            std::printf(
                "benchmark=client_daemon_cuda_e2e phase=backend_metrics backend=persistent "
                "batch_size=%zu slot_count=0 profile_sm_active=external "
                "profile_copy_engine=external\n",
                ugdr::gpu::kPersistentCudaCopyBackendHostBatch);
            std::fflush(stdout);
            return;
        }
        const std::uint64_t batches = cuda_batch_backend_.submitted_batches();
        const double occupancy =
            batches == 0
                ? 0.0
                : static_cast<double>(cuda_batch_backend_.submitted_payloads()) /
                      static_cast<double>(batches * ugdr::gpu::kCudaBatchCopyBackendMaxBatch);
        std::printf(
            "benchmark=client_daemon_cuda_e2e phase=backend_metrics backend=cuda-batch "
            "batch_size=%zu slot_count=%zu submitted_batches=%llu submitted_payloads=%llu "
            "batch_occupancy=%.6f event_queries=%llu event_not_ready_queries=%llu "
            "profile_sm_active=external profile_copy_engine=external\n",
            ugdr::gpu::kCudaBatchCopyBackendMaxBatch,
            ugdr::gpu::kCudaBatchCopyBackendSlotCount,
            static_cast<unsigned long long>(cuda_batch_backend_.submitted_batches()),
            static_cast<unsigned long long>(cuda_batch_backend_.submitted_payloads()), occupancy,
            static_cast<unsigned long long>(cuda_batch_backend_.event_queries()),
            static_cast<unsigned long long>(cuda_batch_backend_.event_not_ready_queries()));
        std::fflush(stdout);
    }

  private:
    void make_workers_if_ready() {
        if (connected_qps_ < 2 || workers_ready()) {
            return;
        }
        std::array<std::uint32_t, 2> qp_nums{};
        std::size_t found = 0;
        for (std::uint32_t qp_num = 1; found < qp_nums.size() && qp_num < 32; ++qp_num) {
            ugdr::control::WorkerQpView view;
            if (service_.worker_qp_view(qp_num, &view) == 0) {
                qp_nums[found++] = qp_num;
            }
        }
        if (found != qp_nums.size()) {
            return;
        }
        if (stage_buffer_base_ == 0 || stage_buffer_bytes_ < kMaxWrBytes) {
            backend_status_ = EINVAL;
            return;
        }
        if (backend_kind_ == BackendKind::cuda_batch) {
            ugdr::gpu::CudaBatchCopyBackendConfig config;
            config.device_ordinal = 0;
            backend_status_ = cuda_batch_backend_.start(config);
        } else if (backend_kind_ == BackendKind::copy_engine) {
            ugdr::gpu::CopyEngineCopyBackendConfig config;
            config.device_ordinal = 0;
            config.channel_count = copy_engine_channels_;
            config.external_context = copy_engine_memory_backend_->context();
            backend_status_ = copy_engine_backend_.start(config);
        } else {
            ugdr::gpu::PersistentCudaCopyBackendConfig config;
            config.device_ordinal = 0;
            config.stage_buffer_base = stage_buffer_base_;
            config.stage_buffer_bytes = stage_buffer_bytes_;
            config.queue_capacity = kBackendCapacity;
            config.host_batch = ugdr::gpu::kPersistentCudaCopyBackendHostBatch;
            config.max_batch_delay_nanoseconds = max_batch_delay_nanoseconds_;
            backend_status_ = persistent_backend_.start(config);
        }
        if (backend_status_ != 0) {
            return;
        }
        requester_ = std::make_unique<ugdr::worker::LoopWorker>(
            service_, qp_nums[0], transport_, *backend_, ugdr::worker::LoopWorkerRole::requester,
            kPayloadBytes);
        responder_ = std::make_unique<ugdr::worker::LoopWorker>(
            service_, qp_nums[1], transport_, *backend_, ugdr::worker::LoopWorkerRole::responder,
            kPayloadBytes);
    }

    void progress_backend_shutdown() {
        if (backend_accepting()) {
            backend_status_ = backend_kind_ == BackendKind::cuda_batch
                                  ? cuda_batch_backend_.request_stop()
                                  : (backend_kind_ == BackendKind::copy_engine
                                         ? copy_engine_backend_.request_stop()
                                         : persistent_backend_.request_stop());
            if (backend_status_ != 0) {
                return;
            }
        }
        if (!backend_draining()) {
            return;
        }
        std::array<ugdr::worker::BackendCompletion, ugdr::gpu::kPersistentCudaCopyBackendHostBatch>
            completions{};
        while (backend_->try_pop_completion_batch(completions.data(), completions.size()) != 0) {
        }
        const int status = backend_kind_ == BackendKind::cuda_batch
                               ? cuda_batch_backend_.wait()
                               : (backend_kind_ == BackendKind::copy_engine
                                      ? copy_engine_backend_.wait()
                                      : persistent_backend_.wait());
        if (status != 0 && status != EAGAIN) {
            backend_status_ = status;
        }
    }

    [[nodiscard]] bool backend_stopped() const noexcept {
        if (backend_kind_ == BackendKind::cuda_batch) {
            return cuda_batch_backend_.state() == ugdr::gpu::CudaBatchCopyBackendState::stopped;
        }
        if (backend_kind_ == BackendKind::copy_engine) {
            return copy_engine_backend_.state() == ugdr::gpu::CopyEngineCopyBackendState::stopped;
        }
        return persistent_backend_.state() == ugdr::gpu::PersistentCudaCopyBackendState::stopped;
    }

    [[nodiscard]] bool backend_accepting() const noexcept {
        if (backend_kind_ == BackendKind::cuda_batch) {
            return cuda_batch_backend_.state() == ugdr::gpu::CudaBatchCopyBackendState::accepting;
        }
        if (backend_kind_ == BackendKind::copy_engine) {
            return copy_engine_backend_.state() == ugdr::gpu::CopyEngineCopyBackendState::accepting;
        }
        return persistent_backend_.state() == ugdr::gpu::PersistentCudaCopyBackendState::accepting;
    }

    [[nodiscard]] bool backend_draining() const noexcept {
        if (backend_kind_ == BackendKind::cuda_batch) {
            return cuda_batch_backend_.state() == ugdr::gpu::CudaBatchCopyBackendState::draining;
        }
        if (backend_kind_ == BackendKind::copy_engine) {
            return copy_engine_backend_.state() == ugdr::gpu::CopyEngineCopyBackendState::draining;
        }
        return persistent_backend_.state() == ugdr::gpu::PersistentCudaCopyBackendState::draining;
    }

    std::unique_ptr<ugdr::gpu::RuntimeCudaIpcMemoryBackend> cuda_memory_backend_;
    std::unique_ptr<ugdr::gpu::CopyEngineMemoryBackend> copy_engine_memory_backend_;
    ugdr::gpu::CudaIpcMemoryBackend *memory_backend_ = nullptr;
    ugdr::control::QpService service_;
    ugdr::worker::LocalTransport transport_;
    BackendKind backend_kind_ = BackendKind::persistent;
    ugdr::gpu::PersistentCudaCopyBackend persistent_backend_;
    ugdr::gpu::CudaBatchCopyBackend cuda_batch_backend_;
    ugdr::gpu::CopyEngineCopyBackend copy_engine_backend_;
    ugdr::worker::CopyBackend *backend_ = nullptr;
    std::uint64_t max_batch_delay_nanoseconds_ = 0;
    std::size_t copy_engine_channels_ = ugdr::gpu::kCopyEngineCopyBackendDefaultChannels;
    int connected_qps_ = 0;
    int backend_status_ = 0;
    std::uint64_t stage_buffer_base_ = 0;
    std::uint64_t stage_buffer_bytes_ = 0;
    std::unique_ptr<ugdr::worker::LoopWorker> requester_;
    std::unique_ptr<ugdr::worker::LoopWorker> responder_;
};

int child_main(const std::string &socket_path, int ready_fd, BackendKind backend,
               std::uint64_t max_batch_delay_nanoseconds, std::size_t copy_engine_channels) {
    ClientDaemonDataService data(backend, max_batch_delay_nanoseconds, copy_engine_channels);
    if (data.memory_initialization_status() != 0) {
        const char skipped = 's';
        if (::write(ready_fd, &skipped, 1) != 1) {
            return 19;
        }
        return 77;
    }
    ugdr::control::ControlIpcHandler handler(data);
    ugdr::ipc::IpcServer server(handler);
    if (server.start(socket_path) != 0) {
        return 20;
    }
    const char ready = 'r';
    if (::write(ready_fd, &ready, 1) != 1) {
        return 21;
    }

    std::uint64_t progress_cycles = 0;
    const auto deadline = Clock::now() + std::chrono::minutes(2);
    while (true) {
        const bool poll_control =
            !data.workers_ready() || (progress_cycles & (kControlPollInterval - 1)) == 0;
        if (poll_control && server.poll_once(data.workers_ready() ? 0 : 10) != 0) {
            return 22;
        }
        data.progress();
        if (data.status() != 0) {
            return 23;
        }
        if (data.finished()) {
            data.print_backend_metrics();
            return 0;
        }
        ++progress_cycles;
        if ((progress_cycles & (kDeadlineCheckInterval - 1)) == 0 && Clock::now() >= deadline) {
            return 24;
        }
    }
}

int initialize(ugdr_qp *qp) {
    ugdr_qp_attr attributes{};
    attributes.qp_state = UGDR_QPS_INIT;
    attributes.cur_qp_state = UGDR_QPS_RESET;
    attributes.qp_access_flags = UGDR_ACCESS_REMOTE_WRITE;
    return ugdr_modify_qp(qp, &attributes,
                          UGDR_QP_STATE | UGDR_QP_CUR_STATE | UGDR_QP_ACCESS_FLAGS);
}

int connect(ugdr_qp *qp, std::uint32_t remote_qp_num) {
    const ugdr_qp_conn_info remote{remote_qp_num};
    ugdr_qp_attr retry{};
    retry.timeout = 1;
    retry.retry_cnt = 1;
    retry.rnr_retry = 1;
    retry.min_rnr_timer = 1;
    constexpr int mask =
        UGDR_QP_TIMEOUT | UGDR_QP_RETRY_CNT | UGDR_QP_RNR_RETRY | UGDR_QP_MIN_RNR_TIMER;
    return ugdr_connect_qp(qp, &remote, &retry, mask);
}

class SendBatch {
  public:
    SendBatch(void *source, std::uint32_t lkey, void *target, std::uint32_t rkey)
        : source_(reinterpret_cast<std::uint64_t>(source)), lkey_(lkey),
          target_(reinterpret_cast<std::uint64_t>(target)), rkey_(rkey) {
    }

    ugdr_send_wr *prepare(std::uint64_t first_wr_id, std::size_t count, std::uint32_t wr_bytes) {
        for (std::size_t index = 0; index < count; ++index) {
            sges_[index] = {source_, wr_bytes, lkey_};
            ugdr_send_wr &wr = wrs_[index];
            wr = {};
            wr.wr_id = first_wr_id + index;
            wr.next = index + 1 == count ? nullptr : &wrs_[index + 1];
            wr.sg_list = &sges_[index];
            wr.num_sge = 1;
            wr.opcode = UGDR_WR_RDMA_WRITE;
            wr.send_flags = index + 1 == count ? UGDR_SEND_SIGNALED : 0;
            wr.wr.rdma.remote_addr = target_;
            wr.wr.rdma.rkey = rkey_;
        }
        return wrs_.data();
    }

  private:
    std::uint64_t source_ = 0;
    std::uint32_t lkey_ = 0;
    std::uint64_t target_ = 0;
    std::uint32_t rkey_ = 0;
    std::array<ugdr_sge, kQueueDepth> sges_{};
    std::array<ugdr_send_wr, kQueueDepth> wrs_{};
};

bool poll_completion(ugdr_cq *cq, std::uint64_t expected_wr_id) {
    const auto deadline = Clock::now() + kCompletionTimeout;
    std::uint64_t empty_polls = 0;
    while (true) {
        ugdr_wc completion{};
        const int count = ugdr_poll_cq(cq, 1, &completion);
        if (count < 0) {
            return false;
        }
        if (count == 1) {
            return completion.wr_id == expected_wr_id && completion.status == UGDR_WC_SUCCESS &&
                   completion.opcode == UGDR_WC_RDMA_WRITE;
        }
        ++empty_polls;
        if ((empty_polls & (kDeadlineCheckInterval - 1)) == 0 && Clock::now() >= deadline) {
            return false;
        }
    }
}

bool run_bandwidth_batches(ugdr_qp *qp, ugdr_cq *cq, SendBatch &batch, std::uint32_t wr_bytes,
                           std::uint64_t batch_count, std::uint64_t *next_wr_id,
                           double *elapsed_seconds) {
    const auto start = Clock::now();
    for (std::uint64_t batch_index = 0; batch_index < batch_count; ++batch_index) {
        const std::uint64_t first_wr_id = *next_wr_id;
        ugdr_send_wr *const first = batch.prepare(first_wr_id, kQueueDepth, wr_bytes);
        ugdr_send_wr *bad = nullptr;
        if (ugdr_post_send(qp, first, &bad) != 0 || bad != nullptr ||
            !poll_completion(cq, first_wr_id + kQueueDepth - 1)) {
            return false;
        }
        *next_wr_id += kQueueDepth;
    }
    *elapsed_seconds = std::chrono::duration<double>(Clock::now() - start).count();
    return true;
}

std::uint64_t batches_for_target_bytes(std::uint64_t target_bytes, std::uint32_t wr_bytes) {
    const std::uint64_t bytes_per_batch = static_cast<std::uint64_t>(wr_bytes) * kQueueDepth;
    return std::max(UINT64_C(1), (target_bytes + bytes_per_batch - 1) / bytes_per_batch);
}

bool run_latency(ugdr_qp *qp, ugdr_cq *cq, SendBatch &batch, std::uint32_t wr_bytes,
                 std::uint64_t warmup, std::uint64_t iterations, std::uint64_t *next_wr_id,
                 LatencyResult *result) {
    result->wr_bytes = wr_bytes;
    result->samples_us.clear();
    result->samples_us.reserve(iterations);
    const std::uint64_t total = warmup + iterations;
    const auto phase_start = Clock::now();
    for (std::uint64_t index = 0; index < total; ++index) {
        const std::uint64_t wr_id = (*next_wr_id)++;
        ugdr_send_wr *const wr = batch.prepare(wr_id, 1, wr_bytes);
        ugdr_send_wr *bad = nullptr;
        const auto start = Clock::now();
        if (ugdr_post_send(qp, wr, &bad) != 0 || bad != nullptr || !poll_completion(cq, wr_id)) {
            return false;
        }
        if (index >= warmup) {
            result->samples_us.push_back(
                std::chrono::duration<double, std::micro>(Clock::now() - start).count());
        }
    }
    result->elapsed_seconds = std::chrono::duration<double>(Clock::now() - phase_start).count();
    std::sort(result->samples_us.begin(), result->samples_us.end());
    return result->samples_us.size() == iterations;
}

double percentile(const std::vector<double> &sorted, double quantile) {
    if (sorted.empty()) {
        return 0.0;
    }
    const double position = quantile * static_cast<double>(sorted.size() - 1);
    const auto lower = static_cast<std::size_t>(position);
    const auto upper = std::min(lower + 1, sorted.size() - 1);
    const double fraction = position - static_cast<double>(lower);
    return sorted[lower] + (sorted[upper] - sorted[lower]) * fraction;
}

bool parse_u64(const char *value, std::uint64_t *parsed) {
    if (value == nullptr || value[0] == '\0' || parsed == nullptr) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    const unsigned long long result = std::strtoull(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0') {
        return false;
    }
    *parsed = result;
    return true;
}

bool parse_options(int argc, char **argv, Options *options) {
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--help") {
            std::printf("usage: %s [--backend persistent|cuda-batch|copy-engine] "
                        "[--daemon PATH] [--channels N] "
                        "[--warmup-batches N] [--bandwidth-batches N] "
                        "[--latency-warmup N] [--latency-iterations N] "
                        "[--max-batch-delay-ns N] [--wr-bytes N]\n",
                        argv[0]);
            return false;
        }
        if (index + 1 >= argc) {
            return false;
        }
        const char *const raw_value = argv[++index];
        if (argument == "--daemon") {
            options->daemon_path = raw_value;
            continue;
        }
        if (argument == "--backend") {
            if (std::strcmp(raw_value, "persistent") == 0) {
                options->backend = BackendKind::persistent;
            } else if (std::strcmp(raw_value, "cuda-batch") == 0) {
                options->backend = BackendKind::cuda_batch;
            } else if (std::strcmp(raw_value, "copy-engine") == 0) {
                options->backend = BackendKind::copy_engine;
            } else {
                return false;
            }
            continue;
        }
        std::uint64_t value = 0;
        if (!parse_u64(raw_value, &value)) {
            return false;
        }
        if (argument == "--warmup-batches") {
            options->warmup_batches = value;
        } else if (argument == "--bandwidth-batches") {
            options->bandwidth_batches = value;
        } else if (argument == "--latency-warmup") {
            options->latency_warmup = value;
        } else if (argument == "--latency-iterations") {
            options->latency_iterations = value;
        } else if (argument == "--max-batch-delay-ns") {
            options->max_batch_delay_nanoseconds = value;
        } else if (argument == "--channels") {
            if (value == 0 || value > ugdr::gpu::kCopyEngineCopyBackendMaxChannels) {
                return false;
            }
            options->copy_engine_channels = static_cast<std::size_t>(value);
        } else if (argument == "--wr-bytes") {
            if (value < kPayloadBytes || value > kMaxWrBytes || value % kPayloadBytes != 0) {
                return false;
            }
            options->wr_bytes = static_cast<std::uint32_t>(value);
        } else {
            return false;
        }
    }
    return options->latency_iterations != 0 &&
           (options->backend != BackendKind::persistent || !options->daemon_path.empty());
}

void terminate_process(pid_t *process) {
    if (*process <= 0) {
        return;
    }
    (void)::kill(*process, SIGTERM);
    (void)::waitpid(*process, nullptr, 0);
    *process = -1;
}

int run_benchmark(const Options &options) {
    const auto process_start = Clock::now();
    char directory_template[] = "/tmp/ugdr-client-daemon-cuda-XXXXXX";
    char *const directory = ::mkdtemp(directory_template);
    if (directory == nullptr) {
        return 1;
    }
    const std::string socket_path = std::string(directory) + "/control.sock";
    std::array<int, 2> ready_pipe{};
    if (::pipe2(ready_pipe.data(), O_CLOEXEC) != 0) {
        (void)::rmdir(directory);
        return 2;
    }
    pid_t child = ::fork();
    if (child < 0) {
        (void)::close(ready_pipe[0]);
        (void)::close(ready_pipe[1]);
        (void)::rmdir(directory);
        return 3;
    }
    if (child == 0) {
        (void)::close(ready_pipe[0]);
        if (options.backend == BackendKind::persistent) {
            const std::string ready_fd = std::to_string(ready_pipe[1]);
            const std::string max_batch_delay =
                std::to_string(options.max_batch_delay_nanoseconds);
            if (::fcntl(ready_pipe[1], F_SETFD, 0) != 0 ||
                ::setenv("UGDR_DAEMON_READY_FD", ready_fd.c_str(), 1) != 0 ||
                ::setenv("UGDR_REQUIRE_CUDA", "1", 1) != 0 ||
                ::setenv("UGDR_MAX_BATCH_DELAY_NS", max_batch_delay.c_str(), 1) != 0) {
                std::_Exit(18);
            }
            ::execl(options.daemon_path.c_str(), options.daemon_path.c_str(), "--socket",
                    socket_path.c_str(), nullptr);
            std::_Exit(127);
        }
        const int result =
            child_main(socket_path, ready_pipe[1], options.backend,
                       options.max_batch_delay_nanoseconds, options.copy_engine_channels);
        (void)::close(ready_pipe[1]);
        std::_Exit(result);
    }
    (void)::close(ready_pipe[1]);
    char ready = 0;
    if (::read(ready_pipe[0], &ready, 1) != 1) {
        (void)::close(ready_pipe[0]);
        terminate_process(&child);
        (void)::rmdir(directory);
        return 4;
    }
    (void)::close(ready_pipe[0]);
    if (ready == 's') {
        int child_status = 0;
        (void)::waitpid(child, &child_status, 0);
        (void)::rmdir(directory);
        return 77;
    }
    if (ready != 'r' || ::setenv("UGDR_DAEMON_SOCKET", socket_path.c_str(), 1) != 0) {
        terminate_process(&child);
        (void)::rmdir(directory);
        return 5;
    }

    int result = 0;
    void *source = nullptr;
    void *target = nullptr;
    ClientVmmAllocation source_vmm;
    ClientVmmAllocation target_vmm;
    ugdr_context *context = nullptr;
    ugdr_pd *source_pd = nullptr;
    ugdr_pd *target_pd = nullptr;
    ugdr_mr *source_mr = nullptr;
    ugdr_mr *target_mr = nullptr;
    ugdr_cq *send_cq = nullptr;
    ugdr_cq *receive_cq = nullptr;
    ugdr_qp *requester = nullptr;
    ugdr_qp *responder = nullptr;
    std::vector<unsigned char> source_data(kMaxWrBytes);
    std::vector<unsigned char> observed(kMaxWrBytes);
    for (std::size_t index = 0; index < source_data.size(); ++index) {
        source_data[index] = static_cast<unsigned char>((index * 17 + 29) & 0xffU);
    }

    std::vector<BandwidthResult> bandwidth_results;
    LatencyResult latency_8k;
    LatencyResult latency_64k;
    cudaDeviceProp properties{};
    int runtime_version = 0;
    int driver_version = 0;
    do {
        bool buffers_allocated = false;
        if (options.backend == BackendKind::copy_engine) {
            buffers_allocated = source_vmm.allocate(kMaxWrBytes) && target_vmm.allocate(kMaxWrBytes);
            source = source_vmm.data();
            target = target_vmm.data();
        } else {
            buffers_allocated = cudaMalloc(&source, kMaxWrBytes) == cudaSuccess &&
                                cudaMalloc(&target, kMaxWrBytes) == cudaSuccess;
        }
        if (cudaGetDeviceProperties(&properties, 0) != cudaSuccess ||
            cudaRuntimeGetVersion(&runtime_version) != cudaSuccess ||
            cudaDriverGetVersion(&driver_version) != cudaSuccess || !buffers_allocated ||
            cudaMemcpy(source, source_data.data(), source_data.size(), cudaMemcpyHostToDevice) !=
                cudaSuccess ||
            cudaMemset(target, 0, kMaxWrBytes) != cudaSuccess ||
            cudaDeviceSynchronize() != cudaSuccess) {
            result = 77;
            break;
        }
        int device_count = 0;
        ugdr_device **devices = ugdr_get_device_list(&device_count);
        context = devices != nullptr && device_count == 1 ? ugdr_open_device(devices[0]) : nullptr;
        if (devices != nullptr) {
            ugdr_free_device_list(devices);
        }
        source_pd = context == nullptr ? nullptr : ugdr_alloc_pd(context);
        target_pd = context == nullptr ? nullptr : ugdr_alloc_pd(context);
        source_mr = source_pd == nullptr
                        ? nullptr
                        : ugdr_reg_mr(source_pd, source, kMaxWrBytes, UGDR_ACCESS_LOCAL_WRITE);
        target_mr = target_pd == nullptr
                        ? nullptr
                        : ugdr_reg_mr(target_pd, target, kMaxWrBytes,
                                      UGDR_ACCESS_LOCAL_WRITE | UGDR_ACCESS_REMOTE_WRITE);
        send_cq = context == nullptr
                      ? nullptr
                      : ugdr_create_cq(context, static_cast<int>(kQueueDepth), nullptr, nullptr, 0);
        receive_cq = context == nullptr ? nullptr : ugdr_create_cq(context, 1, nullptr, nullptr, 0);
        ugdr_qp_init_attr requester_attributes{
            send_cq, send_cq, static_cast<std::uint32_t>(kQueueDepth), 1, 1, 1, UGDR_QPT_RC, 0};
        ugdr_qp_init_attr responder_attributes{receive_cq, receive_cq, 1, 1, 1, 1, UGDR_QPT_RC, 0};
        requester =
            source_pd == nullptr ? nullptr : ugdr_create_qp(source_pd, &requester_attributes);
        responder =
            target_pd == nullptr ? nullptr : ugdr_create_qp(target_pd, &responder_attributes);
        ugdr_qp_conn_info requester_info{};
        ugdr_qp_conn_info responder_info{};
        if (source_mr == nullptr || target_mr == nullptr || send_cq == nullptr ||
            receive_cq == nullptr || requester == nullptr || responder == nullptr ||
            initialize(requester) != 0 || initialize(responder) != 0 ||
            ugdr_query_qp_conn_info(requester, &requester_info) != 0 ||
            ugdr_query_qp_conn_info(responder, &responder_info) != 0 ||
            connect(requester, responder_info.qp_num) != 0 ||
            connect(responder, requester_info.qp_num) != 0) {
            result = 6;
            break;
        }

        SendBatch batch(source, source_mr->lkey, target, target_mr->rkey);
        std::uint64_t next_wr_id = 1;
        const auto run_bandwidth_case = [&](std::uint32_t wr_bytes) {
            BandwidthResult measured;
            measured.wr_bytes = wr_bytes;
            measured.warmup_batches = options.warmup_batches == 0
                                          ? batches_for_target_bytes(kDefaultWarmupBytes, wr_bytes)
                                          : options.warmup_batches;
            measured.measured_batches =
                options.bandwidth_batches == 0
                    ? batches_for_target_bytes(kDefaultMeasuredBytes, wr_bytes)
                    : options.bandwidth_batches;
            const bool passed =
                run_bandwidth_batches(requester, send_cq, batch, wr_bytes, measured.warmup_batches,
                                      &next_wr_id, &measured.warmup_seconds) &&
                run_bandwidth_batches(requester, send_cq, batch, wr_bytes,
                                      measured.measured_batches, &next_wr_id,
                                      &measured.elapsed_seconds);
            bandwidth_results.push_back(measured);
            return passed;
        };
        bool bandwidth_passed = true;
        if (options.wr_bytes != 0) {
            bandwidth_passed = run_bandwidth_case(options.wr_bytes);
        } else {
            for (const std::uint32_t wr_bytes : kBandwidthWrSizes) {
                if (!run_bandwidth_case(wr_bytes)) {
                    bandwidth_passed = false;
                    break;
                }
            }
        }
        const std::uint32_t verification_bytes =
            options.wr_bytes == 0 ? kMaxWrBytes : std::max(options.wr_bytes, kLatencyLargeWrBytes);
        if (!bandwidth_passed ||
            !run_latency(requester, send_cq, batch, kSinglePayloadWrBytes, options.latency_warmup,
                         options.latency_iterations, &next_wr_id, &latency_8k) ||
            !run_latency(requester, send_cq, batch, kLatencyLargeWrBytes, options.latency_warmup,
                         options.latency_iterations, &next_wr_id, &latency_64k) ||
            cudaMemcpy(observed.data(), target, verification_bytes, cudaMemcpyDeviceToHost) !=
                cudaSuccess ||
            !std::equal(source_data.begin(), source_data.begin() + verification_bytes,
                        observed.begin())) {
            result = 7;
            break;
        }

        for (const BandwidthResult &bandwidth : bandwidth_results) {
            const std::uint64_t completed_wr = bandwidth.measured_batches * kQueueDepth;
            const std::uint64_t payloads_per_wr = bandwidth.wr_bytes / kPayloadBytes;
            const std::uint64_t completed_payloads = completed_wr * payloads_per_wr;
            const std::uint64_t logical_bytes = completed_wr * bandwidth.wr_bytes;
            const double parent_mwr =
                static_cast<double>(completed_wr) / bandwidth.elapsed_seconds / 1'000'000.0;
            const double payload_mtask =
                static_cast<double>(completed_payloads) / bandwidth.elapsed_seconds / 1'000'000.0;
            const double logical_gb =
                static_cast<double>(logical_bytes) / bandwidth.elapsed_seconds / 1'000'000'000.0;
            if (!std::isfinite(parent_mwr) || !std::isfinite(payload_mtask) ||
                !std::isfinite(logical_gb) || bandwidth.elapsed_seconds <= 0.0) {
                result = 8;
                break;
            }
            std::printf(
                "benchmark=client_daemon_cuda_e2e phase=bandwidth "
                "boundary=post_send_to_poll_cq backend=%s batch_size=%zu slot_count=%zu "
                "build_type=%s gpu_name=\"%s\" cuda_runtime=%d "
                "cuda_driver=%d l2_cache_bytes=%d wr_bytes=%u payload_bytes=%u "
                "payloads_per_wr=%llu "
                "queue_depth=%zu post_chain_length=%zu sq_consume_slots=1 cqe_per_batch=1 "
                "host_batch=%zu backend_queue_capacity=%zu control_poll_interval=%llu "
                "max_batch_delay_ns=%llu warmup_batches=%llu measured_batches=%llu "
                "completed_parent_wr=%llu completed_payload_tasks=%llu "
                "logical_payload_bytes=%llu warmup_seconds=%.6f elapsed_seconds=%.6f "
                "parent_MWR_per_s=%.6f payload_MTask_per_s=%.6f "
                "logical_payload_GB_per_s=%.6f correctness_passed=1\n",
                backend_name(options.backend), backend_batch_size(options.backend),
                backend_slot_count(options.backend), UGDR_BENCHMARK_BUILD_TYPE, properties.name,
                runtime_version, driver_version, properties.l2CacheSize, bandwidth.wr_bytes,
                kPayloadBytes, static_cast<unsigned long long>(payloads_per_wr), kQueueDepth,
                kQueueDepth, backend_batch_size(options.backend),
                backend_queue_capacity(options.backend),
                static_cast<unsigned long long>(kControlPollInterval),
                static_cast<unsigned long long>(options.max_batch_delay_nanoseconds),
                static_cast<unsigned long long>(bandwidth.warmup_batches),
                static_cast<unsigned long long>(bandwidth.measured_batches),
                static_cast<unsigned long long>(completed_wr),
                static_cast<unsigned long long>(completed_payloads),
                static_cast<unsigned long long>(logical_bytes), bandwidth.warmup_seconds,
                bandwidth.elapsed_seconds, parent_mwr, payload_mtask, logical_gb);
        }
        if (result != 0) {
            break;
        }

        for (const LatencyResult *latency : {&latency_8k, &latency_64k}) {
            const double average =
                std::accumulate(latency->samples_us.begin(), latency->samples_us.end(), 0.0) /
                latency->samples_us.size();
            std::printf(
                "benchmark=client_daemon_cuda_e2e phase=latency boundary=post_send_to_poll_cq "
                "backend=%s batch_size=%zu slot_count=%zu build_type=%s "
                "gpu_name=\"%s\" wr_bytes=%u payload_bytes=%u "
                "payloads_per_wr=%u queue_depth=1 post_chain_length=1 sq_consume_slots=1 "
                "cqe_per_wr=1 max_batch_delay_ns=%llu warmup=%llu iterations=%llu "
                "elapsed_seconds=%.6f samples=%zu latency_min_us=%.3f latency_max_us=%.3f "
                "latency_avg_us=%.3f latency_p50_us=%.3f latency_p99_us=%.3f "
                "latency_p99_9_us=%.3f correctness_passed=1\n",
                backend_name(options.backend), backend_batch_size(options.backend),
                backend_slot_count(options.backend), UGDR_BENCHMARK_BUILD_TYPE, properties.name, latency->wr_bytes, kPayloadBytes,
                (latency->wr_bytes + kPayloadBytes - 1) / kPayloadBytes,
                static_cast<unsigned long long>(options.max_batch_delay_nanoseconds),
                static_cast<unsigned long long>(options.latency_warmup),
                static_cast<unsigned long long>(options.latency_iterations),
                latency->elapsed_seconds, latency->samples_us.size(), latency->samples_us.front(),
                latency->samples_us.back(), average, percentile(latency->samples_us, 0.50),
                percentile(latency->samples_us, 0.99), percentile(latency->samples_us, 0.999));
        }
    } while (false);

    bool cleanup_ok = true;
    if (requester != nullptr) {
        cleanup_ok = ugdr_destroy_qp(requester) == 0 && cleanup_ok;
    }
    if (responder != nullptr) {
        cleanup_ok = ugdr_destroy_qp(responder) == 0 && cleanup_ok;
    }
    if (send_cq != nullptr) {
        cleanup_ok = ugdr_destroy_cq(send_cq) == 0 && cleanup_ok;
    }
    if (receive_cq != nullptr) {
        cleanup_ok = ugdr_destroy_cq(receive_cq) == 0 && cleanup_ok;
    }
    if (source_mr != nullptr) {
        cleanup_ok = ugdr_dereg_mr(source_mr) == 0 && cleanup_ok;
    }
    if (target_mr != nullptr) {
        cleanup_ok = ugdr_dereg_mr(target_mr) == 0 && cleanup_ok;
    }
    if (source_pd != nullptr) {
        cleanup_ok = ugdr_dealloc_pd(source_pd) == 0 && cleanup_ok;
    }
    if (target_pd != nullptr) {
        cleanup_ok = ugdr_dealloc_pd(target_pd) == 0 && cleanup_ok;
    }
    if (context != nullptr) {
        cleanup_ok = ugdr_close_device(context) == 0 && cleanup_ok;
    }
    if (options.backend == BackendKind::copy_engine) {
        source_vmm.release();
        target_vmm.release();
    } else {
        if (source != nullptr) {
            cleanup_ok = cudaFree(source) == cudaSuccess && cleanup_ok;
        }
        if (target != nullptr) {
            cleanup_ok = cudaFree(target) == cudaSuccess && cleanup_ok;
        }
    }
    (void)::unsetenv("UGDR_DAEMON_SOCKET");

    if (result == 0 && cleanup_ok) {
        if (options.backend == BackendKind::persistent && ::kill(child, SIGTERM) != 0) {
            result = 9;
        }
        int child_status = 0;
        if (::waitpid(child, &child_status, 0) != child || !WIFEXITED(child_status) ||
            WEXITSTATUS(child_status) != 0) {
            result = 9;
        }
        child = -1;
    } else {
        terminate_process(&child);
        if (result == 0) {
            result = 10;
        }
    }
    (void)::rmdir(directory);
    if (result == 0) {
        if (options.backend == BackendKind::persistent) {
            std::printf(
                "benchmark=client_daemon_cuda_e2e phase=backend_metrics backend=persistent "
                "daemon=official batch_size=%zu slot_count=0 profile_sm_active=external "
                "profile_copy_engine=external\n",
                ugdr::gpu::kPersistentCudaCopyBackendHostBatch);
        }
        rusage self_usage{};
        rusage child_usage{};
        if (::getrusage(RUSAGE_SELF, &self_usage) == 0 &&
            ::getrusage(RUSAGE_CHILDREN, &child_usage) == 0) {
            const auto seconds = [](const timeval &value) {
                return static_cast<double>(value.tv_sec) +
                       static_cast<double>(value.tv_usec) / 1'000'000.0;
            };
            const double user_seconds =
                seconds(self_usage.ru_utime) + seconds(child_usage.ru_utime);
            const double system_seconds =
                seconds(self_usage.ru_stime) + seconds(child_usage.ru_stime);
            const double wall_seconds =
                std::chrono::duration<double>(Clock::now() - process_start).count();
            const double cpu_percent =
                wall_seconds == 0.0 ? 0.0 : (user_seconds + system_seconds) / wall_seconds * 100.0;
            std::printf(
                "benchmark=client_daemon_cuda_e2e phase=process_metrics backend=%s "
                "cpu_user_seconds=%.6f cpu_system_seconds=%.6f wall_seconds=%.6f "
                "cpu_percent=%.3f\n",
                backend_name(options.backend), user_seconds, system_seconds, wall_seconds,
                cpu_percent);
        }
    }
    return result;
}

}  // namespace

int main(int argc, char **argv) {
    Options options;
    if (!parse_options(argc, argv, &options)) {
        return argc == 2 && std::strcmp(argv[1], "--help") == 0 ? 0 : 2;
    }
    return run_benchmark(options);
}
