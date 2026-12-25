/*
 * Copyright (C) 2020 Sony Interactive Entertainment Inc.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#include "config.h"
#include "PlatformDisplayWin.h"

#include "GLContext.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cstdlib>
#include <windows.h>
#include <wtf/HexNumber.h>
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/SHA1.h>
#include <wtf/Vector.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/WTFString.h>

namespace WebCore {

// Lyra: ANGLE compiles the D3D shaders of a program at its first draw, which took 20-50 ms for
// each program variant the compositor or Skia needed, on every start (visible as hitches while
// scrolling a busy page). With EGL_ANDROID_blob_cache ANGLE hands each linked program to us and
// asks for it again on the next link of the same program; it is kept as one file per key in the
// folder named by WEBKIT_SHADER_CACHE_DIR. Processes that cannot write there just miss the cache.
namespace ShaderBlobCache {

static constexpr uint64_t maxTotalBytes = 64 * 1024 * 1024;

struct State {
    Lock lock;
    String directory;
    bool initialized { false };
    uint64_t totalBytes { 0 };
    // ANGLE asks for an entry's size first and then for its bytes: keep the last one read.
    Vector<uint8_t> lastKey;
    Vector<uint8_t> lastValue;
};

static State& state()
{
    static NeverDestroyed<State> state;
    return state;
}

static String fileNameForKey(std::span<const uint8_t> key)
{
    SHA1 sha1;
    sha1.addBytes(key);
    SHA1::Digest digest;
    sha1.computeHash(digest);
    StringBuilder name;
    for (auto byte : digest)
        name.append(hex(byte, 2, Lowercase));
    return name.toString();
}

// Called with the lock held.
static bool ensureInitialized(State& state)
{
    if (state.initialized)
        return !state.directory.isEmpty();
    state.initialized = true;

    wchar_t buffer[MAX_PATH];
    DWORD length = GetEnvironmentVariableW(L"WEBKIT_SHADER_CACHE_DIR", buffer, MAX_PATH);
    if (!length || length >= MAX_PATH)
        return false;
    String directory(std::span<const char16_t>(reinterpret_cast<const char16_t*>(buffer), length));
    CreateDirectoryW(directory.wideCharacters().span().data(), nullptr);

    // Count what is there; past the limit (an old engine's programs pile up), start over.
    Vector<String> files;
    uint64_t total = 0;
    WIN32_FIND_DATAW data;
    String pattern = makeString(directory, "\\*"_s);
    HANDLE find = FindFirstFileW(pattern.wideCharacters().span().data(), &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            files.append(String(std::span<const char16_t>(reinterpret_cast<const char16_t*>(data.cFileName), wcslen(data.cFileName))));
            total += (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    if (total > maxTotalBytes) {
        for (auto& file : files)
            DeleteFileW(makeString(directory, '\\', file).wideCharacters().span().data());
        total = 0;
    }
    state.totalBytes = total;
    state.directory = WTF::move(directory);
    return true;
}

// File layout: key size (4 bytes), key, value.
static void setBlob(const void* keyData, EGLsizeiANDROID keySize, const void* valueData, EGLsizeiANDROID valueSize)
{
    if (keySize <= 0 || valueSize <= 0)
        return;
    auto key = std::span(static_cast<const uint8_t*>(keyData), static_cast<size_t>(keySize));
    auto value = std::span(static_cast<const uint8_t*>(valueData), static_cast<size_t>(valueSize));

    auto& state = ShaderBlobCache::state();
    Locker locker { state.lock };
    if (!ensureInitialized(state))
        return;
    uint64_t size = sizeof(uint32_t) + key.size() + value.size();
    if (state.totalBytes + size > maxTotalBytes)
        return;

    String path = makeString(state.directory, '\\', fileNameForKey(key));
    String temporaryPath = makeString(path, ".tmp"_s, GetCurrentProcessId());
    HANDLE file = CreateFileW(temporaryPath.wideCharacters().span().data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    uint32_t keyLength = key.size();
    DWORD written = 0;
    bool ok = WriteFile(file, &keyLength, sizeof(keyLength), &written, nullptr) && written == sizeof(keyLength)
        && WriteFile(file, key.data(), key.size(), &written, nullptr) && written == key.size()
        && WriteFile(file, value.data(), value.size(), &written, nullptr) && written == value.size();
    CloseHandle(file);
    // Another process may write the same program at the same time: whole files replace each other.
    if (!ok || !MoveFileExW(temporaryPath.wideCharacters().span().data(), path.wideCharacters().span().data(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temporaryPath.wideCharacters().span().data());
        return;
    }
    state.totalBytes += size;
}

static EGLsizeiANDROID getBlob(const void* keyData, EGLsizeiANDROID keySize, void* valueData, EGLsizeiANDROID valueSize)
{
    if (keySize <= 0)
        return 0;
    auto key = std::span(static_cast<const uint8_t*>(keyData), static_cast<size_t>(keySize));

    auto& state = ShaderBlobCache::state();
    Locker locker { state.lock };
    if (!ensureInitialized(state))
        return 0;

    if (!(state.lastKey.span().size() == key.size() && equalSpans(state.lastKey.span(), key))) {
        state.lastKey.clear();
        state.lastValue.clear();
        String path = makeString(state.directory, '\\', fileNameForKey(key));
        HANDLE file = CreateFileW(path.wideCharacters().span().data(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return 0;
        LARGE_INTEGER fileSize;
        Vector<uint8_t> contents;
        bool ok = GetFileSizeEx(file, &fileSize) && fileSize.QuadPart > static_cast<LONGLONG>(sizeof(uint32_t) + key.size())
            && fileSize.QuadPart < static_cast<LONGLONG>(maxTotalBytes);
        if (ok) {
            contents.grow(static_cast<size_t>(fileSize.QuadPart));
            DWORD read = 0;
            ok = ReadFile(file, contents.mutableSpan().data(), contents.size(), &read, nullptr) && read == contents.size();
        }
        CloseHandle(file);
        if (!ok)
            return 0;
        uint32_t storedKeySize;
        memcpy(&storedKeySize, contents.span().data(), sizeof(storedKeySize));
        if (storedKeySize != key.size() || !equalSpans(contents.span().subspan(sizeof(uint32_t), key.size()), key))
            return 0;
        state.lastKey.append(key);
        state.lastValue.append(contents.span().subspan(sizeof(uint32_t) + key.size()));
    }

    EGLsizeiANDROID size = state.lastValue.size();
    if (valueSize >= size && valueData)
        memcpy(valueData, state.lastValue.span().data(), size);
    return size;
}

static void install(EGLDisplay display)
{
    if (!GetEnvironmentVariableW(L"WEBKIT_SHADER_CACHE_DIR", nullptr, 0))
        return;
    auto setBlobCacheFuncs = reinterpret_cast<PFNEGLSETBLOBCACHEFUNCSANDROIDPROC>(eglGetProcAddress("eglSetBlobCacheFuncsANDROID"));
    if (setBlobCacheFuncs)
        setBlobCacheFuncs(display, setBlob, getBlob);
}

} // namespace ShaderBlobCache

std::unique_ptr<PlatformDisplayWin> PlatformDisplayWin::create()
{
    // Lyra: MYBROWSER_SOFTWARE_RENDERING=1 (Lyra's "draw pages without the graphics card", and safe
    // mode) puts ANGLE on WARP, the D3D11 software rasterizer of Windows. For a graphics driver that
    // leaves every page black or garbles text: slower, but it does not depend on the driver at all.
    static const bool software = [] {
        const char* value = std::getenv("MYBROWSER_SOFTWARE_RENDERING");
        return value && *value == '1';
    }();
    // For tests: MYBROWSER_TEST_FEATURE_LEVEL=10_1 or 10_0 is a graphics card without Direct3D 11,
    // "none" one that cannot be used at all.
    static const char* const testFeatureLevel = std::getenv("MYBROWSER_TEST_FEATURE_LEVEL");
    auto createDisplay = [](bool software) -> RefPtr<GLDisplay> {
        if (!software && testFeatureLevel && !strcmp(testFeatureLevel, "none"))
            return nullptr;
        // Disable debug layers that makes some tests fail because
        // ANGLE fills uninitialized buffers with
        // kDebugColorInitClearValue in debug builds.
        Vector<EGLint> attributes {
            EGL_PLATFORM_ANGLE_DEBUG_LAYERS_ENABLED_ANGLE, EGL_FALSE,
            EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
        };
        if (software)
            attributes.appendList({ EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_DEVICE_TYPE_D3D_WARP_ANGLE });
        else if (testFeatureLevel) {
            attributes.appendList({ EGL_PLATFORM_ANGLE_MAX_VERSION_MAJOR_ANGLE, 10,
                EGL_PLATFORM_ANGLE_MAX_VERSION_MINOR_ANGLE, !strcmp(testFeatureLevel, "10_1") ? 1 : 0 });
        }
        attributes.append(EGL_NONE);
        return GLDisplay::create(eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, EGL_DEFAULT_DISPLAY, attributes.span().data()));
    };
    if (software)
        WTFLogAlways("GPU: software rendering (WARP)");
    auto glDisplay = createDisplay(software);
    if (!glDisplay && !software) {
        // Lyra: no Direct3D device on the graphics card (an old card or a broken driver). Pages drawn
        // by the software rasterizer are slower, but without a display there would be none at all.
        WTFLogAlways("GPU: no EGL display on the graphics card (%s); software rendering (WARP)", GLContext::lastErrorString());
        glDisplay = createDisplay(true);
    }
    if (!glDisplay) {
        WTFLogAlways("Could not create EGL display: %s. Aborting...", GLContext::lastErrorString());
        CRASH();
    }
    ShaderBlobCache::install(glDisplay->eglDisplay());

    return std::unique_ptr<PlatformDisplayWin>(new PlatformDisplayWin(glDisplay.releaseNonNull()));
}

PlatformDisplayWin::PlatformDisplayWin(Ref<GLDisplay>&& glDisplay)
    : PlatformDisplay(WTF::move(glDisplay))
{
}

} // namespace WebCore
