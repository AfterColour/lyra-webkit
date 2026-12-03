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

#include "config.h"
#include "GStreamerRemoteCapture.h"

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)

#include "GStreamerCaptureDeviceManager.h"
#include "GStreamerCapturer.h"
#include "GStreamerCommon.h"
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>
#include <mutex>
#include <wtf/StdLibExtras.h>
#include <wtf/glib/GUniquePtr.h>

GST_DEBUG_CATEGORY_STATIC(webkit_remote_capture_debug);
#define GST_CAT_DEFAULT webkit_remote_capture_debug

namespace WebCore {

static GStreamerRemoteCaptureProvider* s_provider;

void GStreamerRemoteCaptureProvider::setSingleton(GStreamerRemoteCaptureProvider& provider)
{
    s_provider = &provider;
}

GStreamerRemoteCaptureProvider* GStreamerRemoteCaptureProvider::singletonIfExists()
{
    return s_provider;
}

void GStreamerRemoteCaptureProvider::pushFrame(GstElement* appsrc, std::span<const uint8_t> data, const String& capsString, uint64_t presentationTime, uint64_t duration)
{
    GRefPtr caps = adoptGRef(gst_caps_from_string(makeUTF8CString(capsString).legacyCStringPointer()));
    if (!caps)
        return;
    GRefPtr currentCaps = adoptGRef(gst_app_src_get_caps(GST_APP_SRC(appsrc)));
    if (!currentCaps || !gst_caps_is_equal(caps.get(), currentCaps.get()))
        gst_app_src_set_caps(GST_APP_SRC(appsrc), caps.get());

    auto* buffer = gst_buffer_new_allocate(nullptr, data.size(), nullptr);
    if (!buffer)
        return;
    gst_buffer_fill(buffer, 0, data.data(), data.size());
    // The time of the system clock, of which the running time starts at the base time.
    if (GST_CLOCK_TIME_IS_VALID(presentationTime)) {
        auto baseTime = gst_element_get_base_time(appsrc);
        presentationTime = presentationTime > baseTime ? presentationTime - baseTime : 0;
    }
    GST_BUFFER_PTS(buffer) = presentationTime;
    GST_BUFFER_DURATION(buffer) = duration;
    gst_app_src_push_buffer(GST_APP_SRC(appsrc), buffer);
}

void GStreamerRemoteCaptureProvider::endOfStream(GstElement* appsrc)
{
    gst_app_src_end_of_stream(GST_APP_SRC(appsrc));
}

static bool ensureInitialized()
{
    if (!ensureGStreamerInitializedNonWebProcess())
        return false;
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        GST_DEBUG_CATEGORY_INIT(webkit_remote_capture_debug, "webkitremotecapture", 0, "WebKit Remote Capture");
    });
    return true;
}

static OptionSet<CaptureDevice::DeviceType> deviceTypes(bool video)
{
    if (video)
        return { CaptureDevice::DeviceType::Camera };
    return { CaptureDevice::DeviceType::Microphone, CaptureDevice::DeviceType::Speaker };
}

Vector<GStreamerRemoteCaptureDevice> GStreamerCaptureSession::captureDevices(bool video)
{
    if (!ensureInitialized())
        return { };
    auto types = deviceTypes(video);
    Vector<GStreamerRemoteCaptureDevice> devices;
    for (auto& device : GStreamerCaptureDeviceManager::probeDevices(types)) {
        auto description = GStreamerCaptureDeviceManager::describeDevice(device.get(), types);
        if (!description)
            continue;
        if (GRefPtr caps = adoptGRef(gst_device_get_caps(device.get()))) {
            GUniquePtr<char> capsString(gst_caps_to_string(caps.get()));
            description->caps = String::fromUTF8(capsString.get());
        }
        devices.append(WTF::move(*description));
    }
    return devices;
}

RefPtr<GStreamerCaptureSession> GStreamerCaptureSession::create(const GStreamerRemoteCaptureTarget& target, FrameCallback&& frameCallback, EndedCallback&& endedCallback)
{
    if (!ensureInitialized())
        return nullptr;
    Ref session = adoptRef(*new GStreamerCaptureSession(WTF::move(frameCallback), WTF::move(endedCallback)));
    if (!session->start(target))
        return nullptr;
    return session;
}

GStreamerCaptureSession::GStreamerCaptureSession(FrameCallback&& frameCallback, EndedCallback&& endedCallback)
    : m_frameCallback(WTF::move(frameCallback))
    , m_endedCallback(WTF::move(endedCallback))
{
}

GStreamerCaptureSession::~GStreamerCaptureSession()
{
    stop();
}

void GStreamerCaptureSession::stop()
{
    auto pipeline = std::exchange(m_pipeline, nullptr);
    if (!pipeline)
        return;
    gst_element_set_state(pipeline.get(), GST_STATE_NULL);
    GRefPtr bus = adoptGRef(gst_pipeline_get_bus(GST_PIPELINE(pipeline.get())));
    gst_bus_set_sync_handler(bus.get(), nullptr, nullptr, nullptr);
}

// Takes the media type from the device's own caps, so that nothing but a size comes from the web process.
static GRefPtr<GstCaps> cameraCaps(GstDevice* device, const GStreamerRemoteCaptureTarget& target)
{
    GRefPtr deviceCaps = adoptGRef(gst_device_get_caps(device));
    if (!deviceCaps)
        return nullptr;
    auto mimeType = makeUTF8CString(target.mimeType);
    for (unsigned i = 0; i < gst_caps_get_size(deviceCaps.get()); ++i) {
        auto* structure = gst_caps_get_structure(deviceCaps.get(), i);
        if (!gst_structure_has_name(structure, mimeType.legacyCStringPointer()))
            continue;
        GRefPtr caps = adoptGRef(gst_caps_new_empty_simple(gst_structure_get_name(structure)));
        if (target.width > 0 && target.height > 0)
            gst_caps_set_simple(caps.get(), "width", G_TYPE_INT, target.width, "height", G_TYPE_INT, target.height, nullptr);
        return caps;
    }
    return nullptr;
}

bool GStreamerCaptureSession::start(const GStreamerRemoteCaptureTarget& target)
{
    GRefPtr<GstElement> source;
    GRefPtr<GstCaps> caps;
    bool isVideo = true;

    switch (target.type) {
    case CaptureDevice::DeviceType::Screen:
    case CaptureDevice::DeviceType::Window:
    case CaptureDevice::DeviceType::SystemAudio:
        source = GStreamerCapturer::createWindowsDisplaySource(target.type, target.displayHandle);
        isVideo = target.type != CaptureDevice::DeviceType::SystemAudio;
        // System memory BGRA, so that the frames can be read without a D3D11 device.
        if (isVideo)
            caps = adoptGRef(gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "BGRA", nullptr));
        else
            caps = adoptGRef(gst_caps_new_empty_simple("audio/x-raw"));
        break;
    case CaptureDevice::DeviceType::Camera:
    case CaptureDevice::DeviceType::Microphone: {
        isVideo = target.type == CaptureDevice::DeviceType::Camera;
        auto types = deviceTypes(isVideo);
        for (auto& device : GStreamerCaptureDeviceManager::probeDevices(types)) {
            auto description = GStreamerCaptureDeviceManager::describeDevice(device.get(), types);
            if (!description || description->type != target.type || description->persistentId != target.persistentId)
                continue;
            if (isVideo)
                caps = cameraCaps(device.get(), target);
            else
                caps = adoptGRef(gst_caps_new_empty_simple("audio/x-raw"));
            if (caps)
                source = gst_device_create_element(device.get(), nullptr);
            break;
        }
        if (source)
            g_object_set(source.get(), "do-timestamp", TRUE, nullptr);
        break;
    }
    default:
        break;
    }
    if (!source)
        return false;

    GRefPtr<GstElement> filter = gst_element_factory_make("capsfilter", nullptr);
    GRefPtr<GstElement> queue = gst_element_factory_make("queue", nullptr);
    GRefPtr<GstElement> sink = gst_element_factory_make("appsink", nullptr);
    if (!filter || !queue || !sink)
        return false;
    g_object_set(filter.get(), "caps", caps.get(), nullptr);
    g_object_set(sink.get(), "sync", FALSE, "enable-last-sample", FALSE, nullptr);
    if (isVideo) {
        // A slow consumer loses frames instead of getting late ones.
        g_object_set(queue.get(), "max-size-buffers", 2, "max-size-bytes", 0, "max-size-time", static_cast<guint64>(0), nullptr);
        gst_util_set_object_arg(G_OBJECT(queue.get()), "leaky", "downstream");
        g_object_set(sink.get(), "max-buffers", 2, "drop", TRUE, nullptr);
    }

    // The timestamps are times of the system clock, which all processes share.
    m_pipeline = gst_pipeline_new(nullptr);
    GRefPtr clock = adoptGRef(gst_system_clock_obtain());
    gst_pipeline_use_clock(GST_PIPELINE(m_pipeline.get()), clock.get());
    gst_element_set_base_time(m_pipeline.get(), 0);
    gst_element_set_start_time(m_pipeline.get(), GST_CLOCK_TIME_NONE);
    gst_bin_add_many(GST_BIN(m_pipeline.get()), source.get(), filter.get(), queue.get(), sink.get(), nullptr);
    if (!gst_element_link_many(source.get(), filter.get(), queue.get(), sink.get(), nullptr))
        return false;

    GstAppSinkCallbacks callbacks { };
    callbacks.new_sample = [](GstAppSink* appsink, gpointer data) -> GstFlowReturn {
        GRefPtr sample = adoptGRef(gst_app_sink_pull_sample(appsink));
        if (sample)
            static_cast<GStreamerCaptureSession*>(data)->handleSample(sample.get());
        return GST_FLOW_OK;
    };
    gst_app_sink_set_callbacks(GST_APP_SINK(sink.get()), &callbacks, this, nullptr);

    GRefPtr bus = adoptGRef(gst_pipeline_get_bus(GST_PIPELINE(m_pipeline.get())));
    gst_bus_set_sync_handler(bus.get(), [](GstBus*, GstMessage* message, gpointer data) -> GstBusSyncReply {
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR || GST_MESSAGE_TYPE(message) == GST_MESSAGE_EOS) {
            GST_WARNING("Capture ended: %" GST_PTR_FORMAT, message);
            static_cast<GStreamerCaptureSession*>(data)->m_endedCallback();
        }
        gst_message_unref(message);
        return GST_BUS_DROP;
    }, this, nullptr);

    if (gst_element_set_state(m_pipeline.get(), GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        GST_WARNING("Cannot start the capture pipeline");
        return false;
    }
    return true;
}

void GStreamerCaptureSession::handleSample(GstSample* sample)
{
    auto* buffer = gst_sample_get_buffer(sample);
    auto* caps = gst_sample_get_caps(sample);
    if (!buffer || !caps)
        return;

    GUniquePtr<char> capsString(gst_caps_to_string(caps));
    auto capsText = String::fromUTF8(capsString.get());
    auto presentationTime = GST_BUFFER_PTS(buffer);
    auto duration = GST_BUFFER_DURATION(buffer);

    GstVideoInfo info;
    if (gst_structure_has_name(gst_caps_get_structure(caps, 0), "video/x-raw") && gst_video_info_from_caps(&info, caps)) {
        // Drivers pad the rows; on the other side the caps alone describe the frame.
        size_t size = GST_VIDEO_INFO_SIZE(&info);
        m_frameCallback(size, capsText, presentationTime, duration, [&](std::span<uint8_t> destination) {
            GstVideoFrame sourceFrame;
            if (!gst_video_frame_map(&sourceFrame, &info, buffer, GST_MAP_READ))
                return false;
            GRefPtr<GstBuffer> destinationBuffer = adoptGRef(gst_buffer_new_wrapped_full(static_cast<GstMemoryFlags>(0), destination.data(), destination.size(), 0, size, nullptr, nullptr));
            GstVideoFrame destinationFrame;
            bool copied = false;
            if (gst_video_frame_map(&destinationFrame, &info, destinationBuffer.get(), GST_MAP_WRITE)) {
                copied = gst_video_frame_copy(&destinationFrame, &sourceFrame);
                gst_video_frame_unmap(&destinationFrame);
            }
            gst_video_frame_unmap(&sourceFrame);
            return copied;
        });
        return;
    }

    size_t size = gst_buffer_get_size(buffer);
    m_frameCallback(size, capsText, presentationTime, duration, [&](std::span<uint8_t> destination) {
        return gst_buffer_extract(buffer, 0, destination.data(), size) == size;
    });
}

#undef GST_CAT_DEFAULT

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)
