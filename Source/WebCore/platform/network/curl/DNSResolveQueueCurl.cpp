/*
 * Copyright (C) 2008 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE AND ITS CONTRIBUTORS "AS IS" AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#include "config.h"
#include "DNSResolveQueueCurl.h"

#if USE(CURL)

#include "NotImplemented.h"
#include <wtf/TZoneMallocInlines.h>

#if OS(WINDOWS)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wtf/MainThread.h>
#include <wtf/WorkQueue.h>
#include <string>
#endif

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(DNSResolveQueueCurl);

void DNSResolveQueueCurl::updateIsUsingProxy()
{
    notImplemented();
}

void DNSResolveQueueCurl::platformResolve(const String& /* hostname */)
{
    notImplemented();
}

#if OS(WINDOWS)
// Lyra: WebRTC asks here for the addresses of STUN/TURN servers and of peers' mDNS candidates
// ("<uuid>.local"). getaddrinfo() answers both: Windows resolves .local names with mDNS itself.
static Ref<ConcurrentWorkQueue> resolverQueue()
{
    static NeverDestroyed<Ref<ConcurrentWorkQueue>> queue(ConcurrentWorkQueue::create("org.webkit.DNSResolver"_s, WorkQueue::QOS::UserInitiated));
    return queue.get();
}

static DNSAddressesOrError lookUp(const std::string& hostname)
{
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data))
        return makeUnexpected(DNSError::Unknown);

    ADDRINFOA hints = { };
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    ADDRINFOA* result = nullptr;
    const int error = getaddrinfo(hostname.c_str(), nullptr, &hints, &result);
    Vector<IPAddress> addresses;
    for (auto* info = error ? nullptr : result; info; info = info->ai_next) {
        if (info->ai_family == AF_INET)
            addresses.append(IPAddress(reinterpret_cast<sockaddr_in*>(info->ai_addr)->sin_addr));
        else if (info->ai_family == AF_INET6)
            addresses.append(IPAddress(reinterpret_cast<sockaddr_in6*>(info->ai_addr)->sin6_addr));
    }
    if (result)
        freeaddrinfo(result);
    WSACleanup();

    if (addresses.isEmpty())
        return makeUnexpected(DNSError::CannotResolve);
    return addresses;
}

void DNSResolveQueueCurl::resolve(const String& hostname, uint64_t identifier, DNSCompletionHandler&& completionHandler)
{
    ASSERT(isMainThread());
    if (auto previous = m_pendingRequests.take(identifier))
        previous(makeUnexpected(DNSError::Cancelled));
    m_pendingRequests.add(identifier, WTF::move(completionHandler));

    resolverQueue()->dispatch([hostname = std::string(makeUTF8CString(hostname).legacyCStringPointer()), identifier] {
        auto result = lookUp(hostname);
        callOnMainThread([identifier, result = WTF::move(result)]() mutable {
            auto& queue = static_cast<DNSResolveQueueCurl&>(DNSResolveQueue::singleton());
            if (auto completionHandler = queue.m_pendingRequests.take(identifier))
                completionHandler(WTF::move(result));
        });
    });
}

void DNSResolveQueueCurl::stopResolve(uint64_t identifier)
{
    ASSERT(isMainThread());
    if (auto completionHandler = m_pendingRequests.take(identifier))
        completionHandler(makeUnexpected(DNSError::Cancelled));
}
#else
void DNSResolveQueueCurl::resolve(const String& /* hostname */, uint64_t /* identifier */, DNSCompletionHandler&& /* completionHandler */)
{
    notImplemented();
}

void DNSResolveQueueCurl::stopResolve(uint64_t /* identifier */)
{
    notImplemented();
}
#endif

}

#endif
