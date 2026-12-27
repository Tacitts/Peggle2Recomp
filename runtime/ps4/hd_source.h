// Installer metadata only. P2HD v1 keys depend on the exact texture bytes in
// the source RSB, which can change even between builds of the same DLC version.
#pragma once

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

namespace peggle2::ps4
{
inline std::string ReadStamp(const std::filesystem::path& file)
{
    std::ifstream in(file);
    std::string stamp;
    // A partial or malformed sidecar must not match just by its first token.
    in.width(128);
    if (!(in >> stamp)) return {};
    in >> std::ws;
    return in.eof() && !in.bad() ? stamp : std::string{};
}

inline bool WriteStamp(const std::filesystem::path& file, const std::string& stamp, std::string& error)
{
    std::ofstream out(file, std::ios::trunc);
    out << stamp << '\n';
    out.close();
    if (out) return true;
    error = "Content was built but the installer could not write " + file.filename().string() + ".";
    return false;
}

inline bool RecordDlcBuild(const std::filesystem::path& modRsb, std::string& error)
{
    // Each completed conversion gets its own identity, independent of DLC version.
    const auto file = modRsb.parent_path() / "dlc_stamp.txt";
    const auto id = std::chrono::system_clock::now().time_since_epoch().count();
    auto stamp = "dlc-" + std::to_string(id);
    if (stamp == ReadStamp(file)) stamp += "-new"; // Coarse or adjusted system clock.
    return WriteStamp(file, stamp, error);
}

inline bool RecordHdSource(const std::filesystem::path& pack, const std::filesystem::path& modRsb,
                           std::string& error)
{
    std::string source = "vanilla";
    if (!modRsb.empty())
    {
        const auto file = modRsb.parent_path() / "dlc_stamp.txt";
        source = ReadStamp(file);
        // An HD-only rebuild may be the first stamped operation on a legacy pair.
        if (source.empty() || source == "vanilla")
        {
            if (!RecordDlcBuild(modRsb, error)) return false;
            source = ReadStamp(file);
            if (source.empty()) { error = "Could not read the new DLC stamp."; return false; }
        }
    }
    return WriteStamp(pack.parent_path() / "hd_source.txt", source, error);
}

inline bool HdSourceMismatch(const std::filesystem::path& pack, const std::filesystem::path& modRsb)
{
    std::error_code ec;
    if (pack.empty() || !std::filesystem::is_regular_file(pack, ec)) return false;
    const auto hdFile = pack.parent_path() / "hd_source.txt";
    const auto dlcFile = modRsb.parent_path() / "dlc_stamp.txt";
    const bool hasDlc = std::filesystem::is_regular_file(modRsb, ec);
    if (!std::filesystem::exists(hdFile, ec))
    {
        // Leave existing unstamped installations alone. Never stamp on launch.
        return hasDlc && std::filesystem::exists(dlcFile, ec);
    }
    const auto source = ReadStamp(hdFile);
    if (!hasDlc) return source != "vanilla";
    return source.empty() || source == "vanilla" || source != ReadStamp(dlcFile);
}
} // namespace peggle2::ps4
