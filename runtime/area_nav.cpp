// Quick navigation for Peggle 2's Adventure / Area Select screen.
//
// Reverse-engineered guest hooks (ppc_recomp.19.cpp / ppc_recomp.10.cpp):
//   AreaSelectState (vtable 0x820DEB90):
//     +8   ServiceLocator* (audio service id 0x828F932C -> vtable +8 PostSound)
//     +20  ProgressionNav* (prog +140, chIdx +144, areaIdx +148, stageIdx +152)
//     +28  int32 stateMode (1 = unlock intro, 2 = interactive idle, 3/4 = enter, 7 = modal, 10 = back)
//     +40  SingleplayerAreaSelectScene*
//     +44  SceneManager* (byte +80 = scene ready/idle)
//     +48  AreaSelectPanel* (selectedTile +152, activePanel +156, canSelect +160)
//     +140 Dialog1* (vtable +4 IsOpen)
//     +176 Dialog2* (vtable +4 IsOpen)
//     +196 std::vector<Stage*> lastSelected (indexed by chapterId)
//     +268 std::string forward swoosh SFX (SSO cap +288)
//     +296 std::string backward swoosh SFX (SSO cap +316)
//   Area:
//     +0   uint8 hasMaster, +4 uint32 masterIndex
//     +12  std::wstring internal key (UTF-16BE, MSVC 2010 SSO: size +16, cap +20)
//     +40  std::wstring localized display title
//     +108 std::vector<Stage*> stages
//
// Hooked functions (weak aliases overridden here):
//   sub_82264848  AreaSelectState::OnEnter
//   sub_82264EE8  AreaSelectState::OnExit
//   sub_822645F8  AreaSelectState::~AreaSelectState
//   sub_822653F0  AreaSelectState::Update
#include "area_nav.h"
#include "button_prompts.h"
#include "runtime.h"
#include "platform.h"
#ifndef _WIN32
#include <SDL.h>
#endif
#include "settings.h"
#include "settings_overlay.h"

#include "imgui.h"

#ifdef _WIN32
#include <xinput.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <string>
#include <vector>

// Original implementations we invoke (referenced only via __imp__ so direct_calls stays intact).
PPC_FUNC_IMPL(__imp__sub_82264848);   // AreaSelectState::OnEnter
PPC_FUNC_IMPL(__imp__sub_82264EE8);   // AreaSelectState::OnExit
PPC_FUNC_IMPL(__imp__sub_822645F8);   // AreaSelectState::~AreaSelectState
PPC_FUNC_IMPL(__imp__sub_822653F0);   // AreaSelectState::Update
PPC_FUNC_IMPL(__imp__sub_8225D5D0);   // ServiceLocator::GetService
PPC_FUNC_IMPL(__imp__sub_82265F98);   // AreaSelectState::SyncCurrentArea(state, animate)
PPC_FUNC_IMPL(__imp__sub_821DD960);   // AreaSummaryPanel::FocusLevels(panel)
PPC_FUNC_IMPL(__imp__sub_8219C070);   // Profile::IsAreaUnlocked(profile, areaKeyWstr, emptyWstr)

namespace
{
    constexpr uint32_t kAppGlobalPtr      = 0x82D8D748u;   // GameApp* global
    constexpr uint32_t kAudioServiceId    = 0x828F932Cu;   // Audio service identifier
    constexpr uint32_t kRectSpatialVtable = 0x820D7B70u;   // RectSpatialRegion vtable (mouse_aim.cpp)

    // Virtual 1280x720 geometry for the bottom-center Quick-Jump Bar.
    constexpr float kBarCenterX  = 640.0f;
    constexpr float kBarTop      = 656.0f;
    constexpr float kBarBottom   = 704.0f;
    constexpr float kBarPadX     = 10.0f;
    constexpr float kArrowGap    = 8.0f;
    constexpr float kPillW       = 44.0f;
    constexpr float kPillH       = 34.0f;
    constexpr float kPillGap     = 6.0f;

    struct AreaItem
    {
        std::string key;
        std::string title;
        uint32_t accentColor = 0;   // IM_COL32(r, g, b, 255)
        bool unlocked = true;
    };

    struct Rect
    {
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        bool Contains(float x, float y) const { return x >= x0 && x <= x1 && y >= y0 && y <= y1; }
    };

    struct BarLayout
    {
        Rect bar;
        Rect prevBtn;
        Rect nextBtn;
        std::vector<Rect> pills;
    };

    enum class HitKind { None, PrevBtn, NextBtn, Pill };
    struct HitResult
    {
        HitKind kind = HitKind::None;
        int index = -1;
    };

    // ---- Shared state across game / input / UI threads ----
    std::atomic<bool> g_active{ false };
    std::mutex g_snapLock;
    std::vector<AreaItem> g_items;
    int g_currentArea = 0;
    uint64_t g_lastJumpMs = 0;
    int g_lastJumpFrom = -1;

    // Pending jump request (drained on the game thread in AreaSelectState::Update).
    std::mutex g_reqLock;
    bool g_hasPendingJump = false;
    int g_pendingTargetArea = 0;

    // Game-thread only tracking of the active AreaSelectState instance.
    uint32_t g_liveState = 0;
    bool g_everReady = false;
    int32_t g_prevStateMode = 0;
    uint32_t g_lastAreaCount = 0;

    // Hover state (written on game thread in MouseMenuUpdate, read on render thread in AreaNavDrawOverlay).
    std::atomic<float> g_hoverX{ 640.0f }, g_hoverY{ 360.0f };
    std::atomic<bool> g_hoverActive{ false };

    // Game thread: a slide must not select the tile that moves under a parked pointer.
    int g_wheelAccum = 0;
    bool g_suppressHover = false;
    uint64_t g_lastMouseMoves = 0;

    // ---- Guest memory & call helpers ----
    bool PlausibleGuest(uint32_t a)
    {
        return (a >= 0x40000000u && a < 0x7FC00000u) || (a >= 0x82000000u && a < 0x90000000u);
    }

    struct ScopedGuestFrame
    {
        PPCContext& ctx;
        uint32_t savedSp;
        uint64_t savedLr;
        uint32_t allocPtr;
        uint32_t endPtr;

        ScopedGuestFrame(PPCContext& c, uint32_t bytes = 128)
            : ctx(c), savedSp(c.r1.u32), savedLr(c.lr)
        {
            uint32_t size = (96u + bytes + 15u) & ~15u;
            uint32_t sp = savedSp - size;
            memset(GuestPtr(sp), 0, size);
            Store32(sp, savedSp);
            ctx.r1.u64 = sp;
            allocPtr = sp + 96u;
            endPtr = sp + size;
        }
        ~ScopedGuestFrame()
        {
            ctx.r1.u64 = savedSp;
            ctx.lr = savedLr;
        }
        uint32_t Alloc(uint32_t bytes)
        {
            uint32_t a = allocPtr;
            allocPtr += (bytes + 7u) & ~7u;
            return a < endPtr ? a : 0;
        }
    };

    uint32_t CallGuestFn(PPCContext& ctx, uint8_t* base, PPCFunc* fn, std::initializer_list<uint64_t> args)
    {
        PPCRegister* regs[] = { &ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10 };
        int i = 0;
        for (uint64_t v : args) regs[i++]->u64 = v;
        fn(ctx, base);
        return ctx.r3.u32;
    }

    uint32_t CallVirtual(PPCContext& ctx, uint8_t* base, uint32_t obj, uint32_t vtableOffset,
                         std::initializer_list<uint64_t> args = {})
    {
        if (!PlausibleGuest(obj)) return 0;
        uint32_t vt = Load32(obj);
        if (!PlausibleGuest(vt)) return 0;
        uint32_t fnAddr = Load32(vt + vtableOffset);
        if (!fnAddr) return 0;
        PPCFunc* fn = FuncSlot(fnAddr);
        if (!fn) return 0;
        ctx.r3.u64 = obj;
        PPCRegister* regs[] = { &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10 };
        int i = 0;
        for (uint64_t v : args) regs[i++]->u64 = v;
        fn(ctx, base);
        return ctx.r3.u32;
    }

    std::string ReadGuestWStringUtf8(uint32_t obj)
    {
        if (!PlausibleGuest(obj)) return {};
        uint32_t size = Load32(obj + 16);
        uint32_t cap = Load32(obj + 20);
        if (size == 0 || size > 256) return {};
        uint32_t ptr = (cap >= 8) ? Load32(obj) : obj;
        if (!PlausibleGuest(ptr)) return {};
        std::string utf8;
        utf8.reserve(size);
        for (uint32_t i = 0; i < size; ++i)
        {
            uint32_t cp = Load16(ptr + i * 2);
            if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < size)
            {
                uint32_t lo = Load16(ptr + (i + 1) * 2);
                if (lo >= 0xDC00u && lo <= 0xDFFFu)
                {
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                    ++i;
                }
            }
            if (cp < 0x80u)
                utf8.push_back(char(cp));
            else if (cp < 0x800u)
            {
                utf8.push_back(char(0xC0u | (cp >> 6)));
                utf8.push_back(char(0x80u | (cp & 0x3Fu)));
            }
            else if (cp < 0x10000u)
            {
                utf8.push_back(char(0xE0u | (cp >> 12)));
                utf8.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
                utf8.push_back(char(0x80u | (cp & 0x3Fu)));
            }
            else
            {
                utf8.push_back(char(0xF0u | (cp >> 18)));
                utf8.push_back(char(0x80u | ((cp >> 12) & 0x3Fu)));
                utf8.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
                utf8.push_back(char(0x80u | (cp & 0x3Fu)));
            }
        }
        return utf8;
    }

    std::string ToUpperAscii(std::string s)
    {
        for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
        return s;
    }

    // Master-themed accent stripe color for each world pill, matched from internal area key.
    uint32_t AccentForArea(const std::string& key, int index)
    {
        std::string u = ToUpperAscii(key);
        if (u.find("BJORN") != std::string::npos || u.find("PEGGLE") != std::string::npos)
            return IM_COL32(84, 178, 255, 255);    // Bjorn (Peggle Institute) sky blue
        if (u.find("JEFFREY") != std::string::npos || u.find("MOUNTAIN") != std::string::npos || u.find("TROLL") != std::string::npos)
            return IM_COL32(114, 212, 86, 255);    // Jeffrey (Mountain Highs) lush green
        if (u.find("BERG") != std::string::npos || u.find("WINTER") != std::string::npos || u.find("SNOW") != std::string::npos || u.find("ICE") != std::string::npos)
            return IM_COL32(126, 224, 250, 255);   // Berg (Winter Blunderland) icy cyan
        if (u.find("GNORMAN") != std::string::npos || u.find("GNOME") != std::string::npos)
            return IM_COL32(250, 186, 62, 255);    // Gnorman (Gnorman's Gneighborhood) warm amber
        if (u.find("LUNA") != std::string::npos || u.find("GRAVELY") != std::string::npos || u.find("NIGHT") != std::string::npos || u.find("GHOST") != std::string::npos)
            return IM_COL32(174, 118, 252, 255);   // Luna (Gravely Grove) violet
        if (u.find("FAIRY") != std::string::npos || u.find("WINDY") != std::string::npos)
            return IM_COL32(246, 114, 212, 255);   // Windy (Hallelujah Hollow) fairy magenta
        if (u.find("JIMMY") != std::string::npos || u.find("GOPHER") != std::string::npos)
            return IM_COL32(255, 148, 56, 255);    // Jimmy (Jimmy's Jammin' Jaunt!) lightning orange
        if (u.find("CELESTIAL") != std::string::npos || u.find("MASTER") != std::string::npos || u.find("FINALE") != std::string::npos || u.find("RAINBOW") != std::string::npos)
            return IM_COL32(72, 230, 198, 255);    // Celestial Realm (Master Levels) mint-gold
        static const uint32_t kFallback[8] = {
            IM_COL32(84, 178, 255, 255), IM_COL32(114, 212, 86, 255),
            IM_COL32(126, 224, 250, 255), IM_COL32(250, 186, 62, 255),
            IM_COL32(174, 118, 252, 255), IM_COL32(72, 230, 198, 255),
            IM_COL32(246, 114, 212, 255), IM_COL32(255, 148, 56, 255),
        };
        return kFallback[index % 8];
    }

    // Read chapter & areas vector from AreaSelectState->nav.
    bool ReadAreaVector(uint32_t state, uint32_t& outNav, uint32_t& outChapterId,
                        uint32_t& outAreaBegin, uint32_t& outAreaCount, uint32_t& outCurArea)
    {
        if (!PlausibleGuest(state)) return false;
        uint32_t nav = Load32(state + 20);
        if (!PlausibleGuest(nav)) return false;
        uint32_t prog = Load32(nav + 140);
        if (!PlausibleGuest(prog)) return false;
        uint32_t rootPtr = Load32(prog + 48);
        if (!PlausibleGuest(rootPtr)) return false;
        uint32_t root = Load32(rootPtr);
        if (!PlausibleGuest(root)) return false;
        uint32_t chIdx = Load32(nav + 144);
        uint32_t chBegin = Load32(root + 108);
        uint32_t chEnd = Load32(root + 112);
        if (!PlausibleGuest(chBegin) || chEnd < chBegin) return false;
        uint32_t chCount = (chEnd - chBegin) / 4;
        if (chIdx >= chCount) return false;
        uint32_t chapter = Load32(chBegin + chIdx * 4);
        if (!PlausibleGuest(chapter)) return false;
        uint32_t areaBegin = Load32(chapter + 108);
        uint32_t areaEnd = Load32(chapter + 112);
        if (!PlausibleGuest(areaBegin) || areaEnd <= areaBegin) return false;
        uint32_t areaCount = (areaEnd - areaBegin) / 4;
        if (areaCount == 0 || areaCount > 32) return false;

        outNav = nav;
        outChapterId = Load32(chapter + 104);
        outAreaBegin = areaBegin;
        outAreaCount = areaCount;
        outCurArea = Load32(nav + 148);
        if (outCurArea >= areaCount) outCurArea = 0;
        return true;
    }

    // Inspect active areas (titles, keys, unlock status) from guest memory and update snapshot.
    void RefreshAreaCatalog(PPCContext& ctx, uint8_t* base, uint32_t state, bool logCatalog)
    {
        uint32_t nav = 0, chId = 0, areaBegin = 0, areaCount = 0, curArea = 0;
        if (!ReadAreaVector(state, nav, chId, areaBegin, areaCount, curArea)) return;

        // Resolve active profile once for progression unlock queries.
        uint32_t profile = 0;
        ScopedGuestFrame frame(ctx, 128);
        uint32_t emptyWstr = frame.Alloc(32);
        uint32_t app = Load32(kAppGlobalPtr);
        if (PlausibleGuest(app))
        {
            uint32_t mgr = Load32(app + 1868);
            if (PlausibleGuest(mgr))
                profile = CallVirtual(ctx, base, mgr, 52);
            if (!PlausibleGuest(profile))
                profile = Load32(app + 2220);
        }

        std::vector<AreaItem> items;
        items.reserve(areaCount);
        for (uint32_t i = 0; i < areaCount; ++i)
        {
            uint32_t area = Load32(areaBegin + i * 4);
            AreaItem item;
            if (PlausibleGuest(area))
            {
                item.key = ReadGuestWStringUtf8(area + 12);
                item.title = ReadGuestWStringUtf8(area + 40);
                if (item.title.empty()) item.title = "World " + std::to_string(i + 1);
                item.accentColor = AccentForArea(item.key, int(i));
                if (PlausibleGuest(profile) && emptyWstr)
                {
                    Store16(emptyWstr + 0, 0);
                    Store32(emptyWstr + 16, 0);
                    Store32(emptyWstr + 20, 7);
                    uint32_t r = CallGuestFn(ctx, base, __imp__sub_8219C070, { profile, area + 12, emptyWstr });
                    item.unlocked = (r & 0xFFu) != 0;
                }
            }
            else
            {
                item.title = "World " + std::to_string(i + 1);
                item.accentColor = AccentForArea({}, int(i));
            }
            items.push_back(std::move(item));
        }

        g_lastAreaCount = areaCount;
        {
            std::lock_guard<std::mutex> g(g_snapLock);
            g_items = std::move(items);
            g_currentArea = int(curArea);
        }

        if (logCatalog)
        {
            Log("[area-nav] entered Area Select (%u worlds, current #%u)", areaCount, curArea + 1);
            std::lock_guard<std::mutex> g(g_snapLock);
            for (size_t i = 0; i < g_items.size(); ++i)
                Log("[area-nav]   [%zu] %s (%s) %s", i + 1, g_items[i].title.c_str(),
                    g_items[i].key.c_str(), g_items[i].unlocked ? "unlocked" : "locked");
        }
    }

    // Check whether AreaSelectState is currently interactive (no modal dialog, stateMode == 2).
    bool IsStateInteractive(PPCContext& ctx, uint8_t* base, uint32_t state)
    {
        if (!PlausibleGuest(state)) return false;
        int32_t mode = int32_t(Load32(state + 28));
        if (mode != 2) return false;

        ScopedGuestFrame frame(ctx, 64);
        uint32_t dlg1 = Load32(state + 140);
        if (PlausibleGuest(dlg1) && (CallVirtual(ctx, base, dlg1, 4) & 0xFFu) != 0) return false;
        uint32_t dlg2 = Load32(state + 176);
        if (PlausibleGuest(dlg2) && (CallVirtual(ctx, base, dlg2, 4) & 0xFFu) != 0) return false;

        uint32_t sceneMgr = Load32(state + 44);
        if (PlausibleGuest(sceneMgr) && Load8(sceneMgr + 80) != 0)
            g_everReady = true;

        return g_everReady;
    }

    // Move stale spatial hit-boxes of off-screen worlds out of the viewport so skipping past
    // worlds in a direct jump or rapid hold can never leave ghost buttons behind the visible cards.
    void ParkOffscreenWidgets(uint32_t state, uint32_t areaCount)
    {
        // Hover changes ProgressionNav's selection without scrolling the scene.
        // sub_821D8D90 stores the scroll destination at scene + 220 on a slide.
        uint32_t scene = Load32(state + 40);
        if (!PlausibleGuest(scene)) return;
        uint32_t leftArea = Load32(scene + 220);
        if (leftArea >= areaCount) return;
        uint32_t begin = Load32(state + 112);
        uint32_t end = Load32(state + 116);
        if (!PlausibleGuest(begin) || end <= begin || end - begin > 0x2000u) return;
        auto storeF = [](uint32_t addr, float v) {
            uint32_t u;
            memcpy(&u, &v, 4);
            Store32(addr, u);
        };
        for (uint32_t e = begin; e + 16u <= end; e += 16u)
        {
            uint32_t widget = Load32(e + 0);
            uint32_t panel  = Load32(e + 4);
            uint32_t tile   = Load32(e + 8);
            if (!PlausibleGuest(panel)) continue;
            uint32_t pArea = Load32(panel + 288);
            if (pArea == leftArea || pArea == leftArea + 1u) continue;
            if (PlausibleGuest(widget))
            {
                Store8(widget + 7, 0);
                Store8(widget + 8, 0);
                Store8(widget + 9, 0);
            }
            if (PlausibleGuest(tile))
            {
                uint32_t r = tile + 112u;
                if (Load32(r) == kRectSpatialVtable)
                {
                    storeF(r + 4, -4000.0f);
                    storeF(r + 20, -4000.0f);
                    storeF(r + 24, -4000.0f);
                }
            }
        }
    }

    // Execute a direct world jump inside AreaSelectState::Update on the game thread.
    void ExecuteJump(PPCContext& ctx, uint8_t* base, uint32_t state, int targetArea)
    {
        uint32_t nav = 0, chId = 0, areaBegin = 0, areaCount = 0, oldArea = 0;
        if (!ReadAreaVector(state, nav, chId, areaBegin, areaCount, oldArea)) return;
        if (targetArea < 0) targetArea = 0;
        if (uint32_t(targetArea) >= areaCount) targetArea = int(areaCount) - 1;
        if (uint32_t(targetArea) == oldArea) return;

        // 1. Update ProgressionNav area index and reset stage index to 0.
        Store32(nav + 148, uint32_t(targetArea));
        Store32(nav + 152, 0);

        // 2. Keep lastSelected[chapterId] pointing at stage 0 of the target area.
        uint32_t targetAreaObj = Load32(areaBegin + uint32_t(targetArea) * 4);
        if (PlausibleGuest(targetAreaObj))
        {
            uint32_t stagesBegin = Load32(targetAreaObj + 108);
            uint32_t stagesEnd = Load32(targetAreaObj + 112);
            uint32_t lastSelBegin = Load32(state + 196);
            uint32_t lastSelEnd = Load32(state + 200);
            if (PlausibleGuest(stagesBegin) && stagesEnd > stagesBegin &&
                PlausibleGuest(lastSelBegin) && lastSelEnd > lastSelBegin &&
                chId < (lastSelEnd - lastSelBegin) / 4)
            {
                Store32(lastSelBegin + chId * 4, Load32(stagesBegin));
            }
        }

        ScopedGuestFrame frame(ctx, 128);

        // 3. Play native forward/backward swoosh sound.
        uint32_t svc = Load32(state + 8);
        if (PlausibleGuest(svc))
        {
            uint32_t audioMgr = CallGuestFn(ctx, base, __imp__sub_8225D5D0, { svc, kAudioServiceId });
            if (PlausibleGuest(audioMgr))
            {
                uint32_t sfxObj = state + (uint32_t(targetArea) > oldArea ? 268u : 296u);
                uint32_t cap = Load32(sfxObj + 20);
                uint32_t cstr = (cap >= 16) ? Load32(sfxObj) : sfxObj;
                if (PlausibleGuest(cstr))
                    CallVirtual(ctx, base, audioMgr, 8, { cstr });
            }
        }

        // 4. Synchronize SingleplayerAreaSelectScene and start one clean slide straight to targetArea.
        // Always pass animate = 1 (animate = 0 does not update scene->curArea).
        CallGuestFn(ctx, base, __imp__sub_82265F98, { state, 1 });

        // 5. Focus the Levels tile on the newly selected panel.
        uint32_t panelWrapper = Load32(state + 48);
        if (PlausibleGuest(panelWrapper))
        {
            Store32(panelWrapper + 152, 0);
            uint32_t activePanel = Load32(panelWrapper + 156);
            if (PlausibleGuest(activePanel))
                CallGuestFn(ctx, base, __imp__sub_821DD960, { activePanel });
        }
        uint64_t now = peggle2::plat::TickMs();
        {
            std::lock_guard<std::mutex> g(g_snapLock);
            g_lastJumpFrom = int(oldArea);
            g_currentArea = targetArea;
            g_lastJumpMs = now;
        }
        g_suppressHover = true;
        Log("[area-nav] jump world %u -> %d", oldArea + 1, targetArea + 1);
    }

    void ClearPendingJumps()
    {
        std::lock_guard<std::mutex> g(g_reqLock);
        g_hasPendingJump = false;
        g_wheelAccum = 0;
    }

    void QueueJumpIndex(int index)
    {
        if (!g_active.load(std::memory_order_relaxed)) return;
        int count = 0;
        {
            std::lock_guard<std::mutex> g(g_snapLock);
            count = int(g_items.size());
        }
        if (count <= 1) return;
        index = std::clamp(index, 0, count - 1);
        std::lock_guard<std::mutex> g(g_reqLock);
        g_pendingTargetArea = index;
        g_hasPendingJump = true;
    }

    void QueueJumpStep(int delta)
    {
        if (!delta || !g_active.load(std::memory_order_relaxed)) return;
        int cur = 0, count = 0;
        {
            std::lock_guard<std::mutex> g(g_snapLock);
            cur = g_currentArea;
            count = int(g_items.size());
        }
        if (count <= 1) return;
        std::lock_guard<std::mutex> g(g_reqLock);
        int baseIdx = g_hasPendingJump ? g_pendingTargetArea : cur;
        int nextIdx = std::clamp(baseIdx + delta, 0, count - 1);
        if (nextIdx != baseIdx || !g_hasPendingJump)
        {
            g_pendingTargetArea = nextIdx;
            g_hasPendingJump = true;
        }
    }

    // Compute the Quick-Jump Bar layout in 1280x720 virtual coordinates.
    BarLayout ComputeLayout(int count)
    {
        BarLayout L;
        if (count <= 0) return L;
        const float arrowW = PromptActiveDevice() == PromptDevice::Keyboard ? 72.0f : 54.0f;
        float pillsW = count * kPillW + std::max(0, count - 1) * kPillGap;
        float totalW = kBarPadX * 2.0f + arrowW * 2.0f + kArrowGap * 2.0f + pillsW;
        float x0 = kBarCenterX - totalW * 0.5f;
        float cy = (kBarTop + kBarBottom) * 0.5f;
        float py0 = cy - kPillH * 0.5f;
        float py1 = cy + kPillH * 0.5f;

        L.bar = { x0, kBarTop, x0 + totalW, kBarBottom };
        float x = x0 + kBarPadX;
        L.prevBtn = { x, py0, x + arrowW, py1 };
        x += arrowW + kArrowGap;
        L.pills.reserve(size_t(count));
        for (int i = 0; i < count; ++i)
        {
            L.pills.push_back({ x, py0, x + kPillW, py1 });
            x += kPillW + kPillGap;
        }
        x += kArrowGap - kPillGap;
        L.nextBtn = { x, py0, x + arrowW, py1 };
        return L;
    }

    HitResult HitTest(float gx, float gy, int count)
    {
        if (count <= 1) return {};
        BarLayout L = ComputeLayout(count);
        if (L.prevBtn.Contains(gx, gy)) return { HitKind::PrevBtn, -1 };
        if (L.nextBtn.Contains(gx, gy)) return { HitKind::NextBtn, -1 };
        for (int i = 0; i < int(L.pills.size()); ++i)
            if (L.pills[size_t(i)].Contains(gx, gy)) return { HitKind::Pill, i };
        // Also swallow clicks inside the bar padding so clicks near pills never fall through.
        if (L.bar.Contains(gx, gy)) return { HitKind::None, -2 };
        return {};
    }

    bool KeyBoundInSettings(int vk)
    {
        const InputSettings& s = GetInputSettings();
        for (int i = 0; i < kKeyControlCount; ++i)
            if (s.keys[i][0] == vk || s.keys[i][1] == vk) return true;
        return false;
    }

    // Draw a crisp vector padlock icon inside a locked pill (no font glyph dependency).
    void DrawMiniPadlock(ImDrawList* draw, float cx, float cy, float s, ImU32 col)
    {
        // Shackle arch (top half of a circle)
        draw->AddCircle(ImVec2(cx, cy - 2.2f * s), 2.8f * s, col, 12, 1.3f * s);
        // Solid body rect covering lower half of shackle
        draw->AddRectFilled(ImVec2(cx - 4.0f * s, cy - 1.4f * s),
                            ImVec2(cx + 4.0f * s, cy + 4.4f * s), col, 1.4f * s);
    }

    // Draw a crisp left (-1) or right (+1) chevron arrow.
    void DrawChevron(ImDrawList* draw, float cx, float cy, float size, int dir, ImU32 col, float thickness)
    {
        ImVec2 pts[3] = {
            ImVec2(cx - dir * size * 0.45f, cy - size * 0.72f),
            ImVec2(cx + dir * size * 0.45f, cy),
            ImVec2(cx - dir * size * 0.45f, cy + size * 0.72f),
        };
        draw->AddPolyline(pts, 3, col, ImDrawFlags_None, thickness);
    }

    ImU32 WithAlpha(ImU32 c, float alphaScale)
    {
        int a = int(((c >> 24) & 0xFF) * std::clamp(alphaScale, 0.0f, 1.0f));
        return (c & 0x00FFFFFFu) | (uint32_t(a) << 24);
    }
}

// ---- Guest hooks -----------------------------------------------------------------------

PPC_FUNC(sub_82264848)   // AreaSelectState::OnEnter
{
    uint32_t state = ctx.r3.u32;
    __imp__sub_82264848(ctx, base);
    uint64_t savedR3 = ctx.r3.u64;
    g_liveState = state;
    g_suppressHover = false;
    g_everReady = false;
    g_prevStateMode = int32_t(Load32(state + 28));
    g_active.store(false, std::memory_order_relaxed);
    ClearPendingJumps();
    RefreshAreaCatalog(ctx, base, state, true);
    ctx.r3.u64 = savedR3;
}

PPC_FUNC(sub_82264EE8)   // AreaSelectState::OnExit
{
    uint32_t state = ctx.r3.u32;
    if (g_liveState == state)
    {
        g_liveState = 0;
        g_everReady = false;
        g_active.store(false, std::memory_order_relaxed);
        g_hoverActive.store(false, std::memory_order_relaxed);
        ClearPendingJumps();
    }
    __imp__sub_82264EE8(ctx, base);
}

PPC_FUNC(sub_822645F8)   // AreaSelectState::~AreaSelectState
{
    uint32_t state = ctx.r3.u32;
    if (g_liveState == state)
    {
        g_liveState = 0;
        g_everReady = false;
        g_active.store(false, std::memory_order_relaxed);
        g_hoverActive.store(false, std::memory_order_relaxed);
        ClearPendingJumps();
    }
    __imp__sub_822645F8(ctx, base);
}

PPC_FUNC(sub_822653F0)   // AreaSelectState::Update
{
    uint32_t state = ctx.r3.u32;
    uint64_t savedLr = ctx.lr;

    if (state != g_liveState)
    {
        g_liveState = state;
        g_suppressHover = false;
        g_everReady = false;
        g_prevStateMode = 0;
        RefreshAreaCatalog(ctx, base, state, true);
    }

    int32_t mode = int32_t(Load32(state + 28));
    // Re-query unlock states once an unlock celebration (mode 1) finishes and transitions to idle (mode 2).
    if (mode == 2 && g_prevStateMode != 2)
        RefreshAreaCatalog(ctx, base, state, false);
    g_prevStateMode = mode;

    bool interactive = IsStateInteractive(ctx, base, state);
    if (interactive)
    {
        // Keep current area synced with native D-pad / stick / tile-click changes.
        uint32_t nav = 0, chId = 0, areaBegin = 0, areaCount = 0, curArea = 0;
        const bool haveAreas = ReadAreaVector(state, nav, chId, areaBegin, areaCount, curArea);
        if (haveAreas)
        {
            if (areaCount != g_lastAreaCount)
                RefreshAreaCatalog(ctx, base, state, false);
            else
            {
                std::lock_guard<std::mutex> g(g_snapLock);
                g_currentArea = int(curArea);
            }
        }

        // Drain any queued quick-jump before the original update processes normal input.
        bool doJump = false;
        int targetArea = 0;
        {
            std::lock_guard<std::mutex> g(g_reqLock);
            if (g_hasPendingJump)
            {
                doJump = true;
                targetArea = g_pendingTargetArea;
                g_hasPendingJump = false;
            }
        }
        if (doJump)
            ExecuteJump(ctx, base, state, targetArea);

        // Use this frame's validated world list and the scene position after any jump.
        if (haveAreas)
            ParkOffscreenWidgets(state, areaCount);

        g_active.store(g_lastAreaCount > 1, std::memory_order_relaxed);
    }
    else
    {
        g_active.store(false, std::memory_order_relaxed);
        ClearPendingJumps();
    }

    ctx.r3.u64 = state;
    ctx.lr = savedLr;
    __imp__sub_822653F0(ctx, base);

    // Refresh currentArea after native Left/Right input may have stepped to a neighboring world.
    if (interactive)
    {
        uint32_t nav = 0, chId = 0, areaBegin = 0, areaCount = 0, curArea = 0;
        if (ReadAreaVector(state, nav, chId, areaBegin, areaCount, curArea))
        {
            std::lock_guard<std::mutex> g(g_snapLock);
            g_currentArea = int(curArea);
        }
    }
}

// ---- Public API ------------------------------------------------------------------------

bool AreaNavActive()
{
    return g_active.load(std::memory_order_relaxed) && !OverlayOpen();
}

void AreaNavUpdateHover(float gx, float gy, bool mouseOwns)
{
    g_hoverX.store(gx, std::memory_order_relaxed);
    g_hoverY.store(gy, std::memory_order_relaxed);
    g_hoverActive.store(mouseOwns && AreaNavActive(), std::memory_order_relaxed);
}

bool AreaNavPointerOverUi(float gx, float gy)
{
    if (!AreaNavActive()) return false;
    int count = 0;
    {
        std::lock_guard<std::mutex> g(g_snapLock);
        count = int(g_items.size());
    }
    HitResult hit = HitTest(gx, gy, count);
    return hit.kind != HitKind::None || hit.index == -2;
}

bool AreaNavTryClick(float gx, float gy)
{
    if (!AreaNavActive()) return false;
    int count = 0;
    {
        std::lock_guard<std::mutex> g(g_snapLock);
        count = int(g_items.size());
    }
    HitResult hit = HitTest(gx, gy, count);
    switch (hit.kind)
    {
    case HitKind::PrevBtn:
        QueueJumpStep(-1);
        return true;
    case HitKind::NextBtn:
        QueueJumpStep(+1);
        return true;
    case HitKind::Pill:
        QueueJumpIndex(hit.index);
        return true;
    case HitKind::None:
        return hit.index == -2;   // inside bar padding: consume cleanly
    }
    return false;
}

bool AreaNavConsumeWheel(int delta)
{
    if (!AreaNavActive()) { g_wheelAccum = 0; return false; }
    if (!delta) return true;
    if ((delta > 0 && g_wheelAccum < 0) || (delta < 0 && g_wheelAccum > 0))
        g_wheelAccum = 0;
    g_wheelAccum += delta;
    int notches = g_wheelAccum / WHEEL_DELTA;
    if (notches != 0)
    {
        g_wheelAccum -= notches * WHEEL_DELTA;
        // Wheel up (positive) moves left (previous world); wheel down moves right (next world).
        QueueJumpStep(-notches);
    }
    return true;
}

bool AreaNavSuppressHover(uint64_t mouseMoves)
{
    // MouseMenuUpdate refreshes hover even without movement. Keep the jump
    // selection until a real move. Explicit clicks already bypass this gate.
    if (mouseMoves != g_lastMouseMoves) g_suppressHover = false;
    g_lastMouseMoves = mouseMoves;
    return g_suppressHover;
}

bool AreaNavFeedPad(uint16_t buttons, int16_t thumbLX, int16_t thumbLY)
{
    static int heldBumperDir = 0;
    static uint64_t bumperNextRepeatMs = 0;
    static int heldNavDir = 0;
    static uint64_t navNextRepeatMs = 0;

    if (!AreaNavActive())
    {
        heldBumperDir = 0;
        bumperNextRepeatMs = 0;
        heldNavDir = 0;
        navNextRepeatMs = 0;
        return false;
    }

    uint64_t now = peggle2::plat::TickMs();

    // 1. LB / RB (and mapped keyboard Q / E): immediate jump + auto-repeat.
    bool lb = (buttons & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0;
    bool rb = (buttons & XINPUT_GAMEPAD_RIGHT_SHOULDER) != 0;
    int bumperDir = (rb ? 1 : 0) - (lb ? 1 : 0);
    if (bumperDir != 0)
    {
        heldNavDir = 0;
        navNextRepeatMs = 0;
        if (bumperDir != heldBumperDir)
        {
            heldBumperDir = bumperDir;
            bumperNextRepeatMs = now + 320;
            QueueJumpStep(bumperDir);
        }
        else if (now >= bumperNextRepeatMs)
        {
            bumperNextRepeatMs = now + 150;
            QueueJumpStep(bumperDir);
        }
        return true;
    }
    heldBumperDir = 0;
    bumperNextRepeatMs = 0;

    // 2. Held D-pad Left/Right or Left Stick Left/Right (and keyboard Arrow keys / A / D):
    //    let the game handle the initial press natively, then smoothly repeat world-by-world while held.
    bool dLeft  = (buttons & XINPUT_GAMEPAD_DPAD_LEFT) != 0;
    bool dRight = (buttons & XINPUT_GAMEPAD_DPAD_RIGHT) != 0;
    int navDir = (dRight ? 1 : 0) - (dLeft ? 1 : 0);
    if (navDir == 0)
    {
        int ax = std::abs(int(thumbLX)), ay = std::abs(int(thumbLY));
        if (ax > 12000 && ax >= ay)
            navDir = thumbLX > 0 ? 1 : -1;
    }

    if (navDir == 0)
    {
        heldNavDir = 0;
        navNextRepeatMs = 0;
    }
    else if (navDir != heldNavDir)
    {
        heldNavDir = navDir;
        navNextRepeatMs = now + 300;   // initial hold delay (single taps stay 100% native)
    }
    else if (now >= navNextRepeatMs)
    {
        navNextRepeatMs = now + 170;   // continuous world-by-world repeat while held
        QueueJumpStep(navDir);
    }
    return false;
}

bool AreaNavHandleKeyDown(int vk, bool repeat)
{
    if (!AreaNavActive()) return false;
#ifdef _WIN32
    if ((GetKeyState(VK_CONTROL) & 0x8000) || (GetKeyState(VK_MENU) & 0x8000)) return false;
#else
    if (SDL_GetModState() & (KMOD_CTRL | KMOD_ALT)) return false;
#endif
    if (KeyBoundInSettings(vk)) return false;

    int count = 0;
    {
        std::lock_guard<std::mutex> g(g_snapLock);
        count = int(g_items.size());
    }
    if (count <= 1) return false;

    if (vk >= '1' && vk <= '9')
    {
        if (repeat) return true;
        int idx = vk - '1';
        if (idx < count) { PromptNotifyNavigationKey(); QueueJumpIndex(idx); }
        return true;
    }
    if (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9)
    {
        if (repeat) return true;
        int idx = vk - VK_NUMPAD1;
        if (idx < count) { PromptNotifyNavigationKey(); QueueJumpIndex(idx); }
        return true;
    }
    if (vk == VK_HOME) { if (!repeat) { PromptNotifyNavigationKey(); QueueJumpIndex(0); } return true; }
    if (vk == VK_END)  { if (!repeat) { PromptNotifyNavigationKey(); QueueJumpIndex(count - 1); } return true; }
    if (vk == VK_PRIOR) { PromptNotifyNavigationKey(); QueueJumpStep(-1); return true; }   // PageUp -> previous world
    if (vk == VK_NEXT)  { PromptNotifyNavigationKey(); QueueJumpStep(+1); return true; }   // PageDown -> next world
    return false;
}

void AreaNavDrawOverlay(unsigned width, unsigned height)
{
    if (!AreaNavActive() || width == 0 || height == 0) return;

    std::vector<AreaItem> items;
    int curArea = 0;
    uint64_t lastJumpMs = 0;
    {
        std::lock_guard<std::mutex> g(g_snapLock);
        items = g_items;
        curArea = g_currentArea;
        lastJumpMs = g_lastJumpMs;
    }
    int count = int(items.size());
    if (count <= 1) return;
    curArea = std::clamp(curArea, 0, count - 1);

    // Map 1280x720 virtual game coordinates to swap-chain pixels (follows stretch / letterboxing).
    float sx = float(width) / 1280.0f;
    float sy = float(height) / 720.0f;
    if (!GetSettings().stretch) sx = sy = std::min(sx, sy);
    float left = (float(width) - 1280.0f * sx) * 0.5f;
    float top  = (float(height) - 720.0f * sy) * 0.5f;
    auto pt = [&](float gx, float gy) { return ImVec2(left + gx * sx, top + gy * sy); };

    bool hoverOn = g_hoverActive.load(std::memory_order_relaxed);
    float hx = g_hoverX.load(std::memory_order_relaxed);
    float hy = g_hoverY.load(std::memory_order_relaxed);
    HitResult hit = hoverOn ? HitTest(hx, hy, count) : HitResult{};

    ImDrawList* draw = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    float fontBase = ImGui::GetFontSize();
    BarLayout L = ComputeLayout(count);
    const bool showWheel = hoverOn && GetInputSettings().buttonPrompts == "auto";

    // ---- 1. Bottom-center World Quick-Jump Bar ----
    float barRadius = 12.0f * sy;
    // Soft drop shadow
    draw->AddRectFilled(pt(L.bar.x0, L.bar.y0 + 3.0f), pt(L.bar.x1, L.bar.y1 + 3.0f),
                        IM_COL32(0, 0, 0, 120), barRadius);
    // Translucent dark-navy pill container
    draw->AddRectFilled(pt(L.bar.x0, L.bar.y0), pt(L.bar.x1, L.bar.y1),
                        IM_COL32(14, 19, 31, 218), barRadius);
    // Crisp subtle top-lit border
    draw->AddRect(pt(L.bar.x0, L.bar.y0), pt(L.bar.x1, L.bar.y1),
                  IM_COL32(255, 224, 138, 125), barRadius, 0, 1.5f * sy);

    auto drawArrowButton = [&](const Rect& r, int dir, bool enabled, bool hovered, const char* badge)
    {
        float rad = 7.5f * sy;
        ImU32 bg = !enabled ? IM_COL32(22, 26, 38, 120)
                 : hovered  ? IM_COL32(62, 82, 122, 238)
                            : IM_COL32(30, 38, 56, 210);
        ImU32 border = !enabled ? IM_COL32(140, 150, 175, 45)
                     : hovered  ? IM_COL32(255, 228, 128, 255)
                                : IM_COL32(180, 200, 235, 95);
        ImU32 fg = !enabled ? IM_COL32(140, 148, 168, 115)
                 : hovered  ? IM_COL32(255, 245, 200, 255)
                            : IM_COL32(225, 234, 248, 235);
        draw->AddRectFilled(pt(r.x0, r.y0), pt(r.x1, r.y1), bg, rad);
        draw->AddRect(pt(r.x0, r.y0), pt(r.x1, r.y1), border, rad, 0, (hovered ? 2.0f : 1.1f) * sy);

        float cy = (r.y0 + r.y1) * 0.5f;
        float cx = (r.x0 + r.x1) * 0.5f - dir * 8.0f;
        float arrowX = dir < 0 ? r.x0 + 13.0f : r.x1 - 13.0f;
        DrawChevron(draw, left + arrowX * sx, top + cy * sy, 6.2f * sy, dir, fg, 2.1f * sy);
        if (showWheel)
        {
            // Match the native mouse prompt, with a single arrow for this wheel direction.
            float mx = cx - 7.0f;
            ImU32 accent = enabled ? IM_COL32(107, 223, 255, 255) : fg;
            draw->AddRectFilled(pt(mx - 9, cy - 13), pt(mx + 9, cy + 13),
                                IM_COL32(52, 60, 72, 230), 8 * sy);
            draw->AddRect(pt(mx - 9, cy - 13), pt(mx + 9, cy + 13), fg, 8 * sy, 0, 1.6f * sy);
            draw->AddLine(pt(mx - 8, cy), pt(mx + 8, cy), fg, sy);
            draw->AddRectFilled(pt(mx - 2, cy - 10), pt(mx + 2, cy - 2), accent, 2 * sy);
            float ax = mx + 18;
            draw->AddLine(pt(ax, cy - 7), pt(ax, cy + 7), accent, 2 * sy);
            for (float dx : { -5.0f, 5.0f })
                draw->AddLine(pt(ax + dx, cy + dir * 2), pt(ax, cy + dir * 7), accent, 2 * sy);
            return;
        }
        float badgeSize = std::max(11.0f, fontBase * 0.78f);
        ImVec2 tsz = font->CalcTextSizeA(badgeSize, FLT_MAX, 0.0f, badge);
        float maxWidth = (r.x1 - r.x0 - 27.0f) * sx;
        if (tsz.x > maxWidth)
        {
            badgeSize *= maxWidth / tsz.x;
            tsz = font->CalcTextSizeA(badgeSize, FLT_MAX, 0.0f, badge);
        }
        draw->AddText(font, badgeSize, ImVec2(left + cx * sx - tsz.x * 0.5f,
                                              top + cy * sy - tsz.y * 0.5f), fg, badge);
    };

    auto label = [showWheel](bool next) {
        if (showWheel) return std::string{};
        std::string text = PromptWorldLabel(next);
        int page = next ? VK_NEXT : VK_PRIOR;
        if (text.empty() && !KeyBoundInSettings(page))
        {
            for (int shortcut : GetInputSettings().shortcuts)
                if (shortcut == page) return text;
            text = PromptKeyCapLabel(page);
        }
        return text;
    };
    drawArrowButton(L.prevBtn, -1, curArea > 0, hit.kind == HitKind::PrevBtn, label(false).c_str());
    drawArrowButton(L.nextBtn, +1, curArea + 1 < count, hit.kind == HitKind::NextBtn, label(true).c_str());

    // World pills (1..N)
    float numSize = std::max(13.0f, fontBase * 0.96f);
    for (int i = 0; i < count; ++i)
    {
        const Rect& r = L.pills[size_t(i)];
        const AreaItem& item = items[size_t(i)];
        bool active = (i == curArea);
        bool hovered = (hit.kind == HitKind::Pill && hit.index == i);
        float rad = 7.5f * sy;

        ImU32 bg, border, txt;
        float borderW = 1.2f * sy;
        if (active)
        {
            bg = IM_COL32(248, 198, 58, 248);
            border = IM_COL32(255, 248, 206, 255);
            txt = IM_COL32(24, 20, 12, 255);
            borderW = 2.2f * sy;
            // Subtle warm outer glow
            draw->AddRect(pt(r.x0 - 1.5f, r.y0 - 1.5f), pt(r.x1 + 1.5f, r.y1 + 1.5f),
                          IM_COL32(255, 206, 66, 95), rad + 1.5f * sy, 0, 3.0f * sy);
        }
        else if (hovered)
        {
            bg = IM_COL32(58, 78, 118, 240);
            border = IM_COL32(255, 232, 140, 255);
            txt = IM_COL32(255, 252, 236, 255);
            borderW = 2.0f * sy;
        }
        else if (item.unlocked)
        {
            bg = IM_COL32(28, 36, 54, 218);
            border = IM_COL32(175, 198, 235, 92);
            txt = IM_COL32(236, 241, 250, 242);
        }
        else
        {
            bg = IM_COL32(20, 24, 34, 195);
            border = IM_COL32(130, 140, 165, 62);
            txt = IM_COL32(150, 158, 178, 195);
        }

        draw->AddRectFilled(pt(r.x0, r.y0), pt(r.x1, r.y1), bg, rad);
        draw->AddRect(pt(r.x0, r.y0), pt(r.x1, r.y1), border, rad, 0, borderW);

        // Master color accent stripe along the bottom edge of each pill.
        ImU32 stripe = active ? IM_COL32(140, 86, 8, 195)
                     : item.unlocked ? item.accentColor
                                     : WithAlpha(item.accentColor, 0.40f);
        draw->AddRectFilled(pt(r.x0 + 7.0f, r.y1 - 4.5f), pt(r.x1 - 7.0f, r.y1 - 1.6f),
                            stripe, 1.5f * sy);

        // Centered world number
        char numBuf[8];
        snprintf(numBuf, sizeof(numBuf), "%d", i + 1);
        ImVec2 tsz = font->CalcTextSizeA(numSize, FLT_MAX, 0.0f, numBuf);
        float cx = (r.x0 + r.x1) * 0.5f;
        float cy = (r.y0 + r.y1) * 0.5f - 1.5f;
        draw->AddText(font, numSize,
                      ImVec2(left + cx * sx - tsz.x * 0.5f, top + cy * sy - tsz.y * 0.5f),
                      txt, numBuf);

        // Tiny vector padlock on locked worlds.
        if (!item.unlocked)
        {
            ImU32 lockCol = active ? IM_COL32(60, 40, 10, 220) : IM_COL32(185, 195, 215, 190);
            DrawMiniPadlock(draw, left + (r.x1 - 7.5f) * sx, top + (r.y0 + 7.5f) * sy, 0.85f * sy, lockCol);
        }
    }

    // ---- 2. Floating world title caption above the bar (on hover or briefly after jumping) ----
    int captionIdx = -1;
    float captionAnchorX = kBarCenterX;
    float captionAlpha = 0.0f;

    if (hit.kind == HitKind::Pill && hit.index >= 0 && hit.index < count)
    {
        captionIdx = hit.index;
        const Rect& r = L.pills[size_t(hit.index)];
        captionAnchorX = (r.x0 + r.x1) * 0.5f;
        captionAlpha = 1.0f;
    }
    else if (hit.kind == HitKind::PrevBtn && curArea > 0)
    {
        captionIdx = curArea - 1;
        captionAnchorX = (L.prevBtn.x0 + L.prevBtn.x1) * 0.5f;
        captionAlpha = 1.0f;
    }
    else if (hit.kind == HitKind::NextBtn && curArea + 1 < count)
    {
        captionIdx = curArea + 1;
        captionAnchorX = (L.nextBtn.x0 + L.nextBtn.x1) * 0.5f;
        captionAlpha = 1.0f;
    }
    else if (lastJumpMs != 0)
    {
        uint64_t age = peggle2::plat::TickMs() - lastJumpMs;
        constexpr uint64_t kHoldMs = 1350, kFadeMs = 450;
        if (age < kHoldMs + kFadeMs)
        {
            captionIdx = curArea;
            const Rect& r = L.pills[size_t(curArea)];
            captionAnchorX = (r.x0 + r.x1) * 0.5f;
            captionAlpha = age <= kHoldMs ? 1.0f : 1.0f - float(age - kHoldMs) / float(kFadeMs);
        }
    }

    if (captionIdx >= 0 && captionIdx < count && captionAlpha > 0.01f)
    {
        const AreaItem& item = items[size_t(captionIdx)];
        char label[256];
        snprintf(label, sizeof(label), "%d/%d  %s%s", captionIdx + 1, count, item.title.c_str(),
                 item.unlocked ? "" : "  (Locked)");
        float capFontSize = std::max(13.0f, fontBase * 0.90f);
        ImVec2 tsz = font->CalcTextSizeA(capFontSize, FLT_MAX, 0.0f, label);
        float padX = 12.0f * sx, padY = 5.0f * sy;
        float boxW = tsz.x + padX * 2.0f;
        float boxH = tsz.y + padY * 2.0f;
        float cxPx = left + captionAnchorX * sx;
        float minCx = left + 275.0f * sx + boxW * 0.5f;
        float maxCx = left + 1005.0f * sx - boxW * 0.5f;
        if (minCx <= maxCx) cxPx = std::clamp(cxPx, minCx, maxCx);
        float by1 = top + (kBarTop - 7.0f) * sy;
        float by0 = by1 - boxH;
        float bx0 = cxPx - boxW * 0.5f;
        float bx1 = cxPx + boxW * 0.5f;

        draw->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1),
                            WithAlpha(IM_COL32(14, 19, 31, 232), captionAlpha), 8.0f * sy);
        draw->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1),
                      WithAlpha(item.accentColor, 0.85f * captionAlpha), 8.0f * sy, 0, 1.4f * sy);
        draw->AddText(font, capFontSize, ImVec2(bx0 + padX, by0 + padY),
                      WithAlpha(IM_COL32(246, 248, 255, 255), captionAlpha), label);
    }
}
