// Standalone checks for the live lobby hit-testing code.
#include "../../runtime/mouse_aim.cpp"
#include <cassert>
#include <cstdio>

int main()
{
    auto unlocked = [](uint32_t index) { return index == 1 || index == 3; };
    assert(PlayableDuelLevel(5, 3, unlocked) == 3);
    assert(PlayableDuelLevel(5, 2, unlocked) == 1);
    assert(PlayableDuelLevel(5, 9, unlocked) == 1);
    assert(PlayableDuelLevel(1, 0, unlocked) == 1);
    assert(PlayableDuelLevel(0, 0, unlocked) == 0);
    g_duelSessionActive = true;
    g_duelCanScrollLeft = g_duelCanScrollRight = true;
    for (int n : {6, 7, 8})
    {
        g_lobbyRow = (n << 8) | ((1 << n) - 1);
        int slots = 0, last = -1;
        for (int x = 0; x < 1280; ++x)
        {
            auto hit = HitTestMultiplayerLobby(x, 120);
            if (hit.kind != LobbyHitKind::Card || last == hit.cardIdx) continue;
            assert(hit.cardIdx == (slots + 1) % n);
            last = hit.cardIdx;
            ++slots;
        }
        assert(slots == n);
        assert(HitTestMultiplayerLobby(n == 6 ? 540 : 730, 472).kind == LobbyHitKind::Settings);
    }

    // Placement 5 failed. Leave its hit target empty without moving Random.
    g_lobbyRow = (8 << 8) | 0xdf;
    assert(HitTestMultiplayerLobby(775, 120).kind == LobbyHitKind::None);
    assert(HitTestMultiplayerLobby(860, 120).cardIdx == 7);
    assert(HitTestMultiplayerLobby(960, 120).cardIdx == 0);
    for (int i = 0; i < 5; ++i) assert(HitTestDuelSettings(352 + i * 160, 298).index == i);
    for (int i = 0; i < 4; ++i)
    {
        assert(HitTestDuelSettings(572, 435 + i * 34).index == i);
        assert(HitTestDuelSettings(868, 435 + i * 34).index == i);
        assert(HitTestDuelSettings(650, 452 + i * 34).kind == DuelSettingsHitKind::None);
    }
    assert(HitTestDuelSettings(248, 312).kind == DuelSettingsHitKind::ArrowLeft);
    assert(HitTestDuelSettings(1098, 312).kind == DuelSettingsHitKind::ArrowRight);
    std::puts("PASS: 6/7/8 cards, missing placement, Random, level fallback, slots, sliders and arrows");
}
