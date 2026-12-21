// Native C++ PS4 ATRAC9 -> Xbox 360 PCM16 Wwise audio & music merger.
// Uses the already-linked libavcodec (AV_CODEC_ID_ATRAC9) in-process — zero external tools.
// Adapted from ChanseyIsTheBest/peggle2-nx tools/ps4_dlc/{at9,wwise,wwise_merge,sound,music}.py (GPL-3.0).
#pragma once

#include "ps4/rsb.h"
#include "ps4/rton.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace peggle2::ps4
{

struct AudioBuildCallbacks
{
    std::function<bool(const std::string& group,
                       const std::unordered_map<std::string, std::vector<uint8_t>>& files,
                       std::string& error)> addPlainFiles;
    std::function<void(const std::string& status)> onStatus;
    const std::atomic<bool>* cancel = nullptr;
};

struct AudioBuildStats
{
    uint32_t sfxMedia = 0;
    uint32_t musicMedia = 0;
    uint32_t streamedFiles = 0;
};

// Decode PS4 ATRAC9 SFX, voices, ambience, and Windy/Jimmy music via libavcodec,
// merge Wwise GLOBAL_DATA.BNK, and register new banks (FairyArea.bnk, Jimmy.bnk, Desert.bnk)
// and StreamingWaves into the RsbWriter and manifest.
bool AddPs4SoundAndMusic(const RsbArchive& x360,
                         const RsbArchive& ps4,
                         RsbWriter& writer,
                         RtonValue& manifest,
                         std::unordered_map<std::string, uint32_t>& slots,
                         uint32_t& nextSlot,
                         std::unordered_set<std::string>& haveGroups,
                         const AudioBuildCallbacks& cb,
                         AudioBuildStats* outStats,
                         std::string& error);

} // namespace peggle2::ps4
