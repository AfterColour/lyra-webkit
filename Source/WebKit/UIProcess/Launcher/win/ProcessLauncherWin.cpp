/*
 * Copyright (C) 2010 Apple Inc. All rights reserved.
 * Copyright (C) 2017 Sony Interactive Entertainment Inc.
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
#include "ProcessLauncher.h"

#include "Connection.h"
#include "CrashWatcherWin.h"
#include "IPCUtilities.h"
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <userenv.h>
#include <wtf/RunLoop.h>
#include <wtf/text/StringBuilder.h>

namespace WebKit {

// Web content runs at low integrity with a restricted token (see createRestrictedToken): it
// cannot read the user's files, and it cannot write to the user's files or registry, open the
// browser's other processes, or send window messages to them. The token is also confined to an
// AppContainer (see sandboxContainer), which closes the network to it. It runs in a job that keeps
// it from starting processes and from changing desktop-wide settings. Handles reach it through
// Connection::setSandboxedPeerProcess, because it cannot open its peers to take them.
// WEBKIT_DISABLE_WEB_PROCESS_SANDBOX=1 turns this off for debugging.
//
// The GPU process runs at low integrity in a job of its own (no restricted token and no
// AppContainer, which graphics drivers do not expect): it cannot write to the user's files or
// registry, open the browser's other processes or send them window messages. Since it cannot open
// the web processes either, the UI process gives it handles to them (see
// GPUConnectionToWebProcess). WEBKIT_DISABLE_GPU_PROCESS_SANDBOX=1 turns this off for debugging.
static bool isSetInEnvironment(const char* name)
{
    const char* value = getenv(name);
    return value && *value && strcmp(value, "0");
}

static bool shouldSandbox(ProcessLauncher::ProcessType processType)
{
    switch (processType) {
    case ProcessLauncher::ProcessType::Web:
        return !isSetInEnvironment("WEBKIT_DISABLE_WEB_PROCESS_SANDBOX");
#if ENABLE(GPU_PROCESS)
    case ProcessLauncher::ProcessType::GPU:
        return !isSetInEnvironment("WEBKIT_DISABLE_GPU_PROCESS_SANDBOX");
#endif
    default:
        return false;
    }
}

static Win32Handle createLowIntegrityToken()
{
    HANDLE processToken;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY, &processToken))
        return { };
    auto ownToken = Win32Handle::adopt(processToken);

    HANDLE newToken;
    if (!::DuplicateTokenEx(ownToken.get(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY, nullptr, SecurityImpersonation, TokenPrimary, &newToken))
        return { };
    auto token = Win32Handle::adopt(newToken);

    SID_IDENTIFIER_AUTHORITY mandatoryLabelAuthority = SECURITY_MANDATORY_LABEL_AUTHORITY;
    PSID lowIntegritySid;
    if (!::AllocateAndInitializeSid(&mandatoryLabelAuthority, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &lowIntegritySid))
        return { };
    TOKEN_MANDATORY_LABEL label { };
    label.Label.Attributes = SE_GROUP_INTEGRITY;
    label.Label.Sid = lowIntegritySid;
    bool lowered = ::SetTokenInformation(token.get(), TokenIntegrityLevel, &label, sizeof(label) + ::GetLengthSid(lowIntegritySid));
    ::FreeSid(lowIntegritySid);
    if (!lowered)
        return { };
    return token;
}

static std::unique_ptr<SID, decltype(&::LocalFree)> createWellKnownSid(WELL_KNOWN_SID_TYPE type)
{
    DWORD size = SECURITY_MAX_SID_SIZE;
    auto* sid = static_cast<SID*>(::LocalAlloc(LMEM_FIXED, size));
    if (sid && !::CreateWellKnownSid(type, nullptr, sid, &size)) {
        ::LocalFree(sid);
        sid = nullptr;
    }
    return { sid, &::LocalFree };
}

static Vector<uint8_t> tokenInformation(HANDLE token, TOKEN_INFORMATION_CLASS informationClass)
{
    DWORD size = 0;
    ::GetTokenInformation(token, informationClass, nullptr, 0, &size);
    Vector<uint8_t> buffer(size);
    if (!size || !::GetTokenInformation(token, informationClass, buffer.mutableSpan().data(), size, &size))
        return { };
    return buffer;
}

// The second layer: a restricted token whose access checks also have to pass for the groups
// Everyone, Users, RESTRICTED and the logon session, but not for the user. Files only the
// user can open, which is everything in the profile (cookies, history, documents), are then
// closed to web content; system files, the desktop and HKCU (which grants RESTRICTED read)
// stay open. ensureSandboxCanAccess opens the few user files web content needs.
static Win32Handle createRestrictedToken(PSID containerSid)
{
    HANDLE processToken;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY, &processToken))
        return { };
    auto ownToken = Win32Handle::adopt(processToken);

    auto groups = tokenInformation(ownToken.get(), TokenGroups);
    auto user = tokenInformation(ownToken.get(), TokenUser);
    if (groups.isEmpty() || user.isEmpty())
        return { };
    PSID logonSid = nullptr;
    auto* tokenGroups = reinterpret_cast<TOKEN_GROUPS*>(groups.mutableSpan().data());
    for (DWORD i = 0; i < tokenGroups->GroupCount; ++i) {
        if ((tokenGroups->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) {
            logonSid = tokenGroups->Groups[i].Sid;
            break;
        }
    }
    auto restrictedSid = createWellKnownSid(WinRestrictedCodeSid);
    auto everyoneSid = createWellKnownSid(WinWorldSid);
    auto usersSid = createWellKnownSid(WinBuiltinUsersSid);
    auto systemSid = createWellKnownSid(WinLocalSystemSid);
    if (!logonSid || !restrictedSid || !everyoneSid || !usersSid || !systemSid)
        return { };

    SID_AND_ATTRIBUTES restrictingSids[] = {
        { restrictedSid.get(), 0 },
        { everyoneSid.get(), 0 },
        { usersSid.get(), 0 },
        { logonSid, 0 },
    };
    HANDLE newToken;
    if (!::CreateRestrictedToken(ownToken.get(), DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, std::size(restrictingSids), restrictingSids, &newToken))
        return { };
    auto token = Win32Handle::adopt(newToken);

    // Objects web content creates (its threads, pipes, events) must stay open to it, so their
    // default DACL names RESTRICTED and the logon session besides the user and SYSTEM.
    PSID userSid = reinterpret_cast<TOKEN_USER*>(user.mutableSpan().data())->User.Sid;
    Vector<PSID> daclSids { userSid, systemSid.get(), restrictedSid.get(), logonSid };
    if (containerSid)
        daclSids.append(containerSid);
    DWORD aclSize = sizeof(ACL);
    for (auto* sid : daclSids)
        aclSize += sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + ::GetLengthSid(sid);
    Vector<uint8_t> aclStorage(aclSize);
    auto* acl = reinterpret_cast<ACL*>(aclStorage.mutableSpan().data());
    if (!::InitializeAcl(acl, aclSize, ACL_REVISION))
        return { };
    for (auto* sid : daclSids) {
        if (!::AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, sid))
            return { };
    }
    TOKEN_DEFAULT_DACL defaultDacl { acl };
    if (!::SetTokenInformation(token.get(), TokenDefaultDacl, &defaultDacl, sizeof(defaultDacl)))
        return { };

    SID_IDENTIFIER_AUTHORITY mandatoryLabelAuthority = SECURITY_MANDATORY_LABEL_AUTHORITY;
    PSID lowIntegritySid;
    if (!::AllocateAndInitializeSid(&mandatoryLabelAuthority, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &lowIntegritySid))
        return { };
    TOKEN_MANDATORY_LABEL label { };
    label.Label.Attributes = SE_GROUP_INTEGRITY;
    label.Label.Sid = lowIntegritySid;
    bool lowered = ::SetTokenInformation(token.get(), TokenIntegrityLevel, &label, sizeof(label) + ::GetLengthSid(lowIntegritySid));
    ::FreeSid(lowIntegritySid);
    if (!lowered)
        return { };
    return token;
}

// The third layer: an AppContainer without any capability, so without network access. It also
// closes what grants nothing to app containers, such as most named objects, most of the registry's
// writable keys and the files of other drives. Returns null where there are no AppContainers.
static PSID sandboxContainer()
{
    static PSID containerSid = [] {
        static constexpr auto name = L"WebKit.WebContent";
        PSID sid = nullptr;
        HRESULT result = ::CreateAppContainerProfile(name, name, name, nullptr, 0, &sid);
        if (result == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
            result = ::DeriveAppContainerSidFromAppContainerName(name, &sid);
        if (FAILED(result)) {
            LOG_ERROR("Cannot create the web process AppContainer (error %lx)", result);
            return PSID { nullptr };
        }
        return sid;
    }();
    return containerSid;
}

static bool hasAllowEntry(PSID sid, const wchar_t* path, DWORD access)
{
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &descriptor) != ERROR_SUCCESS)
        return false;
    DWORD granted = 0;
    for (DWORD i = 0; dacl && i < dacl->AceCount; ++i) {
        void* ace;
        if (!::GetAce(dacl, i, &ace))
            break;
        auto* header = static_cast<ACE_HEADER*>(ace);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE || header->AceFlags & INHERIT_ONLY_ACE)
            continue;
        auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        if (!::EqualSid(&allowed->SidStart, sid))
            continue;
        DWORD mask = allowed->Mask;
        GENERIC_MAPPING mapping { FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS };
        ::MapGenericMask(&mask, &mapping);
        granted |= mask;
    }
    ::LocalFree(descriptor);
    return (granted & access) == access;
}

static bool sandboxHasAccess(HANDLE token, const wchar_t* path, DWORD access)
{
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS)
        return false;
    bool allowed = false;
    HANDLE impersonationToken;
    if (::DuplicateToken(token, SecurityIdentification, &impersonationToken)) {
        GENERIC_MAPPING mapping { FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS };
        ::MapGenericMask(&access, &mapping);
        PRIVILEGE_SET privileges { };
        DWORD privilegesSize = sizeof(privileges);
        DWORD granted = 0;
        BOOL status = FALSE;
        allowed = ::AccessCheck(descriptor, impersonationToken, access, &mapping, &privileges, &privilegesSize, &granted, &status) && status;
        ::CloseHandle(impersonationToken);
    }
    ::LocalFree(descriptor);
    return allowed;
}

static bool grantAccess(PSID sid, const wchar_t* path, DWORD access, DWORD inheritance)
{
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &descriptor) != ERROR_SUCCESS)
        return false;
    EXPLICIT_ACCESSW entry { };
    entry.grfAccessPermissions = access;
    entry.grfAccessMode = GRANT_ACCESS;
    entry.grfInheritance = inheritance;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    entry.Trustee.ptstrName = static_cast<LPWSTR>(sid);
    PACL newDacl = nullptr;
    bool granted = false;
    if (::SetEntriesInAclW(1, &entry, dacl, &newDacl) == ERROR_SUCCESS) {
        granted = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(path), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, newDacl, nullptr) == ERROR_SUCCESS;
        ::LocalFree(newDacl);
    }
    ::LocalFree(descriptor);
    return granted;
}

// Adds an allow entry to a file or folder the user owns, unless web content can already open it
// the way it needs: for RESTRICTED, and for the AppContainer.
static bool ensureSandboxCanAccess(HANDLE token, bool inContainer, const wchar_t* path, DWORD access, DWORD inheritance)
{
    if (!sandboxHasAccess(token, path, access)) {
        auto restrictedSid = createWellKnownSid(WinRestrictedCodeSid);
        if (!restrictedSid || !grantAccess(restrictedSid.get(), path, access, inheritance) || !sandboxHasAccess(token, path, access))
            return false;
    }
    if (!inContainer)
        return true;
    // AccessCheck knows nothing about AppContainers, for which an entry has to name all of them.
    // (One for this container alone would do too, but Windows then denies the file to low integrity
    // processes outside of it.)
    auto allContainersSid = createWellKnownSid(WinBuiltinAnyPackageSid);
    if (!allContainersSid)
        return false;
    return hasAllowEntry(allContainersSid.get(), path, access)
        || (grantAccess(allContainersSid.get(), path, access, inheritance) && hasAllowEntry(allContainersSid.get(), path, access));
}

// Opens the temporary folder Windows gives the AppContainer to the restricted token too.
static bool ensureSandboxCanUseContainerFolder(PSID containerSid)
{
    LPWSTR sidString = nullptr;
    if (!::ConvertSidToStringSidW(containerSid, &sidString))
        return false;
    PWSTR folder = nullptr;
    HRESULT result = ::GetAppContainerFolderPath(sidString, &folder);
    ::LocalFree(sidString);
    if (FAILED(result))
        return false;
    std::wstring temp = std::wstring(folder) + L"\\Temp";
    ::CoTaskMemFree(folder);
    int created = ::SHCreateDirectoryExW(nullptr, temp.c_str(), nullptr);
    if (created != ERROR_SUCCESS && created != ERROR_ALREADY_EXISTS && created != ERROR_FILE_EXISTS)
        return false;
    constexpr DWORD access = FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE;
    auto restrictedSid = createWellKnownSid(WinRestrictedCodeSid);
    if (!restrictedSid)
        return false;
    return hasAllowEntry(restrictedSid.get(), temp.c_str(), access) || grantAccess(restrictedSid.get(), temp.c_str(), access, SUB_CONTAINERS_AND_OBJECTS_INHERIT);
}

// What web content reads or writes outside system folders: WebKit's own folder (its DLLs and
// GStreamer plugins, which an installer may have put under the user's profile), the GStreamer
// plugin cache and the folder that buffers downloaded media (see MediaPlayerPrivateGStreamer).
static bool grantSandboxAccess(HANDLE token, PSID containerSid, const wchar_t* webKitDirectory)
{
    bool inContainer = containerSid;
    constexpr DWORD readExecute = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    if (!ensureSandboxCanAccess(token, inContainer, webKitDirectory, readExecute, SUB_CONTAINERS_AND_OBJECTS_INHERIT))
        return false;

    // The embedder may set the variable with SetEnvironmentVariable, which the C runtime's copy
    // of the environment does not see.
    wchar_t registry[MAX_PATH];
    DWORD registryLength = ::GetEnvironmentVariableW(L"GST_REGISTRY_1_0", registry, std::size(registry));
    if (registryLength && registryLength < std::size(registry)
        && ::GetFileAttributesW(registry) != INVALID_FILE_ATTRIBUTES
        && !ensureSandboxCanAccess(token, inContainer, registry, FILE_GENERIC_READ, NO_INHERITANCE))
        return false;

    if (inContainer)
        return ensureSandboxCanUseContainerFolder(containerSid);

    PWSTR localAppDataLow = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_LocalAppDataLow, 0, nullptr, &localAppDataLow)))
        return false;
    std::wstring mediaCache = std::wstring(localAppDataLow) + L"\\WebKit\\MediaCache";
    ::CoTaskMemFree(localAppDataLow);
    int created = ::SHCreateDirectoryExW(nullptr, mediaCache.c_str(), nullptr);
    if (created != ERROR_SUCCESS && created != ERROR_ALREADY_EXISTS && created != ERROR_FILE_EXISTS)
        return false;
    return ensureSandboxCanAccess(token, false, mediaCache.c_str(), FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE, SUB_CONTAINERS_AND_OBJECTS_INHERIT);
}

// Gives a folder a low mandatory label, which the files created in it inherit, so that low
// integrity processes can write there.
static bool lowerIntegrityLabel(const wchar_t* path)
{
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"S:(ML;OICI;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr))
        return false;
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL sacl = nullptr;
    bool lowered = false;
    if (::GetSecurityDescriptorSacl(descriptor, &present, &sacl, &defaulted) && present)
        lowered = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(path), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, sacl) == ERROR_SUCCESS;
    ::LocalFree(descriptor);
    return lowered;
}

static bool hasLowIntegrityLabel(const wchar_t* path)
{
    PACL sacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::GetNamedSecurityInfoW(path, SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, &sacl, &descriptor) != ERROR_SUCCESS)
        return false;
    bool low = false;
    for (DWORD i = 0; sacl && i < sacl->AceCount; ++i) {
        void* ace;
        if (!::GetAce(sacl, i, &ace) || static_cast<ACE_HEADER*>(ace)->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE)
            continue;
        auto* label = static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
        auto* sid = reinterpret_cast<SID*>(&label->SidStart);
        low = *::GetSidSubAuthority(sid, 0) <= SECURITY_MANDATORY_LOW_RID
            && (label->Header.AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) == (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE);
    }
    ::LocalFree(descriptor);
    return low;
}

// The GPU process writes only the shader cache that the embedder names in WEBKIT_SHADER_CACHE_DIR
// (see PlatformDisplayWin). Without the label it would just miss the cache.
static void allowGPUProcessWrites()
{
    wchar_t cache[MAX_PATH];
    DWORD length = ::GetEnvironmentVariableW(L"WEBKIT_SHADER_CACHE_DIR", cache, std::size(cache));
    if (!length || length >= std::size(cache))
        return;
    int created = ::SHCreateDirectoryExW(nullptr, cache, nullptr);
    if (created != ERROR_SUCCESS && created != ERROR_ALREADY_EXISTS && created != ERROR_FILE_EXISTS)
        return;
    if (!hasLowIntegrityLabel(cache) && !lowerIntegrityLabel(cache))
        LOG_ERROR("Cannot open the shader cache to the GPU process (error %lu)", ::GetLastError());
}

static Win32Handle createSandboxJob()
{
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (!job)
        return { };
    auto jobHandle = Win32Handle::adopt(job);

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits { };
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return { };

    // The clipboard stays available: the web process implements copy and paste itself.
    JOBOBJECT_BASIC_UI_RESTRICTIONS uiRestrictions { };
    uiRestrictions.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS
        | JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS;
    if (!::SetInformationJobObject(job, JobObjectBasicUIRestrictions, &uiRestrictions, sizeof(uiRestrictions)))
        return { };
    return jobHandle;
}

static LPCWSTR processName(ProcessLauncher::ProcessType processType)
{
    switch (processType) {
    case ProcessLauncher::ProcessType::Web:
        return L"WebKitWebProcess.exe";
    case ProcessLauncher::ProcessType::Network:
        return L"WebKitNetworkProcess.exe";
#if ENABLE(GPU_PROCESS)
    case ProcessLauncher::ProcessType::GPU:
        return L"WebKitGPUProcess.exe";
#endif
    }
    return L"WebKitWebProcess.exe";
}

void ProcessLauncher::launchProcess()
{
    // First, create the server and client identifiers.
    HANDLE serverIdentifier, clientIdentifier;
    if (!IPC::createServerAndClientIdentifiers(serverIdentifier, clientIdentifier)) {
        // FIXME: What should we do here?
        ASSERT_NOT_REACHED();
    }

    // Ensure that the child process inherits the client identifier.
    ::SetHandleInformation(clientIdentifier, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    // To get the full file path to WebKit2WebProcess.exe, we fild the location of WebKit2.dll,
    // remove the last path component.
    HMODULE webKitModule = ::GetModuleHandle(L"WebKit2.dll");
    ASSERT(webKitModule);
    if (!webKitModule)
        return;

    WCHAR pathStr[MAX_PATH];
    if (!::GetModuleFileName(webKitModule, pathStr, std::size(pathStr)))
        return;

    ::PathRemoveFileSpec(pathStr);
    std::wstring webKitDirectory = pathStr;
    if (!::PathAppend(pathStr, processName(m_launchOptions.processType)))
        return;

    StringBuilder commandLineBuilder;
    commandLineBuilder.append("\""_s);
    commandLineBuilder.append(String(pathStr));
    commandLineBuilder.append("\""_s);
    commandLineBuilder.append(" -type "_s);
    commandLineBuilder.append(String::number(static_cast<int>(m_launchOptions.processType)));
    commandLineBuilder.append(" -processIdentifier "_s);
    commandLineBuilder.append(String::number(m_launchOptions.processIdentifier.toUInt64()));
    commandLineBuilder.append(" -clientIdentifier "_s);
    commandLineBuilder.append(String::number(reinterpret_cast<uintptr_t>(clientIdentifier)));
    if (m_client->shouldConfigureJSCForTesting())
        commandLineBuilder.append(" -configure-jsc-for-testing"_s);
    if (!m_client->isJITEnabled())
        commandLineBuilder.append(" -disable-jit"_s);
    auto crashWatcher = CrashWatcher::create(m_launchOptions.processType);
    if (crashWatcher)
        crashWatcher->appendArguments(commandLineBuilder);
    commandLineBuilder.append('\0');

    auto commandLine = commandLineBuilder.toString().wideCharacters();

    STARTUPINFOEX startupInfo { };
    startupInfo.StartupInfo.cb = sizeof(startupInfo);
    startupInfo.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startupInfo.StartupInfo.wShowWindow = SW_HIDE;

    // The child inherits only its end of the connection, not every inheritable handle the
    // embedder happens to have open, and starts with these mitigations:
    // - no DLLs from network shares or with a low integrity label,
    // - no legacy extension points (AppInit DLLs, global window hooks, Winsock LSPs),
    // - termination on heap corruption,
    // - in the network process, which runs no JIT, no dynamic code.
    // (Network shares stay allowed when WebKit itself was installed on one.)
    DWORD64 mitigations = PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON
        | PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON
        | PROCESS_CREATION_MITIGATION_POLICY_HEAP_TERMINATE_ALWAYS_ON;
    if (!::PathIsNetworkPath(pathStr))
        mitigations |= PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON;
    if (m_launchOptions.processType == ProcessLauncher::ProcessType::Network)
        mitigations |= PROCESS_CREATION_MITIGATION_POLICY_PROHIBIT_DYNAMIC_CODE_ALWAYS_ON;
    Vector<HANDLE> inheritedHandles { clientIdentifier };
    if (crashWatcher)
        inheritedHandles.appendVector(crashWatcher->inheritedHandles());

    SIZE_T attributeListSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 3, 0, &attributeListSize);
    Vector<uint8_t> attributeListStorage(attributeListSize);
    auto attributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeListStorage.mutableSpan().data());
    auto setUpAttributes = [&]() -> bool {
        return ::InitializeProcThreadAttributeList(attributeList, 3, 0, &attributeListSize)
            && ::UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritedHandles.mutableSpan().data(), inheritedHandles.sizeInBytes(), nullptr, nullptr)
            && ::UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigations, sizeof(mitigations), nullptr, nullptr);
    };
    bool haveAttributes = setUpAttributes();
    if (haveAttributes)
        startupInfo.lpAttributeList = attributeList;

    // If any part of the sandbox cannot be set up, the process starts without it rather than not at all.
    Win32Handle sandboxToken;
    Win32Handle sandboxJob;
    SECURITY_CAPABILITIES containerCapabilities { };
    bool isWebProcess = m_launchOptions.processType == ProcessLauncher::ProcessType::Web;
    if (shouldSandbox(m_launchOptions.processType) && !isWebProcess) {
        allowGPUProcessWrites();
        sandboxToken = createLowIntegrityToken();
        sandboxJob = createSandboxJob();
        if (!sandboxToken || !sandboxJob) {
            LOG_ERROR("Cannot set up the GPU process sandbox (error %lu); starting it unsandboxed", ::GetLastError());
            sandboxToken = { };
            sandboxJob = { };
        }
    } else if (shouldSandbox(m_launchOptions.processType)) {
        auto setUpRestrictedToken = [&](PSID containerSid) {
            sandboxToken = createRestrictedToken(containerSid);
            if (sandboxToken && !grantSandboxAccess(sandboxToken.get(), containerSid, webKitDirectory.c_str()))
                sandboxToken = { };
            return !!sandboxToken;
        };
        if (auto* containerSid = haveAttributes ? sandboxContainer() : nullptr) {
            if (setUpRestrictedToken(containerSid))
                containerCapabilities.AppContainerSid = containerSid;
            else
                LOG_ERROR("Cannot open WebKit's files to the web process AppContainer (error %lu)", ::GetLastError());
        }
        if (!sandboxToken && !setUpRestrictedToken(nullptr))
            LOG_ERROR("Cannot open WebKit's files to the restricted web process (error %lu); using only low integrity", ::GetLastError());
        if (!sandboxToken)
            sandboxToken = createLowIntegrityToken();
        sandboxJob = createSandboxJob();
        if (!sandboxToken || !sandboxJob) {
            LOG_ERROR("Cannot set up the web process sandbox (error %lu); starting it unsandboxed", ::GetLastError());
            sandboxToken = { };
            sandboxJob = { };
        }
    }

    PROCESS_INFORMATION processInformation { };
    DWORD creationFlags = haveAttributes ? EXTENDED_STARTUPINFO_PRESENT : 0;
    BOOL result = FALSE;
    if (sandboxToken) {
        // Suspended until it is in the job, so that it never runs outside it.
        auto startSandboxed = [&] {
            if (!::CreateProcessAsUserW(sandboxToken.get(), 0, commandLine.mutableSpan().data(), 0, 0, true, creationFlags | CREATE_SUSPENDED, 0, 0, &startupInfo.StartupInfo, &processInformation))
                return FALSE;
            if (::AssignProcessToJobObject(sandboxJob.get(), processInformation.hProcess)) {
                ::ResumeThread(processInformation.hThread);
                return TRUE;
            }
            ::TerminateProcess(processInformation.hProcess, 0);
            ::CloseHandle(processInformation.hThread);
            ::CloseHandle(processInformation.hProcess);
            return FALSE;
        };
        // Once in the list, an attribute cannot be taken out of it.
        if (containerCapabilities.AppContainerSid
            && ::UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &containerCapabilities, sizeof(containerCapabilities), nullptr, nullptr)) {
            result = startSandboxed();
            if (!result) {
                LOG_ERROR("Cannot start the web process in its AppContainer (error %lu)", ::GetLastError());
                ::DeleteProcThreadAttributeList(attributeList);
                haveAttributes = setUpAttributes();
                startupInfo.lpAttributeList = haveAttributes ? attributeList : nullptr;
                creationFlags = haveAttributes ? EXTENDED_STARTUPINFO_PRESENT : 0;
            }
        }
        if (!result)
            result = startSandboxed();
        if (!result) {
            LOG_ERROR("Cannot start the sandboxed %ls (error %lu)", processName(m_launchOptions.processType), ::GetLastError());
            sandboxJob = { };
        }
    }
    if (!result)
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, creationFlags, 0, 0, &startupInfo.StartupInfo, &processInformation);
    if (haveAttributes)
        ::DeleteProcThreadAttributeList(attributeList);

    // We can now close the client identifier handle.
    ::CloseHandle(clientIdentifier);

    if (!result) {
        // FIXME: What should we do here?
        ASSERT_NOT_REACHED();
    }

    if (result && crashWatcher)
        CrashWatcher::watch(WTF::move(crashWatcher), processInformation.hProcess, processInformation.dwProcessId);

    // Don't leak the thread handle.
    ::CloseHandle(processInformation.hThread);

    // We've finished launching the process, message back to the run loop.
    RefPtr<ProcessLauncher> protectedThis(this);
    m_hProcess = Win32Handle::adopt(processInformation.hProcess);
    m_isSandboxed = result && !!sandboxJob;
    m_job = WTF::move(sandboxJob);
    WTF::ProcessID pid = processInformation.dwProcessId;

    RunLoop::mainSingleton().dispatch([protectedThis, pid, serverIdentifier] {
        protectedThis->didFinishLaunchingProcess(pid, IPC::Connection::Identifier { serverIdentifier });
    });
}

void ProcessLauncher::terminateProcess(const String&)
{
    if (!m_hProcess)
        return;

    ::TerminateProcess(m_hProcess.get(), 0);
}

void ProcessLauncher::platformInvalidate()
{
    m_hProcess = { };
}

} // namespace WebKit
