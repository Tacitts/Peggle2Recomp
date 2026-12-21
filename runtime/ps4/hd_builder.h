// Native multi-threaded C++ 1080p HD atlas pack builder ('P2HD' v1 format).
// Builds game/hd_textures/peggle2_hd.pack directly from Xbox 360 main.rsb + PS4 main.rsb
// with zero Python, pip, or external tools.
#pragma once

#include <atomic>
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

// Build peggle2_hd.pack from Xbox 360 main.rsb (stock or modded) and PS4 CUSA00743 main.rsb.
bool BuildHdPack(const std::filesystem::path& x360RsbPath,
                 const std::filesystem::path& ps4RsbPath,
                 const std::filesystem::path& outPackPath,
                 const HdProgressCallback& progress,
                 const std::atomic<bool>* cancel,
                 HdBuildStats* outStats,
                 std::string& error);

} // namespace peggle2::ps4
