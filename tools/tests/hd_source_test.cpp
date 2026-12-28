// Standalone installer tests. No game files or graphics backend needed.
#include "ps4/hd_source.h"

#include <cassert>
#include <cstdio>
#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace peggle2::ps4;

int main()
{
    const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = fs::temp_directory_path() / ("peggle2-hd-test-" + std::to_string(id));
    if (!fs::create_directory(root)) return 1;
    const auto mod = root / "mods" / "magical_masters" / "main.rsb";
    const auto pack = root / "hd_textures" / "peggle2_hd.pack";
    const auto dlcStamp = mod.parent_path() / "dlc_stamp.txt";
    const auto hdStamp = pack.parent_path() / "hd_source.txt";
    fs::create_directories(mod.parent_path());
    fs::create_directories(pack.parent_path());
    std::string error;

    // Legacy pairs are accepted without creating metadata at launch.
    std::ofstream(mod) << "legacy";
    std::ofstream(pack) << "P2HD";
    assert(!HdSourceMismatch(pack, mod));
    assert(!fs::exists(dlcStamp) && !fs::exists(hdStamp));

    // HD-only rebuild on a legacy installation establishes a matched pair.
    assert(RecordHdSource(pack, mod, error));
    assert(!ReadStamp(dlcStamp).empty() && ReadStamp(dlcStamp) == ReadStamp(hdStamp));
    assert(!HdSourceMismatch(pack, mod));

    // A failed metadata write must leave the original DLC and its matching HD
    // pack installed, even if the replacement RSB has already been built.
    const auto staged = mod.parent_path() / "main.rsb.staged";
    const auto stampTmp = mod.parent_path() / "dlc_stamp.txt.tmp";
    const auto original = ReadStamp(dlcStamp);
    std::ofstream(staged) << "replacement";
    fs::create_directory(stampTmp);
    assert(!CommitDlcBuild(staged, mod, error) && !error.empty());
    assert(!fs::exists(staged) && ReadStamp(mod) == "legacy");
    assert(ReadStamp(dlcStamp) == original && !HdSourceMismatch(pack, mod));
    fs::remove(stampTmp);
#ifdef _WIN32
    // Windows rejects a rename over a read-only stamp, even with a writable directory.
    assert(SetFileAttributesW(dlcStamp.c_str(), FILE_ATTRIBUTE_READONLY));
    std::ofstream(staged) << "replacement";
    assert(!CommitDlcBuild(staged, mod, error));
    assert(SetFileAttributesW(dlcStamp.c_str(), FILE_ATTRIBUTE_NORMAL));
    assert(!fs::exists(stampTmp) && !fs::exists(staged));
    assert(ReadStamp(mod) == "legacy" && ReadStamp(dlcStamp) == original);
    assert(!HdSourceMismatch(pack, mod));
#endif

    // A missing staged file forces the final rename to fail after stamping.
    assert(!CommitDlcBuild(staged, mod, error));
    assert(ReadStamp(dlcStamp) == original && ReadStamp(mod) == "legacy");
    assert(!HdSourceMismatch(pack, mod));

    // Successful retry, followed by cancellation before the HD rebuild.
    std::ofstream(staged) << "replacement";
    assert(CommitDlcBuild(staged, mod, error));
    assert(ReadStamp(mod) == "replacement" && !fs::exists(staged));
    assert(ReadStamp(dlcStamp) != original);
    assert(HdSourceMismatch(pack, mod));
    fs::remove(hdStamp);
    assert(HdSourceMismatch(pack, mod));
    assert(RecordHdSource(pack, mod, error));
    assert(!HdSourceMismatch(pack, mod));

    // A missing DLC stamp cannot authenticate a stamped pack. Removing the
    // overlay must also invalidate the pair, even if its stamp remains.
    fs::remove(dlcStamp);
    assert(HdSourceMismatch(pack, mod));
    assert(RecordHdSource(pack, mod, error));
    fs::remove(mod);
    assert(HdSourceMismatch(pack, mod));
    assert(RecordHdSource(pack, {}, error));
    assert(ReadStamp(hdStamp) == "vanilla" && !HdSourceMismatch(pack, mod));

    // Adding DLC after a vanilla build requires new HD textures.
    fs::remove(dlcStamp);
    std::ofstream(mod) << "new";
    assert(HdSourceMismatch(pack, mod));
    assert(RecordDlcBuild(mod, error));
    assert(HdSourceMismatch(pack, mod));
    assert(RecordHdSource(pack, mod, error));
    assert(!HdSourceMismatch(pack, mod));
    assert(ReadStamp(pack) == "P2HD");

    std::ofstream(hdStamp) << ReadStamp(dlcStamp) << " unexpected";
    assert(HdSourceMismatch(pack, mod));
    std::ofstream(hdStamp, std::ios::trunc).close();
    assert(HdSourceMismatch(pack, mod));
    fs::remove(hdStamp);
    fs::create_directory(hdStamp); // Unwritable as a file on every platform.
    assert(!RecordHdSource(pack, mod, error) && !error.empty());
    assert(HdSourceMismatch(pack, mod));
    fs::remove(pack);
    assert(!HdSourceMismatch(pack, mod));
    fs::remove_all(root);
    std::puts("hd_source_test: ALL PASS");
}
