// ARMSX2Bridge+Input.mm — pad, sticks, macros, rumble and button mapping
// SPDX-License-Identifier: GPL-3.0+

#import "ARMSX2BridgeInternal.h"
#import <GameController/GameController.h>
#import <MetalKit/MetalKit.h>

// Xcode names the generated Swift bridge header after the Swift module.
#import "ARMSX2iOS-Swift.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <random>
#include <vector>

#include "SIO/Pad/Pad.h"
#include "SIO/Pad/PadDualshock2.h"
#include "VMManager.h"

#include "IOSRuntime.h"

namespace {
constexpr u32 neutralSticks = 0x7f7f7f7fu;
constexpr u64 macroStickFlag = u64{1} << 48;
std::atomic<u64> s_timedMacroInput{0};
constexpr u32 rapidFireActive = 1u << 16;
std::atomic<u32> s_rapidFireStatus{0};
std::mutex s_rapidFireLock;
struct RapidFirePlayback
{
    u32 mask = 0;
    u32 remainingPolls = 0;
    u32 pulseLimit = 0; // Zero repeats until stopped.
    u32 pulses = 0;
    double pressMS = 0, lowerGapMS = 0, upperGapMS = 0;
    bool pressed = false;
    std::minstd_rand random;
};
RapidFirePlayback s_rapidFire;

double MacroInputPollMS()
{
    const double hz = VMManager::GetFrameRate();
    return 1000.0 / (std::isfinite(hz) ? std::clamp(hz, 1.0, 240.0) : 60.0);
}

constexpr u32 recordingReplayActive = 1u << 31;
std::atomic<u32> s_recordingReplayStatus{0};
std::mutex s_recordingReplayLock;
struct RecordingReplayPhase
{
    u32 endMS;
    u64 input;
};
std::vector<RecordingReplayPhase> s_recordingReplayPhases;
size_t s_recordingReplayIndex = 0;
double s_recordingReplayMS = 0;

void StopRecordingReplay()
{
    if (s_recordingReplayStatus.load(std::memory_order_relaxed) == 0)
        return;
    std::lock_guard guard(s_recordingReplayLock);
    s_recordingReplayStatus.store(0, std::memory_order_relaxed);
}

u64 PollRecordingReplay()
{
    if (s_recordingReplayStatus.load(std::memory_order_relaxed) == 0)
        return 0;
    std::lock_guard guard(s_recordingReplayLock);
    if (s_recordingReplayStatus.load(std::memory_order_relaxed) == 0)
        return 0;
    if (s_requestVMStop.load() || ARMSX2RetroAchievementsHardcoreActive())
    {
        s_recordingReplayStatus.store(0, std::memory_order_relaxed);
        return 0;
    }
    // The VM pumps host messages while paused as well. An armed take waits for running input.
    if (VMManager::GetState() != VMState::Running)
        return 0;

    const u32 elapsed = u32(std::lround(s_recordingReplayMS));
    while (s_recordingReplayIndex < s_recordingReplayPhases.size() &&
           s_recordingReplayPhases[s_recordingReplayIndex].endMS <= elapsed)
        ++s_recordingReplayIndex;
    if (s_recordingReplayIndex == s_recordingReplayPhases.size())
    {
        s_recordingReplayStatus.store(0, std::memory_order_relaxed);
        return 0;
    }
    s_recordingReplayMS += MacroInputPollMS();
    s_recordingReplayStatus.store(recordingReplayActive | elapsed, std::memory_order_relaxed);
    return s_recordingReplayPhases[s_recordingReplayIndex].input;
}

void StopRapidFire()
{
    if (s_rapidFireStatus.load(std::memory_order_relaxed) == 0)
        return;
    std::lock_guard guard(s_rapidFireLock);
    s_rapidFireStatus.store(0, std::memory_order_relaxed);
}

// Advance once per emulated input poll, not per Swift timer tick. Even an
// almost-zero duration occupies a poll, so the game gets a press AND a release.
u32 PollRapidFire()
{
    if (s_rapidFireStatus.load(std::memory_order_relaxed) == 0)
        return 0;
    std::lock_guard guard(s_rapidFireLock);
    if (s_rapidFireStatus.load(std::memory_order_relaxed) == 0)
        return 0;
    if (VMManager::GetState() != VMState::Running || s_requestVMStop.load() || ARMSX2RetroAchievementsHardcoreActive())
    {
        s_rapidFireStatus.store(0, std::memory_order_relaxed);
        return 0;
    }
    auto& pattern = s_rapidFire;
    if (pattern.remainingPolls == 0)
    {
        pattern.pressed = !pattern.pressed;
        if (pattern.pressed && pattern.pulseLimit && pattern.pulses >= pattern.pulseLimit)
        {
            s_rapidFireStatus.store(0, std::memory_order_relaxed);
            return 0;
        }
        const double duration = pattern.pressed ? pattern.pressMS :
            std::uniform_real_distribution<double>(pattern.lowerGapMS, pattern.upperGapMS)(pattern.random);
        if (pattern.pressed && pattern.pulseLimit)
            ++pattern.pulses;
        pattern.remainingPolls = std::max(1u, static_cast<u32>(std::ceil(duration / MacroInputPollMS())));
    }
    --pattern.remainingPolls;
    const u32 mask = pattern.pressed ? pattern.mask : 0;
    s_rapidFireStatus.store(rapidFireActive | mask, std::memory_order_relaxed);
    return mask;
}
// The CPU owns the applied override and polls actual controller axes again after restoring it.
bool s_sticksOverridden = false; // CPU thread
u32 s_untimedSticks = neutralSticks; // CPU thread
std::atomic<u32> s_touchAxesRevision{0};
u32 s_overrideTouchRevision = 0; // CPU thread
std::atomic<bool> s_macroRecording{false};
std::mutex s_macroRecordingLock;
std::vector<u32> s_macroRecordingWords;
double s_macroRecordingMS = 0;
u32 s_macroRecordingLimit = 0;
u32 s_lastRecordedMask = 0, s_lastRecordedSticks = neutralSticks;
u8 s_recordingStickStep = 12;
bool s_recordingSticks = true;
// Each non-neutral half temporarily overrides one stick for the recorder.
u32 s_recordingJoystickOverrides = neutralSticks;
bool s_recordedFirstSample = false;
constexpr u32 buttonMap[] = {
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

u32 ReadMacroSticks(PadBase* pad)
{
    const auto [lx, ly] = pad->GetRawLeftAnalog();
    const auto [rx, ry] = pad->GetRawRightAnalog();
    return u32(lx) | (u32(ly) << 8) | (u32(rx) << 16) | (u32(ry) << 24);
}

void WriteMacroSticks(PadBase* pad, u32 axes)
{
    pad->SetRawAnalogs({u8(axes), u8(axes >> 8)}, {u8(axes >> 16), u8(axes >> 24)});
}

}

void ARMSX2SetTimedMacroMask(u32 mask)
{
    StopRapidFire();
    StopRecordingReplay();
    s_timedMacroInput.store(mask & 0xffffu, std::memory_order_relaxed);
}

// Remove the previous macro's analog override before the host polls its real inputs again.
void ARMSX2RestoreTimedMacroSticks(PadBase* pad)
{
    if (s_sticksOverridden)
    {
        // A newer touch update has already recalculated its stick. Use the previous
        // live position only if neither touch stick has moved since the override.
        if (s_touchAxesRevision.load(std::memory_order_relaxed) == s_overrideTouchRevision)
            WriteMacroSticks(pad, s_untimedSticks);
        s_sticksOverridden = false;
    }
}

// Run after physical inputs. On release, retain the physical or touch state,
// not the macro's last value. No pad writes occur while the macro is idle.
void ARMSX2ApplyTimedMacroInput(PadBase* pad, bool hasPlayerOneGamepad)
{
    static u32 applied = 0; // CPU thread only
    const u32 rapidMask = PollRapidFire();
    const u64 replayInput = PollRecordingReplay();
    u64 state = replayInput | s_timedMacroInput.load(std::memory_order_relaxed);
    if ((state | applied | rapidMask) == 0)
        return;
    if (VMManager::GetState() != VMState::Running || ARMSX2RetroAchievementsHardcoreActive())
    {
        state = 0;
        ARMSX2SetTimedMacroMask(0);
    }
    const u32 mask = (u32(state) & 0xffffu) | rapidMask;
    if (state & macroStickFlag)
    {
        s_overrideTouchRevision = s_touchAxesRevision.load(std::memory_order_relaxed);
        s_untimedSticks = ReadMacroSticks(pad);
        s_sticksOverridden = true;
        WriteMacroSticks(pad, u32(state >> 16));
    }
    for (u32 i = 0; i < 16; ++i)
    {
        const u32 bit = 1u << i;
        const u32 input = buttonMap[i];
        if (mask & bit)
            pad->Set(input, 1.0f);
        else if ((applied & bit) && !hasPlayerOneGamepad)
            pad->Set(input, g_touchPadState[input] ? 1.0f : 0.0f);
    }
    applied = mask;
}

// Samples the merged Player 1 pad only while a take is active. Ship changes to Swift
// in batches instead of dispatching a main-thread callback for every frame.
void ARMSX2SampleMacroRecording(PadBase* pad)
{
    if (!s_macroRecording.load(std::memory_order_relaxed) || VMManager::GetState() != VMState::Running)
        return;
    std::lock_guard guard(s_macroRecordingLock);
    if (!s_macroRecording.load(std::memory_order_relaxed))
        return;
    if (ARMSX2RetroAchievementsHardcoreActive())
    {
        s_macroRecording.store(false, std::memory_order_relaxed);
        return;
    }
    const u32 elapsed = u32(std::lround(s_macroRecordingMS));
    if (elapsed >= s_macroRecordingLimit)
    {
        s_macroRecording.store(false, std::memory_order_relaxed);
        return;
    }
    const u32 liveSticks = s_recordingSticks ? ReadMacroSticks(pad) : neutralSticks;
    if (s_recordingSticks && s_recordingJoystickOverrides != neutralSticks)
    {
        const u32 left = s_recordingJoystickOverrides & 0xffffu;
        const u32 right = s_recordingJoystickOverrides >> 16;
        u32 axes = (left != 0x7f7f ? left : liveSticks & 0xffffu) |
            ((right != 0x7f7f ? right : liveSticks >> 16) << 16);
        // The usual input pump releases the override before the next controller poll.
        s_overrideTouchRevision = s_touchAxesRevision.load(std::memory_order_relaxed);
        s_untimedSticks = liveSticks;
        s_sticksOverridden = true;
        WriteMacroSticks(pad, axes);
    }
    u32 mask = 0;
    for (u32 i = 0; i < 16; i++)
    {
        if (pad->GetRawInput(buttonMap[i]) > 0)
            mask |= 1u << i;
    }
    u32 sticks = neutralSticks;
    if (s_recordingSticks)
    {
        const u32 raw = ReadMacroSticks(pad);
        sticks = 0;
        const int step = s_recordingStickStep;
        for (u32 shift = 0; shift < 32; shift += 8)
        {
            const int offset = int((raw >> shift) & 0xff) - 127;
            const int snapped = offset >= 0 ? (offset + step / 2) / step : (offset - step / 2) / step;
            sticks |= u32(std::clamp(127 + snapped * step, 0, 255)) << shift;
        }
    }
    if (!s_recordedFirstSample || mask != s_lastRecordedMask || sticks != s_lastRecordedSticks)
    {
        s_macroRecordingWords.insert(s_macroRecordingWords.end(), {elapsed, mask, sticks});
        s_lastRecordedMask = mask;
        s_lastRecordedSticks = sticks;
        s_recordedFirstSample = true;
        // The longest legal capture at 60 observations/s needs fewer entries.
        if (s_macroRecordingWords.size() >= 24'000)
            s_macroRecording.store(false, std::memory_order_relaxed);
    }
    s_macroRecordingMS += MacroInputPollMS();
}

@implementation ARMSX2Bridge (Input)

+ (BOOL)setTimedMacroButtons:(uint32_t)mask
{
    return [self setTimedMacroButtons:mask sticks:neutralSticks useSticks:NO];
}

+ (BOOL)setTimedMacroButtons:(uint32_t)mask sticks:(uint32_t)sticks useSticks:(BOOL)useSticks
{
    StopRapidFire();
    StopRecordingReplay();
    if ((mask != 0 || useSticks) && (VMManager::GetState() != VMState::Running || s_requestVMStop.load() ||
                      ARMSX2RetroAchievementsHardcoreActive()))
    {
        ARMSX2SetTimedMacroMask(0);
        return NO;
    }
    s_timedMacroInput.store((mask & 0xffffu) | (useSticks ? macroStickFlag | (u64(sticks) << 16) : 0),
                           std::memory_order_relaxed);
    return YES;
}

+ (BOOL)startPadRapidFire:(uint32_t)mask pressMS:(double)pressMS
                lowerGapMS:(double)lowerGapMS upperGapMS:(double)upperGapMS pulseLimit:(uint32_t)pulseLimit
{
    const auto validTime = [](double ms) { return ms >= 0.01 && ms <= 1000.0; };
    if ((mask & 0xffffu) == 0 || !validTime(pressMS) || !validTime(lowerGapMS) || !validTime(upperGapMS) ||
        lowerGapMS > upperGapMS || pulseLimit > 30)
        return NO;
    StopRecordingReplay();
    std::lock_guard guard(s_rapidFireLock);
    if (VMManager::GetState() != VMState::Running || s_requestVMStop.load() ||
        ARMSX2RetroAchievementsHardcoreActive())
        return NO;
    s_timedMacroInput.store(0, std::memory_order_relaxed);
    s_rapidFire = RapidFirePlayback{};
    s_rapidFire.mask = mask & 0xffffu;
    s_rapidFire.pressMS = pressMS;
    s_rapidFire.lowerGapMS = lowerGapMS;
    s_rapidFire.upperGapMS = upperGapMS;
    s_rapidFire.pulseLimit = pulseLimit;
    s_rapidFire.random.seed(static_cast<unsigned>(SDL_GetPerformanceCounter()));
    s_rapidFireStatus.store(rapidFireActive, std::memory_order_relaxed);
    return YES;
}

+ (uint32_t)padRapidFireStatus
{
    return s_rapidFireStatus.load(std::memory_order_relaxed);
}

+ (void)beginMacroRecordingWithSticks:(BOOL)sticks step:(uint8_t)step maxMilliseconds:(uint32_t)limit
{
    std::lock_guard guard(s_macroRecordingLock);
    s_macroRecordingWords.clear();
    s_macroRecordingWords.reserve(256);
    s_recordedFirstSample = false;
    s_recordingSticks = sticks;
    s_recordingJoystickOverrides = neutralSticks;
    s_recordingStickStep = std::max<u8>(1, step);
    s_macroRecordingMS = 0;
    s_macroRecordingLimit = std::clamp<u32>(limit, 1'000, 120'000);
    s_macroRecording.store(VMManager::HasValidVM() && !ARMSX2RetroAchievementsHardcoreActive(),
                           std::memory_order_relaxed);
}

+ (void)setMacroRecordingJoystick:(NSUInteger)index axes:(uint16_t)axes
{
    if (index > 1)
        return;
    std::lock_guard guard(s_macroRecordingLock);
    if (!s_macroRecording.load(std::memory_order_relaxed) || !s_recordingSticks)
        return;
    const u32 shift = u32(index) * 16;
    s_recordingJoystickOverrides = (s_recordingJoystickOverrides & ~(0xffffu << shift)) | (u32(axes) << shift);
}

+ (nonnull NSData*)drainMacroRecordingStopping:(BOOL)stopping elapsedMilliseconds:(uint32_t * _Nonnull)elapsed
{
    std::lock_guard guard(s_macroRecordingLock);
    *elapsed = std::min(s_macroRecordingLimit, u32(std::lround(s_macroRecordingMS)));
    if (stopping)
    {
        s_recordingJoystickOverrides = neutralSticks;
        s_macroRecording.store(false, std::memory_order_relaxed);
    }
    NSData* samples = [NSData dataWithBytes:s_macroRecordingWords.data()
                                    length:s_macroRecordingWords.size() * sizeof(u32)];
    s_macroRecordingWords.clear();
    return samples;
}

+ (BOOL)armMacroRecordingReplay:(nonnull NSData*)phases
{
    constexpr size_t phaseSize = 3 * sizeof(u32);
    if (VMManager::GetState() != VMState::Paused || s_requestVMStop.load() ||
        ARMSX2RetroAchievementsHardcoreActive() || !phases.length ||
        phases.length % phaseSize != 0 || phases.length / phaseSize > 1024)
        return NO;

    std::vector<RecordingReplayPhase> decoded;
    decoded.reserve(phases.length / phaseSize);
    const auto* bytes = static_cast<const u8*>(phases.bytes);
    u32 endMS = 0;
    for (size_t offset = 0; offset < phases.length; offset += phaseSize)
    {
        u32 words[3];
        std::memcpy(words, bytes + offset, phaseSize);
        if (!words[0] || words[0] > 10'000 || endMS + words[0] > 120'000 || words[1] > 0x1ffffu)
            return NO;
        endMS += words[0];
        const u64 input = (words[1] & 0xffffu) |
            ((words[1] & 0x10000u) ? macroStickFlag | (u64(words[2]) << 16) : 0);
        decoded.push_back({endMS, input});
    }

    ARMSX2SetTimedMacroMask(0);
    std::lock_guard guard(s_recordingReplayLock);
    s_recordingReplayPhases = std::move(decoded);
    s_recordingReplayIndex = 0;
    s_recordingReplayMS = 0;
    s_recordingReplayStatus.store(recordingReplayActive, std::memory_order_relaxed);
    return YES;
}

+ (uint32_t)macroRecordingReplayStatus
{
    return s_recordingReplayStatus.load(std::memory_order_relaxed);
}

+ (void)setPadButton:(ARMSX2PadButton)button pressed:(BOOL)pressed {
    auto* pad = static_cast<PadDualshock2*>(Pad::GetPad(0, 0));
    if (!pad) return;

    if ((unsigned int)button < (sizeof(buttonMap)/sizeof(buttonMap[0]))) {
        u32 idx = buttonMap[(int)button];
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
    s_touchAxesRevision.fetch_add(1, std::memory_order_relaxed);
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
    s_touchAxesRevision.fetch_add(1, std::memory_order_relaxed);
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
