# Userspace Copy Engine D2D Backend Implementation and Verification Record

## Context and Links

- Decision record: [0005 Userspace GPU Copy Engine D2D backend and CUDA VMM MR sharing](../decisions/0005-userspace-copy-engine-d2d-backend.md).
- Baseline comparison reference: [F06-S04 Implementation and Verification Record](F06-S04.md).
- Repository boundaries: [Repository Skeleton](../architecture/repository-skeleton.md).
- Feishu design documents were intentionally not modified for this change per user direction.

## Delivered

- **CUDA VMM POSIX FD MR sharing** (`src/gpu/cuda_ipc_memory.hpp`, `src/gpu/cuda_ipc_memory.cu`, `src/control/device_context.*`, `src/control/pd_mr_cq.cpp`, `src/api/api.cpp`):
  - Added `CudaMemoryHandleKind::{cuda_ipc_handle, vmm_posix_fd}` and `close_exported_cuda_memory`.
  - Automatically exports `CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR` for CUDA VMM buffers and transmits the FD over UDS `SCM_RIGHTS` while remaining wire-compatible (`version = 1`) with legacy `cudaIpcGetMemHandle` registrations.
- **Pure-userspace multi-PCE Copy Engine core** (`src/gpu/copy_engine.hpp`, `src/gpu/copy_engine.cpp`):
  - Implemented `CopyEngineContext` (RM client/device/subdevice/`FERMI_VASPACE_A`/`TURING_USERMODE_A` MMIO doorbell, 2 MiB-aligned VA free-list allocator, PCE-spread engine discovery across `AMPERE_DMA_COPY_B`/`A` and `HOPPER_DMA_COPY_A`).
  - Implemented `CopyEngineChannel` (4096-entry GPFIFO, 16 MiB pushbuffer ring, `USERD.GPPut` + MMIO doorbell submission, cached host completion semaphore).
  - Implemented `CopyEngineMemoryBackend` importing VMM POSIX FDs via `NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD` + `NV_ESC_RM_MAP_MEMORY_DMA` and cleanly unmapping/freeing on deregistration.
- **`CopyEngineCopyBackend`** (`src/gpu/copy_engine_copy_backend.hpp`, `src/gpu/copy_engine_copy_backend.cpp`):
  - Implemented `worker::CopyBackend` with injectable `CopyEngineRuntime`, 32 KiB target-address striping across active PCE channels, `NON_PIPELINED` parent-WR transitions, cross-stripe drain barrier for unaligned writes, bounded pending/completion storage, deterministic error propagation, and clean shutdown metrics retention.
- **Daemon, benchmarks, and tests**:
  - Added `UGDR_COPY_BACKEND=copy-engine` opt-in selection in `ugdr_daemon` (`apps/daemon/data_service.*`, `apps/daemon/main.cpp`), keeping `persistent` as default.
  - Added `--backend copy-engine [--channels N]` to `ugdr_client_daemon_cuda_benchmark`, standalone `ugdr_copy_engine_descriptor_benchmark`, and CTest smoke targets.
  - Added fake-runtime unit tests (`tests/unit/copy_engine_copy_backend_test.cpp`), VMM codec unit coverage (`tests/unit/pd_mr_cq_test.cpp`), real-A10 D2D integration tests (`tests/integration/copy_engine_copy_backend_copy_test.cpp`), and Loop Worker end-to-end integration tests (`ugdr_loop_worker_copy_engine`).

## NVIDIA A10 Release Observations

Executed on 2026-11-30 with NVIDIA A10 (`sm_86`), driver `575.57.08`, CUDA Toolkit `12.8.93`, CMake `Release` build.

### Client-Daemon End-to-End (`ugdr_post_send` to `ugdr_poll_cq`)

64 KiB WRs (8 x 8 KiB payloads, queue depth 64, 100 warm-up batches, 1,000 measured batches, 100 latency warm-ups, 2,000 QD1 latency samples):

| Backend | WR Bytes | Parent MWR/s | Payload MTask/s | Logical GB/s | 8 KiB P50/P99 us | 64 KiB P50/P99 us |
|-|-:|-:|-:|-:|-:|-:|
| `cuda-batch` | 64 KiB | 0.035550 | 0.284396 | 2.329774 | 9.651 / 10.848 | 30.960 / 32.671 |
| `persistent` | 64 KiB | 0.423458 | 3.387665 | 27.751756 | 13.393 / 13.624 | 12.567 / 14.320 |
| `copy-engine` (2-PCE, 0% SM) | 64 KiB | 0.524817 | 4.198537 | 34.394415 | 5.555 / 6.127 | 7.388 / 8.078 |
| `copy-engine` (2-PCE, 0% SM) | 1 MiB | 0.053874 | 6.895842 | 56.490736 | 5.540 / 6.094 | 7.414 / 8.133 |

### Standalone Descriptor Granularity (`ugdr_copy_engine_descriptor_benchmark`, 2-PCE vs `cuda_batch_descriptor_benchmark`)

Fixed 512 KiB logical transfer (100 warm-up, 1,000 latency iterations, 4,096 bandwidth iterations):

| Descriptor | Count | CE Submit P50/P99 us | CE Comp P50/P99 us | CE Wall GB/s | CUDA Batch Submit P50 us | CUDA Batch Wall GB/s |
|-:|-:|-:|-:|-:|-:|-:|
| 8 KiB | 64 | 0.997 / 1.422 | 19.594 / 20.178 | 35.214975 | 186.016 | 2.815897 |
| 16 KiB | 32 | 0.590 / 0.826 | 19.164 / 19.782 | 37.281537 | 93.343 | 5.618473 |
| 32 KiB | 16 | 0.390 / 0.585 | 17.856 / 18.409 | 37.208712 | 47.026 | 11.166884 |
| 64 KiB | 8 | 0.292 / 0.427 | 17.776 / 18.294 | 41.730147 | 23.898 | 22.055077 |
| 128 KiB | 4 | 0.243 / 0.332 | 11.622 / 12.093 | 61.756869 | 12.205 | 43.818222 |
| 256 KiB | 2 | 0.218 / 0.296 | 11.735 / 12.134 | 61.981105 | 6.355 | 82.967109 |
| 512 KiB | 1 (1-PCE) | 0.080 / 0.162 | 16.905 / 17.383 | 36.234209 | 3.428 | 155.488428 |

64 MiB random scatter-gather (8,192 x 8 KiB random source/target blocks, 32 iterations, 2-PCE): **68.096307 GB/s**.

## Verification

- `./tools/ugdr format --check` — passed (96 managed files).
- `./tools/ugdr build --build-dir build --json` (CUDA 12.8.93 + Ninja) — passed.
- `clang-tidy -p build` on all added and modified C++ files — passed (0 warnings/errors).
- `python3 tools/check_module_boundaries.py --root . --build-dir build` — passed.
- `python3 tools/check_client_contracts.py --root .` — passed.
- `python3 tools/check_project_docs.py --root .` — passed.
- `python3 tools/project_state.py validate --root .` — passed.
- `ctest --test-dir build --output-on-failure` on NVIDIA A10 — **56/56 tests passed (0 failed, 0 skipped)**.

## Notes

- No Feishu review or acceptance status was modified or inferred.
- Default `ugdr_daemon` backend and all reviewed Client contracts remain unchanged.
