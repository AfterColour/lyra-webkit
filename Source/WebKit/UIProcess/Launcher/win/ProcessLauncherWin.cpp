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
#include "IPCUtilities.h"
#include <shlwapi.h>
#include <wtf/RunLoop.h>
#include <wtf/text/StringBuilder.h>

namespace WebKit {

// Web content runs at low integrity: it cannot write to the user's files or registry, open the
// browser's other processes, or send window messages to them. It also runs in a job that keeps
// it from starting processes and from changing desktop-wide settings. Handles reach it through
// Connection::setSandboxedPeerProcess, because it cannot open its peers to take them.
// WEBKIT_DISABLE_WEB_PROCESS_SANDBOX=1 turns this off for debugging.
static bool shouldSandbox(ProcessLauncher::ProcessType processType)
{
    if (processType != ProcessLauncher::ProcessType::Web)
        return false;
    if (const char* value = getenv("WEBKIT_DISABLE_WEB_PROCESS_SANDBOX"); value && *value && strcmp(value, "0"))
        return false;
    return true;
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
    HANDLE inheritedHandles[] = { clientIdentifier };

    SIZE_T attributeListSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 2, 0, &attributeListSize);
    Vector<uint8_t> attributeListStorage(attributeListSize);
    auto attributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeListStorage.mutableSpan().data());
    bool haveAttributes = ::InitializeProcThreadAttributeList(attributeList, 2, 0, &attributeListSize)
        && ::UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritedHandles, sizeof(inheritedHandles), nullptr, nullptr)
        && ::UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigations, sizeof(mitigations), nullptr, nullptr);
    if (haveAttributes)
        startupInfo.lpAttributeList = attributeList;

    // If any part of the sandbox cannot be set up, the process starts without it rather than not at all.
    Win32Handle sandboxToken;
    Win32Handle sandboxJob;
    if (shouldSandbox(m_launchOptions.processType)) {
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
    BOOL result;
    if (sandboxToken) {
        // Suspended until it is in the job, so that it never runs outside it.
        result = ::CreateProcessAsUserW(sandboxToken.get(), 0, commandLine.mutableSpan().data(), 0, 0, true, creationFlags | CREATE_SUSPENDED, 0, 0, &startupInfo.StartupInfo, &processInformation);
        if (result && !::AssignProcessToJobObject(sandboxJob.get(), processInformation.hProcess)) {
            LOG_ERROR("Cannot put the web process in its job (error %lu)", ::GetLastError());
            ::TerminateProcess(processInformation.hProcess, 0);
            ::CloseHandle(processInformation.hThread);
            ::CloseHandle(processInformation.hProcess);
            sandboxJob = { };
            result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, creationFlags, 0, 0, &startupInfo.StartupInfo, &processInformation);
        } else if (result)
            ::ResumeThread(processInformation.hThread);
        else if (!result) {
            LOG_ERROR("Cannot start the sandboxed web process (error %lu)", ::GetLastError());
            sandboxJob = { };
            result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, creationFlags, 0, 0, &startupInfo.StartupInfo, &processInformation);
        }
    } else
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, creationFlags, 0, 0, &startupInfo.StartupInfo, &processInformation);
    if (haveAttributes)
        ::DeleteProcThreadAttributeList(attributeList);

    // We can now close the client identifier handle.
    ::CloseHandle(clientIdentifier);

    if (!result) {
        // FIXME: What should we do here?
        ASSERT_NOT_REACHED();
    }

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
