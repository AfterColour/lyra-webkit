/*
 * Copyright (C) 2018 Metrological Group B.V.
 * Author: Thibault Saunier <tsaunier@igalia.com>
 * Author: Alejandro G. Castro <alex@igalia.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * aint with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
#include "GStreamerCaptureDeviceManager.h"

#include "GStreamerVideoCaptureSource.h"
#include "PipeWireCaptureDevice.h"
#include <wtf/UUID.h>
#include <wtf/glib/GMallocString.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/text/MakeString.h>

#if OS(WINDOWS)
#include <windows.h>
#include <dwmapi.h>
#include <wtf/HexNumber.h>
#include <wtf/text/StringToIntegerConversion.h>
#endif

namespace WebCore {

GStreamerDisplayCaptureDeviceManager& GStreamerDisplayCaptureDeviceManager::singleton()
{
    static NeverDestroyed<GStreamerDisplayCaptureDeviceManager> manager;
    return manager;
}

GStreamerDisplayCaptureDeviceManager::GStreamerDisplayCaptureDeviceManager() = default;

GStreamerDisplayCaptureDeviceManager::~GStreamerDisplayCaptureDeviceManager()
{
    for (auto& sourceId : m_sessions.keys())
        stopSource(sourceId);
}

#if OS(WINDOWS)
// Lyra: on Windows every monitor and every shareable top-level window is a device, captured with
// d3d11screencapturesrc. Persistent IDs are "screen:<HMONITOR>" and "window:<HWND>" in hex, so the
// browser's picker can show monitor names and window titles for the IDs it gets through the C API.
static constexpr auto screenIDPrefix = "screen:"_s;
static constexpr auto windowIDPrefix = "window:"_s;

static bool isShareableWindow(HWND window)
{
    if (!IsWindowVisible(window) || IsIconic(window))
        return false;
    if (GetAncestor(window, GA_ROOT) != window)
        return false;
    auto exStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW)
        return false;
    if (GetWindow(window, GW_OWNER) && !(exStyle & WS_EX_APPWINDOW))
        return false;
    // Suspended UWP apps, windows on other virtual desktops and similar are cloaked: invisible to the user.
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
        return false;
    if (!GetWindowTextLengthW(window))
        return false;
    RECT rect { };
    if (!GetWindowRect(window, &rect) || rect.right - rect.left < 2 || rect.bottom - rect.top < 2)
        return false;
    return true;
}

static String windowTitle(HWND window)
{
    int length = GetWindowTextLengthW(window);
    if (length <= 0)
        return { };
    Vector<wchar_t> buffer(length + 1);
    int copied = GetWindowTextW(window, buffer.mutableSpan().data(), length + 1);
    return String(buffer.span().data(), static_cast<unsigned>(std::max(copied, 0)));
}

static String handleID(ASCIILiteral prefix, uint64_t handle)
{
    return makeString(prefix, hex(handle));
}

static std::optional<std::pair<CaptureDevice::DeviceType, uint64_t>> parseHandleID(const String& persistentId)
{
    CaptureDevice::DeviceType type;
    unsigned prefixLength;
    if (persistentId.startsWith(screenIDPrefix)) {
        type = CaptureDevice::DeviceType::Screen;
        prefixLength = screenIDPrefix.length();
    } else if (persistentId.startsWith(windowIDPrefix)) {
        type = CaptureDevice::DeviceType::Window;
        prefixLength = windowIDPrefix.length();
    } else
        return std::nullopt;
    auto handle = parseInteger<uint64_t>(StringView(persistentId).substring(prefixLength), 16);
    if (!handle || !*handle)
        return std::nullopt;
    return std::pair { type, *handle };
}

void GStreamerDisplayCaptureDeviceManager::computeCaptureDevices(CompletionHandler<void()>&& callback)
{
    m_devices.clear();

    Vector<HMONITOR> monitors;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
        reinterpret_cast<Vector<HMONITOR>*>(data)->append(monitor);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&monitors));

    unsigned index = 0;
    for (auto monitor : monitors) {
        MONITORINFOEXW info { };
        info.cbSize = sizeof(info);
        String deviceName;
        if (GetMonitorInfoW(monitor, &info))
            deviceName = String(info.szDevice);
        auto label = makeString("Screen "_s, ++index, deviceName.isEmpty() ? String() : makeString(" ("_s, deviceName, ')'));
        CaptureDevice device(handleID(screenIDPrefix, reinterpret_cast<uintptr_t>(monitor)), CaptureDevice::DeviceType::Screen, label);
        device.setEnabled(true);
        m_devices.append(WTF::move(device));
    }

    Vector<HWND> windows;
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        if (isShareableWindow(window))
            reinterpret_cast<Vector<HWND>*>(data)->append(window);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&windows));

    for (auto window : windows) {
        CaptureDevice device(handleID(windowIDPrefix, reinterpret_cast<uintptr_t>(window)), CaptureDevice::DeviceType::Window, windowTitle(window));
        device.setEnabled(true);
        m_devices.append(WTF::move(device));
    }

    callback();
}

CaptureSourceOrError GStreamerDisplayCaptureDeviceManager::createDisplayCaptureSource(const CaptureDevice& device, MediaDeviceHashSalts&& hashSalts, const MediaConstraints* constraints)
{
    auto target = parseHandleID(device.persistentId());
    if (!target || target->first != device.type())
        return CaptureSourceOrError({ "Unknown display capture device"_s, MediaAccessDenialReason::HardwareError });
    if (target->first == CaptureDevice::DeviceType::Window && !IsWindow(reinterpret_cast<HWND>(static_cast<uintptr_t>(target->second))))
        return CaptureSourceOrError({ "The window to capture was closed"_s, MediaAccessDenialReason::HardwareError });
    return GStreamerVideoCaptureSource::createWindowsDisplaySource(device, target->second, WTF::move(hashSalts), constraints);
}

void GStreamerDisplayCaptureDeviceManager::stopSource(const String&)
{
}

#else // OS(WINDOWS)

void GStreamerDisplayCaptureDeviceManager::computeCaptureDevices(CompletionHandler<void()>&& callback)
{
    m_devices.clear();

    CaptureDevice screenCaptureDevice(createVersion4UUIDString(), CaptureDevice::DeviceType::Screen, "Capture Screen"_s);
    screenCaptureDevice.setEnabled(true);
    m_devices.append(WTF::move(screenCaptureDevice));
    callback();
}

CaptureSourceOrError GStreamerDisplayCaptureDeviceManager::createDisplayCaptureSource(const CaptureDevice& device, MediaDeviceHashSalts&& hashSalts, const MediaConstraints* constraints)
{
    const auto it = m_sessions.find(device.persistentId());
    if (it != m_sessions.end()) {
        auto& node = it->value;
        PipeWireCaptureDevice pipewireCaptureDevice { *node, device.persistentId(), device.type(), device.label(), device.groupId() };
        return GStreamerVideoCaptureSource::createPipewireSource(WTF::move(pipewireCaptureDevice), WTF::move(hashSalts), constraints);
    }

    if (!m_portal)
        m_portal = DesktopPortalScreenCast::create();
    if (!m_portal)
        return CaptureSourceOrError({ { }, MediaAccessDenialReason::PermissionDenied });

    auto session = m_portal->createScreencastSession();
    if (!session)
        return CaptureSourceOrError({ { }, MediaAccessDenialReason::PermissionDenied });

    // FIXME: Maybe check this depending on device.type().
    auto outputType = GStreamerDisplayCaptureDeviceManager::PipeWireOutputType::Monitor | GStreamerDisplayCaptureDeviceManager::PipeWireOutputType::Window;

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(static_cast<uint32_t>(outputType)));
    g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(false));

    if (auto version = m_portal->getProperty("version")) {
        if (g_variant_get_uint32(version.get()) >= 2) {
            // Enable embedded cursor. FIXME: Should be checked in the constraints.
            g_variant_builder_add(&options, "{sv}", "cursor_mode", g_variant_new_uint32(2));
        }
    }

    auto result = session->selectSources(options);
    if (!result)
        return CaptureSourceOrError({ { }, MediaAccessDenialReason::PermissionDenied });

    GUniqueOutPtr<char> objectPathChars;
    g_variant_get(result.get(), "(o)", &objectPathChars.outPtr());
    auto objectPath = GMallocString::unsafeAdoptFromUTF8(WTF::move(objectPathChars));
    m_portal->waitResponseSignal(toUTF8CStringView(objectPath));

    result = session->start();
    if (!result)
        return CaptureSourceOrError({ { }, MediaAccessDenialReason::PermissionDenied });

    std::optional<uint32_t> nodeId;
    g_variant_get(result.get(), "(o)", &objectPathChars.outPtr());
    objectPath = GMallocString::unsafeAdoptFromUTF8(WTF::move(objectPathChars));
    m_portal->waitResponseSignal(toUTF8CStringView(objectPath), [&nodeId](GVariant* parameters) mutable {
        uint32_t portalResponse;
        GRefPtr<GVariant> responseData;
        g_variant_get(parameters, "(u@a{sv})", &portalResponse, &responseData.outPtr());

        if (portalResponse) {
            WTFLogAlways("User cancelled the Start request or an unknown error happened");
            return;
        }

        // The portal interface allows multiple streams but we care only about the first one.
        GUniqueOutPtr<GVariantIter> iter;
        if (g_variant_lookup(responseData.get(), "streams", "a(ua{sv})", &iter.outPtr())) {
            GRefPtr variant = adoptGRef(g_variant_iter_next_value(iter.get()));
            if (!variant) {
                WTFLogAlways("Stream list is empty");
                return;
            }

            uint32_t streamId;
            GRefPtr<GVariant> options;
            g_variant_get(variant.get(), "(u@a{sv})", &streamId, &options.outPtr());
            nodeId = streamId;
        }
    });

    if (!nodeId) {
        WTFLogAlways("Unable to retrieve display capture session data");
        return CaptureSourceOrError({ { } , MediaAccessDenialReason::PermissionDenied });
    }

    auto nodeData = session->openPipewireRemote();
    if (!nodeData)
        return CaptureSourceOrError({ { }, MediaAccessDenialReason::PermissionDenied });

    nodeData->objectId = *nodeId;
    PipeWireCaptureDevice pipewireCaptureDevice { *nodeData, device.persistentId(), device.type(), device.label(), device.groupId() };
    m_sessions.add(device.persistentId(), makeUnique<PipeWireNodeData>(WTF::move(*nodeData)));
    return GStreamerVideoCaptureSource::createPipewireSource(WTF::move(pipewireCaptureDevice), WTF::move(hashSalts), constraints);
}

void GStreamerDisplayCaptureDeviceManager::stopSource(const String& persistentID)
{
    if (!m_portal) [[unlikely]]
        return;

    auto session = m_sessions.take(persistentID);
    m_portal->closeSession(session->path);
}

#endif // OS(WINDOWS)

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
