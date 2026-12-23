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

#pragma once

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && USE(LIBWEBRTC) && OS(ANDROID)

#include "GRefPtrGStreamer.h"
#include <camera/NdkCameraManager.h>
#include <gst/gst.h>

// A live source of the frames of one camera, from the Camera2 API of the NDK, as I420. The frames keep the
// orientation of the sensor: how to turn them for the current rotation of the display is in their
// video frame metadata.
GstElement* webkitAndroidCameraSourceNew(const char* name, const char* cameraID);

// The sizes a camera has, from the smallest, or null if it has none that fits.
GRefPtr<GstCaps> webkitAndroidCameraCaps(ACameraManager*, const char* cameraID);

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && USE(LIBWEBRTC) && OS(ANDROID)
