// Standalone prompt-selection tests. See docs/DEVELOPMENT.md.
#include "../../runtime/button_prompts.cpp"
#include <cassert>

static int devices[2]{int(PromptDevice::PlayStation), int(PromptDevice::Xbox)};
int HostControllerPromptDevice(int host) { return devices[host]; }
bool MouseDuelSessionActive() { return true; }
bool MouseMultiplayerLobbyOpen() { return true; }
int MouseInputPlayer() { return 0; }
int MouseLobbySelection(bool& joined) { joined = true; return 1; }
void MouseAimPadUsed() {}

int main()
{
    using D = PromptDevice;
    using A = PromptAction;
    auto& cfg = GetSettings();
    cfg.mouseAim = true;
    cfg.p1Inputs = kInputController1 | kInputKeyboard1;
    cfg.p2Inputs = kInputMouse;
    PublishInputSettings();
    PromptNotifyControllerInput(0, 0);
    PromptNotifyMouseInput();
    assert(PromptActiveDevice() == D::PlayStation && PromptActiveDevice(1) == D::Keyboard);
    assert(Instruction("MPLobby_InviteB", D::PlayStation) == "Click here to join");
    PromptNotifyKeyboardInput('R');
    PromptNotifyKeyboardInput(VK_F1);
    assert(PromptActiveDevice() == D::PlayStation);
    PromptNotifyKeyboardInput(VK_SPACE);
    assert(PromptActiveDevice() == D::Keyboard);
    cfg.p2Inputs = kInputKeyboard2;
    PublishInputSettings();
    assert(Instruction("MPLobby_InviteB", D::Xbox) == "Press Z to join");
    cfg.p2Inputs = kInputController2;
    PublishInputSettings();
    assert(Instruction("MPLobby_InviteB", D::PlayStation).starts_with("Press A "));
    cfg.p2Inputs = 0;
    PublishInputSettings();
    assert(Instruction("MPLobby_InviteB", D::Xbox).starts_with("Assign"));
    PromptNotifyControllerInput(0, 0);
    devices[0] = int(D::Switch);
    PromptControllerChanged(0);
    assert(PromptActiveDevice() == D::Switch);
    cfg.buttonMap[8] = 0x8000;
    PublishInputSettings();
    assert(NeedsTutorialReplacement(TutorialKind::Nudge, D::Xbox));
    assert(MappedBit(A::RB) == 9 && MappedBit(A::LB) == 15);
    cfg.buttonMap[14] = 0;
    cfg.p1Inputs = kInputMouse;
    PublishInputSettings();
    assert(ControlName(D::PlayStation, A::X).empty());
    assert(Instruction("TutorialAimingSlowText", D::Keyboard).find("wheel") != std::string::npos);
    assert(Instruction("TutorialSpeedUp", D::Keyboard).find("right-click") != std::string::npos);
    std::vector<uint32_t> pixels;
    int w = 0, h = 0;
    assert(!ConvertTrimmedRgbaToArgb(std::vector<uint8_t>(16), 2, 2, false, pixels, w, h));
    // Local Duel / Peg Party post-match Continue button orb (204x198 + 139x135)
    auto contBig = ClassifyPathAndAnim("images\\720\\front_end_ui\\Multiplayer\\multiplayer_pegparty\\pegparty_continue_button\\pegparty_continue_button_204x198", "", 64, 62);
    auto contSmall = ClassifyPathAndAnim("images\\720\\front_end_ui\\Multiplayer\\multiplayer_pegparty\\pegparty_continue_button\\pegparty_continue_button_139x135", "", 44, 42);
    assert(contBig.action == A::A && !contBig.dialogue && contSmall.action == A::A && !contSmall.dialogue);
    std::puts("PASS: lobby join, input ownership, family swaps, remaps, wheel, right-click and transparent PNG");
}
