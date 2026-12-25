/*
 * Copyright (C) 2024 Igalia S.L.
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free
 *  Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 *  Boston, MA 02110-1301 USA
 */

#pragma once

#include <wtf/Vector.h>

namespace WebCore {

class GLContextWrapper {
public:
    GLContextWrapper();
    ~GLContextWrapper();

    enum class Type : uint8_t { Native, Angle };
    virtual Type type() const = 0;
    virtual bool makeCurrentImpl() = 0;
    virtual bool unmakeCurrentImpl() = 0;
    virtual unsigned glVersion() const = 0;

    bool isCurrent() const;
    void didMakeContextCurrent();
    void didUnmakeContextCurrent();

    static GLContextWrapper* currentContext();

    // Never used again for another context, unlike its address.
    uint64_t identifier() const { return m_identifier; }

    // Framebuffer objects are not shared between contexts, not even in a share group: each context counts
    // their names on its own. One that is no longer needed while another context is current waits here
    // until its own context is current. Nothing to do when that context is gone.
    static void deleteFramebufferLater(uint64_t contextIdentifier, unsigned framebuffer);
    Vector<unsigned> takeFramebuffersToDelete();

private:
    const uint64_t m_identifier;
};

} // namespace WebCore
