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

#include "GPUProcessConnection.h"
#include "WorkQueueMessageReceiver.h"
#include <WebCore/GStreamerRemoteCapture.h>
#include <WebCore/SharedMemory.h>
#include <wtf/HashMap.h>
#include <wtf/Lock.h>

namespace WebKit {

// Has the GPU process capture for this process.
class RemoteGStreamerCaptureManager final : public IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any>, public GPUProcessConnection::Client, public WebCore::GStreamerRemoteCaptureProvider {
public:
    static void install();

    ThreadSafeWeakPtrControlBlock& controlBlock() const final { return IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any>::controlBlock(); }
    uint32_t weakRefCount() const final { return IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any>::weakRefCount(); }
    void ref() const final { IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any>::ref(); }
    void deref() const final { IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any>::deref(); }

private:
    struct Session : public ThreadSafeRefCounted<Session> {
        GRefPtr<GstElement> appsrc;
        Vector<RefPtr<WebCore::SharedMemory>> slots; // Only used on the queue.
    };

    // GStreamerRemoteCaptureProvider
    Vector<WebCore::GStreamerRemoteCaptureDevice> captureDevices(bool video) final;
    uint64_t startCapture(const WebCore::GStreamerRemoteCaptureTarget&, GstElement*) final;
    void stopCapture(uint64_t) final;

    // GPUProcessConnection::Client
    void gpuProcessConnectionDidClose(GPUProcessConnection&) final;

    // IPC::MessageReceiver
    void didReceiveMessage(IPC::Connection&, IPC::Decoder&) final;

    // Messages
    void captureFrame(uint64_t identifier, uint32_t slot, std::optional<WebCore::SharedMemory::Handle>&&, uint64_t size, const String& caps, uint64_t presentationTime, uint64_t duration);
    void captureEnded(uint64_t identifier);

    Ref<IPC::Connection> ensureConnection();
    RefPtr<Session> session(uint64_t);

    Lock m_lock;
    RefPtr<IPC::Connection> m_connection WTF_GUARDED_BY_LOCK(m_lock);
    HashMap<uint64_t, Ref<Session>> m_sessions WTF_GUARDED_BY_LOCK(m_lock);
    uint64_t m_lastIdentifier WTF_GUARDED_BY_LOCK(m_lock) { 0 };
};

} // namespace WebKit

#endif // ENABLE(GPU_PROCESS) && ENABLE(MEDIA_STREAM) && USE(GSTREAMER) && OS(WINDOWS)
