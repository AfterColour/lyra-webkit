/*
 * Copyright (C) 2026 AfterColour Studios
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
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"
#include "AndroidCameraSource.h"

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && USE(LIBWEBRTC) && OS(ANDROID)

#include "GStreamerCommon.h"
#include "VideoFrame.h"
#include "VideoFrameMetadataGStreamer.h"
#include <camera/NdkCameraManager.h>
#include <dlfcn.h>
#include <gst/base/gstpushsrc.h>
#include <gst/video/video.h>
#include <media/NdkImageReader.h>
#include <mutex>
#include <wtf/Condition.h>
#include <wtf/Lock.h>
#include <wtf/MonotonicTime.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/glib/WTFGType.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <third_party/libyuv/include/libyuv/convert.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

using namespace WebCore;

GST_DEBUG_CATEGORY_STATIC(webkitAndroidCameraSourceDebug);
#define GST_CAT_DEFAULT webkitAndroidCameraSourceDebug

// Another app may take the camera, and Android takes it from apps in the background. The source waits for it.
static constexpr Seconds reopenInterval { 1_s };
// How often the rotation of the display is read.
static constexpr Seconds rotationInterval { 300_ms };

struct CameraManagerDeleter {
    void operator()(ACameraManager* manager) const { ACameraManager_delete(manager); }
};

struct CameraMetadataDeleter {
    void operator()(ACameraMetadata* metadata) const { ACameraMetadata_free(metadata); }
};

typedef struct _WebKitAndroidCameraSource WebKitAndroidCameraSource;
typedef struct _WebKitAndroidCameraSourceClass WebKitAndroidCameraSourceClass;
typedef struct _WebKitAndroidCameraSourcePrivate WebKitAndroidCameraSourcePrivate;

struct _WebKitAndroidCameraSourcePrivate {
    GUniquePtr<char> cameraID;
    int sensorOrientation { 0 };
    bool isFrontFacing { false };

    std::unique_ptr<ACameraManager, CameraManagerDeleter> manager;
    ACameraDevice* device { nullptr };
    ACameraCaptureSession* session { nullptr };
    ACaptureSessionOutputContainer* outputs { nullptr };
    ACaptureSessionOutput* output { nullptr };
    ACameraOutputTarget* target { nullptr };
    ACaptureRequest* request { nullptr };
    AImageReader* reader { nullptr };

    GstVideoInfo videoInfo;
    VideoFrame::Rotation rotation { VideoFrame::Rotation::None };
    MonotonicTime lastRotationRead { -MonotonicTime::infinity() };

    Lock lock;
    Condition condition;
    bool hasImage WTF_GUARDED_BY_LOCK(lock) { false };
    bool isLost WTF_GUARDED_BY_LOCK(lock) { false };
    bool isFlushing WTF_GUARDED_BY_LOCK(lock) { false };
};

struct _WebKitAndroidCameraSource {
    GstPushSrc parent;
    WebKitAndroidCameraSourcePrivate* priv;
};

struct _WebKitAndroidCameraSourceClass {
    GstPushSrcClass parentClass;
};

GType webkit_android_camera_source_get_type();

#define WEBKIT_ANDROID_CAMERA_SOURCE(object) (G_TYPE_CHECK_INSTANCE_CAST((object), webkit_android_camera_source_get_type(), WebKitAndroidCameraSource))

static GstStaticPadTemplate sourceTemplate = GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS(GST_VIDEO_CAPS_MAKE("I420")));

WEBKIT_DEFINE_TYPE_WITH_CODE(WebKitAndroidCameraSource, webkit_android_camera_source, GST_TYPE_PUSH_SRC,
    GST_DEBUG_CATEGORY_INIT(webkitAndroidCameraSourceDebug, "webkitandroidcamerasrc", 0, "WebKit Android camera source"))

// The rotation of the display from its natural orientation, in degrees counterclockwise as Android counts it. The
// process has no way to ask Android but Java, so the embedder answers.
static int displayRotation()
{
    using GetDisplayRotation = int (*)();
    static auto getDisplayRotation = reinterpret_cast<GetDisplayRotation>(dlsym(RTLD_DEFAULT, "wpe_android_runtime_get_display_rotation"));
    return getDisplayRotation ? getDisplayRotation() * 90 : 0;
}

static void updateRotation(WebKitAndroidCameraSourcePrivate& priv)
{
    auto now = MonotonicTime::now();
    if (now - priv.lastRotationRead < rotationInterval)
        return;
    priv.lastRotationRead = now;
    // From the documentation of SENSOR_ORIENTATION: the clockwise turn that makes the picture upright.
    auto degrees = (priv.sensorOrientation + (priv.isFrontFacing ? displayRotation() : 360 - displayRotation())) % 360;
    priv.rotation = static_cast<VideoFrame::Rotation>(degrees);
}

static void closeCamera(WebKitAndroidCameraSourcePrivate& priv)
{
    if (priv.session) {
        ACameraCaptureSession_stopRepeating(priv.session);
        ACameraCaptureSession_close(std::exchange(priv.session, nullptr));
    }
    if (priv.device)
        ACameraDevice_close(std::exchange(priv.device, nullptr));
    if (priv.request)
        ACaptureRequest_free(std::exchange(priv.request, nullptr));
    if (priv.target)
        ACameraOutputTarget_free(std::exchange(priv.target, nullptr));
    if (priv.outputs)
        ACaptureSessionOutputContainer_free(std::exchange(priv.outputs, nullptr));
    if (priv.output)
        ACaptureSessionOutput_free(std::exchange(priv.output, nullptr));
    // No callback runs for the reader once this returns.
    if (priv.reader)
        AImageReader_delete(std::exchange(priv.reader, nullptr));
    Locker locker { priv.lock };
    priv.hasImage = false;
    priv.isLost = false;
}

static void cameraLost(void* context, ACameraDevice*)
{
    auto& priv = *static_cast<WebKitAndroidCameraSourcePrivate*>(context);
    Locker locker { priv.lock };
    priv.isLost = true;
    priv.condition.notifyAll();
}

static void cameraFailed(void* context, ACameraDevice* device, int)
{
    cameraLost(context, device);
}

static void imageAvailable(void* context, AImageReader*)
{
    auto& priv = *static_cast<WebKitAndroidCameraSourcePrivate*>(context);
    Locker locker { priv.lock };
    priv.hasImage = true;
    priv.condition.notifyAll();
}

// The range that reaches the wanted rate, and goes lowest when it is dark, but not below what a call needs.
static void setFrameRateRange(WebKitAndroidCameraSourcePrivate& priv)
{
    if (priv.videoInfo.fps_n <= 0 || priv.videoInfo.fps_d <= 0)
        return;
    ACameraMetadata* characteristics = nullptr;
    if (ACameraManager_getCameraCharacteristics(priv.manager.get(), priv.cameraID.get(), &characteristics) != ACAMERA_OK)
        return;
    std::unique_ptr<ACameraMetadata, CameraMetadataDeleter> metadata(characteristics);
    ACameraMetadata_const_entry entry;
    if (ACameraMetadata_getConstEntry(metadata.get(), ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, &entry) != ACAMERA_OK)
        return;

    constexpr int lowest = 10;
    int wanted = (priv.videoInfo.fps_n + priv.videoInfo.fps_d - 1) / priv.videoInfo.fps_d;
    std::array<int32_t, 2> best { 0, 0 };
    auto isBetter = [&](int minimum, int maximum) {
        if (!best[1])
            return true;
        int distance = std::abs(maximum - wanted);
        int bestDistance = std::abs(best[1] - wanted);
        if (distance != bestDistance)
            return distance < bestDistance;
        if ((minimum >= lowest) != (best[0] >= lowest))
            return minimum >= lowest;
        return minimum < best[0];
    };
    auto ranges = unsafeMakeSpan(entry.data.i32, entry.count);
    for (size_t i = 0; i + 1 < ranges.size(); i += 2) {
        if (isBetter(ranges[i], ranges[i + 1]))
            best = { ranges[i], ranges[i + 1] };
    }
    if (best[1])
        ACaptureRequest_setEntry_i32(priv.request, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, best.size(), best.data());
}

static bool openCamera(WebKitAndroidCameraSource* source)
{
    auto& priv = *source->priv;
    closeCamera(priv);

    if (AImageReader_new(GST_VIDEO_INFO_WIDTH(&priv.videoInfo), GST_VIDEO_INFO_HEIGHT(&priv.videoInfo), AIMAGE_FORMAT_YUV_420_888, 4, &priv.reader) != AMEDIA_OK)
        return false;
    AImageReader_ImageListener imageListener { &priv, imageAvailable };
    AImageReader_setImageListener(priv.reader, &imageListener);
    ANativeWindow* window = nullptr;
    if (AImageReader_getWindow(priv.reader, &window) != AMEDIA_OK)
        return false;

    ACameraDevice_StateCallbacks deviceCallbacks { &priv, cameraLost, cameraFailed };
    auto status = ACameraManager_openCamera(priv.manager.get(), priv.cameraID.get(), &deviceCallbacks, &priv.device);
    if (status != ACAMERA_OK) {
        GST_WARNING_OBJECT(source, "Camera %s did not open: %d", priv.cameraID.get(), status);
        return false;
    }

    static const ACameraCaptureSession_stateCallbacks sessionCallbacks { nullptr, [](void*, ACameraCaptureSession*) { }, [](void*, ACameraCaptureSession*) { }, [](void*, ACameraCaptureSession*) { } };
    status = ACaptureSessionOutputContainer_create(&priv.outputs);
    if (status == ACAMERA_OK)
        status = ACaptureSessionOutput_create(window, &priv.output);
    if (status == ACAMERA_OK)
        status = ACaptureSessionOutputContainer_add(priv.outputs, priv.output);
    if (status == ACAMERA_OK)
        status = ACameraDevice_createCaptureSession(priv.device, priv.outputs, &sessionCallbacks, &priv.session);
    if (status == ACAMERA_OK)
        status = ACameraDevice_createCaptureRequest(priv.device, TEMPLATE_RECORD, &priv.request);
    if (status == ACAMERA_OK)
        status = ACameraOutputTarget_create(window, &priv.target);
    if (status == ACAMERA_OK)
        status = ACaptureRequest_addTarget(priv.request, priv.target);
    if (status == ACAMERA_OK) {
        setFrameRateRange(priv);
        status = ACameraCaptureSession_setRepeatingRequest(priv.session, nullptr, 1, &priv.request, nullptr);
    }
    if (status != ACAMERA_OK) {
        GST_WARNING_OBJECT(source, "Camera %s did not start: %d", priv.cameraID.get(), status);
        return false;
    }
    GST_INFO_OBJECT(source, "Camera %s started at %dx%d", priv.cameraID.get(), GST_VIDEO_INFO_WIDTH(&priv.videoInfo), GST_VIDEO_INFO_HEIGHT(&priv.videoInfo));
    return true;
}

static GRefPtr<GstBuffer> bufferFromImage(WebKitAndroidCameraSourcePrivate& priv, const AImage* image)
{
    std::array<uint8_t*, 3> planes;
    std::array<int32_t, 3> strides;
    int32_t chromaPixelStride;
    int32_t width, height;
    if (AImage_getWidth(image, &width) != AMEDIA_OK || AImage_getHeight(image, &height) != AMEDIA_OK
        || width != GST_VIDEO_INFO_WIDTH(&priv.videoInfo) || height != GST_VIDEO_INFO_HEIGHT(&priv.videoInfo)
        || AImage_getPlanePixelStride(image, 1, &chromaPixelStride) != AMEDIA_OK)
        return nullptr;
    for (int i = 0; i < 3; ++i) {
        int length;
        if (AImage_getPlaneData(image, i, &planes[i], &length) != AMEDIA_OK || AImage_getPlaneRowStride(image, i, &strides[i]) != AMEDIA_OK)
            return nullptr;
    }

    GRefPtr buffer = adoptGRef(gst_buffer_new_allocate(nullptr, GST_VIDEO_INFO_SIZE(&priv.videoInfo), nullptr));
    if (!buffer)
        return nullptr;
    {
        GstVideoFrame frame;
        if (!gst_video_frame_map(&frame, &priv.videoInfo, buffer.get(), GST_MAP_WRITE))
            return nullptr;
        auto plane = [&](unsigned index) {
            return static_cast<uint8_t*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, index));
        };
        int error = libyuv::Android420ToI420(planes[0], strides[0], planes[1], strides[1], planes[2], strides[2], chromaPixelStride,
            plane(0), GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0), plane(1), GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 1),
            plane(2), GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 2), width, height);
        gst_video_frame_unmap(&frame);
        if (error)
            return nullptr;
    }
    updateRotation(priv);
    webkitGstBufferAddVideoFrameMetadata(buffer.get(), std::nullopt, priv.rotation, false, VideoFrameContentHint::None);
    return buffer;
}

static GstFlowReturn webkitAndroidCameraSourceCreate(GstPushSrc* pushSource, GstBuffer** result)
{
    auto* source = WEBKIT_ANDROID_CAMERA_SOURCE(pushSource);
    auto& priv = *source->priv;

    while (true) {
        bool isOpen = priv.session && priv.request;
        {
            Locker locker { priv.lock };
            if (isOpen)
                priv.condition.waitFor(priv.lock, reopenInterval, [&] {
                    assertIsHeld(priv.lock);
                    return priv.hasImage || priv.isLost || priv.isFlushing;
                });
            if (priv.isFlushing)
                return GST_FLOW_FLUSHING;
            if (priv.isLost)
                isOpen = false;
            if (isOpen && !std::exchange(priv.hasImage, false))
                continue;
        }

        if (!isOpen) {
            if (openCamera(source))
                continue;
            closeCamera(priv);
            Locker locker { priv.lock };
            priv.condition.waitFor(priv.lock, reopenInterval, [&] {
                assertIsHeld(priv.lock);
                return priv.isFlushing;
            });
            if (priv.isFlushing)
                return GST_FLOW_FLUSHING;
            continue;
        }

        AImage* image = nullptr;
        if (AImageReader_acquireLatestImage(priv.reader, &image) != AMEDIA_OK || !image)
            continue;
        auto buffer = bufferFromImage(priv, image);
        AImage_delete(image);
        if (!buffer)
            continue;
        *result = buffer.leakRef();
        return GST_FLOW_OK;
    }
}

static gboolean webkitAndroidCameraSourceSetCaps(GstBaseSrc* baseSource, GstCaps* caps)
{
    auto* source = WEBKIT_ANDROID_CAMERA_SOURCE(baseSource);
    auto& priv = *source->priv;
    GstVideoInfo info;
    if (!gst_video_info_from_caps(&info, caps))
        return FALSE;
    GST_INFO_OBJECT(source, "Caps %" GST_PTR_FORMAT, caps);
    // The streaming thread opens the camera with them.
    closeCamera(priv);
    priv.videoInfo = info;
    return TRUE;
}

static GstCaps* webkitAndroidCameraSourceGetCaps(GstBaseSrc* baseSource, GstCaps* filter)
{
    auto* source = WEBKIT_ANDROID_CAMERA_SOURCE(baseSource);
    auto caps = webkitAndroidCameraCaps(source->priv->manager.get(), source->priv->cameraID.get());
    if (!caps)
        caps = adoptGRef(gst_static_pad_template_get_caps(&sourceTemplate));
    return filter ? gst_caps_intersect_full(filter, caps.get(), GST_CAPS_INTERSECT_FIRST) : caps.leakRef();
}

static GstCaps* webkitAndroidCameraSourceFixate(GstBaseSrc* baseSource, GstCaps* caps)
{
    caps = gst_caps_make_writable(caps);
    auto* structure = gst_caps_get_structure(caps, 0);
    gst_structure_fixate_field_nearest_fraction(structure, "framerate", 30, 1);
    return GST_BASE_SRC_CLASS(webkit_android_camera_source_parent_class)->fixate(baseSource, caps);
}

static gboolean webkitAndroidCameraSourceStop(GstBaseSrc* baseSource)
{
    closeCamera(*WEBKIT_ANDROID_CAMERA_SOURCE(baseSource)->priv);
    return TRUE;
}

static gboolean webkitAndroidCameraSourceUnlock(GstBaseSrc* baseSource)
{
    auto& priv = *WEBKIT_ANDROID_CAMERA_SOURCE(baseSource)->priv;
    Locker locker { priv.lock };
    priv.isFlushing = true;
    priv.condition.notifyAll();
    return TRUE;
}

static gboolean webkitAndroidCameraSourceUnlockStop(GstBaseSrc* baseSource)
{
    auto& priv = *WEBKIT_ANDROID_CAMERA_SOURCE(baseSource)->priv;
    Locker locker { priv.lock };
    priv.isFlushing = false;
    return TRUE;
}

static void webkitAndroidCameraSourceConstructed(GObject* object)
{
    G_OBJECT_CLASS(webkit_android_camera_source_parent_class)->constructed(object);
    auto* baseSource = GST_BASE_SRC(object);
    gst_base_src_set_live(baseSource, TRUE);
    gst_base_src_set_format(baseSource, GST_FORMAT_TIME);
    gst_base_src_set_do_timestamp(baseSource, TRUE);
}

static void webkit_android_camera_source_class_init(WebKitAndroidCameraSourceClass* klass)
{
    G_OBJECT_CLASS(klass)->constructed = webkitAndroidCameraSourceConstructed;

    auto* elementClass = GST_ELEMENT_CLASS(klass);
    gst_element_class_set_static_metadata(elementClass, "WebKit Android camera source", "Source/Video",
        "Frames of a camera from the NDK", "AfterColour Studios");
    gst_element_class_add_static_pad_template(elementClass, &sourceTemplate);

    auto* baseClass = GST_BASE_SRC_CLASS(klass);
    baseClass->get_caps = GST_DEBUG_FUNCPTR(webkitAndroidCameraSourceGetCaps);
    baseClass->set_caps = GST_DEBUG_FUNCPTR(webkitAndroidCameraSourceSetCaps);
    baseClass->fixate = GST_DEBUG_FUNCPTR(webkitAndroidCameraSourceFixate);
    baseClass->stop = GST_DEBUG_FUNCPTR(webkitAndroidCameraSourceStop);
    baseClass->unlock = GST_DEBUG_FUNCPTR(webkitAndroidCameraSourceUnlock);
    baseClass->unlock_stop = GST_DEBUG_FUNCPTR(webkitAndroidCameraSourceUnlockStop);

    GST_PUSH_SRC_CLASS(klass)->create = GST_DEBUG_FUNCPTR(webkitAndroidCameraSourceCreate);
}

GRefPtr<GstCaps> webkitAndroidCameraCaps(ACameraManager* manager, const char* cameraID)
{
    ACameraMetadata* characteristics = nullptr;
    if (ACameraManager_getCameraCharacteristics(manager, cameraID, &characteristics) != ACAMERA_OK)
        return nullptr;
    std::unique_ptr<ACameraMetadata, CameraMetadataDeleter> metadata(characteristics);
    ACameraMetadata_const_entry entry;
    if (ACameraMetadata_getConstEntry(metadata.get(), ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &entry) != ACAMERA_OK)
        return nullptr;

    // More than a page can make use of, and each frame is copied.
    constexpr int maximumArea = 1920 * 1440;
    Vector<IntSize> sizes;
    auto configurations = unsafeMakeSpan(entry.data.i32, entry.count);
    for (size_t i = 0; i + 3 < configurations.size(); i += 4) {
        IntSize size { configurations[i + 1], configurations[i + 2] };
        if (configurations[i] != AIMAGE_FORMAT_YUV_420_888 || configurations[i + 3] != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT)
            continue;
        if (size.width() < 160 || size.height() < 120 || size.width() % 2 || size.height() % 2 || size.width() * size.height() > maximumArea)
            continue;
        sizes.append(size);
    }
    // The capturer takes the first that is large enough.
    std::ranges::sort(sizes, [](auto& a, auto& b) { return a.width() * a.height() < b.width() * b.height(); });

    GRefPtr caps = adoptGRef(gst_caps_new_empty());
    for (auto& size : sizes) {
        gst_caps_append_structure(caps.get(), gst_structure_new("video/x-raw", "format", G_TYPE_STRING, "I420",
            "width", G_TYPE_INT, size.width(), "height", G_TYPE_INT, size.height(),
            "framerate", GST_TYPE_FRACTION_RANGE, 1, 1, 30, 1, nullptr));
    }
    return gst_caps_is_empty(caps.get()) ? nullptr : caps;
}

GstElement* webkitAndroidCameraSourceNew(const char* name, const char* cameraID)
{
    // GStreamerCapturer looks at the factory of its source.
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        gst_element_register(nullptr, "webkitandroidcamerasrc", GST_RANK_NONE, webkit_android_camera_source_get_type());
    });
    auto* source = WEBKIT_ANDROID_CAMERA_SOURCE(gst_element_factory_make("webkitandroidcamerasrc", name));
    auto& priv = *source->priv;
    priv.cameraID = GUniquePtr<char>(g_strdup(cameraID));
    priv.manager.reset(ACameraManager_create());

    ACameraMetadata* characteristics = nullptr;
    if (ACameraManager_getCameraCharacteristics(priv.manager.get(), cameraID, &characteristics) == ACAMERA_OK) {
        std::unique_ptr<ACameraMetadata, CameraMetadataDeleter> metadata(characteristics);
        ACameraMetadata_const_entry entry;
        if (ACameraMetadata_getConstEntry(metadata.get(), ACAMERA_SENSOR_ORIENTATION, &entry) == ACAMERA_OK && entry.count)
            priv.sensorOrientation = *entry.data.i32;
        if (ACameraMetadata_getConstEntry(metadata.get(), ACAMERA_LENS_FACING, &entry) == ACAMERA_OK && entry.count)
            priv.isFrontFacing = *entry.data.u8 == ACAMERA_LENS_FACING_FRONT;
    }
    return GST_ELEMENT_CAST(source);
}

#undef GST_CAT_DEFAULT

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && USE(LIBWEBRTC) && OS(ANDROID)
