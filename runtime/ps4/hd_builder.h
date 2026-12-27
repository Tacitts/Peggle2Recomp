// Native multi-threaded C++ 1080p HD atlas pack builder ('P2HD' v1 format).
// Builds game/hd_textures/peggle2_hd.pack directly from Xbox 360 main.rsb + PS4 main.rsb
// with zero Python, pip, or external tools.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace peggle2::ps4
{

using HdProgressCallback = std::function<void(uint32_t doneGroups, uint32_t totalGroups, const std::string& status)>;

struct HdBuildStats
{
    uint32_t atlasesBuilt = 0;
    uint32_t spritesReplaced = 0;
    uint32_t spritesKept = 0;
    uint64_t packBytes = 0;
};

struct HdBuildLimits
{
    unsigned workers;
    size_t cacheBytesPerWorker;
};

// Each worker also holds raw groups, resampling buffers and an output atlas.
// Budget 576 MiB each from 40% of RAM. Unknown RAM keeps the CPU-only limit.
constexpr HdBuildLimits HdLimitsFor(unsigned cpus, size_t jobs, uint64_t ram)
{
    const unsigned cpuLimit = cpus >= 4 ? std::min(cpus - 2, unsigned(uint64_t(cpus) * 3 / 4))
                                        : (cpus > 1 ? cpus - 1 : 1);
    const uint64_t memoryLimit = ram ? (ram / 5 * 2) / (576ull << 20) : cpuLimit;
    const auto workers = std::min<uint64_t>({cpuLimit, jobs, memoryLimit});
    const bool lowMemory = ram != 0 && ram <= (8ull << 30);
    return {unsigned(std::max<uint64_t>(1, workers)), (lowMemory ? 96u : 192u) << 20};
}

// Build peggle2_hd.pack from Xbox 360 main.rsb (stock or modded) and PS4 CUSA00743 main.rsb.
bool BuildHdPack(const std::filesystem::path& x360RsbPath,
                 const std::filesystem::path& ps4RsbPath,
                 const std::filesystem::path& outPackPath,
                 const HdProgressCallback& progress,
                 const std::atomic<bool>* cancel,
                 HdBuildStats* outStats,
                 std::string& error);

} // namespace peggle2::ps4
