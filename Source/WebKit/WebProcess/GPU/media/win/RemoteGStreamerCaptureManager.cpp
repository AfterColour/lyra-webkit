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
#include "RemoteGStreamerCaptureManager.h"

#if ENABLE(GPU_PROCESS) && ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)

#include "RemoteGStreamerCaptureManagerMessages.h"
#include "RemoteGStreamerCaptureManagerProxyMessages.h"
#include "WebProcess.h"
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/WorkQueue.h>

namespace WebKit {

using namespace WebCore;

static WorkQueue& queueSingleton()
{
    static NeverDestroyed<Ref<WorkQueue>> queue = WorkQueue::create("org.webkit.RemoteGStreamerCapture"_s, WorkQueue::QOS::UserInteractive);
    return queue.get();
}

void RemoteGStreamerCaptureManager::install()
{
    static NeverDestroyed<Ref<RemoteGStreamerCaptureManager>> manager = adoptRef(*new RemoteGStreamerCaptureManager);
    GStreamerRemoteCaptureProvider::setSingleton(manager.get().get());
}

Ref<IPC::Connection> RemoteGStreamerCaptureManager::ensureConnection()
{
    assertIsMainRunLoop();
    Ref gpuProcessConnection = WebProcess::singleton().ensureGPUProcessConnection();
    Ref connection = gpuProcessConnection->connection();
    {
        Locker locker { m_lock };
        if (m_connection == connection.ptr())
            return connection;
        m_connection = connection.ptr();
    }
    connection->addWorkQueueMessageReceiver(Messages::RemoteGStreamerCaptureManager::messageReceiverName(), queueSingleton(), *this);
    gpuProcessConnection->addClient(*this);
    return connection;
}

Vector<GStreamerRemoteCaptureDevice> RemoteGStreamerCaptureManager::captureDevices(bool video)
{
    Vector<GStreamerRemoteCaptureDevice> devices;
    callOnMainRunLoopAndWait([&] {
        auto sendResult = ensureConnection()->sendSync(Messages::RemoteGStreamerCaptureManagerProxy::GetCaptureDevices(video), 0);
        if (sendResult.succeeded())
            std::tie(devices) = sendResult.takeReply();
    });
    return devices;
}

uint64_t RemoteGStreamerCaptureManager::startCapture(const GStreamerRemoteCaptureTarget& target, GstElement* appsrc)
{
    Ref session = adoptRef(*new Session);
    session->appsrc = appsrc;
    uint64_t identifier;
    {
        Locker locker { m_lock };
        identifier = ++m_lastIdentifier;
        m_sessions.add(identifier, WTF::move(session));
    }
    ensureOnMainRunLoop([this, protectedThis = Ref { *this }, identifier, target = crossThreadCopy(target)] {
        ensureConnection()->send(Messages::RemoteGStreamerCaptureManagerProxy::StartCapture(identifier, target), 0);
    });
    return identifier;
}

void RemoteGStreamerCaptureManager::stopCapture(uint64_t identifier)
{
    {
        Locker locker { m_lock };
        m_sessions.remove(identifier);
    }
    ensureOnMainRunLoop([protectedThis = Ref { *this }, identifier] {
        RefPtr<IPC::Connection> connection;
        {
            Locker locker { protectedThis->m_lock };
            connection = protectedThis->m_connection;
        }
        if (connection)
            connection->send(Messages::RemoteGStreamerCaptureManagerProxy::StopCapture(identifier), 0);
    });
}

void RemoteGStreamerCaptureManager::gpuProcessConnectionDidClose(GPUProcessConnection& gpuProcessConnection)
{
    Ref connection = gpuProcessConnection.connection();
    HashMap<uint64_t, Ref<Session>> sessions;
    {
        Locker locker { m_lock };
        if (m_connection != connection.ptr())
            return;
        m_connection = nullptr;
        sessions = std::exchange(m_sessions, { });
    }
    connection->removeWorkQueueMessageReceiver(Messages::RemoteGStreamerCaptureManager::messageReceiverName());
    for (auto& session : sessions.values())
        GStreamerRemoteCaptureProvider::endOfStream(session->appsrc.get());
}

RefPtr<RemoteGStreamerCaptureManager::Session> RemoteGStreamerCaptureManager::session(uint64_t identifier)
{
    Locker locker { m_lock };
    return m_sessions.get(identifier);
}

void RemoteGStreamerCaptureManager::captureFrame(uint64_t identifier, uint32_t slot, std::optional<SharedMemory::Handle>&& handle, uint64_t size, const String& caps, uint64_t presentationTime, uint64_t duration)
{
    // Capture was stopped meanwhile.
    RefPtr session = this->session(identifier);
    if (!session)
        return;
    if (slot >= session->slots.size())
        session->slots.grow(slot + 1);
    auto& memory = session->slots[slot];
    if (handle)
        memory = SharedMemory::map(WTF::move(*handle), SharedMemory::Protection::ReadOnly);
    if (memory && size <= memory->size())
        GStreamerRemoteCaptureProvider::pushFrame(session->appsrc.get(), memory->span().first(size), caps, presentationTime, duration);

    RefPtr<IPC::Connection> connection;
    {
        Locker locker { m_lock };
        connection = m_connection;
    }
    if (connection)
        connection->send(Messages::RemoteGStreamerCaptureManagerProxy::ReleaseFrame(identifier, slot), 0);
}

void RemoteGStreamerCaptureManager::captureEnded(uint64_t identifier)
{
    if (RefPtr session = this->session(identifier))
        GStreamerRemoteCaptureProvider::endOfStream(session->appsrc.get());
}

} // namespace WebKit

#endif // ENABLE(GPU_PROCESS) && ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)
