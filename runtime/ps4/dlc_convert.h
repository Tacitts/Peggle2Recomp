// Native C++ PS4 -> Xbox 360 resource group / sprite / atlas converter.
// Adapted from ChanseyIsTheBest/peggle2-nx tools/ps4_dlc/convert.py (GPL-3.0).
#pragma once

#include "ps4/rsb.h"
#include "ps4/rton.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace peggle2::ps4
{

struct ConvertedPacket
{
    std::string name;
    uint32_t res = 0; // 720 or 0
    std::string lang;
    std::vector<RsbWriter::TextureInput> textures;
    std::vector<std::pair<std::string, std::vector<uint8_t>>> files;
};

struct ConvertedComposite
{
    std::string name;
    std::vector<ConvertedPacket> packets;
    std::vector<RtonValue> groups; // [0] = composite group, [1..] = simple subgroups
    std::string info;
};

// Manifest integer & string helpers matching PopCap's RTON encoding.
RtonValue RtonNum(int64_t v);
RtonValue RtonStr(const std::string& s);

// Scan a PopAnim (.pam) binary blob for "file|IMAGE_ID" references.
std::vector<std::string> ExtractPamImages(const std::vector<uint8_t>& data);

// Convert an entire PS4 composite into Xbox 360 720p packets + manifest groups.
bool ConvertComposite(const RsbArchive& ps4,
                      const std::unordered_map<std::string, const RtonValue*>& ps4Groups,
                      const std::string& name,
                      ConvertedComposite& out,
                      std::string& error);

// Convert a selection of PS4 image/plain resource IDs into a new 360-style composite.
bool ConvertSelection(const RsbArchive& ps4,
                      const std::unordered_map<std::string, const RtonValue*>& ps4Groups,
                      const std::string& name,
                      const std::unordered_map<std::string, std::vector<std::string>>& imagesByGroup,
                      const std::unordered_map<std::string, std::vector<std::string>>& plainByGroup,
                      const std::unordered_map<std::string, std::pair<uint32_t, uint32_t>>* sizeOverrides,
                      ConvertedComposite& out,
                      std::string& error);

// Assign resource slots to all resources in `groups`, reusing existing IDs in `slots`.
uint32_t AssignSlots(std::vector<RtonValue>& groups,
                     std::unordered_map<std::string, uint32_t>& slots,
                     uint32_t nextSlot);

} // namespace peggle2::ps4
