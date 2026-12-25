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

#include "config.h"
#include "GLContextWrapper.h"

#include "GLContext.h"
#include "GraphicsContextGLEGL.h"
#include <atomic>
#include <wtf/HashMap.h>
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>

namespace WebCore {

static thread_local constinit GLContextWrapper* s_currentContext = nullptr;

static Lock s_framebuffersToDeleteLock;
static std::atomic<unsigned> s_framebuffersToDeleteCount;

// The contexts that exist, with the framebuffers to delete when they are current.
static HashMap<uint64_t, Vector<unsigned>>& framebuffersToDelete() WTF_REQUIRES_LOCK(s_framebuffersToDeleteLock)
{
    static NeverDestroyed<HashMap<uint64_t, Vector<unsigned>>> map;
    return map;
}

static uint64_t nextContextIdentifier()
{
    static std::atomic<uint64_t> lastIdentifier;
    return ++lastIdentifier;
}

GLContextWrapper::GLContextWrapper()
    : m_identifier(nextContextIdentifier())
{
    Locker locker { s_framebuffersToDeleteLock };
    framebuffersToDelete().add(m_identifier, Vector<unsigned> { });
}

GLContextWrapper::~GLContextWrapper()
{
    if (s_currentContext == this)
        s_currentContext = nullptr;

    Locker locker { s_framebuffersToDeleteLock };
    s_framebuffersToDeleteCount -= framebuffersToDelete().take(m_identifier).size();
}

void GLContextWrapper::deleteFramebufferLater(uint64_t contextIdentifier, unsigned framebuffer)
{
    Locker locker { s_framebuffersToDeleteLock };
    auto it = framebuffersToDelete().find(contextIdentifier);
    if (it == framebuffersToDelete().end())
        return;
    it->value.append(framebuffer);
    ++s_framebuffersToDeleteCount;
}

Vector<unsigned> GLContextWrapper::takeFramebuffersToDelete()
{
    if (!s_framebuffersToDeleteCount)
        return { };
    Locker locker { s_framebuffersToDeleteLock };
    auto it = framebuffersToDelete().find(m_identifier);
    if (it == framebuffersToDelete().end())
        return { };
    auto framebuffers = std::exchange(it->value, { });
    s_framebuffersToDeleteCount -= framebuffers.size();
    return framebuffers;
}

bool GLContextWrapper::isCurrent() const
{
    return s_currentContext == this;
}

GLContextWrapper* GLContextWrapper::currentContext()
{
    return s_currentContext;
}

void GLContextWrapper::didMakeContextCurrent()
{
    s_currentContext = this;
}

void GLContextWrapper::didUnmakeContextCurrent()
{
    s_currentContext = nullptr;
}

} // namespace WebCore
