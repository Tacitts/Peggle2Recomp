// Standalone SDL2 regression test. Build with the runtime include directories,
// settings.cpp and section GC. Run in a separate directory without physical pads.
#include "../../runtime/input.cpp"
#include <cassert>
#include <cstdio>

static int activity = 0, lastHost = -1;
static bool overlay = false;
bool OverlayOpen() { return overlay; }
bool MouseDuelSessionActive() { return true; }
int MouseInputPlayer() { return 0; }
void MouseAimPadUsed() {}
void PromptNotifyControllerInput(int, int host) { ++activity; lastHost = host; }
void PromptControllerChanged(int) {}
void NotifyPlayer2SigninChanged(bool) {}
void Log(const char*, ...) {}

static void Pump()
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) HostControllerEvent(&ev);
    UpdateHostSdlController();
}

static int Attach(const char* name, uint16_t vendor, uint16_t product)
{
    SDL_VirtualJoystickDesc desc{};
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    desc.vendor_id = vendor;
    desc.product_id = product;
    desc.name = name;
    int index = SDL_JoystickAttachVirtualEx(&desc);
    assert(index >= 0);
    Pump();
    return index;
}

int main()
{
    SDL_SetMainReady();
    SDL_SetHint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS", "0");
    assert(SDL_Init(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) == 0);
    assert(SDL_NumJoysticks() == 0);
    auto& cfg = GetSettings();
    cfg.p1Inputs = kInputController1;
    cfg.p2Inputs = kInputController2;
    PublishInputSettings();
    int sony = Attach("DualSense Wireless Controller", 0x054c, 0x0ce6);
    auto* first = g_sdlPads[0];
    assert(first && !g_sdlPads[1]);
    assert(HostControllerPromptDevice(0) == int(PromptDevice::PlayStation));
    for (int i = 0; i < 32; ++i)
    {
        int xbox = Attach("Xbox 360 Controller", 0x045e, 0x028e);
        assert(g_sdlPads[0] == first && g_sdlPads[1] && IsPlayer2Connected());
        assert(HostControllerPromptDevice(1) == int(PromptDevice::Xbox));
        assert(SDL_JoystickDetachVirtual(xbox) == 0);
        Pump();
        assert(g_sdlPads[0] == first && !IsPlayer2Connected());
    }
    auto* joystick = SDL_GameControllerGetJoystick(first);
    auto press = [&](int down) {
        assert(SDL_JoystickSetVirtualButton(joystick, SDL_CONTROLLER_BUTTON_A, down) == 0);
        Pump();
    };
    activity = 0;
    press(1);
    Pump();
    Pump();
    press(0);
    assert(activity == 1 && lastHost == 0);
    assert(ReadHostPadP1().wButtons == XINPUT_GAMEPAD_A);
    assert(ReadHostPadP1().wButtons == 0);
    cfg.buttonMap[12] = 0;
    cfg.buttonMap[9] = XINPUT_GAMEPAD_A;
    PublishInputSettings();
    press(1);
    assert(ReadHostPadP1().wButtons == XINPUT_GAMEPAD_RIGHT_SHOULDER);
    HostControllerFocus(false);
    Pump();
    assert(ReadHostPadP1().wButtons == 0);
    press(0);
    HostControllerFocus(true);
    Pump();
    assert(ReadHostPadP1().wButtons == 0);
    overlay = true;
    press(1);
    XINPUT_GAMEPAD pad{};
    int family = -1;
    assert(ReadOverlayController(pad, family) && pad.wButtons == XINPUT_GAMEPAD_A);
    assert(family == int(PromptDevice::PlayStation));
    press(0);
    overlay = false;
    Pump();
    assert(ReadHostPadP1().wButtons == 0);
    cfg.p1Inputs = kInputMouse;
    cfg.buttonMap[12] = XINPUT_GAMEPAD_A;
    PublishInputSettings();
    Pump();
    assert(!g_sdlPads[0] && g_sdlPads[1] == first && IsPlayer2Connected());
    assert(SDL_JoystickDetachVirtual(sony) == 0);
    Pump();
    assert(!IsPlayer2Connected());
    cfg.p2Inputs = kInputMouse;
    cfg.mouseAim = false;
    PublishInputSettings();
    assert(!IsPlayer2Connected());
    cfg.mouseAim = true;
    PublishInputSettings();
    assert(IsPlayer2Connected());
    cfg.p2Inputs = kInputKeyboard1;
    cfg.keys[10][0] = cfg.shortcuts[0];
    PublishInputSettings();
    assert(!IsPlayer2Connected());
    cfg.keys[10][0] = VK_SPACE;
    PublishInputSettings();
    assert(IsPlayer2Connected());
    SDL_Quit();
    std::puts("PASS: 32 hotplug cycles, families, taps, hold, remap, focus, overlay and P2 assignments");
}
