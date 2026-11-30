# Userspace GPU Copy Engine D2D Backend and CUDA VMM MR Sharing

## Status

Proposed on 2026-11-30 as an opt-in backend integrated on top of the accepted v1 baseline (`F07-S01`). Default backend remains `PersistentCudaCopyBackend`; Feishu design documents are not modified in this change.

## Context

`F06-S04` established that CUDA 12.8 `cudaMemcpyBatchAsync` on NVIDIA A10 is host-submission-bound (~2.9 us per descriptor, ~2.33 GB/s end-to-end on 64 KiB WRs split into 8 KiB payloads), while `PersistentCudaCopyBackend` consumes GPU SM resources and can contend with compute workloads when SMs are saturated.

To support zero-SM-overhead D2D payload staging on NVIDIA GPUs without modifying public libibverbs-aligned Client APIs or introducing custom kernel modules, UGDR needs:

1. A cross-process GPU memory sharing path that can be imported directly into an isolated Copy Engine virtual address space (`FERMI_VASPACE_A`) without requiring a daemon CUDA context.
2. A pure-userspace `worker::CopyBackend` implementation that drives hardware Copy Engine pushbuffers, GPFIFO rings, MMIO doorbells (`TURING_USERMODE_A`), and host-coherent completion semaphores with zero CUDA API calls on the data path.

## Decision

1. **Backward-Compatible CUDA VMM POSIX FD MR Registration**:
   - Extend `ugdr::gpu::ExportedCudaMemory` with `CudaMemoryHandleKind::{cuda_ipc_handle, vmm_posix_fd}` and `posix_fd`.
   - `export_cuda_memory` probes `cuMemRetainAllocationHandle`: VMM allocations export `CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR` and are passed over the existing UDS `SCM_RIGHTS` control channel; legacy `cudaMalloc` allocations continue using `cudaIpcGetMemHandle` unchanged.
   - Preserve wire protocol `version = 1` in `encode_mr_registration`/`decode_mr_registration` by encoding `handle_kind` in the existing 16-bit header field (`0` = legacy CUDA IPC handle, `1` = VMM POSIX FD).

2. **Opt-In Pure-Userspace Multi-PCE Copy Engine Backend**:
   - Add `CopyEngineContext`, `CopyEngineChannel`, and `CopyEngineMemoryBackend` in `ugdr_cuda_backend` (`src/gpu/copy_engine.*`), using Linux NVIDIA RM ioctls (`/dev/nvidiactl`, `NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD`, `NV_ESC_RM_MAP_MEMORY_DMA`, `AMPERE_CHANNEL_GPFIFO_A`, `AMPERE_DMA_COPY_B/A` or `HOPPER_DMA_COPY_A`) with a 2 MiB-aligned VA free-list allocator for MR deregistration cleanup.
   - Spread discovered Copy Engine channels across distinct physical copy engines (e.g., logical engines `9` and `12` on GA102/A10) to unlock dual-PCE parallelism.
   - Add `CopyEngineCopyBackend` (`src/gpu/copy_engine_copy_backend.*`) implementing `worker::CopyBackend` with an injectable `CopyEngineRuntime` for deterministic unit testing.
   - Preserve RDMA Write-after-Write (WAW) ordering across multiple PCE channels via 32 KiB target-address striping (`target_va >> 15`), `NON_PIPELINED` DMA launches on parent-WR transitions within a channel, and an all-channel drain barrier for rare unaligned payloads crossing a 32 KiB stripe boundary.

3. **Non-Breaking Default and Opt-In Selection**:
   - `ugdr_daemon` keeps `PersistentCudaCopyBackend` as the unconditional default; setting `UGDR_COPY_BACKEND=copy-engine` selects `CopyEngineMemoryBackend` + `CopyEngineCopyBackend`.
   - `ugdr_client_daemon_cuda_benchmark` adds `--backend copy-engine [--channels N]` alongside `persistent` and `cuda-batch`, and `ugdr_copy_engine_descriptor_benchmark` measures direct descriptor-level and random scatter-gather performance.

## Consequences

- Zero changes to public Client headers (`include/ugdr/`) or `tools/client-contracts.json`.
- Zero SM usage on the D2D copy path while delivering lower QD1 latency and higher 64 KiB E2E bandwidth than both `cuda-batch` and `persistent` on NVIDIA A10 (see [Copy Engine D2D Progress Record](../progress/copy-engine-d2d.md)).
- `copy-engine` mode requires Client buffers to be allocated with CUDA VMM (`CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR`) and relies on Linux NVIDIA RM ioctl ABI compatibility (`570+`/`575+`, with channel-alloc size fallback).
- Legacy `cudaMalloc` + `cudaIpcGetMemHandle` registrations remain supported on `persistent` and `cuda-batch` backends and are explicitly rejected with `EOPNOTSUPP` by `CopyEngineMemoryBackend`.
