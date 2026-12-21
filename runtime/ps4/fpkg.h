// Clean-room native C++ PS4 fPKG (PFS0 / PFSC) reader and game_data/main.rsb extractor.
// Uses Windows CNG (bcrypt.lib) for SHA-256, HMAC-SHA256, and AES-128-XTS, and zlib for PFSC.
// Uses ONLY the public all-zero fPKG passcode ("00000000000000000000000000000000").
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace peggle2::ps4
{

struct PkgInfo
{
    bool isPkg = false;
    bool isFpkg = false;
    bool isEntitlementDlc = false;
    bool isPatch = false;
    bool isWrongGame = false;
    std::string contentId;
    std::string titleId;
    std::string title;
    std::string category;
    std::string appVer;
    uint64_t fileSize = 0;
    uint64_t pfsOffset = 0;
    uint64_t pfsSize = 0;
    uint64_t pfsFlags = 0;
    uint8_t ekpfs[32]{};
    std::string message;
};

using ProgressCallback = std::function<void(uint64_t done, uint64_t total)>;

// Inspect a PS4 .pkg file header without extracting anything.
PkgInfo InspectPkg(const std::filesystem::path& pkgPath);

// Extract game_data/main.rsb (or main.rsb) from a PS4 fPKG to destPath (atomic via .tmp).
// Returns true on success and writes extracted byte count to outBytes (if non-null).
bool ExtractMainRsbFromFpkg(const std::filesystem::path& pkgPath,
                            const std::filesystem::path& destPath,
                            const ProgressCallback& progress,
                            const std::atomic<bool>* cancel,
                            uint64_t* outBytes,
                            std::string& error);

// Extract Magical Masters DLC trophy PNGs (TROP029..TROP032) from the PKG's TROPHY00.TRP
// entry into outDir as 101.png, 102.png, 104.png, 105.png. Returns number of icons written.
int ExtractDlcTrophyIconsFromPkg(const std::filesystem::path& pkgPath,
                                 const std::filesystem::path& outDir);

} // namespace peggle2::ps4
