/*
 * Copyright (C) 2018 Apple Inc. All rights reserved.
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
#include "NetworkMDNSRegister.h"

#if ENABLE(WEB_RTC)

#include "Logging.h"
#include "NetworkConnectionToWebProcess.h"
#include <wtf/UUID.h>
#include <wtf/text/MakeString.h>

#if OS(DARWIN)
#include <wtf/darwin/DispatchExtras.h>
#endif

#if OS(WINDOWS)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#endif

namespace WebKit {

#define MDNS_RELEASE_LOG(fmt, ...) RELEASE_LOG(Network, "%p - NetworkMDNSRegister::" fmt, this, ##__VA_ARGS__)
#define MDNS_RELEASE_LOG_IN_CALLBACK(sessionID, fmt, ...) RELEASE_LOG(Network, "NetworkMDNSRegister callback - " fmt, ##__VA_ARGS__)

NetworkMDNSRegister::PendingRegistrationRequest::PendingRegistrationRequest(Ref<NetworkConnectionToWebProcess>&& connection, String&& name, String&& address, PAL::SessionID sessionID, CompletionHandler<void(const String&, std::optional<WebCore::MDNSRegisterError>)>&& completionHandler)
    : connection(WTF::move(connection))
    , name(WTF::move(name))
    , address(WTF::move(address))
    , sessionID(sessionID)
    , completionHandler(WTF::move(completionHandler))
{
}


#if OS(WINDOWS)
// Lyra: a minimal mDNS responder (RFC 6762), like Chromium's on Windows. It answers A queries for
// the "<uuid>.local" names given to WebRTC host candidates, so that peers on the local network (in
// other browsers or on other machines) can resolve them. One responder serves all connections.
namespace {

constexpr uint16_t mdnsPort = 5353;
constexpr uint32_t mdnsGroup = 0xE00000FB; // 224.0.0.251
constexpr uint16_t typeA = 1;
constexpr uint16_t typeAny = 255;
constexpr uint16_t classIN = 1;
constexpr uint32_t answerTTL = 120;

class MDNSResponder {
public:
    static MDNSResponder& singleton()
    {
        static MDNSResponder* responder = new MDNSResponder;
        return *responder;
    }

    void add(const String& name, const in_addr& address)
    {
        std::lock_guard locker { m_lock };
        m_names[lowercased(name)] = address;
        if (m_socket == INVALID_SOCKET)
            start();
        else
            joinGroupOnInterfaces();
    }

    void remove(const String& name)
    {
        std::lock_guard locker { m_lock };
        m_names.erase(lowercased(name));
    }

private:
    static std::string lowercased(const String& name)
    {
        std::string result = makeUTF8CString(name.convertToASCIILowercase()).legacyCStringPointer();
        if (!result.empty() && result.back() == '.')
            result.pop_back();
        return result;
    }

    // Called with m_lock held.
    void start()
    {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data))
            return;
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET)
            return;
        // Windows' own mDNS service listens on 5353 too; the port is shared.
        BOOL yes = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in local = { };
        local.sin_family = AF_INET;
        local.sin_port = htons(mdnsPort);
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local))) {
            closesocket(s);
            return;
        }
        DWORD ttl = 255;
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
        DWORD loop = 1;
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop), sizeof(loop));
        m_socket = s;
        joinGroupOnInterfaces();
        std::thread([this] { receiveLoop(); }).detach();
    }

    // The IPv4 addresses of the interfaces that are up. Called with m_lock held.
    void joinGroupOnInterfaces()
    {
        ULONG size = 16 * 1024;
        std::vector<unsigned char> buffer(size);
        auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
        ULONG result = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
        if (result == ERROR_BUFFER_OVERFLOW) {
            buffer.resize(size);
            adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
            result = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
        }
        if (result != NO_ERROR)
            return;
        for (auto* adapter = adapters; adapter; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
                continue;
            for (auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
                if (unicast->Address.lpSockaddr->sa_family != AF_INET)
                    continue;
                const in_addr address = reinterpret_cast<sockaddr_in*>(unicast->Address.lpSockaddr)->sin_addr;
                bool known = false;
                for (auto& joined : m_interfaces)
                    known |= joined.s_addr == address.s_addr;
                if (known)
                    continue;
                ip_mreq membership = { };
                membership.imr_multiaddr.s_addr = htonl(mdnsGroup);
                membership.imr_interface = address;
                if (!setsockopt(m_socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&membership), sizeof(membership)))
                    m_interfaces.push_back(address);
            }
        }
    }

    // Reads a (possibly compressed) name at `offset`; returns false on a malformed name.
    static bool readName(const unsigned char* packet, size_t length, size_t& offset, std::string& name)
    {
        size_t position = offset;
        bool jumped = false;
        for (int steps = 0; steps < 128; ++steps) {
            if (position >= length)
                return false;
            const unsigned char labelLength = packet[position];
            if (!labelLength) {
                if (!jumped)
                    offset = position + 1;
                return true;
            }
            if ((labelLength & 0xC0) == 0xC0) {
                if (position + 1 >= length)
                    return false;
                if (!jumped)
                    offset = position + 2;
                jumped = true;
                position = ((labelLength & 0x3F) << 8) | packet[position + 1];
                continue;
            }
            if (labelLength > 63 || position + 1 + labelLength > length)
                return false;
            if (!name.empty())
                name += '.';
            for (size_t i = 0; i < labelLength; ++i) {
                char c = static_cast<char>(packet[position + 1 + i]);
                name += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
            }
            position += 1 + labelLength;
        }
        return false;
    }

    static void appendName(std::vector<unsigned char>& out, const std::string& name)
    {
        size_t start = 0;
        while (start < name.size()) {
            size_t dot = name.find('.', start);
            if (dot == std::string::npos)
                dot = name.size();
            out.push_back(static_cast<unsigned char>(dot - start));
            out.insert(out.end(), name.begin() + start, name.begin() + dot);
            start = dot + 1;
        }
        out.push_back(0);
    }

    static void append16(std::vector<unsigned char>& out, uint16_t value)
    {
        out.push_back(value >> 8);
        out.push_back(value & 0xFF);
    }

    static void append32(std::vector<unsigned char>& out, uint32_t value)
    {
        append16(out, value >> 16);
        append16(out, value & 0xFFFF);
    }

    void receiveLoop()
    {
        unsigned char packet[9000];
        for (;;) {
            sockaddr_in from = { };
            int fromLength = sizeof(from);
            const int received = recvfrom(m_socket, reinterpret_cast<char*>(packet), sizeof(packet), 0, reinterpret_cast<sockaddr*>(&from), &fromLength);
            if (received == SOCKET_ERROR) {
                if (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAEMSGSIZE)
                    continue;
                return;
            }
            handleQuery(packet, static_cast<size_t>(received), from);
        }
    }

    void handleQuery(const unsigned char* packet, size_t length, const sockaddr_in& from)
    {
        if (length < 12)
            return;
        const uint16_t identifier = (packet[0] << 8) | packet[1];
        const uint16_t flags = (packet[2] << 8) | packet[3];
        if (flags & 0x8000) // A response, not a query.
            return;
        const uint16_t questions = (packet[4] << 8) | packet[5];
        // A query from a port other than 5353 is a "legacy" one-shot query (RFC 6762 6.7): answer it
        // directly, echoing its identifier and question.
        const bool legacy = ntohs(from.sin_port) != mdnsPort;

        size_t offset = 12;
        for (uint16_t i = 0; i < questions; ++i) {
            std::string name;
            if (!readName(packet, length, offset, name) || offset + 4 > length)
                return;
            const uint16_t type = (packet[offset] << 8) | packet[offset + 1];
            const uint16_t qclass = (packet[offset + 2] << 8) | packet[offset + 3];
            offset += 4;
            if ((type != typeA && type != typeAny) || (qclass & 0x7FFF) != classIN)
                continue;
            in_addr address;
            {
                std::lock_guard locker { m_lock };
                auto iterator = m_names.find(name);
                if (iterator == m_names.end())
                    continue;
                address = iterator->second;
            }
            const bool unicastRequested = qclass & 0x8000;
            sendAnswer(name, address, legacy, legacy ? identifier : 0, unicastRequested, from);
        }
    }

    void sendAnswer(const std::string& name, const in_addr& address, bool legacy, uint16_t identifier, bool unicastRequested, const sockaddr_in& from)
    {
        std::vector<unsigned char> out;
        append16(out, identifier);
        append16(out, 0x8400); // Response, authoritative.
        append16(out, legacy ? 1 : 0);
        append16(out, 1);
        append16(out, 0);
        append16(out, 0);
        if (legacy) {
            appendName(out, name);
            append16(out, typeA);
            append16(out, classIN);
        }
        appendName(out, name);
        append16(out, typeA);
        append16(out, legacy ? classIN : (classIN | 0x8000)); // Cache-flush: the name is unique.
        append32(out, legacy ? 10 : answerTTL);
        append16(out, 4);
        const auto* bytes = reinterpret_cast<const unsigned char*>(&address.s_addr);
        out.insert(out.end(), bytes, bytes + 4);

        if (legacy || unicastRequested) {
            sendto(m_socket, reinterpret_cast<const char*>(out.data()), static_cast<int>(out.size()), 0, reinterpret_cast<const sockaddr*>(&from), sizeof(from));
            if (legacy)
                return;
        }
        sockaddr_in group = { };
        group.sin_family = AF_INET;
        group.sin_port = htons(mdnsPort);
        group.sin_addr.s_addr = htonl(mdnsGroup);
        std::vector<in_addr> interfaces;
        {
            std::lock_guard locker { m_lock };
            interfaces = m_interfaces;
        }
        for (auto& interfaceAddress : interfaces) {
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&interfaceAddress), sizeof(interfaceAddress));
            sendto(m_socket, reinterpret_cast<const char*>(out.data()), static_cast<int>(out.size()), 0, reinterpret_cast<const sockaddr*>(&group), sizeof(group));
        }
    }

    std::mutex m_lock;
    std::unordered_map<std::string, in_addr> m_names;
    std::vector<in_addr> m_interfaces;
    SOCKET m_socket { INVALID_SOCKET };
};

} // namespace
#endif // OS(WINDOWS)

#if !USE(GLIB)
NetworkMDNSRegister::NetworkMDNSRegister(NetworkConnectionToWebProcess& connection)
    : m_connection(connection)
{
}
#endif

#if OS(WINDOWS)
NetworkMDNSRegister::~NetworkMDNSRegister()
{
    for (auto& name : m_registeredNames.keys())
        MDNSResponder::singleton().remove(name);
}
#elif !USE(GLIB)
NetworkMDNSRegister::~NetworkMDNSRegister() = default;
#endif

void NetworkMDNSRegister::ref() const
{
    m_connection->ref();
}

void NetworkMDNSRegister::deref() const
{
    m_connection->deref();
}

String NetworkMDNSRegister::registeredAddress(const String& name) const
{
    return m_registeredNames.get(name);
}

#if ENABLE_MDNS
NODELETE static HashMap<NetworkMDNSRegister::PendingRegistrationRequestIdentifier, std::unique_ptr<NetworkMDNSRegister::PendingRegistrationRequest>>& pendingRegistrationRequestMap()
{
    static NeverDestroyed<HashMap<NetworkMDNSRegister::PendingRegistrationRequestIdentifier, std::unique_ptr<NetworkMDNSRegister::PendingRegistrationRequest>>> map;
    return map.get();
}

struct NetworkMDNSRegister::DNSServiceDeallocator {
    void operator()(DNSServiceRef service) const { DNSServiceRefDeallocate(service); }
};

void NetworkMDNSRegister::unregisterMDNSNames(WebCore::ScriptExecutionContextIdentifier documentIdentifier)
{
    m_services.remove(documentIdentifier);
    for (auto& name : m_perDocumentRegisteredNames.take(documentIdentifier))
        m_registeredNames.remove(name);
}

void NetworkMDNSRegister::closeAndForgetService(DNSServiceRef service)
{
    m_services.removeIf([service] (auto& iterator) {
        return iterator.value.get() == service;
    });
}

static void registerMDNSNameCallback(DNSServiceRef service, DNSRecordRef record, DNSServiceFlags, DNSServiceErrorType errorCode, void* context)
{
    auto request = pendingRegistrationRequestMap().take(NetworkMDNSRegister::PendingRegistrationRequestIdentifier(reinterpret_cast<uintptr_t>(context)));
    if (!request)
        return;

    MDNS_RELEASE_LOG_IN_CALLBACK(request->sessionID, "registerMDNSNameCallback with error %d", errorCode);

    if (errorCode) {
        protect(request->connection->mdnsRegister())->closeAndForgetService(service);
        request->completionHandler(request->name, WebCore::MDNSRegisterError::DNSSD);
        return;
    }
    request->completionHandler(request->name, { });
}

void NetworkMDNSRegister::registerMDNSName(WebCore::ScriptExecutionContextIdentifier documentIdentifier, const String& ipAddress, CompletionHandler<void(const String&, std::optional<WebCore::MDNSRegisterError>)>&& completionHandler)
{
    auto name = makeString(WTF::UUID::createVersion4(), ".local"_s);

    m_registeredNames.add(name, ipAddress);
    m_perDocumentRegisteredNames.ensure(documentIdentifier, [] {
        return Vector<String>();
    }).iterator->value.append(name);

    DNSServiceRef service;
    auto iterator = m_services.find(documentIdentifier);
    if (iterator == m_services.end()) {
        auto error = DNSServiceCreateConnection(&service);
        if (error) {
            MDNS_RELEASE_LOG("registerMDNSName DNSServiceCreateConnection error %d", error);
            return completionHandler(name, WebCore::MDNSRegisterError::DNSSD);
        }
        error = DNSServiceSetDispatchQueue(service, mainDispatchQueueSingleton());
        if (error) {
            MDNS_RELEASE_LOG("registerMDNSName DNSServiceCreateConnection error %d", error);
            return completionHandler(name, WebCore::MDNSRegisterError::DNSSD);
        }
        ASSERT(service);
        m_services.add(documentIdentifier, std::unique_ptr<_DNSServiceRef_t, DNSServiceDeallocator>(service));
    } else
        service = iterator->value.get();

    auto ip = inet_addr(makeUTF8CString(ipAddress).legacyCStringPointer());

    // FIXME: Add IPv6 support.
    if (ip == ( in_addr_t)(-1)) {
        MDNS_RELEASE_LOG("registerMDNSName inet_addr error");
        return completionHandler(name, WebCore::MDNSRegisterError::BadParameter);
    }

    auto identifier = PendingRegistrationRequestIdentifier::generate();
    Ref connection = m_connection.get();
    auto pendingRequest = makeUnique<PendingRegistrationRequest>(connection.get(), WTF::move(name), String { ipAddress }, sessionID(), WTF::move(completionHandler));
    auto utf8Name = makeUTF8CString(pendingRequest->name);
    pendingRegistrationRequestMap().add(identifier, WTF::move(pendingRequest));
    DNSRecordRef record { nullptr };
    auto error = DNSServiceRegisterRecord(service,
        &record,
#if HAVE(MDNS_FAST_REGISTRATION)
        kDNSServiceFlagsKnownUnique,
#else
        kDNSServiceFlagsUnique,
#endif
        0,
        utf8Name.legacyCStringPointer(),
        kDNSServiceType_A,
        kDNSServiceClass_IN,
        4,
        &ip,
        0,
        registerMDNSNameCallback,
        reinterpret_cast<void*>(identifier.toUInt64()));
    if (error) {
        MDNS_RELEASE_LOG("registerMDNSName DNSServiceRegisterRecord error %d", error);
        m_services.remove(documentIdentifier);
        if (auto pendingRequest = pendingRegistrationRequestMap().take(identifier))
            pendingRequest->completionHandler(pendingRequest->name, WebCore::MDNSRegisterError::DNSSD);
        return;
    }
}

#else // ENABLE_MDNS

void NetworkMDNSRegister::unregisterMDNSNames(WebCore::ScriptExecutionContextIdentifier documentIdentifier)
{
    for (auto& name : m_perDocumentRegisteredNames.take(documentIdentifier)) {
#if OS(WINDOWS)
        MDNSResponder::singleton().remove(name);
#endif
        m_registeredNames.remove(name);
    }
}

#if !USE(GLIB)
void NetworkMDNSRegister::registerMDNSName(WebCore::ScriptExecutionContextIdentifier documentIdentifier, const String& ipAddress, CompletionHandler<void(const String&, std::optional<WebCore::MDNSRegisterError>)>&& completionHandler)
{
    auto name = makeString(WTF::UUID::createVersion4(), ".local"_s);

#if OS(WINDOWS)
    // Recording the name lets NetworkRTCProvider::createResolver resolve it for peers in this
    // process; MDNSResponder answers for it on the local network.
    // FIXME: IPv6 host candidates are recorded but not published (no AAAA answers).
    if (ipAddress == "0.0.0.0"_s || ipAddress == "::"_s) {
        completionHandler(name, WebCore::MDNSRegisterError::BadParameter);
        return;
    }
    in_addr ipv4 = { };
    if (inet_pton(AF_INET, makeUTF8CString(ipAddress).legacyCStringPointer(), &ipv4) == 1)
        MDNSResponder::singleton().add(name, ipv4);
    m_registeredNames.add(name, ipAddress);
    m_perDocumentRegisteredNames.ensure(documentIdentifier, [] {
        return Vector<String>();
    }).iterator->value.append(name);
    completionHandler(name, { });
#else
    MDNS_RELEASE_LOG("registerMDNSName not implemented");
    completionHandler(name, WebCore::MDNSRegisterError::NotImplemented);
#endif
}
#endif // !USE(GLIB)
#endif // ENABLE_MDNS

PAL::SessionID NetworkMDNSRegister::sessionID() const
{
    return m_connection->sessionID();
}

std::optional<SharedPreferencesForWebProcess> NetworkMDNSRegister::sharedPreferencesForWebProcess() const
{
    auto* connectionToWebProcess = &m_connection.get();
    if (!connectionToWebProcess)
        return std::nullopt;

    return connectionToWebProcess->sharedPreferencesForWebProcess();
}

} // namespace WebKit

#undef MDNS_RELEASE_LOG
#undef MDNS_RELEASE_LOG_IN_CALLBACK

#endif // ENABLE(WEB_RTC)
