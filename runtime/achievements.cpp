// Achievements: see achievements.h.
//
// XDBF layout (big-endian): header { "XDBF", u32 version, u32 entryTableLength, u32 entryCount,
// u32 freeTableLength, u32 freeCount }, then entries { u16 namespace, u64 id, u32 offset,
// u32 length } and free entries (8 bytes); entry data starts after both tables.
// Namespace 1 (metadata) "XACH": { "XACH", u32 version, u32 size, u16 count } then 0x24-byte
// entries { u16 id, u16 nameString, u16 descriptionString, u16 lockedString, u32 imageId,
// u16 gamerscore, u16 pad, u32 flags, 16 bytes unused }. Namespace 2: images (PNG) by image id.
// Namespace 3: string tables "XSTR" per language id: { "XSTR", u32 version, u32 size, u16 count }
// then { u16 id, u16 length, UTF-8 bytes }.
#include "achievements.h"
#include "runtime.h"
#include "settings.h"
#include "update_files.h"

#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
#include <rl_achievements.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

#include <image.h>   // XenonUtils

#ifdef PEGGLE2_HAVE_ZLIB
#include <zlib.h>
#endif

#include "platform.h"
#ifdef _WIN32
#include <mmsystem.h>
#else
extern void PlayWavMemoryAsync(const uint8_t* wav, size_t len, float gain);
#endif

namespace
{
    std::mutex g_lock;
    std::vector<AchievementDef> g_defs;
    std::map<uint32_t, std::vector<uint8_t>> g_images;
    std::map<uint32_t, int64_t> g_allUnlocks;   // preserves hidden/DLC unlocks across DLC toggles
    std::atomic<bool> g_loaded{ false };
    uint32_t g_loadedLanguage = 0;
#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
    // All rl_ach_* calls are serialized by g_rlLock and never nested with g_lock.
    std::mutex g_rlLock;
    std::atomic<bool> g_rlStarted{ false };
    std::atomic<bool> g_rlReady{ false };
    bool g_rlShutdown = false;
    std::set<uint32_t> g_rlDefinedIds;

    bool RecompAchievementsRequested()
    {
        if (getenv("PEGGLE2_CAPTURE_TITLE")) return false;
        const char* s = getenv("RL_SESSION");
        if (s && *s) return true;
        const char* t = getenv("RL_ACH_TEST");
        return t && *t && strcmp(t, "0") != 0;
    }

    // Forward newly added achievements (e.g. Magical Masters DLC installed/enabled mid-session)
    // to an active RecompLauncher session without duplicating already-defined IDs.
    void SyncRlNewDefinitions(const std::vector<AchievementDef>& defs)
    {
        if (defs.empty() || !g_rlReady.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> rl(g_rlLock);
        if (g_rlShutdown || !g_rlReady.load(std::memory_order_relaxed)) return;
        for (const auto& d : defs)
        {
            if (g_rlDefinedIds.insert(d.id).second)
            {
                rl_ach_native_define(d.id, d.name.c_str(), d.description.c_str(), d.gamerscore);
                if (d.unlockedAt) rl_ach_native_earlier(d.id);
            }
        }
    }
#endif

    uint16_t BE16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
    uint32_t BE32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
    uint64_t BE64(const uint8_t* p) { return uint64_t(BE32(p)) << 32 | BE32(p + 4); }

    std::filesystem::path UnlockFile() { return PortDir() / "userdata" / "achievements.ini"; }

    void LoadUnlocks()
    {
        std::ifstream f(UnlockFile());
        std::string line;
        while (std::getline(f, line))
        {
            unsigned id = 0;
            long long t = 0;
            if (std::sscanf(line.c_str(), "%u = %lld", &id, &t) == 2 && t != 0) g_allUnlocks[id] = t;
        }
        for (auto& d : g_defs)
            if (auto it = g_allUnlocks.find(d.id); it != g_allUnlocks.end()) d.unlockedAt = it->second;
    }

    void SaveUnlocks()
    {
        for (const auto& d : g_defs)
            if (d.unlockedAt) g_allUnlocks[d.id] = d.unlockedAt;
        std::error_code ec;
        std::filesystem::create_directories(UnlockFile().parent_path(), ec);
        std::ostringstream f;
        f << "# Peggle 2 recompiled: unlocked achievements (id = unix time)\n";
        for (const auto& [id, ts] : g_allUnlocks)
            if (ts) f << id << " = " << ts << "\n";
        if (ec || !peggle2::update::WriteText(UnlockFile(), f.str()))
            Log("[achievements] could not write unlocks, previous file retained");
    }

    // ---- Pop-ups -----------------------------------------------------------------------------
    struct Popup { std::string title, detail; uint32_t id = 0xFFFFFFFF; };   // id: the achievement (its icon)
    std::deque<Popup> g_popups;
    std::chrono::steady_clock::time_point g_popupStart{};
    constexpr auto kPopupTime = std::chrono::milliseconds(5000);

    // A short two-note chime (synthesized: no asset needed), as a 16-bit mono WAV in memory.
    std::vector<uint8_t> Chime(int volumePercent)
    {
        const int rate = 44100, n = rate * 7 / 10;
        std::vector<int16_t> pcm(size_t(n), 0);
        const double notes[2][2] = { { 0.0, 880.0 }, { 0.12, 1318.5 } };   // start (s), frequency (Hz)
        for (auto& note : notes)
            for (int i = int(note[0] * rate); i < n; i++)
            {
                double t = double(i) / rate - note[0];
                double v = std::sin(2 * 3.14159265358979 * note[1] * t) * std::exp(-t * 5.0) * 0.35 * volumePercent / 100.0;
                pcm[size_t(i)] = int16_t(std::clamp(pcm[size_t(i)] + v * 32767.0, -32768.0, 32767.0));
            }
        std::vector<uint8_t> wav(44 + pcm.size() * 2);
        auto put32 = [&](size_t at, uint32_t v) { memcpy(&wav[at], &v, 4); };
        auto put16 = [&](size_t at, uint16_t v) { memcpy(&wav[at], &v, 2); };
        memcpy(&wav[0], "RIFF", 4); put32(4, uint32_t(wav.size() - 8)); memcpy(&wav[8], "WAVEfmt ", 8);
        put32(16, 16); put16(20, 1); put16(22, 1); put32(24, rate); put32(28, rate * 2); put16(32, 2); put16(34, 16);
        memcpy(&wav[36], "data", 4); put32(40, uint32_t(pcm.size() * 2));
        memcpy(&wav[44], pcm.data(), pcm.size() * 2);
        return wav;
    }

    bool HasMagicalMastersMod(const std::filesystem::path& hintDir)
    {
        return MagicalMastersActive(hintDir);
    }

    // Minimal in-memory RGBA8 -> PNG encoder (uses zlib) for custom DLC achievement badges.
    std::vector<uint8_t> EncodeRgbaPng(const uint8_t* rgba, uint32_t w, uint32_t h)
    {
        std::vector<uint8_t> out;
#ifdef PEGGLE2_HAVE_ZLIB
        std::vector<uint8_t> raw;
        raw.reserve(size_t(h) * (1 + size_t(w) * 4));
        for (uint32_t y = 0; y < h; ++y)
        {
            raw.push_back(0); // filter type 0
            raw.insert(raw.end(), rgba + size_t(y) * w * 4, rgba + size_t(y + 1) * w * 4);
        }
        uLongf zCap = compressBound(uLong(raw.size()));
        std::vector<uint8_t> zdat(zCap);
        if (compress2(zdat.data(), &zCap, raw.data(), uLong(raw.size()), 6) != Z_OK) return {};
        zdat.resize(zCap);

        auto pushBe32 = [&](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(uint8_t(x >> 24)); v.push_back(uint8_t(x >> 16));
            v.push_back(uint8_t(x >> 8));  v.push_back(uint8_t(x));
        };
        auto pushChunk = [&](const char tag[4], const uint8_t* data, size_t len) {
            pushBe32(out, uint32_t(len));
            size_t start = out.size();
            out.insert(out.end(), tag, tag + 4);
            if (len) out.insert(out.end(), data, data + len);
            uLong c = crc32(0L, Z_NULL, 0);
            c = crc32(c, out.data() + start, uInt(4 + len));
            pushBe32(out, uint32_t(c));
        };
        const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
        out.insert(out.end(), sig, sig + 8);
        uint8_t ihdr[13] = {
            uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w),
            uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h),
            8, 6, 0, 0, 0
        };
        pushChunk("IHDR", ihdr, 13);
        pushChunk("IDAT", zdat.data(), zdat.size());
        pushChunk("IEND", nullptr, 0);
#endif
        return out;
    }

    // Crisp 64x64 Peggle-2-styled rounded badge with optional rainbow arc and bold outlined digits ("210", "240").
    std::vector<uint8_t> MakeDlcBadgePng(uint8_t bgR, uint8_t bgG, uint8_t bgB,
                                         uint8_t rayR, uint8_t rayG, uint8_t rayB,
                                         bool rainbow, const char* digits, bool starEmblem)
    {
        constexpr int W = 128, H = 128;
        std::vector<uint8_t> px(W * H * 4, 0);

        auto sdSeg = [](float px, float py, float ax, float ay, float bx, float by) -> float {
            float pax = px - ax, pay = py - ay;
            float bax = bx - ax, bay = by - ay;
            float h = std::clamp((pax * bax + pay * bay) / std::max(1e-6f, bax * bax + bay * bay), 0.0f, 1.0f);
            float dx = pax - bax * h, dy = pay - bay * h;
            return std::sqrt(dx * dx + dy * dy);
        };

        auto sdArc = [](float px, float py, float cx, float cy, float rad, float a0, float a1) -> float {
            float dx = px - cx, dy = py - cy;
            float a = std::atan2(dy, dx);
            // Normalize angle relative to [a0, a1]
            while (a < a0 - 3.14159265f) a += 6.2831853f;
            while (a > a1 + 3.14159265f) a -= 6.2831853f;
            if (a >= a0 && a <= a1)
                return std::abs(std::sqrt(dx * dx + dy * dy) - rad);
            float x0 = cx + rad * std::cos(a0), y0 = cy + rad * std::sin(a0);
            float x1 = cx + rad * std::cos(a1), y1 = cy + rad * std::sin(a1);
            float d0 = std::hypot(px - x0, py - y0);
            float d1 = std::hypot(px - x1, py - y1);
            return std::min(d0, d1);
        };

        auto sdDigit = [&](char ch, float lx, float ly) -> float {
            // Local digit box: x in [0, 24], y in [0, 56], stroke half-width = 4.6
            constexpr float sw = 4.6f;
            if (ch == '2')
            {
                float d = sdArc(lx, ly, 12.0f, 15.0f, 9.5f, -2.75f, 0.35f);
                d = std::min(d, sdSeg(lx, ly, 20.9f, 18.2f, 4.5f, 49.0f));
                d = std::min(d, sdSeg(lx, ly, 4.5f, 50.0f, 21.5f, 50.0f));
                return d - sw;
            }
            if (ch == '1')
            {
                float d = sdSeg(lx, ly, 13.5f, 6.0f, 13.5f, 50.0f);
                d = std::min(d, sdSeg(lx, ly, 4.5f, 14.5f, 13.5f, 6.0f));
                return d - sw;
            }
            if (ch == '4')
            {
                float d = sdSeg(lx, ly, 18.0f, 6.0f, 18.0f, 50.0f);
                d = std::min(d, sdSeg(lx, ly, 16.5f, 7.0f, 3.5f, 36.0f));
                d = std::min(d, sdSeg(lx, ly, 3.5f, 36.5f, 22.0f, 36.5f));
                return d - sw;
            }
            // '0' — chunky vertical stadium with crisp inner oval cutout
            float cx = lx - 12.0f;
            float cy = std::max(0.0f, std::abs(ly - 28.0f) - 13.0f);
            float r = std::hypot(cx, cy);
            float outer = r - 11.8f;
            float inner = 3.2f - std::hypot(cx * 1.15f, std::max(0.0f, std::abs(ly - 28.0f) - 12.5f));
            return std::max(outer, inner);
        };

        auto sample = [&](float fx, float fy, float outRgb[3]) {
            // Subtle white outer border (matching Peggle 2 achievement tiles)
            if (fx < 3.0f || fx > W - 3.0f || fy < 3.0f || fy > H - 3.0f)
            {
                outRgb[0] = 250.0f; outRgb[1] = 252.0f; outRgb[2] = 255.0f;
                return;
            }

            // Sunburst rays radiating from lower center
            float ang = std::atan2(fy - 114.0f, fx - 64.0f);
            int sector = int(std::floor((ang + 3.14159265f) / (3.14159265f / 12.0f)));
            bool ray = (sector & 1) == 0;
            float r = ray ? rayR : bgR;
            float g = ray ? rayG : bgG;
            float b = ray ? rayB : bgB;

            if (rainbow)
            {
                float rd = std::hypot(fx - 68.0f, fy - 126.0f);
                if (rd < 80.0f && rd >= 74.5f) { r = 252; g = 254; b = 255; } // crisp white halo
                else if (rd < 74.5f && rd >= 71.0f) { r = 26; g = 96; b = 114; } // dark teal outline
                else if (rd < 71.0f && rd >= 57.0f) { r = ray ? 74 : 52; g = ray ? 196 : 176; b = ray ? 248 : 240; } // sky blue
                else if (rd < 57.0f && rd >= 43.0f) { r = ray ? 250 : 242; g = ray ? 112 : 88; b = ray ? 52 : 34; }  // red-orange
                else if (rd < 43.0f && rd >= 29.0f) { r = ray ? 255 : 252; g = ray ? 236 : 220; b = ray ? 76 : 40; } // yellow
                else if (rd < 29.0f) { r = ray ? 168 : 138; g = ray ? 246 : 238; b = ray ? 252 : 246; }              // inner cyan
            }

            if (starEmblem)
            {
                float rx = fx - 64.0f, ry = fy - 64.0f;
                float rad = std::hypot(rx, ry);
                float a = std::atan2(ry, rx) + 3.14159265f / 2.0f;
                float a5 = std::fmod(a + 6.2831853f, 6.2831853f / 5.0f) - (3.14159265f / 5.0f);
                float starR = 22.0f / std::max(0.45f, std::cos(a5) * 0.85f + 0.15f * std::cos(a5 * 2.0f));
                if (rad <= starR + 4.0f)
                {
                    if (rad > starR) { r = 30; g = 24; b = 48; }
                    else { r = 255; g = 242; b = 130; }
                }
            }

            if (digits && digits[0])
            {
                // Chunky Peggle 2 white cartoon digits with crisp dark-teal outline in upper-left
                const int n = int(std::strlen(digits));
                float bestD = 1e9f;
                float curX = 9.0f;
                constexpr float oy = 11.0f;
                for (int i = 0; i < n; ++i)
                {
                    char c = digits[i];
                    float adv = (c == '1') ? 21.0f : 27.5f;
                    float d = sdDigit(c, fx - curX, fy - oy);
                    if (d < bestD) bestD = d;
                    curX += adv;
                }
                if (bestD <= 0.0f)
                {
                    r = 255.0f; g = 255.0f; b = 255.0f;
                }
                else if (bestD <= 3.3f)
                {
                    r = 24.0f; g = 82.0f; b = 94.0f; // dark teal cartoon outline
                }
            }

            outRgb[0] = r; outRgb[1] = g; outRgb[2] = b;
        };

        // 3x3 supersampling for razor-smooth anti-aliased edges
        for (int y = 0; y < H; ++y)
        {
            for (int x = 0; x < W; ++x)
            {
                float acc[3]{ 0, 0, 0 };
                for (int sy = 0; sy < 3; ++sy)
                    for (int sx = 0; sx < 3; ++sx)
                    {
                        float rgb[3];
                        sample(x + (sx + 0.5f) / 3.0f, y + (sy + 0.5f) / 3.0f, rgb);
                        acc[0] += rgb[0]; acc[1] += rgb[1]; acc[2] += rgb[2];
                    }
                uint8_t* p = px.data() + (y * W + x) * 4;
                p[0] = uint8_t(std::clamp(acc[0] / 9.0f, 0.0f, 255.0f));
                p[1] = uint8_t(std::clamp(acc[1] / 9.0f, 0.0f, 255.0f));
                p[2] = uint8_t(std::clamp(acc[2] / 9.0f, 0.0f, 255.0f));
                p[3] = 255;
            }
        }

        return EncodeRgbaPng(px.data(), W, H);
    }

    void AppendMagicalMastersAchievements(std::vector<AchievementDef>& defs,
                                          std::map<uint32_t, std::vector<uint8_t>>& images,
                                          const std::filesystem::path& hintDir)
    {
        if (!HasMagicalMastersMod(hintDir)) return;
        for (const auto& d : defs)
            if (d.id == kAchFairilyComplete) return; // already appended

        constexpr uint32_t kImgFairily  = 0xD1C00101u;
        constexpr uint32_t kImgViolet   = 0xD1C00102u;
        constexpr uint32_t kImg210      = 0xD1C00103u;
        constexpr uint32_t kImgMultiball= 0xD1C00104u;
        constexpr uint32_t kImgShark    = 0xD1C00105u;
        constexpr uint32_t kImg240      = 0xD1C00106u;

        auto loadModIcon = [&](const char* filename, std::vector<uint8_t> fallback) -> std::vector<uint8_t> {
            std::error_code ec;
            auto tryLoad = [&](const std::filesystem::path& p, std::vector<uint8_t>& out) -> bool {
                if (!std::filesystem::is_regular_file(p, ec)) return false;
                std::ifstream f(p, std::ios::binary | std::ios::ate);
                if (!f) return false;
                auto sz = f.tellg();
                if (sz <= 8 || sz > (8 << 20)) return false;
                out.resize(size_t(sz));
                f.seekg(0);
                return bool(f.read(reinterpret_cast<char*>(out.data()), sz));
            };
            std::vector<uint8_t> data;
            if (!hintDir.empty() && tryLoad(hintDir / "mods" / "magical_masters" / "achievements" / filename, data))
                return data;
            if (tryLoad(PortDir() / "game" / "mods" / "magical_masters" / "achievements" / filename, data))
                return data;
            if (tryLoad(PortDir() / "assets" / "achievements" / filename, data))
                return data;
            return fallback;
        };

        images[kImgFairily]   = loadModIcon("101.png", MakeDlcBadgePng(145, 76, 214, 178, 108, 240, false, nullptr, true));
        images[kImgViolet]    = loadModIcon("102.png", MakeDlcBadgePng(108, 52, 186, 138, 78, 214,  false, nullptr, true));
        images[kImg210]       = loadModIcon("103.png", MakeDlcBadgePng(120, 232, 242, 152, 244, 250, true,  "210",   false));
        images[kImgMultiball] = loadModIcon("104.png", MakeDlcBadgePng(238, 168, 36, 252, 204, 72,  false, nullptr, true));
        images[kImgShark]     = loadModIcon("105.png", MakeDlcBadgePng(36, 138, 218, 68, 172, 242,  false, nullptr, true));
        images[kImg240]       = loadModIcon("106.png", MakeDlcBadgePng(120, 232, 242, 152, 244, 250, true,  "240",   false));

        auto add = [&](uint16_t id, uint16_t gs, uint32_t img, const char* name, const char* desc) {
            AchievementDef d;
            d.id = id;
            d.gamerscore = gs;
            d.imageId = img;
            d.secret = false;
            d.name = name;
            d.description = desc;
            d.lockedDescription = desc;
            defs.push_back(std::move(d));
        };
        add(kAchFairilyComplete,      50,  kImgFairily,   "Fairily Complete",       "Complete all Hallelujah Hollow levels");
        add(kAchVivaTheViolet,        25,  kImgViolet,    "Viva the Violet",        "Complete all Hallelujah Hollow trials");
        add(kAchEvenMoreCheevos,      150, kImg210,       "Even. More. Cheevos.",   "Complete 210 optional objectives");
        add(kAchMultiballularMadness, 50,  kImgMultiball, "Multiballular Madness!", "Complete all Jimmy's Jammin' Jaunt levels");
        add(kAchJumpThatShark,        25,  kImgShark,     "Jump That Shark!",       "Complete all Jimmy's Jammin' Jaunt trials");
        add(kAchAwwYissDatCheev,      150, kImg240,       "Aww yiss... Dat Cheev",  "Complete 240 optional objectives");
    }

    void PlayPopupSound()
    {
        const Settings& s = GetSettings();
        if (s.popupVolume <= 0) return;
#ifdef _WIN32
        static std::mutex soundLock;
        static std::vector<uint8_t> sound;   // must stay alive while it plays (SND_ASYNC)
        std::lock_guard<std::mutex> lk(soundLock);
        PlaySoundW(nullptr, nullptr, 0);     // stop any prior async playback before mutating buffer
        sound.clear();
        if (!s.popupSound.empty())
        {
            std::ifstream f(std::filesystem::u8path(s.popupSound), std::ios::binary);
            sound.assign(std::istreambuf_iterator<char>(f), {});
        }
        if (sound.size() < 44) sound = Chime(s.popupVolume);
        PlaySoundW((LPCWSTR)sound.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
#else
        std::vector<uint8_t> sound;
        bool custom = false;
        if (!s.popupSound.empty())
        {
            std::ifstream f(std::filesystem::u8path(s.popupSound), std::ios::binary);
            sound.assign(std::istreambuf_iterator<char>(f), {});
            custom = sound.size() >= 44;
        }
        if (!custom) sound = Chime(s.popupVolume);
        float gain = custom ? (std::clamp(s.popupVolume, 0, 100) / 100.0f) : 1.0f;
        ::PlayWavMemoryAsync(sound.data(), sound.size(), gain);
#endif
    }
}

namespace
{
bool LoadAchievementsFromImageWithHint(const uint8_t* xex, size_t xexSize, const uint8_t* image, uint64_t imageBase,
                                       size_t imageSize, uint32_t languageId, const std::filesystem::path& hintDir)
{
    // Resource info header (key 0x000002FF) in the XEX header: { u32 size, { char name[8], u32 address, u32 size }... }
    if (xexSize < 0x18 || memcmp(xex, "XEX2", 4) != 0) return false;
    uint32_t headerCount = BE32(xex + 0x14);
    const uint8_t* xdbf = nullptr;
    size_t xdbfSize = 0;
    for (uint32_t i = 0; i < headerCount && 0x18 + i * 8 + 8 <= xexSize; i++)
    {
        if (BE32(xex + 0x18 + i * 8) != 0x000002FF) continue;
        uint32_t at = BE32(xex + 0x18 + i * 8 + 4);
        if (at + 4 > xexSize) break;
        uint32_t n = (BE32(xex + at) - 4) / 16;
        for (uint32_t j = 0; j < n && at + 4 + j * 16 + 16 <= xexSize; j++)
        {
            uint32_t addr = BE32(xex + at + 4 + j * 16 + 8), size = BE32(xex + at + 4 + j * 16 + 12);
            if (addr >= imageBase && addr - imageBase + size <= imageSize)
            {
                const uint8_t* p = image + (addr - imageBase);
                if (memcmp(p, "XDBF", 4) == 0) { xdbf = p; xdbfSize = size; }
            }
        }
    }
    if (!xdbf || xdbfSize < 0x18) { Log("[achievements] no XDBF resource in the game"); return false; }
    uint32_t tableLen = BE32(xdbf + 8), count = BE32(xdbf + 12), freeLen = BE32(xdbf + 16);
    size_t dataStart = 0x18 + size_t(tableLen) * 0x12 + size_t(freeLen) * 8;
    struct Entry { uint16_t ns; uint64_t id; const uint8_t* data; uint32_t len; };
    std::vector<Entry> entries;
    for (uint32_t i = 0; i < count && 0x18 + i * 0x12 + 0x12 <= xdbfSize; i++)
    {
        const uint8_t* e = xdbf + 0x18 + i * 0x12;
        uint32_t off = BE32(e + 10), len = BE32(e + 14);
        if (dataStart + off + len > xdbfSize) continue;
        entries.push_back({ BE16(e), BE64(e + 2), xdbf + dataStart + off, len });
    }
    auto find = [&](uint16_t ns, uint64_t id) -> const Entry* {
        for (auto& e : entries) if (e.ns == ns && e.id == id) return &e;
        return nullptr;
    };
    auto tag = [](const char* t) { return uint64_t(uint8_t(t[0])) << 24 | uint64_t(uint8_t(t[1])) << 16 | uint64_t(uint8_t(t[2])) << 8 | uint8_t(t[3]); };

    // Strings in the requested language, falling back to English.
    std::map<uint16_t, std::string> strings;
    auto loadStrings = [&](uint32_t lang) {
        const Entry* e = find(3, lang);
        if (!e || e->len < 14 || memcmp(e->data, "XSTR", 4) != 0) return false;
        uint16_t n = BE16(e->data + 12);
        size_t p = 14;
        for (uint16_t k = 0; k < n && p + 4 <= e->len; k++)
        {
            uint16_t sid = BE16(e->data + p), slen = BE16(e->data + p + 2);
            if (p + 4 + slen > e->len) break;
            strings.emplace(sid, std::string((const char*)e->data + p + 4, slen));   // emplace: first table wins
            p += 4 + slen;
        }
        return true;
    };
    bool haveLang = loadStrings(languageId);
    if (languageId != 1) loadStrings(1);

    const Entry* xach = find(1, tag("XACH"));
    if (!xach || xach->len < 14) { Log("[achievements] no achievement table"); return false; }
    std::vector<AchievementDef> defs;
    uint16_t n = BE16(xach->data + 12);
    for (uint16_t k = 0; k < n && 14 + size_t(k + 1) * 0x24 <= xach->len; k++)
    {
        const uint8_t* a = xach->data + 14 + size_t(k) * 0x24;
        AchievementDef d;
        d.id = BE16(a);
        d.name = strings[BE16(a + 2)];
        d.description = strings[BE16(a + 4)];
        d.lockedDescription = strings[BE16(a + 6)];
        d.imageId = BE32(a + 8);
        d.gamerscore = BE16(a + 12);
        d.secret = (BE32(a + 16) & 0x8) == 0;   // "show unachieved" flag clear: secret
        defs.push_back(std::move(d));
    }
    std::map<uint32_t, std::vector<uint8_t>> images;
    for (auto& e : entries)
        if (e.ns == 2) images[uint32_t(e.id)].assign(e.data, e.data + e.len);

    std::vector<AchievementDef> rlDefs;
    {
        std::lock_guard<std::mutex> g(g_lock);
        if (g_loaded.load(std::memory_order_relaxed) && g_loadedLanguage == languageId) return true;
        AppendMagicalMastersAchievements(defs, images, hintDir.empty() ? g_gameDir : hintDir);
        g_defs = std::move(defs);
        g_images = std::move(images);
        LoadUnlocks();
        g_loadedLanguage = languageId;
        g_loaded.store(true, std::memory_order_release);
#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
        if (RecompAchievementsRequested() && !g_rlStarted.exchange(true, std::memory_order_acq_rel))
            rlDefs = g_defs;
#endif
        uint32_t unlocked = 0, total = 0, score = 0;
        for (auto& d : g_defs) { total += d.gamerscore; if (d.unlockedAt) { unlocked++; score += d.gamerscore; } }
        Log("[achievements] %zu achievements (%u G), %u unlocked (%u G); strings in language %u%s", g_defs.size(), total, unlocked,
            score, languageId, haveLang ? "" : " (not in the game: English)");
    }
#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
    // Initialize outside g_lock so WaitNamedPipeA inside rl_ach_init cannot stall the render thread.
    if (!rlDefs.empty())
    {
        std::lock_guard<std::mutex> rl(g_rlLock);
        if (!g_rlShutdown)
        {
            rl_ach_set_info("peggle2recomp", PEGGLE2_VERSION);
            for (const auto& d : rlDefs)
            {
                g_rlDefinedIds.insert(d.id);
                rl_ach_native_define(d.id, d.name.c_str(), d.description.c_str(), d.gamerscore);
            }
            if (rl_ach_init("x360", nullptr, nullptr))
                Log("[achievements] RecompLauncher achievements channel connected");
            for (const auto& d : rlDefs)
                if (d.unlockedAt) rl_ach_native_earlier(d.id);
            g_rlReady.store(true, std::memory_order_release);
            std::atexit(AchievementsShutdown);
        }
    }
#endif
    return true;
}
} // namespace

bool LoadAchievementsFromImage(const uint8_t* xex, size_t xexSize, const uint8_t* image, uint64_t imageBase,
                               size_t imageSize, uint32_t languageId)
{
    return LoadAchievementsFromImageWithHint(xex, xexSize, image, imageBase, imageSize, languageId, g_gameDir);
}

void RefreshDlcAchievements(const std::filesystem::path& gameDir)
{
    std::vector<AchievementDef> addedForRl;
    {
        std::lock_guard<std::mutex> g(g_lock);
        if (!g_loaded.load(std::memory_order_relaxed)) return;
        if (MagicalMastersActive(gameDir))
        {
            size_t before = g_defs.size();
            AppendMagicalMastersAchievements(g_defs, g_images, gameDir);
            if (g_defs.size() != before)
            {
                LoadUnlocks();
                addedForRl.assign(g_defs.begin() + ptrdiff_t(before), g_defs.end());
                Log("[achievements] added %zu Magical Masters DLC achievements", g_defs.size() - before);
            }
        }
        else
        {
            size_t before = g_defs.size();
            g_defs.erase(std::remove_if(g_defs.begin(), g_defs.end(), [](const AchievementDef& d) {
                return d.id >= kAchFairilyComplete && d.id <= kAchAwwYissDatCheev;
            }), g_defs.end());
            if (g_defs.size() != before)
                Log("[achievements] hid %zu Magical Masters DLC achievements (DLC disabled)", before - g_defs.size());
        }
    }
#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
    SyncRlNewDefinitions(addedForRl);
#endif
}

bool LoadAchievements(const std::filesystem::path& gameDir, uint32_t languageId)
{
    std::ifstream f(gameDir / "Default.xex", std::ios::binary | std::ios::ate);
    if (!f) return false;
    auto size = f.tellg();
    if (size <= 0) return false;
    std::vector<uint8_t> xex(static_cast<size_t>(size));
    f.seekg(0);
    if (!f.read((char*)xex.data(), size)) return false;
    Image image = Image::ParseImage(xex.data(), xex.size());
    if (!image.data) return false;
    return LoadAchievementsFromImageWithHint(xex.data(), xex.size(), image.data.get(), image.base, image.size, languageId, gameDir);
}

std::vector<AchievementDef> Achievements()
{
    if (!g_loaded.load(std::memory_order_acquire)) return {};
    std::lock_guard<std::mutex> g(g_lock);
    return g_defs;
}

std::vector<uint8_t> AchievementImage(uint32_t imageId)
{
    if (!g_loaded.load(std::memory_order_acquire)) return {};
    std::lock_guard<std::mutex> g(g_lock);
    auto it = g_images.find(imageId);
    return it == g_images.end() ? std::vector<uint8_t>{} : it->second;
}

void AwardAchievement(uint32_t id)
{
    Popup p;
    {
        std::lock_guard<std::mutex> g(g_lock);
        AchievementDef* d = nullptr;
        for (auto& a : g_defs) if (a.id == id) d = &a;
        if (!d) { Log("[achievements] the game awarded unknown achievement %u", id); return; }
        if (d->unlockedAt) return;   // already had it (games re-send these)
        d->unlockedAt = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        SaveUnlocks();
        Log("[achievements] unlocked %u: %s (%u G)", id, d->name.c_str(), d->gamerscore);
        p.title = "Achievement unlocked";
        p.detail = std::to_string(d->gamerscore) + "G - " + d->name;
        p.id = d->id;
    }
    bool quietToast = false;
#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
    if (g_rlReady.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> rl(g_rlLock);
        if (g_rlReady.load(std::memory_order_relaxed))
        {
            rl_ach_native(id);
            quietToast = rl_ach_quiet_toasts() != 0;
        }
    }
#endif
    if (quietToast || !GetSettings().achievementPopups) return;
    {
        std::lock_guard<std::mutex> g(g_lock);
        g_popups.push_back(std::move(p));
        if (g_popups.size() == 1) g_popupStart = std::chrono::steady_clock::now();
    }
    PlayPopupSound();
}

void PreviewAchievementPopup()
{
    {
        std::lock_guard<std::mutex> g(g_lock);
        Popup p;
        p.title = "Achievement unlocked";
        p.detail = g_defs.empty() ? std::string("10G - Test pop-up") : std::to_string(g_defs.front().gamerscore) + "G - " + g_defs.front().name;
        if (!g_defs.empty()) p.id = g_defs.front().id;
        g_popups.push_back(p);
        if (g_popups.size() == 1) g_popupStart = std::chrono::steady_clock::now();
    }
    PlayPopupSound();
}

bool CurrentAchievementPopup(std::string& title, std::string& detail, uint32_t* achievementId)
{
    bool next = false;
    {
        std::lock_guard<std::mutex> g(g_lock);
        auto now = std::chrono::steady_clock::now();
        if (!g_popups.empty() && now - g_popupStart > kPopupTime)
        {
            g_popups.pop_front();
            g_popupStart = now;
            next = !g_popups.empty();   // the next queued pop-up starts now
        }
        if (!g_popups.empty())
        {
            title = g_popups.front().title;
            detail = g_popups.front().detail;
            if (achievementId) *achievementId = g_popups.front().id;
        }
    }
    if (next) PlayPopupSound();
    return !title.empty();
}

void AchievementsFrame()
{
#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
    if (!g_rlReady.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> rl(g_rlLock);
    if (g_rlReady.load(std::memory_order_relaxed)) rl_ach_frame();
#endif
}

void AchievementsSaveLoaded()
{
#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
    if (!g_rlReady.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> rl(g_rlLock);
    if (g_rlReady.load(std::memory_order_relaxed)) rl_ach_save_loaded();
#endif
}

void AchievementsShutdown()
{
#ifdef PEGGLE2_HAVE_RL_ACHIEVEMENTS
    std::lock_guard<std::mutex> rl(g_rlLock);
    g_rlShutdown = true;
    if (g_rlReady.exchange(false, std::memory_order_acq_rel))
        rl_ach_shutdown();
#endif
}
