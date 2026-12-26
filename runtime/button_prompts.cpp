// Device-aware prompts for PopAnim sprites, direct graphics draws and English instructions.
// Custom PNGs take precedence over the embedded keyboard art, native Xbox sprites
// and generated controller symbols. The guest owns the resulting DeviceImages.
#include "button_prompts.h"
#include "achievements.h"
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "mouse_aim.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "imstb_truetype.h"
#include "font_roboto_medium.inc"
#include "prompt_keys_xelu.inc"

// Original guest functions invoked via __imp__ (keeps direct_calls intact and CI-compatible).
PPC_FUNC_IMPL(__imp__sub_8218DA98);   // TextEntry::RebuildWrappedText
PPC_FUNC_IMPL(__imp__sub_8218DF10);   // GameAnim::DrawTextLabel
PPC_FUNC_IMPL(__imp__sub_8218EF20);   // GameAnim::PopAnimImageDraw
PPC_FUNC_IMPL(__imp__sub_8218E910);   // GameAnim::DrawReplacementImage
PPC_FUNC_IMPL(__imp__sub_823C1568);   // Sexy::Graphics::DrawImage(g, img, x, y)
PPC_FUNC_IMPL(__imp__sub_82369B48);   // operator new(size)
PPC_FUNC_IMPL(__imp__sub_823D1F50);   // Sexy::DeviceImage::DeviceImage()
PPC_FUNC_IMPL(__imp__sub_82462250);   // Sexy::MemoryImage::SetImageMode(hasTrans, hasAlpha)
PPC_FUNC_IMPL(__imp__sub_823CC748);   // Sexy::DeviceImage::Create(w, h)
PPC_FUNC_IMPL(__imp__sub_823CC808);   // Sexy::DeviceImage::GetBits()
PPC_FUNC_IMPL(__imp__sub_823CC798);   // Sexy::DeviceImage::BitsChanged()
PPC_FUNC_IMPL(__imp__sub_8236D6A0);   // std::string::string(const char*)
PPC_FUNC_IMPL(__imp__sub_82382BB8);   // std::string::~string()
PPC_FUNC_IMPL(__imp__sub_8215F300);   // ResourceManager::GetImageRef(outRef, mgr, nameStr, flag)
PPC_FUNC_IMPL(__imp__sub_82399DC0);   // GetGlobalResourceManager()
PPC_FUNC_IMPL(__imp__sub_8214F248);   // ResourceManager::ResolveRef(mgr, ref)
PPC_FUNC_IMPL(__imp__sub_82153480);   // IsValidImage(ptr)
PPC_FUNC_IMPL(__imp__sub_8214FC30);   // ResourceRef::Release(ref, flag)

namespace
{
    constexpr uint32_t kAppGlobalPtr = 0x82D8D748u;

    // Store the source slot, not yesterday's controller family. A replacement
    // or assignment change invalidates this selection before the next input.
    constexpr int kHostActivity = 8;
    constexpr int kMouseActivity = -2; // Keyboard help text, mouse glyphs for supported actions.
    std::atomic<int> g_lastDevice[2]{ { -1 }, { -1 } };

    bool IsShortcutKey(int vk)
    {
        if (vk <= 0) return false;
        const InputSettings& s = GetInputSettings();
        for (int i = 0; i < kShortcutCount; ++i)
            if (s.shortcuts[i] == vk) return true;
        return false;
    }

    int KeyPlayerForVk(int vk)
    {
        const InputSettings& s = GetInputSettings();
        for (int col = 0; col < 2; ++col)
        {
            const uint32_t bit = kInputKeyboard1 << col;
            for (const auto& row : s.keys)
            {
                if (row[col] != vk) continue;
                if (s.p1Inputs & bit) return 0;
                if (MouseDuelSessionActive() && (s.p2Inputs & bit)) return 1;
            }
        }
        return -1;
    }

    int PlayerConnectedControllerDevice(int player)
    {
        const InputSettings& s = GetInputSettings();
        uint32_t mask = (player == 1) ? s.p2Inputs : s.p1Inputs;
        for (int i = 0; i < 2; ++i)
        {
            if (!(mask & (kInputController1 << i))) continue;
            int dev = HostControllerPromptDevice(i);
            if (dev >= 0) return dev;
        }
        return -1;
    }

    enum class PromptAction : uint8_t
    {
        None = 0,
        A, B, X, Y,
        Start, Back,
        LB, RB, LT, RT,
        DPadU, DPadD, DPadL, DPadR,
        LStickU, LStickD, LStickL, LStickR,
        RStickU, RStickD, RStickL, RStickR,
    };

    enum class PromptRole : uint8_t
    {
        Neutral = 0,
        GreenA,
        RedB,
        BlueX,
        YellowY,
    };

    enum class ArrowDir : uint8_t
    {
        None = 0,
        Up, Down, Left, Right,
    };

    enum class Lesson { None, Controller, Detail, NudgeOk };

    struct SpriteInfo
    {
        PromptAction action = PromptAction::None;
        PromptRole role = PromptRole::Neutral;
        int player = 0;
        bool pressed = false;
        bool checked = false;
        bool dialogue = false;
        bool speechBubbleBg = false;
        bool highRes = false;
        bool lobbySettings = false;
        Lesson lesson = Lesson::None;
        int insetDirection = 0; // +1 for left Back, -1 for right Select
    };

    PromptRole RoleForAction(PromptAction a)
    {
        switch (a)
        {
        case PromptAction::A: return PromptRole::GreenA;
        case PromptAction::B: return PromptRole::RedB;
        case PromptAction::X: return PromptRole::BlueX;
        case PromptAction::Y: return PromptRole::YellowY;
        default:              return PromptRole::Neutral;
        }
    }

    // Returns bit index 0..15 in Settings::buttonMap, or -1 for analog axes/triggers.
    int GuestButtonBitForAction(PromptAction a)
    {
        switch (a)
        {
        case PromptAction::DPadU: return 0;
        case PromptAction::DPadD: return 1;
        case PromptAction::DPadL: return 2;
        case PromptAction::DPadR: return 3;
        case PromptAction::Start: return 4;
        case PromptAction::Back:  return 5;
        case PromptAction::LB:    return 8;
        case PromptAction::RB:    return 9;
        case PromptAction::A:     return 12;
        case PromptAction::B:     return 13;
        case PromptAction::X:     return 14;
        case PromptAction::Y:     return 15;
        default:                  return -1;
        }
    }

    // Returns row index 0..23 in Settings::keys / kKeyControls, or -1.
    int KeyRowForAction(PromptAction a)
    {
        switch (a)
        {
        case PromptAction::DPadU:   return 0;
        case PromptAction::DPadD:   return 1;
        case PromptAction::DPadL:   return 2;
        case PromptAction::DPadR:   return 3;
        case PromptAction::Start:   return 4;
        case PromptAction::Back:    return 5;
        case PromptAction::LB:      return 8;
        case PromptAction::RB:      return 9;
        case PromptAction::A:       return 10;
        case PromptAction::B:       return 11;
        case PromptAction::X:       return 12;
        case PromptAction::Y:       return 13;
        case PromptAction::LStickL: return 14;
        case PromptAction::LStickR: return 15;
        case PromptAction::LStickU: return 16;
        case PromptAction::LStickD: return 17;
        case PromptAction::RStickL: return 18;
        case PromptAction::RStickR: return 19;
        case PromptAction::RStickU: return 20;
        case PromptAction::RStickD: return 21;
        case PromptAction::LT:      return 22;
        case PromptAction::RT:      return 23;
        default:                    return -1;
        }
    }

    const char* NativeGamepadResourceForBit(int hostBit)
    {
        switch (hostBit)
        {
        case 0:  return "IMAGE_GAMEPAD_DPADU";
        case 1:  return "IMAGE_GAMEPAD_DPADD";
        case 2:  return "IMAGE_GAMEPAD_DPADL";
        case 3:  return "IMAGE_GAMEPAD_DPADR";
        case 4:  return "IMAGE_GAMEPAD_START";
        case 5:  return "IMAGE_GAMEPAD_BACK";
        case 8:  return "IMAGE_GAMEPAD_WHITE";
        case 9:  return "IMAGE_GAMEPAD_BLACK";
        case 12: return "IMAGE_GAMEPAD_A";
        case 13: return "IMAGE_GAMEPAD_B";
        case 14: return "IMAGE_GAMEPAD_X";
        case 15: return "IMAGE_GAMEPAD_Y";
        default: return nullptr; // 6=LS, 7=RS handled procedurally
        }
    }

    const char* XboxBadgeLabelForBit(int hostBit)
    {
        switch (hostBit)
        {
        case 0:  return "UP";
        case 1:  return "DN";
        case 2:  return "LT";
        case 3:  return "RT";
        case 4:  return "START";
        case 5:  return "BACK";
        case 6:  return "LS";
        case 7:  return "RS";
        case 8:  return "LB";
        case 9:  return "RB";
        case 12: return "A";
        case 13: return "B";
        case 14: return "X";
        case 15: return "Y";
        default: return "-";
        }
    }

    int ResolveBoundVk(PromptAction action, int player)
    {
        int row = KeyRowForAction(action);
        if (row < 0 || row >= kKeyControlCount) return 0;
        const InputSettings& s = GetInputSettings();
        uint32_t mask = (player == 1) ? s.p2Inputs : s.p1Inputs;
        bool hasCol0 = (mask & kInputKeyboard1) != 0;
        bool hasCol1 = (mask & kInputKeyboard2) != 0;

        // Never advertise a key assigned to the other player or consumed as a shortcut.
        if (hasCol0 && s.keys[row][0] > 0 && !IsShortcutKey(s.keys[row][0])) return s.keys[row][0];
        if (hasCol1 && s.keys[row][1] > 0 && !IsShortcutKey(s.keys[row][1])) return s.keys[row][1];
        return 0;
    }

    ArrowDir ArrowForVk(int vk)
    {
        switch (vk)
        {
        case VK_UP:    return ArrowDir::Up;
        case VK_DOWN:  return ArrowDir::Down;
        case VK_LEFT:  return ArrowDir::Left;
        case VK_RIGHT: return ArrowDir::Right;
        default:       return ArrowDir::None;
        }
    }

    // ---- Guest memory & calling helpers (same pattern as area_nav.cpp) ----
    bool PlausibleGuest(uint32_t a)
    {
        return (a >= 0x40000000u && a < 0x7FC00000u) || (a >= 0x82000000u && a < 0x90000000u);
    }

    float LoadFloat(uint32_t a)
    {
        uint32_t u = Load32(a);
        float f;
        memcpy(&f, &u, sizeof(f));
        return f;
    }

    void StoreFloat(uint32_t a, float f)
    {
        uint32_t u;
        memcpy(&u, &f, sizeof(u));
        Store32(a, u);
    }

    struct ScopedGuestFrame
    {
        PPCContext& ctx;
        uint32_t savedSp;
        uint64_t savedLr;
        uint32_t allocPtr;
        uint32_t endPtr;

        ScopedGuestFrame(PPCContext& c, uint32_t bytes = 256)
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

    // Read MSVC 2010 SSO std::string at `addr` (+0 inline[16] or ptr, +16 size, +20 cap).
    std::string ReadGuestStdString(uint32_t addr)
    {
        if (!PlausibleGuest(addr)) return {};
        uint32_t size = Load32(addr + 16);
        uint32_t cap = Load32(addr + 20);
        if (size == 0 || size > 512 || cap < size || cap > 4096) return {};
        uint32_t dataPtr = (cap >= 16) ? Load32(addr) : addr;
        if (!PlausibleGuest(dataPtr)) return {};
        std::string out(size, '\0');
        memcpy(out.data(), GuestPtr(dataPtr), size);
        return out;
    }

    std::string ToLowerAscii(std::string s)
    {
        for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    bool Contains(const std::string& haystack, const char* needle)
    {
        return haystack.find(needle) != std::string::npos;
    }

    bool EndsWith(const std::string& s, const char* suf)
    {
        size_t n = strlen(suf);
        return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
    }

    // ---- Sprite Classification ----
    SpriteInfo ClassifyPathAndAnim(const std::string& rawPath, const std::string& rawContext, int w, int h)
    {
        SpriteInfo info;
        info.checked = true;

        std::string path = ToLowerAscii(rawPath);
        for (char& c : path) if (c == '\\') c = '/';
        // The game composites the lesson pad from a base and many glow, arrow and stick layers.
        if (Contains(path, "tutorial/backgrounds/backgrounds_"))
        {
            auto id = path.substr(path.rfind("backgrounds_") + 12);
            if (id == "990x695") info.lesson = Lesson::Controller;
            else if (id == "562x471" || id == "562x471_2")
            {
                info.lesson = Lesson::NudgeOk;
                info.pressed = (id == "562x471_2");
            }
            else if (id.rfind("445x290", 0) == 0 || id == "68x68" || id == "328x140" ||
                     id == "21x34" || id == "454x288" || id == "282x88" || id == "205x128" ||
                     id == "266x60" || id == "29x47" || id == "24x39" || id == "178x178" ||
                     id == "228x228" || id == "303x303" || id == "410x410" || id == "18x28" ||
                     id == "417x244" || id == "30x49" || id == "38x63" || id == "19x30" ||
                     id == "712x421" || id == "270x85" || id == "388x234" ||
                     id == "305x180" || id == "305x180_2")
                info.lesson = Lesson::Detail;
        }
        if (Contains(path, "multiplayer_lobby_presstocontinuebutton"))
        {
            // Four successive frames of the expanding Start icon.
            if (w == 21 || w == 31 || w == 45 || w == 66) info.action = PromptAction::Start;
            return info;
        }
        if (Contains(path, "speechbubble/bubble"))
        {
            info.speechBubbleBg = true;
            return info;
        }
        // Prompt button icons are compact (26x26 up to ~64x62). Reject wide pill backgrounds,
        // dialog frames, banners, and labels outright.
        if (w < 16 || h < 16 || w > 96 || h > 96) return info;

        std::string ctx = ToLowerAscii(rawContext);
        info.dialogue = Contains(path, "speechbubble") || Contains(ctx, "speechbubble") ||
                        Contains(path, "tutorial/backgrounds/");

        std::string stem = path;
        size_t dot = stem.find_last_of('.');
        size_t slash = stem.find_last_of('/');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
            stem.resize(dot);

        if (Contains(path, "player2") || Contains(ctx, "player2"))
            info.player = 1;

        if ((EndsWith(stem, "_2") || EndsWith(stem, "_3")) && !Contains(stem, "control_button_x_204x198_2"))
            info.pressed = true;

        // 1. Direct gamepad icons: images/720/gamepad/<name>
        size_t gpPos = path.find("gamepad/");
        if (gpPos != std::string::npos)
        {
            std::string tail = stem.substr(gpPos + 8);

            if (tail == "a")             info.action = PromptAction::A;
            else if (tail == "b")        info.action = PromptAction::B;
            else if (tail == "x")        info.action = PromptAction::X;
            else if (tail == "y")        info.action = PromptAction::Y;
            else if (tail == "start")    info.action = PromptAction::Start;
            else if (tail == "back")     info.action = PromptAction::Back;
            else if (tail == "white")    info.action = PromptAction::LB;
            else if (tail == "black")    info.action = PromptAction::RB;
            else if (tail == "ltrig")    info.action = PromptAction::LT;
            else if (tail == "rtrig")    info.action = PromptAction::RT;
            else if (tail == "dpadu")    info.action = PromptAction::DPadU;
            else if (tail == "dpadd")    info.action = PromptAction::DPadD;
            else if (tail == "dpadl")    info.action = PromptAction::DPadL;
            else if (tail == "dpadr")    info.action = PromptAction::DPadR;
            else if (tail == "lthumbu")  info.action = PromptAction::LStickU;
            else if (tail == "lthumbd")  info.action = PromptAction::LStickD;
            else if (tail == "lthumbl")  info.action = PromptAction::LStickL;
            else if (tail == "lthumbr")  info.action = PromptAction::LStickR;
            else if (tail == "rthumbu")  info.action = PromptAction::RStickU;
            else if (tail == "rthumbd")  info.action = PromptAction::RStickD;
            else if (tail == "rthumbl")  info.action = PromptAction::RStickL;
            else if (tail == "rthumbr")  info.action = PromptAction::RStickR;
        }
        // 2. PopAnim UI button orbs (control_button_a/b/x/y, dialog_*button, optionshelp_*button, navbutton)
        else if (Contains(path, "multiplayer_lobby_advancedoptionsbutton") && w == 56 && h == 39)
        {
            info.action = PromptAction::RB;
            info.lobbySettings = true;
        }
        else if (Contains(path, "tutorial/backgrounds/backgrounds_204x198"))
        {
            if (EndsWith(stem, "_3") || EndsWith(stem, "_4"))
            {
                info.action = PromptAction::X;
                info.pressed = EndsWith(stem, "_4");
            }
            else
            {
                info.action = PromptAction::A;
                info.pressed = EndsWith(stem, "_2");
            }
            info.insetDirection = 1;
        }
        else if (Contains(path, "tutorial/backgrounds/backgrounds_204x199"))
        {
            info.action = PromptAction::Start;
            info.pressed = EndsWith(stem, "_2");
            info.insetDirection = 1;
        }
        else if (Contains(path, "control_button_a"))
        {
            // control_button_x.pam shares control_button_a_204x198 on one layer.
            info.action = Contains(ctx, "control_button_x") ? PromptAction::X : PromptAction::A;
            if (info.action == PromptAction::A) info.insetDirection = -1;
        }
        else if (Contains(path, "control_button_b"))
        {
            info.action = PromptAction::B;
            info.insetDirection = 1;
        }
        else if (Contains(path, "control_button_x"))
        {
            info.action = PromptAction::X;
        }
        else if (Contains(path, "control_button_y"))
        {
            info.action = PromptAction::Y;
        }
        else if (Contains(path, "abutton") || Contains(path, "speechbubble_204x198") ||
                 Contains(path, "pegparty_continue_button_204x198") ||
                 Contains(path, "pegparty_continue_button_139x135"))
        {
            info.action = PromptAction::A;
        }
        else if (Contains(path, "bbutton") || Contains(path, "navbutton/button"))
        {
            info.action = PromptAction::B;
        }
        else if (Contains(path, "xbutton"))
        {
            info.action = PromptAction::X;
        }
        else if (Contains(path, "ybutton"))
        {
            info.action = PromptAction::Y;
        }

        if (info.action != PromptAction::None)
            info.role = RoleForAction(info.action);
        return info;
    }

    // ---- Procedural Peggle-2-Styled Keycap & Xbox Badge Rasterizer ----
    struct FontState
    {
        bool initialized = false;
        bool valid = false;
        stbtt_fontinfo info{};

        void EnsureInit()
        {
            if (initialized) return;
            initialized = true;
            valid = stbtt_InitFont(&info, kRobotoMedium, stbtt_GetFontOffsetForIndex(kRobotoMedium, 0)) != 0;
        }
    };
    FontState g_font;

    struct Rgb { float r, g, b; };

    struct Palette
    {
        Rgb top;
        Rgb bottom;
        Rgb skirt;
        Rgb rim;
    };

    Palette PaletteForRole(PromptRole role, bool pressed)
    {
        Palette p{};
        switch (role)
        {
        case PromptRole::GreenA:
            p = { { 92, 214, 48 }, { 32, 134, 18 }, { 16, 76, 10 }, { 165, 248, 128 } };
            break;
        case PromptRole::RedB:
            p = { { 242, 78, 62 }, { 168, 24, 18 }, { 96, 12, 10 }, { 255, 160, 148 } };
            break;
        case PromptRole::BlueX:
            p = { { 66, 162, 255 }, { 22, 86, 198 }, { 12, 46, 118 }, { 162, 214, 255 } };
            break;
        case PromptRole::YellowY:
            p = { { 255, 214, 52 }, { 206, 134, 10 }, { 126, 76, 6 }, { 255, 242, 152 } };
            break;
        case PromptRole::Neutral:
        default:
            p = { { 114, 134, 162 }, { 56, 70, 92 }, { 28, 36, 50 }, { 184, 202, 224 } };
            break;
        }
        if (pressed)
        {
            auto lift = [](Rgb c) -> Rgb {
                return { std::min(255.0f, c.r + 28.0f), std::min(255.0f, c.g + 28.0f), std::min(255.0f, c.b + 28.0f) };
            };
            p.top = lift(p.top);
            p.bottom = lift(p.bottom);
        }
        return p;
    }

    float SdRoundedBox(float px, float py, float cx, float cy, float hx, float hy, float r)
    {
        float dx = std::fabs(px - cx) - (hx - r);
        float dy = std::fabs(py - cy) - (hy - r);
        float ox = std::max(dx, 0.0f);
        float oy = std::max(dy, 0.0f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - r;
    }

    float SdCircle(float px, float py, float cx, float cy, float r)
    {
        float dx = px - cx, dy = py - cy;
        return std::sqrt(dx * dx + dy * dy) - r;
    }

    float SdSegment(float px, float py, float ax, float ay, float bx, float by)
    {
        float pax = px - ax, pay = py - ay;
        float bax = bx - ax, bay = by - ay;
        float denom = bax * bax + bay * bay;
        float h = denom > 1e-6f ? std::clamp((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
        float dx = pax - bax * h, dy = pay - bay * h;
        return std::sqrt(dx * dx + dy * dy);
    }

    float SmoothStep(float e0, float e1, float x)
    {
        float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    void BlendOver(uint32_t& dstArgb, float sr, float sg, float sb, float sa)
    {
        if (sa <= 0.001f) return;
        float da = ((dstArgb >> 24) & 0xFF) / 255.0f;
        float dr = float((dstArgb >> 16) & 0xFF);
        float dg = float((dstArgb >> 8) & 0xFF);
        float db = float(dstArgb & 0xFF);

        float outA = sa + da * (1.0f - sa);
        if (outA <= 0.001f) { dstArgb = 0; return; }
        float invOutA = 1.0f / outA;
        float or_ = (sr * sa + dr * da * (1.0f - sa)) * invOutA;
        float og_ = (sg * sa + dg * da * (1.0f - sa)) * invOutA;
        float ob_ = (sb * sa + db * da * (1.0f - sa)) * invOutA;

        uint32_t a8 = uint32_t(std::clamp(std::lround(outA * 255.0f), 0l, 255l));
        uint32_t r8 = uint32_t(std::clamp(std::lround(or_), 0l, 255l));
        uint32_t g8 = uint32_t(std::clamp(std::lround(og_), 0l, 255l));
        uint32_t b8 = uint32_t(std::clamp(std::lround(ob_), 0l, 255l));
        dstArgb = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
    }

    // Draw a crisp bold vector arrow centered at (cx, cy) with size `sz`.
    void DrawVectorArrow(std::vector<uint32_t>& px, int w, int h, float cx, float cy, float sz, ArrowDir dir)
    {
        // Define arrow in canonical "Up" space [-1, 1], then rotate into target direction.
        auto toCanonical = [&](float x, float y, float& ux, float& uy) {
            float nx = (x - cx) / sz;
            float ny = (y - cy) / sz;
            switch (dir)
            {
            case ArrowDir::Up:    ux = nx;  uy = ny;  break;
            case ArrowDir::Down:  ux = -nx; uy = -ny; break;
            case ArrowDir::Left:  ux = ny;  uy = -nx; break;
            case ArrowDir::Right: ux = -ny; uy = nx;  break;
            default:              ux = nx;  uy = ny;  break;
            }
        };

        auto arrowSdf = [&](float x, float y) {
            float ux, uy;
            toCanonical(x, y, ux, uy);
            // Shaft from (0, 0.62) to (0, -0.35), head chevron from (-0.54, -0.02) -> (0, -0.60) -> (0.54, -0.02)
            float d1 = SdSegment(ux, uy, 0.0f, 0.60f, 0.0f, -0.46f) - 0.16f;
            float d2 = SdSegment(ux, uy, -0.52f, -0.04f, 0.0f, -0.58f) - 0.16f;
            float d3 = SdSegment(ux, uy, 0.52f, -0.04f, 0.0f, -0.58f) - 0.16f;
            return std::min(d1, std::min(d2, d3)) * sz;
        };

        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                float fx = x + 0.5f, fy = y + 0.5f;
                // Dark drop shadow / outline
                float dShad = arrowSdf(fx, fy - 3.5f);
                float aShad = 1.0f - SmoothStep(1.5f, 3.8f, dShad);
                if (aShad > 0.001f)
                    BlendOver(px[size_t(y) * w + x], 8.0f, 18.0f, 36.0f, aShad * 0.72f);

                float d = arrowSdf(fx, fy);
                float aOutline = 1.0f - SmoothStep(1.4f, 3.0f, d);
                if (aOutline > 0.001f)
                    BlendOver(px[size_t(y) * w + x], 10.0f, 22.0f, 44.0f, aOutline * 0.90f);

                float aFill = 1.0f - SmoothStep(-0.8f, 0.8f, d);
                if (aFill > 0.001f)
                    BlendOver(px[size_t(y) * w + x], 255.0f, 255.0f, 255.0f, aFill);
            }
        }
    }

    // Draw crisp sans-serif text centered at (cx, cy) fitting within (maxW, maxH).
    void DrawCenteredLabel(std::vector<uint32_t>& px, int w, int h, float cx, float cy,
                           float maxW, float maxH, const std::string& text,
                           float tr, float tg, float tb, bool drawOutline)
    {
        g_font.EnsureInit();
        if (!g_font.valid || text.empty()) return;

        int ascent = 0, descent = 0, lineGap = 0;
        stbtt_GetFontVMetrics(&g_font.info, &ascent, &descent, &lineGap);
        float emHeight = float(ascent - descent);
        if (emHeight <= 0.0f) return;

        float rawWidth = 0.0f;
        int minY = 100000, maxY = -100000;
        for (size_t i = 0; i < text.size(); ++i)
        {
            int cp = static_cast<unsigned char>(text[i]);
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&g_font.info, cp, &adv, &lsb);
            rawWidth += float(adv);
            if (i + 1 < text.size())
                rawWidth += float(stbtt_GetCodepointKernAdvance(&g_font.info, cp, static_cast<unsigned char>(text[i + 1])));
            int x0, y0, x1, y1;
            stbtt_GetCodepointBox(&g_font.info, cp, &x0, &y0, &x1, &y1);
            if (y0 < minY) minY = y0;
            if (y1 > maxY) maxY = y1;
        }
        float rawCapH = (maxY > minY) ? float(maxY - minY) : float(ascent);
        float scale = std::min(maxH / rawCapH, maxW / std::max(rawWidth, 1.0f));

        std::vector<float> mask(size_t(w) * size_t(h), 0.0f);

        float totalW = rawWidth * scale;
        float baselineY = cy + (float(maxY + minY) * 0.5f) * scale;
        float penX = cx - totalW * 0.5f;

        for (size_t i = 0; i < text.size(); ++i)
        {
            int cp = static_cast<unsigned char>(text[i]);
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&g_font.info, cp, &adv, &lsb);

            int ix0, iy0, ix1, iy1;
            stbtt_GetCodepointBitmapBoxSubpixel(&g_font.info, cp, scale, scale,
                                                penX - std::floor(penX), 0.0f, &ix0, &iy0, &ix1, &iy1);
            int gw = ix1 - ix0;
            int gh = iy1 - iy0;
            if (gw > 0 && gh > 0)
            {
                std::vector<uint8_t> bmp(size_t(gw) * size_t(gh), 0);
                stbtt_MakeCodepointBitmapSubpixel(&g_font.info, bmp.data(), gw, gh, gw,
                                                  scale, scale, penX - std::floor(penX), 0.0f, cp);
                int dstX0 = int(std::floor(penX)) + ix0;
                int dstY0 = int(std::lround(baselineY)) + iy0;
                for (int gy = 0; gy < gh; ++gy)
                {
                    int py = dstY0 + gy;
                    if (py < 0 || py >= h) continue;
                    for (int gx = 0; gx < gw; ++gx)
                    {
                        int pxx = dstX0 + gx;
                        if (pxx < 0 || pxx >= w) continue;
                        float a = bmp[size_t(gy) * gw + gx] / 255.0f;
                        a = std::min(1.0f, a * 1.12f);
                        float& dst = mask[size_t(py) * w + pxx];
                        if (a > dst) dst = a;
                    }
                }
            }

            penX += float(adv) * scale;
            if (i + 1 < text.size())
                penX += float(stbtt_GetCodepointKernAdvance(&g_font.info, cp, static_cast<unsigned char>(text[i + 1]))) * scale;
        }

        if (drawOutline)
        {
            constexpr int kRad = 2;
            for (int y = 0; y < h; ++y)
            {
                for (int x = 0; x < w; ++x)
                {
                    float maxOutline = 0.0f;
                    for (int dy = -kRad; dy <= kRad; ++dy)
                    {
                        int sy = y + dy;
                        if (sy < 0 || sy >= h) continue;
                        for (int dx = -kRad; dx <= kRad; ++dx)
                        {
                            if (dx * dx + dy * dy > kRad * kRad + 1) continue;
                            int sx = x + dx;
                            if (sx < 0 || sx >= w) continue;
                            float v = mask[size_t(sy) * w + sx];
                            if (v > maxOutline) maxOutline = v;
                        }
                    }
                    if (maxOutline > 0.01f)
                        BlendOver(px[size_t(y) * w + x], 10.0f, 12.0f, 16.0f, maxOutline * 0.85f);
                }
            }
        }

        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                float fill = mask[size_t(y) * w + x];
                if (fill > 0.01f)
                    BlendOver(px[size_t(y) * w + x], tr, tg, tb, fill);
            }
        }
    }

    std::string DisplayKeyCapText(const std::string& label)
    {
        if (label == "SPACE") return "Space";
        if (label == "ENTER") return "Enter";
        if (label == "SHIFT") return "Shift";
        if (label == "CTRL")  return "Ctrl";
        if (label == "ALT")   return "Alt";
        if (label == "TAB")   return "Tab";
        if (label == "ESC")   return "Esc";
        if (label == "BKSP")  return "Bksp";
        return label;
    }

    // Render either a matte black Xelu-matched keycap (fallback for uncommon VK keys, or
    // crisp vector-rendered HD keycaps for large tutorial lessons) or a circular badge.
    void RenderPromptPixels(std::vector<uint32_t>& outPx, int& outW, int& outH,
                            bool circularBadge, PromptRole role, bool pressed,
                            const std::string& label, ArrowDir arrow, float resScale = 1.0f)
    {
        float baseH = 100.0f;
        float baseW = 100.0f;
        if (!circularBadge && arrow == ArrowDir::None)
        {
            if (label == "SPACE")       baseW = 196.0f;
            else if (label.size() >= 5) baseW = 176.0f;
            else if (label.size() == 4) baseW = 148.0f;
            else if (label.size() == 3) baseW = 122.0f;
        }
        outH = int(std::lround(baseH * resScale));
        outW = int(std::lround(baseW * resScale));

        outPx.assign(size_t(outW) * size_t(outH), 0u);
        float cx = outW * 0.5f;
        float cy = outH * 0.5f;
        float aa = 0.7f * std::max(1.0f, resScale * 0.5f);

        if (circularBadge)
        {
            Palette pal = PaletteForRole(role, pressed);
            float outerR = 45.0f * resScale;
            float innerR = 39.0f * resScale;
            for (int y = 0; y < outH; ++y)
            {
                for (int x = 0; x < outW; ++x)
                {
                    float fx = x + 0.5f, fy = y + 0.5f;
                    uint32_t col = 0;
                    float dOut = SdCircle(fx, fy, cx, cy, outerR);
                    float aOut = 1.0f - SmoothStep(-aa, aa, dOut);
                    if (aOut > 0.001f) BlendOver(col, 16.0f, 18.0f, 22.0f, aOut);

                    float dIn = SdCircle(fx, fy, cx, cy, innerR);
                    float aIn = 1.0f - SmoothStep(-aa, aa, dIn);
                    if (aIn > 0.001f)
                    {
                        float t = std::clamp((fy - (cy - innerR)) / (innerR * 2.0f), 0.0f, 1.0f);
                        float r = pal.top.r * (1.0f - t) + pal.bottom.r * t;
                        float g = pal.top.g * (1.0f - t) + pal.bottom.g * t;
                        float b = pal.top.b * (1.0f - t) + pal.bottom.b * t;
                        BlendOver(col, r, g, b, aIn);
                    }
                    outPx[size_t(y) * outW + x] = col;
                }
            }
            DrawCenteredLabel(outPx, outW, outH, cx, cy, outW * 0.62f, outH * 0.44f, label, 245.0f, 245.0f, 245.0f, true);
            return;
        }

        // Clean flat dark/black keycap matching Xelu's Dark Keyboard PNG pack:
        // outer #181818, bevel #313131, inner rim #666666, flat face #4D4D4D, text #D8D8D8.
        float lift = pressed ? 18.0f : 0.0f;
        float pad = 4.0f * resScale;
        float hx = (outW - pad * 2.0f) * 0.5f;
        float hy = (outH - pad * 2.0f) * 0.5f;
        float rOuter = 10.0f * resScale;

        for (int y = 0; y < outH; ++y)
        {
            for (int x = 0; x < outW; ++x)
            {
                float fx = x + 0.5f, fy = y + 0.5f;
                uint32_t col = 0;

                float dOuter = SdRoundedBox(fx, fy, cx, cy, hx, hy, rOuter);
                float aOuter = 1.0f - SmoothStep(-aa, aa, dOuter);
                if (aOuter > 0.001f)
                    BlendOver(col, 24.0f + lift * 0.4f, 24.0f + lift * 0.4f, 24.0f + lift * 0.4f, aOuter);

                float dBevel = SdRoundedBox(fx, fy, cx, cy, hx - 5.0f * resScale, hy - 5.0f * resScale, 7.0f * resScale);
                float aBevel = 1.0f - SmoothStep(-aa, aa, dBevel);
                if (aBevel > 0.001f)
                    BlendOver(col, 49.0f + lift * 0.6f, 49.0f + lift * 0.6f, 49.0f + lift * 0.6f, aBevel);

                float dRim = SdRoundedBox(fx, fy, cx, cy, hx - 11.0f * resScale, hy - 11.0f * resScale, 6.0f * resScale);
                float aRim = 1.0f - SmoothStep(-aa, aa, dRim);
                if (aRim > 0.001f)
                    BlendOver(col, 102.0f + lift * 0.7f, 102.0f + lift * 0.7f, 102.0f + lift * 0.7f, aRim);

                float dFace = SdRoundedBox(fx, fy, cx, cy, hx - 15.0f * resScale, hy - 15.0f * resScale, 4.0f * resScale);
                float aFace = 1.0f - SmoothStep(-aa, aa, dFace);
                if (aFace > 0.001f)
                    BlendOver(col, 77.0f + lift, 77.0f + lift, 77.0f + lift, aFace);

                outPx[size_t(y) * outW + x] = col;
            }
        }

        if (arrow != ArrowDir::None)
        {
            DrawVectorArrow(outPx, outW, outH, cx, cy, (hy - 18.0f * resScale) * 0.72f, arrow);
        }
        else
        {
            std::string displayText = DisplayKeyCapText(label);
            float maxTextW = (hx - 17.0f * resScale) * 1.65f;
            float maxTextH = (displayText.size() <= 1) ? ((hy - 15.0f * resScale) * 1.15f)
                           : (displayText.size() <= 3) ? ((hy - 15.0f * resScale) * 0.88f)
                                                       : ((hy - 15.0f * resScale) * 0.72f);
            DrawCenteredLabel(outPx, outW, outH, cx, cy, maxTextW, maxTextH, displayText, 218.0f, 218.0f, 218.0f, false);
        }
    }

    // Trim transparent border around a decoded RGBA8 PNG (leaving a 2px margin) and convert to
    // big-endian ARGB8888 pixels ready for Sexy::DeviceImage.
    bool ConvertTrimmedRgbaToArgb(const std::vector<uint8_t>& rgba, uint32_t srcW, uint32_t srcH,
                                  bool pressed, std::vector<uint32_t>& outArgb, int& outW, int& outH)
    {
        if (!srcW || !srcH || rgba.size() < size_t(srcW) * size_t(srcH) * 4) return false;
        uint32_t minX = srcW, minY = srcH, maxX = 0, maxY = 0;
        for (uint32_t y = 0; y < srcH; ++y)
        {
            for (uint32_t x = 0; x < srcW; ++x)
            {
                if (rgba[(size_t(y) * srcW + x) * 4 + 3] > 8)
                {
                    if (x < minX) minX = x;
                    if (y < minY) minY = y;
                    if (x > maxX) maxX = x;
                    if (y > maxY) maxY = y;
                }
            }
        }
        if (minX > maxX || minY > maxY) return false;

        constexpr int kPad = 2;
        int cropW = int(maxX - minX + 1);
        int cropH = int(maxY - minY + 1);
        outW = cropW + kPad * 2;
        outH = cropH + kPad * 2;
        outArgb.assign(size_t(outW) * size_t(outH), 0u);

        for (int y = 0; y < cropH; ++y)
        {
            for (int x = 0; x < cropW; ++x)
            {
                const uint8_t* p = &rgba[(size_t(minY + y) * srcW + (minX + x)) * 4];
                int r = p[0], g = p[1], b = p[2], a = p[3];
                if (pressed && a > 0)
                {
                    r = std::min(255, r + 26);
                    g = std::min(255, g + 26);
                    b = std::min(255, b + 26);
                }
                outArgb[size_t(y + kPad) * outW + (x + kPad)] =
                    (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
            }
        }
        return true;
    }

    // Try loading a dark keyboard keycap PNG from either user override (<exe>/prompts/keyboard/<name>.png)
    // or the embedded CC0 Xelu Dark Keyboard pack.
    bool LoadKeyboardKeyPng(int vk, const std::string& label, bool pressed, bool allowEmbedded,
                            std::vector<uint32_t>& outArgb, int& outW, int& outH)
    {
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;

        // 1. Optional custom user PNG override in <PortDir>/prompts/keyboard/<LABEL>.png
        if (!label.empty() && label != "?" && label != "-" && label != "/" && label != "\\" && label != "*")
        {
            std::filesystem::path customDir = PortDir() / "prompts" / "keyboard";
            std::filesystem::path customPath = customDir / (label + ".png");
            std::error_code ec;
            if (std::filesystem::exists(customPath, ec) && DecodePngFile(customPath, rgba, w, h) &&
                ConvertTrimmedRgbaToArgb(rgba, w, h, pressed, outArgb, outW, outH)) return true;
        }

        // 2. Embedded Xelu CC0 Dark Keyboard PNG pack (100x100; skipped for large high-res lesson prompts).
        if (!allowEmbedded) return false;
        for (const auto& entry : kXeluKeyEntries)
        {
            if (entry.vk == vk)
            {
                if (DecodePngBytes(kXeluKeysBlob + entry.offset, entry.size, rgba, w, h))
                    return ConvertTrimmedRgbaToArgb(rgba, w, h, pressed, outArgb, outW, outH);
                break;
            }
        }
        return false;
    }

    // ---- Game-Thread Guest Image & Resource Cache ----
    // Everything below is touched ONLY on the guest game/render thread inside hooked PPC_FUNCs.
    uint32_t g_cachedAppPtr = 0;
    std::unordered_set<std::string> g_nativeOverridesMissing;
    std::unordered_map<std::string, uint32_t> g_deviceImgCache;
    struct CachedSprite
    {
        std::string path, context;
        int width, height;
        SpriteInfo info;
    };
    std::unordered_map<uint32_t, CachedSprite> g_spriteCache;
    std::unordered_set<std::string> g_loggedDiscovery;
    bool g_loggedInit = false;

    void CheckAppEpoch()
    {
        uint32_t app = Load32(kAppGlobalPtr);
        if (app != g_cachedAppPtr)
        {
            g_cachedAppPtr = app;
            g_nativeOverridesMissing.clear();
            g_deviceImgCache.clear();
            g_spriteCache.clear();
        }
    }

    // Keep native image references alive through the draw, including both
    // sides of a tutorial pair. Never retain a borrowed image across draws.
    struct NativePromptRefs
    {
        PPCContext& ctx;
        uint8_t* base;
        std::optional<ScopedGuestFrame> frame;
        uint32_t refs[2]{};
        unsigned count = 0;

        NativePromptRefs(PPCContext& c, uint8_t* b) : ctx(c), base(b) {}
        NativePromptRefs(const NativePromptRefs&) = delete;
        uint32_t Acquire()
        {
            if (count == 2) return 0;
            if (!frame) frame.emplace(ctx, 32);
            return refs[count++] = frame->Alloc(16);
        }
        ~NativePromptRefs()
        {
            if (!count) return;
            PPCContext call = ctx;
            while (count)
                CallGuestFn(call, base, __imp__sub_8214FC30, { refs[--count], 0 });
        }
    };

    uint32_t ResolveNativeResourceImage(PPCContext& ctx, uint8_t* base, const char* resId, NativePromptRefs& refs)
    {
        if (!resId || !*resId) return 0;
        CheckAppEpoch();
        // Native images are owned by the resource manager. Reacquire on use
        // so an unloaded image cannot be mistaken for another resource.
        uint32_t app = Load32(kAppGlobalPtr);
        if (!PlausibleGuest(app)) return 0;
        uint32_t resMgr = Load32(app + 1760);
        if (!PlausibleGuest(resMgr)) return 0;

        uint32_t outRef = refs.Acquire();
        if (!outRef) return 0;
        ScopedGuestFrame frame(ctx, 256);
        size_t len = strlen(resId);
        uint32_t cstrAddr = frame.Alloc(uint32_t(len + 1));
        uint32_t strObj = frame.Alloc(32);
        if (!cstrAddr || !strObj) return 0;

        memcpy(GuestPtr(cstrAddr), resId, len + 1);
        CallGuestFn(ctx, base, __imp__sub_8236D6A0, { strObj, cstrAddr });
        uint32_t refPtr = CallGuestFn(ctx, base, __imp__sub_8215F300, { outRef, resMgr, strObj, 1 });
        uint32_t resolved = 0;
        if (PlausibleGuest(refPtr))
        {
            uint32_t mgr2 = CallGuestFn(ctx, base, __imp__sub_82399DC0, {});
            if (PlausibleGuest(mgr2))
            {
                uint32_t raw = CallGuestFn(ctx, base, __imp__sub_8214F248, { mgr2, refPtr });
                if (PlausibleGuest(raw))
                {
                    uint32_t ok = CallGuestFn(ctx, base, __imp__sub_82153480, { raw }) & 0xFFu;
                    if (ok && Load32(raw + 64) > 0 && Load32(raw + 68) > 0)
                        resolved = raw;
                }
            }
        }
        CallGuestFn(ctx, base, __imp__sub_82382BB8, { strObj });

        return resolved;
    }

    // Create a native uncompressed guest Sexy::DeviceImage filled with ARGB8888 pixels.
    uint32_t CreateGuestDeviceImage(PPCContext& ctx, uint8_t* base, int w, int h, const std::vector<uint32_t>& argb)
    {
        if (w <= 0 || h <= 0 || argb.size() != size_t(w) * size_t(h)) return 0;
        ScopedGuestFrame frame(ctx, 128);
        uint32_t img = CallGuestFn(ctx, base, __imp__sub_82369B48, { 256 });
        if (!PlausibleGuest(img)) return 0;

        CallGuestFn(ctx, base, __imp__sub_823D1F50, { img });
        CallGuestFn(ctx, base, __imp__sub_82462250, { img, 1, 1 });
        CallGuestFn(ctx, base, __imp__sub_823CC748, { img, uint32_t(w), uint32_t(h) });
        uint32_t bits = CallGuestFn(ctx, base, __imp__sub_823CC808, { img });
        if (!PlausibleGuest(bits)) return 0;

        for (size_t i = 0; i < argb.size(); ++i)
            Store32(bits + uint32_t(i * 4), argb[i]);

        CallGuestFn(ctx, base, __imp__sub_823CC798, { img });
        return img;
    }

    enum class MousePart { Left, Right, Wheel };

    // Dark mouse silhouette with the active button or scroll wheel lit. Like the keyboard art,
    // the generated pixels are uploaded once per part and pressed state.
    void RenderMouseButton(std::vector<uint32_t>& px, int& w, int& h, MousePart part, bool pressed)
    {
        w = 192;
        h = 256;
        px.assign(w * h, 0);
        for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            float u = (x + 0.5f) * 0.5f, v = (y + 0.5f) * 0.5f;
            float d = SdRoundedBox(u, v, 48, 64, 45, 61, 39);
            auto& pixel = px[y * w + x];
            auto layer = [&](float distance, float r, float g, float b) {
                BlendOver(pixel, r, g, b, 1 - SmoothStep(-0.45f, 0.45f, distance));
            };
            layer(d, 15, 19, 26);
            layer(d + 4, 205, 219, 233);
            layer(d + 8, 52, 60, 72);
            if (v < 59 && std::fabs(u - 48) > 3)
            {
                bool lit = (part == MousePart::Left && u < 48) || (part == MousePart::Right && u > 48);
                if (lit)
                    layer(d + 8, pressed ? 255 : 107, pressed ? 210 : 223, pressed ? 70 : 255);
                else layer(d + 8, 86, 97, 110);
            }
            if (part == MousePart::Wheel)
            {
                layer(SdRoundedBox(u, v, 48, 40, 12, 22, 10), 20, 24, 31);
                layer(SdRoundedBox(u, v, 48, 40, 7.5f, 17, 6.5f),
                      pressed ? 255 : 107, pressed ? 210 : 223, pressed ? 70 : 255);
                for (float ry : { 32.0f, 40.0f, 48.0f })
                    layer(SdRoundedBox(u, v, 48, ry, 5.0f, 1.3f, 0.8f), 20, 24, 31);
                float up = std::min(SdSegment(u, v, 39, 80, 48, 72), SdSegment(u, v, 57, 80, 48, 72)) - 2.3f;
                float dn = std::min(SdSegment(u, v, 39, 92, 48, 100), SdSegment(u, v, 57, 92, 48, 100)) - 2.3f;
                layer(up, pressed ? 255 : 107, pressed ? 210 : 223, pressed ? 70 : 255);
                layer(dn, pressed ? 255 : 107, pressed ? 210 : 223, pressed ? 70 : 255);
            }
            else
            {
                layer(SdRoundedBox(u, v, 48, 40, 10, 19, 9), 20, 24, 31);
                layer(SdRoundedBox(u, v, 48, 40, 5, 13, 5), 211, 221, 231);
            }
        }
    }

    uint32_t GetOrCreateKeyPrompt(PPCContext& ctx, uint8_t* base,
                                  int vk, bool pressed, const std::string& label, ArrowDir arrow,
                                  bool highRes = false)
    {
        CheckAppEpoch();
        std::string key = std::string(highRes ? "KH|" : "K|") + std::to_string(vk) + (pressed ? "|P|" : "|N|") + label;
        auto it = g_deviceImgCache.find(key);
        if (it != g_deviceImgCache.end())
            return it->second;


        std::vector<uint32_t> px;
        int w = 0, h = 0;
        const bool loadedPng = LoadKeyboardKeyPng(vk, label, pressed, !highRes, px, w, h);
        if (!loadedPng && (label == "LMB" || label == "RMB" || label == "MWHEEL"))
        {
            MousePart part = label == "RMB" ? MousePart::Right
                           : label == "MWHEEL" ? MousePart::Wheel
                           : MousePart::Left;
            RenderMouseButton(px, w, h, part, pressed);
        }
        else if (!loadedPng)
            RenderPromptPixels(px, w, h, false, PromptRole::Neutral, pressed, label, arrow, highRes ? 2.4f : 1.0f);

        uint32_t img = CreateGuestDeviceImage(ctx, base, w, h, px);
        if (img)
        {
            g_deviceImgCache[key] = img;
            if (!g_loggedInit)
            {
                g_loggedInit = true;
                Log("[prompts] created first native DeviceImage keycap '%s' (%dx%d, %s -> 0x%08X)",
                    label.c_str(), w, h, loadedPng ? "keyboard PNG" : "dark fallback", img);
            }
        }
        return img;
    }

    int MappedBit(PromptAction action)
    {
        int bit = GuestButtonBitForAction(action);
        if (bit < 0) return -1;
        uint16_t mask = GetInputSettings().buttonMap[bit];
        for (int i = 0; i < 16; ++i)
            if (mask & (1u << i)) return i;
        return -1;
    }

    const char* PadName(PromptDevice device, int bit)
    {
        // Host bits identify physical positions. Switch south/east are B/A.
        static constexpr const char* ps[] = {"UP","DOWN","LEFT","RIGHT","OPTIONS","SHARE",
            "L3","R3","L1","R1","L2","R2","CROSS","CIRCLE","SQUARE","TRIANGLE"};
        static constexpr const char* sw[] = {"UP","DOWN","LEFT","RIGHT","+","-",
            "LS","RS","L","R","ZL","ZR","B","A","Y","X"};
        if (bit == 16) return "L"; // left stick, distinct from L3 and the Switch shoulder
        if (bit < 0 || bit >= 16) return "-";
        if (device == PromptDevice::PlayStation) return ps[bit];
        if (device == PromptDevice::Switch) return sw[bit];
        if (bit < 4) return ps[bit];
        if (bit == 10 || bit == 11) return bit == 10 ? "LT" : "RT";
        return XboxBadgeLabelForBit(bit);
    }

    float SdRoundedBox4(float px, float py, float cx, float cy, float hx, float hy,
                        float rTL, float rTR, float rBR, float rBL)
    {
        float dx = px - cx, dy = py - cy;
        float r = (dx >= 0.0f) ? ((dy >= 0.0f) ? rBR : rTR) : ((dy >= 0.0f) ? rBL : rTL);
        float qx = std::fabs(dx) - hx + r;
        float qy = std::fabs(dy) - hy + r;
        float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
    }

    void RenderPlayStationPill(std::vector<uint32_t>& px, int& w, int& h, bool options, bool pressed)
    {
        w = 160;
        h = 220;
        px.assign(size_t(w) * size_t(h), 0);
        Palette pal = PaletteForRole(PromptRole::Neutral, pressed);
        const float cx = 80.0f;
        const float pillCy = 134.0f;
        const float pillRx = 39.0f;
        const float pillHy = 74.0f;

        for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            float u = x + 0.5f, v = y + 0.5f;
            uint32_t& pixel = px[size_t(y) * w + x];
            auto layer = [&](float dist, float r, float g, float b, float alpha = 1.0f) {
                float a = (1.0f - SmoothStep(-0.85f, 0.85f, dist)) * alpha;
                if (a > 0.001f) BlendOver(pixel, r, g, b, a);
            };

            // Top symbol above the pill: three horizontal bars (Options) or radiating ticks (Create/Share).
            float symDist = 1e6f;
            if (options)
            {
                for (float by : { 14.0f, 26.0f, 38.0f })
                    symDist = std::min(symDist, SdRoundedBox(u, v, cx, by, 25.0f, 3.2f, 2.8f));
            }
            else
            {
                float d0 = SdSegment(u, v, cx, 12.0f, cx, 38.0f) - 3.2f;
                float d1 = SdSegment(u, v, cx - 22.0f, 20.0f, cx - 12.0f, 40.0f) - 3.2f;
                float d2 = SdSegment(u, v, cx + 22.0f, 20.0f, cx + 12.0f, 40.0f) - 3.2f;
                symDist = std::min(d0, std::min(d1, d2));
            }
            layer(symDist - 3.2f, 14.0f, 17.0f, 22.0f, 0.92f);
            layer(symDist, pressed ? 255.0f : 242.0f, pressed ? 236.0f : 247.0f, pressed ? 160.0f : 252.0f);

            // PS4/PS5 vertical pill button (stadium capsule with semicircular ends).
            float d = SdRoundedBox(u, v, cx, pillCy, pillRx, pillHy, pillRx);
            layer(d, 14.0f, 17.0f, 23.0f);
            layer(d + 5.5f, pressed ? 255.0f : 196.0f, pressed ? 220.0f : 210.0f, pressed ? 110.0f : 226.0f);

            float dFace = d + 11.0f;
            float aFace = 1.0f - SmoothStep(-0.85f, 0.85f, dFace);
            if (aFace > 0.001f)
            {
                float t = std::clamp((v - (pillCy - (pillHy - 11.0f))) / ((pillHy - 11.0f) * 2.0f), 0.0f, 1.0f);
                float r = pal.top.r * (1.0f - t) + pal.bottom.r * t;
                float g = pal.top.g * (1.0f - t) + pal.bottom.g * t;
                float b = pal.top.b * (1.0f - t) + pal.bottom.b * t;
                BlendOver(pixel, r, g, b, aFace);
                // Subtle top highlight along the upper curve of the capsule.
                float hi = std::max(0.0f, 1.0f - t * 2.4f);
                if (hi > 0.001f) BlendOver(pixel, 235.0f, 245.0f, 255.0f, aFace * hi * 0.16f);
            }
        }
    }

    void RenderShoulderBumper(std::vector<uint32_t>& px, int& w, int& h, bool rightSide, const std::string& label, bool pressed)
    {
        w = 240;
        h = 152;
        px.assign(size_t(w) * size_t(h), 0);
        Palette pal = PaletteForRole(PromptRole::Neutral, pressed);
        const float cx = 120.0f, cy = 76.0f, hx = 108.0f, hy = 58.0f;
        const float rTL = rightSide ? 22.0f : 66.0f;
        const float rTR = rightSide ? 66.0f : 22.0f;
        const float rBR = rightSide ? 20.0f : 16.0f;
        const float rBL = rightSide ? 16.0f : 20.0f;

        for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            float u = x + 0.5f, v = y + 0.5f;
            uint32_t& pixel = px[size_t(y) * w + x];
            auto layer = [&](float dist, float r, float g, float b, float alpha = 1.0f) {
                float a = (1.0f - SmoothStep(-0.85f, 0.85f, dist)) * alpha;
                if (a > 0.001f) BlendOver(pixel, r, g, b, a);
            };
            float d = SdRoundedBox4(u, v, cx, cy, hx, hy, rTL, rTR, rBR, rBL);
            layer(d, 14.0f, 17.0f, 23.0f);
            layer(d + 5.5f, pressed ? 255.0f : 196.0f, pressed ? 220.0f : 210.0f, pressed ? 110.0f : 226.0f);

            float dFace = d + 11.0f;
            float aFace = 1.0f - SmoothStep(-0.85f, 0.85f, dFace);
            if (aFace > 0.001f)
            {
                float t = std::clamp((v - (cy - (hy - 11.0f))) / ((hy - 11.0f) * 2.0f), 0.0f, 1.0f);
                float r = pal.top.r * (1.0f - t) + pal.bottom.r * t;
                float g = pal.top.g * (1.0f - t) + pal.bottom.g * t;
                float b = pal.top.b * (1.0f - t) + pal.bottom.b * t;
                BlendOver(pixel, r, g, b, aFace);
                float hi = std::max(0.0f, 1.0f - t * 2.5f);
                if (hi > 0.001f) BlendOver(pixel, 235.0f, 245.0f, 255.0f, aFace * hi * 0.16f);
            }
        }
        DrawCenteredLabel(px, w, h, cx + (rightSide ? -5.0f : 5.0f), cy + 4.0f, 140.0f, 64.0f, label, 255, 255, 255, false);
    }

    void RenderShoulderTrigger(std::vector<uint32_t>& px, int& w, int& h, bool rightSide, const std::string& label, bool pressed)
    {
        w = 200;
        h = 220;
        px.assign(size_t(w) * size_t(h), 0);
        Palette pal = PaletteForRole(PromptRole::Neutral, pressed);
        const float cx = 100.0f, cy = 112.0f, hx = 74.0f, hy = 94.0f;
        // Steep outer-top curve and broad rounded bottom match PlayStation L2/R2 and Switch ZL/ZR triggers.
        const float rTL = rightSide ? 24.0f : 94.0f;
        const float rTR = rightSide ? 94.0f : 24.0f;
        const float rBR = 26.0f;
        const float rBL = 26.0f;

        for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            float u = x + 0.5f, v = y + 0.5f;
            uint32_t& pixel = px[size_t(y) * w + x];
            auto layer = [&](float dist, float r, float g, float b, float alpha = 1.0f) {
                float a = (1.0f - SmoothStep(-0.85f, 0.85f, dist)) * alpha;
                if (a > 0.001f) BlendOver(pixel, r, g, b, a);
            };
            float d = SdRoundedBox4(u, v, cx, cy, hx, hy, rTL, rTR, rBR, rBL);
            layer(d, 14.0f, 17.0f, 23.0f);
            layer(d + 5.5f, pressed ? 255.0f : 196.0f, pressed ? 220.0f : 210.0f, pressed ? 110.0f : 226.0f);

            float dFace = d + 11.0f;
            float aFace = 1.0f - SmoothStep(-0.85f, 0.85f, dFace);
            if (aFace > 0.001f)
            {
                float t = std::clamp((v - (cy - (hy - 11.0f))) / ((hy - 11.0f) * 2.0f), 0.0f, 1.0f);
                float r = pal.top.r * (1.0f - t) + pal.bottom.r * t;
                float g = pal.top.g * (1.0f - t) + pal.bottom.g * t;
                float b = pal.top.b * (1.0f - t) + pal.bottom.b * t;
                BlendOver(pixel, r, g, b, aFace);
                // Subtle contoured ridge near the top curve like a sculpted trigger pull.
                float ridge = std::exp(-std::pow((t - 0.18f) * 7.0f, 2.0f));
                if (ridge > 0.01f) BlendOver(pixel, 235.0f, 245.0f, 255.0f, aFace * ridge * 0.18f);
            }
        }
        DrawCenteredLabel(px, w, h, cx + (rightSide ? -4.0f : 4.0f), cy + 16.0f, 110.0f, 70.0f, label, 255, 255, 255, false);
    }

    void RenderPad(std::vector<uint32_t>& px, int& w, int& h, PromptDevice device, int bit, bool pressed)
    {
        if (device == PromptDevice::PlayStation && (bit == 4 || bit == 5))
        {
            RenderPlayStationPill(px, w, h, bit == 4, pressed);
            return;
        }
        if (bit == 8 || bit == 9)
        {
            RenderShoulderBumper(px, w, h, bit == 9, PadName(device, bit), pressed);
            return;
        }
        if (bit == 10 || bit == 11)
        {
            RenderShoulderTrigger(px, w, h, bit == 11, PadName(device, bit), pressed);
            return;
        }
        bool shape = device == PromptDevice::PlayStation && bit >= 12 && bit <= 15;
        std::string label = PadName(device, bit);
        ArrowDir arrow = ArrowDir::None;
        if (bit >= 0 && bit < 4)
        {
            static constexpr ArrowDir directions[] = {ArrowDir::Up, ArrowDir::Down, ArrowDir::Left, ArrowDir::Right};
            arrow = directions[bit];
        }
        RenderPromptPixels(px, w, h, true, PromptRole::Neutral, pressed, "", ArrowDir::None, 2.0f);
        if (arrow != ArrowDir::None)
            DrawVectorArrow(px, w, h, 100.0f, 100.0f, 68.0f, arrow);
        else if (!shape)
            DrawCenteredLabel(px, w, h, 100.0f, 100.0f, 130.0f, 90.0f, label, 255, 255, 255, false);
        else
        {
            constexpr Rgb ink[] = {{129,192,255},{255,117,114},{255,164,218},{106,244,196}};
            Rgb color = ink[bit - 12];
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    float u = std::abs(x - 99.5f), v = y - 99.5f;
                    float d;
                    if (bit == 12) d = SdSegment(u, std::abs(v), 0, 0, 34, 34);
                    else if (bit == 13) d = std::abs(SdCircle(u, v, 0, 0, 42));
                    else if (bit == 14) d = std::abs(std::max(u, std::abs(v)) - 36);
                    else d = std::min(SdSegment(u, v, 0, -44, 46, 34), SdSegment(u, v, 0, 34, 46, 34));
                    BlendOver(px[y*w+x], color.r, color.g, color.b, 1 - SmoothStep(4.8f, 7.6f, d));
                }
        }
    }

    uint32_t PadImage(PPCContext& ctx, uint8_t* base, PromptDevice device, int bit, bool pressed)
    {
        CheckAppEpoch();
        const char* dir = device == PromptDevice::Switch ? "switch" :
                          device == PromptDevice::PlayStation ? "playstation" : "xbox";
        std::string name = PadName(device, bit);
        if (device == PromptDevice::Switch && bit == 4) name = "PLUS";
        if (device == PromptDevice::Switch && bit == 5) name = "MINUS";
        if (bit == 16) name = "LEFT_STICK";
        if (bit < 0) name = "UNBOUND";
        std::string key = std::string(dir) + "|" + name + (pressed ? "|P" : "|N");
        auto it = g_deviceImgCache.find(key);
        if (it != g_deviceImgCache.end()) return it->second;
        if (g_nativeOverridesMissing.count(key)) return 0;
        int w = 0, h = 0;
        uint32_t width = 0, height = 0;
        std::vector<uint32_t> px;
        std::vector<uint8_t> rgba;
        auto file = PortDir() / "prompts" / dir / (name + ".png");
        std::error_code ec;
        if (!std::filesystem::exists(file, ec) || !DecodePngFile(file, rgba, width, height) ||
            !ConvertTrimmedRgbaToArgb(rgba, width, height, pressed, px, w, h))
        {
            if (device == PromptDevice::Xbox && NativeGamepadResourceForBit(bit))
            {
                g_nativeOverridesMissing.insert(key);
                return 0;
            }
            RenderPad(px, w, h, device, bit, pressed);
        }
        uint32_t img = CreateGuestDeviceImage(ctx, base, w, h, px);
        if (img) g_deviceImgCache.emplace(key, img);
        return img;
    }

    // Decide whether `info` needs a replacement image right now; returns 0 to keep original sprite.
    uint32_t ResolveReplacementImage(PPCContext& ctx, uint8_t* base, const SpriteInfo& info, PromptDevice dev,
                                     NativePromptRefs& refs)
    {
        if (info.action == PromptAction::None) return 0;

        if (dev != PromptDevice::Keyboard)
        {
            // Preserve the native directional stick art and Xbox trigger symbols.
            if (info.action >= PromptAction::LStickU) return 0;
            if (dev == PromptDevice::Xbox && GuestButtonBitForAction(info.action) < 0) return 0;
            int bit = MappedBit(info.action);
            if (info.action == PromptAction::LT) bit = 10;
            if (info.action == PromptAction::RT) bit = 11;
            if (uint32_t img = PadImage(ctx, base, dev, bit, info.pressed)) return img;
            if (dev == PromptDevice::Xbox && (info.lesson != Lesson::None || bit != GuestButtonBitForAction(info.action)))
                if (const char* resource = NativeGamepadResourceForBit(bit))
                    return ResolveNativeResourceImage(ctx, base, resource, refs);
            return 0;
        }

        // Keyboard mode: resolve bound VK for this action & player and load Xelu Dark PNG (or dark fallback).
        int vk = ResolveBoundVk(info.action, info.player);
        const auto& settings = GetInputSettings();
        const bool mouse = settings.mouseAim && ((info.player ? settings.p2Inputs : settings.p1Inputs) & kInputMouse);
        const bool usingMouse = settings.buttonPrompts == "auto" &&
            g_lastDevice[info.player].load(std::memory_order_relaxed) == kMouseActivity;
        if (mouse && (usingMouse || !vk))
        {
            const bool onBoard = MouseGameplayActive() && !MouseMenuTargetsActive();
            // Show LMB only for direct click-anywhere prompts (speech bubbles & fire tutorial),
            // never on clickable UI buttons like Victory Next/Continue or modal OK dialogs.
            if (info.action == PromptAction::A && info.dialogue)
                return GetOrCreateKeyPrompt(ctx, base, 0, info.pressed, "LMB", ArrowDir::None);
            // X is speed-up on the board, but can mean e.g. Change Costume in a menu.
            if ((info.action == PromptAction::X && (info.dialogue || onBoard)) ||
                (!vk && info.action == PromptAction::B && !MouseGameplayActive() && !MouseMultiplayerLobbyOpen()))
                return GetOrCreateKeyPrompt(ctx, base, 0, info.pressed, "RMB", ArrowDir::None);
        }
        if (mouse && !vk && MouseMultiplayerLobbyOpen() &&
            (info.action == PromptAction::B || info.lobbySettings || info.action == PromptAction::Start))
            return GetOrCreateKeyPrompt(ctx, base, 0, info.pressed, "LMB", ArrowDir::None);
        ArrowDir arrow = ArrowForVk(vk);
        std::string label = vk > 0 ? PromptKeyCapLabel(vk) : "-";
        return GetOrCreateKeyPrompt(ctx, base, vk, info.pressed, label, arrow, info.highRes);
    }

    std::string ReadPopAnimContextNames(uint32_t spriteInst, uint32_t objInst)
    {
        std::string out;
        if (PlausibleGuest(spriteInst))
        {
            uint32_t spriteDef = Load32(spriteInst + 24);
            if (PlausibleGuest(spriteDef))
            {
                uint32_t namePtr = Load32(spriteDef + 4);
                if (PlausibleGuest(namePtr))
                    out = LoadCString(namePtr, 128);
            }
        }
        if (PlausibleGuest(objInst))
        {
            uint32_t namePtr = Load32(objInst + 4);
            if (PlausibleGuest(namePtr))
            {
                std::string objName = LoadCString(namePtr, 128);
                if (!objName.empty())
                {
                    if (!out.empty()) out.push_back('/');
                    out += objName;
                }
            }
        }
        return out;
    }

    SpriteInfo ClassifyGuestImage(uint32_t imgPtr, uint32_t spriteInst, uint32_t objInst)
    {
        if (!PlausibleGuest(imgPtr)) return {};
        CheckAppEpoch();

        int w = int(int32_t(Load32(imgPtr + 64)));
        int h = int(int32_t(Load32(imgPtr + 68)));
        std::string path = ReadGuestStdString(imgPtr + 36);
        std::string ctxName = ReadPopAnimContextNames(spriteInst, objInst);
        auto it = g_spriteCache.find(imgPtr);
        if (it != g_spriteCache.end())
        {
            const auto& prev = it->second;
            if (prev.width == w && prev.height == h && prev.path == path && prev.context == ctxName)
                return prev.info;
        }
        SpriteInfo info = ClassifyPathAndAnim(path, ctxName, w, h);
        if (g_spriteCache.size() >= 4096) g_spriteCache.clear();
        g_spriteCache[imgPtr] = {path, ctxName, w, h, info};

        if (info.action != PromptAction::None && g_loggedDiscovery.size() < 40)
        {
            std::string logKey = path + "|" + ctxName;
            if (g_loggedDiscovery.insert(logKey).second)
            {
                Log("[prompts] matched '%s' (%dx%d, ctx='%s') -> action=%d p%d%s",
                    path.c_str(), w, h, ctxName.c_str(), int(info.action),
                    info.player + 1, info.pressed ? " (pressed)" : "");
            }
        }
        return info;
    }

    // Multiply 3x3 row-major matrices: out = A * B.
    void MulMat3(const float a[9], const float b[9], float out[9])
    {
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 3; ++c)
            {
                out[r * 3 + c] = a[r * 3 + 0] * b[0 * 3 + c]
                               + a[r * 3 + 1] * b[1 * 3 + c]
                               + a[r * 3 + 2] * b[2 * 3 + c];
            }
        }
    }

    // Build local fit matrix placing a (dstW x dstH) replacement centered inside (origW x origH).
    void BuildFitMatrix(float origW, float origH, float dstW, float dstH, PromptDevice device, const SpriteInfo& info, float outA[9])
    {
        float sx = origW / std::max(dstW, 1.0f);
        float sy = origH / std::max(dstH, 1.0f);
        const bool wide = dstW > dstH * 1.05f;
        const bool keyboard = device == PromptDevice::Keyboard;
        // Give long labels like Space extra width while keeping the same height cap as Esc.
        // The lobby's bumper sits between the rounded border and the Settings label.
        // Keep wide icons inside that slot, including custom and remapped prompts.
        const float widthLimit = info.lobbySettings && wide ? 0.95f :
                                 keyboard ? (wide ? 1.42f : 0.82f) : (wide ? 1.18f : 1.0f);
        const float heightLimit = keyboard ? 0.82f : 1.0f;
        const float s = std::min(sx * widthLimit, sy * heightLimit);

        float tx = (origW - dstW * s) * 0.5f;
        float ty = (origH - dstH * s) * 0.5f + (keyboard ? origH * 0.04f : 0.0f);

        // Reclaim most of the overhang toward the label, proportional to the rendered width.
        if (keyboard && wide)
            tx += info.insetDirection * 0.36f * std::max(0.0f, dstW * s - origW);

        outA[0] = s;    outA[1] = 0.0f; outA[2] = tx;
        outA[3] = 0.0f; outA[4] = s;    outA[5] = ty;
        outA[6] = 0.0f; outA[7] = 0.0f; outA[8] = 1.0f;
    }

    thread_local bool t_inPromptDraw = false;

    void DrawFittedReplacement(PPCContext& ctx, uint8_t* base,
                               uint32_t gameAnim, uint32_t origImg, uint32_t repImg,
                               const float baseMat[9], uint32_t graphics, PromptDevice device, const SpriteInfo& info = {})
    {
        float origW = float(int32_t(Load32(origImg + 64)));
        float origH = float(int32_t(Load32(origImg + 68)));
        float dstW  = float(int32_t(Load32(repImg + 64)));
        float dstH  = float(int32_t(Load32(repImg + 68)));
        if (origW <= 0.0f || origH <= 0.0f || dstW <= 0.0f || dstH <= 0.0f) return;

        float fitA[9], finalM[9];
        BuildFitMatrix(origW, origH, dstW, dstH, device, info, fitA);
        MulMat3(baseMat, fitA, finalM);

        ScopedGuestFrame frame(ctx, 192);
        uint32_t matAddr = frame.Alloc(36);
        uint32_t imgSlot = frame.Alloc(8);
        uint32_t animObj = gameAnim;
        if (!PlausibleGuest(animObj))
            animObj = frame.Alloc(72); // zeroed dummy GameAnim (byte +64 == 0 => not dimmed)
        if (!matAddr || !imgSlot || !animObj) return;

        for (int i = 0; i < 9; ++i)
            StoreFloat(matAddr + uint32_t(i * 4), finalM[i]);
        Store32(imgSlot, repImg);

        t_inPromptDraw = true;
        CallGuestFn(ctx, base, __imp__sub_8218E910, { animObj, imgSlot, matAddr, graphics });
        t_inPromptDraw = false;
    }

    enum class TutorialKind { None, Aim, Fire, Nudge, SlowAim, Pause, SpeedUp };

    // Read the root PopAnim timeline frame (GameAnim +152 -> PopAnim +216 -> PASpriteInst +28)
    // to distinguish all six controller tutorials while leaving the HUD arrow lessons (323..820) untouched.
    TutorialKind ActiveTutorialKind(uint32_t gameAnim)
    {
        if (!PlausibleGuest(gameAnim)) return TutorialKind::None;
        uint32_t popAnim = Load32(gameAnim + 152);
        if (!PlausibleGuest(popAnim)) return TutorialKind::None;
        uint32_t mainInst = Load32(popAnim + 216);
        if (!PlausibleGuest(mainInst)) return TutorialKind::None;
        float f = LoadFloat(mainInst + 28);
        if (!std::isfinite(f)) return TutorialKind::None;
        if (f >= 1.0f && f < 162.0f)    return TutorialKind::Aim;
        if (f >= 162.0f && f < 323.0f)  return TutorialKind::Fire;
        if (f >= 821.0f && f < 985.0f)  return TutorialKind::Nudge;
        if (f >= 985.0f && f < 1155.0f) return TutorialKind::SlowAim;
        if (f >= 1155.0f && f < 1320.0f) return TutorialKind::Pause;
        if (f >= 1320.0f && f < 1485.0f) return TutorialKind::SpeedUp;
        return TutorialKind::None;
    }

    bool NeedsTutorialReplacement(TutorialKind kind, PromptDevice device)
    {
        if (kind == TutorialKind::None) return false;
        if (device != PromptDevice::Xbox) return true;
        switch (kind)
        {
        case TutorialKind::Fire:    return MappedBit(PromptAction::A) != 12;
        case TutorialKind::Nudge:   return MappedBit(PromptAction::LB) != 8 || MappedBit(PromptAction::RB) != 9;
        case TutorialKind::Pause:   return MappedBit(PromptAction::Start) != 4;
        case TutorialKind::SpeedUp: return MappedBit(PromptAction::X) != 14;
        default:                    return false;
        }
    }

    // All six controller lessons share backgrounds_990x695 plus per-lesson highlights/arrows.
    // Draw the active keys in its local coordinates, retaining the panel's animation.
    bool DrawLesson(PPCContext& ctx, uint8_t* base, const SpriteInfo& info, uint32_t anim,
                    uint32_t original, uint32_t matrix, uint32_t graphics, NativePromptRefs& refs)
    {
        TutorialKind kind = ActiveTutorialKind(anim);
        PromptDevice device = PromptActiveDevice();
        // The controller base precedes its decorative layers in this animation.
        // Keep native details if the base could not be replaced.
        static thread_local uint32_t replacedAnim = 0;
        static thread_local TutorialKind replacedKind = TutorialKind::None;
        static thread_local PromptDevice replacedDevice = PromptDevice::Xbox;
        if (info.lesson == Lesson::Controller) replacedAnim = 0;
        if (!NeedsTutorialReplacement(kind, device)) return false;
        if (info.lesson == Lesson::Detail)
            return replacedAnim == anim && replacedKind == kind && replacedDevice == device;

        float origW = float(int32_t(Load32(original + 64)));
        float origH = float(int32_t(Load32(original + 68)));
        if (origW <= 0.0f || origH <= 0.0f) return false;

        float parent[9];
        for (int i = 0; i < 9; ++i) parent[i] = LoadFloat(matrix + 4 * i);

        auto resolveNudgePair = [&](PromptAction& leftAct, PromptAction& rightAct) -> bool
        {
            if (device != PromptDevice::Keyboard)
            {
                leftAct = PromptAction::LB;
                rightAct = PromptAction::RB;
                return true;
            }
            if (ResolveBoundVk(PromptAction::LB, 0) && ResolveBoundVk(PromptAction::RB, 0))
            {
                leftAct = PromptAction::LB;
                rightAct = PromptAction::RB;
                return true;
            }
            if (ResolveBoundVk(PromptAction::DPadL, 0) && ResolveBoundVk(PromptAction::DPadR, 0))
            {
                leftAct = PromptAction::DPadL;
                rightAct = PromptAction::DPadR;
                return true;
            }
            return false;
        };

        const auto& settings = GetInputSettings();
        const bool mouse = device == PromptDevice::Keyboard && settings.mouseAim && (settings.p1Inputs & kInputMouse);
        const bool usingMouse = mouse && settings.buttonPrompts == "auto" &&
            g_lastDevice[0].load(std::memory_order_relaxed) == kMouseActivity;

        auto fittedWidthFrac = [&](uint32_t image) -> float
        {
            float dstW = float(int32_t(Load32(image + 64)));
            float dstH = float(int32_t(Load32(image + 68)));
            if (origW <= 0.0f || origH <= 0.0f || dstW <= 0.0f || dstH <= 0.0f) return 0.8f;
            float fitA[9];
            BuildFitMatrix(origW, origH, dstW, dstH, device, {}, fitA);
            return (dstW * fitA[0]) / origW;
        };

        // Right-side "OK" prompt in the Nudge tutorial: replace the Xbox bumper + D-pad
        // with the scroll-wheel mouse icon (when using mouse) or the active key/bumper pair.
        if (info.lesson == Lesson::NudgeOk)
        {
            if (kind != TutorialKind::Nudge) return true;
            auto drawOkImage = [&](uint32_t image, float cxFrac, float s = 0.612f)
            {
                if (!image) return false;
                // Uniform scale (198 / (471 * 0.68655) ~= 0.612) matches 204x198 OK button height without squishing.
                float cx = origW * cxFrac;
                float cy = origH * 0.65f;
                float local[9] = { s, 0, cx - 0.5f * origW * s, 0, s, cy - 0.5f * origH * s, 0, 0, 1 };
                float final[9];
                MulMat3(parent, local, final);
                DrawFittedReplacement(ctx, base, anim, original, image, final, graphics, device);
                return true;
            };
            PromptAction leftAct = PromptAction::LB, rightAct = PromptAction::RB;
            bool hasPair = resolveNudgePair(leftAct, rightAct);
            if (usingMouse || (mouse && !hasPair))
            {
                uint32_t wheelImg = GetOrCreateKeyPrompt(ctx, base, 0, info.pressed, "MWHEEL", ArrowDir::None);
                return drawOkImage(wheelImg, 0.34f);
            }
            if (!hasPair) return true;

            auto okKey = [&](PromptAction action)
            {
                SpriteInfo part;
                part.lesson = info.lesson;
                part.action = action;
                part.pressed = info.pressed;
                return ResolveReplacementImage(ctx, base, part, device, refs);
            };
            uint32_t left = okKey(leftAct), right = okKey(rightAct);
            if (!left || !right) return false;
            float wL = fittedWidthFrac(left), wR = fittedWidthFrac(right);
            float s = std::min(0.612f, 1.24f / std::max(1.0f, wL + wR));
            float gap = 0.11f;
            float leftEdge = (wL > 0.9f || wR > 0.9f) ? 0.04f : 0.13f;
            float cxL = leftEdge + 0.5f * wL * s;
            float cxR = leftEdge + wL * s + gap + 0.5f * wR * s;
            drawOkImage(left, cxL, s);
            return drawOkImage(right, cxR, s);
        }

        if (info.lesson != Lesson::Controller) return false;

        const float halfW = origW * 0.5f;
        const float halfH = origH * 0.5f;
        auto lessonImage = [&](PromptAction action)
        {
            SpriteInfo part;
            part.lesson = info.lesson;
            part.action = action;
            part.dialogue = true;
            part.highRes = true;
            return ResolveReplacementImage(ctx, base, part, device, refs);
        };
        auto placeImage = [&](uint32_t image, float centerFrac, float scale, bool single)
        {
            if (!image) return false;
            // Wide keys (Space, Shift, Enter, etc.) already get a width boost in BuildFitMatrix; keep them balanced.
            int imgW = int(int32_t(Load32(image + 64)));
            int imgH = int(int32_t(Load32(image + 68)));
            float s = (single && imgW > imgH * 1.25f) ? scale * 0.78f : scale;
            float cx = origW * centerFrac;
            float local[9] = { s, 0, cx - halfW * s, 0, s, halfH * (1.0f - s), 0, 0, 1 };
            float final[9];
            MulMat3(parent, local, final);
            DrawFittedReplacement(ctx, base, anim, original, image, final, graphics, device);
            return true;
        };

        auto place = [&](PromptAction action, float centerFrac, float scale, bool single)
        {
            return placeImage(lessonImage(action), centerFrac, scale, single);
        };
        auto placePair = [&](PromptAction a, PromptAction b)
        {
            uint32_t left = lessonImage(a), right = lessonImage(b);
            if (!left || !right) return false;
            float wL = fittedWidthFrac(left), wR = fittedWidthFrac(right);
            float gap = 0.09f;
            float scale = std::min(0.54f, (1.08f - gap) / std::max(0.01f, wL + wR));
            float total = (wL + wR) * scale + gap;
            float x0 = 0.5f - total * 0.5f;
            placeImage(left, x0 + 0.5f * wL * scale, scale, false);
            return placeImage(right, x0 + wL * scale + gap + 0.5f * wR * scale, scale, false);
        };
        auto placeFallbackLabel = [&](const char* text)
        {
            uint32_t image = GetOrCreateKeyPrompt(ctx, base, 0, false, text, ArrowDir::None, true);
            if (!image) return false;
            int imgW = int(int32_t(Load32(image + 64)));
            int imgH = int(int32_t(Load32(image + 68)));
            float s = (imgW > imgH * 1.25f) ? 0.58f * 0.78f : 0.58f;
            float local[9] = { s, 0, halfW * (1.0f - s), 0, s, halfH * (1.0f - s), 0, 0, 1 };
            float final[9];
            MulMat3(parent, local, final);
            DrawFittedReplacement(ctx, base, anim, original, image, final, graphics, device);
            return true;
        };

        auto drawBase = [&]() -> bool
        {
            switch (kind)
            {
            case TutorialKind::Fire:
                return place(PromptAction::A, 0.5f, 0.58f, true);

            case TutorialKind::Nudge:
            {
                PromptAction leftAct = PromptAction::LB, rightAct = PromptAction::RB;
                bool hasPair = resolveNudgePair(leftAct, rightAct);
                if (usingMouse || (mouse && !hasPair))
                    return placeFallbackLabel("MWHEEL");
                if (hasPair)
                {
                    return placePair(leftAct, rightAct);
                }
                return placeFallbackLabel("AIM");
            }

            case TutorialKind::SlowAim:
            {
                if (device != PromptDevice::Keyboard)
                {
                    return placePair(PromptAction::LT, PromptAction::RT);
                }
                PromptAction slowAct = PromptAction::LT;
                if (!ResolveBoundVk(PromptAction::LT, 0))
                {
                    if (ResolveBoundVk(PromptAction::RT, 0)) slowAct = PromptAction::RT;
                    else return placeFallbackLabel(mouse ? "MWHEEL" : "-");
                }
                return place(slowAct, 0.5f, 0.58f, true);
            }

            case TutorialKind::Pause:
                return place(PromptAction::Start, 0.5f, 0.58f, true);

            case TutorialKind::SpeedUp:
                return place(PromptAction::X, 0.5f, 0.58f, true);

            case TutorialKind::Aim:
            default:
                if (device == PromptDevice::Keyboard && ResolveBoundVk(PromptAction::LStickL, 0)
                    && ResolveBoundVk(PromptAction::LStickR, 0))
                {
                    return placePair(PromptAction::LStickL, PromptAction::LStickR);
                }
                if (device == PromptDevice::Keyboard)
                    return placeFallbackLabel(mouse ? "MOUSE" : "AIM");
                if (uint32_t stick = PadImage(ctx, base, device, 16, false))
                {
                    float local[9] = { 0.58f, 0, halfW * 0.42f, 0, 0.58f, halfH * 0.42f, 0, 0, 1 }, final[9];
                    MulMat3(parent, local, final);
                    DrawFittedReplacement(ctx, base, anim, original, stick, final, graphics, device);
                    return true;
                }
                return false;
            }
        };
        if (!drawBase()) return false;
        replacedAnim = anim;
        replacedDevice = device;
        replacedKind = kind;
        return true;
    }
}

// ---- Public API (button_prompts.h) ----

void PromptNotifyKeyboardInput(int vk)
{
    if (vk <= 0 || vk >= 256 || IsShortcutKey(vk)) return;
    int player = KeyPlayerForVk(vk);
    if (player < 0) return;
    if (player == MouseInputPlayer()) MouseAimPadUsed();
    g_lastDevice[player].store(int(PromptDevice::Keyboard), std::memory_order_relaxed);
}

void PromptNotifyNavigationKey()
{
    MouseAimPadUsed();
    g_lastDevice[0].store(int(PromptDevice::Keyboard), std::memory_order_relaxed);
}

void PromptNotifyMouseInput()
{
    int player = MouseInputPlayer();
    const auto& settings = GetInputSettings();
    if (MouseMultiplayerLobbyOpen() && (settings.p2Inputs & kInputMouse))
    {
        bool joined = false;
        player = (settings.p1Inputs & kInputMouse) ? MouseLobbySelection(joined) : 1;
    }
    if (settings.mouseAim && ((player ? settings.p2Inputs : settings.p1Inputs) & kInputMouse))
        g_lastDevice[player].store(kMouseActivity, std::memory_order_relaxed);
}

void PromptNotifyControllerInput(int player, int host)
{
    g_lastDevice[player].store(kHostActivity + host, std::memory_order_relaxed);
}

void PromptControllerChanged(int host)
{
    for (auto& last : g_lastDevice)
    {
        int old = kHostActivity + host;
        last.compare_exchange_strong(old, -1);
    }
}

PromptDevice PromptActiveDevice(int player)
{
    if (player < 0 || player > 1) player = 0;
    const std::string& mode = GetInputSettings().buttonPrompts;
    if (mode == "playstation") return PromptDevice::PlayStation;
    if (mode == "switch") return PromptDevice::Switch;
    if (mode == "xbox")     return PromptDevice::Xbox;
    if (mode == "keyboard") return PromptDevice::Keyboard;

    int last = g_lastDevice[player].load(std::memory_order_relaxed);
    const auto& cfg = GetInputSettings();
    const uint32_t mask = player ? cfg.p2Inputs : cfg.p1Inputs;
    if (last >= kHostActivity && last < kHostActivity + 2)
    {
        int host = last - kHostActivity;
        if (mask & (kInputController1 << host))
        {
            int dev = HostControllerPromptDevice(host);
            if (dev >= 0) return PromptDevice(dev);
        }
    }
    if (last == kMouseActivity && cfg.mouseAim && (mask & kInputMouse)) return PromptDevice::Keyboard;
    if (last == int(PromptDevice::Keyboard) && (mask & (kInputKeyboard1 | kInputKeyboard2)))
        return PromptDevice::Keyboard;

    // Auto default before any input: connected controller's device type, else Keyboard.
    int connected = PlayerConnectedControllerDevice(player);
    return connected >= 0 ? PromptDevice(connected) : PromptDevice::Keyboard;
}

std::string PromptKeyCapLabel(int vk)
{
    if (vk <= 0) return "-";
    if (vk >= 'A' && vk <= 'Z') return std::string(1, char(vk));
    if (vk >= '0' && vk <= '9') return std::string(1, char(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return "F" + std::to_string(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "N" + std::to_string(vk - VK_NUMPAD0);

    switch (vk)
    {
    case VK_SPACE:      return "SPACE";
    case VK_RETURN:     return "ENTER";
    case VK_ESCAPE:     return "ESC";
    case VK_TAB:        return "TAB";
    case VK_BACK:       return "BKSP";
    case VK_DELETE:     return "DEL";
    case VK_INSERT:     return "INS";
    case VK_HOME:       return "HOME";
    case VK_END:        return "END";
    case VK_PRIOR:      return "PGUP";
    case VK_NEXT:       return "PGDN";
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:     return "SHIFT";
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:   return "CTRL";
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:      return "ALT";
    case VK_CAPITAL:    return "CAPS";
    case VK_UP:         return "UP";
    case VK_DOWN:       return "DN";
    case VK_LEFT:       return "LT";
    case VK_RIGHT:      return "RT";
    case VK_MULTIPLY:   return "*";
    case VK_ADD:        return "+";
    case VK_SUBTRACT:   return "-";
    case VK_DECIMAL:    return ".";
    case VK_DIVIDE:     return "/";
    case VK_OEM_1:      return ";";
    case VK_OEM_PLUS:   return "=";
    case VK_OEM_COMMA:  return ",";
    case VK_OEM_MINUS:  return "-";
    case VK_OEM_PERIOD: return ".";
    case VK_OEM_2:      return "/";
    case VK_OEM_3:      return "`";
    case VK_OEM_4:      return "[";
    case VK_OEM_5:      return "\\";
    case VK_OEM_6:      return "]";
    case VK_OEM_7:      return "'";
    default:            return "?";
    }
}

// ---- Guest Engine Hooks ----

// GameAnim::PopAnimImageDraw(GameAnim* r3, int id r4, PASpriteInst* r5, PAObjectInst* r6,
//                            SexyMatrix3* r7, Sexy::Image* r8, PAImage* r9, Sexy::Graphics* r10)
PPC_FUNC(sub_8218EF20)
{
    uint32_t gameAnim   = ctx.r3.u32;
    uint32_t spriteInst = ctx.r5.u32;
    uint32_t objInst    = ctx.r6.u32;
    uint32_t matPtr     = ctx.r7.u32;
    uint32_t origImg    = ctx.r8.u32;
    uint32_t graphics   = ctx.r10.u32;

    // Let GameAnim run first so hidden layers, text overrides, and GameAnim's own image
    // replacements are preserved. If it returns 1, PopAnim is about to draw `origImg`.
    __imp__sub_8218EF20(ctx, base);
    if (ctx.r3.s32 != 1 || t_inPromptDraw)
        return;

    if (!PlausibleGuest(origImg) || !PlausibleGuest(matPtr) || !PlausibleGuest(graphics))
        return;

    SpriteInfo info = ClassifyGuestImage(origImg, spriteInst, objInst);
    // speechbubble.pam draws speechbubble/bubble first and then dialog_abutton_204x198
    // inside the same GameAnim. Track that active GameAnim directly so speech bubbles
    // always get the click icon immediately from frame 1 (even mid-level when gameplay
    // pauses), while clickable menu/Victory buttons never do.
    static thread_local uint32_t t_speechBubbleAnim = 0;
    if (info.speechBubbleBg)
    {
        t_speechBubbleAnim = gameAnim;
        ctx.r3.s64 = 1;
        return;
    }
    if (gameAnim != t_speechBubbleAnim)
        t_speechBubbleAnim = 0;
    else if (info.action == PromptAction::A)
        info.dialogue = true;

    if (info.lesson == Lesson::None && info.action == PromptAction::None) return;
    NativePromptRefs refs(ctx, base);
    if (info.lesson != Lesson::None && DrawLesson(ctx, base, info, gameAnim, origImg, matPtr, graphics, refs))
    {
        ctx.r3.s64 = 2;
        return;
    }
    if (info.action == PromptAction::None)
    {
        ctx.r3.s64 = 1;
        return;
    }

    const PromptDevice device = PromptActiveDevice(info.player);
    uint32_t repImg = ResolveReplacementImage(ctx, base, info, device, refs);
    if (!repImg)
    {
        ctx.r3.s64 = 1;
        return;
    }

    float baseMat[9];
    for (int i = 0; i < 9; ++i)
        baseMat[i] = LoadFloat(matPtr + uint32_t(i * 4));

    DrawFittedReplacement(ctx, base, gameAnim, origImg, repImg, baseMat, graphics, device, info);
    ctx.r3.s64 = 2; // Tell PopAnim::DrawSprite we already drew the replacement.
}

// GameAnim::DrawReplacementImage(GameAnim* r3, ImageEntry* r4, SexyMatrix3* r5, Sexy::Graphics* r6)
PPC_FUNC(sub_8218E910)
{
    if (t_inPromptDraw)
    {
        __imp__sub_8218E910(ctx, base);
        return;
    }

    uint32_t gameAnim = ctx.r3.u32;
    uint32_t entryPtr = ctx.r4.u32;
    uint32_t matPtr   = ctx.r5.u32;
    uint32_t graphics = ctx.r6.u32;

    if (PlausibleGuest(entryPtr) && PlausibleGuest(graphics))
    {
        uint32_t origImg = Load32(entryPtr);
        if (PlausibleGuest(origImg))
        {
            SpriteInfo info = ClassifyGuestImage(origImg, 0, 0);
            if (info.action != PromptAction::None)
            {
                const PromptDevice device = PromptActiveDevice(info.player);
                NativePromptRefs refs(ctx, base);
                if (uint32_t repImg = ResolveReplacementImage(ctx, base, info, device, refs))
                {
                    float baseMat[9] = { 1, 0, 0,  0, 1, 0,  0, 0, 1 };
                    if (PlausibleGuest(matPtr))
                    {
                        for (int i = 0; i < 9; ++i)
                            baseMat[i] = LoadFloat(matPtr + uint32_t(i * 4));
                    }
                    DrawFittedReplacement(ctx, base, gameAnim, origImg, repImg, baseMat, graphics, device, info);
                    return;
                }
            }
        }
    }

    ctx.r3.u64 = gameAnim;
    ctx.r4.u64 = entryPtr;
    ctx.r5.u64 = matPtr;
    ctx.r6.u64 = graphics;
    __imp__sub_8218E910(ctx, base);
}

// Sexy::Graphics::DrawImage(Sexy::Graphics* r3, Sexy::Image* r4, int x r5, int y r6)
PPC_FUNC(sub_823C1568)
{
    if (t_inPromptDraw)
    {
        __imp__sub_823C1568(ctx, base);
        return;
    }

    uint32_t graphics = ctx.r3.u32;
    uint32_t origImg  = ctx.r4.u32;
    uint64_t rawX     = ctx.r5.u64;
    uint64_t rawY     = ctx.r6.u64;
    int32_t  drawX    = ctx.r5.s32;
    int32_t  drawY    = ctx.r6.s32;

    if (PlausibleGuest(origImg) && PlausibleGuest(graphics))
    {
        SpriteInfo info = ClassifyGuestImage(origImg, 0, 0);
        if (info.action != PromptAction::None)
        {
            const PromptDevice device = PromptActiveDevice(info.player);
            NativePromptRefs refs(ctx, base);
            if (uint32_t repImg = ResolveReplacementImage(ctx, base, info, device, refs))
            {
                float sx = LoadFloat(graphics + 16);
                float sy = LoadFloat(graphics + 20);
                if (!std::isfinite(sx) || sx == 0.0f) sx = 1.0f;
                if (!std::isfinite(sy) || sy == 0.0f) sy = 1.0f;
                float baseMat[9] = {
                    sx,   0.0f, float(drawX),
                    0.0f, sy,   float(drawY),
                    0.0f, 0.0f, 1.0f
                };
                DrawFittedReplacement(ctx, base, 0, origImg, repImg, baseMat, graphics, device, info);
                return;
            }
        }
    }

    ctx.r3.u64 = graphics;
    ctx.r4.u64 = origImg;
    ctx.r5.u64 = rawX;
    ctx.r6.u64 = rawY;
    __imp__sub_823C1568(ctx, base);
}

namespace
{
    std::string ActiveKey(PromptAction action)
    {
        int vk = ResolveBoundVk(action, 0);
        if (!vk) return {};
        if (vk == VK_LEFT) return "LEFT";
        if (vk == VK_RIGHT) return "RIGHT";
        if (vk == VK_DOWN) return "DOWN";
        return PromptKeyCapLabel(vk);
    }
}

std::string PromptWorldLabel(bool next)
{
    auto action = next ? PromptAction::RB : PromptAction::LB;
    if (PromptActiveDevice() == PromptDevice::Keyboard) return ActiveKey(action);
    int bit = MappedBit(action);
    return bit < 0 ? "" : PadName(PromptActiveDevice(), bit);
}

PPC_FUNC_IMPL(__imp__sub_821E7B30); // HowToPlayWidget::Draw
PPC_FUNC_IMPL(__imp__sub_82141CE0); // wstring::assign(source, offset, count)
PPC_FUNC_IMPL(__imp__sub_82230700); // Rebuild the text label's layout

namespace
{
    void AssignText(PPCContext& ctx, uint8_t* base, uint32_t addr, const std::u16string& desired)
    {
        PPCContext call = ctx;
        uint32_t length = uint32_t(desired.size());
        ScopedGuestFrame frame(call, 64 + 2 * length);
        uint32_t source = frame.Alloc(24), chars = frame.Alloc(2 * (length + 1));
        Store32(source, chars);
        Store32(source + 16, length);
        Store32(source + 20, std::max(8u, length));
        for (uint32_t i = 0; i < length; ++i) Store16(chars + 2*i, desired[i]);
        Store16(chars + 2*length, 0);
        CallGuestFn(call, base, __imp__sub_82141CE0, {addr, source, 0, length});
    }

    std::string ControlName(PromptDevice dev, PromptAction action)
    {
        if (dev == PromptDevice::Keyboard) return ActiveKey(action);
        int bit = MappedBit(action);
        return bit < 0 ? "" : PadName(dev, bit);
    }

    bool NeedsDeviceText(PromptDevice dev)
    {
        if (dev != PromptDevice::Xbox) return true;
        const auto& map = GetInputSettings().buttonMap;
        for (int bit : {4, 8, 9, 12, 13, 14, 15})
            if (map[bit] != (1u << bit)) return true;
        return false;
    }

    std::string ControllerControlsText(PromptDevice dev)
    {
        using A = PromptAction;
        auto name = [&](A action) { return ControlName(dev, action); };
        std::string triggers = std::string(PadName(dev, 10)) + " or " + PadName(dev, 11);
        std::string text = "Aim with the left stick.";
        auto add = [&](A action, const char* verb, const char* description) {
            auto binding = name(action);
            if (!binding.empty()) text += std::string("\n\n") + verb + binding + description;
        };
        add(A::A, "Press ", " to fire.");
        text += "\n\nHold " + triggers + " to aim slowly.";
        auto left = name(A::LB), right = name(A::RB);
        if (!left.empty() && !right.empty())
            text += "\n\nTap " + left + " or " + right + " to aim in small steps.";
        add(A::X, "Hold ", " to speed up the bucket and moving pegs.");
        add(A::Start, "Press ", " to pause.");
        return text;
    }

    std::string SpeedInstruction(const std::string& key, bool mouse)
    {
        if (key.empty()) return mouse ? "Hold right-click" : "";
        return "Hold " + key + (mouse ? " or right-click" : "");
    }

    std::string KeyboardControls()
    {
        using A = PromptAction;
        const auto& settings = GetInputSettings();
        bool mouse = settings.mouseAim && (settings.p1Inputs & kInputMouse);
        std::string text;
        auto line = [&](const std::string& value) {
            if (!text.empty()) text += "\n\n";
            text += value;
        };
        auto pair = [](A a, A b) -> std::string {
            auto first = ActiveKey(a), second = ActiveKey(b);
            return first.empty() || second.empty() ? std::string{} : first + " and " + second;
        };
        auto aim = pair(A::LStickL, A::LStickR);
        if (!aim.empty()) line("Aim with " + aim + (mouse ? " or move the mouse." : "."));
        else if (mouse) line("Move the mouse to aim.");
        auto fire = ActiveKey(A::A);
        if (!fire.empty()) line("Press " + fire + (mouse ? " or left-click to fire." : " to fire."));
        else if (mouse) line("Left-click to fire.");
        auto slow = ActiveKey(A::LT);
        if (slow.empty()) slow = ActiveKey(A::RT);
        if (!slow.empty() && !aim.empty()) line("Hold " + slow + " while aiming to move more slowly.");
        auto fine = pair(A::LB, A::RB);
        if (fine.empty()) fine = pair(A::DPadL, A::DPadR);
        if (!fine.empty()) line("Tap " + fine + " to aim in small steps.");
        if (mouse) line("Use the mouse wheel to fine-tune your aim.");
        auto speed = SpeedInstruction(ActiveKey(A::X), mouse);
        if (!speed.empty()) line(speed + " to speed up the bucket and moving pegs.");
        auto pause = ActiveKey(A::Start);
        if (!pause.empty()) line("Press " + pause + " to pause.");
        if ((aim.empty() || fire.empty()) && !mouse)
            line("Assign aim and fire keys in the Controls tab in settings.");
        return text;
    }

    std::u16string DeviceHelp(const std::u16string& original, bool party, PromptDevice dev)
    {
        if (!party)
        {
            auto controls = dev == PromptDevice::Keyboard ? KeyboardControls() : ControllerControlsText(dev);
            return {controls.begin(), controls.end()};
        }
        auto text = original;
        auto start = text.find(u"Once you've taken your shot");
        if (start == text.npos) return text;
        auto end = text.find(u'.', start);
        if (end == text.npos) return text;
        auto hold = ActiveKey(PromptAction::Y);
        auto up = ActiveKey(PromptAction::LStickU), down = ActiveKey(PromptAction::LStickD);
        std::string sentence = hold.empty() || up.empty() || down.empty()
            ? "To view other boards after shooting, bind Y, Aim Up and Aim Down in Controls."
            : "After shooting, hold " + hold + " and press " + up + " or " + down + " to view other boards.";
        if (dev != PromptDevice::Keyboard)
            sentence = "After shooting, hold " + ControlName(dev, PromptAction::Y) +
                       " and move the left stick up or down to view other boards.";
        text.replace(start, end - start + 1, std::u16string(sentence.begin(), sentence.end()));
        return text;
    }

    // The native widget owns a title, body and container per topic (sub_821E7730).
    // Keep its original localized text and reflow only when the requested copy changes.
    void UpdateHelp(PPCContext& ctx, uint8_t* base, uint32_t widget)
    {
        uint32_t topic = Load32(widget + 1224);
        if ((topic != 0 && topic != 11) || topic >= Load32(widget + 1228)) return;
        uint32_t items = Load32(widget + 1904);
        uint32_t slot = items + topic * 12 + 4;
        if (!PlausibleGuest(items) || slot + 4 > Load32(widget + 1908)) return;
        uint32_t body = Load32(slot);
        if (!PlausibleGuest(body)) return;
        uint32_t addr = body + 216;
        uint32_t size = Load32(addr + 16), cap = Load32(addr + 20);
        uint32_t data = cap >= 8 ? Load32(addr) : addr;
        if (!PlausibleGuest(data) || !size || size > cap || size > 2048) return;
        // Avoid rebuilding strings on every frame of an open help page.
        struct Copy
        {
            std::u16string original, replacement;
            uint32_t body = 0, data = 0, inputs = 0;
            bool mouse = false;
            PromptDevice device = PromptDevice::Xbox;
            decltype(Settings::buttonMap) buttons{};
            decltype(Settings::keys) keys{};
            decltype(Settings::shortcuts) shortcuts{};
        };
        static thread_local Copy saved[2];
        auto& copy = saved[topic == 11];
        const auto& settings = GetInputSettings();
        auto device = PromptActiveDevice();
        bool replace = NeedsDeviceText(device);
        const auto& last = replace ? copy.replacement : copy.original;
        if (copy.body == body && copy.data == data && last.size() == size &&
            copy.device == device && copy.inputs == settings.p1Inputs &&
            copy.mouse == settings.mouseAim && Load16(data) == last.front() &&
            !memcmp(copy.buttons, settings.buttonMap, sizeof(copy.buttons)) &&
            !memcmp(copy.keys, settings.keys, sizeof(copy.keys)) &&
            !memcmp(copy.shortcuts, settings.shortcuts, sizeof(copy.shortcuts))) return;

        std::u16string current(size, 0);
        for (uint32_t i = 0; i < size; ++i) current[i] = Load16(data + 2*i);

        if (current != copy.replacement && current != copy.original)
        {
            // Leave other languages and custom help pages intact.
            if (current.find(topic ? u"hold down the Y button" : u"Aim with the left stick.") == current.npos) return;
            copy.original = current;
        }
        copy.body = body;
        copy.data = data;
        copy.inputs = settings.p1Inputs;
        copy.mouse = settings.mouseAim;
        copy.device = device;
        memcpy(copy.buttons, settings.buttonMap, sizeof(copy.buttons));
        memcpy(copy.keys, settings.keys, sizeof(copy.keys));
        memcpy(copy.shortcuts, settings.shortcuts, sizeof(copy.shortcuts));
        if (replace) copy.replacement = DeviceHelp(copy.original, topic == 11, device);
        const auto& desired = replace ? copy.replacement : copy.original;
        if (desired == current || desired.empty() || desired.size() > 2048) return;

        AssignText(ctx, base, addr, desired);
        PPCContext call = ctx;
        CallGuestFn(call, base, __imp__sub_82230700, {body});
        copy.data = Load32(addr + 20) >= 8 ? Load32(addr) : addr;
    }
}

PPC_FUNC(sub_821E7B30)
{
    UpdateHelp(ctx, base, ctx.r3.u32);
    __imp__sub_821E7B30(ctx, base);
}


// StringManager::Get returns a caller-owned wstring. Edit only that copy,
// never the shared language table or the key passed to the lookup.
PPC_FUNC_IMPL(__imp__sub_8229ED20);
namespace
{
    std::string Instruction(const std::string& id, PromptDevice dev)
    {
        using A = PromptAction;
        auto key = [&](A action) { return ControlName(dev, action); };
        const bool kb = dev == PromptDevice::Keyboard;
        const auto& settings = GetInputSettings();
        const bool mouse = kb && settings.mouseAim && (settings.p1Inputs & kInputMouse);
        if (id == "MPLobby_InviteB")
        {
            if (settings.mouseAim && (settings.p2Inputs & kInputMouse)) return "Click here to join";
            if (int vk = ResolveBoundVk(A::A, 1)) return "Press " + PromptKeyCapLabel(vk) + " to join";
            if (settings.p2Inputs & (kInputController1 | kInputController2))
            {
                int family = PlayerConnectedControllerDevice(1);
                if (!settings.buttonMap[12]) return "Bind Player 2's confirm button in Controls";
                if (family < 0) return "Join with Player 2's controller";
                auto p2 = PromptActiveDevice(1);
                if (p2 == PromptDevice::Keyboard) p2 = PromptDevice(family);
                auto confirm = ControlName(p2, A::A);
                if (!confirm.empty()) return "Press " + confirm + " on Player 2's controller";
            }
            return "Assign Player 2 in Controls";
        }
        if (id == "MPLobby_InviteA") return key(A::X).empty() ? "Invite" : "Press " + key(A::X) + " to invite";
        if (id == "MPInGame_PressToView") return key(A::Y).empty() ? "View other boards" : "Hold " + key(A::Y) + " to view other boards";
        if (id == "Hud_ReplayEnd")
        {
            std::string result = "Instant replay finished!";
            if (!key(A::B).empty()) result += "\nPress " + key(A::B) + " to return to the game.";
            if (!key(A::Y).empty()) result += "\nPress " + key(A::Y) + " to watch again.";
            return result;
        }
        if (id == "TutorialAimingText")
        {
            if (!kb) return "Aim with the left stick.";
            auto left = key(A::LStickL), right = key(A::LStickR);
            if (!left.empty() && !right.empty()) return "Aim with " + left + " and " + right + (mouse ? " or move the mouse." : ".");
            return mouse ? "Move the mouse to aim." : "Bind AimLeft and AimRight in Controls.";
        }
        if (id == "TutorialFiringText" && !kb && key(A::A).empty()) return "Assign Fire in Controls.";
        if (id == "TutorialFiringText")
            return key(A::A).empty() ? (mouse ? "Left-click to fire." : "Bind A in Controls to fire.") :
                "Press " + key(A::A) + (mouse ? " or left-click to fire." : " to fire.");
        if (id == "TutorialAimingStepText")
        {
            auto left = key(A::LB), right = key(A::RB);
            if (!kb && (left.empty() || right.empty())) return "Tap the D-pad to aim in small steps.";
            if (!kb) return "Tap D-pad, " + left + ", or " + right + " to aim in small steps.";
            if (left.empty() || right.empty()) { left = key(A::DPadL); right = key(A::DPadR); }
            if (left.empty() || right.empty()) return mouse ? "Use the mouse wheel to aim in small steps." : "Bind fine aim keys in Controls.";
            return "Tap " + left + " or " + right + (mouse ? ", or use the mouse wheel, to aim in small steps." : " to aim in small steps.");
        }
        if (id == "TutorialAimingSlowText")
        {
            if (!kb) return "Hold " + std::string(PadName(dev, 10)) + " or " + PadName(dev, 11) + " while aiming for better precision.";
            auto slow = ActiveKey(A::LT);
            if (slow.empty()) slow = ActiveKey(A::RT);
            if (slow.empty()) return mouse ? "Use the mouse wheel for precision." : "Bind a trigger key in Controls.";
            return "Hold " + slow + " while aiming for better precision.";
        }
        if (id == "TutorialObjective")
            return key(A::Start).empty() ? "Pause to see your objectives." : "Press " + key(A::Start) + " to see your objectives.";
        if (id == "TutorialSpeedUp")
        {
            auto speed = SpeedInstruction(key(A::X), mouse);
            return speed.empty() ? "Bind X in Controls to speed up moving pegs." : speed + " to speed up moving pegs.";
        }
        return {};
    }
}

// Keep active tutorial instruction labels synced when the player switches between
// controller and keyboard/mouse (or changes bindings / prompt style) mid-tutorial.
PPC_FUNC(sub_8218DF10)
{
    uint32_t gameAnim  = ctx.r3.u32;
    uint32_t textEntry = ctx.r4.u32;
    if (XboxLanguageId() == 1 && PlausibleGuest(gameAnim) && PlausibleGuest(textEntry))
    {
        uint32_t nameBegin = Load32(gameAnim + 116);
        uint32_t nameEnd   = Load32(gameAnim + 120);
        if (PlausibleGuest(nameEnd) && nameEnd > nameBegin)
        {
            uint32_t namePtr = Load32(nameEnd - 4);
            if (PlausibleGuest(namePtr))
            {
                std::string label = LoadCString(namePtr, 48);
                const char* id = nullptr;
                if      (label == "aim_label")      id = "TutorialAimingText";
                else if (label == "firing_label")   id = "TutorialFiringText";
                else if (label == "nudge_label")    id = "TutorialAimingStepText";
                else if (label == "slow_aim_label") id = "TutorialAimingSlowText";
                else if (label == "pause_label")    id = "TutorialObjective";
                else if (label == "speed_up_label") id = "TutorialSpeedUp";
                if (id)
                {
                    std::string desired = Instruction(id, PromptActiveDevice());
                    if (!desired.empty())
                    {
                        uint32_t wstrAddr = textEntry + 4;
                        uint32_t curSize  = Load32(wstrAddr + 16);
                        uint32_t curCap   = Load32(wstrAddr + 20);
                        uint32_t curData  = curCap >= 8 ? Load32(wstrAddr) : wstrAddr;
                        bool same = (curSize == desired.size() && PlausibleGuest(curData));
                        for (uint32_t i = 0; same && i < curSize; ++i)
                            if (Load16(curData + 2 * i) != uint16_t(uint8_t(desired[i]))) same = false;
                        if (!same)
                        {
                            PPCContext call = ctx;
                            AssignText(call, base, wstrAddr, std::u16string(desired.begin(), desired.end()));
                            if (int32_t(Load32(textEntry + 56)) > 0)
                                CallGuestFn(call, base, __imp__sub_8218DA98, { textEntry });
                        }
                    }
                }
            }
        }
    }
    __imp__sub_8218DF10(ctx, base);
}

PPC_FUNC(sub_8229ED20)
{
    uint32_t id = ctx.r5.u32, output = ctx.r3.u32;
    __imp__sub_8229ED20(ctx, base);
    uint32_t length = Load32(id + 16);
    if (length < 10 || length > 32 || length > Load32(id + 20)) return;
    auto ptr = Load32(id);
    uint16_t first = Load16(ptr);
    if (first != 'M' && first != 'T' && first != 'H') return;
    std::string key;
    for (uint32_t i = 0; i < length; ++i) key += char(Load16(ptr + 2*i));
    if (key.rfind("Tutorial", 0) != 0 && key.rfind("MPLobby_", 0) != 0 &&
        key != "Hud_ReplayEnd" && key != "MPInGame_PressToView") return;
    auto dev = PromptActiveDevice();
    if ((key != "MPLobby_InviteB" && !NeedsDeviceText(dev)) || XboxLanguageId() != 1) return;
    auto replacement = Instruction(key, dev);
    if (!replacement.empty())
        AssignText(ctx, base, output, std::u16string(replacement.begin(), replacement.end()));
}
