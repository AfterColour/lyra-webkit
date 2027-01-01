set(WebKit_OUTPUT_NAME WebKit2)
set(WebProcess_OUTPUT_NAME WebKitWebProcess)
set(NetworkProcess_OUTPUT_NAME WebKitNetworkProcess)
set(GPUProcess_OUTPUT_NAME WebKitGPUProcess)

include(Headers.cmake)
include(Platform/Curl.cmake)
include(Platform/WC.cmake)

list(APPEND WebKit_SOURCES
    # Lyra: Web Audio output through the GPU process, and the content blocker store (as on GTK).
    GPUProcess/media/RemoteAudioDestinationManager.cpp
    UIProcess/API/glib/APIContentRuleListStoreGLib.cpp

    GPUProcess/media/win/RemoteMediaPlayerProxyWin.cpp

    GPUProcess/win/GPUProcessMainWin.cpp
    GPUProcess/win/GPUProcessWin.cpp

    NetworkProcess/NetworkDataTaskDataURL.cpp

    NetworkProcess/Classifier/WebResourceLoadStatisticsStore.cpp

    Platform/Module.cpp

    Platform/IPC/win/ConnectionWin.cpp
    Platform/IPC/win/IPCSemaphoreWin.cpp

    Platform/classifier/ResourceLoadStatisticsClassifier.cpp

    Platform/win/LoggingWin.cpp
    Platform/win/ModuleWin.cpp

    Shared/win/AuxiliaryProcessMainWin.cpp
    Shared/win/NativeWebKeyboardEventWin.cpp
    Shared/win/NativeWebMouseEventWin.cpp
    Shared/win/NativeWebTouchEventWin.cpp
    Shared/win/NativeWebWheelEventWin.cpp
    Shared/win/WebEventFactory.cpp

    UIProcess/API/C/win/WKView.cpp

    UIProcess/Automation/win/WebAutomationSessionWin.cpp

    UIProcess/DefaultUndoController.cpp
    UIProcess/LegacySessionStateCodingNone.cpp
    UIProcess/WebGrammarDetail.cpp
    UIProcess/WebMemoryPressureHandler.cpp

    UIProcess/CoordinatedGraphics/DrawingAreaProxyCoordinatedGraphics.cpp

    UIProcess/Inspector/win/InspectorResourceURLSchemeHandler.cpp
    UIProcess/Inspector/win/WebInspectorUIProxyWin.cpp

    UIProcess/Launcher/win/CrashWatcherWin.cpp
    UIProcess/Launcher/win/ProcessLauncherWin.cpp

    UIProcess/WebsiteData/win/WebsiteDataStoreWin.cpp

    UIProcess/Gamepad/win/UIGamepadProviderWin.cpp

    UIProcess/win/AutomationClientWin.cpp
    UIProcess/win/AutomationSessionClientWin.cpp
    UIProcess/win/PageClientImpl.cpp
    UIProcess/win/PickerWindowWin.cpp
    UIProcess/win/TextCheckerWin.cpp
    UIProcess/win/WebColorPickerWin.cpp
    UIProcess/win/WebContextMenuProxyWin.cpp
    UIProcess/win/WebDataListSuggestionsDropdownWin.cpp
    UIProcess/win/WebDateTimePickerWin.cpp
    UIProcess/win/WebPageProxyWin.cpp
    UIProcess/win/WebPasteboardProxyWin.cpp
    UIProcess/win/WebPopupMenuProxyWin.cpp
    UIProcess/win/WebProcessPoolWin.cpp
    UIProcess/win/WebView.cpp

    WebProcess/GPU/media/win/VideoLayerRemoteWin.cpp

    WebProcess/InjectedBundle/win/InjectedBundleWin.cpp

    WebProcess/Inspector/win/RemoteWebInspectorUIWin.cpp
    WebProcess/Inspector/win/WebInspectorUIWin.cpp

    WebProcess/MediaCache/WebMediaKeyStorageManager.cpp

    WebProcess/WebCoreSupport/win/WebPopupMenuWin.cpp

    WebProcess/WebPage/CoordinatedGraphics/DrawingAreaCoordinatedGraphics.cpp

    WebProcess/WebPage/win/WebPageWin.cpp

    WebProcess/FileAPI/RemoteUserFileProvider.cpp

    WebProcess/win/WebProcessMainWin.cpp
    WebProcess/win/WebProcessWin.cpp

    win/WebKitDLL.cpp
)

list(APPEND WebKit_SERIALIZATION_IN_FILES
    Shared/win/WTFArgumentCodersWin.serialization.in
)

list(APPEND WebKit_PRIVATE_INCLUDE_DIRECTORIES
    "${WEBKIT_DIR}/Platform/IPC/win"
    "${WEBKIT_DIR}/Platform/classifier"
    "${WEBKIT_DIR}/Platform/generic"
    "${WEBKIT_DIR}/Shared/API/c/win"
    "${WEBKIT_DIR}/Shared/win"
    "${WEBKIT_DIR}/UIProcess/API/C/win"
    "${WEBKIT_DIR}/UIProcess/API/cpp/win"
    "${WEBKIT_DIR}/UIProcess/API/win"
    "${WEBKIT_DIR}/UIProcess/CoordinatedGraphics"
    "${WEBKIT_DIR}/UIProcess/Inspector/socket"
    "${WEBKIT_DIR}/UIProcess/Inspector/win"
    "${WEBKIT_DIR}/UIProcess/Plugins/win"
    "${WEBKIT_DIR}/UIProcess/win"
    "${WEBKIT_DIR}/WebProcess/InjectedBundle/API/win"
    "${WEBKIT_DIR}/WebProcess/InjectedBundle/API/win/DOM"
    "${WEBKIT_DIR}/WebProcess/Inspector/win"
    "${WEBKIT_DIR}/WebProcess/WebCoreSupport/win"
    "${WEBKIT_DIR}/WebProcess/WebPage/CoordinatedGraphics"
    "${WEBKIT_DIR}/WebProcess/WebPage/win"
    "${WEBKIT_DIR}/win"
)

list(APPEND WebKit_PUBLIC_FRAMEWORK_HEADERS
    Shared/API/c/win/WKBaseWin.h

    UIProcess/API/C/win/WKView.h
)

list(APPEND WebKit_PRIVATE_LIBRARIES
    comctl32
    dwmapi
    imm32
    ole32
    shell32
    userenv
)

if (USE_GSTREAMER)
    # Shared/WebProcess code has USE(GSTREAMER) blocks that include GStreamer/GLib headers.
    list(APPEND WebKit_SYSTEM_INCLUDE_DIRECTORIES
        ${GSTREAMER_INCLUDE_DIRS}
        ${GSTREAMER_PBUTILS_INCLUDE_DIRS}
    )
    list(APPEND WebKit_PRIVATE_LIBRARIES
        GLib::Gio
        ${GSTREAMER_LIBRARIES}
    )
endif ()

# Lyra: camera and microphone (getUserMedia). The GLib ports' capture manager and permission
# code use GLib only, not GTK: the same files serve the GStreamer build on Windows.
if (ENABLE_MEDIA_STREAM)
    list(APPEND WebKit_SOURCES
        GPUProcess/media/win/RemoteGStreamerCaptureManagerProxy.cpp

        UIProcess/glib/UserMediaPermissionRequestManagerProxyGLib.cpp

        WebProcess/GPU/media/win/RemoteGStreamerCaptureManager.cpp

        WebProcess/glib/UserMediaCaptureManager.cpp
    )
    list(APPEND WebKit_MESSAGES_IN_FILES
        GPUProcess/media/win/RemoteGStreamerCaptureManagerProxy

        WebProcess/GPU/media/win/RemoteGStreamerCaptureManager

        WebProcess/glib/UserMediaCaptureManager
    )
    list(APPEND WebKit_PRIVATE_INCLUDE_DIRECTORIES
        "${WEBKIT_DIR}/GPUProcess/media/win"
        "${WEBKIT_DIR}/UIProcess/glib"
        "${WEBKIT_DIR}/WebProcess/GPU/media/win"
        "${WEBKIT_DIR}/WebProcess/glib"
    )
endif ()

# Lyra: WebRTC through the bundled libwebrtc. The network process opens the sockets for it, as on
# the GLib ports.
if (USE_LIBWEBRTC)
    list(APPEND WebKit_SOURCES
        NetworkProcess/webrtc/LibWebRTCSocketClient.cpp
        NetworkProcess/webrtc/NetworkRTCMonitor.cpp
        NetworkProcess/webrtc/NetworkRTCProvider.cpp
        NetworkProcess/webrtc/NetworkRTCSharedMonitor.cpp
    )
    # GetAdaptersAddresses (NetworkRTCMonitor.cpp, NetworkMDNSRegister.cpp), Winsock (the mDNS responder).
    list(APPEND WebKit_PRIVATE_LIBRARIES iphlpapi ws2_32)
endif ()

# Lyra: speech synthesis runs in the UI process (SAPI); the page proxy's synthesizer client is the
# GStreamer ports' one.
if (ENABLE_SPEECH_SYNTHESIS)
    list(APPEND WebKit_SOURCES
        UIProcess/gstreamer/WebPageProxyGStreamer.cpp
    )
endif ()

list(APPEND WebProcess_SOURCES
    WebProcess/EntryPoint/win/WebProcessMain.cpp

    win/WebKit.manifest
)

list(APPEND NetworkProcess_SOURCES
    NetworkProcess/EntryPoint/win/NetworkProcessMain.cpp

    win/WebKit.manifest
)

list(APPEND GPUProcess_SOURCES
    GPUProcess/EntryPoint/win/GPUProcessMain.cpp

    win/WebKit.manifest
)

if (ENABLE_REMOTE_INSPECTOR)
    list(APPEND WebKit_SOURCES
        UIProcess/Inspector/socket/RemoteInspectorClient.cpp
        UIProcess/Inspector/socket/RemoteInspectorProtocolHandler.cpp

        UIProcess/Inspector/win/RemoteWebInspectorUIProxyWin.cpp
    )

    list(APPEND WebKit_PRIVATE_INCLUDE_DIRECTORIES
        "${WEBKIT_DIR}/UIProcess/socket"
    )
endif ()

if (USE_CAIRO)
    include(Platform/Cairo.cmake)
elseif (USE_SKIA)
    include(Platform/Skia.cmake)
endif ()
