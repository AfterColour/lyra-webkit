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
#include "AndroidCaptureDeviceProvider.h"

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && USE(LIBWEBRTC) && OS(ANDROID)

#include "AndroidCameraSource.h"
#include "GStreamerCommon.h"
#include "GUniquePtrGStreamer.h"
#include "MockRealtimeMediaSourceCenter.h"
#include <camera/NdkCameraManager.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/glib/WTFGType.h>

using namespace WebCore;

GST_DEBUG_CATEGORY_STATIC(webkitAndroidDeviceProviderDebug);
#define GST_CAT_DEFAULT webkitAndroidDeviceProviderDebug

typedef struct _WebKitAndroidDevice WebKitAndroidDevice;
typedef struct _WebKitAndroidDeviceClass WebKitAndroidDeviceClass;
typedef struct _WebKitAndroidDevicePrivate WebKitAndroidDevicePrivate;

struct _WebKitAndroidDevicePrivate {
    // Null for the microphone.
    GUniquePtr<char> cameraID;
};

struct _WebKitAndroidDevice {
    GstDevice parent;
    WebKitAndroidDevicePrivate* priv;
};

struct _WebKitAndroidDeviceClass {
    GstDeviceClass parentClass;
};

GType webkit_android_device_get_type();
WEBKIT_DEFINE_TYPE(WebKitAndroidDevice, webkit_android_device, GST_TYPE_DEVICE)

static GstElement* webkitAndroidDeviceCreateElement(GstDevice* device, const char* name)
{
    auto& cameraID = reinterpret_cast<WebKitAndroidDevice*>(device)->priv->cameraID;
    if (cameraID)
        return webkitAndroidCameraSourceNew(name, cameraID.get());

    // Android takes the echo and the noise out of what this preset records.
    auto* source = makeGStreamerElement("openslessrc"_s, String::fromUTF8(name));
    gst_util_set_object_arg(G_OBJECT(source), "preset", "voice-communication");
    return source;
}

static void webkit_android_device_class_init(WebKitAndroidDeviceClass* klass)
{
    GST_DEVICE_CLASS(klass)->create_element = GST_DEBUG_FUNCPTR(webkitAndroidDeviceCreateElement);
}

static GstDevice* createDevice(const char* cameraID, const char* displayName, const char* deviceClass, const char* facing, bool isDefault, GstCaps* caps)
{
    GUniquePtr<char> nodeName(cameraID ? g_strconcat("android-camera-", cameraID, nullptr) : g_strdup("android-microphone"));
    GUniquePtr<GstStructure> properties(gst_structure_new("webkit-android-device", "node.name", G_TYPE_STRING, nodeName.get(),
        "is-default", G_TYPE_BOOLEAN, isDefault, nullptr));
    if (facing)
        gst_structure_set(properties.get(), "facing", G_TYPE_STRING, facing, nullptr);
    auto* device = reinterpret_cast<WebKitAndroidDevice*>(gObjectNew(webkit_android_device_get_type(), "display-name", displayName,
        "device-class", deviceClass, "caps", caps, "properties", properties.get()));
    if (cameraID)
        device->priv->cameraID = GUniquePtr<char>(g_strdup(cameraID));
    return GST_DEVICE_CAST(device);
}

typedef struct _WebKitAndroidDeviceProvider WebKitAndroidDeviceProvider;
typedef struct _WebKitAndroidDeviceProviderClass WebKitAndroidDeviceProviderClass;
typedef struct _WebKitAndroidDeviceProviderPrivate WebKitAndroidDeviceProviderPrivate;

struct _WebKitAndroidDeviceProviderPrivate {
};

struct _WebKitAndroidDeviceProvider {
    GstDeviceProvider parent;
    WebKitAndroidDeviceProviderPrivate* priv;
};

struct _WebKitAndroidDeviceProviderClass {
    GstDeviceProviderClass parentClass;
};

WEBKIT_DEFINE_TYPE_WITH_CODE(WebKitAndroidDeviceProvider, webkit_android_device_provider, GST_TYPE_DEVICE_PROVIDER,
    GST_DEBUG_CATEGORY_INIT(webkitAndroidDeviceProviderDebug, "webkitandroiddeviceprovider", 0, "WebKit Android device provider"))

static GList* webkitAndroidDeviceProviderProbe(GstDeviceProvider* provider)
{
    if (MockRealtimeMediaSourceCenter::mockRealtimeMediaSourceCenterEnabled())
        return nullptr;

    GList* devices = nullptr;
    GRefPtr audioCaps = adoptGRef(gst_caps_from_string("audio/x-raw, format=S16LE, layout=interleaved, rate=48000, channels=1"));
    devices = g_list_prepend(devices, createDevice(nullptr, "Microphone", "Audio/Source", nullptr, true, audioCaps.get()));

    auto* manager = ACameraManager_create();
    ACameraIdList* cameras = nullptr;
    if (ACameraManager_getCameraIdList(manager, &cameras) != ACAMERA_OK || !cameras) {
        GST_WARNING_OBJECT(provider, "Android does not list the cameras");
        ACameraManager_delete(manager);
        return devices;
    }

    // Pages look for the words of these names, which are those of Chrome.
    bool hasFrontCamera = false;
    for (auto* cameraID : unsafeMakeSpan(cameras->cameraIds, cameras->numCameras)) {
        ACameraMetadata* metadata = nullptr;
        if (ACameraManager_getCameraCharacteristics(manager, cameraID, &metadata) != ACAMERA_OK)
            continue;
        ACameraMetadata_const_entry entry;
        const char* side = "external";
        const char* facing = nullptr;
        if (ACameraMetadata_getConstEntry(metadata, ACAMERA_LENS_FACING, &entry) == ACAMERA_OK && entry.count) {
            if (*entry.data.u8 == ACAMERA_LENS_FACING_FRONT) {
                side = "front";
                facing = "user";
            } else if (*entry.data.u8 == ACAMERA_LENS_FACING_BACK) {
                side = "back";
                facing = "environment";
            }
        }
        ACameraMetadata_free(metadata);
        auto caps = webkitAndroidCameraCaps(manager, cameraID);
        if (!caps)
            continue;
        // A page that does not say which camera it wants is most likely a call.
        bool isDefault = facing && !g_strcmp0(facing, "user") && !std::exchange(hasFrontCamera, true);
        GUniquePtr<char> name(g_strdup_printf("camera %s, facing %s", cameraID, side));
        devices = g_list_prepend(devices, createDevice(cameraID, name.get(), "Video/Source", facing, isDefault, caps.get()));
    }
    ACameraManager_deleteCameraIdList(cameras);
    ACameraManager_delete(manager);
    return g_list_reverse(devices);
}

static void webkit_android_device_provider_class_init(WebKitAndroidDeviceProviderClass* klass)
{
    auto* providerClass = GST_DEVICE_PROVIDER_CLASS(klass);
    providerClass->probe = GST_DEBUG_FUNCPTR(webkitAndroidDeviceProviderProbe);
    gst_device_provider_class_set_static_metadata(providerClass, "WebKit Android device provider", "Source/Audio/Video",
        "Lists the cameras and the microphone of Android", "AfterColour Studios");
}

#undef GST_CAT_DEFAULT

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && USE(LIBWEBRTC) && OS(ANDROID)
