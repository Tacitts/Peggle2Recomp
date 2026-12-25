// Updater: compares this build's version (PEGGLE2_VERSION, from git at configure time) with the
// latest GitHub release of the port, and on request installs it: downloads the release archive for
// the current OS/architecture, unpacks it into a staging folder, moves the running executable aside,
// backs up player data and replaces only the port files before restarting.
// [extras] update_mode: ask (default), auto, off.
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "update_files.h"
#include "settings_overlay.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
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
#include <sys/wait.h>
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
            uint32_t expectedCrc = ReadLE32(buf.data() + pos + 16);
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
                if (compSize != uncompSize || crc32(0, buf.data() + dataOff, compSize) != expectedCrc) return false;
                if (compSize && !out.write(reinterpret_cast<const char*>(buf.data() + dataOff), compSize)) return false;
            }
            else if (method == 8)
            {
                std::vector<uint8_t> plain(uncompSize ? uncompSize : 1);
                z_stream zs{};
                zs.next_in = buf.data() + dataOff;
                zs.avail_in = compSize;
                zs.next_out = plain.data();
                zs.avail_out = static_cast<uInt>(plain.size());
                if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
                int ret = inflate(&zs, Z_FINISH);
                inflateEnd(&zs);
                if (ret != Z_STREAM_END || zs.total_out != uncompSize) return false;
                if (crc32(0, plain.data(), uncompSize) != expectedCrc) return false;
                if (uncompSize && !out.write(reinterpret_cast<const char*>(plain.data()), uncompSize)) return false;
            }
            else return false;
            out.close();
            if (!out) return false;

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

    // Each download owns its own staging folder; never clear an existing user folder.
    struct Staging
    {
        std::filesystem::path root, files, archive;
        bool Prepare(const Release& rel, std::string& error)
        {
            namespace fs = std::filesystem;
            const auto dir = PortDir();
            std::error_code ec;
            auto path = dir / (".peggle2-stage-" + std::to_string(peggle2::plat::TickMs()));
            if (fs::create_directory(path, ec))
            {
                root = path;
                files = root / "payload";
                bool tar = EndsWithCI(rel.assetUrl, ".tar.gz") || EndsWithCI(rel.assetUrl, ".tgz");
                archive = root / (tar ? "update.tar.gz" : "update.zip");
                if (fs::create_directory(files, ec)) return true;
            }
            error = "Could not create an update folder.";
            return false;
        }
        // Do not block gameplay during the download. Once extraction succeeds,
        // keep new content operations out until we exit or roll back.
        std::unique_lock<std::mutex> contentLock;
        bool ProtectSaves(const Release& rel, std::string& error)
        {
            if (!contentLock.owns_lock())
                contentLock = std::unique_lock<std::mutex>(ContentMutationLock());
            if (HasOpenSave())
            {
                error = "A save is in use. Please try again after the game finishes saving.";
                return false;
            }
            if (!peggle2::update::BackupSaves(PortDir(), rel.tag))
            {
                error = "Could not back up saves. Check free space and write access to userdata/backups.";
                return false;
            }
            return true;
        }
        void Clean()
        {
            std::error_code ec;
            if (!root.empty()) std::filesystem::remove_all(root, ec);
            root.clear();
        }
        ~Staging() { Clean(); }
    };

    bool InstallFlat(const Staging& stage, const std::filesystem::path& self, bool windows, std::string& error)
    {
        namespace fs = std::filesystem;
        const auto exe = windows ? "Peggle2.exe" : "Peggle2";
        fs::path src = stage.files;
        std::error_code ec;
        if (!fs::is_regular_file(src / exe, ec))
        {
            for (fs::directory_iterator it(stage.files, ec), end; !ec && it != end; it.increment(ec))
            {
                if (fs::is_directory(it->symlink_status(ec)) && fs::is_regular_file(it->path() / exe, ec))
                {
                    src = it->path();
                    break;
                }
            }
        }
        return peggle2::update::InstallFiles(src, self, windows, error);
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
                    while (WinHttpQueryDataAvailable(r, &avail))
                    {
                        if (!avail) { ok = code == 200; break; }
                        size_t at = body.size();
                        body.resize(at + avail);
                        DWORD got = 0;
                        if (!WinHttpReadData(r, body.data() + at, avail, &got) || !got) break;
                        body.resize(at + got);
                    }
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
        bool written = fwrite(body.data(), 1, body.size(), f) == body.size();
        if (fclose(f) != 0 || !written) { error = "Could not save the complete download."; return false; }
        return true;
    }

    // Unpack, swap the port's files in, restart. Returns only on failure.
    bool Install(const Release& rel, std::string& error)
    {
        namespace fs = std::filesystem;
        const fs::path self = peggle2::plat::ExecutablePath();
        Staging stage;
        if (!stage.Prepare(rel, error) || !Download(rel.assetUrl, stage.archive, error)) return false;
        if (!ExtractZip(stage.archive, stage.files)) { error = "Could not unpack the update."; return false; }
        if (!stage.ProtectSaves(rel, error) || !InstallFlat(stage, self, true, error)) return false;
        stage.Clean();
        Log("[update] installed %s: restarting", rel.tag.c_str());
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", self.c_str(), nullptr, self.parent_path().c_str(), SW_SHOWNORMAL)) <= 32)
        {
            error = "The update was installed. Close the game and start it again manually.";
            return false;
        }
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

    bool SpawnAndExitPosix(std::string& error, const std::filesystem::path& exePath, const std::filesystem::path& workDir, bool openMacApp = false)
    {
        LogFlush();
        std::string exeStr = exePath.string();
        std::string dirStr = workDir.string();
        pid_t pid = fork();
        if (pid < 0)
        {
            error = "The update was installed. Close the game and start it again manually.";
            return false;
        }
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

#if defined(__APPLE__)
    bool InstallMacBundleWithAdminPrompt(const std::filesystem::path& app,
                                         const std::filesystem::path& bundle,
                                         const std::filesystem::path& swap)
    {
        static const char kScript[] =
            "on run argv\n"
            "  set src to quoted form of item 1 of argv\n"
            "  set dst to quoted form of item 2 of argv\n"
            "  set swp to quoted form of item 3 of argv\n"
            "  set own to quoted form of item 4 of argv\n"
            "  set cmd to \"mkdir -p \" & swp & \" && ditto \" & src & \" \" & swp & \"/Peggle2.app && "
            "codesign --verify --deep --strict \" & swp & \"/Peggle2.app || { rm -rf \" & swp & \"; exit 1; }; "
            "mv \" & dst & \" \" & swp & \"/previous.app || { rm -rf \" & swp & \"; exit 1; }; "
            "if mv \" & swp & \"/Peggle2.app \" & dst & \"; then "
            "chown -R \" & own & \" \" & dst & \" 2>/dev/null || true; rm -rf \" & swp & \"; "
            "else if mv \" & swp & \"/previous.app \" & dst & \"; then rm -rf \" & swp & \"; fi; exit 1; fi\"\n"
            "  do shell script cmd with administrator privileges\n"
            "end run\n";
        std::string srcStr = app.string();
        std::string dstStr = bundle.string();
        std::string swpStr = swap.string();
        std::string ownStr = std::to_string(getuid()) + ":" + std::to_string(getgid());
        pid_t pid = fork();
        if (pid < 0) return false;
        if (pid == 0)
        {
            char* args[] = {
                const_cast<char*>("/usr/bin/osascript"),
                const_cast<char*>("-e"),
                const_cast<char*>(kScript),
                const_cast<char*>("--"),
                srcStr.data(),
                dstStr.data(),
                swpStr.data(),
                ownStr.data(),
                nullptr
            };
            execv("/usr/bin/osascript", args);
            _exit(127);
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0)
        {
            if (errno != EINTR) return false;
        }
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
#endif

    bool Install(const Release& rel, std::string& error)
    {
        namespace fs = std::filesystem;
        const fs::path self = peggle2::plat::ExecutablePath();
#if defined(__APPLE__)
        for (auto bundle = self; bundle.has_parent_path() && bundle != bundle.parent_path(); bundle = bundle.parent_path())
        {
            if (bundle.extension() != ".app") continue;
            if (bundle.string().find("/AppTranslocation/") != std::string::npos)
            {
                Log("[update] refusing to update translocated app at %s", bundle.string().c_str());
                error = "Peggle2.app is running from a temporary macOS folder (App Translocation). "
                        "Drag Peggle2.app into Applications, reopen it from there, and try updating again.";
                return false;
            }
            break;
        }
#endif
        Staging stage;
        if (!stage.Prepare(rel, error) || !Download(rel.assetUrl, stage.archive, error)) return false;
        if (!ExtractPosixArchive(stage.archive, stage.files))
        {
            error = "Could not unpack the update.";
            return false;
        }

#if defined(__APPLE__)
        for (auto bundle = self; bundle.has_parent_path() && bundle != bundle.parent_path(); bundle = bundle.parent_path())
        {
            if (bundle.extension() != ".app") continue;
            std::error_code ec;
            for (const auto* name : {"userdata", "game", "peggle2_settings.ini", "controller_slots.txt"})
            {
                if (fs::exists(self.parent_path() / name, ec) || ec ||
                    fs::exists(bundle / name, ec) || ec)
                {
                    error = "Check for game or save files inside the app bundle before updating manually.";
                    return false;
                }
            }
            const auto app = stage.files / "Peggle2.app";
            if (!fs::is_regular_file(app / "Contents/MacOS/Peggle2-bin", ec) ||
                !fs::is_regular_file(app / "Contents/MacOS/Peggle2", ec))
            {
                error = "The update does not contain a complete Peggle2.app.";
                return false;
            }
            // Prepare on the app volume before touching the live bundle. The data
            // directory and the app can be on different volumes.
            auto swap = bundle.parent_path() / (".peggle2-swap-" + std::to_string(peggle2::plat::TickMs()));
            bool needAdmin = false;
            if (!fs::create_directory(swap, ec))
            {
                Log("[update] cannot create swap folder %s: %s (%d)",
                    swap.string().c_str(), ec.message().c_str(), ec.value());
                if (ec == std::errc::read_only_file_system)
                {
                    error = "Peggle2.app is on a read-only folder (" + bundle.parent_path().string() +
                            "). Copy it to Applications, reopen it, and try updating again.";
                    return false;
                }
                if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted)
                {
                    needAdmin = true;
                }
                else
                {
                    error = "Cannot write to the app folder (" + bundle.parent_path().string() + ": " + ec.message() + ").";
                    return false;
                }
            }
            if (!needAdmin)
            {
                auto next = swap / "Peggle2.app", previous = swap / "previous.app";
                std::string copy = "ditto " + ShellQuote(app.string()) + " " + ShellQuote(next.string());
                std::string verify = "codesign --verify --deep --strict " + ShellQuote(next.string());
                if (std::system(copy.c_str()) != 0 || std::system(verify.c_str()) != 0)
                {
                    fs::remove_all(swap, ec);
                    error = "Could not stage and verify the new app bundle.";
                    return false;
                }
                if (!stage.ProtectSaves(rel, error)) { fs::remove_all(swap, ec); return false; }
                fs::rename(bundle, previous, ec);
                if (ec)
                {
                    Log("[update] cannot move running app %s: %s (%d)",
                        bundle.string().c_str(), ec.message().c_str(), ec.value());
                    fs::remove_all(swap, ec);
                    if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted)
                    {
                        needAdmin = true;
                    }
                    else
                    {
                        error = "Could not move the running app (" + ec.message() + ").";
                        return false;
                    }
                }
                else
                {
                    fs::rename(next, bundle, ec);
                    if (ec)
                    {
                        fs::rename(previous, bundle, ec);
                        error = "Could not replace the app.";
                        if (ec) error += " The original is at " + previous.string();
                        else fs::remove_all(swap, ec);
                        return false;
                    }
                    fs::remove_all(swap, ec);
                }
            }
            if (needAdmin)
            {
                std::string preVerify = "codesign --verify --deep --strict " + ShellQuote(app.string());
                if (std::system(preVerify.c_str()) != 0)
                {
                    error = "Downloaded Peggle2.app failed signature verification.";
                    return false;
                }
                if (!stage.ProtectSaves(rel, error)) return false;
                Log("[update] requesting macOS administrator permission to update %s", bundle.string().c_str());
                if (!InstallMacBundleWithAdminPrompt(app, bundle, swap))
                {
                    error = "Could not update " + bundle.parent_path().string() +
                            ". Move Peggle2.app to ~/Applications or grant administrator permission and try again.";
                    return false;
                }
            }
            stage.Clean();
            Log("[update] installed %s (.app bundle): restarting", rel.tag.c_str());
            return SpawnAndExitPosix(error, bundle, bundle.parent_path(), true);
        }
#endif
        if (!stage.ProtectSaves(rel, error) || !InstallFlat(stage, self, false, error)) return false;
        stage.Clean();
        Log("[update] installed %s: restarting", rel.tag.c_str());
        return SpawnAndExitPosix(error, self, self.parent_path(), false);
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

void PrepareUpdateData()
{
    const auto root = PortDir();
    if (!peggle2::update::BackupSaves(root, PortVersion()))
        Log("[update] could not create the startup save backup for %s", PortVersion());
    peggle2::update::CleanupPrevious(root);
}

// Check for a newer release. interactive: report "up to date"/errors in message boxes (Check
// now); otherwise only offer an update that exists (startup check, update_mode ask/auto).
void CheckForUpdates(bool interactive)
{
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
    bool newer = peggle2::update::IsNewer(current, rel.tag);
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
    bool newer = peggle2::update::IsNewer(current, rel.tag);
    Log("[update] background check: latest %s, this build %s%s", rel.tag.c_str(), current.c_str(), modified ? " (modified)" : "");
    if (!newer || rel.assetUrl.empty() || modified) return;
    OverlayNotifyUpdate(rel.tag);
}
