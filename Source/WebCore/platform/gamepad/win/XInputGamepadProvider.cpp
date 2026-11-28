/*
 * Copyright (C) 2026 Lyra contributors.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "XInputGamepadProvider.h"

#if ENABLE(GAMEPAD) && PLATFORM(WIN)

#include "GamepadEffectParameters.h"
#include "GamepadProviderClient.h"
#include "PlatformGamepad.h"
#include "SharedGamepadValue.h"
#include <windows.h>
#include <xinput.h>
#include <algorithm>
#include <optional>
#include <wtf/TZoneMallocInlines.h>

namespace WebCore {

// XInput is loaded at run time so a missing DLL only means no gamepads.
using XInputGetStateFunction = DWORD (WINAPI *)(DWORD, XINPUT_STATE*);
using XInputSetStateFunction = DWORD (WINAPI *)(DWORD, XINPUT_VIBRATION*);

struct XInputFunctions {
    XInputGetStateFunction getState { nullptr };
    XInputSetStateFunction setState { nullptr };
};

static const XInputFunctions& xinput()
{
    static XInputFunctions functions = [] {
        XInputFunctions result;
        HMODULE module = ::LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module)
            module = ::LoadLibraryExW(L"xinput9_1_0.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module)
            return result;
        // Ordinal 100 (XInputGetStateEx) is XInputGetState that also reports the Guide button.
        result.getState = reinterpret_cast<XInputGetStateFunction>(::GetProcAddress(module, reinterpret_cast<LPCSTR>(100)));
        if (!result.getState)
            result.getState = reinterpret_cast<XInputGetStateFunction>(::GetProcAddress(module, "XInputGetState"));
        result.setState = reinterpret_cast<XInputSetStateFunction>(::GetProcAddress(module, "XInputSetState"));
        return result;
    }();
    return functions;
}

static constexpr WORD guideButtonMask = 0x0400; // Only reported by XInputGetStateEx.
static constexpr Seconds pollInterval { 8_ms };
static constexpr Seconds emptySlotScanInterval { 2_s };
static constexpr size_t standardButtonCount = 17;
static constexpr size_t standardAxisCount = 4;

class XInputGamepad final : public PlatformGamepad {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(XInputGamepad);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(XInputGamepad);
public:
    XInputGamepad(unsigned slot)
        : PlatformGamepad(slot)
        , m_effectDelayTimer(RunLoop::currentSingleton(), "XInputGamepad::EffectDelayTimer"_s, this, &XInputGamepad::effectDelayTimerFired)
        , m_effectDurationTimer(RunLoop::currentSingleton(), "XInputGamepad::EffectDurationTimer"_s, this, &XInputGamepad::effectDurationTimerFired)
    {
        m_connectTime = m_lastUpdateTime = MonotonicTime::now();
        // The id other Windows browsers use for XInput controllers, which pages look for.
        m_id = "Xbox 360 Controller (XInput STANDARD GAMEPAD)"_s;
        m_mapping = "standard"_s;
        m_buttonValues.resize(standardButtonCount);
        m_axisValues.resize(standardAxisCount);
        for (auto& value : m_buttonValues)
            value.setValue(0);
        for (auto& value : m_axisValues)
            value.setValue(0);
        if (xinput().setState)
            m_supportedEffectTypes.add(GamepadHapticEffectType::DualRumble);
    }

    ~XInputGamepad()
    {
        stopEffects({ });
    }

    // Returns whether the state changed, and whether the change should make gamepads visible to
    // pages (a button press or a stick pushed well off centre, not stick drift).
    std::pair<bool, bool> update(const XINPUT_STATE& state)
    {
        if (m_hasState && state.dwPacketNumber == m_packetNumber)
            return { false, false };
        m_hasState = true;
        m_packetNumber = state.dwPacketNumber;

        const XINPUT_GAMEPAD& pad = state.Gamepad;
        auto button = [&](WORD mask) { return (pad.wButtons & mask) ? 1.0 : 0.0; };
        std::array<double, standardButtonCount> buttons {
            button(XINPUT_GAMEPAD_A), button(XINPUT_GAMEPAD_B), button(XINPUT_GAMEPAD_X), button(XINPUT_GAMEPAD_Y),
            button(XINPUT_GAMEPAD_LEFT_SHOULDER), button(XINPUT_GAMEPAD_RIGHT_SHOULDER),
            pad.bLeftTrigger / 255.0, pad.bRightTrigger / 255.0,
            button(XINPUT_GAMEPAD_BACK), button(XINPUT_GAMEPAD_START),
            button(XINPUT_GAMEPAD_LEFT_THUMB), button(XINPUT_GAMEPAD_RIGHT_THUMB),
            button(XINPUT_GAMEPAD_DPAD_UP), button(XINPUT_GAMEPAD_DPAD_DOWN),
            button(XINPUT_GAMEPAD_DPAD_LEFT), button(XINPUT_GAMEPAD_DPAD_RIGHT),
            button(guideButtonMask),
        };
        auto axis = [](SHORT value) { return std::clamp(value / 32767.0, -1.0, 1.0); };
        // The standard mapping has Y pointing down; XInput's points up.
        std::array<double, standardAxisCount> axes { axis(pad.sThumbLX), -axis(pad.sThumbLY), axis(pad.sThumbRX), -axis(pad.sThumbRY) };

        bool makesVisible = false;
        for (size_t i = 0; i < standardButtonCount; ++i) {
            if (buttons[i] > 0.1 && m_buttonValues[i].value() <= 0.1)
                makesVisible = true;
            m_buttonValues[i].setValue(buttons[i]);
        }
        for (size_t i = 0; i < standardAxisCount; ++i) {
            if (std::abs(axes[i]) > 0.5)
                makesVisible = true;
            m_axisValues[i].setValue(axes[i]);
        }
        m_lastUpdateTime = MonotonicTime::now();
        return { true, makesVisible };
    }

    void playEffect(GamepadHapticEffectType type, const GamepadEffectParameters& parameters, CompletionHandler<void(bool)>&& completionHandler) final
    {
        if (!m_supportedEffectTypes.contains(type))
            return completionHandler(false);
        if (m_effectCompletionHandler)
            stopEffects({ });
        m_effectCompletionHandler = WTF::move(completionHandler);
        if (parameters.startDelay) {
            m_pendingEffectParameters = parameters;
            m_effectDelayTimer.startOneShot(Seconds::fromMilliseconds(parameters.startDelay));
            return;
        }
        startRumble(parameters);
    }

    void stopEffects(CompletionHandler<void()>&& completionHandler) final
    {
        m_effectDelayTimer.stop();
        m_effectDurationTimer.stop();
        if (m_effectCompletionHandler)
            m_effectCompletionHandler(false);
        setRumble(0, 0);
        if (completionHandler)
            completionHandler();
    }

    ASCIILiteral source() const final { return "XInput"_s; }

private:
    const Vector<SharedGamepadValue>& axisValues() const LIFETIME_BOUND final { return m_axisValues; }
    const Vector<SharedGamepadValue>& buttonValues() const LIFETIME_BOUND final { return m_buttonValues; }

    void setRumble(double strong, double weak)
    {
        if (!xinput().setState)
            return;
        // The left motor is the low-frequency (strong) one.
        XINPUT_VIBRATION vibration { static_cast<WORD>(std::clamp(strong, 0.0, 1.0) * 65535), static_cast<WORD>(std::clamp(weak, 0.0, 1.0) * 65535) };
        xinput().setState(index(), &vibration);
    }

    void startRumble(const GamepadEffectParameters& parameters)
    {
        setRumble(parameters.strongMagnitude, parameters.weakMagnitude);
        if (parameters.duration)
            m_effectDurationTimer.startOneShot(Seconds::fromMilliseconds(parameters.duration));
        else
            m_effectCompletionHandler(true);
    }

    void effectDelayTimerFired() { startRumble(std::exchange(m_pendingEffectParameters, { })); }

    void effectDurationTimerFired()
    {
        setRumble(0, 0);
        m_effectCompletionHandler(true);
    }

    Vector<SharedGamepadValue> m_buttonValues;
    Vector<SharedGamepadValue> m_axisValues;
    DWORD m_packetNumber { 0 };
    bool m_hasState { false };
    RunLoop::Timer m_effectDelayTimer;
    RunLoop::Timer m_effectDurationTimer;
    CompletionHandler<void(bool)> m_effectCompletionHandler;
    GamepadEffectParameters m_pendingEffectParameters;
};

XInputGamepadProvider& XInputGamepadProvider::singleton()
{
    static NeverDestroyed<XInputGamepadProvider> sharedProvider;
    return sharedProvider;
}

XInputGamepadProvider::XInputGamepadProvider()
    // The provider is a never-destroyed singleton, so the timer can hold a plain pointer.
    : m_pollTimer(RunLoop::currentSingleton(), "XInputGamepadProvider::PollTimer"_s, [this] { pollTimerFired(); })
{
}

XInputGamepadProvider::~XInputGamepadProvider() = default;

void XInputGamepadProvider::startMonitoringGamepads(GamepadProviderClient& client)
{
    bool wasIdle = m_clients.computeIsEmpty();
    ASSERT(!m_clients.contains(client));
    m_clients.add(client);
    if (!wasIdle || !xinput().getState)
        return;

    // Controllers already plugged in are reported without making them visible to pages.
    m_initialScanDone = false;
    poll(true);
    m_initialScanDone = true;
}

void XInputGamepadProvider::stopMonitoringGamepads(GamepadProviderClient& client)
{
    ASSERT(m_clients.contains(client));
    if (!m_clients.remove(client) || !m_clients.computeIsEmpty())
        return;

    m_pollTimer.stop();
    m_pollInterval = std::nullopt;
    m_gamepadVector.clear();
    for (auto& gamepad : m_gamepads)
        gamepad = nullptr;
}

void XInputGamepadProvider::pollTimerFired()
{
    // In slow mode every tick is a scan; in fast mode empty slots are scanned every couple of seconds.
    bool scanEmptySlots = m_pollInterval == emptySlotScanInterval || MonotonicTime::now() - m_lastEmptySlotScan >= emptySlotScanInterval;
    poll(scanEmptySlots);
}

void XInputGamepadProvider::poll(bool includeEmptySlots)
{
    if (includeEmptySlots)
        m_lastEmptySlotScan = MonotonicTime::now();

    bool hadInput = false;
    bool makesVisible = false;
    for (unsigned slot = 0; slot < slotCount; ++slot) {
        if (!m_gamepads[slot] && !includeEmptySlots)
            continue;

        XINPUT_STATE state { };
        if (xinput().getState(slot, &state) != ERROR_SUCCESS) {
            if (m_gamepads[slot])
                disconnect(slot);
            continue;
        }

        if (!m_gamepads[slot]) {
            m_gamepads[slot] = makeUnique<XInputGamepad>(slot);
            m_gamepads[slot]->update(state);
            if (m_gamepadVector.size() <= slot)
                m_gamepadVector.grow(slot + 1);
            m_gamepadVector[slot] = m_gamepads[slot].get();
            auto visibility = m_initialScanDone ? EventMakesGamepadsVisible::Yes : EventMakesGamepadsVisible::No;
            for (auto& client : m_clients)
                client.platformGamepadConnected(*m_gamepads[slot], visibility);
            continue;
        }

        auto [changed, visible] = m_gamepads[slot]->update(state);
        hadInput |= changed;
        makesVisible |= visible;
    }

    if (makesVisible)
        setShouldMakeGamepadsVisibile();
    if (hadInput)
        dispatchPlatformGamepadInputActivity();

    updatePollInterval();
}

void XInputGamepadProvider::updatePollInterval()
{
    bool anyConnected = std::ranges::any_of(m_gamepads, [](auto& gamepad) { return !!gamepad; });
    Seconds interval = anyConnected ? pollInterval : emptySlotScanInterval;
    if (m_pollInterval == interval)
        return;
    m_pollInterval = interval;
    m_pollTimer.startRepeating(interval);
}

void XInputGamepadProvider::disconnect(unsigned slot)
{
    std::unique_ptr<XInputGamepad> gamepad = std::exchange(m_gamepads[slot], nullptr);
    if (slot < m_gamepadVector.size())
        m_gamepadVector[slot] = nullptr;
    for (auto& client : m_clients)
        client.platformGamepadDisconnected(*gamepad);
}

XInputGamepad* XInputGamepadProvider::gamepadFor(unsigned index, const String& id)
{
    if (index >= slotCount || !m_gamepads[index] || m_gamepads[index]->id() != id)
        return nullptr;
    return m_gamepads[index].get();
}

void XInputGamepadProvider::playEffect(unsigned index, const String& id, GamepadHapticEffectType type, const GamepadEffectParameters& parameters, CompletionHandler<void(bool)>&& completionHandler)
{
    if (auto* gamepad = gamepadFor(index, id))
        return gamepad->playEffect(type, parameters, WTF::move(completionHandler));
    completionHandler(false);
}

void XInputGamepadProvider::stopEffects(unsigned index, const String& id, CompletionHandler<void()>&& completionHandler)
{
    if (auto* gamepad = gamepadFor(index, id))
        return gamepad->stopEffects(WTF::move(completionHandler));
    completionHandler();
}

} // namespace WebCore

#endif // ENABLE(GAMEPAD) && PLATFORM(WIN)
