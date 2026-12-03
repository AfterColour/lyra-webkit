/*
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

#pragma once

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)

#include <WebCore/GRefPtrGStreamer.h>
#include <WebCore/GStreamerRemoteCaptureDevice.h>
#include <WebCore/GStreamerRemoteCaptureTarget.h>
#include <gst/gst.h>
#include <span>
#include <wtf/Function.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Vector.h>
#include <wtf/glib/GRefPtr.h>

namespace WebCore {

// The sandbox of the web process closes the cameras, the microphones and the screen to it, so
// the GPU process captures them (GStreamerCaptureSession) and sends the frames over. In the web
// process an appsrc, fed by GStreamerRemoteCaptureProvider, stands in for the device.

class GStreamerRemoteCaptureProvider {
public:
    virtual ~GStreamerRemoteCaptureProvider() = default;

    WEBCORE_EXPORT static void setSingleton(GStreamerRemoteCaptureProvider&);
    static GStreamerRemoteCaptureProvider* singletonIfExists();

    virtual Vector<GStreamerRemoteCaptureDevice> captureDevices(bool video) = 0;
    // Returns 0 on failure.
    virtual uint64_t startCapture(const GStreamerRemoteCaptureTarget&, GstElement* appsrc) = 0;
    virtual void stopCapture(uint64_t) = 0;

    // Called by the provider, on any thread.
    WEBCORE_EXPORT static void pushFrame(GstElement* appsrc, std::span<const uint8_t>, const String& caps, uint64_t presentationTime, uint64_t duration);
    WEBCORE_EXPORT static void endOfStream(GstElement* appsrc);
};

class GStreamerCaptureSession : public ThreadSafeRefCounted<GStreamerCaptureSession> {
public:
    // Both are called on GStreamer's threads. The frame callback gets the size of the frame and
    // a function that writes it.
    using FrameCallback = Function<void(size_t, const String& caps, uint64_t presentationTime, uint64_t duration, const Function<bool(std::span<uint8_t>)>& write)>;
    using EndedCallback = Function<void()>;

    WEBCORE_EXPORT static Vector<GStreamerRemoteCaptureDevice> captureDevices(bool video);
    WEBCORE_EXPORT static RefPtr<GStreamerCaptureSession> create(const GStreamerRemoteCaptureTarget&, FrameCallback&&, EndedCallback&&);
    WEBCORE_EXPORT ~GStreamerCaptureSession();

    // Neither callback runs after this returns.
    WEBCORE_EXPORT void stop();

private:
    GStreamerCaptureSession(FrameCallback&&, EndedCallback&&);
    bool start(const GStreamerRemoteCaptureTarget&);
    void handleSample(GstSample*);

    FrameCallback m_frameCallback;
    EndedCallback m_endedCallback;
    GRefPtr<GstElement> m_pipeline;
};

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)
