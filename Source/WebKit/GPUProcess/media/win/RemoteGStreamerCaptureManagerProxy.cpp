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
#include "RemoteGStreamerCaptureManagerProxy.h"

#if ENABLE(GPU_PROCESS) && ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)

#include "Connection.h"
#include "RemoteGStreamerCaptureManagerMessages.h"
#include "RemoteGStreamerCaptureManagerProxyMessages.h"
#include <WebCore/SharedMemory.h>
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/WorkQueue.h>

namespace WebKit {

using namespace WebCore;

static constexpr size_t maximumSessionCount = 32;
static constexpr size_t maximumFrameSize = 256 * MB;

static WorkQueue& queueSingleton()
{
    static NeverDestroyed<Ref<WorkQueue>> queue = WorkQueue::create("org.webkit.RemoteGStreamerCapture"_s, WorkQueue::QOS::UserInitiated);
    return queue.get();
}

// Keeps a pool of shared memory, of which a slot belongs to the web process from the time its
// frame is sent until the web process releases it.
class RemoteGStreamerCaptureManagerProxy::Session : public ThreadSafeRefCounted<Session> {
public:
    static Ref<Session> create(IPC::Connection& connection, uint64_t identifier, CaptureDevice::DeviceType type)
    {
        return adoptRef(*new Session(connection, identifier, type));
    }

    bool start(const GStreamerRemoteCaptureTarget& target)
    {
        m_capture = GStreamerCaptureSession::create(target, [protectedThis = Ref { *this }](size_t size, const String& caps, uint64_t presentationTime, uint64_t duration, const Function<bool(std::span<uint8_t>)>& write) {
            protectedThis->sendFrame(size, caps, presentationTime, duration, write);
        }, [protectedThis = Ref { *this }] {
            protectedThis->m_connection->send(Messages::RemoteGStreamerCaptureManager::CaptureEnded(protectedThis->m_identifier), 0);
        });
        return !!m_capture;
    }

    void stop()
    {
        // The capture holds this object through its callbacks.
        if (RefPtr capture = std::exchange(m_capture, nullptr))
            capture->stop();
    }

    void releaseFrame(uint32_t slot)
    {
        Locker locker { m_lock };
        if (slot < m_slots.size())
            m_slots[slot].isInUse = false;
    }

private:
    struct Slot {
        RefPtr<SharedMemory> memory;
        bool isInUse { false };
    };

    Session(IPC::Connection& connection, uint64_t identifier, CaptureDevice::DeviceType type)
        : m_connection(connection)
        , m_identifier(identifier)
        , m_slots(type == CaptureDevice::DeviceType::Microphone || type == CaptureDevice::DeviceType::SystemAudio ? 32 : 4)
    {
    }

    void sendFrame(size_t size, const String& caps, uint64_t presentationTime, uint64_t duration, const Function<bool(std::span<uint8_t>)>& write)
    {
        if (!size || size > maximumFrameSize)
            return;

        std::optional<SharedMemory::Handle> handle;
        uint32_t slot = 0;
        {
            Locker locker { m_lock };
            auto index = m_slots.findIf([](auto& slot) { return !slot.isInUse; });
            // The web process does not keep up, so it loses this frame.
            if (index == notFound)
                return;
            slot = index;
            auto& memory = m_slots[slot].memory;
            if (!memory || memory->size() < size) {
                memory = SharedMemory::allocate(size);
                if (!memory)
                    return;
                handle = memory->createHandle(SharedMemory::Protection::ReadOnly);
                if (!handle) {
                    memory = nullptr;
                    return;
                }
            }
            if (!write(memory->mutableSpan().first(size))) {
                // The web process does not know this memory yet.
                if (handle)
                    memory = nullptr;
                return;
            }
            m_slots[slot].isInUse = true;
        }
        m_connection->send(Messages::RemoteGStreamerCaptureManager::CaptureFrame(m_identifier, slot, WTF::move(handle), size, caps, presentationTime, duration), 0);
    }

    const Ref<IPC::Connection> m_connection;
    const uint64_t m_identifier;
    RefPtr<GStreamerCaptureSession> m_capture;
    Lock m_lock;
    Vector<Slot> m_slots WTF_GUARDED_BY_LOCK(m_lock);
};

Ref<RemoteGStreamerCaptureManagerProxy> RemoteGStreamerCaptureManagerProxy::create(Ref<IPC::Connection>&& connection)
{
    Ref proxy = adoptRef(*new RemoteGStreamerCaptureManagerProxy(WTF::move(connection)));
    proxy->m_connection->addWorkQueueMessageReceiver(Messages::RemoteGStreamerCaptureManagerProxy::messageReceiverName(), queueSingleton(), proxy);
    return proxy;
}

RemoteGStreamerCaptureManagerProxy::RemoteGStreamerCaptureManagerProxy(Ref<IPC::Connection>&& connection)
    : m_connection(WTF::move(connection))
{
}

RemoteGStreamerCaptureManagerProxy::~RemoteGStreamerCaptureManagerProxy()
{
    ASSERT(m_isClosed);
}

void RemoteGStreamerCaptureManagerProxy::close()
{
    assertIsMainThread();
    if (std::exchange(m_isClosed, true))
        return;
    m_connection->removeWorkQueueMessageReceiver(Messages::RemoteGStreamerCaptureManagerProxy::messageReceiverName());
    queueSingleton().dispatch([protectedThis = Ref { *this }] {
        protectedThis->m_isQueueClosed = true;
        for (auto& session : std::exchange(protectedThis->m_sessions, { }).values())
            session->stop();
        protectedThis->m_sessionCount = 0;
    });
}

void RemoteGStreamerCaptureManagerProxy::setAllowedCapture(bool audio, bool video, bool display)
{
    m_allowsAudioCapture = audio;
    m_allowsVideoCapture = video;
    m_allowsDisplayCapture = display;
}

bool RemoteGStreamerCaptureManagerProxy::isAllowed(CaptureDevice::DeviceType type) const
{
    switch (type) {
    case CaptureDevice::DeviceType::Microphone:
        return m_allowsAudioCapture;
    case CaptureDevice::DeviceType::Camera:
        return m_allowsVideoCapture;
    case CaptureDevice::DeviceType::Screen:
    case CaptureDevice::DeviceType::Window:
    case CaptureDevice::DeviceType::SystemAudio:
        return m_allowsDisplayCapture;
    default:
        return false;
    }
}

void RemoteGStreamerCaptureManagerProxy::getCaptureDevices(bool video, CompletionHandler<void(Vector<GStreamerRemoteCaptureDevice>&&)>&& completionHandler)
{
    completionHandler(GStreamerCaptureSession::captureDevices(video));
}

void RemoteGStreamerCaptureManagerProxy::startCapture(uint64_t identifier, GStreamerRemoteCaptureTarget&& target)
{
    if (m_isQueueClosed)
        return;
    if (isAllowed(target.type) && decltype(m_sessions)::isValidKey(identifier) && m_sessions.size() < maximumSessionCount && !m_sessions.contains(identifier)) {
        Ref session = Session::create(m_connection, identifier, target.type);
        if (session->start(target)) {
            m_sessions.add(identifier, WTF::move(session));
            m_sessionCount = m_sessions.size();
            return;
        }
    }
    m_connection->send(Messages::RemoteGStreamerCaptureManager::CaptureEnded(identifier), 0);
}

void RemoteGStreamerCaptureManagerProxy::stopCapture(uint64_t identifier)
{
    if (!decltype(m_sessions)::isValidKey(identifier))
        return;
    if (RefPtr session = m_sessions.take(identifier))
        session->stop();
    m_sessionCount = m_sessions.size();
}

void RemoteGStreamerCaptureManagerProxy::releaseFrame(uint64_t identifier, uint32_t slot)
{
    if (!decltype(m_sessions)::isValidKey(identifier))
        return;
    if (RefPtr session = m_sessions.get(identifier))
        session->releaseFrame(slot);
}

} // namespace WebKit

#endif // ENABLE(GPU_PROCESS) && ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)
