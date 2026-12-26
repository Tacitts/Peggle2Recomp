// Host renderer for Linux and macOS: SDL2 window + Vulkan 1.1 swapchain (MoltenVK on macOS).
// Runs on the process main thread (required by macOS Cocoa/AppKit) while guest boot runs on a worker thread.
#include "runtime.h"
#include "platform.h"
#include "mouse_aim.h"
#include "area_nav.h"
#include "settings_overlay.h"
#include "frame_stats.h"
#include "settings.h"
#include "achievements.h"
#include "xenos.h"

#include <SDL.h>
#include <SDL_vulkan.h>
#include <vulkan/vulkan.h>
#ifdef PEGGLE2_HAVE_ZLIB
#include <zlib.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

bool IntroSkipHidingScreen();   // skip_intro.cpp
uint64_t TitleScreenSince();    // skip_intro.cpp


// ---- Xenos texture decoding (CPU, shared with draw_vk.cpp and gpu.cpp) ----------------------
namespace
{
    uint32_t TiledOffset(uint32_t x, uint32_t y, uint32_t pitch, uint32_t bpb)
    {
        uint32_t alignedWidth = (pitch + 31) & ~31u;
        uint32_t logBpp = (bpb >> 2) + ((bpb >> 1) >> (bpb >> 2));
        uint32_t macro = ((x >> 5) + (y >> 5) * (alignedWidth >> 5)) << (logBpp + 7);
        uint32_t micro = ((x & 7) + ((y & 6) << 2)) << logBpp;
        uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + logBpp)) + ((y & 1) << 4);
        return (((offset & ~511u) << 3) + ((offset & 448) << 2) + (offset & 63) + ((y & 16) << 7) +
                ((((y & 8) >> 2) + (x >> 3)) & 3) << 6) >> logBpp;
    }

    void SwapBlock(uint8_t* b, uint32_t n, uint32_t endian)
    {
        for (uint32_t i = 0; i + 4 <= n; i += 4)
        {
            uint8_t t;
            switch (endian)
            {
            case 1: std::swap(b[i], b[i + 1]); std::swap(b[i + 2], b[i + 3]); break;
            case 2: t = b[i]; b[i] = b[i + 3]; b[i + 3] = t; t = b[i + 1]; b[i + 1] = b[i + 2]; b[i + 2] = t; break;
            case 3: std::swap(b[i], b[i + 2]); std::swap(b[i + 1], b[i + 3]); break;
            default: break;
            }
        }
    }

    uint32_t Rgb565ToBgra(uint16_t c)
    {
        uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
        return 0xFF000000u | ((r * 255 / 31) << 16) | ((g * 255 / 63) << 8) | (b * 255 / 31);
    }

    void DecodeColorBlock(const uint8_t* s, uint32_t out[16], bool dxt1)
    {
        uint16_t c0 = uint16_t(s[0] | (s[1] << 8)), c1 = uint16_t(s[2] | (s[3] << 8));
        uint32_t p[4] = { Rgb565ToBgra(c0), Rgb565ToBgra(c1), 0, 0 };
        auto mix = [](uint32_t a, uint32_t b, int wa, int wb, int d) {
            uint32_t r = 0xFF000000u;
            for (int sh = 0; sh < 24; sh += 8)
                r |= ((((a >> sh) & 255) * wa + ((b >> sh) & 255) * wb) / d) << sh;
            return r;
        };
        if (!dxt1 || c0 > c1) { p[2] = mix(p[0], p[1], 2, 1, 3); p[3] = mix(p[0], p[1], 1, 2, 3); }
        else { p[2] = mix(p[0], p[1], 1, 1, 2); p[3] = 0; }
        uint32_t bits = s[4] | (s[5] << 8) | (s[6] << 16) | (uint32_t(s[7]) << 24);
        for (int i = 0; i < 16; i++) out[i] = p[(bits >> (2 * i)) & 3];
    }

    bool FormatBlocks(uint32_t fmt, uint32_t& bpb, uint32_t& blockDim)
    {
        switch (fmt)
        {
        case 2: bpb = 1; blockDim = 1; return true;
        case 4: case 10: bpb = 2; blockDim = 1; return true;
        case 6: bpb = 4; blockDim = 1; return true;
        case 26: bpb = 8; blockDim = 1; return true;
        case 18: case 52: bpb = 8; blockDim = 4; return true;
        case 19: case 20: case 53: case 54: bpb = 16; blockDim = 4; return true;
        default: return false;
        }
    }

    bool DecodeTexture(const GuestTextureInfo& t, std::vector<uint32_t>& out, const uint8_t* snapshot = nullptr, size_t snapshotSize = 0)
    {
        enum { k_8 = 2, k_5_6_5 = 4, k_8_8_8_8 = 6, k_8_8 = 10, k_DXT1 = 18, k_DXT2_3 = 19, k_DXT4_5 = 20, k_16_16_16_16 = 26,
               k_DXT1_AS_16 = 52, k_DXT2_3_AS_16 = 53, k_DXT4_5_AS_16 = 54 };
        uint32_t fmt = t.format, bpb, blockDim;
        if (!FormatBlocks(fmt, bpb, blockDim)) return false;
        uint32_t w = t.width, h = t.height;
        uint32_t bw = (w + blockDim - 1) / blockDim, bh = (h + blockDim - 1) / blockDim;
        uint32_t pitchBlocks = std::max<uint32_t>((t.pitch ? t.pitch : w) / blockDim, bw);
        if (t.tiled) pitchBlocks = (pitchBlocks + 31) & ~31u;
        out.assign(size_t(w) * h, 0xFF000000u);

        uint8_t block[16];
        for (uint32_t by = 0; by < bh; by++)
        {
            for (uint32_t bx = 0; bx < bw; bx++)
            {
                uint32_t idx = t.tiled ? TiledOffset(bx, by, pitchBlocks, bpb) : by * pitchBlocks + bx;
                uint64_t src = uint64_t(t.address) + uint64_t(idx) * bpb;
                if (snapshot)
                {
                    size_t at = size_t(idx) * bpb;
                    if (at + bpb <= snapshotSize) memcpy(block, snapshot + at, bpb);
                    else memset(block, 0, bpb);
                }
                else
                {
                    if (src + bpb > 0xC0000000ull) return false;
                    memcpy(block, GuestPtr(uint32_t(src)), bpb);
                }
                SwapBlock(block, std::max<uint32_t>(bpb, 4), t.endian);
                if (blockDim == 1)
                {
                    uint32_t& o = out[size_t(by) * w + bx];
                    if (fmt == k_8) o = 0xFF000000u | (block[0] * 0x010101u);
                    else if (fmt == k_8_8) o = (uint32_t(block[1]) << 24) | (block[0] * 0x010101u);
                    else if (fmt == k_5_6_5) o = Rgb565ToBgra(uint16_t(block[0] | (block[1] << 8)));
                    else if (fmt == k_16_16_16_16) o = block[1] | (block[3] << 8) | (block[5] << 16) | (uint32_t(block[7]) << 24);
                    else o = block[0] | (block[1] << 8) | (block[2] << 16) | (uint32_t(block[3]) << 24);
                    continue;
                }
                uint32_t texels[16];
                bool dxt1 = fmt == k_DXT1 || fmt == k_DXT1_AS_16;
                DecodeColorBlock(dxt1 ? block : block + 8, texels, dxt1);
                if (!dxt1)
                {
                    bool explicitAlpha = fmt == k_DXT2_3 || fmt == k_DXT2_3_AS_16;
                    uint8_t a[16];
                    if (explicitAlpha)
                        for (int i = 0; i < 16; i++) a[i] = uint8_t(((block[i / 2] >> ((i & 1) * 4)) & 15) * 17);
                    else
                    {
                        uint8_t a0 = block[0], a1 = block[1], pal[8] = { a0, a1 };
                        for (int i = 2; i < 8; i++)
                            pal[i] = a0 > a1 ? uint8_t(((8 - i) * a0 + (i - 1) * a1) / 7)
                                             : (i < 6 ? uint8_t(((6 - i) * a0 + (i - 1) * a1) / 5) : (i == 6 ? 0 : 255));
                        uint64_t bits = 0;
                        for (int i = 0; i < 6; i++) bits |= uint64_t(block[2 + i]) << (8 * i);
                        for (int i = 0; i < 16; i++) a[i] = pal[(bits >> (3 * i)) & 7];
                    }
                    for (int i = 0; i < 16; i++) texels[i] = (texels[i] & 0x00FFFFFFu) | (uint32_t(a[i]) << 24);
                }
                for (int py = 0; py < 4; py++)
                    for (int px = 0; px < 4; px++)
                    {
                        uint32_t x = bx * 4 + px, y = by * 4 + py;
                        if (x < w && y < h) out[size_t(y) * w + x] = texels[py * 4 + px];
                    }
            }
        }
        return true;
    }

    // Minimal PNG writer using zlib (for F12 screenshots and SavePngFile).
    void WritePng(const char* path, const uint32_t* bgra, unsigned w, unsigned h, unsigned pitchPixels)
    {
#ifdef PEGGLE2_HAVE_ZLIB
        if (!bgra || !w || !h) return;
        std::vector<uint8_t> raw(size_t(h) * (1 + size_t(w) * 3));
        for (unsigned y = 0; y < h; ++y)
        {
            uint8_t* row = raw.data() + size_t(y) * (1 + size_t(w) * 3);
            row[0] = 0;
            const uint32_t* src = bgra + size_t(y) * pitchPixels;
            for (unsigned x = 0; x < w; ++x)
            {
                uint32_t p = src[x];
                row[1 + x * 3 + 0] = uint8_t((p >> 16) & 0xFF);
                row[1 + x * 3 + 1] = uint8_t((p >> 8) & 0xFF);
                row[1 + x * 3 + 2] = uint8_t(p & 0xFF);
            }
        }
        uLongf zlen = compressBound(uLong(raw.size()));
        std::vector<uint8_t> zbuf(zlen);
        if (compress2(zbuf.data(), &zlen, raw.data(), uLong(raw.size()), 1) != Z_OK) return;
        zbuf.resize(zlen);

        FILE* f = fopen(path, "wb");
        if (!f) return;
        static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
        fwrite(sig, 1, 8, f);
        auto writeChunk = [&](const char type[4], const uint8_t* data, uint32_t len) {
            uint8_t hdr[8] = {
                uint8_t(len >> 24), uint8_t(len >> 16), uint8_t(len >> 8), uint8_t(len),
                uint8_t(type[0]), uint8_t(type[1]), uint8_t(type[2]), uint8_t(type[3])
            };
            fwrite(hdr, 1, 8, f);
            if (len) fwrite(data, 1, len, f);
            uLong crc = crc32(0L, Z_NULL, 0);
            crc = crc32(crc, hdr + 4, 4);
            if (len) crc = crc32(crc, data, len);
            uint8_t cb[4] = { uint8_t(crc >> 24), uint8_t(crc >> 16), uint8_t(crc >> 8), uint8_t(crc) };
            fwrite(cb, 1, 4, f);
        };
        uint8_t ihdr[13] = {
            uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w),
            uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h),
            8, 2, 0, 0, 0
        };
        writeChunk("IHDR", ihdr, 13);
        writeChunk("IDAT", zbuf.data(), uint32_t(zbuf.size()));
        writeChunk("IEND", nullptr, 0);
        fclose(f);
#else
        (void)path; (void)bgra; (void)w; (void)h; (void)pitchPixels;
#endif
    }
}

bool DecodeGuestTexture(const GuestTextureInfo& t, std::vector<uint32_t>& out, const uint8_t* snapshot, size_t snapshotSize)
{
    return DecodeTexture(t, out, snapshot, snapshotSize);
}

bool GuestDxtUploadable(const GuestTextureInfo& t, uint32_t& bpb)
{
    switch (t.format)
    {
    case 18: case 52: bpb = 8; break;
    case 19: case 20: case 53: case 54: bpb = 16; break;
    default: return false;
    }
    return (t.width % 4) == 0 && (t.height % 4) == 0 && t.endian <= 1;
}

bool CopyGuestDxtBlocks(const GuestTextureInfo& t, uint8_t* dst, uint32_t dstPitch, const uint8_t* snapshot, size_t snapshotSize)
{
    uint32_t bpb;
    if (!GuestDxtUploadable(t, bpb)) return false;
    uint32_t bw = t.width / 4, bh = t.height / 4;
    uint32_t pitchBlocks = std::max<uint32_t>((t.pitch ? t.pitch : t.width) / 4, bw);
    if (t.tiled) pitchBlocks = (pitchBlocks + 31) & ~31u;
    uint64_t footprint = t.tiled ? uint64_t(pitchBlocks) * ((bh + 31) & ~31u) * bpb : (uint64_t(bh - 1) * pitchBlocks + bw) * bpb;
    const uint8_t* base = nullptr;
    if (snapshot) base = footprint <= snapshotSize ? snapshot : nullptr;
    else if (uint64_t(t.address) + footprint <= 0xC0000000ull) base = (const uint8_t*)GuestPtr(t.address);
    if (!base) return false;
    auto swap16x64 = [](uint64_t v) -> uint64_t {
        return ((v & 0x00FF00FF00FF00FFull) << 8) | ((v >> 8) & 0x00FF00FF00FF00FFull);
    };
    const size_t rowBytes = size_t(bw) * bpb;
    if (!t.tiled)
    {
        for (uint32_t by = 0; by < bh; by++)
        {
            const uint8_t* src = base + size_t(by) * pitchBlocks * bpb;
            uint8_t* row = dst + size_t(by) * dstPitch;
            if (t.endian == 0) memcpy(row, src, rowBytes);
            else
            {
                size_t i = 0;
                for (; i + 8 <= rowBytes; i += 8)
                {
                    uint64_t v; memcpy(&v, src + i, 8);
                    v = swap16x64(v);
                    memcpy(row + i, &v, 8);
                }
                for (; i + 2 <= rowBytes; i += 2) { row[i] = src[i + 1]; row[i + 1] = src[i]; }
            }
        }
    }
    else if (t.endian == 0)
    {
        for (uint32_t by = 0; by < bh; by++)
        {
            uint8_t* row = dst + size_t(by) * dstPitch;
            for (uint32_t bx = 0; bx < bw; bx++)
                memcpy(row + size_t(bx) * bpb, base + size_t(TiledOffset(bx, by, pitchBlocks, bpb)) * bpb, bpb);
        }
    }
    else if (bpb == 16)
    {
        for (uint32_t by = 0; by < bh; by++)
        {
            uint8_t* row = dst + size_t(by) * dstPitch;
            for (uint32_t bx = 0; bx < bw; bx++)
            {
                const uint8_t* src = base + size_t(TiledOffset(bx, by, pitchBlocks, 16)) * 16;
                uint64_t v0, v1; memcpy(&v0, src, 8); memcpy(&v1, src + 8, 8);
                v0 = swap16x64(v0); v1 = swap16x64(v1);
                uint8_t* out = row + size_t(bx) * 16;
                memcpy(out, &v0, 8); memcpy(out + 8, &v1, 8);
            }
        }
    }
    else
    {
        for (uint32_t by = 0; by < bh; by++)
        {
            uint8_t* row = dst + size_t(by) * dstPitch;
            for (uint32_t bx = 0; bx < bw; bx++)
            {
                const uint8_t* src = base + size_t(TiledOffset(bx, by, pitchBlocks, 8)) * 8;
                uint64_t v; memcpy(&v, src, 8);
                v = swap16x64(v);
                memcpy(row + size_t(bx) * 8, &v, 8);
            }
        }
    }
    return true;
}

bool GuestR8Uploadable(const GuestTextureInfo& t) { return t.format == 2 && !t.tiled && t.endian == 0; }

bool CopyGuestR8(const GuestTextureInfo& t, uint8_t* dst, uint32_t dstPitch, const uint8_t* snapshot, size_t snapshotSize)
{
    if (!GuestR8Uploadable(t)) return false;
    uint32_t pitch = std::max<uint32_t>(t.pitch ? t.pitch : t.width, t.width);
    uint64_t footprint = uint64_t(t.height - 1) * pitch + t.width;
    const uint8_t* base = nullptr;
    if (snapshot) base = footprint <= snapshotSize ? snapshot : nullptr;
    else if (uint64_t(t.address) + footprint <= 0xC0000000ull) base = (const uint8_t*)GuestPtr(t.address);
    if (!base) return false;
    for (uint32_t y = 0; y < t.height; y++) memcpy(dst + size_t(y) * dstPitch, base + size_t(y) * pitch, t.width);
    return true;
}

bool GuestTextureFootprint(const GuestTextureInfo& t, uint32_t& bytes)
{
    uint32_t bpb, blockDim;
    if (!FormatBlocks(t.format, bpb, blockDim)) return false;
    uint32_t bw = (t.width + blockDim - 1) / blockDim, bh = (t.height + blockDim - 1) / blockDim;
    uint32_t pitchBlocks = std::max<uint32_t>((t.pitch ? t.pitch : t.width) / blockDim, bw);
    if (t.tiled) { pitchBlocks = (pitchBlocks + 31) & ~31u; bh = (bh + 31) & ~31u; }
    uint64_t b = uint64_t(pitchBlocks) * bh * bpb;
    if (b > (64u << 20)) return false;
    bytes = uint32_t(b);
    return true;
}

void SavePngFile(const char* path, const uint32_t* bgra, unsigned w, unsigned h, unsigned pitchPixels)
{
    WritePng(path, bgra, w, h, pitchPixels);
}

// ---- SDL2 + Vulkan host window & presentation -----------------------------------------------
namespace
{
    constexpr uint32_t kMaxFrames = 2;

    std::mutex g_mainLock;
    std::condition_variable g_mainCv;
    bool g_renderRequested = false;
    bool g_quitRequested = false;
    int g_exitCode = 0;

    SDL_Window* g_win = nullptr;
    VkInstance g_inst = VK_NULL_HANDLE;
    VkSurfaceKHR g_surface = VK_NULL_HANDLE;
    VkPhysicalDevice g_phys = VK_NULL_HANDLE;
    VkDevice g_dev = VK_NULL_HANDLE;
    uint32_t g_queueFamily = 0;
    VkQueue g_queue = VK_NULL_HANDLE;
    VkSwapchainKHR g_swap = VK_NULL_HANDLE;
    VkFormat g_swapFormat = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D g_swapExtent{ 1280, 720 };
    std::vector<VkImage> g_swapImages;
    std::vector<VkImageView> g_swapViews;
    std::vector<VkFramebuffer> g_swapFbs;
    VkRenderPass g_swapPass = VK_NULL_HANDLE;
    VkCommandPool g_cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer g_cmds[kMaxFrames]{};
    VkSemaphore g_imgAvail[kMaxFrames]{};
    std::vector<VkSemaphore> g_renderDone;
    std::vector<VkFence> g_imageInFlight;
    VkFence g_inFlight[kMaxFrames]{};
    uint32_t g_frameSlot = 0;
    uint32_t g_swapMinImages = 2;
    bool g_sdlInited = false;
    std::atomic<bool> g_bootShiftHeld{ false };

    bool g_fullscreen = false;
    bool g_vsync = true;
    VkPresentModeKHR g_presentMode = VK_PRESENT_MODE_FIFO_KHR;
    bool g_resizePending = false;
    bool g_swapCanTransferSrc = false;
    bool g_windowFocused = true;
    bool g_cursorGrabbed = false;
    bool g_cursorHidden = false;
    uint64_t g_lastMouseMove = 0;
    std::atomic<bool> g_drawReady{ false };
    std::atomic<bool> g_showFps{ false };
    std::atomic<bool> g_showPerf{ false };
    std::atomic<bool> g_screenshotRequested{ false };
    const char* g_captureTitle = getenv("PEGGLE2_CAPTURE_TITLE");
    auto g_captureStart = std::chrono::steady_clock::now();
    uint64_t g_presentFrameCount = 0;

    std::vector<uint64_t> ScreenshotFrames()
    {
        std::vector<uint64_t> v;
        if (const char* e = getenv("PEGGLE2_SCREENSHOT_FRAME"))
            for (const char* p = e; *p;)
            {
                char* end = nullptr;
                uint64_t n = strtoull(p, &end, 10);
                if (end == p) break;
                v.push_back(n);
                p = *end ? end + 1 : end;
            }
        return v;
    }
    std::vector<uint64_t> g_screenshotFrames = ScreenshotFrames();

    uint32_t FindHostMemType(uint32_t typeBits, VkMemoryPropertyFlags props)
    {
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
            if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
                return i;
        return UINT32_MAX;
    }

    void SaveVulkanScreenshot(const uint32_t* pixels, uint32_t w, uint32_t h)
    {
        if (!pixels || !w || !h) return;
        std::vector<uint32_t> bgra;
        const uint32_t* src = pixels;
        if (g_swapFormat == VK_FORMAT_R8G8B8A8_UNORM || g_swapFormat == VK_FORMAT_R8G8B8A8_SRGB)
        {
            bgra.resize(size_t(w) * h);
            for (size_t i = 0; i < bgra.size(); ++i)
            {
                uint32_t p = pixels[i];
                bgra[i] = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
            }
            src = bgra.data();
        }
        std::filesystem::path outPath;
        if (g_captureTitle && *g_captureTitle)
        {
            outPath = g_captureTitle;
        }
        else
        {
            auto dir = PortDir() / "screenshots";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            auto now = std::chrono::system_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
            if (ms < 0) ms += 1000;
            std::time_t tt = std::chrono::system_clock::to_time_t(now);
            std::tm tm{};
            localtime_r(&tt, &tm);
            char name[128];
            snprintf(name, sizeof(name), "peggle2_%04d%02d%02d-%02d%02d%02d-%03d.png",
                     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                     tm.tm_hour, tm.tm_min, tm.tm_sec, int(ms));
            outPath = dir / name;
        }
        WritePng(outPath.string().c_str(), src, w, h, w);
        Log("[render-vk] screenshot saved to %s", outPath.string().c_str());
        if (g_captureTitle && *g_captureTitle)
        {
            Log("[render-vk] title art captured: exiting");
            LogFlush();
            _exit(0);
        }
    }

    std::mutex g_presentLock;
    std::condition_variable g_presentCv;
    uint64_t g_requested = 0, g_presented = 0;

    struct Submitted { uint64_t serial; uint32_t front; DrawList draws; };
    std::mutex g_drawsLock;
    DrawList g_latestDraws;
    uint32_t g_latestFront = 0;
    uint64_t g_latestSerial = 0, g_drawSerial = 0, g_shownSerial = 0;
    std::deque<Submitted> g_recent;
    bool g_flipPacing = false;
    uint64_t g_pendingFlips = 0;
    bool g_presentOnSubmit = false;

    // Overlay HUD metrics
    float g_hudTimes[120]{};
    int g_hudOffset = 0;
    float g_hudFps = 0, g_hudWorst = 0, g_hudRender = 0;
    uint64_t g_hudSecFrames = 0;
    double g_hudSecWorst = 0, g_hudSecRender = 0;
    auto g_hudSecStart = std::chrono::steady_clock::now();

    int SdlKeyToVk(SDL_Keycode sym)
    {
        if (sym >= SDLK_a && sym <= SDLK_z) return 'A' + (sym - SDLK_a);
        if (sym >= SDLK_0 && sym <= SDLK_9) return '0' + (sym - SDLK_0);
        if (sym >= SDLK_F1 && sym <= SDLK_F12) return VK_F1 + (sym - SDLK_F1);
        if (sym >= SDLK_KP_1 && sym <= SDLK_KP_9) return VK_NUMPAD1 + (sym - SDLK_KP_1);
        switch (sym)
        {
        case SDLK_KP_0: return VK_NUMPAD0;
        case SDLK_KP_MULTIPLY: return VK_MULTIPLY;
        case SDLK_KP_PLUS: return VK_ADD;
        case SDLK_KP_MINUS: return VK_SUBTRACT;
        case SDLK_KP_PERIOD: return VK_DECIMAL;
        case SDLK_KP_DIVIDE: return VK_DIVIDE;
        case SDLK_RETURN: case SDLK_KP_ENTER: return VK_RETURN;
        case SDLK_ESCAPE: return VK_ESCAPE;
        case SDLK_BACKSPACE: return VK_BACK;
        case SDLK_TAB: return VK_TAB;
        case SDLK_SPACE: return VK_SPACE;
        case SDLK_LEFT: return VK_LEFT;
        case SDLK_RIGHT: return VK_RIGHT;
        case SDLK_UP: return VK_UP;
        case SDLK_DOWN: return VK_DOWN;
        case SDLK_LSHIFT: case SDLK_RSHIFT: return VK_SHIFT;
        case SDLK_LCTRL: case SDLK_RCTRL: return VK_CONTROL;
        case SDLK_LALT: case SDLK_RALT: return VK_MENU;
        case SDLK_INSERT: return VK_INSERT;
        case SDLK_DELETE: return VK_DELETE;
        case SDLK_HOME: return VK_HOME;
        case SDLK_END: return VK_END;
        case SDLK_PAGEUP: return VK_PRIOR;
        case SDLK_PAGEDOWN: return VK_NEXT;
        case SDLK_PRINTSCREEN: return VK_SNAPSHOT;
        case SDLK_PAUSE: return VK_PAUSE;
        case SDLK_MINUS: return VK_OEM_MINUS;
        case SDLK_EQUALS: return VK_OEM_PLUS;
        case SDLK_LEFTBRACKET: return VK_OEM_4;
        case SDLK_RIGHTBRACKET: return VK_OEM_6;
        case SDLK_SEMICOLON: return VK_OEM_1;
        case SDLK_QUOTE: return VK_OEM_7;
        case SDLK_COMMA: return VK_OEM_COMMA;
        case SDLK_PERIOD: return VK_OEM_PERIOD;
        case SDLK_SLASH: return VK_OEM_2;
        case SDLK_BACKSLASH: return VK_OEM_5;
        case SDLK_BACKQUOTE: return VK_OEM_3;
        default: return 0;
        }
    }

    void ComputeGameArea(uint32_t rtW, uint32_t rtH, float out[4])
    {
        if (GetSettings().stretch || rtW == 0 || rtH == 0)
        {
            out[0] = 0; out[1] = 0; out[2] = float(rtW); out[3] = float(rtH);
            return;
        }
        float sx = float(rtW) / 1280.0f, sy = float(rtH) / 720.0f;
        float s = std::min(sx, sy);
        out[2] = 1280.0f * s;
        out[3] = 720.0f * s;
        out[0] = (float(rtW) - out[2]) * 0.5f;
        out[1] = (float(rtH) - out[3]) * 0.5f;
    }

    void ToggleFullscreen()
    {
        g_fullscreen = !g_fullscreen;
        SDL_SetWindowFullscreen(g_win, g_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        GetSettings().fullscreen = g_fullscreen;
        g_resizePending = true;
    }

    void DestroySwapchain()
    {
        for (auto s : g_renderDone) vkDestroySemaphore(g_dev, s, nullptr);
        g_renderDone.clear();
        g_imageInFlight.clear();
        for (auto fb : g_swapFbs) vkDestroyFramebuffer(g_dev, fb, nullptr);
        g_swapFbs.clear();
        for (auto v : g_swapViews) vkDestroyImageView(g_dev, v, nullptr);
        g_swapViews.clear();
        g_swapImages.clear();
        if (g_swap) { vkDestroySwapchainKHR(g_dev, g_swap, nullptr); g_swap = VK_NULL_HANDLE; }
    }

    bool CreateSwapchain()
    {
        VkSurfaceCapabilitiesKHR caps{};
        VkResult capRes = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, g_surface, &caps);
        if (capRes != VK_SUCCESS) { Log("[vk] SurfaceCapabilities failed (%d)", int(capRes)); return false; }

        int dw = 0, dh = 0;
        SDL_Vulkan_GetDrawableSize(g_win, &dw, &dh);
        if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width > 0 && caps.currentExtent.height > 0)
        {
            g_swapExtent = caps.currentExtent;
        }
        else
        {
            if (dw <= 0 || dh <= 0 || caps.maxImageExtent.width == 0 || caps.maxImageExtent.height == 0)
                return false;   // minimized or not yet configured; retry next tick
            g_swapExtent.width = std::clamp<uint32_t>(uint32_t(dw), caps.minImageExtent.width, caps.maxImageExtent.width);
            g_swapExtent.height = std::clamp<uint32_t>(uint32_t(dh), caps.minImageExtent.height, caps.maxImageExtent.height);
        }
        if (g_swapExtent.width == 0 || g_swapExtent.height == 0) return false;

        uint32_t fmtCount = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &fmtCount, nullptr);
        std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
        vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &fmtCount, fmts.data());
        VkSurfaceFormatKHR chosen = fmts.empty() ? VkSurfaceFormatKHR{ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } : fmts[0];
        bool pickedUnorm = false;
        for (const auto& f : fmts)
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { chosen = f; pickedUnorm = true; break; }
        if (!pickedUnorm)
            for (const auto& f : fmts)
                if (f.format == VK_FORMAT_R8G8B8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { chosen = f; break; }
        g_swapFormat = chosen.format;

        uint32_t pmCount = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &pmCount, nullptr);
        std::vector<VkPresentModeKHR> modes(pmCount);
        vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &pmCount, modes.data());
        auto hasMode = [&](VkPresentModeKHR want) {
            for (auto m : modes) if (m == want) return true;
            return false;
        };
        // Prefer MAILBOX for tear-free VSync without 60->30 FPS clock-beat stalls against
        // vblankThread (gameplay is already paced to 60 Hz; start screen is paced below).
        VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
        if (g_vsync)
        {
            if (hasMode(VK_PRESENT_MODE_MAILBOX_KHR)) presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
            else if (hasMode(VK_PRESENT_MODE_FIFO_RELAXED_KHR)) presentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
        }
        else
        {
            if (hasMode(VK_PRESENT_MODE_IMMEDIATE_KHR)) presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
            else if (hasMode(VK_PRESENT_MODE_MAILBOX_KHR)) presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        }
        g_presentMode = presentMode;

        // Request triple buffering (matching Windows D3D12 kBuffers=3) so Wayland/X11 compositors
        // never stall vkAcquireNextImageKHR on a single late refresh.
        uint32_t imgCount = std::max<uint32_t>(3u, caps.minImageCount);
        if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) imgCount = caps.maxImageCount;
        g_swapMinImages = imgCount;

        VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        g_swapCanTransferSrc = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
        if (g_swapCanTransferSrc)
            usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

        VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        const VkCompositeAlphaFlagBitsKHR alphaPref[] = {
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        };
        for (auto a : alphaPref) if (caps.supportedCompositeAlpha & a) { alpha = a; break; }

        VkSwapchainCreateInfoKHR sci{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
        sci.surface = g_surface;
        sci.minImageCount = imgCount;
        sci.imageFormat = chosen.format;
        sci.imageColorSpace = chosen.colorSpace;
        sci.imageExtent = g_swapExtent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = usage;
        sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sci.preTransform = caps.currentTransform;
        sci.compositeAlpha = alpha;
        sci.presentMode = presentMode;
        sci.clipped = VK_TRUE;
        VkResult scRes = vkCreateSwapchainKHR(g_dev, &sci, nullptr, &g_swap);
        if (scRes != VK_SUCCESS)
        {
            Log("[vk] vkCreateSwapchainKHR failed (%d) extent %ux%u fmt %d usage 0x%X alpha 0x%X",
                int(scRes), g_swapExtent.width, g_swapExtent.height, int(chosen.format), unsigned(usage), unsigned(alpha));
            return false;
        }

        uint32_t actual = 0;
        vkGetSwapchainImagesKHR(g_dev, g_swap, &actual, nullptr);
        g_swapImages.resize(actual);
        vkGetSwapchainImagesKHR(g_dev, g_swap, &actual, g_swapImages.data());

        if (!g_swapPass)
        {
            VkAttachmentDescription att{};
            att.format = g_swapFormat;
            att.samples = VK_SAMPLE_COUNT_1_BIT;
            att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
            VkSubpassDescription sub{};
            sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
            VkSubpassDependency deps[2]{};
            deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
            deps[0].dstSubpass = 0;
            deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            deps[0].srcAccessMask = 0;
            deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            deps[1].srcSubpass = 0;
            deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
            deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            deps[1].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            deps[1].dstAccessMask = 0;
            VkRenderPassCreateInfo rpci{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
            rpci.attachmentCount = 1; rpci.pAttachments = &att;
            rpci.subpassCount = 1; rpci.pSubpasses = &sub;
            rpci.dependencyCount = 2; rpci.pDependencies = deps;
            if (vkCreateRenderPass(g_dev, &rpci, nullptr, &g_swapPass) != VK_SUCCESS) return false;
        }

        g_swapViews.resize(actual);
        g_swapFbs.resize(actual);
        g_renderDone.resize(actual, VK_NULL_HANDLE);
        g_imageInFlight.assign(actual, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo semCi{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        for (uint32_t i = 0; i < actual; ++i)
        {
            VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            vci.image = g_swapImages[i];
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = g_swapFormat;
            vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            if (vkCreateImageView(g_dev, &vci, nullptr, &g_swapViews[i]) != VK_SUCCESS) return false;
            VkFramebufferCreateInfo fci{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
            fci.renderPass = g_swapPass;
            fci.attachmentCount = 1; fci.pAttachments = &g_swapViews[i];
            fci.width = g_swapExtent.width; fci.height = g_swapExtent.height; fci.layers = 1;
            if (vkCreateFramebuffer(g_dev, &fci, nullptr, &g_swapFbs[i]) != VK_SUCCESS) return false;
            if (vkCreateSemaphore(g_dev, &semCi, nullptr, &g_renderDone[i]) != VK_SUCCESS) return false;
        }
        OverlaySetSwapchainImageCountVk(imgCount);
        const char* pmName = presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX"
                           : presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "FIFO_RELAXED"
                           : presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE" : "FIFO";
        Log("[vk] swapchain %ux%u, %u images, mode %s", g_swapExtent.width, g_swapExtent.height, actual, pmName);
        return true;
    }

    bool InitVulkan()
    {
        unsigned extCount = 0;
        if (!SDL_Vulkan_GetInstanceExtensions(g_win, &extCount, nullptr))
        {
            Log("[vk] SDL_Vulkan_GetInstanceExtensions failed: %s", SDL_GetError());
            return false;
        }
        std::vector<const char*> exts(extCount);
        SDL_Vulkan_GetInstanceExtensions(g_win, &extCount, exts.data());

        // Enumerate available instance extensions to enable portability enumeration on macOS (MoltenVK).
        uint32_t availCount = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &availCount, nullptr);
        std::vector<VkExtensionProperties> availExts(availCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &availCount, availExts.data());
        auto hasInstExt = [&](const char* name) {
            for (const auto& e : availExts) if (strcmp(e.extensionName, name) == 0) return true;
            return false;
        };
        VkInstanceCreateFlags instFlags = 0;
#ifdef VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME
        if (hasInstExt(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
        {
            exts.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
            instFlags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
#endif
#ifdef VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME
        if (hasInstExt(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME))
            exts.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
#endif

        VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.pApplicationName = "Peggle 2 Recompiled";
        app.apiVersion = VK_API_VERSION_1_1;

        VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        ici.flags = instFlags;
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = uint32_t(exts.size());
        ici.ppEnabledExtensionNames = exts.data();
        if (vkCreateInstance(&ici, nullptr, &g_inst) != VK_SUCCESS)
        {
            Log("[vk] vkCreateInstance failed");
            return false;
        }
        if (!SDL_Vulkan_CreateSurface(g_win, g_inst, &g_surface))
        {
            Log("[vk] SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
            return false;
        }

        uint32_t devCount = 0;
        vkEnumeratePhysicalDevices(g_inst, &devCount, nullptr);
        if (!devCount) { Log("[vk] no Vulkan physical devices found"); return false; }
        std::vector<VkPhysicalDevice> devs(devCount);
        vkEnumeratePhysicalDevices(g_inst, &devCount, devs.data());

        int bestScore = -1;
        for (auto d : devs)
        {
            uint32_t qfCount = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qfCount, nullptr);
            std::vector<VkQueueFamilyProperties> qfs(qfCount);
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qfCount, qfs.data());
            uint32_t chosenQf = UINT32_MAX;
            for (uint32_t i = 0; i < qfCount; ++i)
            {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(d, i, g_surface, &present);
                if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) { chosenQf = i; break; }
            }
            if (chosenQf == UINT32_MAX) continue;
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties(d, &p);
            int score = 1;
            if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score = 100;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score = 80;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) score = 40;
            if (score > bestScore) { bestScore = score; g_phys = d; g_queueFamily = chosenQf; }
        }
        if (!g_phys) { Log("[vk] no suitable graphics+present Vulkan device"); return false; }

        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(g_phys, &props);
        Log("[vk] device: %s (API %u.%u.%u, driver 0x%X, video: %s)", props.deviceName,
            VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion),
            props.driverVersion, SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "unknown");

        VkPhysicalDeviceFeatures availFeats{}, enableFeats{};
        vkGetPhysicalDeviceFeatures(g_phys, &availFeats);
        if (availFeats.textureCompressionBC) enableFeats.textureCompressionBC = VK_TRUE;
        if (availFeats.samplerAnisotropy) enableFeats.samplerAnisotropy = VK_TRUE;
        if (availFeats.shaderInt64) enableFeats.shaderInt64 = VK_TRUE;
        if (availFeats.shaderInt16) enableFeats.shaderInt16 = VK_TRUE;
        if (availFeats.independentBlend) enableFeats.independentBlend = VK_TRUE;

        uint32_t dexCount = 0;
        vkEnumerateDeviceExtensionProperties(g_phys, nullptr, &dexCount, nullptr);
        std::vector<VkExtensionProperties> dex(dexCount);
        vkEnumerateDeviceExtensionProperties(g_phys, nullptr, &dexCount, dex.data());
        std::vector<const char*> devExts = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        for (const auto& e : dex)
            if (strcmp(e.extensionName, "VK_KHR_portability_subset") == 0)
                devExts.push_back("VK_KHR_portability_subset");

        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
        qci.queueFamilyIndex = g_queueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;

        VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = uint32_t(devExts.size()); dci.ppEnabledExtensionNames = devExts.data();
        dci.pEnabledFeatures = &enableFeats;
        if (vkCreateDevice(g_phys, &dci, nullptr, &g_dev) != VK_SUCCESS)
        {
            Log("[vk] vkCreateDevice failed");
            return false;
        }
        vkGetDeviceQueue(g_dev, g_queueFamily, 0, &g_queue);

        if (!CreateSwapchain()) { Log("[vk] CreateSwapchain failed"); return false; }

        VkCommandPoolCreateInfo cpci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = g_queueFamily;
        if (vkCreateCommandPool(g_dev, &cpci, nullptr, &g_cmdPool) != VK_SUCCESS) return false;

        VkCommandBufferAllocateInfo cbai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        cbai.commandPool = g_cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = kMaxFrames;
        if (vkAllocateCommandBuffers(g_dev, &cbai, g_cmds) != VK_SUCCESS) return false;

        VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (uint32_t i = 0; i < kMaxFrames; ++i)
        {
            if (vkCreateSemaphore(g_dev, &sci, nullptr, &g_imgAvail[i]) != VK_SUCCESS ||
                vkCreateFence(g_dev, &fci, nullptr, &g_inFlight[i]) != VK_SUCCESS)
                return false;
        }
        return true;
    }

    void ShutdownVulkan()
    {
        if (g_dev)
        {
            vkDeviceWaitIdle(g_dev);
            OverlayShutdownVk();
            DrawShutdownVk();
            for (uint32_t i = 0; i < kMaxFrames; ++i)
            {
                if (g_inFlight[i]) vkDestroyFence(g_dev, g_inFlight[i], nullptr);
                if (g_imgAvail[i]) vkDestroySemaphore(g_dev, g_imgAvail[i], nullptr);
            }
            if (g_cmdPool) vkDestroyCommandPool(g_dev, g_cmdPool, nullptr);
            DestroySwapchain();
            if (g_swapPass) vkDestroyRenderPass(g_dev, g_swapPass, nullptr);
            vkDestroyDevice(g_dev, nullptr);
            g_dev = VK_NULL_HANDLE;
        }
        if (g_surface) { vkDestroySurfaceKHR(g_inst, g_surface, nullptr); g_surface = VK_NULL_HANDLE; }
        if (g_inst) { vkDestroyInstance(g_inst, nullptr); g_inst = VK_NULL_HANDLE; }
    }

    void PresentOneFrame()
    {
        if (g_resizePending || !g_swap)
        {
            vkDeviceWaitIdle(g_dev);
            DestroySwapchain();
            if (!CreateSwapchain()) return;
            g_resizePending = false;
        }

        vkWaitForFences(g_dev, 1, &g_inFlight[g_frameSlot], VK_TRUE, UINT64_MAX);
        uint32_t imgIdx = 0;
        VkResult acq = vkAcquireNextImageKHR(g_dev, g_swap, 100000000ull, g_imgAvail[g_frameSlot], VK_NULL_HANDLE, &imgIdx);
        if (acq == VK_TIMEOUT || acq == VK_NOT_READY) return;
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) { g_resizePending = true; return; }
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) return;
        if (imgIdx < g_imageInFlight.size() && g_imageInFlight[imgIdx] != VK_NULL_HANDLE)
            vkWaitForFences(g_dev, 1, &g_imageInFlight[imgIdx], VK_TRUE, UINT64_MAX);
        if (imgIdx < g_imageInFlight.size())
            g_imageInFlight[imgIdx] = g_inFlight[g_frameSlot];

        // Prepare ImGui overlay BEFORE vkCmdBeginRenderPass (font rebuilds and icon uploads
        // submit to g_queue / wait idle, which must never happen inside an active render pass).
        HudInfo hud{};
        hud.fps = g_showFps.load(std::memory_order_relaxed);
        hud.perf = g_showPerf.load(std::memory_order_relaxed);
        hud.fpsValue = g_hudFps;
        hud.worstMs = g_hudWorst;
        hud.renderMs = g_hudRender;
        hud.times = g_hudTimes;
        hud.count = 120;
        hud.offset = g_hudOffset;
        AchievementsFrame();
        int logW = int(g_swapExtent.width), logH = int(g_swapExtent.height);
        SDL_GetWindowSize(g_win, &logW, &logH);
        bool drawOverlay = OverlayWantsFrame(hud) &&
                           OverlayPrepareVk(uint32_t(std::max(1, logW)), uint32_t(std::max(1, logH)), hud);

        vkResetFences(g_dev, 1, &g_inFlight[g_frameSlot]);
        VkCommandBuffer cmd = g_cmds[g_frameSlot];
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);

        float area[4];
        ComputeGameArea(g_swapExtent.width, g_swapExtent.height, area);

        DrawList draws;
        uint32_t frontBuf = 0;
        uint64_t serial = 0;
        {
            std::lock_guard<std::mutex> g(g_drawsLock);
            draws = g_latestDraws;
            frontBuf = g_latestFront;
            serial = g_latestSerial;
        }

        bool hideGame = OverlayBootMenu() || IntroSkipHidingScreen();
        bool drawGame = !hideGame && g_drawReady.load(std::memory_order_acquire) && !draws.empty();
        if (drawGame)
        {
            OverlayClearStartingGame();
            DrawRecordOffscreenVk(cmd, area, draws, frontBuf, g_frameSlot);
            g_shownSerial = serial;
        }
        if (drawOverlay)
            OverlayUploadVk(cmd, g_frameSlot);

        VkRenderPassBeginInfo rpbi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rpbi.renderPass = g_swapPass;
        rpbi.framebuffer = g_swapFbs[imgIdx];
        rpbi.renderArea = { { 0, 0 }, g_swapExtent };
        VkClearValue clear{};
        clear.color.float32[3] = 1.0f;
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        if (drawGame)
            DrawBlitVk(cmd, g_swapExtent.width, g_swapExtent.height, area, frontBuf, g_frameSlot);

        if (drawOverlay)
            OverlayRecordVk(cmd, g_frameSlot);

        vkCmdEndRenderPass(cmd);

        ++g_presentFrameCount;
        bool shot = g_screenshotRequested.exchange(false);
        if (g_captureTitle && *g_captureTitle)
        {
            uint64_t title = TitleScreenSince();
            if ((title && peggle2::plat::TickMs() - title >= 3000) ||
                std::chrono::steady_clock::now() - g_captureStart >= std::chrono::seconds(60))
                shot = true;
        }
        if (auto it = std::find(g_screenshotFrames.begin(), g_screenshotFrames.end(), g_presentFrameCount);
            it != g_screenshotFrames.end())
        {
            g_screenshotFrames.erase(it);
            shot = true;
        }

        VkBuffer shotBuf = VK_NULL_HANDLE;
        VkDeviceMemory shotMem = VK_NULL_HANDLE;
        uint32_t shotW = g_swapExtent.width, shotH = g_swapExtent.height;
        if (shot && g_swapCanTransferSrc && shotW > 0 && shotH > 0)
        {
            VkDeviceSize shotBytes = VkDeviceSize(shotW) * shotH * 4;
            VkBufferCreateInfo sbci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
            sbci.size = shotBytes;
            sbci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            sbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            if (vkCreateBuffer(g_dev, &sbci, nullptr, &shotBuf) == VK_SUCCESS)
            {
                VkMemoryRequirements req{};
                vkGetBufferMemoryRequirements(g_dev, shotBuf, &req);
                uint32_t mt = FindHostMemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                if (mt == UINT32_MAX) mt = FindHostMemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
                VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
                mai.allocationSize = req.size;
                mai.memoryTypeIndex = mt;
                if (mt != UINT32_MAX && vkAllocateMemory(g_dev, &mai, nullptr, &shotMem) == VK_SUCCESS)
                {
                    vkBindBufferMemory(g_dev, shotBuf, shotMem, 0);
                    VkImageMemoryBarrier toSrc{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                    toSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                    toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    toSrc.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                    toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    toSrc.image = g_swapImages[imgIdx];
                    toSrc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0, 0, nullptr, 0, nullptr, 1, &toSrc);

                    VkBufferImageCopy region{};
                    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                    region.imageExtent = { shotW, shotH, 1 };
                    vkCmdCopyImageToBuffer(cmd, g_swapImages[imgIdx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shotBuf, 1, &region);

                    VkImageMemoryBarrier toPres{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                    toPres.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    toPres.dstAccessMask = 0;
                    toPres.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    toPres.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                    toPres.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    toPres.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    toPres.image = g_swapImages[imgIdx];
                    toPres.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                         0, 0, nullptr, 0, nullptr, 1, &toPres);
                }
                else
                {
                    vkDestroyBuffer(g_dev, shotBuf, nullptr);
                    shotBuf = VK_NULL_HANDLE;
                }
            }
        }
        else if (shot && !g_swapCanTransferSrc)
        {
            Log("[render-vk] screenshot unavailable: swapchain lacks VK_IMAGE_USAGE_TRANSFER_SRC_BIT");
        }

        vkEndCommandBuffer(cmd);

        VkSemaphore renderDone = g_renderDone[imgIdx];
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &g_imgAvail[g_frameSlot];
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &renderDone;
        vkQueueSubmit(g_queue, 1, &si, g_inFlight[g_frameSlot]);

        VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &renderDone;
        pi.swapchainCount = 1; pi.pSwapchains = &g_swap;
        pi.pImageIndices = &imgIdx;
        VkResult pres = vkQueuePresentKHR(g_queue, &pi);
        if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR || acq == VK_SUBOPTIMAL_KHR)
            g_resizePending = true;

        if (shotBuf)
        {
            vkWaitForFences(g_dev, 1, &g_inFlight[g_frameSlot], VK_TRUE, UINT64_MAX);
            void* mapped = nullptr;
            if (vkMapMemory(g_dev, shotMem, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS && mapped)
            {
                VkMappedMemoryRange rng{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
                rng.memory = shotMem;
                rng.offset = 0;
                rng.size = VK_WHOLE_SIZE;
                vkInvalidateMappedMemoryRanges(g_dev, 1, &rng);
                SaveVulkanScreenshot(static_cast<const uint32_t*>(mapped), shotW, shotH);
                vkUnmapMemory(g_dev, shotMem);
            }
            vkDestroyBuffer(g_dev, shotBuf, nullptr);
            vkFreeMemory(g_dev, shotMem, nullptr);
        }

        g_frameSlot = (g_frameSlot + 1) % kMaxFrames;
    }

    void UpdatePointer(bool motion = false)
    {
        if (!g_win) return;
        const Settings& s = GetSettings();
        bool overlay = OverlayOpen();
        bool boot = OverlayBootMenu() || OverlayStartingGame();
        bool idleHide = !boot && g_windowFocused && g_lastMouseMove > 0 &&
                        (peggle2::plat::TickMs() - g_lastMouseMove >= 2000);
        bool hideCursor = !overlay && (
            (s.hideCursorInGameplay && MouseCursorHiddenForGameplay()) ||
            (!boot && !s.mouseAim && g_fullscreen) ||
            idleHide);
        if (hideCursor != g_cursorHidden)
        {
            SDL_ShowCursor(hideCursor ? SDL_DISABLE : SDL_ENABLE);
            g_cursorHidden = hideCursor;
        }
        bool wantGrab = !overlay && s.confineCursor && g_windowFocused;
        if (wantGrab != g_cursorGrabbed)
        {
            SDL_SetWindowGrab(g_win, wantGrab ? SDL_TRUE : SDL_FALSE);
            g_cursorGrabbed = wantGrab;
        }
        if (overlay) return;
        int mx = 0, my = 0, ww = 1, wh = 1;
        SDL_GetMouseState(&mx, &my);
        SDL_GetWindowSize(g_win, &ww, &wh);
        float area[4];
        ComputeGameArea(uint32_t(std::max(1, ww)), uint32_t(std::max(1, wh)), area);
        if (area[2] > 0 && area[3] > 0)
        {
            float gx = (float(mx) - area[0]) * (1280.0f / area[2]);
            float gy = (float(my) - area[1]) * (720.0f / area[3]);
            MouseAimPointer(gx, gy, motion);
        }
    }
}

void ApplyHostWindowIcon()
{
    if (!g_win) return;
    std::error_code ec;
    std::filesystem::path logo = g_gameDir.empty() ? (PortDir() / "game" / "SmallLogo.png") : (g_gameDir / "SmallLogo.png");
    if (!std::filesystem::is_regular_file(logo, ec)) return;
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    if (!DecodePngFile(logo, rgba, w, h) || !w || !h) return;
    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
        rgba.data(), int(w), int(h), 32, int(w * 4), SDL_PIXELFORMAT_RGBA32);
    if (surf)
    {
        SDL_SetWindowIcon(g_win, surf);
        SDL_FreeSurface(surf);
    }
}

void RendererSubmitDraws(DrawList&& draws, uint32_t frontBuffer)
{
    {
        std::lock_guard<std::mutex> g(g_drawsLock);
        uint64_t serial = ++g_drawSerial;
        bool present = false;
        if (!g_flipPacing || g_presentOnSubmit) present = true;
        else if (g_pendingFlips) { present = true; g_pendingFlips--; }
        if (present)
        {
            g_latestDraws = std::move(draws);
            g_latestFront = frontBuffer;
            g_latestSerial = serial;
        }
        else
        {
            g_recent.push_back({ serial, frontBuffer, std::move(draws) });
            while (g_recent.size() > 3) g_recent.pop_front();
        }
        if (!present) return;
    }
    if (g_drawReady.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> lk(g_presentLock);
        g_requested++;
    }
    g_presentCv.notify_one();
}

void RendererGuestFlip()
{
    if (g_presentOnSubmit || !g_drawReady.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> g(g_drawsLock);
        if (!g_flipPacing) { g_flipPacing = true; g_recent.clear(); return; }
        if (g_recent.empty()) { if (g_pendingFlips < 2) g_pendingFlips++; return; }
        Submitted s = std::move(g_recent.front());
        g_recent.pop_front();
        g_latestDraws = std::move(s.draws);
        g_latestFront = s.front;
        g_latestSerial = s.serial;
    }
    {
        std::lock_guard<std::mutex> lk(g_presentLock);
        g_requested++;
    }
    g_presentCv.notify_one();
}

void StartRenderer()
{
    {
        std::lock_guard<std::mutex> lk(g_mainLock);
        g_renderRequested = true;
    }
    g_mainCv.notify_all();
}

bool RendererNeedsPreview() { return !g_drawReady.load(std::memory_order_acquire); }
void RendererWake() { g_presentCv.notify_one(); }

void RendererPresent(const GuestTextureInfo* preview)
{
    (void)preview;
    if (g_drawReady.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lk(g_presentLock);
        g_requested++;
    }
    g_presentCv.notify_one();
}

void StopRendererMainLoop(int exitCode)
{
    {
        std::lock_guard<std::mutex> lk(g_mainLock);
        g_quitRequested = true;
        g_exitCode = exitCode;
    }
    g_mainCv.notify_all();
    g_presentCv.notify_all();
}

bool InitHostSdl()
{
    if (g_sdlInited) return true;
    SDL_SetHint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS", "0");
#if defined(__linux__)
    // Prefer native Wayland over XWayland for visible windows in a Wayland session:
    // avoids NVIDIA + XWayland glamor diagonal tearing/triangle corruption on Vulkan swapchains.
    // Hidden title-art capture windows keep X11 so offscreen frames present without compositor callbacks.
    if (!getenv("SDL_VIDEODRIVER") && getenv("WAYLAND_DISPLAY") &&
        !getenv("PEGGLE2_TEST_HIDDEN") && !getenv("PEGGLE2_CAPTURE_TITLE"))
        SDL_SetHint("SDL_VIDEODRIVER", "wayland,x11");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) == 0)
    {
        g_sdlInited = true;
        g_bootShiftHeld.store((SDL_GetModState() & KMOD_SHIFT) != 0, std::memory_order_release);
        return true;
    }
    // Retry without audio if PipeWire/PulseAudio/ALSA is unavailable so the game still boots.
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) == 0)
    {
        g_sdlInited = true;
        g_bootShiftHeld.store((SDL_GetModState() & KMOD_SHIFT) != 0, std::memory_order_release);
        return true;
    }
    fprintf(stderr, "[render-vk] SDL_Init failed: %s\n", SDL_GetError());
    return false;
}

bool HostShiftHeld()
{
    return g_bootShiftHeld.load(std::memory_order_acquire);
}

int RunRendererMainLoop()
{
    // Wait until RunMain calls StartRenderer() or exits (e.g. missing game dir in CLI mode).
    {
        std::unique_lock<std::mutex> lk(g_mainLock);
        g_mainCv.wait(lk, [] { return g_renderRequested || g_quitRequested; });
        if (g_quitRequested && !g_renderRequested) return g_exitCode;
    }

    g_presentOnSubmit = getenv("PEGGLE2_PRESENT") && strcmp(getenv("PEGGLE2_PRESENT"), "submit") == 0;
    const Settings& initSet = GetSettings();
    g_fullscreen = initSet.fullscreen;
    g_vsync = initSet.vsync;
    g_showFps = initSet.fpsCounter;
    g_showPerf = initSet.perfOverlay;

    if (!InitHostSdl())
    {
        Log("[render-vk] SDL_Init failed: %s", SDL_GetError());
        LogFlush();
        return 1;
    }
    int winW = initSet.windowWidth > 0 ? initSet.windowWidth : (initSet.lastW > 0 ? initSet.lastW : 1280);
    int winH = initSet.windowHeight > 0 ? initSet.windowHeight : (initSet.lastH > 0 ? initSet.lastH : 720);
    int numDisplays = SDL_GetNumVideoDisplays();
    int disp = (numDisplays > 0) ? std::clamp(initSet.monitor, 0, numDisplays - 1) : 0;
    int winX = SDL_WINDOWPOS_CENTERED_DISPLAY(disp);
    int winY = SDL_WINDOWPOS_CENTERED_DISPLAY(disp);
    if (initSet.lastW > 0 && initSet.lastH > 0 && (initSet.lastX != 0 || initSet.lastY != 0) &&
        initSet.windowWidth == 0 && initSet.windowHeight == 0)
    {
        winX = initSet.lastX;
        winY = initSet.lastY;
    }
    uint32_t winFlags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    if (getenv("PEGGLE2_TEST_HIDDEN") || g_captureTitle) winFlags |= SDL_WINDOW_HIDDEN;
    if (g_fullscreen && !(winFlags & SDL_WINDOW_HIDDEN)) winFlags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    g_win = SDL_CreateWindow("Peggle 2", winX, winY, winW, winH, winFlags);
    if (!g_win)
    {
        std::string msg = std::string("SDL_CreateWindow failed: ") + SDL_GetError();
        Log("[render-vk] %s", msg.c_str());
        LogFlush();
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Peggle 2", msg.c_str(), nullptr);
        SDL_Quit();
        return 1;
    }
    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);
    g_lastMouseMove = peggle2::plat::TickMs();
    ApplyHostWindowIcon();

    if (!InitVulkan())
    {
        LogFlush();
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Peggle 2",
            "Vulkan initialization failed. Check peggle2_runtime.log for details and ensure Vulkan GPU drivers are installed.", g_win);
        SDL_DestroyWindow(g_win);
        SDL_Quit();
        return 1;
    }
    if (DrawInitVk(g_phys, g_dev, g_queueFamily, g_queue, g_swapPass, kMaxFrames))
        g_drawReady.store(true, std::memory_order_release);
    OverlayInitVk(g_win, g_inst, g_phys, g_dev, g_queueFamily, g_queue, g_swapPass, g_swapMinImages,
                  std::max<uint32_t>(4u, uint32_t(g_swapImages.size()) + 1u));

    // 60 Hz display vblank pacing thread for the guest GPU.
    std::atomic<bool> stopVblank{ false };
    std::thread vblankThread([&] {
        NameHostThread("vblank");
        auto next = std::chrono::steady_clock::now();
        while (!stopVblank.load(std::memory_order_relaxed))
        {
            next += std::chrono::microseconds(16667);
            auto now = std::chrono::steady_clock::now();
            if (now - next > std::chrono::milliseconds(100)) next = now;
            std::this_thread::sleep_until(next);
            GpuHostVblank();
        }
    });

    auto lastFrameTime = std::chrono::steady_clock::now();
    bool running = true;
    while (running)
    {
        {
            std::lock_guard<std::mutex> lk(g_mainLock);
            if (g_quitRequested) break;
        }
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
        {
            HostControllerEvent(&ev);
            int vk = (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) ? SdlKeyToVk(ev.key.keysym.sym) : 0;
            if (ev.type == SDL_QUIT)
            {
                running = false;
                break;
            }
            if (ev.type == SDL_WINDOWEVENT)
            {
                if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || ev.window.event == SDL_WINDOWEVENT_RESIZED)
                {
                    g_resizePending = true;
                    if (!g_fullscreen && g_win && !(SDL_GetWindowFlags(g_win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED)))
                    {
                        int x = 0, y = 0, w = 0, h = 0;
                        SDL_GetWindowPosition(g_win, &x, &y);
                        SDL_GetWindowSize(g_win, &w, &h);
                        if (w >= 320 && h >= 200)
                        {
                            Settings& s = GetSettings();
                            s.lastX = x; s.lastY = y; s.lastW = w; s.lastH = h;
                        }
                    }
                }
                else if (ev.window.event == SDL_WINDOWEVENT_MOVED)
                {
                    if (!g_fullscreen && g_win && !(SDL_GetWindowFlags(g_win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED)))
                    {
                        int x = 0, y = 0;
                        SDL_GetWindowPosition(g_win, &x, &y);
                        Settings& s = GetSettings();
                        s.lastX = x; s.lastY = y;
                    }
                }
                else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED ||
                         (ev.window.event == SDL_WINDOWEVENT_RESTORED && (SDL_GetWindowFlags(g_win) & SDL_WINDOW_INPUT_FOCUS)))
                {
                    g_windowFocused = true;
                    HostControllerFocus(true);
                }
                else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST || ev.window.event == SDL_WINDOWEVENT_MINIMIZED)
                {
                    g_windowFocused = false;
                    HostControllerFocus(false);
                    MouseCancelInput();
                    if (g_cursorGrabbed && g_win) { SDL_SetWindowGrab(g_win, SDL_FALSE); g_cursorGrabbed = false; }
                    ClearHostKeys();
                }
            }
            if (!g_windowFocused && (ev.type == SDL_MOUSEMOTION || ev.type == SDL_MOUSEBUTTONDOWN ||
                                     ev.type == SDL_MOUSEWHEEL || ev.type == SDL_KEYDOWN)) continue;
            if (ev.type == SDL_MOUSEMOTION || ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEWHEEL)
                g_lastMouseMove = peggle2::plat::TickMs();
            if (OverlaySdlEvent(&ev, vk)) continue;
            if (ev.type == SDL_MOUSEMOTION)
                UpdatePointer(ev.motion.xrel != 0 || ev.motion.yrel != 0);
            if (ev.type == SDL_KEYDOWN && vk > 0)
            {
                bool repeat = ev.key.repeat != 0;
                // Ignore repeat events for reserved shortcuts, just like Win32.
                const auto& shortcuts = GetInputSettings().shortcuts;
                if (repeat && (std::find(std::begin(shortcuts), std::end(shortcuts), vk) != std::end(shortcuts) ||
                               (vk == VK_RETURN && (ev.key.keysym.mod & KMOD_ALT)))) continue;
                Settings& s = GetSettings();
#if defined(__APPLE__)
                // Standard macOS shortcuts: Cmd+, opens Settings (handy when MacBook F1 controls
                // brightness without Fn), and Ctrl+Cmd+F toggles fullscreen.
                if (ev.key.keysym.mod & KMOD_GUI)
                {
                    if (ev.key.keysym.sym == SDLK_COMMA) { if (!repeat) OverlayToggle(); continue; }
                    if (ev.key.keysym.sym == SDLK_f && (ev.key.keysym.mod & KMOD_CTRL)) { if (!repeat) ToggleFullscreen(); continue; }
                }
#endif
                if (!repeat && vk == VK_RETURN && (ev.key.keysym.mod & KMOD_ALT)) { ToggleFullscreen(); continue; }
                if (!repeat && s.shortcuts[kShortcutSettings] && vk == s.shortcuts[kShortcutSettings]) { OverlayToggle(); continue; }
                if (!repeat && s.shortcuts[kShortcutFpsCounter] && vk == s.shortcuts[kShortcutFpsCounter]) { bool v = !g_showFps.load(); g_showFps = v; s.fpsCounter = v; continue; }
                if (!repeat && s.shortcuts[kShortcutPerfOverlay] && vk == s.shortcuts[kShortcutPerfOverlay]) { bool v = !g_showPerf.load(); g_showPerf = v; s.perfOverlay = v; continue; }
                if (!repeat && s.shortcuts[kShortcutFullscreen] && vk == s.shortcuts[kShortcutFullscreen]) { ToggleFullscreen(); continue; }
                if (!repeat && s.shortcuts[kShortcutScreenshot] && vk == s.shortcuts[kShortcutScreenshot]) { g_screenshotRequested = true; continue; }
                if (AreaNavHandleKeyDown(vk, repeat)) continue;
                SetHostKey(vk, true);
            }
            else if (ev.type == SDL_KEYUP && vk > 0)
            {
                SetHostKey(vk, false);
            }
            else if (ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP)
            {
                UpdatePointer();
                bool down = ev.type == SDL_MOUSEBUTTONDOWN;
                if (ev.button.button == SDL_BUTTON_LEFT) MouseAimButton(0, down);
                else if (ev.button.button == SDL_BUTTON_RIGHT) MouseAimButton(1, down);
            }
            else if (ev.type == SDL_MOUSEWHEEL)
            {
                MouseAimWheel(ev.wheel.y * 120);
            }
        }
        if (!running) break;
        UpdateHostSdlController();

        if (OverlayTakeClosed())
        {
            const Settings& s = GetSettings();
            if (s.fullscreen != g_fullscreen) ToggleFullscreen();
            if (s.vsync != g_vsync) { g_vsync = s.vsync; g_resizePending = true; }
            g_showFps = s.fpsCounter;
            g_showPerf = s.perfOverlay;
        }

        bool bootMenu = OverlayBootMenu() || OverlayStartingGame();
        bool shouldPresent = bootMenu || g_resizePending;
        if (bootMenu && g_presentMode != VK_PRESENT_MODE_FIFO_KHR)
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        {
            std::unique_lock<std::mutex> lk(g_presentLock);
            if (!shouldPresent && g_requested == g_presented)
                g_presentCv.wait_for(lk, std::chrono::milliseconds(8), [&] { return g_requested != g_presented || g_quitRequested; });
            if (g_requested != g_presented) { g_presented = g_requested; shouldPresent = true; }
        }
        if (!shouldPresent) continue;

        UpdatePointer();
        auto t0 = std::chrono::steady_clock::now();
        PresentOneFrame();
        auto t1 = std::chrono::steady_clock::now();
        double renderMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        double gapMs = std::chrono::duration<double, std::milli>(t1 - lastFrameTime).count();
        lastFrameTime = t1;
        g_hudTimes[g_hudOffset] = float(gapMs);
        g_hudOffset = (g_hudOffset + 1) % 120;
        g_hudSecFrames++;
        g_hudSecWorst = std::max(g_hudSecWorst, gapMs);
        g_hudSecRender = std::max(g_hudSecRender, renderMs);
        double secElapsed = std::chrono::duration<double>(t1 - g_hudSecStart).count();
        if (secElapsed >= 1.0)
        {
            g_hudFps = float(double(g_hudSecFrames) / secElapsed);
            g_hudWorst = float(g_hudSecWorst);
            g_hudRender = float(g_hudSecRender);
            g_hudSecFrames = 0; g_hudSecWorst = 0; g_hudSecRender = 0;
            g_hudSecStart = t1;
        }
    }

    if (g_win && !getenv("PEGGLE2_TEST_HIDDEN") && !g_captureTitle)
    {
        Settings& s = GetSettings();
        s.fullscreen = g_fullscreen;
        int dispIdx = SDL_GetWindowDisplayIndex(g_win);
        if (dispIdx >= 0) s.monitor = dispIdx;
        if (!g_fullscreen && !(SDL_GetWindowFlags(g_win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED)))
        {
            int x = 0, y = 0, w = 0, h = 0;
            SDL_GetWindowPosition(g_win, &x, &y);
            SDL_GetWindowSize(g_win, &w, &h);
            if (w >= 320 && h >= 200)
            {
                s.lastX = x; s.lastY = y; s.lastW = w; s.lastH = h;
            }
        }
        SavePortSettings();
    }
    stopVblank = true;
    if (vblankThread.joinable()) vblankThread.join();
    ShutdownVulkan();
    if (g_win) { SDL_DestroyWindow(g_win); g_win = nullptr; }
    SDL_Quit();
    LogFlush();
    std::fflush(stdout);
    _exit(g_exitCode);
}
