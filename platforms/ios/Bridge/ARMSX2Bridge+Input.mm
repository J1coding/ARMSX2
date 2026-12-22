// ARMSX2Bridge+Input.mm — pad, sticks, macros, rumble and button mapping
// SPDX-License-Identifier: GPL-3.0+

#import "ARMSX2BridgeInternal.h"
#import <GameController/GameController.h>
#import <MetalKit/MetalKit.h>

// Xcode names the generated Swift bridge header after the Swift module.
#import "ARMSX2iOS-Swift.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <iterator>
#include <mutex>

#include "SIO/Pad/Pad.h"
#include "SIO/Pad/PadDualshock2.h"
#include "VMManager.h"

#include "IOSRuntime.h"
#include "PadMacroPlayer.h"

static const u32 s_padButtonMap[] = {
    PadDualshock2::Inputs::PAD_UP,       // Up
    PadDualshock2::Inputs::PAD_DOWN,     // Down
    PadDualshock2::Inputs::PAD_LEFT,     // Left
    PadDualshock2::Inputs::PAD_RIGHT,    // Right
    PadDualshock2::Inputs::PAD_CROSS,    // Cross
    PadDualshock2::Inputs::PAD_CIRCLE,   // Circle
    PadDualshock2::Inputs::PAD_SQUARE,   // Square
    PadDualshock2::Inputs::PAD_TRIANGLE, // Triangle
    PadDualshock2::Inputs::PAD_L1,       // L1
    PadDualshock2::Inputs::PAD_R1,       // R1
    PadDualshock2::Inputs::PAD_L2,       // L2
    PadDualshock2::Inputs::PAD_R2,       // R2
    PadDualshock2::Inputs::PAD_START,    // Start
    PadDualshock2::Inputs::PAD_SELECT,   // Select
    PadDualshock2::Inputs::PAD_L3,       // L3
    PadDualshock2::Inputs::PAD_R3,       // R3
    PadDualshock2::Inputs::PAD_PRESSURE, // Pressure
};

static std::mutex s_padMacroLock;
static PadMacroPlayer s_padMacros;
static std::atomic<bool> s_padMacrosPlaying{false};
static u32 s_padMacroButtons = 0; // CPU thread

u32 ARMSX2PollPadMacros(PadBase* pad)
{
    u32 buttons = 0;
    if (s_padMacrosPlaying.load(std::memory_order_relaxed)) {
        std::lock_guard lock(s_padMacroLock);
        if (VMManager::GetState() == VMState::Running && !ARMSX2RetroAchievementsHardcoreActive())
            buttons = s_padMacros.Poll(1000.0 / std::clamp(VMManager::GetFrameRate(), 1.0f, 240.0f));
        else
            s_padMacros.StopAll();
        s_padMacrosPlaying.store(s_padMacros.IsPlaying(), std::memory_order_relaxed);
    }
    for (u32 i = 0; i < 16; i++) {
        if (s_padMacroButtons & ~buttons & (1u << i))
            pad->Set(s_padButtonMap[i], g_touchPadState[s_padButtonMap[i]] ? 1.0f : 0.0f);
    }
    s_padMacroButtons = buttons;
    return buttons;
}

void ARMSX2PressPadMacroButtons(PadBase* pad, u32 buttons)
{
    for (u32 i = 0; i < 16; i++) {
        if (buttons & (1u << i))
            pad->Set(s_padButtonMap[i], 1.0f);
    }
}

@implementation ARMSX2Bridge (Input)

+ (BOOL)startPadMacro:(NSString *)name phases:(const ARMSX2PadMacroPhase *)phases count:(NSUInteger)count repeats:(NSUInteger)repeats {
    if (VMManager::GetState() != VMState::Running || ARMSX2RetroAchievementsHardcoreActive()) return NO;
    std::vector<PadMacroPlayer::Phase> steps;
    for (NSUInteger i = 0; i < count; i++)
        steps.push_back({phases[i].buttons, phases[i].minMS, phases[i].maxMS});
    std::lock_guard lock(s_padMacroLock);
    s_padMacros.Start(name.UTF8String, std::move(steps), static_cast<u32>(repeats));
    s_padMacrosPlaying.store(true, std::memory_order_relaxed);
    return YES;
}

+ (void)stopPadMacro:(NSString *)name {
    std::lock_guard lock(s_padMacroLock);
    s_padMacros.Stop(name.UTF8String);
}

+ (BOOL)isPadMacroPlaying:(NSString *)name {
    std::lock_guard lock(s_padMacroLock);
    return s_padMacros.IsPlaying(name.UTF8String);
}

+ (void)setPadButton:(ARMSX2PadButton)button pressed:(BOOL)pressed {
    auto* pad = static_cast<PadDualshock2*>(Pad::GetPad(0, 0));
    if (!pad) return;

    if ((int)button < (int)std::size(s_padButtonMap)) {
        u32 idx = s_padButtonMap[(int)button];
        if (idx != PadDualshock2::Inputs::PAD_PRESSURE || (pad->GetRawInput(idx) != 0) != pressed)
            pad->Set(idx, pressed ? 1.0f : 0.0f);
        // Update touch state so PumpMessagesOnCPUThread doesn't override
        if (idx < 64) g_touchPadState[idx] = pressed;
    }
}

+ (void)setLeftStickX:(float)x Y:(float)y {
    auto* pad = static_cast<PadDualshock2*>(Pad::GetPad(0, 0));
    if (!pad) return;
    // Convert axis (-1..+1) to individual direction values (0..1)
    const float right = x > 0 ? x : 0.0f;
    const float left = x < 0 ? -x : 0.0f;
    const float down = y > 0 ? y : 0.0f;
    const float up = y < 0 ? -y : 0.0f;
    pad->Set(PadDualshock2::Inputs::PAD_L_RIGHT, right);
    pad->Set(PadDualshock2::Inputs::PAD_L_LEFT, left);
    pad->Set(PadDualshock2::Inputs::PAD_L_DOWN, down);
    pad->Set(PadDualshock2::Inputs::PAD_L_UP, up);
    g_touchPadState[PadDualshock2::Inputs::PAD_L_RIGHT] = right > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_L_LEFT] = left > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_L_DOWN] = down > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_L_UP] = up > 0.01f;
}

+ (void)setRightStickX:(float)x Y:(float)y {
    auto* pad = static_cast<PadDualshock2*>(Pad::GetPad(0, 0));
    if (!pad) return;
    const float right = x > 0 ? x : 0.0f;
    const float left = x < 0 ? -x : 0.0f;
    const float down = y > 0 ? y : 0.0f;
    const float up = y < 0 ? -y : 0.0f;
    pad->Set(PadDualshock2::Inputs::PAD_R_RIGHT, right);
    pad->Set(PadDualshock2::Inputs::PAD_R_LEFT, left);
    pad->Set(PadDualshock2::Inputs::PAD_R_DOWN, down);
    pad->Set(PadDualshock2::Inputs::PAD_R_UP, up);
    g_touchPadState[PadDualshock2::Inputs::PAD_R_RIGHT] = right > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_R_LEFT] = left > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_R_DOWN] = down > 0.01f;
    g_touchPadState[PadDualshock2::Inputs::PAD_R_UP] = up > 0.01f;
}

+ (void)configureControllerMacroInputMask:(uint32_t)inputMask
                             modifierMask:(uint32_t)modifierMask {
    ARMSX2ConfigureControllerMacroInput(inputMask, modifierMask);
}

+ (void)consumeControllerMacroInputMask:(uint32_t)inputMask {
    ARMSX2ConsumeControllerMacroInput(inputMask);
}

+ (void)triggerDeviceHapticLarge:(NSUInteger)large small:(NSUInteger)small {
    if (VMManager::IsEmulationOnlyMode())
        return;

    // GameEventHaptics is @MainActor-isolated; dispatch to the main queue.
    dispatch_async(dispatch_get_main_queue(), ^{
        [SwiftUIHost triggerDeviceHapticWithLarge:large small:small];
    });
}

+ (void)testControllerRumble {
    ARMSX2_iOSTestGamepadRumble();
}

+ (void)setRuntimeHapticFeedback:(BOOL)enabled {
    ARMSX2SetHapticFeedbackEnabled(enabled);
}

// Gamepad button mapping
+ (void)startButtonCapture {
    s_capturedButton.store(-1);
    s_captureMode.store(true);
}

+ (void)stopButtonCapture {
    s_captureMode.store(false);
}

// Poll SDL gamepad from main thread (for settings screen when VM is not running)
+ (void)pollGamepadForCapture {
    if (!s_captureMode.load()) return;
    SDL_UpdateGamepads();
    // Keep gamepad open across polls to avoid open/close overhead
    static SDL_Gamepad* s_settingsGP = nullptr;
    if (!s_settingsGP) {
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        if (ids && count > 0) s_settingsGP = SDL_OpenGamepad(ids[0]);
        SDL_free(ids);
    }
    if (!s_settingsGP) return;
    if (!SDL_GamepadConnected(s_settingsGP)) {
        SDL_CloseGamepad(s_settingsGP);
        s_settingsGP = nullptr;
        return;
    }
    // SDL_PumpEvents required for GCController input to be processed
    SDL_PumpEvents();
    SDL_UpdateGamepads();
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++) {
        if (SDL_GetGamepadButton(s_settingsGP, (SDL_GamepadButton)b)) {
            s_capturedButton.store(b);
            break;
        }
    }
}

+ (int)capturedButton {
    return s_capturedButton.exchange(-1);
}

+ (void)setButtonMapping:(int)ps2Index toSDLButton:(int)sdlButton {
    if (ps2Index >= 0 && ps2Index < ARMSX2_GAMEPAD_MAPPING_COUNT) {
        s_buttonMap[ps2Index] = sdlButton;
        // Persist to INI
        if (ARMSX2HasBaseSettings()) {
            char key[32];
            snprintf(key, sizeof(key), "Button%d", ps2Index);
            Host::SetBaseIntSettingValue("ARMSX2iOS/GamepadMapping", key, sdlButton);
            Host::CommitBaseSettingChanges();
        }
    }
}

+ (int)getButtonMapping:(int)ps2Index {
    if (ps2Index >= 0 && ps2Index < ARMSX2_GAMEPAD_MAPPING_COUNT) return s_buttonMap[ps2Index];
    return -1;
}

+ (void)resetButtonMappings {
    std::copy_n(s_defaultMap, ARMSX2_GAMEPAD_MAPPING_COUNT, s_buttonMap);
    if (ARMSX2HasBaseSettings()) {
        ARMSX2EditBaseSettings([](SettingsInterface& si) { si.RemoveSection("ARMSX2iOS/GamepadMapping"); });
        Host::CommitBaseSettingChanges();
    }
}

@end
