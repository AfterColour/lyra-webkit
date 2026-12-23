/*
 * Copyright (C) 2018 Metrological Group B.V.
 * Copyright (C) 2020 Igalia S.L.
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

#pragma once

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER)

#include "GStreamerCaptureDevice.h"
#include "GStreamerCommon.h"
#include "GStreamerRemoteCapture.h"
#include "PipeWireCaptureDevice.h"

#include <wtf/Lock.h>
#include <wtf/ThreadSafeWeakPtr.h>
#include <wtf/WeakHashSet.h>

namespace WebCore {

class GStreamerCapturerObserver : public CanMakeWeakPtr<GStreamerCapturerObserver> {
public:
    virtual ~GStreamerCapturerObserver();

    void ref() const { virtualRef(); }
    void deref() const { virtualDeref(); }
    virtual void virtualRef() const = 0;
    virtual void virtualDeref() const = 0;

    virtual void sourceCapsChanged(const GstCaps*) { }
    virtual void captureEnded() { }
    virtual void captureDeviceUpdated(const GStreamerCaptureDevice&) { }
};

class GStreamerCapturer : public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<GStreamerCapturer> {
public:
    GStreamerCapturer(GStreamerCaptureDevice&&, GRefPtr<GstCaps>&&);
    GStreamerCapturer(const PipeWireCaptureDevice&);
#if OS(WINDOWS)
    // Lyra: a monitor (HMONITOR, DeviceType::Screen) or a window (HWND, DeviceType::Window),
    // captured with d3d11screencapturesrc; or the system audio (DeviceType::SystemAudio, handle 0),
    // recorded with wasapi2src from the default output device.
    GStreamerCapturer(const CaptureDevice&, uint64_t windowsDisplayHandle);
    // A floating source element for those.
    static GstElement* createWindowsDisplaySource(CaptureDevice::DeviceType, uint64_t windowsDisplayHandle);
#endif
    virtual ~GStreamerCapturer();

    virtual void tearDown(bool disconnectSignals);

    void setDevice(std::optional<GStreamerCaptureDevice>&&);

    void addObserver(GStreamerCapturerObserver&);
    void removeObserver(GStreamerCapturerObserver&);
    void forEachObserver(NOESCAPE const Function<void(GStreamerCapturerObserver&)>&);

    virtual void setupPipeline();
    void start();
    void stop();
    bool isStopped() const;
    [[nodiscard]] GRefPtr<GstCaps> caps();

    std::pair<GstClockTime, GstClockTime> queryLatency();

    GstElement* makeElement(ASCIILiteral factoryName);
    virtual GstElement* createSource();
    GRefPtr<GstElement> source()
    {
        Locker locker { m_lock };
        return m_src;
    }
    virtual ASCIILiteral name() = 0;

    GstElement* sink() const { return m_sink.get(); }

    GstElement* pipeline() const { return m_pipeline.get(); }
    virtual GstElement* createConverter() = 0;

    bool isInterrupted() const;
    void setInterrupted(bool);

    CaptureDevice::DeviceType deviceType() const { return m_deviceType; }
    GstDevice* gstDevice() const { return m_device ? m_device->device() : nullptr; }
    const String& devicePersistentId() const { return m_device ? m_device->persistentId() : emptyString(); }

    void stopDevice(bool disconnectSignals);

    struct SinkSignalsHolder {
        unsigned long newSampleSignalId;
    };

protected:
#if OS(WINDOWS)
    // Asks the capturing process for the device (see GStreamerRemoteCapture.h) when there is one.
    bool usesRemoteCapture() const;
    void startRemoteCapture();
    void stopRemoteCapture();
    bool isCapturingRemotely() const { return m_remoteCaptureID; }
    virtual void fillRemoteCaptureFormat(GStreamerRemoteCaptureTarget&) { }
#endif

    GRefPtr<GstElement> m_sink;
    GRefPtr<GstElement> m_src WTF_GUARDED_BY_LOCK(m_lock);
    GRefPtr<GstElement> m_valve;
    GRefPtr<GstElement> m_capsfilter;
    std::optional<GStreamerCaptureDevice> m_device { };
    std::optional<PipeWireCaptureDevice> m_pipewireDevice { };
#if OS(WINDOWS)
    std::optional<uint64_t> m_windowsDisplayHandle;
    uint64_t m_remoteCaptureID { 0 };
#endif
    GRefPtr<GstCaps> m_caps;
    GRefPtr<GstElement> m_pipeline;

private:
    Lock m_lock;
    CaptureDevice::DeviceType m_deviceType;
    WeakHashSet<GStreamerCapturerObserver> m_observers;
    RefPtr<PadProbeHandle<GStreamerCapturer>> m_pipewireProbe;
};

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
