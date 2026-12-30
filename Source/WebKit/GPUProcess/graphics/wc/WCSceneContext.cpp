/*
 * Copyright (C) 2021 Sony Interactive Entertainment Inc.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "WCSceneContext.h"

#if USE(GRAPHICS_LAYER_WC)

#include <WebCore/GLContext.h>
#if USE(LIBEPOXY)
#include <epoxy/egl.h>
#else
#include <EGL/egl.h>
#include <EGL/eglext.h>
#endif
#include <atomic>
#include <windows.h>
#include <WebCore/PlatformDisplay.h>
#include <WebCore/TextureMapper.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(WCSceneContext);

WCSceneContext::WCSceneContext(uint64_t nativeWindow)
    : m_glContext(WebCore::GLContext::create(WebCore::PlatformDisplay::sharedDisplay(), reinterpret_cast<GLNativeWindowType>(nativeWindow)))
    , m_nativeWindow(nativeWindow)
{
    // Lyra: presenting does not wait for the display's vertical blank. The web process starts a
    // frame only after the previous one was presented (DrawingAreaWC), and with a blocking present
    // that round trip (main thread, IPC, the GPU's paint, then a whole vblank wait) no longer fit
    // in one refresh at high rates: pages ran at about half of a 240 Hz display (110-150 fps).
    // Frames still follow the display: rendering updates are started by its vblanks
    // (DisplayRefreshMonitorWin), and DWM shows the newest frame at each refresh without tearing.
    // MYBROWSER_VSYNC_PRESENT=1 brings the blocking present back (for comparing).
    static const bool vsyncPresent = [] {
        const char* v = getenv("MYBROWSER_VSYNC_PRESENT");
        return v && *v == '1';
    }();
    if (!vsyncPresent && m_glContext && m_glContext->makeContextCurrent())
        eglSwapInterval(eglGetCurrentDisplay(), 0);
}

WCSceneContext::~WCSceneContext() = default;

bool WCSceneContext::makeContextCurrent()
{
    if (!m_glContext)
        return false;
    return m_glContext->makeContextCurrent();
}

std::unique_ptr<WebCore::TextureMapper> WCSceneContext::createTextureMapper()
{
    return WebCore::TextureMapper::create();
}

WebCore::IntSize WCSceneContext::fitSwapChainToWindow()
{
    if (!m_glContext)
        return { };
    // eglWaitNative makes ANGLE (D3D) compare the swap chain with the window's client size and
    // resize it if they differ; nothing happens when they match.
    eglWaitNative(EGL_CORE_NATIVE_ENGINE);
    EGLint width = 0;
    EGLint height = 0;
    auto display = eglGetCurrentDisplay();
    auto surface = eglGetCurrentSurface(EGL_DRAW);
    if (!eglQuerySurface(display, surface, EGL_WIDTH, &width) || !eglQuerySurface(display, surface, EGL_HEIGHT, &height))
        return { };
    return { width, height };
}

void WCSceneContext::setWindowBackground(uint8_t red, uint8_t green, uint8_t blue)
{
    static auto setBackground = reinterpret_cast<void (*)(uint32_t)>(GetProcAddress(GetModuleHandleW(L"libGLESv2.dll"), "LyraSetWindowBackground"));
    if (setBackground)
        setBackground(red | (green << 8) | (blue << 16));
}

// For tests: MYBROWSER_TEST_BLACK_PAGES=flip is a graphics driver whose flip-model frames never reach
// the screen, "hardware" one that shows no frame of the graphics card at all, "crash" one that brings
// the process down.
static bool framesAreLostForTesting()
{
    static const bool lost = [] {
        const char* test = getenv("MYBROWSER_TEST_BLACK_PAGES");
        auto isSet = [](const char* name) {
            const char* value = getenv(name);
            return value && *value == '1';
        };
        if (!test)
            return false;
        bool isLost = !isSet(!strcmp(test, "flip") ? "MYBROWSER_DISABLE_FLIP_PRESENT" : "MYBROWSER_SOFTWARE_RENDERING");
        if (isLost && !strcmp(test, "crash"))
            CRASH();
        return isLost;
    }();
    return lost;
}

void WCSceneContext::didRunOutOfVideoMemory(const char* where)
{
    // Not again and again where memory stays short (another program needs it all).
    static std::atomic<bool> reported;
    if (!reported.exchange(true))
        WTFLogAlways("GPU process: out of video memory (%s)", where);
    FILETIME created, exited, kernel, user, now;
    GetSystemTimeAsFileTime(&now);
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        return;
    auto ticks = [](const FILETIME& time) { return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime; };
    constexpr uint64_t fiveMinutes = 5ull * 60 * 10'000'000;
    if (ticks(now) - ticks(created) < fiveMinutes)
        return;
    TerminateProcess(GetCurrentProcess(), 0);
}

void WCSceneContext::swapBuffers()
{
    if (framesAreLostForTesting())
        return;
    m_glContext->swapBuffers();
}

bool WCSceneContext::presentRect(const WebCore::IntRect& rect, int height)
{
    static auto postSubBuffer = reinterpret_cast<PFNEGLPOSTSUBBUFFERNVPROC>(eglGetProcAddress("eglPostSubBufferNV"));
    if (!postSubBuffer || !m_glContext)
        return false;
    if (framesAreLostForTesting())
        return true;
    // EGL counts y from the bottom.
    return postSubBuffer(eglGetCurrentDisplay(), eglGetCurrentSurface(EGL_DRAW), rect.x(), height - rect.maxY(), rect.width(), rect.height());
}

WebCore::IntSize WCSceneContext::clientSize() const
{
    RECT client;
    if (!GetClientRect(reinterpret_cast<HWND>(m_nativeWindow), &client))
        return { };
    return { client.right - client.left, client.bottom - client.top };
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
