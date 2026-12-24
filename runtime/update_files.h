#pragma once
#include <filesystem>
#include <string>

namespace peggle2::update
{
    namespace fs = std::filesystem;
    bool IsNewer(const std::string& current, const std::string& candidate);
    bool BackupSaves(const fs::path& root, const std::string& version);
    bool WriteText(const fs::path& path, const std::string& data);
    // Flat Windows and Linux releases. Only replace files owned by the port.
    bool InstallFiles(const fs::path& source, const fs::path& self, bool windows, std::string& error);
    void CleanupPrevious(const fs::path& root);
}
