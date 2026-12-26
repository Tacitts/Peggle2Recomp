#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace peggle2::ps4
{
// Level strings have a byte length immediately before the name. The next
// field can start with an uppercase byte and must not become part of the ID.
inline bool CollectBoardImages(const std::vector<uint8_t>& bytes, std::set<std::string>& ids, std::string& error)
{
    if (bytes.empty()) return true;
    const std::string_view data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    constexpr std::string_view prefix = "IMAGE_BOARD_";
    for (size_t pos = 0; (pos = data.find(prefix, pos)) != std::string_view::npos;)
    {
        const size_t size = pos ? bytes[pos - 1] : 0;
        if (size <= prefix.size() || size > data.size() - pos ||
            data.substr(pos, size).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string_view::npos)
        {
            error = "Invalid board image reference at level offset " + std::to_string(pos);
            return false;
        }
        ids.emplace(data.substr(pos, size));
        pos += size;
    }
    return true;
}
}
