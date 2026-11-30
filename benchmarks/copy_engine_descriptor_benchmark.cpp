#include "gpu/copy_engine.hpp"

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
#include <random>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kTotalBytes = 512 * 1024;
constexpr std::size_t kRandomBufferBytes = 64 * 1024 * 1024;
constexpr std::size_t kRandomBlockBytes = 8 * 1024;
constexpr std::array<std::size_t, 7> kDescriptorBytes{
    8 * 1024, 16 * 1024, 32 * 1024, 64 * 1024, 128 * 1024, 256 * 1024, 512 * 1024};

struct Options {
    std::uint64_t warmup_iterations = 100;
    std::uint64_t latency_iterations = 1000;
    std::uint64_t bandwidth_iterations = 8192;
    std::uint64_t random_iterations = 32;
    std::size_t channels = 2;
};

bool parse_u64(const char *text, std::uint64_t *value) {
    if (text == nullptr || text[0] == '\0' || value == nullptr) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0) {
        return false;
    }
    *value = parsed;
    return true;
}

bool parse_options(int argc, char **argv, Options *options) {
    if (options == nullptr) {
        return false;
    }
    for (int index = 1; index < argc; ++index) {
        const char *const argument = argv[index];
        if (std::strcmp(argument, "--help") == 0) {
            std::printf("usage: %s [--warmup N] [--latency-iterations N] "
                        "[--bandwidth-iterations N] [--random-iterations N] [--channels N]\n",
                        argv[0]);
            return false;
        }
        if (index + 1 >= argc) {
            return false;
        }
        std::uint64_t value = 0;
        if (!parse_u64(argv[++index], &value)) {
            return false;
        }
        if (std::strcmp(argument, "--warmup") == 0) {
            options->warmup_iterations = value;
        } else if (std::strcmp(argument, "--latency-iterations") == 0) {
            options->latency_iterations = value;
        } else if (std::strcmp(argument, "--bandwidth-iterations") == 0) {
            options->bandwidth_iterations = value;
        } else if (std::strcmp(argument, "--random-iterations") == 0) {
            options->random_iterations = value;
        } else if (std::strcmp(argument, "--channels") == 0) {
            if (value > 4) {
                return false;
            }
            options->channels = static_cast<std::size_t>(value);
        } else {
            return false;
        }
    }
    return true;
}

double percentile(const std::vector<double> &sorted, double fraction) {
    if (sorted.empty()) {
        return 0.0;
    }
    const double position = fraction * static_cast<double>(sorted.size() - 1);
    const std::size_t lower = static_cast<std::size_t>(position);
    const std::size_t upper = std::min(lower + 1, sorted.size() - 1);
    const double weight = position - static_cast<double>(lower);
    return sorted[lower] * (1.0 - weight) + sorted[upper] * weight;
}

bool benchmark_descriptor_case(const Options &options,
                               std::vector<std::unique_ptr<ugdr::gpu::CopyEngineChannel>> &channels,
                               const ugdr::gpu::CopyEngineMemoryRegion &src_vram,
                               const ugdr::gpu::CopyEngineMemoryRegion &dst_vram,
                               const ugdr::gpu::CopyEngineMemoryRegion &host_verify,
                               const std::vector<std::uint8_t> &expected,
                               std::size_t descriptor_bytes) {
    const std::size_t descriptor_count = kTotalBytes / descriptor_bytes;
    const std::size_t active_channels = std::min(channels.size(), descriptor_count);

    auto submit_once = [&]() {
        std::array<std::uint32_t, 4> seqs{};
        for (std::size_t ch = 0; ch < active_channels; ++ch) {
            channels[ch]->begin_batch();
        }
        for (std::size_t idx = 0; idx < descriptor_count; ++idx) {
            const std::size_t ch = idx % active_channels;
            const std::uint64_t offset = static_cast<std::uint64_t>(idx) * descriptor_bytes;
            channels[ch]->post_copy(ugdr::gpu::CopyEngineCopyDescriptor{
                src_vram.gpu_va + offset, dst_vram.gpu_va + offset,
                static_cast<std::uint32_t>(descriptor_bytes), true});
        }
        for (std::size_t ch = 0; ch < active_channels; ++ch) {
            seqs[ch] = channels[ch]->commit_batch(true);
        }
        return seqs;
    };

    for (std::uint64_t iter = 0; iter < options.warmup_iterations; ++iter) {
        const auto seqs = submit_once();
        for (std::size_t ch = 0; ch < active_channels; ++ch) {
            channels[ch]->wait_seq(seqs[ch]);
        }
    }

    std::vector<double> submit_samples;
    std::vector<double> completion_samples;
    submit_samples.reserve(options.latency_iterations);
    completion_samples.reserve(options.latency_iterations);
    for (std::uint64_t iter = 0; iter < options.latency_iterations; ++iter) {
        const auto begin = Clock::now();
        const auto seqs = submit_once();
        const auto submitted = Clock::now();
        for (std::size_t ch = 0; ch < active_channels; ++ch) {
            channels[ch]->wait_seq(seqs[ch]);
        }
        const auto completed = Clock::now();
        submit_samples.push_back(
            std::chrono::duration<double, std::micro>(submitted - begin).count());
        completion_samples.push_back(
            std::chrono::duration<double, std::micro>(completed - begin).count());
    }
    std::sort(submit_samples.begin(), submit_samples.end());
    std::sort(completion_samples.begin(), completion_samples.end());

    const auto wall_begin = Clock::now();
    std::array<std::uint32_t, 4> last_seqs{};
    constexpr std::uint64_t kMaxInflight = 16;
    std::vector<std::array<std::uint32_t, 4>> ring(kMaxInflight);
    for (std::uint64_t iter = 0; iter < options.bandwidth_iterations; ++iter) {
        if (iter >= kMaxInflight) {
            const auto &older = ring[iter % kMaxInflight];
            for (std::size_t ch = 0; ch < active_channels; ++ch) {
                channels[ch]->wait_seq(older[ch]);
            }
        }
        last_seqs = submit_once();
        ring[iter % kMaxInflight] = last_seqs;
    }
    for (std::size_t ch = 0; ch < active_channels; ++ch) {
        channels[ch]->wait_seq(last_seqs[ch]);
    }
    const double wall_seconds = std::chrono::duration<double>(Clock::now() - wall_begin).count();
    const double logical_bytes =
        static_cast<double>(kTotalBytes) * static_cast<double>(options.bandwidth_iterations);
    const double wall_bandwidth = logical_bytes / wall_seconds / 1'000'000'000.0;
    if (!std::isfinite(wall_bandwidth)) {
        return false;
    }

    // Read back via CE D2H to verify correctness without CUDA runtime
    std::memset(host_verify.cpu_address, 0, kTotalBytes);
    channels[0]->begin_batch();
    channels[0]->post_copy(ugdr::gpu::CopyEngineCopyDescriptor{
        dst_vram.gpu_va, host_verify.gpu_va, static_cast<std::uint32_t>(kTotalBytes), false});
    const std::uint32_t verify_seq = channels[0]->commit_batch(true);
    channels[0]->wait_seq(verify_seq);
    if (std::memcmp(host_verify.cpu_address, expected.data(), kTotalBytes) != 0) {
        return false;
    }

    std::printf("benchmark=copy_engine_descriptor channels=%zu total_bytes=%zu "
                "descriptor_bytes=%zu descriptor_count=%zu warmup=%llu latency_iterations=%llu "
                "bandwidth_iterations=%llu submit_p50_us=%.3f submit_p99_us=%.3f "
                "completion_p50_us=%.3f completion_p99_us=%.3f "
                "wall_bandwidth_GB_per_s=%.6f correctness_passed=1\n",
                active_channels, kTotalBytes, descriptor_bytes, descriptor_count,
                static_cast<unsigned long long>(options.warmup_iterations),
                static_cast<unsigned long long>(options.latency_iterations),
                static_cast<unsigned long long>(options.bandwidth_iterations),
                percentile(submit_samples, 0.50), percentile(submit_samples, 0.99),
                percentile(completion_samples, 0.50), percentile(completion_samples, 0.99),
                wall_bandwidth);
    return true;
}

bool benchmark_random_scatter(const Options &options,
                              std::vector<std::unique_ptr<ugdr::gpu::CopyEngineChannel>> &channels,
                              const ugdr::gpu::CopyEngineMemoryRegion &src_vram,
                              const ugdr::gpu::CopyEngineMemoryRegion &dst_vram) {
    const std::size_t num_blocks = kRandomBufferBytes / kRandomBlockBytes;
    std::vector<std::uint32_t> src_perm(num_blocks);
    std::vector<std::uint32_t> dst_perm(num_blocks);
    std::iota(src_perm.begin(), src_perm.end(), 0U);
    std::iota(dst_perm.begin(), dst_perm.end(), 0U);
    std::mt19937 rng(0x55474452U);
    std::shuffle(src_perm.begin(), src_perm.end(), rng);
    std::shuffle(dst_perm.begin(), dst_perm.end(), rng);

    const std::size_t active_channels = channels.size();
    constexpr std::size_t kChunk = 64;

    auto run_once = [&]() {
        std::array<std::uint32_t, 4> seqs{};
        for (std::size_t base = 0; base < num_blocks; base += kChunk * active_channels) {
            for (std::size_t ch = 0; ch < active_channels; ++ch) {
                const std::size_t ch_start = base + ch * kChunk;
                if (ch_start >= num_blocks) {
                    continue;
                }
                const std::size_t ch_end = std::min(ch_start + kChunk, num_blocks);
                channels[ch]->begin_batch();
                for (std::size_t idx = ch_start; idx < ch_end; ++idx) {
                    const std::uint64_t src_off =
                        static_cast<std::uint64_t>(src_perm[idx]) * kRandomBlockBytes;
                    const std::uint64_t dst_off =
                        static_cast<std::uint64_t>(dst_perm[idx]) * kRandomBlockBytes;
                    channels[ch]->post_copy(ugdr::gpu::CopyEngineCopyDescriptor{
                        src_vram.gpu_va + src_off, dst_vram.gpu_va + dst_off,
                        static_cast<std::uint32_t>(kRandomBlockBytes), true});
                }
                seqs[ch] = channels[ch]->commit_batch(true);
            }
        }
        for (std::size_t ch = 0; ch < active_channels; ++ch) {
            channels[ch]->wait_seq(seqs[ch]);
        }
    };

    run_once();
    const auto begin = Clock::now();
    for (std::uint64_t iter = 0; iter < options.random_iterations; ++iter) {
        run_once();
    }
    const double wall_seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    const double total_bytes =
        static_cast<double>(kRandomBufferBytes) * static_cast<double>(options.random_iterations);
    const double bandwidth = total_bytes / wall_seconds / 1'000'000'000.0;
    if (!std::isfinite(bandwidth)) {
        return false;
    }

    std::printf("benchmark=copy_engine_random_scatter channels=%zu buffer_bytes=%zu "
                "block_bytes=%zu block_count=%zu iterations=%llu wall_seconds=%.6f "
                "wall_bandwidth_GB_per_s=%.6f\n",
                active_channels, kRandomBufferBytes, kRandomBlockBytes, num_blocks,
                static_cast<unsigned long long>(options.random_iterations), wall_seconds,
                bandwidth);
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    Options options;
    if (!parse_options(argc, argv, &options)) {
        return argc == 2 && std::strcmp(argv[1], "--help") == 0 ? 0 : 2;
    }

    ugdr::gpu::CopyEngineContext context;
    if (context.initialize(0) != 0) {
        return 77;
    }
    const std::vector<std::uint32_t> engines = context.probe_copy_engines();
    if (engines.empty()) {
        return 77;
    }

    const std::size_t channel_count = std::min(options.channels, engines.size());
    std::vector<std::unique_ptr<ugdr::gpu::CopyEngineChannel>> channels;
    channels.reserve(channel_count);
    for (std::size_t idx = 0; idx < channel_count; ++idx) {
        auto channel = std::make_unique<ugdr::gpu::CopyEngineChannel>();
        if (channel->initialize(&context, engines[idx], false) != 0) {
            return 3;
        }
        channels.push_back(std::move(channel));
    }

    ugdr::gpu::CopyEngineMemoryRegion src_vram{};
    ugdr::gpu::CopyEngineMemoryRegion dst_vram{};
    ugdr::gpu::CopyEngineMemoryRegion host_stage{};
    if (context.allocate_vram_mr(kRandomBufferBytes, &src_vram) != 0 ||
        context.allocate_vram_mr(kRandomBufferBytes, &dst_vram) != 0 ||
        context.allocate_host_mr(kTotalBytes, false, &host_stage) != 0) {
        (void)context.deregister_mr(&host_stage);
        (void)context.deregister_mr(&dst_vram);
        (void)context.deregister_mr(&src_vram);
        return 4;
    }

    std::vector<std::uint8_t> expected(kTotalBytes);
    for (std::size_t idx = 0; idx < expected.size(); ++idx) {
        expected[idx] = static_cast<std::uint8_t>((idx * 37U + 11U) & 0xFFU);
    }
    std::memcpy(host_stage.cpu_address, expected.data(), expected.size());
    channels[0]->begin_batch();
    channels[0]->post_copy(ugdr::gpu::CopyEngineCopyDescriptor{
        host_stage.gpu_va, src_vram.gpu_va, static_cast<std::uint32_t>(kTotalBytes), false});
    const std::uint32_t init_seq = channels[0]->commit_batch(true);
    channels[0]->wait_seq(init_seq);

    int exit_code = 0;
    for (const std::size_t descriptor_bytes : kDescriptorBytes) {
        if (!benchmark_descriptor_case(options, channels, src_vram, dst_vram, host_stage, expected,
                                       descriptor_bytes)) {
            exit_code = 5;
            break;
        }
    }
    if (exit_code == 0 && !benchmark_random_scatter(options, channels, src_vram, dst_vram)) {
        exit_code = 6;
    }

    channels.clear();
    (void)context.deregister_mr(&host_stage);
    (void)context.deregister_mr(&dst_vram);
    (void)context.deregister_mr(&src_vram);
    return exit_code;
}
