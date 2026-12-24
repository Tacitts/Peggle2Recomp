#include "update_files.h"

#include <array>
#include <charconv>
#include <chrono>
#include <fstream>
#include <mutex>
#include <string_view>
#include <vector>

namespace peggle2::update
{
    using Version = std::array<unsigned, 3>;

    static bool ParseVersion(std::string_view text, Version& result)
    {
        if (!text.empty() && text.front() == 'v') text.remove_prefix(1);
        for (size_t i = 0; i < result.size(); ++i)
        {
            if (i)
            {
                if (text.empty() || text.front() != '.') return false;
                text.remove_prefix(1);
            }
            auto n = std::from_chars(text.data(), text.data() + text.size(), result[i]);
            if (n.ec != std::errc{}) return false;
            text.remove_prefix(n.ptr - text.data());
        }
        return text.empty();
    }

    bool IsNewer(const std::string& current, const std::string& candidate)
    {
        Version installed{}, latest{};
        // git describe builds may be replaced manually, but never downgrade their base tag.
        return ParseVersion(candidate, latest) &&
               ParseVersion(std::string_view(current).substr(0, current.find('-')), installed) &&
               latest > installed;
    }

    bool WriteText(const fs::path& path, const std::string& data)
    {
        static std::mutex lock;
        std::lock_guard<std::mutex> guard(lock);
        auto temp = path;
        temp += ".tmp";
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(data.data(), std::streamsize(data.size()));
        out.close();
        std::error_code ec;
        if (out)
        {
            fs::rename(temp, path, ec);
            if (!ec) return true;
        }
        fs::remove(temp, ec);
        return false;
    }

    bool BackupSaves(const fs::path& root, const std::string& version)
    {
        // Also run on first launch: v0.5.3 and manual installs cannot call the new updater.
        if (version.empty() || version.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-_+") != std::string::npos)
            return false;
        const auto backup = root / "userdata" / "backups" / ("before-" + version);
        const auto temp = backup.parent_path() / (".pending-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::error_code ec;
        if (fs::is_regular_file(backup / "complete", ec)) return true;

        std::vector<fs::path> files;
        for (const auto* name : {"userdata/content/00000001", "userdata/profile", "userdata/achievements.ini",
                                 "peggle2_settings.ini", "controller_slots.txt"})
        {
            auto src = root / name;
            if (!fs::exists(src, ec)) { if (ec) return false; continue; }
            if (fs::is_regular_file(src, ec)) files.push_back(src);
            else
            {
                for (fs::recursive_directory_iterator it(src, ec), end; !ec && it != end; it.increment(ec))
                {
                    if (it->is_regular_file(ec)) files.push_back(it->path());
                    if (ec) return false;
                }
                if (ec) return false;
            }
        }
        if (files.empty()) return true;
        fs::create_directories(backup.parent_path(), ec);
        if (ec || !fs::create_directory(temp, ec)) return false;
        for (const auto& src : files)
        {
            auto dst = temp / src.lexically_relative(root);
            fs::create_directories(dst.parent_path(), ec);
            if (ec || !fs::copy_file(src, dst, ec)) break;
        }
        if (!ec && WriteText(temp / "complete", version + "\n"))
        {
            fs::rename(temp, backup, ec);
            if (!ec) return true;
        }
        fs::remove_all(temp, ec);
        return fs::is_regular_file(backup / "complete", ec);
    }

    // Only clean a successful transaction. Never sweep *.old in the data folder
    // or the parent of a macOS bundle (which can be /Applications).
    void CleanupPrevious(const fs::path& root)
    {
        const auto dir = root / ".peggle2-previous";
        std::error_code ec;
        if (fs::is_symlink(dir, ec) || !fs::is_regular_file(dir / "installed", ec)) return;
        for (const auto* file : {"Peggle2.exe", "Peggle2", "dxcompiler.dll", "dxil.dll", "libdxcompiler.so",
                                 "LICENSE", "THIRD_PARTY_LICENSES.md"})
        {
            if (fs::is_regular_file(dir / file, ec))
            {
                fs::remove(dir / file, ec);
                if (ec) return; // still in use by the parent process
            }
        }
        fs::remove(dir / "installed", ec);
        fs::remove(dir, ec);
    }

    bool InstallFiles(const fs::path& source, const fs::path& self, bool windows, std::string& error)
    {
        const auto root = self.parent_path();
        const auto previous = root / ".peggle2-previous";
        const std::string exe = windows ? "Peggle2.exe" : "Peggle2";
        std::vector<std::string> names = windows ? std::vector<std::string>{"dxcompiler.dll", "dxil.dll"}
                                                : std::vector<std::string>{"libdxcompiler.so"};
        std::error_code ec;
        for (const auto* name : {"LICENSE", "THIRD_PARTY_LICENSES.md"})
            if (fs::exists(source / name, ec)) names.emplace_back(name);
        names.push_back(exe); // swap the running program last
        for (const auto& name : names)
        {
            auto file = source / name;
            if (!fs::is_regular_file(fs::symlink_status(file, ec)) || fs::file_size(file, ec) == 0 || ec)
            {
                error = "Incomplete update: missing or empty " + name + ".";
                return false;
            }
        }
        if (!windows)
        {
            fs::permissions(source / exe, fs::perms::owner_exec, fs::perm_options::add, ec);
            if (ec) { error = "Cannot make the update executable."; return false; }
        }
        CleanupPrevious(root);
        if (!fs::create_directory(previous, ec))
        {
            error = "Cannot create the rollback folder. Check .peggle2-previous before retrying.";
            return false;
        }
        struct Change { fs::path dst, old; bool saved, installed; };
        std::vector<Change> changes;
        auto rollback = [&] {
            bool restored = true;
            for (auto it = changes.rbegin(); it != changes.rend(); ++it)
            {
                std::error_code rc;
                if (it->installed) fs::remove(it->dst, rc);
                if (!rc && it->saved) fs::rename(it->old, it->dst, rc);
                if (rc) restored = false;
            }
            if (restored) fs::remove(previous, ec);
            else error += " Recovery files remain in .peggle2-previous.";
            return false;
        };
        for (const auto& name : names)
        {
            auto dst = name == exe ? self : root / name;
            changes.push_back({dst, previous / name, false, false});
            auto& entry = changes.back();
            error = "Could not replace " + name + ".";
            // Both paths are on the installation volume, so no partially copied
            // file becomes visible. Loaded Windows DLLs can be renamed in place.
            if (fs::exists(dst, ec))
            {
                if (!fs::is_regular_file(fs::symlink_status(dst, ec))) return rollback();
                fs::rename(dst, entry.old, ec);
                if (ec) return rollback();
                entry.saved = true;
            }
            if (ec) return rollback();
            fs::rename(source / name, dst, ec);
            if (ec) return rollback();
            entry.installed = true;
        }
        if (!WriteText(previous / "installed", exe + "\n"))
        {
            error = "Could not finalize the update.";
            return rollback();
        }
        error.clear();
        return true;
    }
}
