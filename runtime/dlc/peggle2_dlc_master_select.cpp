// Peggle 2: Windy and Jimmy on the single-player "Select a Master" screen (peggle2_dlc_master_select;
// docs/peggle2-notes.md, "Select a Master with seven masters").
//
// The screen (SingleplayerMasterSelectScene; it opens when a level that was beaten is chosen again) makes one button
// per master of the game's list and one random button, and places them from its layout (MasterSelectLayout in
// PACKAGES/LAYOUTS.RTON): button i of the first `main row count` at mainRowOrigin + i * mainRowStep, the others at
// altRowOrigin + (i - count) * altRowStep. The Xbox 360 executable takes the count as "all buttons but the last"
// once, in a static (the placing function at 0x82 1F8AB0: `static int n = buttons - 1`), and its layout has
// altRowStep = (0, 0): five masters in a row, the random button alone under them. With seven masters the row runs
// off the screen.
//
// The PS4 gives each button a row and a column when it makes them (its constructor fn_2697F0: the row goes up and
// the column back to 0 at the master named "Fairy", the random button follows in that row), and its layout has
// altRowOrigin = (565, 1163), altRowStep = (465, 0) where the 360's has (1255, 1163), (0, 0): five masters above,
// Windy, Jimmy and the random button below, half a step in.
//
// Here, when the screen has more than six buttons: the static count is set to five before the placing function
// reads it, and the layout object gets the PS4's two values. (The buttons' pictures are the archive's:
// tools/ps4_dlc/build_mod.py --content ...,select. Without them the game draws Bjorn's for a master it has none
// for.)
//
// The side picture of a master is an animation with labels per costume (1_in, 1_idle, 1_out, 1_locked_in, ...),
// played through a state machine of 32 states: the 360 makes the states of four costumes, the PS4 (64 states) of
// six. tools/costume_states.py changes the three recompiled functions concerned so that the fifth and the sixth
// costume get their unlocked states in the room that is left; peggle2_costume_count below is the loop count it
// asks for: 6 when the archive has the PS4's animations (they come with Windy's, same build step), else the
// 360's 4, whose animations have no labels for more.
//
// (Game functions are named through their __imp__ symbols and addresses are written with a shift: tools/
// direct_calls.py reads every other 82xxxxxx word in the sources as a hooked function.)
#include <cstdint>

#include "dlc/peggle2_dlc_game.h"

REXCVAR_DECLARE(bool, peggle2_dlc_log);
REXCVAR_DEFINE_BOOL(peggle2_dlc_master_select, true, "Peggle2 DLC",
                    "The single-player Select a Master screen with more than five masters as on the PS4: five in "
                    "the row, the others and the random button in a second row. Off: the Xbox 360's one row");

extern "C" {
REX_FUNC(__imp__sub_821F8AB0);  // SingleplayerMasterSelectScene: place the buttons (r3 this)
REX_FUNC(__imp__sub_82163B08);  // is the layout reference set (r3 reference)
REX_FUNC(__imp__sub_821F96B0);  // reference -> MasterSelectLayout
REX_FUNC(__imp__sub_821F8390);  // register costume states (costumes 1..4)
REX_FUNC(__imp__sub_821F8D78);  // get master side-picture widget
REX_FUNC(__imp__sub_821F9498);  // is current master locked
REX_FUNC(__imp__sub_821F95A0);  // turn off costume picture state
REX_FUNC(__imp__sub_821F9618);  // turn on chosen costume picture state
REX_FUNC(__imp__sub_8222B5D8);  // state map operator[]
REX_FUNC(__imp__sub_82191080);  // assign label string to state entry
REX_FUNC(__imp__sub_8222A818);  // add transition (sm, from, to, via)
REX_FUNC(__imp__sub_8222AA38);  // set bitset state flag (sm+48, state, on)
REX_FUNC(__imp__sub_8222AD10);  // refresh state machine (sm+48, 0)
REX_FUNC(__imp__sub_8225D5D0);  // play costume preview sound
}

namespace {

bool MasterSelectOn() {
  static const bool on = REXCVAR_GET(peggle2_dlc_master_select) && MagicalMastersSessionActive();
  return on;
}

constexpr uint32_t kStatics = 0x416C8000u << 1;        // 0x82 D90000: the base its statics are addressed from
constexpr uint32_t kMainRowCount = kStatics + 10132;   // static int: buttons in the first row
constexpr uint32_t kMainRowGuard = kStatics + 10136;   // bit 0: the static is initialised
constexpr uint32_t kSceneLayout = 160;                 // the scene's reference to its layout
constexpr uint32_t kSceneButtons = 388;                // size of its map of buttons (masters + the random one)
constexpr uint32_t kLayoutAltRowOrigin = 36;           // Point (x, y)   [the layout's property list, 0x82 1F6AC0]
constexpr uint32_t kLayoutAltRowStep = 44;
constexpr uint32_t kFirstRow = 5;
constexpr int32_t kPs4AltRowOrigin[2] = {565, 1163};   // the PS4's LAYOUTS.RTON
constexpr int32_t kPs4AltRowStep[2] = {465, 0};

}  // namespace

// Called from the recompiled sub_821F8390 (0x82 1F8390: the states of a master's side picture) for its loop count.
// The registers the function has loaded at that point are kept.
extern "C" uint32_t peggle2_costume_count(PPCContext* context, uint8_t* base) {
  if (!MasterSelectOn()) return 4;
  PPCContext& ctx = *context;
  const peggle2::dlc::Guest g{ctx, base};
  const PPCRegister saved[] = {ctx.r3, ctx.r4, ctx.r5, ctx.r6, ctx.r7, ctx.r8, ctx.r9, ctx.r10};
  const uint64_t lr = ctx.lr;
  const bool six = peggle2::dlc::HasResource(g, __imp__sub_82168D48, "POPANIM_MASTERS_WENDY_MASTER_SELECT_COSTUMES");
  PPCRegister* const back[] = {&ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10};
  for (int i = 0; i < 8; ++i) *back[i] = saved[i];
  ctx.lr = lr;
  static bool logged = false;
  if (!logged) {
    logged = true;
    REXLOG_INFO("[dlc] master select: costume pictures with states for {} costumes{}", six ? 6 : 4,
                six ? "" : " (the archive has no POPANIM_MASTERS_WENDY_MASTER_SELECT_COSTUMES)");
  }
  return six ? 6 : 4;
}

// Register unlocked states 25..30 for costumes 5 (Garden) & 6 (Spooky) without exceeding std::bitset<32>.
REX_HOOK_RAW(sub_821F8390) {
  const uint32_t self = ctx.r3.u32, arg4 = ctx.r4.u32, arg5 = ctx.r5.u32;
  const uint64_t lr = ctx.lr;
  __imp__sub_821F8390(ctx, base);
  if (!MasterSelectOn() || !peggle2::dlc::Guest::Plausible(self)) return;
  if (peggle2_costume_count(&ctx, base) < 6) return;

  const peggle2::dlc::Guest g{ctx, base};
  const uint32_t obj = g.Call(__imp__sub_821F8D78, {self, arg4, arg5});
  if (peggle2::dlc::Guest::Plausible(obj)) {
    const uint32_t sm = obj + 480;
    const uint32_t stateMap = sm + 16;
    struct ExtraCostume { uint32_t inId, idleId, outId; const char* sIn; const char* sIdle; const char* sOut; };
    static constexpr ExtraCostume kExtra[2] = {
        {25, 26, 27, "5_in", "5_idle", "5_out"},
        {28, 29, 30, "6_in", "6_idle", "6_out"},
    };
    for (const auto& ec : kExtra) {
      peggle2::dlc::Frame frame(g, 256);
      peggle2::dlc::GuestString strIn(g, frame, ec.sIn);
      peggle2::dlc::GuestString strIdle(g, frame, ec.sIdle);
      peggle2::dlc::GuestString strOut(g, frame, ec.sOut);
      const uint32_t keySlot = frame.Alloc(4);
      auto addState = [&](uint32_t id, uint32_t strAddr, uint8_t b8, uint8_t b9) {
        g.set32(keySlot, id);
        const uint32_t ent = g.Call(__imp__sub_8222B5D8, {stateMap, keySlot});
        if (!peggle2::dlc::Guest::Plausible(ent)) return;
        g.set32(ent + 0, id);
        g.set32(ent + 4, 1);
        g.set8(ent + 8, b8);
        g.set8(ent + 9, b9);
        g.Call(__imp__sub_82191080, {ent + 12, strAddr});
      };
      addState(ec.inId, strIn.address(), 0, 1);
      addState(ec.idleId, strIdle.address(), 1, 0);
      addState(ec.outId, strOut.address(), 0, 1);
      g.Call(__imp__sub_8222A818, {sm, 0, ec.idleId, ec.inId});
      g.Call(__imp__sub_8222A818, {sm, ec.idleId, 0, ec.outId});
    }
  }
  ctx.lr = lr;
}

// Turn off costume picture state: map costume 5/6 (indices 4/5) to states 26/29 (locked = 5) inside bitset<32>.
REX_HOOK_RAW(sub_821F95A0) {
  const uint32_t costumeIdx = ctx.r5.u32;
  if (!MasterSelectOn() || costumeIdx < 4) {
    __imp__sub_821F95A0(ctx, base);
    return;
  }
  const uint64_t lr = ctx.lr;
  const peggle2::dlc::Guest g{ctx, base};
  const uint32_t obj = g.Call(__imp__sub_821F8D78, {ctx.r3.u32, ctx.r4.u32, costumeIdx});
  if (peggle2::dlc::Guest::Plausible(obj)) {
    const uint32_t smFlag = obj + 528;
    const uint32_t idle = (costumeIdx == 4) ? 26u : 29u;
    g.Call(__imp__sub_8222AA38, {smFlag, 5u, 0u});
    g.Call(__imp__sub_8222AA38, {smFlag, idle, 0u});
    g.Call(__imp__sub_8222AD10, {smFlag, 0u});
  }
  ctx.lr = lr;
}

// Turn on chosen costume picture state: map costume 5/6 (indices 4/5) to states 26/29 (locked = 5) inside bitset<32>.
REX_HOOK_RAW(sub_821F9618) {
  const uint32_t self = ctx.r3.u32;
  if (!MasterSelectOn() || !peggle2::dlc::Guest::Plausible(self)) {
    __imp__sub_821F9618(ctx, base);
    return;
  }
  const peggle2::dlc::Guest g{ctx, base};
  const uint32_t costumeIdx = g.u32(self + 632);
  if (costumeIdx < 4) {
    __imp__sub_821F9618(ctx, base);
    return;
  }
  const uint64_t lr = ctx.lr;
  const uint32_t obj = g.Call(__imp__sub_821F8D78, {self, ctx.r4.u32, ctx.r5.u32});
  if (peggle2::dlc::Guest::Plausible(obj)) {
    const uint32_t smFlag = obj + 528;
    const uint32_t idle = (costumeIdx == 4) ? 26u : 29u;
    const bool locked = (g.Call(__imp__sub_821F9498, {self}) & 0xFFu) != 0;
    if (locked) g.Call(__imp__sub_8222AA38, {smFlag, 5u, 1u});
    g.Call(__imp__sub_8222AA38, {smFlag, idle, 1u});
    const uint32_t audio = g.Call(__imp__sub_8225D5D0, {g.u32(self + 152), 0x828F932Cu});
    if (peggle2::dlc::Guest::Plausible(audio))
      g.Virtual(audio, 8, {0x820D9140u});
  }
  ctx.lr = lr;
}

REX_HOOK_RAW(sub_821F8AB0) {
  const bool on = MasterSelectOn();
  const uint32_t self = ctx.r3.u32;
  if (on && peggle2::dlc::Guest::Plausible(self)) {
    const peggle2::dlc::Guest g{ctx, base};
    const uint32_t buttons = g.u32(self + kSceneButtons);
    if (buttons > kFirstRow + 1 && buttons <= 16) {
      g.set32(kMainRowCount, kFirstRow);
      g.set32(kMainRowGuard, g.u32(kMainRowGuard) | 1);
      const uint64_t lr = ctx.lr;
      if (g.Call(__imp__sub_82163B08, {self + kSceneLayout}) & 0xFF) {
        const uint32_t layout = g.Call(__imp__sub_821F96B0, {self + kSceneLayout});
        if (peggle2::dlc::Guest::Plausible(layout)) {
          static bool logged = false;
          if (!logged) {
            logged = true;
            REXLOG_INFO("[dlc] master select: {} buttons; five in the first row, the layout's second row "
                        "({}, {}) step ({}, {}) set to the PS4's ({}, {}) step ({}, {})", buttons,
                        g.i32(layout + kLayoutAltRowOrigin), g.i32(layout + kLayoutAltRowOrigin + 4),
                        g.i32(layout + kLayoutAltRowStep), g.i32(layout + kLayoutAltRowStep + 4),
                        kPs4AltRowOrigin[0], kPs4AltRowOrigin[1], kPs4AltRowStep[0], kPs4AltRowStep[1]);
          }
          g.set32(layout + kLayoutAltRowOrigin, uint32_t(kPs4AltRowOrigin[0]));
          g.set32(layout + kLayoutAltRowOrigin + 4, uint32_t(kPs4AltRowOrigin[1]));
          g.set32(layout + kLayoutAltRowStep, uint32_t(kPs4AltRowStep[0]));
          g.set32(layout + kLayoutAltRowStep + 4, uint32_t(kPs4AltRowStep[1]));
        }
      }
      ctx.lr = lr;
      ctx.r3.u64 = self;
    }
  }
  __imp__sub_821F8AB0(ctx, base);
  if (on && REXCVAR_GET(peggle2_dlc_log)) {
    static int shown = 0;
    if (shown < 6) {
      ++shown;
      const peggle2::dlc::Guest g{ctx, base};
      REXLOG_INFO("[dlc] master select: placed; {} buttons, first row count {}, guard {:08X}",
                  peggle2::dlc::Guest::Plausible(self) ? g.u32(self + kSceneButtons) : 0, g.i32(kMainRowCount),
                  g.u32(kMainRowGuard));
    }
  }
}
