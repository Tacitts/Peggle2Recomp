// Achievements (achievements.cpp): definitions from the game's own XDBF resource in Default.xex
// (names, descriptions, gamerscore, icons), unlocks kept in userdata\achievements.ini, and an
// Xbox-style pop-up when the game awards one (XGI app message, xmsg.cpp).
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct AchievementDef
{
    uint16_t id = 0;
    uint16_t gamerscore = 0;
    uint32_t imageId = 0;
    bool secret = false;
    std::string name, description, lockedDescription;
    int64_t unlockedAt = 0;   // unix time, 0 = locked
};

// Magical Masters DLC achievement IDs (Windy + Jimmy Master Packs, 6 achievements / +450G).
constexpr uint16_t kAchFairilyComplete     = 101; // Complete all Hallelujah Hollow levels (50G)
constexpr uint16_t kAchVivaTheViolet       = 102; // Complete all Hallelujah Hollow trials (25G)
constexpr uint16_t kAchEvenMoreCheevos     = 103; // Complete 210 optional objectives (150G)
constexpr uint16_t kAchMultiballularMadness= 104; // Complete all Jimmy's Jammin' Jaunt levels (50G)
constexpr uint16_t kAchJumpThatShark       = 105; // Complete all Jimmy's Jammin' Jaunt trials (25G)
constexpr uint16_t kAchAwwYissDatCheev     = 106; // Complete 240 optional objectives (150G)

// Parse the definitions from the game folder's Default.xex (decrypts it with XenonUtils).
// languageId: Xbox language (1 English ...). Safe to call more than once.
bool LoadAchievements(const std::filesystem::path& gameDir, uint32_t languageId);
// Same, from an already loaded guest image (base address + bytes) and the XEX header.
bool LoadAchievementsFromImage(const uint8_t* xexHeader, size_t xexSize, const uint8_t* image, uint64_t imageBase,
                               size_t imageSize, uint32_t languageId);
// Re-check whether Magical Masters DLC is installed and append its 6 achievements if present.
void RefreshDlcAchievements(const std::filesystem::path& gameDir);
std::vector<AchievementDef> Achievements();
// PNG bytes of an achievement icon (empty if not found).
std::vector<uint8_t> AchievementImage(uint32_t imageId);
// The game earned achievement `id` (guest thread): record it and queue a pop-up.
void AwardAchievement(uint32_t id);
// A sample pop-up with the current sound and volume; nothing is unlocked (the settings' test button).
void PreviewAchievementPopup();
// For the renderer: the pop-up to show now, if any (title line, detail line).
// achievementId (optional): the achievement's id, for its icon (0xFFFFFFFF: none).
bool CurrentAchievementPopup(std::string& title, std::string& detail, uint32_t* achievementId = nullptr);
// RecompLauncher achievements bridge (no-op when launched outside RecompLauncher).
void AchievementsFrame();
void AchievementsSaveLoaded();
void AchievementsShutdown();
uint32_t XboxLanguageId();   // kernel.cpp: the language the game is told
