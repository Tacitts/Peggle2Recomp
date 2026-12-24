// Standalone regression tests. The game and its assets are not required.
#include "update_files.h"

#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace peggle2::update;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

static void Put(const fs::path& path, const std::string& data)
{
    fs::create_directories(path.parent_path());
    CHECK(WriteText(path, data));
}

static std::string Read(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    CHECK(in);
    return {std::istreambuf_iterator<char>(in), {}};
}

static void TestBackups(const fs::path& root)
{
    CHECK(BackupSaves(root, "v0.5.4"));
    CHECK(!fs::exists(root / "userdata"));
    CHECK(!BackupSaves(root, "../bad"));
    const auto* saves = "userdata/content/00000001/PROFILE/DATA";
    const auto* settings = "peggle2_settings.ini";
    const auto paths = {saves, "userdata/profile/settings.bin", "userdata/profile/settings_p2.bin",
                         "userdata/achievements.ini", settings, "controller_slots.txt"};
    for (auto path : paths) Put(root / path, std::string(path) + std::string("\0x", 2));
    Put(root / "userdata/capture/cache", "skip");
    CHECK(BackupSaves(root, "v0.5.4"));
    const auto backup = root / "userdata/backups/before-v0.5.4";
    CHECK(fs::exists(backup / "complete"));
    CHECK(!fs::exists(backup / "userdata/capture"));
    for (auto path : paths) CHECK(Read(backup / path) == Read(root / path));
    Put(root / saves, "new progress");
    CHECK(BackupSaves(root, "v0.5.4"));
    CHECK(Read(backup / saves) != "new progress");
    CHECK(BackupSaves(root, "v0.5.5"));
    CHECK(Read(root / "userdata/backups/before-v0.5.5" / saves) == "new progress");
    fs::create_directory(root / "peggle2_settings.ini.tmp");
    CHECK(!WriteText(root / settings, "bad"));
    CHECK(Read(root / settings) == Read(backup / settings));
    Put(root / "userdata/backups/before-v0.5.6/block", "incomplete");
    CHECK(!BackupSaves(root, "v0.5.6"));
    CHECK(!fs::exists(root / "userdata/backups/before-v0.5.6/complete"));
}

static void TestInstall(const fs::path& root, bool windows)
{
    const auto stage = root / "stage";
    const auto self = root / (windows ? "Custom.exe" : "Peggle2");
    const auto exe = stage / (windows ? "Peggle2.exe" : "Peggle2");
    const auto lib = windows ? "dxcompiler.dll" : "libdxcompiler.so";
    const auto previous = root / ".peggle2-previous";
    std::string error;
    Put(self, "old");
    Put(root / lib, "original");
    Put(exe, "new");
    CHECK(!InstallFiles(stage, self, windows, error)); // missing library
    CHECK(Read(self) == "old");
    auto populate = [&] {
        Put(stage / lib, "replacement");
        if (windows) Put(stage / "dxil.dll", "new file");
        Put(stage / "LICENSE", "license");
    };
    populate();
    Put(exe, "");
    CHECK(!InstallFiles(stage, self, windows, error));
    CHECK(Read(root / lib) == "original");
    Put(exe, "new");
    // Force failure after the first library has already been swapped.
    fs::create_directory(root / "LICENSE");
    CHECK(!InstallFiles(stage, self, windows, error));
    CHECK(Read(self) == "old" && Read(root / lib) == "original");
    CHECK(!fs::exists(root / "dxil.dll") && !fs::exists(previous));
    fs::remove(root / "LICENSE");
    populate();
    const auto keep = {"userdata/content/00000001/PROFILE/DATA", "peggle2_settings.ini",
                       "game/mod", "controller_slots.txt", "notes.old", "other.old.exe", "backup.old/file"};
    for (auto path : keep)
    {
        Put(root / path, "keep");
        Put(stage / path, "unexpected");
    }
    Put(previous / lib, "interrupted");
    CHECK(!InstallFiles(stage, self, windows, error));
    CHECK(Read(previous / lib) == "interrupted");
    fs::remove(previous / lib);
    fs::remove(previous);
    CHECK(InstallFiles(stage, self, windows, error));
    CHECK(error.empty());
    CHECK(Read(self) == "new" && Read(root / lib) == "replacement");
    CHECK(Read(previous / lib) == "original");
#ifndef _WIN32
    if (!windows) CHECK((fs::status(self).permissions() & fs::perms::owner_exec) != fs::perms::none);
#endif
    CleanupPrevious(root);
    CHECK(!fs::exists(previous));
    for (auto path : keep) CHECK(Read(root / path) == "keep");
}

int main()
{
    auto root = fs::temp_directory_path() / ("Peggle2-update-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    CHECK(fs::create_directory(root));
    try
    {
        CHECK(IsNewer("v0.5.9", "v0.5.10"));
        CHECK(IsNewer("v0.5.3-6-gabcdef-dirty", "v0.6.0"));
        CHECK(!IsNewer("v0.5.3", "0.5.3"));
        CHECK(!IsNewer("v0.5.3-dirty", "v0.5.3"));
        CHECK(!IsNewer("v0.6.0", "v0.5.99"));
        CHECK(!IsNewer("dev", "v1.0.0"));
        CHECK(!IsNewer("v0.5.3", "v0.5.4-beta"));
        CHECK(!IsNewer("v0.5.3", "v0.5."));
        TestBackups(root / "saves");
        TestInstall(root / "Windows", true);
        TestInstall(root / "Linux", false);
    }
    catch (const std::exception& e)
    {
        std::cerr << "FAILED: " << e.what() << " in " << root << '\n';
        fs::remove_all(root);
        return 1;
    }
    fs::remove_all(root);
    std::cout << "Update and save preservation tests passed.\n";
}
