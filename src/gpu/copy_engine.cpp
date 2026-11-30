#include "gpu/copy_engine.hpp"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <thread>

namespace ugdr::gpu {
namespace {

// NVIDIA Linux RM ioctl ABI (matching open-gpu-kernel-modules 570+/575+)
constexpr std::uint32_t kNvIoctlMagic = 'F';
constexpr std::uint32_t kNvIoctlBase = 200U;
constexpr std::uint32_t kNvEscCardInfo = kNvIoctlBase + 0U;
constexpr std::uint32_t kNvEscRegisterFd = kNvIoctlBase + 1U;
constexpr std::uint32_t kNvEscAttachGpusToFd = kNvIoctlBase + 12U;

constexpr std::uint32_t kNvEscRmFree = 0x29U;
constexpr std::uint32_t kNvEscRmControl = 0x2aU;
constexpr std::uint32_t kNvEscRmAlloc = 0x2bU;
constexpr std::uint32_t kNvEscRmMapMemory = 0x4eU;
constexpr std::uint32_t kNvEscRmMapMemoryDma = 0x57U;
constexpr std::uint32_t kNvEscRmUnmapMemoryDma = 0x58U;

constexpr std::uint32_t kNv01RootClient = 0x00000041U;
constexpr std::uint32_t kNv01MemorySystem = 0x0000003EU;
constexpr std::uint32_t kNv01MemoryLocalUser = 0x00000040U;
constexpr std::uint32_t kNv50MemoryVirtual = 0x000050A0U;
constexpr std::uint32_t kNv01Device0 = 0x00000080U;
constexpr std::uint32_t kNv20Subdevice0 = 0x00002080U;
constexpr std::uint32_t kFermiContextShareA = 0x00009067U;
constexpr std::uint32_t kFermiVaspaceA = 0x000090F1U;
constexpr std::uint32_t kKeplerChannelGroupA = 0x0000A06CU;
constexpr std::uint32_t kTuringUsermodeA = 0x0000C461U;
constexpr std::uint32_t kAmpereChannelGpfifoA = 0x0000C56FU;
constexpr std::uint32_t kAmpereDmaCopyA = 0x0000C6B5U;
constexpr std::uint32_t kAmpereDmaCopyB = 0x0000C7B5U;
constexpr std::uint32_t kHopperDmaCopyA = 0x0000C8B5U;

constexpr std::uint32_t kNva06cCtrlCmdGpfifoSchedule = 0xa06c0101U;
constexpr std::uint32_t kNva06cCtrlCmdBind = 0xa06c0102U;
constexpr std::uint32_t kNvc36fCtrlCmdGpfifoGetWorkSubmitToken = 0xc36f0108U;
constexpr std::uint32_t kNv0000CtrlCmdOsUnixImportObjectFromFd = 0x00003d06U;
constexpr std::uint32_t kNv0000CtrlOsUnixExportObjectTypeRm = 1U;

constexpr std::uint32_t kNvos32TypeImage = 0U;
constexpr std::uint32_t kNvos32TypeNotifier = 13U;
constexpr std::uint32_t kNvos32AllocFlagsVirtual = 0x00080000U;
constexpr std::uint32_t kNvos32AttrLocationVidmem = 0U;
constexpr std::uint32_t kNvos32AttrLocationPci = 1U;
constexpr std::uint32_t kNvos32AttrPhysicalityAllowNoncontiguous = 3U;
constexpr std::uint32_t kNvos32AttrCoherencyCached = 1U;
constexpr std::uint32_t kNvos32AttrCoherencyWriteCombine = 2U;

constexpr std::uint32_t kNvos46FlagsCacheSnoopEnable = 1U << 4U;
constexpr std::uint32_t kNvos46FlagsDmaOffsetFixedTrue = 1U << 15U;

constexpr std::uint64_t kVaAlignment = 0x200000ULL;
constexpr std::uint64_t kVramPageAlignment = 0x10000ULL;
constexpr std::uint64_t kHostPageAlignment = 0x1000ULL;
constexpr std::uint64_t kDoorbellMapBytes = 0x10000ULL;
constexpr std::uint32_t kDoorbellOffsetDwords = 0x90U / 4U;

constexpr std::uint32_t kSubchCe = 4U;
constexpr std::uint32_t kNvc56fSetObject = 0x0000U;
constexpr std::uint32_t kNvc7b5SetSemaphoreA = 0x0240U;
constexpr std::uint32_t kNvc7b5LaunchDma = 0x0300U;
constexpr std::uint32_t kNvc7b5OffsetInUpper = 0x0400U;
constexpr std::uint32_t kNvc7b5LineLengthIn = 0x0418U;

constexpr std::uint32_t kLaunchDmaCopyPipelined =
    (1U << 0U) | (1U << 7U) | (1U << 8U) | (0U << 9U) | (0U << 12U) | (0U << 13U) | (1U << 26U);
constexpr std::uint32_t kLaunchDmaCopyNonPipelined =
    (2U << 0U) | (1U << 7U) | (1U << 8U) | (0U << 9U) | (0U << 12U) | (0U << 13U) | (1U << 26U);
constexpr std::uint32_t kLaunchDmaSemaphoreReleaseSys =
    (0U << 0U) | (1U << 2U) | (0U << 25U) | (1U << 3U) | (1U << 26U);

struct NvPciInfo {
    std::uint32_t domain;
    std::uint8_t bus;
    std::uint8_t slot;
    std::uint8_t function;
    std::uint16_t vendor_id;
    std::uint16_t device_id;
};

struct alignas(8) NvIoctlCardInfo {
    std::uint8_t valid;
    std::uint8_t pad0[3];
    NvPciInfo pci_info;
    std::uint32_t gpu_id;
    std::uint16_t interrupt_line;
    std::uint16_t pad1;
    std::uint64_t reg_address;
    std::uint64_t reg_size;
    std::uint64_t fb_address;
    std::uint64_t fb_size;
    std::uint32_t minor_number;
    std::uint8_t dev_name[10];
    std::uint8_t pad2[2];
};

struct NvIoctlRegisterFd {
    std::int32_t ctl_fd;
};

struct alignas(8) Nvos64Parameters {
    std::uint32_t h_root;
    std::uint32_t h_object_parent;
    std::uint32_t h_object_new;
    std::uint32_t h_class;
    std::uint64_t p_alloc_parms;
    std::uint64_t p_rights_requested;
    std::uint32_t params_size;
    std::uint32_t flags;
    std::uint32_t status;
    std::uint32_t pad;
};

struct alignas(8) Nvos54Parameters {
    std::uint32_t h_client;
    std::uint32_t h_object;
    std::uint32_t cmd;
    std::uint32_t flags;
    std::uint64_t params;
    std::uint32_t params_size;
    std::uint32_t status;
};

struct alignas(8) Nvos00Parameters {
    std::uint32_t h_root;
    std::uint32_t h_object_parent;
    std::uint32_t h_object_old;
    std::uint32_t status;
};

struct alignas(8) Nvos33Parameters {
    std::uint32_t h_client;
    std::uint32_t h_device;
    std::uint32_t h_memory;
    std::uint32_t pad0;
    std::uint64_t offset;
    std::uint64_t length;
    std::uint64_t p_linear_address;
    std::uint32_t status;
    std::uint32_t flags;
};

struct alignas(8) NvIoctlNvos33ParametersWithFd {
    Nvos33Parameters params;
    std::int32_t fd;
    std::int32_t pad;
};

struct alignas(8) Nvos46Parameters {
    std::uint32_t h_client;
    std::uint32_t h_device;
    std::uint32_t h_dma;
    std::uint32_t h_memory;
    std::uint64_t offset;
    std::uint64_t length;
    std::uint32_t flags;
    std::uint32_t pad0;
    std::uint64_t dma_offset;
    std::uint32_t status;
    std::uint32_t pad1;
};

struct alignas(8) Nvos47Parameters {
    std::uint32_t h_client;
    std::uint32_t h_device;
    std::uint32_t h_dma;
    std::uint32_t h_memory;
    std::uint32_t flags;
    std::uint32_t pad0;
    std::uint64_t dma_offset;
    std::uint64_t size;
    std::uint32_t status;
    std::uint32_t pad1;
};

struct alignas(8) Nv0080AllocParameters {
    std::uint32_t device_id;
    std::uint32_t h_client_share;
    std::uint32_t h_target_client;
    std::uint32_t h_target_device;
    std::uint32_t flags;
    std::uint32_t pad0;
    std::uint64_t va_space_size;
    std::uint64_t va_start_internal;
    std::uint64_t va_limit_internal;
    std::uint32_t va_mode;
    std::uint32_t pad1;
};

struct Nv2080AllocParameters {
    std::uint32_t sub_device_id;
};

struct alignas(8) NvVaspaceAllocationParameters {
    std::uint32_t index;
    std::uint32_t flags;
    std::uint64_t va_size;
    std::uint64_t va_start_internal;
    std::uint64_t va_limit_internal;
    std::uint32_t big_page_size;
    std::uint32_t pad0;
    std::uint64_t va_base;
};

struct alignas(8) NvMemoryAllocationParams {
    std::uint32_t owner;
    std::uint32_t type;
    std::uint32_t flags;
    std::uint32_t width;
    std::uint32_t height;
    std::int32_t pitch;
    std::uint32_t attr;
    std::uint32_t attr2;
    std::uint32_t format;
    std::uint32_t compr_covg;
    std::uint32_t zcull_covg;
    std::uint32_t pad0;
    std::uint64_t range_lo;
    std::uint64_t range_hi;
    std::uint64_t size;
    std::uint64_t alignment;
    std::uint64_t offset;
    std::uint64_t limit;
    std::uint64_t address;
    std::uint32_t ctag_offset;
    std::uint32_t h_vaspace;
    std::uint32_t internal_flags;
    std::uint32_t tag;
    std::int32_t numa_node;
    std::uint32_t pad1;
};

struct alignas(8) NvChannelGroupAllocationParameters {
    std::uint32_t h_object_error;
    std::uint32_t h_object_ecc_error;
    std::uint32_t h_vaspace;
    std::uint32_t engine_type;
    std::uint8_t is_calling_context_vgpu_plugin;
    std::uint8_t pad[3];
};

struct NvCtxshareAllocationParameters {
    std::uint32_t h_vaspace;
    std::uint32_t flags;
    std::uint32_t subctx_id;
};

struct alignas(8) NvMemoryDescParams {
    std::uint64_t base;
    std::uint64_t size;
    std::uint32_t address_space;
    std::uint32_t cache_attrib;
};

struct alignas(8) NvChannelAllocParamsV570 {
    std::uint32_t h_object_error;
    std::uint32_t h_object_buffer;
    std::uint64_t gp_fifo_offset;
    std::uint32_t gp_fifo_entries;
    std::uint32_t flags;
    std::uint32_t h_context_share;
    std::uint32_t h_vaspace;
    std::uint32_t h_userd_memory[8];
    std::uint64_t userd_offset[8];
    std::uint32_t engine_type;
    std::uint32_t cid;
    std::uint32_t sub_device_id;
    std::uint32_t h_object_ecc_error;
    NvMemoryDescParams instance_mem;
    NvMemoryDescParams userd_mem;
    NvMemoryDescParams ramfc_mem;
    NvMemoryDescParams mthdbuf_mem;
    std::uint32_t h_phys_channel_group;
    std::uint32_t internal_flags;
    NvMemoryDescParams error_notifier_mem;
    NvMemoryDescParams ecc_error_notifier_mem;
    std::uint32_t process_id;
    std::uint32_t sub_process_id;
    std::uint32_t encrypt_iv[3];
    std::uint32_t decrypt_iv[3];
    std::uint32_t hmac_nonce[8];
    std::uint32_t tpc_config_id;
    std::uint32_t pad_end;
};

struct Nvb0b5AllocationParameters {
    std::uint32_t version;
    std::uint32_t engine_type;
};

struct Nva06cCtrlBindParams {
    std::uint32_t engine_type;
};

struct Nvc36fCtrlCmdGpfifoGetWorkSubmitTokenParams {
    std::uint32_t work_submit_token;
};

struct Nv0000CtrlOsUnixExportObject {
    std::uint32_t type;
    std::uint32_t h_device;
    std::uint32_t h_parent;
    std::uint32_t h_object;
};

struct Nv0000CtrlOsUnixImportObjectFromFdParams {
    std::int32_t fd;
    Nv0000CtrlOsUnixExportObject object;
};

constexpr std::uint32_t kNvChannelAllocSizeLegacy = 360U;

template <typename T> int nv_ioctl(int fd, std::uint32_t request_code, T &arg) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    return ::ioctl(fd, _IOWR(kNvIoctlMagic, request_code, T), &arg);
}

std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) noexcept {
    return (value + alignment - 1ULL) & ~(alignment - 1ULL);
}

std::uint32_t pb_inc(std::uint32_t subchannel, std::uint32_t method, std::uint32_t count) noexcept {
    return (1U << 29U) | ((count & 0x1FFFU) << 16U) | ((subchannel & 7U) << 13U) |
           ((method >> 2U) & 0xFFFU);
}

std::uint64_t make_gp_entry(std::uint64_t pushbuffer_gpu_va, std::uint32_t dwords) noexcept {
    const std::uint32_t entry0 = static_cast<std::uint32_t>(pushbuffer_gpu_va & 0xFFFFFFFCULL);
    const std::uint32_t entry1 = static_cast<std::uint32_t>((pushbuffer_gpu_va >> 32U) & 0xFFULL) |
                                 ((dwords & 0x1FFFFFU) << 10U);
    return (static_cast<std::uint64_t>(entry1) << 32U) | static_cast<std::uint64_t>(entry0);
}

void cpu_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    std::this_thread::yield();
#endif
}

int alloc_channel_object(const CopyEngineContext &context, std::uint32_t tsg_handle,
                         std::uint32_t channel_handle, NvChannelAllocParamsV570 *params) noexcept {
    const int status = context.rm_alloc(tsg_handle, channel_handle, kAmpereChannelGpfifoA, params,
                                        static_cast<std::uint32_t>(sizeof(*params)));
    if (status == 0) {
        return 0;
    }
    return context.rm_alloc(tsg_handle, channel_handle, kAmpereChannelGpfifoA, params,
                            kNvChannelAllocSizeLegacy);
}

}  // namespace

CopyEngineContext::~CopyEngineContext() {
    shutdown();
}

int CopyEngineContext::initialize(std::uint32_t device_ordinal,
                                  std::uint64_t va_pool_bytes) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        return EALREADY;
    }
    if (va_pool_bytes < (UINT64_C(64) << 20U) || (va_pool_bytes % kVaAlignment) != 0) {
        return EINVAL;
    }

    ctl_fd_ = ::open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (ctl_fd_ < 0) {
        return errno != 0 ? errno : ENODEV;
    }

    std::array<NvIoctlCardInfo, 32> cards{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    if (::ioctl(ctl_fd_, _IOWR(kNvIoctlMagic, kNvEscCardInfo, cards), cards.data()) < 0) {
        const int err = errno != 0 ? errno : EIO;
        ::close(ctl_fd_);
        ctl_fd_ = -1;
        return err;
    }
    if (device_ordinal >= cards.size() || cards[device_ordinal].valid == 0) {
        ::close(ctl_fd_);
        ctl_fd_ = -1;
        return ENODEV;
    }

    std::array<char, 64> dev_path{};
    (void)std::snprintf(dev_path.data(), dev_path.size(), "/dev/nvidia%u",
                        cards[device_ordinal].minor_number);
    dev_fd_ = ::open(dev_path.data(), O_RDWR | O_CLOEXEC);
    if (dev_fd_ < 0) {
        const int err = errno != 0 ? errno : ENODEV;
        ::close(ctl_fd_);
        ctl_fd_ = -1;
        return err;
    }

    auto cleanup_on_error = [this](int status) noexcept {
        if (doorbell_mmio_ != nullptr) {
            (void)::munmap(const_cast<std::uint32_t *>(doorbell_mmio_), kDoorbellMapBytes);
            doorbell_mmio_ = nullptr;
        }
        if (doorbell_fd_ >= 0) {
            ::close(doorbell_fd_);
            doorbell_fd_ = -1;
        }
        if (root_handle_ != 0 && ctl_fd_ >= 0) {
            Nvos00Parameters free_params{root_handle_, root_handle_, root_handle_, 0};
            (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_params);
            root_handle_ = 0;
        }
        if (dev_fd_ >= 0) {
            ::close(dev_fd_);
            dev_fd_ = -1;
        }
        if (ctl_fd_ >= 0) {
            ::close(ctl_fd_);
            ctl_fd_ = -1;
        }
        device_handle_ = 0;
        subdevice_handle_ = 0;
        vaspace_handle_ = 0;
        usermode_handle_ = 0;
        virt_handle_ = 0;
        free_va_ranges_.clear();
        return status;
    };

    NvIoctlRegisterFd reg_fd{ctl_fd_};
    if (nv_ioctl(dev_fd_, kNvEscRegisterFd, reg_fd) < 0) {
        return cleanup_on_error(errno != 0 ? errno : EIO);
    }
    std::uint32_t gpu_id = cards[device_ordinal].gpu_id;
    (void)nv_ioctl(ctl_fd_, kNvEscAttachGpusToFd, gpu_id);

    if (rm_alloc_raw(0, 0, 0, kNv01RootClient, nullptr, 0, &root_handle_) != 0) {
        return cleanup_on_error(EIO);
    }

    device_handle_ = next_handle_++;
    Nv0080AllocParameters dev_params{};
    dev_params.device_id = device_ordinal;
    dev_params.h_client_share = root_handle_;
    dev_params.va_mode = 2U;
    if (rm_alloc_raw(root_handle_, root_handle_, device_handle_, kNv01Device0, &dev_params,
                     static_cast<std::uint32_t>(sizeof(dev_params)), nullptr) != 0) {
        return cleanup_on_error(EIO);
    }

    subdevice_handle_ = next_handle_++;
    Nv2080AllocParameters subdev_params{0U};
    if (rm_alloc_raw(root_handle_, device_handle_, subdevice_handle_, kNv20Subdevice0,
                     &subdev_params, static_cast<std::uint32_t>(sizeof(subdev_params)),
                     nullptr) != 0) {
        return cleanup_on_error(EIO);
    }

    vaspace_handle_ = next_handle_++;
    NvVaspaceAllocationParameters va_params{};
    va_params.va_size = UINT64_C(1) << 40U;
    va_params.va_base = UINT64_C(1) << 21U;
    if (rm_alloc_raw(root_handle_, device_handle_, vaspace_handle_, kFermiVaspaceA, &va_params,
                     static_cast<std::uint32_t>(sizeof(va_params)), nullptr) != 0) {
        return cleanup_on_error(EIO);
    }

    usermode_handle_ = next_handle_++;
    if (rm_alloc_raw(root_handle_, subdevice_handle_, usermode_handle_, kTuringUsermodeA, nullptr,
                     0, nullptr) != 0) {
        return cleanup_on_error(EIO);
    }

    doorbell_fd_ = ::open(dev_path.data(), O_RDWR | O_CLOEXEC);
    if (doorbell_fd_ < 0) {
        return cleanup_on_error(errno != 0 ? errno : EIO);
    }
    NvIoctlRegisterFd db_reg{ctl_fd_};
    if (nv_ioctl(doorbell_fd_, kNvEscRegisterFd, db_reg) < 0) {
        return cleanup_on_error(errno != 0 ? errno : EIO);
    }

    NvIoctlNvos33ParametersWithFd map_db{};
    map_db.params.h_client = root_handle_;
    map_db.params.h_device = subdevice_handle_;
    map_db.params.h_memory = usermode_handle_;
    map_db.params.length = kDoorbellMapBytes;
    map_db.fd = doorbell_fd_;
    if (nv_ioctl(ctl_fd_, kNvEscRmMapMemory, map_db) < 0 || map_db.params.status != 0) {
        return cleanup_on_error(EIO);
    }

    void *const mapped_db =
        ::mmap(nullptr, kDoorbellMapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, doorbell_fd_, 0);
    if (mapped_db == MAP_FAILED) {
        return cleanup_on_error(errno != 0 ? errno : EIO);
    }
    doorbell_mmio_ = static_cast<volatile std::uint32_t *>(mapped_db);

    virt_handle_ = next_handle_++;
    NvMemoryAllocationParams virt_params{};
    virt_params.owner = root_handle_;
    virt_params.flags = kNvos32AllocFlagsVirtual;
    virt_params.size = va_pool_bytes;
    virt_params.alignment = kVaAlignment;
    virt_params.h_vaspace = vaspace_handle_;
    if (rm_alloc_raw(root_handle_, device_handle_, virt_handle_, kNv50MemoryVirtual, &virt_params,
                     static_cast<std::uint32_t>(sizeof(virt_params)), nullptr) != 0) {
        return cleanup_on_error(EIO);
    }

    try {
        free_va_ranges_.clear();
        free_va_ranges_.push_back(VaRange{virt_params.offset, va_pool_bytes});
    } catch (...) {
        return cleanup_on_error(ENOMEM);
    }

    device_ordinal_ = device_ordinal;
    ce_class_ = kAmpereDmaCopyB;
    initialized_ = true;
    return 0;
}

void CopyEngineContext::shutdown() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (doorbell_mmio_ != nullptr) {
        (void)::munmap(const_cast<std::uint32_t *>(doorbell_mmio_), kDoorbellMapBytes);
        doorbell_mmio_ = nullptr;
    }
    if (doorbell_fd_ >= 0) {
        ::close(doorbell_fd_);
        doorbell_fd_ = -1;
    }
    if (root_handle_ != 0 && ctl_fd_ >= 0) {
        Nvos00Parameters free_params{root_handle_, root_handle_, root_handle_, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_params);
        root_handle_ = 0;
    }
    if (dev_fd_ >= 0) {
        ::close(dev_fd_);
        dev_fd_ = -1;
    }
    if (ctl_fd_ >= 0) {
        ::close(ctl_fd_);
        ctl_fd_ = -1;
    }
    device_handle_ = 0;
    subdevice_handle_ = 0;
    vaspace_handle_ = 0;
    usermode_handle_ = 0;
    virt_handle_ = 0;
    free_va_ranges_.clear();
    initialized_ = false;
}

bool CopyEngineContext::initialized() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return initialized_;
}

std::uint32_t CopyEngineContext::device_ordinal() const noexcept {
    return device_ordinal_;
}

std::uint32_t CopyEngineContext::ce_class() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return ce_class_;
}

std::uint32_t CopyEngineContext::root_handle() const noexcept {
    return root_handle_;
}

std::uint32_t CopyEngineContext::device_handle() const noexcept {
    return device_handle_;
}

std::uint32_t CopyEngineContext::vaspace_handle() const noexcept {
    return vaspace_handle_;
}

volatile std::uint32_t *CopyEngineContext::doorbell_mmio() const noexcept {
    return doorbell_mmio_;
}

std::uint32_t CopyEngineContext::allocate_handle() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return next_handle_++;
}

int CopyEngineContext::rm_alloc_raw(std::uint32_t root_handle, std::uint32_t parent_handle,
                                    std::uint32_t new_handle, std::uint32_t object_class,
                                    void *params, std::uint32_t params_size,
                                    std::uint32_t *allocated_handle) const noexcept {
    Nvos64Parameters args{};
    args.h_root = root_handle;
    args.h_object_parent = parent_handle;
    args.h_object_new = new_handle;
    args.h_class = object_class;
    args.p_alloc_parms = reinterpret_cast<std::uint64_t>(params);
    args.params_size = params_size;
    if (nv_ioctl(ctl_fd_, kNvEscRmAlloc, args) < 0) {
        return errno != 0 ? errno : EIO;
    }
    if (args.status != 0) {
        return EIO;
    }
    if (allocated_handle != nullptr) {
        *allocated_handle = args.h_object_new;
    }
    return 0;
}

int CopyEngineContext::rm_alloc(std::uint32_t parent_handle, std::uint32_t new_handle,
                                std::uint32_t object_class, void *params, std::uint32_t params_size,
                                std::uint32_t *allocated_handle) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return EINVAL;
    }
    return rm_alloc_raw(root_handle_, parent_handle, new_handle, object_class, params, params_size,
                        allocated_handle);
}

int CopyEngineContext::rm_control(std::uint32_t object_handle, std::uint32_t command, void *params,
                                  std::uint32_t params_size) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return EINVAL;
    }
    Nvos54Parameters args{};
    args.h_client = root_handle_;
    args.h_object = object_handle;
    args.cmd = command;
    args.params = reinterpret_cast<std::uint64_t>(params);
    args.params_size = params_size;
    if (nv_ioctl(ctl_fd_, kNvEscRmControl, args) < 0) {
        return errno != 0 ? errno : EIO;
    }
    return args.status == 0 ? 0 : EIO;
}

void CopyEngineContext::rm_free(std::uint32_t parent_handle,
                                std::uint32_t object_handle) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || object_handle == 0) {
        return;
    }
    Nvos00Parameters args{root_handle_, parent_handle, object_handle, 0};
    (void)nv_ioctl(ctl_fd_, kNvEscRmFree, args);
}

std::uint64_t CopyEngineContext::alloc_va_locked(std::uint64_t size,
                                                 std::uint64_t *mapped_size) noexcept {
    const std::uint64_t aligned = align_up(size, kVaAlignment);
    for (auto it = free_va_ranges_.begin(); it != free_va_ranges_.end(); ++it) {
        if (it->size >= aligned) {
            const std::uint64_t base = it->base;
            if (it->size == aligned) {
                free_va_ranges_.erase(it);
            } else {
                it->base += aligned;
                it->size -= aligned;
            }
            if (mapped_size != nullptr) {
                *mapped_size = aligned;
            }
            return base;
        }
    }
    return 0;
}

void CopyEngineContext::free_va_locked(std::uint64_t base, std::uint64_t size) noexcept {
    if (base == 0 || size == 0) {
        return;
    }
    try {
        auto pos = std::lower_bound(
            free_va_ranges_.begin(), free_va_ranges_.end(), base,
            [](const VaRange &range, std::uint64_t addr) { return range.base < addr; });
        pos = free_va_ranges_.insert(pos, VaRange{base, size});
        if (pos + 1 != free_va_ranges_.end() && pos->base + pos->size == (pos + 1)->base) {
            pos->size += (pos + 1)->size;
            free_va_ranges_.erase(pos + 1);
        }
        if (pos != free_va_ranges_.begin() && (pos - 1)->base + (pos - 1)->size == pos->base) {
            (pos - 1)->size += pos->size;
            free_va_ranges_.erase(pos);
        }
    } catch (...) {
    }
}

int CopyEngineContext::dma_map_locked(std::uint32_t memory_handle, std::uint64_t gpu_va,
                                      std::uint64_t length, std::uint32_t flags) const noexcept {
    Nvos46Parameters args{};
    args.h_client = root_handle_;
    args.h_device = device_handle_;
    args.h_dma = virt_handle_;
    args.h_memory = memory_handle;
    args.offset = 0;
    args.length = length;
    args.flags = flags;
    args.dma_offset = gpu_va;
    if (nv_ioctl(ctl_fd_, kNvEscRmMapMemoryDma, args) < 0 || args.status != 0) {
        return EIO;
    }
    return 0;
}

void CopyEngineContext::dma_unmap_locked(std::uint32_t memory_handle, std::uint64_t gpu_va,
                                         std::uint64_t length) const noexcept {
    Nvos47Parameters args{};
    args.h_client = root_handle_;
    args.h_device = device_handle_;
    args.h_dma = virt_handle_;
    args.h_memory = memory_handle;
    args.dma_offset = gpu_va;
    args.size = length;
    (void)nv_ioctl(ctl_fd_, kNvEscRmUnmapMemoryDma, args);
}

int CopyEngineContext::allocate_vram_mr(std::uint64_t size,
                                        CopyEngineMemoryRegion *region) noexcept {
    if (region == nullptr || size == 0) {
        return EINVAL;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return EINVAL;
    }

    const std::uint64_t aligned_size = align_up(size, kVramPageAlignment);
    const std::uint32_t memory_handle = next_handle_++;
    NvMemoryAllocationParams params{};
    params.owner = root_handle_;
    params.type = kNvos32TypeImage;
    params.attr =
        (kNvos32AttrPhysicalityAllowNoncontiguous << 27U) | (kNvos32AttrLocationVidmem << 25U);
    params.format = 6U;
    params.size = aligned_size;
    params.alignment = kVramPageAlignment;
    params.limit = aligned_size - 1ULL;
    if (rm_alloc_raw(root_handle_, device_handle_, memory_handle, kNv01MemoryLocalUser, &params,
                     static_cast<std::uint32_t>(sizeof(params)), nullptr) != 0) {
        return ENOMEM;
    }

    std::uint64_t mapped_va_size = 0;
    const std::uint64_t gpu_va = alloc_va_locked(aligned_size, &mapped_va_size);
    if (gpu_va == 0) {
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return ENOMEM;
    }
    if (dma_map_locked(memory_handle, gpu_va, aligned_size, kNvos46FlagsDmaOffsetFixedTrue) != 0) {
        free_va_locked(gpu_va, mapped_va_size);
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return EIO;
    }

    *region = CopyEngineMemoryRegion{memory_handle, gpu_va, aligned_size, mapped_va_size,
                                     nullptr,       -1,     true};
    return 0;
}

int CopyEngineContext::allocate_host_mr(std::uint64_t size, bool write_combine,
                                        CopyEngineMemoryRegion *region) noexcept {
    if (region == nullptr || size == 0) {
        return EINVAL;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return EINVAL;
    }

    const std::uint64_t aligned_size = align_up(size, kHostPageAlignment);
    const std::uint32_t memory_handle = next_handle_++;
    const std::uint32_t coherency =
        write_combine ? kNvos32AttrCoherencyWriteCombine : kNvos32AttrCoherencyCached;
    NvMemoryAllocationParams params{};
    params.owner = root_handle_;
    params.type = kNvos32TypeNotifier;
    params.attr = (kNvos32AttrPhysicalityAllowNoncontiguous << 27U) |
                  (kNvos32AttrLocationPci << 25U) | (coherency << 29U);
    params.format = 6U;
    params.size = aligned_size;
    params.alignment = kHostPageAlignment;
    params.limit = aligned_size - 1ULL;
    if (rm_alloc_raw(root_handle_, device_handle_, memory_handle, kNv01MemorySystem, &params,
                     static_cast<std::uint32_t>(sizeof(params)), nullptr) != 0) {
        return ENOMEM;
    }

    std::uint64_t mapped_va_size = 0;
    const std::uint64_t gpu_va = alloc_va_locked(aligned_size, &mapped_va_size);
    if (gpu_va == 0) {
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return ENOMEM;
    }
    if (dma_map_locked(memory_handle, gpu_va, aligned_size,
                       kNvos46FlagsDmaOffsetFixedTrue | kNvos46FlagsCacheSnoopEnable) != 0) {
        free_va_locked(gpu_va, mapped_va_size);
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return EIO;
    }

    const int mmap_fd = ::open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (mmap_fd < 0) {
        const int err = errno != 0 ? errno : EIO;
        dma_unmap_locked(memory_handle, gpu_va, aligned_size);
        free_va_locked(gpu_va, mapped_va_size);
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return err;
    }

    NvIoctlNvos33ParametersWithFd map_args{};
    map_args.params.h_client = root_handle_;
    map_args.params.h_device = device_handle_;
    map_args.params.h_memory = memory_handle;
    map_args.params.length = aligned_size;
    map_args.fd = mmap_fd;
    if (nv_ioctl(ctl_fd_, kNvEscRmMapMemory, map_args) < 0 || map_args.params.status != 0) {
        ::close(mmap_fd);
        dma_unmap_locked(memory_handle, gpu_va, aligned_size);
        free_va_locked(gpu_va, mapped_va_size);
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return EIO;
    }

    void *const cpu_ptr =
        ::mmap(nullptr, aligned_size, PROT_READ | PROT_WRITE, MAP_SHARED, mmap_fd, 0);
    if (cpu_ptr == MAP_FAILED) {
        const int err = errno != 0 ? errno : EIO;
        ::close(mmap_fd);
        dma_unmap_locked(memory_handle, gpu_va, aligned_size);
        free_va_locked(gpu_va, mapped_va_size);
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return err;
    }

    std::memset(cpu_ptr, 0, aligned_size);
    *region = CopyEngineMemoryRegion{memory_handle, gpu_va,  aligned_size, mapped_va_size,
                                     cpu_ptr,       mmap_fd, true};
    return 0;
}

int CopyEngineContext::register_cuda_posix_fd_mr(int posix_fd, std::uint64_t size,
                                                 CopyEngineMemoryRegion *region) noexcept {
    if (region == nullptr || posix_fd < 0 || size == 0) {
        return EINVAL;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return EINVAL;
    }

    const std::uint64_t aligned_size = align_up(size, kVramPageAlignment);
    const std::uint32_t memory_handle = next_handle_++;

    Nv0000CtrlOsUnixImportObjectFromFdParams import_params{};
    import_params.fd = posix_fd;
    import_params.object.type = kNv0000CtrlOsUnixExportObjectTypeRm;
    import_params.object.h_device = device_handle_;
    import_params.object.h_parent = device_handle_;
    import_params.object.h_object = memory_handle;

    Nvos54Parameters ctrl_args{};
    ctrl_args.h_client = root_handle_;
    ctrl_args.h_object = root_handle_;
    ctrl_args.cmd = kNv0000CtrlCmdOsUnixImportObjectFromFd;
    ctrl_args.params = reinterpret_cast<std::uint64_t>(&import_params);
    ctrl_args.params_size = static_cast<std::uint32_t>(sizeof(import_params));
    if (nv_ioctl(ctl_fd_, kNvEscRmControl, ctrl_args) < 0 || ctrl_args.status != 0) {
        return EIO;
    }

    std::uint64_t mapped_va_size = 0;
    const std::uint64_t gpu_va = alloc_va_locked(aligned_size, &mapped_va_size);
    if (gpu_va == 0) {
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return ENOMEM;
    }
    if (dma_map_locked(memory_handle, gpu_va, aligned_size, kNvos46FlagsDmaOffsetFixedTrue) != 0) {
        free_va_locked(gpu_va, mapped_va_size);
        Nvos00Parameters free_args{root_handle_, device_handle_, memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
        return EIO;
    }

    *region = CopyEngineMemoryRegion{memory_handle, gpu_va, aligned_size, mapped_va_size,
                                     nullptr,       -1,     true};
    return 0;
}

int CopyEngineContext::deregister_mr(CopyEngineMemoryRegion *region) noexcept {
    if (region == nullptr) {
        return EINVAL;
    }
    if (!region->owned) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (region->cpu_address != nullptr) {
        (void)::munmap(region->cpu_address, region->size);
        region->cpu_address = nullptr;
    }
    if (region->mmap_fd >= 0) {
        ::close(region->mmap_fd);
        region->mmap_fd = -1;
    }
    if (initialized_ && region->rm_memory_handle != 0) {
        if (region->gpu_va != 0 && region->size != 0) {
            dma_unmap_locked(region->rm_memory_handle, region->gpu_va, region->size);
        }
        Nvos00Parameters free_args{root_handle_, device_handle_, region->rm_memory_handle, 0};
        (void)nv_ioctl(ctl_fd_, kNvEscRmFree, free_args);
    }
    if (region->gpu_va != 0 && region->mapped_va_size != 0) {
        free_va_locked(region->gpu_va, region->mapped_va_size);
    }
    *region = CopyEngineMemoryRegion{};
    return 0;
}

std::vector<std::uint32_t> CopyEngineContext::probe_copy_engines() noexcept {
    std::vector<std::uint32_t> discovered;
    if (!initialized()) {
        return discovered;
    }

    CopyEngineMemoryRegion tmp_sys{};
    if (allocate_host_mr(0x20000ULL, false, &tmp_sys) != 0) {
        return discovered;
    }
    CopyEngineMemoryRegion tmp_err{};
    if (allocate_host_mr(0x1000ULL, false, &tmp_err) != 0) {
        (void)deregister_mr(&tmp_sys);
        return discovered;
    }

    constexpr std::array<std::uint32_t, 3> kCeClasses{kAmpereDmaCopyB, kAmpereDmaCopyA,
                                                      kHopperDmaCopyA};
    std::uint32_t detected_ce_class = ce_class();
    for (std::uint32_t engine = 1U; engine <= 32U; ++engine) {
        const std::uint32_t tsg = allocate_handle();
        const std::uint32_t ctxshare = allocate_handle();
        const std::uint32_t channel = allocate_handle();
        const std::uint32_t ce = allocate_handle();

        NvChannelGroupAllocationParameters tsg_params{};
        tsg_params.h_vaspace = vaspace_handle_;
        tsg_params.engine_type = engine;
        if (rm_alloc(device_handle_, tsg, kKeplerChannelGroupA, &tsg_params,
                     static_cast<std::uint32_t>(sizeof(tsg_params))) != 0) {
            continue;
        }

        NvCtxshareAllocationParameters ctx_params{};
        ctx_params.h_vaspace = vaspace_handle_;
        if (rm_alloc(tsg, ctxshare, kFermiContextShareA, &ctx_params,
                     static_cast<std::uint32_t>(sizeof(ctx_params))) != 0) {
            rm_free(device_handle_, tsg);
            continue;
        }

        NvChannelAllocParamsV570 ch_params{};
        ch_params.h_object_error = tmp_err.rm_memory_handle;
        ch_params.h_object_buffer = tmp_sys.rm_memory_handle;
        ch_params.gp_fifo_offset = tmp_sys.gpu_va + 0x10000ULL;
        ch_params.gp_fifo_entries = 1024U;
        ch_params.h_context_share = ctxshare;
        ch_params.h_userd_memory[0] = tmp_sys.rm_memory_handle;
        ch_params.userd_offset[0] = 0;
        ch_params.engine_type = engine;
        if (alloc_channel_object(*this, tsg, channel, &ch_params) != 0) {
            rm_free(device_handle_, tsg);
            continue;
        }

        Nvb0b5AllocationParameters ce_params{1U, engine};
        bool matched = false;
        for (const std::uint32_t candidate_class : kCeClasses) {
            if (rm_alloc(channel, ce, candidate_class, &ce_params,
                         static_cast<std::uint32_t>(sizeof(ce_params))) == 0) {
                detected_ce_class = candidate_class;
                matched = true;
                break;
            }
        }
        rm_free(device_handle_, tsg);
        if (matched) {
            try {
                discovered.push_back(engine);
            } catch (...) {
                break;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ce_class_ = detected_ce_class;
    }

    (void)deregister_mr(&tmp_err);
    (void)deregister_mr(&tmp_sys);

    // Spread the first two channels across the lowest and highest logical CE IDs
    // (on GA102/A10 where LCEs 9..11 share PCE0 and LCE 12 maps to PCE1, this
    // immediately selects independent physical copy engines [9, 12, ...]).
    if (discovered.size() >= 3) {
        std::vector<std::uint32_t> spread;
        try {
            spread.reserve(discovered.size());
            spread.push_back(discovered.front());
            spread.push_back(discovered.back());
            for (std::size_t index = 1; index + 1 < discovered.size(); ++index) {
                spread.push_back(discovered[index]);
            }
            return spread;
        } catch (...) {
            return discovered;
        }
    }
    return discovered;
}

CopyEngineChannel::~CopyEngineChannel() {
    destroy();
}

int CopyEngineChannel::initialize(CopyEngineContext *context, std::uint32_t engine_type,
                                  bool write_combine_pushbuffer) noexcept {
    if (context == nullptr || !context->initialized() || engine_type == 0) {
        return EINVAL;
    }
    if (context_ != nullptr) {
        return EALREADY;
    }

    context_ = context;
    engine_type_ = engine_type;

    if (context_->allocate_host_mr(0x10000ULL, false, &ctrl_mr_) != 0 ||
        context_->allocate_host_mr(0x1000ULL, false, &error_mr_) != 0 ||
        context_->allocate_host_mr(static_cast<std::uint64_t>(kPushbufferDwords) * 4ULL,
                                   write_combine_pushbuffer, &pushbuffer_mr_) != 0) {
        destroy();
        return ENOMEM;
    }

    auto *const ctrl_base = static_cast<std::uint8_t *>(ctrl_mr_.cpu_address);
    userd_ = reinterpret_cast<volatile VolatileUserd *>(ctrl_base);
    semaphore_ = reinterpret_cast<volatile std::uint32_t *>(ctrl_base + 0x1000U);
    gpfifo_ = reinterpret_cast<std::uint64_t *>(ctrl_base + 0x2000U);
    semaphore_gpu_va_ = ctrl_mr_.gpu_va + 0x1000ULL;
    gpfifo_gpu_va_ = ctrl_mr_.gpu_va + 0x2000ULL;
    pushbuffer_ = static_cast<std::uint32_t *>(pushbuffer_mr_.cpu_address);
    pushbuffer_gpu_va_ = pushbuffer_mr_.gpu_va;

    tsg_handle_ = context_->allocate_handle();
    NvChannelGroupAllocationParameters tsg_params{};
    tsg_params.h_vaspace = context_->vaspace_handle();
    tsg_params.engine_type = engine_type;
    if (context_->rm_alloc(context_->device_handle(), tsg_handle_, kKeplerChannelGroupA,
                           &tsg_params, static_cast<std::uint32_t>(sizeof(tsg_params))) != 0) {
        tsg_handle_ = 0;
        destroy();
        return EIO;
    }

    ctxshare_handle_ = context_->allocate_handle();
    NvCtxshareAllocationParameters ctx_params{};
    ctx_params.h_vaspace = context_->vaspace_handle();
    if (context_->rm_alloc(tsg_handle_, ctxshare_handle_, kFermiContextShareA, &ctx_params,
                           static_cast<std::uint32_t>(sizeof(ctx_params))) != 0) {
        destroy();
        return EIO;
    }

    channel_handle_ = context_->allocate_handle();
    NvChannelAllocParamsV570 ch_params{};
    ch_params.h_object_error = error_mr_.rm_memory_handle;
    ch_params.h_object_buffer = ctrl_mr_.rm_memory_handle;
    ch_params.gp_fifo_offset = gpfifo_gpu_va_;
    ch_params.gp_fifo_entries = kGpfifoEntries;
    ch_params.h_context_share = ctxshare_handle_;
    ch_params.h_userd_memory[0] = ctrl_mr_.rm_memory_handle;
    ch_params.userd_offset[0] = 0;
    ch_params.engine_type = engine_type;
    if (alloc_channel_object(*context_, tsg_handle_, channel_handle_, &ch_params) != 0) {
        destroy();
        return EIO;
    }

    ce_handle_ = context_->allocate_handle();
    Nvb0b5AllocationParameters ce_params{1U, engine_type};
    if (context_->rm_alloc(channel_handle_, ce_handle_, context_->ce_class(), &ce_params,
                           static_cast<std::uint32_t>(sizeof(ce_params))) != 0) {
        destroy();
        return EIO;
    }

    Nva06cCtrlBindParams bind_params{engine_type};
    (void)context_->rm_control(tsg_handle_, kNva06cCtrlCmdBind, &bind_params,
                               static_cast<std::uint32_t>(sizeof(bind_params)));

    std::array<std::uint8_t, 3> schedule_params{1U, 0U, 0U};
    if (context_->rm_control(tsg_handle_, kNva06cCtrlCmdGpfifoSchedule, schedule_params.data(),
                             static_cast<std::uint32_t>(schedule_params.size())) != 0) {
        destroy();
        return EIO;
    }

    Nvc36fCtrlCmdGpfifoGetWorkSubmitTokenParams token_params{0xFFFFFFFFU};
    if (context_->rm_control(channel_handle_, kNvc36fCtrlCmdGpfifoGetWorkSubmitToken, &token_params,
                             static_cast<std::uint32_t>(sizeof(token_params))) != 0) {
        destroy();
        return EIO;
    }
    work_submit_token_ = token_params.work_submit_token;
    doorbell_reg_ = context_->doorbell_mmio() + kDoorbellOffsetDwords;

    begin_batch();
    pushbuffer_[pushbuffer_cursor_++] = pb_inc(kSubchCe, kNvc56fSetObject, 1U);
    pushbuffer_[pushbuffer_cursor_++] = context_->ce_class();
    const std::uint32_t init_seq = commit_batch(true);
    wait_seq(init_seq);
    return 0;
}

void CopyEngineChannel::destroy() noexcept {
    if (context_ == nullptr) {
        return;
    }
    if (tsg_handle_ != 0) {
        context_->rm_free(context_->device_handle(), tsg_handle_);
        tsg_handle_ = 0;
    }
    ctxshare_handle_ = 0;
    channel_handle_ = 0;
    ce_handle_ = 0;
    (void)context_->deregister_mr(&pushbuffer_mr_);
    (void)context_->deregister_mr(&error_mr_);
    (void)context_->deregister_mr(&ctrl_mr_);
    userd_ = nullptr;
    semaphore_ = nullptr;
    gpfifo_ = nullptr;
    pushbuffer_ = nullptr;
    doorbell_reg_ = nullptr;
    work_submit_token_ = 0;
    pushbuffer_cursor_ = 0;
    batch_start_ = 0;
    gp_put_ = 0;
    submitted_seq_ = 0;
    engine_type_ = 0;
    context_ = nullptr;
}

void CopyEngineChannel::begin_batch() noexcept {
    if (pushbuffer_cursor_ + kPushbufferGuardDwords >= kPushbufferDwords) {
        pushbuffer_cursor_ = 0;
    }
    batch_start_ = pushbuffer_cursor_;
}

void CopyEngineChannel::post_copy(const CopyEngineCopyDescriptor &descriptor) noexcept {
    std::uint32_t *const cursor = pushbuffer_ + pushbuffer_cursor_;
    cursor[0] = pb_inc(kSubchCe, kNvc7b5OffsetInUpper, 4U);
    cursor[1] = static_cast<std::uint32_t>(descriptor.source_va >> 32U);
    cursor[2] = static_cast<std::uint32_t>(descriptor.source_va & 0xFFFFFFFFU);
    cursor[3] = static_cast<std::uint32_t>(descriptor.target_va >> 32U);
    cursor[4] = static_cast<std::uint32_t>(descriptor.target_va & 0xFFFFFFFFU);
    cursor[5] = pb_inc(kSubchCe, kNvc7b5LineLengthIn, 1U);
    cursor[6] = descriptor.length;
    cursor[7] = pb_inc(kSubchCe, kNvc7b5LaunchDma, 1U);
    cursor[8] = descriptor.pipelined ? kLaunchDmaCopyPipelined : kLaunchDmaCopyNonPipelined;
    pushbuffer_cursor_ += 9U;
}

std::uint32_t CopyEngineChannel::commit_batch(bool emit_semaphore) noexcept {
    const std::uint32_t seq = ++submitted_seq_;
    if (emit_semaphore) {
        std::uint32_t *const cursor = pushbuffer_ + pushbuffer_cursor_;
        cursor[0] = pb_inc(kSubchCe, kNvc7b5SetSemaphoreA, 3U);
        cursor[1] = static_cast<std::uint32_t>(semaphore_gpu_va_ >> 32U);
        cursor[2] = static_cast<std::uint32_t>(semaphore_gpu_va_ & 0xFFFFFFFFU);
        cursor[3] = seq;
        cursor[4] = pb_inc(kSubchCe, kNvc7b5LaunchDma, 1U);
        cursor[5] = kLaunchDmaSemaphoreReleaseSys;
        pushbuffer_cursor_ += 6U;
    }
    const std::uint32_t dwords = pushbuffer_cursor_ - batch_start_;
    const std::uint64_t entry_pb_va =
        pushbuffer_gpu_va_ + static_cast<std::uint64_t>(batch_start_) * 4ULL;
    const std::uint32_t gp_index = gp_put_ & kGpfifoMask;
    gpfifo_[gp_index] = make_gp_entry(entry_pb_va, dwords);
    gp_put_ = (gp_put_ + 1U) & kGpfifoMask;

    std::atomic_thread_fence(std::memory_order_release);
    userd_->gp_put = gp_put_;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    *doorbell_reg_ = work_submit_token_;
    return seq;
}

std::uint32_t CopyEngineChannel::poll_completed_seq() const noexcept {
    const std::uint32_t value = *semaphore_;
    std::atomic_thread_fence(std::memory_order_acquire);
    return value;
}

bool CopyEngineChannel::is_completed(std::uint32_t seq) const noexcept {
    return static_cast<std::int32_t>(poll_completed_seq() - seq) >= 0;
}

void CopyEngineChannel::wait_seq(std::uint32_t seq) const noexcept {
    while (!is_completed(seq)) {
        cpu_pause();
    }
}

std::uint32_t CopyEngineChannel::engine_type() const noexcept {
    return engine_type_;
}

bool CopyEngineChannel::initialized() const noexcept {
    return context_ != nullptr;
}

CopyEngineMemoryBackend::CopyEngineMemoryBackend(CopyEngineContext *context) noexcept
    : context_(context),
      initialization_status_(context != nullptr && context->initialized() ? 0 : ENODEV) {
}

CopyEngineMemoryBackend::CopyEngineMemoryBackend(std::uint32_t device_ordinal) noexcept
    : context_(&owned_context_), initialization_status_(owned_context_.initialize(device_ordinal)) {
}

CopyEngineMemoryBackend::~CopyEngineMemoryBackend() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context_ != nullptr && context_->initialized()) {
        for (auto &entry : regions_) {
            (void)context_->deregister_mr(&entry.second);
        }
    }
    regions_.clear();
}

int CopyEngineMemoryBackend::initialization_status() const noexcept {
    return initialization_status_;
}

CopyEngineContext *CopyEngineMemoryBackend::context() noexcept {
    return context_;
}

int CopyEngineMemoryBackend::open(const ExportedCudaMemory &memory, CudaIpcMapping *mapping) {
    if (mapping == nullptr) {
        return EINVAL;
    }
    if (initialization_status_ != 0 || context_ == nullptr || !context_->initialized()) {
        return initialization_status_ != 0 ? initialization_status_ : ENODEV;
    }
    if (memory.handle_kind != CudaMemoryHandleKind::vmm_posix_fd) {
        return EOPNOTSUPP;
    }
    if (memory.posix_fd < 0 || memory.allocation_size == 0) {
        return EINVAL;
    }

    CopyEngineMemoryRegion region{};
    const int status =
        context_->register_cuda_posix_fd_mr(memory.posix_fd, memory.allocation_size, &region);
    if (status != 0) {
        return status;
    }

    const std::uint64_t opaque_key = static_cast<std::uint64_t>(region.rm_memory_handle);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        try {
            const auto inserted = regions_.emplace(opaque_key, region);
            if (!inserted.second) {
                (void)context_->deregister_mr(&region);
                return EIO;
            }
        } catch (...) {
            (void)context_->deregister_mr(&region);
            return ENOMEM;
        }
    }

    mapping->daemon_base_address = region.gpu_va;
    mapping->allocation_size = memory.allocation_size;
    mapping->gpu_uuid = memory.gpu_uuid;
    mapping->opaque_handle = opaque_key;
    mapping->handle_kind = CudaMemoryHandleKind::vmm_posix_fd;
    return 0;
}

int CopyEngineMemoryBackend::close(const CudaIpcMapping &mapping) noexcept {
    if (mapping.daemon_base_address == 0 || mapping.opaque_handle == 0) {
        return EINVAL;
    }
    CopyEngineMemoryRegion region{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = regions_.find(mapping.opaque_handle);
        if (found == regions_.end()) {
            return EINVAL;
        }
        region = found->second;
        regions_.erase(found);
    }
    if (context_ == nullptr || !context_->initialized()) {
        return 0;
    }
    return context_->deregister_mr(&region);
}

}  // namespace ugdr::gpu
