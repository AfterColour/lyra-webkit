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

#pragma once

#if ENABLE(GAMEPAD) && PLATFORM(WIN)

#include <WebCore/GamepadProvider.h>
#include <array>
#include <optional>
#include <wtf/MonotonicTime.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>

namespace WebCore {

class XInputGamepad;

// Xbox-compatible controllers through XInput (up to four, in XInput's user slots). XInput has no
// connection notifications, so connected slots are polled every few milliseconds and empty ones
// every couple of seconds (polling an empty slot is slow). With nothing connected only the slow
// scan runs.
class XInputGamepadProvider final : public GamepadProvider {
    WTF_MAKE_NONCOPYABLE(XInputGamepadProvider);
    friend class NeverDestroyed<XInputGamepadProvider>;
public:
    WEBCORE_EXPORT static XInputGamepadProvider& singleton();

    void startMonitoringGamepads(GamepadProviderClient&) final;
    void stopMonitoringGamepads(GamepadProviderClient&) final;
    const Vector<WeakPtr<PlatformGamepad>>& platformGamepads() LIFETIME_BOUND final { return m_gamepadVector; }
    void playEffect(unsigned, const String&, GamepadHapticEffectType, const GamepadEffectParameters&, CompletionHandler<void(bool)>&&) final;
    void stopEffects(unsigned, const String&, CompletionHandler<void()>&&) final;

private:
    XInputGamepadProvider();
    ~XInputGamepadProvider();

    void pollTimerFired();
    void poll(bool includeEmptySlots);
    void disconnect(unsigned slot);
    void updatePollInterval();
    XInputGamepad* gamepadFor(unsigned index, const String& id);

    static constexpr unsigned slotCount = 4;
    std::array<std::unique_ptr<XInputGamepad>, slotCount> m_gamepads;
    Vector<WeakPtr<PlatformGamepad>> m_gamepadVector;
    RunLoop::Timer m_pollTimer;
    MonotonicTime m_lastEmptySlotScan;
    std::optional<Seconds> m_pollInterval;
    bool m_initialScanDone { false };
};

} // namespace WebCore

#endif // ENABLE(GAMEPAD) && PLATFORM(WIN)
