/*
 * Copyright (C) 2018 Sony Interactive Entertainment Inc.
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
#include "NetworkDataTaskCurl.h"

#include "APIError.h"
#include "AuthenticationChallengeDisposition.h"
#include "AuthenticationManager.h"
#include "Download.h"
#include "NetworkProcess.h"
#include "NetworkProcessProxyMessages.h"
#include "NetworkSessionCurl.h"
#include "NetworkStorageSession.h"
#include "PrivateRelayed.h"
#include "WebErrors.h"
#include <WebCore/AuthenticationChallenge.h>
#include <WebCore/CookieJar.h>
#include <WebCore/CurlContext.h>
#include <WebCore/CurlRequest.h>
#include <WebCore/NetworkLoadMetrics.h>
#include <WebCore/NotImplemented.h>
#include <WebCore/OriginAccessPatterns.h>
#include <WebCore/ResourceError.h>
#include <WebCore/SameSiteInfo.h>
#include <WebCore/SharedBuffer.h>
#include <WebCore/ShouldRelaxThirdPartyCookieBlocking.h>
#include <WebCore/TimingAllowOrigin.h>
#include <wtf/FileSystem.h>
#include <wtf/RunLoop.h>
#include <wtf/URLEscapeSequences.h>

namespace WebKit {

using namespace WebCore;

NetworkDataTaskCurl::NetworkDataTaskCurl(NetworkSession& session, NetworkDataTaskClient& client, const NetworkLoadParameters& parameters)
    : NetworkDataTask(session, client, parameters.request, parameters.storedCredentialsPolicy, parameters.shouldClearReferrerOnHTTPSToHTTPRedirect, parameters.isMainFrameNavigation, parameters.isInitiatedByWorker)
    , m_frameID(parameters.webFrameID)
    , m_webPageProxyID(parameters.webPageProxyID)
    , m_sourceOrigin(parameters.sourceOrigin)
{
    auto request = parameters.request;
    auto url = request.url();
    if (m_storedCredentialsPolicy == StoredCredentialsPolicy::Use && url.protocolIsInHTTPFamily()) {
        m_user = url.decodedUsername();
        m_password = url.decodedPassword();
        request.removeCredentials();
        url = request.url();

        if (CheckedPtr storageSession = m_session->networkStorageSession()) {
            if (m_user.isEmpty() && m_password.isEmpty())
                m_initialCredential = storageSession->credentialStorage().get(m_partition, url);
            else
                storageSession->credentialStorage().set(m_partition, Credential(m_user, m_password, CredentialPersistence::None), url);
        }
    }

    if (shouldBlockCookies(request))
        blockCookies();
    restrictRequestReferrerToOriginIfNeeded(request);

    m_curlRequest = createCurlRequest(WTF::move(request));
    if (!m_initialCredential.isEmpty()) {
        m_curlRequest->setUserPass(m_initialCredential.user(), m_initialCredential.password());
        m_curlRequest->setAuthenticationScheme(ProtectionSpace::AuthenticationScheme::HTTPBasic);
    }
}

NetworkDataTaskCurl::~NetworkDataTaskCurl()
{
    invalidateAndCancel();
}

void NetworkDataTaskCurl::resume()
{
    ASSERT(m_state != State::Running);
    if (m_state == State::Canceling || m_state == State::Completed)
        return;

    m_state = State::Running;

#if PLATFORM(WIN)
    if (m_curlRequest && openLocalFileThroughUIProcessIfNeeded())
        return;
#endif
    if (m_curlRequest)
        m_curlRequest->resume();
}

#if PLATFORM(WIN)
// A sandboxed network process cannot open the user's files. When it is denied one a file: URL
// names, the UI process opens it if the page may read it, and curl reads from that handle.
bool NetworkDataTaskCurl::openLocalFileThroughUIProcessIfNeeded()
{
    const auto& url = m_curlRequest->resourceRequest().url();
    if (!url.protocolIsFile() || !m_webPageProxyID || m_curlRequest->hasFileHandle())
        return false;

    String path = url.fileSystemPath();
    HANDLE file = ::CreateFileW(path.wideCharacters().span().data(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        ::CloseHandle(file);
        return false;
    }
    if (::GetLastError() != ERROR_ACCESS_DENIED)
        return false;

    protect(NetworkProcess::singleton().parentProcessConnection())->sendWithAsyncReply(Messages::NetworkProcessProxy::OpenLocalFileForReading(*m_webPageProxyID, path), [protectedThis = Ref { *this }, request = m_curlRequest](Win32Handle&& file) mutable {
        if (protectedThis->m_state != State::Running || protectedThis->m_curlRequest != request)
            return;
        if (file)
            request->setFileHandle(WTF::move(file));
        request->resume();
    });
    return true;
}
#endif

void NetworkDataTaskCurl::cancel()
{
    if (m_state == State::Canceling || m_state == State::Completed)
        return;

    m_state = State::Canceling;

    if (m_curlRequest)
        m_curlRequest->cancel();

    if (isDownload())
        deleteDownloadFile();
}

void NetworkDataTaskCurl::invalidateAndCancel()
{
    cancel();

    if (m_curlRequest)
        m_curlRequest->invalidateClient();
}

NetworkDataTask::State NetworkDataTaskCurl::state() const
{
    return m_state;
}

Ref<CurlRequest> NetworkDataTaskCurl::createCurlRequest(ResourceRequest&& request, RequestStatus status)
{
    if (status == RequestStatus::NewRequest && !m_blockingCookies)
        appendCookieHeader(request);

    m_didReceiveResponse = false;

    // Creates a CurlRequest in suspended state.
    // Then, NetworkDataTaskCurl::resume() will be called and communication resumes.
    const auto captureMetrics = shouldCaptureExtraNetworkLoadMetrics() ? CurlRequest::CaptureNetworkLoadMetrics::Extended : CurlRequest::CaptureNetworkLoadMetrics::Basic;
    auto curlRequest = CurlRequest::create(request, *this, captureMetrics);

    if (protect(NetworkProcess::singleton())->localhostAliasesForTesting().contains<StringViewHashTranslator>(curlRequest->resourceRequest().url().host()))
        curlRequest->enableLocalhostAlias();

    return curlRequest;
}

void NetworkDataTaskCurl::curlDidSendData(CurlRequest&, unsigned long long totalBytesSent, unsigned long long totalBytesExpectedToSend)
{
    Ref protectedThis { *this };
    if (state() == State::Canceling || state() == State::Completed || !m_client)
        return;

    m_client->didSendData(totalBytesSent, totalBytesExpectedToSend);
}

void NetworkDataTaskCurl::curlDidReceiveResponse(CurlRequest& request, CurlResponse&& receivedResponse)
{
    Ref protectedThis { *this };
    if (state() == State::Canceling || state() == State::Completed || !m_client)
        return;

    m_didReceiveResponse = true;
    m_response = ResourceResponse(receivedResponse);

    updateNetworkLoadMetrics(receivedResponse.networkLoadMetrics);
    m_response.setDeprecatedNetworkLoadMetrics(Box<NetworkLoadMetrics>::create(WTF::move(receivedResponse.networkLoadMetrics)));

    handleCookieHeaders(request.resourceRequest(), receivedResponse);

    if (shouldStartHTTPRedirection()) {
        willPerformHTTPRedirection();
        return;
    }

    if (m_response.isUnauthorized() && receivedResponse.availableHttpAuth) {
        tryHttpAuthentication(AuthenticationChallenge(receivedResponse, m_authFailureCount, m_response));
        m_authFailureCount++;
        return;
    }

    if (m_response.isProxyAuthenticationRequired() && receivedResponse.availableProxyAuth) {
        tryProxyAuthentication(AuthenticationChallenge(receivedResponse, 0, m_response));
        return;
    }

    invokeDidReceiveResponse();
}

void NetworkDataTaskCurl::curlDidReceiveData(CurlRequest&, Ref<SharedBuffer>&& buffer)
{
    Ref protectedThis { *this };
    if (state() == State::Canceling || state() == State::Completed || (!m_client && !isDownload()))
        return;

    if (isDownload()) {
        auto* download = protect(NetworkProcess::singleton())->downloadManager().download(*m_pendingDownloadID);
        RELEASE_ASSERT(download);
        uint64_t bytesWritten = 0;
        for (auto& segment : buffer.get()) {
            if (!m_downloadDestinationFile.write(segment.segment->span())) {
                download->didFail(ResourceError(CURLE_WRITE_ERROR, m_response.url()), { });
                invalidateAndCancel();
                return;
            }

            bytesWritten += segment.segment->size();
        }
        download->didReceiveData(bytesWritten, 0, 0);
        return;
    }

    m_client->didReceiveData(buffer.get());
}

void NetworkDataTaskCurl::curlDidComplete(CurlRequest&, NetworkLoadMetrics&& networkLoadMetrics)
{
    if (state() == State::Canceling || state() == State::Completed || (!m_client && !isDownload()))
        return;

    if (isDownload()) {
        auto* download = protect(NetworkProcess::singleton())->downloadManager().download(*m_pendingDownloadID);
        RELEASE_ASSERT(download);
        m_downloadDestinationFile = { };
        download->didFinish();
        return;
    }

    updateNetworkLoadMetrics(networkLoadMetrics);

    m_client->didCompleteWithError({ }, WTF::move(networkLoadMetrics));
}

void NetworkDataTaskCurl::curlDidFailWithError(CurlRequest& request, ResourceError&& resourceError, CertificateInfo&& certificateInfo)
{
    if (state() == State::Canceling || state() == State::Completed || (!m_client && !isDownload()))
        return;

    if (resourceError.isCertificationVerificationError() && m_client) {
#if PLATFORM(WIN)
        if (askUIProcessForIssuersIfNeeded(request, resourceError, certificateInfo))
            return;
#endif
        tryServerTrustEvaluation(AuthenticationChallenge(request.resourceRequest().url(), certificateInfo, resourceError));
        return;
    }

    if (retryAfterConnectionFailure(request, resourceError))
        return;

    if (isDownload()) {
        deleteDownloadFile();
        if (m_client)
            m_client->didCompleteWithError(resourceError);
        else {
            auto* download = protect(NetworkProcess::singleton())->downloadManager().download(*m_pendingDownloadID);
            RELEASE_ASSERT(download);
            download->didFail(resourceError, { });
        }
        return;
    }

    m_client->didCompleteWithError(resourceError);
}

// Lyra: connections break: a server or a router drops an idle one just as it is used again, a
// handshake is reset, a name server does not answer once. A request that has no answer yet and
// changes nothing on the server (GET or HEAD without a body) is made again, as other browsers do,
// before the page is told that it cannot be loaded.
bool NetworkDataTaskCurl::retryAfterConnectionFailure(CurlRequest& request, const ResourceError& error)
{
    static constexpr unsigned maxRetries = 2;
    static constexpr Seconds secondRetryDelay = 400_ms;

    if (m_didReceiveResponse || isDownload() || m_connectionRetryCount >= maxRetries || m_curlRequest != &request)
        return false;

    auto& resourceRequest = request.resourceRequest();
    auto& method = resourceRequest.httpMethod();
    if (!resourceRequest.url().protocolIsInHTTPFamily() || (method != "GET"_s && method != "HEAD"_s) || resourceRequest.httpBody())
        return false;

    switch (error.errorCode()) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_HTTP2:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_HTTP2_STREAM:
    case CURLE_HTTP3:
    case CURLE_QUIC_CONNECT_ERROR:
        break;
    default:
        return false;
    }

    // The name server gets a moment, a broken connection is replaced at once.
    Seconds delay = m_connectionRetryCount || error.errorCode() == CURLE_COULDNT_RESOLVE_HOST ? secondRetryDelay : 0_s;
    ++m_connectionRetryCount;

    Ref curlRequest = createCurlRequest(ResourceRequest { resourceRequest }, RequestStatus::ReusedRequest);
    if (!request.user().isEmpty() || !request.password().isEmpty()) {
        curlRequest->setUserPass(request.user(), request.password());
        curlRequest->setAuthenticationScheme(ProtectionSpace::AuthenticationScheme::HTTPBasic);
    }
    if (request.isServerTrustEvaluationDisabled())
        curlRequest->disableServerTrustEvaluation();
    curlRequest->useNewConnection();
    m_curlRequest = curlRequest.copyRef();

    RunLoop::mainSingleton().dispatchAfter(delay, [protectedThis = Ref { *this }, curlRequest = WTF::move(curlRequest)] {
        if (protectedThis->m_state == State::Running && protectedThis->m_curlRequest == curlRequest.ptr())
            curlRequest->resume();
    });
    return true;
}

bool NetworkDataTaskCurl::shouldStartHTTPRedirection()
{
    auto statusCode = m_response.httpStatusCode();
    if (statusCode < 300 || statusCode >= 400)
        return false;

    // Some 3xx status codes aren't actually redirects.
    if (statusCode == 300 || statusCode == 304 || statusCode == 305 || statusCode == 306)
        return false;

    if (m_response.httpHeaderField(HTTPHeaderName::Location).isEmpty())
        return false;

    return true;
}

bool NetworkDataTaskCurl::shouldRedirectAsGET(const ResourceRequest& request, bool crossOrigin)
{
    if (request.httpMethod() == "GET"_s || request.httpMethod() == "HEAD"_s)
        return false;

    if (!request.url().protocolIsInHTTPFamily())
        return true;

    if (m_response.isSeeOther())
        return true;

    if ((m_response.isMovedPermanently() || m_response.isFound()) && (request.httpMethod() == "POST"_s))
        return true;

    if (crossOrigin && (request.httpMethod() == "DELETE"_s))
        return true;

    return false;
}

void NetworkDataTaskCurl::invokeDidReceiveResponse()
{
    didReceiveResponse(ResourceResponse(m_response), NegotiatedLegacyTLS::No, PrivateRelayed::No, std::nullopt, [this, protectedThis = Ref { *this }](PolicyAction policyAction) {
        if (m_state == State::Canceling || m_state == State::Completed)
            return;

        switch (policyAction) {
        case PolicyAction::Use:
            if (m_curlRequest)
                m_curlRequest->completeDidReceiveResponse();
            break;
        case PolicyAction::Ignore:
            invalidateAndCancel();
            break;
        case PolicyAction::Download: {
            m_downloadDestinationFile = FileSystem::openFile(m_pendingDownloadLocation.impl(), FileSystem::FileOpenMode::Truncate, FileSystem::FileAccessPermission::All, { }, !m_allowOverwriteDownload);
            if (!m_downloadDestinationFile) {
                if (m_client)
                    m_client->didCompleteWithError(ResourceError(CURLE_WRITE_ERROR, m_response.url()));
                invalidateAndCancel();
                return;
            }

            CheckedRef downloadManager = NetworkProcess::singleton().downloadManager();
            Ref download = Download::create(downloadManager, *m_pendingDownloadID, *this, *m_session, suggestedFilename());
            downloadManager->dataTaskBecameDownloadTask(*m_pendingDownloadID, download.copyRef());
            download->didCreateDestination(m_pendingDownloadLocation);
            if (m_curlRequest)
                m_curlRequest->completeDidReceiveResponse();
            break;
        }
        default:
            notImplemented();
            break;
        }
    });
}

void NetworkDataTaskCurl::willPerformHTTPRedirection()
{
    static const int maxRedirects = 20;

    if (m_redirectCount++ > maxRedirects) {
        m_client->didCompleteWithError(ResourceError(CURLE_TOO_MANY_REDIRECTS, m_response.url()));
        return;
    }

    URL redirectedURL = URL(m_response.url(), m_response.httpHeaderField(HTTPHeaderName::Location).impl());
    if (redirectedURL.protocolIsFile()) {
        m_client->didCompleteWithError(ResourceError(CURLE_FILE_COULDNT_READ_FILE, m_response.url()));
        return;
    }

    ResourceRequest request = m_firstRequest;
    if (!redirectedURL.hasFragmentIdentifier() && request.url().hasFragmentIdentifier())
        redirectedURL.setFragmentIdentifier(request.url().fragmentIdentifier());
    request.setURL(WTF::move(redirectedURL));

    m_hasCrossOriginRedirect = m_hasCrossOriginRedirect || !SecurityOrigin::create(m_response.url())->canRequest(request.url(), WebCore::EmptyOriginAccessPatterns::singleton());

    // Should not set Referer after a redirect from a secure resource to non-secure one.
    if (m_shouldClearReferrerOnHTTPSToHTTPRedirect && !request.url().protocolIs("https"_s) && protocolIs(request.httpReferrer(), "https"_s))
        request.clearHTTPReferrer();

    bool isCrossOrigin = !protocolHostAndPortAreEqual(m_firstRequest.url(), request.url());
    if (!equalLettersIgnoringASCIICase(request.httpMethod(), "get"_s)) {
        // Change request method to GET if change was made during a previous redirection or if current redirection says so.
        if (!request.url().protocolIsInHTTPFamily() || shouldRedirectAsGET(request, isCrossOrigin)) {
            request.setHTTPMethod("GET"_s);
            request.setHTTPBody(nullptr);
            request.clearHTTPContentType();
        }
    }

    bool didChangeCredential = false;
    const auto& url = request.url();
    m_user = url.decodedUsername();
    m_password = url.decodedPassword();
    m_lastHTTPMethod = request.httpMethod();
    request.removeCredentials();

    if (isCrossOrigin) {
        // The network layer might carry over some headers from the original request that
        // we want to strip here because the redirect is cross-origin.
        request.clearHTTPAuthorization();
        request.clearHTTPOrigin();
    } else if (m_storedCredentialsPolicy == StoredCredentialsPolicy::Use) {
        // Only consider applying authentication credentials if this is actually a redirect and the redirect
        // URL didn't include credentials of its own.
        if (m_user.isEmpty() && m_password.isEmpty()) {
            if (CheckedPtr storageSession = m_session->networkStorageSession()) {
                auto credential = storageSession->credentialStorage().get(m_partition, request.url());
                if (!credential.isEmpty()) {
                    m_initialCredential = credential;
                    didChangeCredential = true;
                }
            }
        }
    }

    if (!m_blockingCookies && shouldBlockCookies(request))
        blockCookies();
    auto response = ResourceResponse(m_response);
    m_client->willPerformHTTPRedirection(WTF::move(response), WTF::move(request), [this, protectedThis = Ref { *this }, didChangeCredential](const ResourceRequest& newRequest) {
        if (newRequest.isNull() || m_state == State::Canceling)
            return;

        if (m_curlRequest)
            m_curlRequest->cancel();

        auto requestCopy = newRequest;
        restrictRequestReferrerToOriginIfNeeded(requestCopy);
        m_curlRequest = createCurlRequest(WTF::move(requestCopy));
        if (didChangeCredential && !m_initialCredential.isEmpty()) {
            m_curlRequest->setUserPass(m_initialCredential.user(), m_initialCredential.password());
            m_curlRequest->setAuthenticationScheme(ProtectionSpace::AuthenticationScheme::HTTPBasic);
        }

        if (m_state != State::Suspended) {
            m_state = State::Suspended;
            resume();
        }
    });
}

void NetworkDataTaskCurl::tryHttpAuthentication(AuthenticationChallenge&& challenge)
{
    if (!m_user.isNull() && !m_password.isNull()) {
        auto persistence = m_storedCredentialsPolicy == WebCore::StoredCredentialsPolicy::Use ? WebCore::CredentialPersistence::ForSession : WebCore::CredentialPersistence::None;
        restartWithCredential(challenge.protectionSpace(), Credential(m_user, m_password, persistence));
        m_user = String();
        m_password = String();
        return;
    }

    if (m_storedCredentialsPolicy == StoredCredentialsPolicy::Use) {
        if (!m_initialCredential.isEmpty() || challenge.previousFailureCount()) {
            // The stored credential wasn't accepted, stop using it. There is a race condition
            // here, since a different credential might have already been stored by another
            // NetworkDataTask, but the observable effect should be very minor, if any.
            if (CheckedPtr storageSession = m_session->networkStorageSession())
                storageSession->credentialStorage().remove(m_partition, challenge.protectionSpace());
        }

        if (!challenge.previousFailureCount()) {
            if (CheckedPtr storageSession = m_session->networkStorageSession()) {
                auto credential = storageSession->credentialStorage().get(m_partition, challenge.protectionSpace());
                if (!credential.isEmpty() && credential != m_initialCredential) {
                    ASSERT(credential.persistence() == CredentialPersistence::None);
                    if (challenge.failureResponse().isUnauthorized()) {
                        // Store the credential back, possibly adding it as a default for this directory.
                        storageSession->credentialStorage().set(m_partition, credential, challenge.protectionSpace(), challenge.failureResponse().url());
                    }
                    restartWithCredential(challenge.protectionSpace(), credential);
                    return;
                }
            }
        }
    }

    m_client->didReceiveChallenge(AuthenticationChallenge(challenge), NegotiatedLegacyTLS::No, [this, protectedThis = Ref { *this }, challenge](AuthenticationChallengeDisposition disposition, const Credential& credential) {
        if (m_state == State::Canceling || m_state == State::Completed)
            return;

        if (disposition == AuthenticationChallengeDisposition::Cancel) {
            cancel();
            m_client->didCompleteWithError(cancelledError(m_curlRequest->resourceRequest()));
            return;
        }

        if (disposition == AuthenticationChallengeDisposition::UseCredential && !credential.isEmpty()) {
            if (m_storedCredentialsPolicy == StoredCredentialsPolicy::Use && (credential.persistence() == CredentialPersistence::ForSession || credential.persistence() == CredentialPersistence::Permanent)) {
                if (CheckedPtr storageSession = m_session->networkStorageSession())
                    storageSession->credentialStorage().set(m_partition, credential, challenge.protectionSpace(), challenge.failureResponse().url());
            }

            restartWithCredential(challenge.protectionSpace(), credential);
            return;
        }

        invokeDidReceiveResponse();
    });
}

void NetworkDataTaskCurl::tryProxyAuthentication(WebCore::AuthenticationChallenge&& challenge)
{
    m_client->didReceiveChallenge(AuthenticationChallenge(challenge), NegotiatedLegacyTLS::No, [this, protectedThis = Ref { *this }, challenge](AuthenticationChallengeDisposition disposition, const Credential& credential) {
        if (m_state == State::Canceling || m_state == State::Completed)
            return;

        if (disposition == AuthenticationChallengeDisposition::Cancel) {
            cancel();
            m_client->didCompleteWithError(cancelledError(m_curlRequest->resourceRequest()));
            return;
        }

        if (disposition == AuthenticationChallengeDisposition::UseCredential && !credential.isEmpty()) {
            CurlContext::singleton().setProxyUserPass(credential.user(), credential.password());
            CurlContext::singleton().setDefaultProxyAuthMethod();

            auto requestCredential = m_curlRequest ? Credential(m_curlRequest->user(), m_curlRequest->password(), CredentialPersistence::None) : Credential();
            restartWithCredential(challenge.protectionSpace(), requestCredential);
            return;
        }

        invokeDidReceiveResponse();
    });
}

#if PLATFORM(WIN)
// The root store of Windows holds only the roots this computer has needed so far: the others are
// fetched when Windows itself verifies a certificate they issued. Windows also fetches intermediate
// certificates that a server forgot to send. So when curl does not know the issuer, the UI process
// has Windows verify the chain, and the request is made again with the certificates that complete it.
bool NetworkDataTaskCurl::askUIProcessForIssuersIfNeeded(CurlRequest& request, const ResourceError& error, const CertificateInfo& certificateInfo)
{
    auto url = request.resourceRequest().url();
    if (certificateInfo.isEmpty() || !CurlSSLHandle::isUnknownIssuerError(certificateInfo.verificationError()) || m_hostAskedForIssuers == url.host())
        return false;
    m_hostAskedForIssuers = url.host().toString();

    protect(NetworkProcess::singleton().parentProcessConnection())->sendWithAsyncReply(Messages::NetworkProcessProxy::FindIssuersOfServerCertificate(certificateInfo), [protectedThis = Ref { *this }, request = Ref { request }, error, certificateInfo](CertificateInfo&& issuers) {
        if (!issuers.isEmpty())
            CurlContext::singleton().sslHandle().addCACertData(issuers.certificateChain());

        if (protectedThis->m_state == State::Canceling || protectedThis->m_state == State::Completed || protectedThis->m_curlRequest != request.ptr())
            return;
        if (issuers.isEmpty()) {
            protectedThis->curlDidFailWithError(request, ResourceError { error }, CertificateInfo { certificateInfo });
            return;
        }

        auto curlRequest = protectedThis->createCurlRequest(ResourceRequest { request->resourceRequest() }, RequestStatus::ReusedRequest);
        if (!request->user().isEmpty() || !request->password().isEmpty()) {
            curlRequest->setUserPass(request->user(), request->password());
            curlRequest->setAuthenticationScheme(ProtectionSpace::AuthenticationScheme::HTTPBasic);
        }
        request->cancel();
        protectedThis->m_curlRequest = WTF::move(curlRequest);
        if (protectedThis->m_state != State::Suspended) {
            protectedThis->m_state = State::Suspended;
            protectedThis->resume();
        }
    });
    return true;
}
#endif

void NetworkDataTaskCurl::tryServerTrustEvaluation(AuthenticationChallenge&& challenge)
{
    m_client->didReceiveChallenge(AuthenticationChallenge(challenge), NegotiatedLegacyTLS::No, [this, protectedThis = Ref { *this }, challenge](AuthenticationChallengeDisposition disposition, const Credential& credential) {
        if (m_state == State::Canceling || m_state == State::Completed)
            return;

        if (disposition == AuthenticationChallengeDisposition::UseCredential && !credential.isEmpty()) {
            auto requestCredential = m_curlRequest ? Credential(m_curlRequest->user(), m_curlRequest->password(), CredentialPersistence::None) : Credential();
            restartWithCredential(challenge.protectionSpace(), requestCredential);
            return;
        }

        cancel();
        m_client->didCompleteWithError(challenge.error());
    });
}

void NetworkDataTaskCurl::restartWithCredential(const ProtectionSpace& protectionSpace, const Credential& credential)
{
    ASSERT(m_curlRequest);

    auto previousRequest = m_curlRequest->resourceRequest();
    auto shouldDisableServerTrustEvaluation = protectionSpace.authenticationScheme() == ProtectionSpace::AuthenticationScheme::ServerTrustEvaluationRequested || m_curlRequest->isServerTrustEvaluationDisabled();
    m_curlRequest->cancel();

    m_curlRequest = createCurlRequest(WTF::move(previousRequest), RequestStatus::ReusedRequest);
    m_curlRequest->setAuthenticationScheme(protectionSpace.authenticationScheme());
    m_curlRequest->setUserPass(credential.user(), credential.password());
    if (shouldDisableServerTrustEvaluation)
        m_curlRequest->disableServerTrustEvaluation();

    if (m_state != State::Suspended) {
        m_state = State::Suspended;
        resume();
    }
}

void NetworkDataTaskCurl::appendCookieHeader(WebCore::ResourceRequest& request)
{
    if (CheckedPtr storageSession = m_session->networkStorageSession()) {
        auto includeSecureCookies = request.url().protocolIs("https"_s) ? IncludeSecureCookies::Yes : IncludeSecureCookies::No;
        auto cookieHeaderField = storageSession->cookieRequestHeaderFieldValue(request.firstPartyForCookies(), WebCore::SameSiteInfo::create(request), request.url(), m_frameID, m_webPageProxyID, includeSecureCookies, ApplyTrackingPrevention::Yes, protect(NetworkProcess::singleton())->shouldRelaxThirdPartyCookieBlockingForPage(m_webPageProxyID), WebCore::IsKnownCrossSiteTracker::No).first;
        if (!cookieHeaderField.isEmpty())
            request.addHTTPHeaderField(HTTPHeaderName::Cookie, cookieHeaderField);
    }
}

void NetworkDataTaskCurl::handleCookieHeaders(const WebCore::ResourceRequest& request, const CurlResponse& response)
{
    if (m_blockingCookies)
        return;

    static constexpr auto setCookieHeader = "set-cookie: "_s;

    if (auto* storageSession = m_session->networkStorageSession()) {
        for (auto header : response.headers) {
            if (header.startsWithIgnoringASCIICase(setCookieHeader)) {
                String setCookieString = header.right(header.length() - setCookieHeader.length());
                storageSession->setCookiesFromHTTPResponse(request.firstPartyForCookies(), response.url, setCookieString);
            }
        }
    }
}

void NetworkDataTaskCurl::blockCookies()
{
    m_blockingCookies = true;
}

void NetworkDataTaskCurl::unblockCookies()
{
    m_blockingCookies = false;
}

bool NetworkDataTaskCurl::shouldBlockCookies(const WebCore::ResourceRequest& request)
{
    bool shouldBlockCookies = m_storedCredentialsPolicy == WebCore::StoredCredentialsPolicy::EphemeralStateless;

    if (!shouldBlockCookies && m_session->networkStorageSession())
        shouldBlockCookies = protect(m_session->networkStorageSession())->shouldBlockCookies(request, m_frameID, m_webPageProxyID, protect(NetworkProcess::singleton())->shouldRelaxThirdPartyCookieBlockingForPage(m_webPageProxyID), WebCore::IsKnownCrossSiteTracker::No);

    if (shouldBlockCookies)
        return true;
    return false;
}

bool NetworkDataTaskCurl::isThirdPartyRequest(const WebCore::ResourceRequest& request)
{
    return !WebCore::areRegistrableDomainsEqual(request.url(), request.firstPartyForCookies());
}

void NetworkDataTaskCurl::updateNetworkLoadMetrics(WebCore::NetworkLoadMetrics& networkLoadMetrics)
{
    if (!m_startTime)
        m_startTime = networkLoadMetrics.fetchStart;

    networkLoadMetrics.redirectStart = m_startTime;
    networkLoadMetrics.redirectCount = m_redirectCount;
    networkLoadMetrics.failsTAOCheck = m_failsTAOCheck;
    networkLoadMetrics.hasCrossOriginRedirect = m_hasCrossOriginRedirect;
}

void NetworkDataTaskCurl::setTimingAllowFailedFlag()
{
    m_failsTAOCheck = true;
}

void NetworkDataTaskCurl::setPendingDownloadLocation(const String& filename, SandboxExtension::Handle&& sandboxExtensionHandle, bool allowOverwrite)
{
    NetworkDataTask::setPendingDownloadLocation(filename, WTF::move(sandboxExtensionHandle), allowOverwrite);
    m_allowOverwriteDownload = allowOverwrite;
}

String NetworkDataTaskCurl::suggestedFilename() const
{
    if (!m_suggestedFilename.isEmpty())
        return m_suggestedFilename;

    String suggestedFilename = m_response.suggestedFilename();
    if (!suggestedFilename.isEmpty())
        return suggestedFilename;

    return decodeURLEscapeSequences(m_response.url().lastPathComponent());
}

void NetworkDataTaskCurl::deleteDownloadFile()
{
    if (m_downloadDestinationFile) {
        m_downloadDestinationFile = { };
        FileSystem::deleteFile(m_pendingDownloadLocation.impl());
    }
}

} // namespace WebKit
