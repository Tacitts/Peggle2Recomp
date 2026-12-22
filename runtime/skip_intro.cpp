// skip_intro (settings): boot straight to the main menu.
//
// The boot states (state controllers: slot 7 = enter, slot 8 = exit) are Init (0x82242FE0 enter;
// shows the splash, plays video\wordmark_bjorn_sound.bk2 and loads), the save-icon notice, and
// Title (0x822574D8 enter, 0x82257780 exit; the "Play" screen, which needs a controller press:
// that press decides who is playing). With skip_intro:
//   - the app's byte +2254 ("play the intro video") is cleared when Init starts: InitScene
//     (0x821EE1B0) then creates no video, and Init's ready check (0x82242EF0) stops waiting for
//     one, so the boot moves on as soon as loading is done. The game supports this path itself.
//   - on the title, A is pulsed (input.cpp) until the title exits;
//   - until then the renderer shows black (render.cpp), so the first screen is the main menu.
#include "runtime.h"
#include "platform.h"
#include "settings.h"

#include <atomic>

namespace
{
    enum class Boot { Starting, Skipping, Done };
    std::atomic<Boot> g_boot{ Boot::Starting };
    std::atomic<uint64_t> g_skipStart{ 0 }, g_titleStart{ 0 };
    std::atomic<uint64_t> g_titleEntered{ 0 };   // when the title screen came up (title-art capture)
    std::atomic<uint8_t> g_savedPlayVideos{ 1 };  // app+2254 gates ALL videos/cutscenes; restore after Init
    constexpr uint32_t kAppGlobal = 0x82D8D748;   // the app object (also read by 0x821EE1B0)
}

PPC_FUNC_IMPL(__imp__sub_82242FE0);
PPC_FUNC(sub_82242FE0)   // Init: enter
{
    // Not in the title-art capture run (settings_overlay.cpp): it needs the title screen itself.
    if (g_boot.load() == Boot::Starting && GetSettings().skipIntro && !getenv("PEGGLE2_CAPTURE_TITLE"))
    {
        g_boot = Boot::Skipping;
        g_skipStart = peggle2::plat::TickMs();
        if (uint32_t app = Load32(kAppGlobal))
        {
            g_savedPlayVideos = Load8(app + 2254);
            Store8(app + 2254, 0);   // suppress the boot splash video only; restored on Title enter
        }
        Log("[intro] skipping the intro");
    }
    __imp__sub_82242FE0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82256DF8);
PPC_FUNC(sub_82256DF8)   // Save-icon notice: enter
{
    uint32_t self = ctx.r3.u32;
    __imp__sub_82256DF8(ctx, base);
    if (g_boot.load() == Boot::Skipping)
    {
        // Transition predicate (0x8226B0A4) requires start != 0 and unsigned (now - start) > 4000.
        // Backdating with unsigned 64-bit wrap-around satisfies both on the very first frame.
        uint64_t t = Load64(self + 16);
        uint64_t back = t - 5000ull;
        if (back == 0) back = ~0ull;
        Store64(self + 16, back);
    }
}

PPC_FUNC_IMPL(__imp__sub_822574D8);
PPC_FUNC(sub_822574D8)   // Title: enter
{
    if (g_boot.load() == Boot::Skipping)
    {
        if (uint32_t app = Load32(kAppGlobal)) Store8(app + 2254, g_savedPlayVideos.load());
        g_titleStart = peggle2::plat::TickMs();
    }
    g_titleEntered = peggle2::plat::TickMs();
    Log("[intro] title screen");
    __imp__sub_822574D8(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82257780);
PPC_FUNC(sub_82257780)   // Title: exit
{
    if (g_boot.exchange(Boot::Done) == Boot::Skipping)
        Log("[intro] main menu reached after %llu ms", (unsigned long long)(peggle2::plat::TickMs() - g_skipStart.load()));
    __imp__sub_82257780(ctx, base);
}

static bool StillSkipping()
{
    if (g_boot.load() != Boot::Skipping) return false;
    if (peggle2::plat::TickMs() - g_skipStart.load() > 60000) { g_boot = Boot::Done; Log("[intro] skip gave up after 60 s"); return false; }
    return true;
}

// A held right now (input.cpp): on the title, 25 ms out of every 50 ms so it catches the first
// frame the title screen accepts input during turbo-paced skip_intro.
bool IntroSkipPressingA()
{
    if (!StillSkipping() || !g_titleStart.load()) return false;
    return (peggle2::plat::TickMs() - g_titleStart.load()) % 50 < 25;
}

// peggle2::plat::TickMs() when the title screen came up, 0 before (render.cpp: the title-art capture).
uint64_t TitleScreenSince() { return g_titleEntered.load(); }

// Show black instead of the boot screens (render.cpp).
bool IntroSkipHidingScreen() { return StillSkipping(); }
