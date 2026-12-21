// Native C++ Peggle 2: Magical Masters DLC RSB overlay builder.
// Adapted from ChanseyIsTheBest/peggle2-nx tools/ps4_dlc/build_mod.py (GPL-3.0).
// Builds game/mods/magical_masters/main.rsb directly from Xbox 360 main.rsb + PS4 main.rsb
// with zero Python or external tools.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace peggle2::ps4
{

using DlcProgressCallback = std::function<void(uint32_t step, uint32_t totalSteps, const std::string& status)>;

struct DlcBuildStats
{
    uint32_t groupsTotal = 0;
    uint32_t slotsAdded = 0;
    uint64_t outputBytes = 0;
};

// Build modded main.rsb containing Magical Masters content (Windy, Jimmy, Garden/Spooky costumes,
// Areas 7 & 8 levels/trials, strings, select screen, multiplayer lobby, videos, unlocks).
bool BuildMagicalMastersMod(const std::filesystem::path& x360RsbPath,
                            const std::filesystem::path& ps4RsbPath,
                            const std::filesystem::path& outRsbPath,
                            const DlcProgressCallback& progress,
                            const std::atomic<bool>* cancel,
                            DlcBuildStats* outStats,
                            std::string& error);

} // namespace peggle2::ps4
