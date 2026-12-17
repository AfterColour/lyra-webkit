/*
 * Copyright (C) 2026 AfterColour Studios.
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES ARE DISCLAIMED.
 */

#pragma once

#if USE(GSTREAMER) && OS(WINDOWS)

#include <wtf/Function.h>

namespace WebCore {

// The first player of a process needs plugins that take a second or more to load (d3d11 makes a
// device for every GPU), and making its elements waits for them. Returns false when the plugins are
// loaded; otherwise loads them on a background thread and runs the function on the main thread then.
enum class GStreamerPluginsFor : bool { Audio, Video };
bool callWhenGStreamerPluginsAreLoaded(GStreamerPluginsFor, Function<void()>&&);

} // namespace WebCore

#endif // USE(GSTREAMER) && OS(WINDOWS)
