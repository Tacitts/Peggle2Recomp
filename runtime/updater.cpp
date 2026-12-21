// Updater: compares this build's version (PEGGLE2_VERSION, from git at configure time) with the
// latest GitHub release of the port, and on request installs it: downloads the release's
// Windows zip, unpacks it with Windows' own tar.exe into a staging folder, moves the running
// executable aside (Windows allows renaming a running .exe), copies the new port files over the
// old ones and restarts. game\, userdata\, crashes\ and the settings file are never touched.
// [extras] update_mode: ask (default), auto, off.
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include "runtime.h"
#include "settings.h"
#include "settings_overlay.h"

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#ifdef PEGGLE2_HAVE_ZLIB
#include <zlib.h>
#endif

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <shellapi.h>

#pragma comment(lib, "winhttp.lib")

#ifndef PEGGLE2_VERSION
#define PEGGLE2_VERSION "dev"
#endif

namespace
{
    constexpr wchar_t kHost[] = L"api.github.com";
    constexpr wchar_t kLatest[] = L"/repos/Tacitts/Peggle2Recomp/releases/latest";

    // GET over HTTPS; follows redirects (release assets redirect to a CDN). Empty on failure.
    bool HttpGet(const std::wstring& host, const std::wstring& path, std::string& body, DWORD* status = nullptr)
    {
        body.clear();
        HINTERNET s = WinHttpOpen(L"Peggle2Recomp-updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!s) return false;
        WinHttpSetTimeouts(s, 5000, 5000, 10000, 30000);
        bool ok = false;
        if (HINTERNET c = WinHttpConnect(s, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0))
        {
            if (HINTERNET r = WinHttpOpenRequest(c, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE))
            {
                const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
                if (WinHttpSendRequest(r, headers, DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr))
                {
                    DWORD code = 0, len = sizeof(code);
                    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
                    if (status) *status = code;
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(r, &avail) && avail)
                    {
                        size_t at = body.size();
                        body.resize(at + avail);
                        DWORD got = 0;
                        if (!WinHttpReadData(r, body.data() + at, avail, &got)) break;
                        body.resize(at + got);
                    }
                    ok = code == 200;
                }
                WinHttpCloseHandle(r);
            }
            WinHttpCloseHandle(c);
        }
        WinHttpCloseHandle(s);
        return ok;
    }

    // Minimal JSON lookups for the few release fields needed (the API's layout is stable).
    std::string JsonString(const std::string& json, const std::string& key, size_t from = 0)
    {
        size_t k = json.find("\"" + key + "\"", from);
        if (k == std::string::npos) return {};
        size_t q = json.find('"', json.find(':', k) + 1);
        if (q == std::string::npos) return {};
        std::string out;
        for (size_t i = q + 1; i < json.size() && json[i] != '"'; i++)
        {
            if (json[i] == '\\' && i + 1 < json.size()) i++;
            out += json[i];
        }
        return out;
    }

    struct Release { std::string tag, name, zipUrl; };

    bool LatestRelease(Release& rel, std::string& error)
    {
        std::string body;
        DWORD status = 0;
        if (!HttpGet(kHost, kLatest, body, &status))
        {
            error = status == 404 ? "No releases have been published yet." : "Could not reach GitHub (status " + std::to_string(status) + ").";
            return false;
        }
        rel.tag = JsonString(body, "tag_name");
        rel.name = JsonString(body, "name");
        // First .zip asset whose name mentions windows (or any .zip).
        for (size_t at = body.find("\"browser_download_url\""); at != std::string::npos; at = body.find("\"browser_download_url\"", at + 1))
        {
            std::string url = JsonString(body, "browser_download_url", at);
            if (url.size() > 4 && url.compare(url.size() - 4, 4, ".zip") == 0)
            {
                if (rel.zipUrl.empty() || url.find("indows") != std::string::npos) rel.zipUrl = url;
            }
        }
        if (rel.tag.empty()) { error = "The release information was not understood."; return false; }
        return true;
    }

    bool SplitUrl(const std::string& url, std::wstring& host, std::wstring& path)
    {
        const std::string pre = "https://";
        if (url.compare(0, pre.size(), pre) != 0) return false;
        size_t slash = url.find('/', pre.size());
        if (slash == std::string::npos) return false;
        host.assign(url.begin() + long(pre.size()), url.begin() + long(slash));
        path.assign(url.begin() + long(slash), url.end());
        return true;
    }

    bool Download(std::string url, const std::filesystem::path& to, std::string& error)
    {
        // WinHTTP follows the asset redirect itself.
        std::wstring host, path;
        if (!SplitUrl(url, host, path)) { error = "Unexpected download address."; return false; }
        std::string body;
        DWORD status = 0;
        if (!HttpGet(host, path, body, &status) || body.size() < 1024) { error = "Download failed (status " + std::to_string(status) + ")."; return false; }
        FILE* f = _wfopen(to.wstring().c_str(), L"wb");
        if (!f) { error = "Cannot write the download."; return false; }
        fwrite(body.data(), 1, body.size(), f);
        fclose(f);
        return true;
    }

#ifdef PEGGLE2_HAVE_ZLIB
    uint16_t ReadLE16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
    uint32_t ReadLE32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }

    bool ExtractZip(const std::filesystem::path& zipPath, const std::filesystem::path& dstDir)
    {
        namespace fs = std::filesystem;
        std::ifstream f(zipPath, std::ios::binary | std::ios::ate);
        if (!f) return false;
        auto fsize = f.tellg();
        if (fsize < 22) return false;
        std::vector<uint8_t> buf(static_cast<size_t>(fsize));
        f.seekg(0);
        if (!f.read(reinterpret_cast<char*>(buf.data()), fsize)) return false;

        // Locate End of Central Directory (0x06054B50) within the last 65557 bytes.
        size_t eocd = std::string::npos;
        size_t minOff = buf.size() > 65557 ? buf.size() - 65557 : 0;
        for (size_t i = buf.size() - 22; ; --i)
        {
            if (ReadLE32(buf.data() + i) == 0x06054B50u) { eocd = i; break; }
            if (i == minOff) break;
        }
        if (eocd == std::string::npos) return false;

        uint16_t entries = ReadLE16(buf.data() + eocd + 10);
        uint32_t cdSize = ReadLE32(buf.data() + eocd + 12);
        uint32_t cdOff = ReadLE32(buf.data() + eocd + 16);
        if (size_t(cdOff) + size_t(cdSize) > buf.size()) return false;

        std::error_code ec;
        size_t pos = cdOff;
        for (uint16_t i = 0; i < entries; i++)
        {
            if (pos + 46 > buf.size() || ReadLE32(buf.data() + pos) != 0x02014B50u) return false;
            uint16_t method = ReadLE16(buf.data() + pos + 10);
            uint32_t compSize = ReadLE32(buf.data() + pos + 20);
            uint32_t uncompSize = ReadLE32(buf.data() + pos + 24);
            uint16_t nameLen = ReadLE16(buf.data() + pos + 28);
            uint16_t extraLen = ReadLE16(buf.data() + pos + 30);
            uint16_t commentLen = ReadLE16(buf.data() + pos + 32);
            uint32_t localOff = ReadLE32(buf.data() + pos + 42);
            if (pos + 46 + nameLen + extraLen + commentLen > buf.size()) return false;

            std::string name(reinterpret_cast<const char*>(buf.data() + pos + 46), nameLen);
            pos += 46 + nameLen + extraLen + commentLen;
            if (name.empty() || name[0] == '/' || name[0] == '\\' || name.find(':') != std::string::npos) return false;
            fs::path rel = fs::u8path(name);
            for (auto& part : rel) if (part == "..") return false;
            fs::path outPath = dstDir / rel;
            if (name.back() == '/' || name.back() == '\\') { fs::create_directories(outPath, ec); continue; }

            if (size_t(localOff) + 30 > buf.size() || ReadLE32(buf.data() + localOff) != 0x04034B50u) return false;
            uint16_t lNameLen = ReadLE16(buf.data() + localOff + 26);
            uint16_t lExtraLen = ReadLE16(buf.data() + localOff + 28);
            size_t dataOff = size_t(localOff) + 30 + lNameLen + lExtraLen;
            if (dataOff + compSize > buf.size()) return false;

            fs::create_directories(outPath.parent_path(), ec);
            std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
            if (!out) return false;

            if (method == 0)
            {
                if (compSize && !out.write(reinterpret_cast<const char*>(buf.data() + dataOff), compSize)) return false;
            }
            else if (method == 8)
            {
                std::vector<uint8_t> plain(uncompSize);
                z_stream zs{};
                zs.next_in = buf.data() + dataOff;
                zs.avail_in = compSize;
                zs.next_out = plain.data();
                zs.avail_out = uncompSize;
                if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
                int ret = inflate(&zs, Z_FINISH);
                inflateEnd(&zs);
                if (ret != Z_STREAM_END || zs.total_out != uncompSize) return false;
                if (uncompSize && !out.write(reinterpret_cast<const char*>(plain.data()), uncompSize)) return false;
            }
            else return false;
        }
        return true;
    }
#else
    bool ExtractZip(const std::filesystem::path&, const std::filesystem::path&) { return false; }
#endif

    // Remove leftover *.old / *.old.exe files renamed aside during a previous in-place update.
    void CleanupOldUpdateFiles()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(PortDir(), ec))
        {
            if (!e.is_regular_file(ec)) continue;
            std::wstring name = e.path().filename().wstring();
            if ((name.size() > 4 && name.compare(name.size() - 4, 4, L".old") == 0) ||
                (name.size() > 8 && name.compare(name.size() - 8, 8, L".old.exe") == 0))
                fs::remove(e.path(), ec);
        }
    }

    // Unpack, swap the port's files in, restart. Returns only on failure.
    bool Install(const Release& rel, std::string& error)
    {
        namespace fs = std::filesystem;
        CleanupOldUpdateFiles();
        fs::path dir = PortDir(), stage = dir / "update_staging", zip = dir / "update.zip";
        std::error_code ec;
        fs::remove_all(stage, ec);
        fs::create_directories(stage, ec);
        Log("[update] downloading %s", rel.zipUrl.c_str());
        if (!Download(rel.zipUrl, zip, error)) return false;
        if (!ExtractZip(zip, stage)) { error = "Could not unpack the update."; return false; }
        // The zip may hold the files directly or in one top folder.
        fs::path src = stage;
        if (!fs::exists(src / "Peggle2.exe"))
            for (auto& e : fs::directory_iterator(stage, ec))
                if (e.is_directory() && fs::exists(e.path() / "Peggle2.exe")) src = e.path();
        if (!fs::exists(src / "Peggle2.exe")) { error = "The update does not contain Peggle2.exe."; return false; }
        // The running executable and any loaded DLLs (e.g. dxcompiler.dll, dxil.dll) can be renamed
        // aside on Windows, not overwritten in place. Track everything moved so we can roll back cleanly.
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::vector<std::pair<fs::path, fs::path>> moved;
        auto rollback = [&] {
            for (auto it = moved.rbegin(); it != moved.rend(); ++it)
            {
                std::error_code rc;
                fs::remove(it->first, rc);
                fs::rename(it->second, it->first, rc);
            }
        };
        fs::path old = fs::path(self).replace_extension(".old.exe");
        fs::remove(old, ec);
        fs::rename(self, old, ec);
        if (ec) { error = "Could not move the running program aside."; return false; }
        moved.push_back({ self, old });
        for (auto& e : fs::recursive_directory_iterator(src, ec))
        {
            fs::path rel_ = fs::relative(e.path(), src, ec), top = *rel_.begin();
            if (top == "game" || top == "userdata" || top == "crashes" || rel_ == "peggle2_settings.ini") continue;
            fs::path dst = dir / rel_;
            if (e.is_directory()) { fs::create_directories(dst, ec); continue; }
            fs::create_directories(dst.parent_path(), ec);
            fs::copy_file(e.path(), dst, fs::copy_options::overwrite_existing, ec);
            if (ec && fs::exists(dst))
            {
                // Loaded DLL in use by this process: rename it aside first, then copy the new one.
                fs::path bak = dst;
                bak += L".old";
                std::error_code rc;
                fs::remove(bak, rc);
                fs::rename(dst, bak, rc);
                if (!rc)
                {
                    moved.push_back({ dst, bak });
                    ec.clear();
                    fs::copy_file(e.path(), dst, fs::copy_options::overwrite_existing, ec);
                }
            }
            if (ec) { rollback(); error = "Could not replace " + rel_.string() + "."; return false; }
        }
        fs::remove_all(stage, ec);
        fs::remove(zip, ec);
        GetSettings().lastUpdateCheck = rel.tag;
        SavePortSettings();
        Log("[update] installed %s: restarting", rel.tag.c_str());
        ShellExecuteW(nullptr, L"open", self, nullptr, dir.wstring().c_str(), SW_SHOWNORMAL);
        ExitProcess(0);
    }
}

const char* PortVersion() { return PEGGLE2_VERSION; }

// Check for a newer release. interactive: report "up to date"/errors in message boxes (Check
// now); otherwise only offer an update that exists (startup check, update_mode ask/auto).
void CheckForUpdates(bool interactive)
{
    CleanupOldUpdateFiles();
    Settings& s = GetSettings();
    // Started by RecompLauncher: it installs and updates the game, so never update ourselves.
    if (const char* rl = getenv("RECOMPLAUNCHER"); rl && strcmp(rl, "1") == 0)
    {
        Log("[update] RecompLauncher keeps this game up to date: own update check off");
        if (interactive) OverlayMessage("Updates", "RecompLauncher keeps Peggle 2 recompiled up to date.");
        return;
    }
    if (!interactive && s.updateMode == "off") return;
    Release rel;
    std::string error;
    if (!LatestRelease(rel, error))
    {
        Log("[update] check: %s", error.c_str());
        if (interactive) OverlayMessage("Updates", error);
        return;
    }
    std::string current = PEGGLE2_VERSION;
    // A build that isn't exactly a release tag ("v0.2.4-dirty", "v0.2.4-5-gabc1234") is a modified
    // or development build: updating would replace it with the official release, losing its
    // changes. It is never updated automatically, and Check now says so before asking.
    bool modified = current.find('-') != std::string::npos;
    bool newer = rel.tag != current && current != "dev";
    Log("[update] latest release %s, this build %s%s", rel.tag.c_str(), current.c_str(), modified ? " (modified)" : "");
    if (!newer)
    {
        if (interactive)
        {
            std::string msg = current == "dev" ? "This is a development build (" + current + "); the latest release is " + rel.tag + "."
                                               : "Peggle 2 recompiled is up to date (" + current + ").";
            OverlayMessage("Updates", msg);
        }
        return;
    }
    if (rel.zipUrl.empty())
    {
        if (interactive) OverlayMessage("Updates", "Release " + rel.tag + " has no Windows download.");
        return;
    }
    if (modified)
    {
        if (!interactive) return;
        std::string msg = "Release " + rel.tag + " is available. This is a modified build (" + current + "): updating replaces it with the "
                          "official release, and the changes in this build are lost.\n\nUpdate to the official release anyway? Your game "
                          "files, saves and settings are kept.";
        if (!OverlayBootMenu()) msg += " The game will restart to apply the update.";
        if (!OverlayAsk("Update available", msg)) return;
        if (!Install(rel, error))
        {
            Log("[update] failed: %s", error.c_str());
            OverlayMessage("Update failed", "The update failed: " + error);
        }
        return;
    }
    bool go = s.updateMode == "auto" && !interactive;
    if (!go)
    {
        std::string msg = "Version " + rel.tag + " is available (you have " + current + ").\n\nUpdate now? Your game files, saves and settings are kept.";
        if (!OverlayBootMenu()) msg += " The game will restart to apply the update.";
        go = OverlayAsk("Update available", msg);
    }
    if (!go) return;
    if (!Install(rel, error))
    {
        Log("[update] failed: %s", error.c_str());
        OverlayMessage("Update failed", "The update failed: " + error);
    }
}

// Non-blocking check when the start screen is skipped: only notifies the overlay (never restarts mid-game).
void CheckForUpdatesBackground()
{
    CleanupOldUpdateFiles();
    Settings& s = GetSettings();
    if (const char* rl = getenv("RECOMPLAUNCHER"); rl && strcmp(rl, "1") == 0) return;
    if (s.updateMode == "off") return;
    Release rel;
    std::string error;
    if (!LatestRelease(rel, error))
    {
        Log("[update] background check: %s", error.c_str());
        return;
    }
    std::string current = PEGGLE2_VERSION;
    bool modified = current.find('-') != std::string::npos;
    bool newer = rel.tag != current && current != "dev";
    Log("[update] background check: latest %s, this build %s%s", rel.tag.c_str(), current.c_str(), modified ? " (modified)" : "");
    if (!newer || rel.zipUrl.empty() || modified) return;
    OverlayNotifyUpdate(rel.tag);
}
