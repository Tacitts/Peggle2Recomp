// Updater: compares this build's version (PEGGLE2_VERSION, from git at configure time) with the
// latest GitHub release of the port, and on request installs it: downloads the release archive for
// the current OS/architecture, unpacks it into a staging folder, moves the running executable aside,
// copies the new port files over the old ones and restarts. game/, userdata/, crashes/,
// screenshots/ and peggle2_settings.ini are never touched.
// [extras] update_mode: ask (default), auto, off.
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "settings_overlay.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#ifdef PEGGLE2_HAVE_ZLIB
#include <zlib.h>
#endif

#ifndef PEGGLE2_VERSION
#define PEGGLE2_VERSION "dev"
#endif

#ifdef _WIN32
#include <winhttp.h>
#include <shellapi.h>
#pragma comment(lib, "winhttp.lib")
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
    std::string LowerAscii(std::string s)
    {
        for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    bool EndsWithCI(const std::string& s, const char* suf)
    {
        size_t n = strlen(suf);
        if (s.size() < n) return false;
        return LowerAscii(s.substr(s.size() - n)) == LowerAscii(suf);
    }

    // Minimal JSON lookups for the few release fields needed (the API's layout is stable).
    std::string JsonString(const std::string& json, const std::string& key, size_t from = 0)
    {
        size_t k = json.find("\"" + key + "\"", from);
        if (k == std::string::npos) return {};
        size_t colon = json.find(':', k);
        if (colon == std::string::npos) return {};
        size_t q = json.find('"', colon + 1);
        if (q == std::string::npos) return {};
        std::string out;
        for (size_t i = q + 1; i < json.size() && json[i] != '"'; i++)
        {
            if (json[i] == '\\' && i + 1 < json.size()) i++;
            out += json[i];
        }
        return out;
    }

    struct Release { std::string tag, name, assetUrl; };

    bool PickPlatformAsset(const std::string& json, std::string& outUrl)
    {
        outUrl.clear();
        std::vector<std::string> urls;
        for (size_t at = json.find("\"browser_download_url\""); at != std::string::npos;
             at = json.find("\"browser_download_url\"", at + 1))
        {
            std::string url = JsonString(json, "browser_download_url", at);
            if (!url.empty()) urls.push_back(std::move(url));
        }

#ifdef _WIN32
        // First .zip asset whose name mentions windows (or any non-macOS/non-Linux .zip).
        for (const auto& url : urls)
        {
            if (EndsWithCI(url, ".zip"))
            {
                std::string lo = LowerAscii(url);
                if (lo.find("macos") != std::string::npos || lo.find("darwin") != std::string::npos ||
                    lo.find("osx") != std::string::npos || lo.find("linux") != std::string::npos)
                    continue;
                if (outUrl.empty() || lo.find("windows") != std::string::npos)
                    outUrl = url;
            }
        }
#elif defined(__linux__)
        int bestScore = -1;
        for (const auto& url : urls)
        {
            std::string lo = LowerAscii(url);
            bool isTar = EndsWithCI(lo, ".tar.gz") || EndsWithCI(lo, ".tgz");
            bool isZip = EndsWithCI(lo, ".zip");
            if (!isTar && !isZip) continue;
            if (lo.find("linux") == std::string::npos) continue;
            int score = isTar ? 20 : 10;
#if defined(__aarch64__)
            if (lo.find("arm64") != std::string::npos || lo.find("aarch64") != std::string::npos) score += 100;
            else if (lo.find("x64") != std::string::npos || lo.find("x86_64") != std::string::npos || lo.find("amd64") != std::string::npos) continue;
#else
            if (lo.find("x64") != std::string::npos || lo.find("x86_64") != std::string::npos || lo.find("amd64") != std::string::npos) score += 100;
            else if (lo.find("arm64") != std::string::npos || lo.find("aarch64") != std::string::npos) continue;
#endif
            if (score > bestScore) { bestScore = score; outUrl = url; }
        }
#elif defined(__APPLE__)
        int bestScore = -1;
        for (const auto& url : urls)
        {
            std::string lo = LowerAscii(url);
            bool isZip = EndsWithCI(lo, ".zip");
            bool isTar = EndsWithCI(lo, ".tar.gz") || EndsWithCI(lo, ".tgz");
            if (!isZip && !isTar) continue;
            if (lo.find("macos") == std::string::npos && lo.find("darwin") == std::string::npos && lo.find("osx") == std::string::npos) continue;
            int score = isZip ? 20 : 10;
#if defined(__aarch64__)
            if (lo.find("arm64") != std::string::npos || lo.find("apple") != std::string::npos) score += 100;
            else if (lo.find("universal") != std::string::npos) score += 50;
            else if (lo.find("x64") != std::string::npos || lo.find("x86_64") != std::string::npos || lo.find("intel") != std::string::npos) continue;
#else
            if (lo.find("x64") != std::string::npos || lo.find("x86_64") != std::string::npos || lo.find("intel") != std::string::npos) score += 100;
            else if (lo.find("universal") != std::string::npos) score += 50;
            else if (lo.find("arm64") != std::string::npos) continue;
#endif
            if (score > bestScore) { bestScore = score; outUrl = url; }
        }
#endif
        return !outUrl.empty();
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
            uint16_t verMade = ReadLE16(buf.data() + pos + 4);
            uint16_t method = ReadLE16(buf.data() + pos + 10);
            uint32_t compSize = ReadLE32(buf.data() + pos + 20);
            uint32_t uncompSize = ReadLE32(buf.data() + pos + 24);
            uint16_t nameLen = ReadLE16(buf.data() + pos + 28);
            uint16_t extraLen = ReadLE16(buf.data() + pos + 30);
            uint16_t commentLen = ReadLE16(buf.data() + pos + 32);
            uint32_t extAttr = ReadLE32(buf.data() + pos + 38);
            uint32_t localOff = ReadLE32(buf.data() + pos + 42);
            if (pos + 46 + nameLen + extraLen + commentLen > buf.size()) return false;

            std::string name(reinterpret_cast<const char*>(buf.data() + pos + 46), nameLen);
            pos += 46 + nameLen + extraLen + commentLen;
            if (name.empty() || name[0] == '/' || name[0] == '\\' || name.find(':') != std::string::npos) return false;
            fs::path rel = fs::u8path(name);
            for (const auto& part : rel) if (part == "..") return false;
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
            out.close();

#ifndef _WIN32
            if ((verMade >> 8) == 3)
            {
                uint32_t unixMode = (extAttr >> 16) & 0777u;
                if (unixMode) ::chmod(outPath.string().c_str(), mode_t(unixMode));
            }
#else
            (void)verMade; (void)extAttr;
#endif
        }
        return true;
    }
#else
    bool ExtractZip(const std::filesystem::path&, const std::filesystem::path&) { return false; }
#endif

    // Remove leftover *.old / *.old.exe files (or .app.old bundles) renamed aside during a previous update.
    void CleanupOldUpdateFiles()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        auto cleanDir = [&](const fs::path& d) {
            for (auto& e : fs::directory_iterator(d, ec))
            {
                std::string name = e.path().filename().string();
                if (EndsWithCI(name, ".old") || EndsWithCI(name, ".old.exe"))
                {
                    if (e.is_directory(ec)) fs::remove_all(e.path(), ec);
                    else fs::remove(e.path(), ec);
                }
            }
        };
        fs::path port = PortDir();
        cleanDir(port);
#if defined(__APPLE__)
        fs::path self = peggle2::plat::ExecutablePath();
        for (auto p = self; p.has_parent_path() && p != p.parent_path(); p = p.parent_path())
        {
            if (p.extension() == ".app")
            {
                if (p.parent_path() != port) cleanDir(p.parent_path());
                break;
            }
        }
#endif
    }

#ifdef _WIN32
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
        PickPlatformAsset(body, rel.assetUrl);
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

    // Unpack, swap the port's files in, restart. Returns only on failure.
    bool Install(const Release& rel, std::string& error)
    {
        namespace fs = std::filesystem;
        CleanupOldUpdateFiles();
        fs::path dir = PortDir(), stage = dir / "update_staging", zip = dir / "update.zip";
        std::error_code ec;
        fs::remove_all(stage, ec);
        fs::create_directories(stage, ec);
        Log("[update] downloading %s", rel.assetUrl.c_str());
        if (!Download(rel.assetUrl, zip, error)) return false;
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
            if (top == "game" || top == "userdata" || top == "crashes" || top == "screenshots" || top == "logs" || rel_ == "peggle2_settings.ini") continue;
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

    const char* PlatformName() { return "Windows"; }
#else
    constexpr char kLatestUrl[] = "https://api.github.com/repos/Tacitts/Peggle2Recomp/releases/latest";

    std::string ShellQuote(const std::string& s)
    {
        std::string out = "'";
        for (char c : s)
        {
            if (c == '\'') out += "'\\''";
            else out.push_back(c);
        }
        out.push_back('\'');
        return out;
    }

    bool LatestRelease(Release& rel, std::string& error)
    {
        std::string cmd;
        bool hasCurl = std::system("command -v curl >/dev/null 2>&1") == 0;
        bool hasWget = !hasCurl && (std::system("command -v wget >/dev/null 2>&1") == 0);
        bool hasPy3  = !hasCurl && !hasWget && (std::system("command -v python3 >/dev/null 2>&1") == 0);
        if (hasCurl)
        {
            cmd = "curl -sSL --connect-timeout 8 -m 20 "
                  "-A 'Peggle2Recomp-updater' "
                  "-H 'Accept: application/vnd.github+json' "
                  "-w '\\n%{http_code}' " + ShellQuote(kLatestUrl) + " 2>/dev/null";
        }
        else if (hasWget)
        {
            cmd = "wget -q -T 20 --tries=1 -U 'Peggle2Recomp-updater' "
                  "--header='Accept: application/vnd.github+json' -O - " + ShellQuote(kLatestUrl) + " 2>/dev/null && printf '\\n200'";
        }
        else if (hasPy3)
        {
            cmd = "python3 -c \"import urllib.request,urllib.error; "
                  "req=urllib.request.Request('" + std::string(kLatestUrl) + "',"
                  "headers={'User-Agent':'Peggle2Recomp-updater','Accept':'application/vnd.github+json'});\n"
                  "try:\n"
                  " r=urllib.request.urlopen(req,timeout=20); print(r.read().decode('utf-8','replace')+'\\n'+str(r.status))\n"
                  "except urllib.error.HTTPError as e:\n"
                  " print('\\n'+str(e.code))\" 2>/dev/null";
        }
        else
        {
            error = "curl, wget, or python3 is required to check for updates.";
            return false;
        }
        FILE* p = popen(cmd.c_str(), "r");
        if (!p) { error = "Could not start update check."; return false; }
        std::string out;
        char buf[4096];
        while (size_t n = fread(buf, 1, sizeof(buf), p)) out.append(buf, n);
        int rc = pclose(p);
        if (rc != 0 || out.empty())
        {
            error = "Could not reach GitHub.";
            return false;
        }
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        size_t nl = out.rfind('\n');
        int status = 0;
        std::string body = out;
        if (nl != std::string::npos)
        {
            status = atoi(out.c_str() + nl + 1);
            body.resize(nl);
        }
        if (status != 200)
        {
            error = status == 404 ? "No releases have been published yet."
                                  : "Could not reach GitHub (status " + std::to_string(status) + ").";
            return false;
        }
        rel.tag = JsonString(body, "tag_name");
        rel.name = JsonString(body, "name");
        PickPlatformAsset(body, rel.assetUrl);
        if (rel.tag.empty()) { error = "The release information was not understood."; return false; }
        return true;
    }

    bool Download(const std::string& url, const std::filesystem::path& to, std::string& error)
    {
        if (url.compare(0, 8, "https://") != 0) { error = "Unexpected download address."; return false; }
        std::string cmd;
        if (std::system("command -v curl >/dev/null 2>&1") == 0)
        {
            cmd = "curl -fsSL --connect-timeout 10 -m 180 "
                  "-A 'Peggle2Recomp-updater' "
                  "-o " + ShellQuote(to.string()) + " " + ShellQuote(url) + " >/dev/null 2>&1";
        }
        else if (std::system("command -v wget >/dev/null 2>&1") == 0)
        {
            cmd = "wget -q -T 180 --tries=2 -U 'Peggle2Recomp-updater' "
                  "-O " + ShellQuote(to.string()) + " " + ShellQuote(url) + " >/dev/null 2>&1";
        }
        else if (std::system("command -v python3 >/dev/null 2>&1") == 0)
        {
            cmd = "python3 -c \"import sys,urllib.request; "
                  "req=urllib.request.Request(sys.argv[1],headers={'User-Agent':'Peggle2Recomp-updater'}); "
                  "r=urllib.request.urlopen(req,timeout=180); "
                  "open(sys.argv[2],'wb').write(r.read())\" " + ShellQuote(url) + " " + ShellQuote(to.string()) + " >/dev/null 2>&1";
        }
        else
        {
            error = "curl, wget, or python3 is required to download updates.";
            return false;
        }
        if (std::system(cmd.c_str()) != 0)
        {
            error = "Download failed.";
            return false;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(to, ec) || std::filesystem::file_size(to, ec) < 1024)
        {
            error = "Downloaded archive is incomplete.";
            return false;
        }
        return true;
    }

    bool ExtractPosixArchive(const std::filesystem::path& archive, const std::filesystem::path& dstDir)
    {
        std::string lo = LowerAscii(archive.filename().string());
        if (EndsWithCI(lo, ".tar.gz") || EndsWithCI(lo, ".tgz"))
        {
            std::string cmd = "tar -xzf " + ShellQuote(archive.string()) + " -C " + ShellQuote(dstDir.string()) + " >/dev/null 2>&1";
            return std::system(cmd.c_str()) == 0;
        }
        if (EndsWithCI(lo, ".zip"))
        {
#if defined(__APPLE__)
            // ditto preserves macOS .app bundle symlinks, resource forks, and execute bits cleanly.
            std::string cmd = "ditto -xk " + ShellQuote(archive.string()) + " " + ShellQuote(dstDir.string()) + " >/dev/null 2>&1";
            if (std::system(cmd.c_str()) == 0) return true;
#else
            if (std::system("command -v unzip >/dev/null 2>&1") == 0)
            {
                std::string cmd = "unzip -q -o " + ShellQuote(archive.string()) + " -d " + ShellQuote(dstDir.string()) + " >/dev/null 2>&1";
                if (std::system(cmd.c_str()) == 0) return true;
            }
#endif
            return ExtractZip(archive, dstDir);
        }
        return false;
    }

    [[noreturn]] void SpawnAndExitPosix(const std::filesystem::path& exePath, const std::filesystem::path& workDir, bool openMacApp = false)
    {
        LogFlush();
        std::string exeStr = exePath.string();
        std::string dirStr = workDir.string();
        pid_t pid = fork();
        if (pid == 0)
        {
            setsid();
            for (int fd = 3; fd < 1024; ++fd) close(fd);
            usleep(180000);   // let parent exit and release Vulkan/SDL/audio resources
            (void)chdir(dirStr.c_str());
#if defined(__APPLE__)
            if (openMacApp)
            {
                char* args[4] = { const_cast<char*>("/usr/bin/open"), const_cast<char*>("-n"), exeStr.data(), nullptr };
                execv("/usr/bin/open", args);
                _exit(127);
            }
#else
            (void)openMacApp;
#endif
            char* args[2] = { exeStr.data(), nullptr };
            execv(exeStr.c_str(), args);
            _exit(127);
        }
        _exit(0);
    }

    bool Install(const Release& rel, std::string& error)
    {
        namespace fs = std::filesystem;
        CleanupOldUpdateFiles();
        fs::path dir = PortDir();
        fs::path self = peggle2::plat::ExecutablePath();
        std::string ext = (EndsWithCI(rel.assetUrl, ".tar.gz") || EndsWithCI(rel.assetUrl, ".tgz")) ? ".tar.gz" : ".zip";
        fs::path stage = dir / "update_staging";
        fs::path archive = dir / ("update" + ext);
        std::error_code ec;
        fs::remove_all(stage, ec);
        fs::create_directories(stage, ec);

        Log("[update] downloading %s", rel.assetUrl.c_str());
        if (!Download(rel.assetUrl, archive, error)) { fs::remove_all(stage, ec); fs::remove(archive, ec); return false; }
        if (!ExtractPosixArchive(archive, stage))
        {
            fs::remove_all(stage, ec);
            fs::remove(archive, ec);
            error = "Could not unpack the update.";
            return false;
        }

#if defined(__APPLE__)
        // If running inside a .app bundle and the update contains a .app bundle, replace the bundle cleanly.
        fs::path selfBundle;
        for (auto p = self; p.has_parent_path() && p != p.parent_path(); p = p.parent_path())
            if (p.extension() == ".app") { selfBundle = p; break; }
        if (!selfBundle.empty())
        {
            fs::path newApp;
            for (auto& e : fs::recursive_directory_iterator(stage, ec))
                if (e.is_directory() && e.path().extension() == ".app") { newApp = e.path(); break; }
            if (!newApp.empty())
            {
                fs::path oldBundle = selfBundle;
                oldBundle += ".old";
                fs::remove_all(oldBundle, ec);
                fs::rename(selfBundle, oldBundle, ec);
                if (ec) { fs::remove_all(stage, ec); fs::remove(archive, ec); error = "Could not move existing app bundle aside."; return false; }
                fs::rename(newApp, selfBundle, ec);
                if (ec)
                {
                    // Fallback when selfBundle is on a different volume (EXDEV, e.g. external drive).
                    std::string cpCmd = "ditto " + ShellQuote(newApp.string()) + " " + ShellQuote(selfBundle.string()) + " >/dev/null 2>&1";
                    if (std::system(cpCmd.c_str()) == 0) ec.clear();
                }
                if (ec)
                {
                    std::error_code rc;
                    fs::remove_all(selfBundle, rc);
                    fs::rename(oldBundle, selfBundle, rc);
                    fs::remove_all(stage, ec);
                    fs::remove(archive, ec);
                    error = "Could not install updated app bundle.";
                    return false;
                }
                fs::remove_all(stage, ec);
                fs::remove(archive, ec);
                // Clear any quarantine attribute on the freshly downloaded bundle so macOS
                // Gatekeeper / AppTranslocation doesn't block relaunch.
                {
                    std::string xcmd = "xattr -dr com.apple.quarantine " + ShellQuote(selfBundle.string()) + " >/dev/null 2>&1";
                    (void)std::system(xcmd.c_str());
                }
                GetSettings().lastUpdateCheck = rel.tag;
                SavePortSettings();
                Log("[update] installed %s (.app bundle): restarting", rel.tag.c_str());
                SpawnAndExitPosix(selfBundle, selfBundle.parent_path(), true);
            }
        }
#endif

        // Find the extracted folder containing the Peggle2 binary.
        fs::path src;
        if (fs::is_regular_file(stage / "Peggle2", ec)) src = stage;
        else
        {
            for (auto& e : fs::directory_iterator(stage, ec))
                if (e.is_directory() && fs::is_regular_file(e.path() / "Peggle2", ec)) { src = e.path(); break; }
        }
        if (src.empty())
        {
            fs::remove_all(stage, ec);
            fs::remove(archive, ec);
            error = "The update does not contain Peggle2.";
            return false;
        }

        std::vector<std::pair<fs::path, fs::path>> moved;
        auto rollback = [&] {
            for (auto it = moved.rbegin(); it != moved.rend(); ++it)
            {
                std::error_code rc;
                fs::remove(it->first, rc);
                fs::rename(it->second, it->first, rc);
            }
        };

        // POSIX allows renaming a running executable and replacing it at the original path.
        fs::path oldSelf = self;
        oldSelf += ".old";
        fs::remove(oldSelf, ec);
        fs::rename(self, oldSelf, ec);
        if (ec)
        {
            fs::remove_all(stage, ec);
            fs::remove(archive, ec);
            error = "Could not move the running program aside.";
            return false;
        }
        moved.push_back({ self, oldSelf });

        for (auto& e : fs::recursive_directory_iterator(src, ec))
        {
            fs::path rel_ = fs::relative(e.path(), src, ec);
            if (rel_.empty()) continue;
            fs::path top = *rel_.begin();
            if (top == "game" || top == "userdata" || top == "crashes" || top == "screenshots" || top == "logs" || rel_ == "peggle2_settings.ini")
                continue;
            fs::path dst = dir / rel_;
            if (e.is_directory()) { fs::create_directories(dst, ec); continue; }
            fs::create_directories(dst.parent_path(), ec);
            if (fs::exists(dst, ec))
            {
                fs::path bak = dst;
                bak += ".old";
                std::error_code rc;
                fs::remove(bak, rc);
                fs::rename(dst, bak, rc);
                if (!rc) moved.push_back({ dst, bak });
            }
            fs::copy_file(e.path(), dst, fs::copy_options::overwrite_existing, ec);
            if (ec)
            {
                rollback();
                fs::remove_all(stage, ec);
                fs::remove(archive, ec);
                error = "Could not replace " + rel_.string() + ".";
                return false;
            }
            // Preserve executable bits (ensure Peggle2 is always executable).
            struct stat st{};
            if (stat(e.path().string().c_str(), &st) == 0)
                ::chmod(dst.string().c_str(), st.st_mode & 0777u);
            if (dst == self)
                ::chmod(dst.string().c_str(), 0755);
        }

        fs::remove_all(stage, ec);
        fs::remove(archive, ec);
        GetSettings().lastUpdateCheck = rel.tag;
        SavePortSettings();
        Log("[update] installed %s: restarting", rel.tag.c_str());
        SpawnAndExitPosix(self, dir, false);
    }

    const char* PlatformName()
    {
#if defined(__APPLE__)
        return "macOS";
#else
        return "Linux";
#endif
    }
#endif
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
    if (rel.assetUrl.empty())
    {
        if (interactive) OverlayMessage("Updates", "Release " + rel.tag + " has no " + std::string(PlatformName()) + " download.");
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
    if (!newer || rel.assetUrl.empty() || modified) return;
    OverlayNotifyUpdate(rel.tag);
}
