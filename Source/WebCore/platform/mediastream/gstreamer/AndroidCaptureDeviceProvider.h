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

#include <gst/gst.h>

// The cameras of the device, and its microphone as Android picks it, for the GstDeviceMonitor: the plugins of
// GStreamer have sources for Android, but do not list what they can capture. A camera has a "facing" property with
// the name of its VideoFacingMode.
GType webkit_android_device_provider_get_type();

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && USE(LIBWEBRTC) && OS(ANDROID)
