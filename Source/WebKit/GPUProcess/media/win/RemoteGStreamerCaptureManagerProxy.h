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

#pragma once

#if ENABLE(GPU_PROCESS) && ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)

#include "WorkQueueMessageReceiver.h"
#include <WebCore/GStreamerRemoteCapture.h>
#include <atomic>
#include <wtf/HashMap.h>
#include <wtf/Lock.h>

namespace IPC {
class Connection;
}

namespace WebKit {

// Captures for a web process, which its sandbox keeps from the devices and the screen.
class RemoteGStreamerCaptureManagerProxy final : public IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any> {
public:
    static Ref<RemoteGStreamerCaptureManagerProxy> create(Ref<IPC::Connection>&&);
    ~RemoteGStreamerCaptureManagerProxy();

    void ref() const final { IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any>::ref(); }
    void deref() const final { IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any>::deref(); }

    void close();
    void setAllowedCapture(bool audio, bool video, bool display);
    bool isCapturing() const { return m_sessionCount; }

private:
    class Session;

    explicit RemoteGStreamerCaptureManagerProxy(Ref<IPC::Connection>&&);

    // IPC::MessageReceiver overrides.
    void didReceiveMessage(IPC::Connection&, IPC::Decoder&) final;
    void didReceiveSyncMessage(IPC::Connection&, IPC::Decoder&, UniqueRef<IPC::Encoder>&) final;

    // Messages.
    void getCaptureDevices(bool video, CompletionHandler<void(Vector<WebCore::GStreamerRemoteCaptureDevice>&&)>&&);
    void startCapture(uint64_t identifier, WebCore::GStreamerRemoteCaptureTarget&&);
    void stopCapture(uint64_t identifier);
    void releaseFrame(uint64_t identifier, uint32_t slot);

    bool isAllowed(WebCore::CaptureDevice::DeviceType) const;

    const Ref<IPC::Connection> m_connection;
    std::atomic<bool> m_allowsAudioCapture { false };
    std::atomic<bool> m_allowsVideoCapture { false };
    std::atomic<bool> m_allowsDisplayCapture { false };
    std::atomic<size_t> m_sessionCount { 0 };
    bool m_isClosed { false };
    HashMap<uint64_t, Ref<Session>> m_sessions; // Only used on the queue.
    bool m_isQueueClosed { false }; // Ditto.
};

} // namespace WebKit

#endif // ENABLE(GPU_PROCESS) && ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)
