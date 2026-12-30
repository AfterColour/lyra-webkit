/*
 * Copyright (C) 2023 Igalia S.L.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"

#if ENABLE(2022_GLIB_API)
#include "WebKitNetworkSession.h"

#include "APIDownloadClient.h"
#include "APIFrameInfo.h"
#include "ITPThirdPartyData.h"
#include "NetworkProcessMessages.h"
#include "WebKitCookieManagerPrivate.h"
#include "WebKitDownloadPrivate.h"
#include "WebKitInitialize.h"
#include "WebKitMemoryPressureSettings.h"
#include "WebKitMemoryPressureSettingsPrivate.h"
#include "WebKitNetworkProxySettingsPrivate.h"
#include "WebKitPrivate.h"
#include "WebKitWebsiteDataManagerPrivate.h"
#include "WebProcessPool.h"
#include <glib/gi18n-lib.h>
#include <pal/HysteresisActivity.h>
#include <wtf/HashSet.h>
#if PLATFORM(WPE)
#include "WebNotificationManagerMessages.h"
#include "WebProcessProxy.h"
#include "WebPushMessage.h"
#include "WebsiteDataStoreClient.h"
#include <WebCore/NotificationEventType.h>
#include <WebCore/PushPermissionState.h>
#include <WebCore/SecurityOriginData.h>
#include <wtf/Borrow.h>
#include <wtf/JSONValues.h>
#include <wtf/text/Base64.h>
#endif
#include <wtf/glib/GRefPtr.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/glib/WTFGType.h>

using namespace WebKit;

/**
 * WebKitNetworkSession:
 * @see_also: #WebKitWebContext, #WebKitWebsiteData
 *
 * Manages network configuration.
 *
 *
 * Since: 2.40
 */

using namespace WebKit;

enum {
    PROP_0,

    PROP_DATA_DIRECTORY,
    PROP_CACHE_DIRECTORY,
    PROP_IS_EPHEMERAL,

    N_PROPERTIES
};

static std::array<GParamSpec*, N_PROPERTIES> sObjProperties;

enum {
    DOWNLOAD_STARTED,

    LAST_SIGNAL
};

static std::array<unsigned, LAST_SIGNAL> signals;

struct _WebKitNetworkSessionPrivate {
    _WebKitNetworkSessionPrivate()
        : dnsPrefetchHystereris([this](PAL::HysteresisState state) {
            if (state == PAL::HysteresisState::Stopped)
                dnsPrefetchedHosts.clear();
        })
    {
    }

    GRefPtr<WebKitWebsiteDataManager> websiteDataManager;
    GRefPtr<WebKitCookieManager> cookieManager;
    WebKitTLSErrorsPolicy tlsErrorsPolicy;

    UTF8CString dataDirectory;
    UTF8CString cacheDirectory;

    HashSet<String> dnsPrefetchedHosts;
    PAL::HysteresisActivity dnsPrefetchHystereris;
#if PLATFORM(WPE)
    // A PushServiceClient, which the data store owns.
    WebsiteDataStoreClient* pushService { nullptr };
#endif
};

WEBKIT_DEFINE_FINAL_TYPE(WebKitNetworkSession, webkit_network_session, G_TYPE_OBJECT, GObject)

static void webkitNetworkSessionGetProperty(GObject* object, guint propID, GValue* value, GParamSpec* paramSpec)
{
    WebKitNetworkSession* session = WEBKIT_NETWORK_SESSION(object);

    switch (propID) {
    case PROP_IS_EPHEMERAL:
        g_value_set_boolean(value, webkit_network_session_is_ephemeral(session));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, propID, paramSpec);
    }
}

static void webkitNetworkSessionSetProperty(GObject* object, guint propID, const GValue* value, GParamSpec* paramSpec)
{
    WebKitNetworkSession* session = WEBKIT_NETWORK_SESSION(object);

    switch (propID) {
    case PROP_DATA_DIRECTORY:
        session->priv->dataDirectory = UTF8CString::unsafeFromUTF8(g_value_get_string(value));
        break;
    case PROP_CACHE_DIRECTORY:
        session->priv->cacheDirectory = UTF8CString::unsafeFromUTF8(g_value_get_string(value));
        break;
    case PROP_IS_EPHEMERAL:
        if (g_value_get_boolean(value))
            session->priv->websiteDataManager = adoptGRef(WEBKIT_WEBSITE_DATA_MANAGER(g_object_new(WEBKIT_TYPE_WEBSITE_DATA_MANAGER, "is-ephemeral", TRUE, nullptr)));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, propID, paramSpec);
    }
}

static void webkitNetworkSessionConstructed(GObject* object)
{
    G_OBJECT_CLASS(webkit_network_session_parent_class)->constructed(object);

    WebKitNetworkSessionPrivate* priv = WEBKIT_NETWORK_SESSION(object)->priv;
    if (!priv->websiteDataManager) {
        priv->websiteDataManager = adoptGRef(webkitWebsiteDataManagerCreate(
            !priv->dataDirectory.isNull() ? WTF::move(priv->dataDirectory) : makeUTF8CString(WebsiteDataStore::defaultBaseDataDirectory()),
            !priv->cacheDirectory.isNull() ? WTF::move(priv->cacheDirectory) : makeUTF8CString(WebsiteDataStore::defaultBaseCacheDirectory()))
        );
    }

    priv->tlsErrorsPolicy = WEBKIT_TLS_ERRORS_POLICY_FAIL;
    webkitWebsiteDataManagerGetDataStore(priv->websiteDataManager.get()).setIgnoreTLSErrors(false);
}

static void webkit_network_session_class_init(WebKitNetworkSessionClass* sessionClass)
{
    webkitInitialize();

    GObjectClass* gObjectClass = G_OBJECT_CLASS(sessionClass);
    gObjectClass->get_property = webkitNetworkSessionGetProperty;
    gObjectClass->set_property = webkitNetworkSessionSetProperty;
    gObjectClass->constructed = webkitNetworkSessionConstructed;

    /**
     * WebKitNetworkSession:data-directory:
     *
     * The base data directory used to create the #WebKitWebsiteDataManager. If %NULL, a default location will be used.
     *
     * Since: 2.40
     */
    sObjProperties[PROP_DATA_DIRECTORY] =
        g_param_spec_string(
            "data-directory",
            nullptr, nullptr,
            nullptr,
            static_cast<GParamFlags>(WEBKIT_PARAM_WRITABLE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WebKitNetworkSession:cache-directory:
     *
     * The base caches directory used to create the #WebKitWebsiteDataManager. If %NULL, a default location will be used.
     *
     * Since: 2.40
     */
    sObjProperties[PROP_CACHE_DIRECTORY] =
        g_param_spec_string(
            "cache-directory",
            nullptr, nullptr,
            nullptr,
            static_cast<GParamFlags>(WEBKIT_PARAM_WRITABLE | G_PARAM_CONSTRUCT_ONLY));

    /**
     * WebKitNetworkSession:is-ephemeral:
     *
     * Whether to create an ephemeral #WebKitWebsiteDataManager for the session.
     *
     * Since: 2.40
     */
    sObjProperties[PROP_IS_EPHEMERAL] =
        g_param_spec_boolean(
            "is-ephemeral",
            nullptr, nullptr,
            FALSE,
            static_cast<GParamFlags>(WEBKIT_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY));

    g_object_class_install_properties(gObjectClass, N_PROPERTIES, sObjProperties.data());

    /**
     * WebKitNetworkSession::download-started:
     * @session: the #WebKitNetworkSession
     * @download: the #WebKitDownload associated with this event
     *
     * This signal is emitted when a new download request is made.
     *
     * Since: 2.40
     */
    signals[DOWNLOAD_STARTED] =
        g_signal_new("download-started",
            G_TYPE_FROM_CLASS(gObjectClass),
            G_SIGNAL_RUN_LAST,
            0, nullptr, nullptr,
            nullptr,
            G_TYPE_NONE, 1,
            WEBKIT_TYPE_DOWNLOAD);
}

void webkitNetworkSessionDownloadStarted(WebKitNetworkSession* session, WebKitDownload* download)
{
    g_signal_emit(session, signals[DOWNLOAD_STARTED], 0, download);
}

static gpointer createDefaultNetworkSession(gpointer)
{
    static GRefPtr<WebKitNetworkSession> session = adoptGRef(webkit_network_session_new(nullptr, nullptr));
    return session.get();
}

/**
 * webkit_network_session_get_default:
 *
 * Get the default network session.
 * The default network session is created using webkit_network_session_new() and passing
 * %NULL as data and cache directories.
 *
 * Returns: (transfer none): a #WebKitNetworkSession
 *
 * Since: 2.40
 */
WebKitNetworkSession* webkit_network_session_get_default()
{
    static GOnce onceInit = G_ONCE_INIT;
    return WEBKIT_NETWORK_SESSION(g_once(&onceInit, createDefaultNetworkSession, nullptr));
}

/**
 * webkit_network_session_new:
 * @data_directory: (nullable): a base directory for data, or %NULL
 * @cache_directory: (nullable): a base directory for caches, or %NULL
 *
 * Creates a new #WebKitNetworkSession with a persistent #WebKitWebsiteDataManager.
 * The parameters @data_directory and @cache_directory will be used as construct
 * properties of the #WebKitWebsiteDataManager of the network session. Note that if
 * %NULL is passed, the default directory will be passed to #WebKitWebsiteDataManager
 * so that webkit_website_data_manager_get_base_data_directory() and
 * webkit_website_data_manager_get_base_cache_directory() always return a value for
 * non-ephemeral sessions.
 *
 * It can be passed as the #WebKitWebView:network-session construct parameter
 * of a #WebKitWebView. A web view created without a network session uses the
 * one of its related view, if any, or the default one returned by
 * webkit_network_session_get_default().
 *
 * Returns: (transfer full): the newly created #WebKitNetworkSession
 *
 * Since: 2.40
 */
WebKitNetworkSession* webkit_network_session_new(const char* dataDirectory, const char* cacheDirectory)
{
    return WEBKIT_NETWORK_SESSION(g_object_new(WEBKIT_TYPE_NETWORK_SESSION, "data-directory", dataDirectory, "cache-directory", cacheDirectory, nullptr));
}

/**
 * webkit_network_session_new_ephemeral:
 *
 * Creates a new #WebKitNetworkSession with an ephemeral #WebKitWebsiteDataManager.
 *
 *
 * Returns: (transfer full): a new ephemeral #WebKitNetworkSession.
 *
 * Since: 2.40
 */
WebKitNetworkSession* webkit_network_session_new_ephemeral()
{
    return WEBKIT_NETWORK_SESSION(g_object_new(WEBKIT_TYPE_NETWORK_SESSION, "is-ephemeral", TRUE, nullptr));
}

/**
 * webkit_network_session_is_ephemeral:
 * @session: a #WebKitNetworkSession
 *
 * Get whether @session is ephemeral.
 * A #WebKitNetworkSession is ephemeral when its #WebKitWebsiteDataManager is ephemeral.
 * See #WebKitWebsiteDataManager:is-ephemeral for more details.
 *
 * Returns: %TRUE if @session is ephemeral, or %FALSE otherwise
 *
 * Since: 2.40
 */
gboolean webkit_network_session_is_ephemeral(WebKitNetworkSession* session)
{
    g_return_val_if_fail(WEBKIT_IS_NETWORK_SESSION(session), FALSE);

    return webkit_website_data_manager_is_ephemeral(session->priv->websiteDataManager.get());
}

/**
 * webkit_network_session_get_website_data_manager:
 * @session: a #WebKitNetworkSession
 *
 * Get the #WebKitWebsiteDataManager of @session.
 *
 * Returns: (transfer none): a #WebKitWebsiteDataManager
 *
 * Since: 2.40
 */
WebKitWebsiteDataManager* webkit_network_session_get_website_data_manager(WebKitNetworkSession* session)
{
    g_return_val_if_fail(WEBKIT_IS_NETWORK_SESSION(session), nullptr);

    return session->priv->websiteDataManager.get();
}

/**
 * webkit_network_session_get_cookie_manager:
 * @session: a #WebKitNetworkSession
 *
 * Get the #WebKitCookieManager of @session.
 *
 * Returns: (transfer none): a #WebKitCookieManager
 *
 * Since: 2.40
 */
WebKitCookieManager* webkit_network_session_get_cookie_manager(WebKitNetworkSession* session)
{
    g_return_val_if_fail(WEBKIT_IS_NETWORK_SESSION(session), nullptr);

    if (!session->priv->cookieManager)
        session->priv->cookieManager = adoptGRef(webkitCookieManagerCreate(session->priv->websiteDataManager.get()));

    return session->priv->cookieManager.get();
}

/**
 * webkit_network_session_set_itp_enabled:
 * @session: a #WebKitNetworkSession
 * @enabled: value to set
 *
 * Enable or disable Intelligent Tracking Prevention (ITP).
 *
 * When ITP is enabled resource load statistics
 * are collected and used to decide whether to allow or block third-party cookies and prevent user tracking.
 * Note that while ITP is enabled the accept policy %WEBKIT_COOKIE_POLICY_ACCEPT_NO_THIRD_PARTY is ignored and
 * %WEBKIT_COOKIE_POLICY_ACCEPT_ALWAYS is used instead. See also webkit_cookie_manager_set_accept_policy().
 *
 * Since: 2.40
 */
void webkit_network_session_set_itp_enabled(WebKitNetworkSession* session, gboolean enabled)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));

    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    websiteDataStore->setTrackingPreventionEnabled(enabled);
}

/**
 * webkit_network_session_get_itp_enabled:
 * @session: a #WebKitNetworkSession
 *
 * Get whether Intelligent Tracking Prevention (ITP) is enabled or not.
 *
 * Returns: %TRUE if ITP is enabled, or %FALSE otherwise.
 *
 * Since: 2.40
 */
gboolean webkit_network_session_get_itp_enabled(WebKitNetworkSession* session)
{
    g_return_val_if_fail(WEBKIT_IS_NETWORK_SESSION(session), FALSE);

    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    return websiteDataStore->trackingPreventionEnabled();
}

/**
 * webkit_network_session_set_persistent_credential_storage_enabled:
 * @session: a #WebKitNetworkSession
 * @enabled: value to set
 *
 * Enable or disable persistent credential storage.
 *
 * When enabled, which is the default for
 * non-ephemeral sessions, the network process will try to read and write HTTP authentication
 * credentials from persistent storage.
 *
 * Since: 2.40
 */
void webkit_network_session_set_persistent_credential_storage_enabled(WebKitNetworkSession* session, gboolean enabled)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));

    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    websiteDataStore->setPersistentCredentialStorageEnabled(enabled);
}

/**
 * webkit_network_session_get_persistent_credential_storage_enabled:
 * @session: a #WebKitNetworkSession
 *
 * Get whether persistent credential storage is enabled or not.
 *
 * See also webkit_network_session_set_persistent_credential_storage_enabled().
 *
 * Returns: %TRUE if persistent credential storage is enabled, or %FALSE otherwise.
 *
 * Since: 2.40
 */
gboolean webkit_network_session_get_persistent_credential_storage_enabled(WebKitNetworkSession* session)
{
    g_return_val_if_fail(WEBKIT_IS_NETWORK_SESSION(session), FALSE);

    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    return websiteDataStore->persistentCredentialStorageEnabled();
}

/**
 * webkit_network_session_set_tls_errors_policy:
 * @session: a #WebKitNetworkSession
 * @policy: a #WebKitTLSErrorsPolicy
 *
 * Set the TLS errors policy of @session as @policy.
 *
 * Since: 2.40
 */
void webkit_network_session_set_tls_errors_policy(WebKitNetworkSession* session, WebKitTLSErrorsPolicy policy)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));

    if (session->priv->tlsErrorsPolicy == policy)
        return;

    session->priv->tlsErrorsPolicy = policy;
    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    websiteDataStore->setIgnoreTLSErrors(policy == WEBKIT_TLS_ERRORS_POLICY_IGNORE);
}

/**
 * webkit_network_session_get_tls_errors_policy:
 * @session: a #WebKitNetworkSession
 *
 * Get the TLS errors policy of @session.
 *
 * Returns: a #WebKitTLSErrorsPolicy
 *
 * Since: 2.40
 */
WebKitTLSErrorsPolicy webkit_network_session_get_tls_errors_policy(WebKitNetworkSession* session)
{
    g_return_val_if_fail(WEBKIT_IS_NETWORK_SESSION(session), WEBKIT_TLS_ERRORS_POLICY_FAIL);

    return session->priv->tlsErrorsPolicy;
}

/**
 * webkit_network_session_allow_tls_certificate_for_host:
 * @session: a #WebKitNetworkSession
 * @certificate: a #GTlsCertificate
 * @host: the host for which a certificate is to be allowed
 *
 * Ignore further TLS errors on the @host for @certificate.
 *
 * If @host is an IPv6 address, it should not be surrounded by brackets. This
 * expectation matches g_uri_get_host().
 *
 * Since: 2.40
 */
void webkit_network_session_allow_tls_certificate_for_host(WebKitNetworkSession* session, GTlsCertificate* certificate, const char* host)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));
    g_return_if_fail(G_IS_TLS_CERTIFICATE(certificate));
    g_return_if_fail(host);

    auto certificateInfo = WebCore::CertificateInfo(certificate, static_cast<GTlsCertificateFlags>(0));
    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    websiteDataStore->allowSpecificHTTPSCertificateForHost(certificateInfo, String::fromUTF8(host));
}

/**
 * webkit_network_session_set_proxy_settings:
 * @session: a #WebKitNetworkSession
 * @proxy_mode: a #WebKitNetworkProxyMode
 * @proxy_settings: (allow-none): a #WebKitNetworkProxySettings, or %NULL
 *
 * Set the network proxy settings to be used by connections started in @session.
 *
 * By default %WEBKIT_NETWORK_PROXY_MODE_DEFAULT is used, which means that the
 * system settings will be used (g_proxy_resolver_get_default()).
 * If you want to override the system default settings, you can either use
 * %WEBKIT_NETWORK_PROXY_MODE_NO_PROXY to make sure no proxies are used at all,
 * or %WEBKIT_NETWORK_PROXY_MODE_CUSTOM to provide your own proxy settings.
 * When @proxy_mode is %WEBKIT_NETWORK_PROXY_MODE_CUSTOM @proxy_settings must be
 * a valid #WebKitNetworkProxySettings; otherwise, @proxy_settings must be %NULL.
 *
 * Since: 2.40
 */
void webkit_network_session_set_proxy_settings(WebKitNetworkSession* session, WebKitNetworkProxyMode proxyMode, WebKitNetworkProxySettings* proxySettings)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));
    g_return_if_fail((proxyMode != WEBKIT_NETWORK_PROXY_MODE_CUSTOM && !proxySettings) || (proxyMode == WEBKIT_NETWORK_PROXY_MODE_CUSTOM && proxySettings));

    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    switch (proxyMode) {
    case WEBKIT_NETWORK_PROXY_MODE_DEFAULT:
        websiteDataStore->setNetworkProxySettings({ });
        break;
    case WEBKIT_NETWORK_PROXY_MODE_NO_PROXY:
        websiteDataStore->setNetworkProxySettings(WebCore::SoupNetworkProxySettings(WebCore::SoupNetworkProxySettings::Mode::NoProxy));
        break;
    case WEBKIT_NETWORK_PROXY_MODE_CUSTOM:
        auto settings = webkitNetworkProxySettingsGetNetworkProxySettings(proxySettings);
        if (settings.isEmpty()) {
            g_warning("Invalid attempt to set custom network proxy settings with an empty WebKitNetworkProxySettings. Use "
                "WEBKIT_NETWORK_PROXY_MODE_NO_PROXY to not use any proxy or WEBKIT_NETWORK_PROXY_MODE_DEFAULT to use the default system settings");
        } else
            websiteDataStore->setNetworkProxySettings(WTF::move(settings));
        break;
    }
}

/**
 * webkit_network_session_set_memory_pressure_settings:
 * @settings: a WebKitMemoryPressureSettings.
 *
 * Sets @settings as the #WebKitMemoryPressureSettings.
 *
 * Sets @settings as the #WebKitMemoryPressureSettings to be used by the network
 * process created by any instance of #WebKitNetworkSession after this function
 * is called.
 *
 * Be sure to call this function before creating any #WebKitNetworkSession.
 *
 * The periodic check for used memory is disabled by default on network processes. This will
 * be enabled only if custom settings have been set using this function. After that, in order
 * to remove the custom settings and disable the periodic check, this function must be called
 * passing %NULL as the value of @settings.
 *
 * Since: 2.40
 */
void webkit_network_session_set_memory_pressure_settings(WebKitMemoryPressureSettings* settings)
{
    std::optional<MemoryPressureHandler::Configuration> config = settings ? std::make_optional(webkitMemoryPressureSettingsGetMemoryPressureHandlerConfiguration(settings)) : std::nullopt;
    WebProcessPool::setNetworkProcessMemoryPressureHandlerConfiguration(config);
}

/**
 * webkit_network_session_get_itp_summary:
 * @session: a #WebKitNetworkSession
 * @cancellable: (allow-none): a #GCancellable or %NULL to ignore
 * @callback: (scope async): a #GAsyncReadyCallback to call when the request is satisfied
 * @user_data: the data to pass to callback function
 *
 * Asynchronously get the list of #WebKitITPThirdParty seen for @session.
 *
 * Every #WebKitITPThirdParty
 * contains the list of #WebKitITPFirstParty under which it has been seen.
 *
 * When the operation is finished, @callback will be called. You can then call
 * webkit_network_session_get_itp_summary_finish() to get the result of the operation.
 *
 * Since: 2.40
 */
void webkit_network_session_get_itp_summary(WebKitNetworkSession* session, GCancellable* cancellable, GAsyncReadyCallback callback, gpointer userData)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));

    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    GRefPtr<GTask> task = adoptGRef(g_task_new(session, cancellable, callback, userData));
    websiteDataStore->getResourceLoadStatisticsDataSummary([task = WTF::move(task)](Vector<ITPThirdPartyData>&& thirdPartyList) {
        GList* result = nullptr;
        while (!thirdPartyList.isEmpty())
            result = g_list_prepend(result, webkitITPThirdPartyCreate(thirdPartyList.takeLast()));
        g_task_return_pointer(task.get(), result, [](gpointer data) {
            g_list_free_full(static_cast<GList*>(data), reinterpret_cast<GDestroyNotify>(webkit_itp_third_party_unref));
        });
    });
}

/**
 * webkit_network_session_get_itp_summary_finish:
 * @session: a #WebKitNetworkSession
 * @result: a #GAsyncResult
 * @error: return location for error or %NULL to ignore
 *
 * Finish an asynchronous operation started with webkit_network_session_get_itp_summary().
 *
 * Returns: (transfer full) (element-type WebKitITPThirdParty): a #GList of #WebKitITPThirdParty.
 *    You must free the #GList with g_list_free() and unref the #WebKitITPThirdParty objects with
 *    webkit_itp_third_party_unref() when you're done with them.
 *
 * Since: 2.40
 */
GList* webkit_network_session_get_itp_summary_finish(WebKitNetworkSession* session, GAsyncResult* result, GError** error)
{
    g_return_val_if_fail(WEBKIT_IS_NETWORK_SESSION(session), nullptr);
    g_return_val_if_fail(g_task_is_valid(result, session), nullptr);

    return static_cast<GList*>(g_task_propagate_pointer(G_TASK(result), error));
}

/**
 * webkit_network_session_prefetch_dns:
 * @session: a #WebKitNetworkSession
 * @hostname: a hostname to be resolved
 *
 * Resolve the domain name of the given @hostname in advance, so that if a URI
 * of @hostname is requested the load will be performed more quickly.
 *
 * Since: 2.40
 */
void webkit_network_session_prefetch_dns(WebKitNetworkSession* session, const char* hostname)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));
    g_return_if_fail(hostname);

    if (session->priv->dnsPrefetchedHosts.add(String::fromUTF8(hostname)).isNewEntry) {
        Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
        websiteDataStore->networkProcess().send(Messages::NetworkProcess::PrefetchDNS(String::fromUTF8(hostname)), 0);
    }
    session->priv->dnsPrefetchHystereris.impulse();
}

/**
 * webkit_network_session_download_uri:
 * @session: a #WebKitNetworkSession
 * @uri: the URI to download
 *
 * Requests downloading of the specified URI string.
 *
 * The download operation will not be associated with any #WebKitWebView,
 * if you are interested in starting a download from a particular #WebKitWebView use
 * webkit_web_view_download_uri() instead.
 *
 * Returns: (transfer full): a new #WebKitDownload representing
 *    the download operation.
 *
 * Since: 2.40
 */
WebKitDownload* webkit_network_session_download_uri(WebKitNetworkSession* session, const char* uri)
{
    g_return_val_if_fail(WEBKIT_IS_NETWORK_SESSION(session), nullptr);
    g_return_val_if_fail(uri, nullptr);

    WebCore::ResourceRequest request(String::fromUTF8(uri));
    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    auto downloadProxy = websiteDataStore->createDownloadProxy(adoptRef(*new API::DownloadClient), request, nullptr, { });
    auto download = webkitDownloadCreate(downloadProxy);
    downloadProxy->setDidStartCallback([session = GRefPtr<WebKitNetworkSession> { session }, download = download.get()](auto* downloadProxy) {
        if (!downloadProxy)
            return;

        webkitDownloadStarted(download);
        webkitNetworkSessionDownloadStarted(session.get(), download);
    });
    websiteDataStore->download(downloadProxy, { });
    return download.leakRef();
}

#if PLATFORM(WPE)
static String notificationToJSON(const WebCore::NotificationData& notification)
{
    auto object = JSON::Object::create();
    object->setString("id"_s, notification.notificationID.toString());
    object->setString("title"_s, notification.title.impl());
    object->setString("body"_s, notification.body.impl());
    object->setString("icon"_s, notification.iconURL.impl());
    object->setString("tag"_s, notification.tag.impl());
    object->setString("language"_s, notification.language.impl());
    object->setInteger("direction"_s, static_cast<int>(notification.direction));
    object->setString("origin"_s, notification.originString.impl());
    object->setString("scope"_s, notification.serviceWorkerRegistrationURL.string());
    object->setString("url"_s, notification.navigateURL.string());
    object->setDouble("time"_s, notification.creationTime.secondsSinceEpoch().milliseconds());
    object->setString("data"_s, base64EncodeToString(notification.data));
    if (notification.silent)
        object->setBoolean("silent"_s, *notification.silent);
    return object->toJSONString();
}

static std::optional<WebCore::NotificationData> notificationFromJSON(const JSON::Object& object, PAL::SessionID sessionID)
{
    auto identifier = WTF::UUID::parse(String { object.getString("id"_s) });
    URL scope { object.getString("scope"_s) };
    if (!identifier || !scope.isValid())
        return std::nullopt;

    WebCore::NotificationData notification;
    notification.notificationID = *identifier;
    notification.title = object.getString("title"_s);
    notification.body = object.getString("body"_s);
    notification.iconURL = object.getString("icon"_s);
    notification.tag = object.getString("tag"_s);
    notification.language = object.getString("language"_s);
    switch (object.getInteger("direction"_s).value_or(0)) {
    case 1:
        notification.direction = WebCore::NotificationDirection::Ltr;
        break;
    case 2:
        notification.direction = WebCore::NotificationDirection::Rtl;
        break;
    }
    notification.originString = object.getString("origin"_s);
    notification.serviceWorkerRegistrationURL = WTF::move(scope);
    notification.navigateURL = URL { object.getString("url"_s) };
    notification.sourceSession = sessionID;
    notification.creationTime = WallTime::fromRawSeconds(object.getDouble("time"_s).value_or(0) / 1000);
    if (auto data = base64Decode(String { object.getString("data"_s) }))
        notification.data = WTF::move(*data);
    notification.silent = object.getBoolean("silent"_s);
    return notification;
}

class PushServiceClient final : public WebsiteDataStoreClient {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(PushServiceClient);
public:
    PushServiceClient(WebKitNetworkSession* session, WebKitPushServiceCallback callback, gpointer userData, GDestroyNotify destroyData)
        : m_session(session)
        , m_callback(callback)
        , m_userData(userData)
        , m_destroyData(destroyData)
    {
    }

    ~PushServiceClient()
    {
        for (auto& request : std::exchange(m_requests, { }).values())
            request(nullptr);
        if (m_destroyData)
            m_destroyData(m_userData);
    }

    void complete(uint64_t identifier, RefPtr<JSON::Value>&& answer)
    {
        if (auto request = m_requests.take(identifier))
            request(WTF::move(answer));
    }

    void setPermissions(HashMap<String, bool>&& permissions) { m_permissions = WTF::move(permissions); }
    HashMap<String, bool> notificationPermissions() final { return m_permissions; }

private:
    using Request = CompletionHandler<void(RefPtr<JSON::Value>&&)>;

    void ask(const char* operation, const String& details, Request&& request)
    {
        auto identifier = ++m_lastRequest;
        m_requests.add(identifier, WTF::move(request));
        m_callback(m_session, operation, makeUTF8CString(details).legacyCStringPointer(), identifier, m_userData);
    }

    void tell(const char* operation, const String& details)
    {
        m_callback(m_session, operation, makeUTF8CString(details).legacyCStringPointer(), 0, m_userData);
    }

    static String scopeToJSON(const URL& scope)
    {
        auto object = JSON::Object::create();
        object->setString("scope"_s, scope.string());
        return object->toJSONString();
    }

    static std::optional<WebCore::PushSubscriptionData> subscriptionFromJSON(const JSON::Value* answer)
    {
        RefPtr object = answer ? answer->asObject() : nullptr;
        if (!object)
            return std::nullopt;
        String endpoint = object->getString("endpoint"_s);
        auto serverKey = base64URLDecode(String { object->getString("applicationServerKey"_s) });
        auto publicKey = base64URLDecode(String { object->getString("p256dh"_s) });
        auto secret = base64URLDecode(String { object->getString("auth"_s) });
        if (endpoint.isEmpty() || !serverKey || !publicKey || !secret)
            return std::nullopt;
        return WebCore::PushSubscriptionData { WebCore::PushSubscriptionIdentifier::generate(), WTF::move(endpoint), std::nullopt, WTF::move(*serverKey), WTF::move(*publicKey), WTF::move(*secret) };
    }

    void subscribeToPushService(const URL& scope, Vector<uint8_t>&& applicationServerKey, CompletionHandler<void(std::expected<WebCore::PushSubscriptionData, WebCore::ExceptionData>&&)>&& completionHandler) final
    {
        auto object = JSON::Object::create();
        object->setString("scope"_s, scope.string());
        object->setString("applicationServerKey"_s, base64URLEncodeToString(applicationServerKey));
        ask("subscribe", object->toJSONString(), [completionHandler = WTF::move(completionHandler)](RefPtr<JSON::Value>&& answer) mutable {
            if (auto subscription = subscriptionFromJSON(answer.get())) {
                completionHandler(WTF::move(*subscription));
                return;
            }
            RefPtr object = answer ? answer->asObject() : nullptr;
            String message;
            if (object)
                message = object->getString("error"_s);
            if (message.isEmpty())
                message = "Registration failed - push service error"_s;
            auto code = object && object->getBoolean("denied"_s).value_or(false) ? WebCore::ExceptionCode::NotAllowedError : WebCore::ExceptionCode::AbortError;
            completionHandler(makeUnexpected(WebCore::ExceptionData { code, WTF::move(message) }));
        });
    }

    void unsubscribeFromPushService(const URL& scope, CompletionHandler<void(bool)>&& completionHandler) final
    {
        ask("unsubscribe", scopeToJSON(scope), [completionHandler = WTF::move(completionHandler)](RefPtr<JSON::Value>&& answer) mutable {
            completionHandler(answer && answer->asBoolean().value_or(false));
        });
    }

    void getPushSubscription(const URL& scope, CompletionHandler<void(std::optional<WebCore::PushSubscriptionData>&&)>&& completionHandler) final
    {
        ask("subscription", scopeToJSON(scope), [completionHandler = WTF::move(completionHandler)](RefPtr<JSON::Value>&& answer) mutable {
            completionHandler(subscriptionFromJSON(answer.get()));
        });
    }

    bool showNotification(const WebCore::NotificationData& notification) final
    {
        tell("show", notificationToJSON(notification));
        return true;
    }

    bool cancelNotification(const WTF::UUID& identifier) final
    {
        auto object = JSON::Object::create();
        object->setString("id"_s, identifier.toString());
        tell("close", object->toJSONString());
        return true;
    }

    bool hasGetDisplayedNotifications() const final { return true; }

    void getDisplayedNotifications(const WebCore::SecurityOriginData& origin, CompletionHandler<void(Vector<WebCore::NotificationData>&&)>&& completionHandler) final
    {
        auto object = JSON::Object::create();
        object->setString("origin"_s, origin.toString().impl());
        auto sessionID = webkitWebsiteDataManagerGetDataStore(m_session->priv->websiteDataManager.get()).sessionID();
        ask("notifications", object->toJSONString(), [sessionID, completionHandler = WTF::move(completionHandler)](RefPtr<JSON::Value>&& answer) mutable {
            Vector<WebCore::NotificationData> notifications;
            if (RefPtr array = answer ? answer->asArray() : nullptr) {
                for (size_t i = 0; i < array->length(); ++i) {
                    if (RefPtr object = array->get(i)->asObject()) {
                        if (auto notification = notificationFromJSON(*object, sessionID))
                            notifications.append(WTF::move(*notification));
                    }
                }
            }
            completionHandler(WTF::move(notifications));
        });
    }

    void openWindowFromServiceWorker(const String& url, const WebCore::SecurityOriginData& origin, CompletionHandler<void(WebPageProxy*)>&& completionHandler) final
    {
        auto object = JSON::Object::create();
        object->setString("url"_s, url.impl());
        object->setString("origin"_s, origin.toString().impl());
        tell("open", object->toJSONString());
        completionHandler(nullptr);
    }

    WebKitNetworkSession* m_session;
    WebKitPushServiceCallback m_callback;
    gpointer m_userData;
    GDestroyNotify m_destroyData;
    HashMap<uint64_t, Request> m_requests;
    uint64_t m_lastRequest { 0 };
    HashMap<String, bool> m_permissions;
};

/**
 * webkit_network_session_set_push_service:
 * @session: a #WebKitNetworkSession
 * @callback: (nullable) (scope notified): what carries out the operations
 * @user_data: the data to pass to @callback
 * @destroy_data: (nullable): what frees @user_data
 *
 * Let the sites of @session subscribe to the push messages of a push service, which the application
 * talks to, and show notifications by their service workers. @callback is called for these operations:
 *
 * "subscribe" with "scope" and "applicationServerKey": the answer has "endpoint", "applicationServerKey",
 * "p256dh" and "auth", or "error" and maybe "denied".
 * "subscription" with "scope": the answer is that of "subscribe", or null if there is none.
 * "unsubscribe" with "scope": the answer is true if there was a subscription.
 * "notifications" with "origin": the answer is an array of what "show" told and is still shown.
 * "show" with "id", "title", "body", "icon", "tag", "scope" and more, which the application keeps for
 * webkit_network_session_process_notification_event(). One that has the tag of another one of its scope replaces it.
 * "close" with "id".
 * "open" with "url": a service worker opens a window.
 *
 * All binary data are in the URL-safe variant of Base64.
 */
void webkit_network_session_set_push_service(WebKitNetworkSession* session, WebKitPushServiceCallback callback, gpointer userData, GDestroyNotify destroyData)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));

    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    session->priv->pushService = nullptr;
    if (!callback) {
        websiteDataStore->setClient(makeUniqueRef<WebsiteDataStoreClient>());
        return;
    }
    auto client = makeUniqueRef<PushServiceClient>(session, callback, userData, destroyData);
    session->priv->pushService = client.ptr();
    websiteDataStore->setClient(WTF::move(client));
}

/**
 * webkit_network_session_complete_push_request:
 * @session: a #WebKitNetworkSession
 * @request: the request that the #WebKitPushServiceCallback got
 * @answer: (nullable): the answer in JSON, or %NULL if there is none
 *
 * Answer an operation of the push service.
 */
void webkit_network_session_complete_push_request(WebKitNetworkSession* session, guint64 request, const gchar* answer)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));

    if (session->priv->pushService && request)
        static_cast<PushServiceClient*>(session->priv->pushService)->complete(request, answer ? JSON::Value::parseJSON(String::fromUTF8(answer)) : nullptr);
}

/**
 * webkit_network_session_set_notification_permissions:
 * @session: a #WebKitNetworkSession that has a push service
 * @allowed_origins: (array zero-terminated=1): origins like "https://example.com"
 * @denied_origins: (array zero-terminated=1): origins like "https://example.com"
 *
 * Set which sites may show notifications and subscribe to push messages. This holds for the pages
 * that are open, too.
 */
void webkit_network_session_set_notification_permissions(WebKitNetworkSession* session, const gchar* const* allowedOrigins, const gchar* const* deniedOrigins)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));
    if (!session->priv->pushService)
        return;

    HashMap<String, bool> permissions;
    auto add = [&](const gchar* const* origins, bool allowed) {
        for (unsigned i = 0; origins && origins[i]; ++i) {
            auto origin = WebCore::SecurityOriginData::fromURL(URL { String::fromUTF8(origins[i]).impl() }).toString();
            if (!origin.isEmpty())
                permissions.set(origin, allowed);
        }
    };
    add(allowedOrigins, true);
    add(deniedOrigins, false);

    auto* pushService = static_cast<PushServiceClient*>(session->priv->pushService);
    Vector<String> removed;
    for (auto& origin : pushService->notificationPermissions().keys()) {
        if (!permissions.contains(origin))
            removed.append(origin);
    }
    pushService->setPermissions(HashMap { permissions });

    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    for (Ref pool : WebProcessPool::allProcessPools()) {
        for (Ref process : borrow(pool->processes()).get()) {
            if (process->isDummyProcessProxy() || process->websiteDataStore() != websiteDataStore.ptr())
                continue;
            for (auto& [origin, allowed] : permissions)
                process->send(Messages::WebNotificationManager::DidUpdateNotificationDecision(origin, allowed), 0);
            if (!removed.isEmpty())
                process->send(Messages::WebNotificationManager::DidRemoveNotificationDecisions(removed), 0);
        }
    }
}

/**
 * webkit_network_session_process_push_message:
 * @session: a #WebKitNetworkSession that has a push service
 * @scope: the scope of the subscription that the message is for
 * @message: (nullable): the decrypted message, or %NULL if it had none
 * @cancellable: (nullable): a #GCancellable or %NULL to ignore
 * @callback: (scope async): a #GAsyncReadyCallback to call when the service worker is done
 * @user_data: the data to pass to @callback
 *
 * Give a push message to the service worker of @scope, which starts for it. It needs no page.
 * Sites that may not show notifications get none.
 */
void webkit_network_session_process_push_message(WebKitNetworkSession* session, const gchar* scope, GBytes* message, GCancellable* cancellable, GAsyncReadyCallback callback, gpointer userData)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));
    g_return_if_fail(scope);

    GRefPtr<GTask> task = adoptGRef(g_task_new(session, cancellable, callback, userData));
    URL scopeURL { String::fromUTF8(scope).impl() };
    auto* pushService = static_cast<PushServiceClient*>(session->priv->pushService);
    if (!pushService || !pushService->notificationPermissions().get(WebCore::SecurityOriginData::fromURL(scopeURL).toString())) {
        g_task_return_boolean(task.get(), FALSE);
        return;
    }

    std::optional<Vector<uint8_t>> data;
    if (message) {
        gsize size;
        const auto* bytes = static_cast<const uint8_t*>(g_bytes_get_data(message, &size));
        data = Vector<uint8_t>(unsafeMakeSpan(bytes, size));
    }
    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    websiteDataStore->processPushMessage(WebPushMessage { WTF::move(data), { }, WTF::move(scopeURL), std::nullopt }, [task = WTF::move(task)](bool handled) {
        g_task_return_boolean(task.get(), handled);
    });
}

/**
 * webkit_network_session_process_push_message_finish:
 * @session: a #WebKitNetworkSession
 * @result: a #GAsyncResult
 * @error: return location for error or %NULL to ignore
 *
 * Finish an asynchronous operation started with webkit_network_session_process_push_message().
 *
 * Returns: %TRUE if the service worker took the message.
 */
gboolean webkit_network_session_process_push_message_finish(WebKitNetworkSession* session, GAsyncResult* result, GError** error)
{
    g_return_val_if_fail(g_task_is_valid(result, session), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * webkit_network_session_process_notification_event:
 * @session: a #WebKitNetworkSession that has a push service
 * @notification: what the "show" operation of the push service told
 * @clicked: %TRUE if the user clicked the notification, or %FALSE if they closed it
 * @cancellable: (nullable): a #GCancellable or %NULL to ignore
 * @callback: (scope async): a #GAsyncReadyCallback to call when the service worker is done
 * @user_data: the data to pass to @callback
 *
 * Tell the service worker that showed a notification what the user did with it.
 */
void webkit_network_session_process_notification_event(WebKitNetworkSession* session, const gchar* notification, gboolean clicked, GCancellable* cancellable, GAsyncReadyCallback callback, gpointer userData)
{
    g_return_if_fail(WEBKIT_IS_NETWORK_SESSION(session));
    g_return_if_fail(notification);

    GRefPtr<GTask> task = adoptGRef(g_task_new(session, cancellable, callback, userData));
    Ref websiteDataStore = webkitWebsiteDataManagerGetDataStore(session->priv->websiteDataManager.get());
    RefPtr value = JSON::Value::parseJSON(String::fromUTF8(notification));
    RefPtr object = value ? value->asObject() : nullptr;
    auto data = object ? notificationFromJSON(*object, websiteDataStore->sessionID()) : std::nullopt;
    if (!data) {
        g_task_return_boolean(task.get(), FALSE);
        return;
    }
    websiteDataStore->networkProcess().processNotificationEvent(*data, clicked ? WebCore::NotificationEventType::Click : WebCore::NotificationEventType::Close, [task = WTF::move(task)](bool handled) {
        g_task_return_boolean(task.get(), handled);
    });
}

/**
 * webkit_network_session_process_notification_event_finish:
 * @session: a #WebKitNetworkSession
 * @result: a #GAsyncResult
 * @error: return location for error or %NULL to ignore
 *
 * Finish an asynchronous operation started with webkit_network_session_process_notification_event().
 *
 * Returns: %TRUE if the service worker took the event.
 */
gboolean webkit_network_session_process_notification_event_finish(WebKitNetworkSession* session, GAsyncResult* result, GError** error)
{
    g_return_val_if_fail(g_task_is_valid(result, session), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}
#endif // PLATFORM(WPE)

#endif // ENABLE(2022_GLIB_API)
