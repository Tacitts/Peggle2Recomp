// Magical Masters DLC achievement triggers (Windy & Jimmy Master Packs):
//   101 Fairily Complete       - Complete all Hallelujah Hollow levels (50G)
//   102 Viva the Violet        - Complete all Hallelujah Hollow trials (25G)
//   103 Even More Cheevos      - Complete 210 optional objectives (150G)
//   104 Multiballular Madness! - Complete all Jimmy's Jammin' Jaunt levels (50G)
//   105 Jump That Shark!       - Complete all Jimmy's Jammin' Jaunt trials (25G)
//   106 Aww yiss... Dat Cheev. - Complete 240 optional objectives (150G)
//
// Hooks the game's own stage-completion area achievement lookup (sub_821C70E0, called from
// sub_821C61F8) and optional-objective completion handler (sub_821C6C10).
#include "achievements.h"
#include "dlc/peggle2_dlc_game.h"

#include <string>

extern "C" {
REX_FUNC(__imp__sub_821C70E0);
REX_FUNC(__imp__sub_821C6C10);
}

namespace
{

bool PlausibleAddr(uint32_t a)
{
    return a >= 0x40000000u && a < 0xA0000000u;
}

// Read an Xbox 360 MSVC 2010 std::wstring (UTF-16BE, SSO threshold 8 wchar_t, size +16, cap +20) as ASCII.
std::string ReadGuestWStringAscii(uint32_t obj)
{
    if (!PlausibleAddr(obj)) return {};
    uint32_t size = Load32(obj + 16);
    uint32_t cap = Load32(obj + 20);
    if (size > 256) return {};
    uint32_t buf = (cap >= 8) ? Load32(obj + 0) : obj;
    if (!PlausibleAddr(buf)) return {};
    std::string out;
    out.reserve(size);
    for (uint32_t i = 0; i < size; ++i)
    {
        uint16_t ch = Load16(buf + i * 2);
        out.push_back(ch < 128 ? char(ch) : '?');
    }
    return out;
}

void CheckObjectiveAchievements(uint32_t profile)
{
    if (!PlausibleAddr(profile)) return;
    uint8_t objCount = Load8(profile + 104);
    if (objCount >= 210) AwardAchievement(kAchEvenMoreCheevos);
    if (objCount >= 240) AwardAchievement(kAchAwwYissDatCheev);
}

} // namespace

// Called from sub_821C61F8 (821C66F0) with:
//   r3  = std::wstring* areaName
//   r4  = bool isTrial (0 = levels, 1 = trials)
//   r15 = AchievementManager* (profile = *(r15 + 4))
//   r19 = levelIndex of the stage just completed
//   r29 = Area* (stages vector begin at +108, end at +112)
PPC_FUNC(sub_821C70E0)
{
    if (!MagicalMastersSessionActive())
    {
        __imp__sub_821C70E0(ctx, base);
        return;
    }
    std::string areaName = ReadGuestWStringAscii(ctx.r3.u32);
    const bool isWindy = (areaName == "AREA_FAIRY_TEST_NAME");
    const bool isJimmy = (areaName == "AREA_JIMMY_NAME");
    if (isWindy || isJimmy)
    {
        const bool wantTrial = (ctx.r4.u32 != 0);
        const uint32_t achMgr = ctx.r15.u32;
        const uint32_t justCompletedIdx = ctx.r19.u32;
        const uint32_t area = ctx.r29.u32;

        if (PlausibleAddr(achMgr) && PlausibleAddr(area))
        {
            const uint32_t profile = Load32(achMgr + 4);
            CheckObjectiveAchievements(profile);

            const uint32_t stagesBegin = Load32(area + 108);
            const uint32_t stagesEnd = Load32(area + 112);
            const uint32_t arrBegin = PlausibleAddr(profile) ? Load32(profile + 192) : 0;
            const uint32_t arrEnd = PlausibleAddr(profile) ? Load32(profile + 196) : 0;
            const uint32_t arrCount = (arrEnd >= arrBegin) ? ((arrEnd - arrBegin) >> 3) : 0;

            if (PlausibleAddr(stagesBegin) && stagesEnd > stagesBegin && ((stagesEnd - stagesBegin) <= 256))
            {
                bool allDone = true;
                uint32_t matched = 0;
                for (uint32_t p = stagesBegin; p < stagesEnd; p += 4)
                {
                    uint32_t stage = Load32(p);
                    if (!PlausibleAddr(stage)) continue;
                    uint32_t levelObj = Load32(stage + 148);
                    if (!PlausibleAddr(levelObj)) continue;
                    bool isTrialStage = (Load32(levelObj + 416) != 0);
                    if (isTrialStage != wantTrial) continue;
                    ++matched;
                    uint32_t idx = Load32(levelObj + 8);
                    if (idx == justCompletedIdx) continue;
                    if (!PlausibleAddr(arrBegin) || idx >= arrCount || (Load32(arrBegin + idx * 8) & 0x2u) == 0)
                    {
                        allDone = false;
                        break;
                    }
                }
                if (allDone && matched > 0)
                {
                    if (isWindy)
                        AwardAchievement(wantTrial ? kAchVivaTheViolet : kAchFairilyComplete);
                    else
                        AwardAchievement(wantTrial ? kAchJumpThatShark : kAchMultiballularMadness);
                }
            }
        }
        ctx.r3.u64 = 28; // "none" for the base 0..27 X360 table
        return;
    }
    __imp__sub_821C70E0(ctx, base);
}

// Called when an optional objective is completed: increments *(uint8_t*)(profile + 104)
// and checks base 30/60/90/120/150/180 thresholds. Extend with 210 & 240.
PPC_FUNC(sub_821C6C10)
{
    uint32_t achMgr = ctx.r3.u32;
    __imp__sub_821C6C10(ctx, base);
    if (MagicalMastersSessionActive() && PlausibleAddr(achMgr))
        CheckObjectiveAchievements(Load32(achMgr + 4));
}
