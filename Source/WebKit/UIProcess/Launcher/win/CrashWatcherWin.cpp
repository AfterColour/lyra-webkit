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
#include "CrashWatcherWin.h"

#include "CrashSlotWin.h"
#include <wtf/Threading.h>

namespace WebKit {

// A page that crashes whenever it loads must not fill the disk.
static constexpr unsigned maximumDumpsPerSession = 10;
static constexpr DWORD helperTimeout = 15000;

static std::wstring environmentVariable(const wchar_t* name)
{
    wchar_t value[MAX_PATH];
    DWORD length = ::GetEnvironmentVariableW(name, value, std::size(value));
    return length && length < std::size(value) ? std::wstring(value, length) : std::wstring();
}

static const wchar_t* processTypeName(ProcessLauncher::ProcessType processType)
{
    switch (processType) {
    case ProcessLauncher::ProcessType::Web:
        return L"web";
    case ProcessLauncher::ProcessType::Network:
        return L"network";
#if ENABLE(GPU_PROCESS)
    case ProcessLauncher::ProcessType::GPU:
        return L"gpu";
#endif
    }
    return L"unknown";
}

static bool takeFromSessionLimit()
{
    static std::atomic<unsigned> count;
    return count++ < maximumDumpsPerSession;
}

CrashWatcher::CrashWatcher(ProcessLauncher::ProcessType processType)
    : m_processType(processType)
{
}

CrashWatcher::~CrashWatcher()
{
    closeChildHandles();
}

void CrashWatcher::closeChildHandles()
{
    for (auto handle : m_childHandles)
        ::CloseHandle(handle);
    m_childHandles.clear();
}

std::unique_ptr<CrashWatcher> CrashWatcher::create(ProcessLauncher::ProcessType processType)
{
    auto watcher = std::unique_ptr<CrashWatcher>(new CrashWatcher(processType));
    return watcher->initialize() ? WTF::move(watcher) : nullptr;
}

bool CrashWatcher::initialize()
{
    m_helper = environmentVariable(L"WEBKIT_CRASH_HANDLER");
    m_directory = environmentVariable(L"WEBKIT_CRASH_DIRECTORY");
    if (m_helper.empty() || m_directory.empty())
        return false;

    auto section = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(CrashSlot), nullptr);
    auto crashed = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto done = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (section)
        m_section = Win32Handle::adopt(section);
    if (crashed)
        m_crashed = Win32Handle::adopt(crashed);
    if (done)
        m_done = Win32Handle::adopt(done);
    if (!section || !crashed || !done)
        return false;

    const std::pair<HANDLE, DWORD> shared[] = { { section, FILE_MAP_WRITE }, { crashed, EVENT_MODIFY_STATE }, { done, SYNCHRONIZE } };
    for (auto& [handle, access] : shared) {
        HANDLE childHandle;
        if (!::DuplicateHandle(::GetCurrentProcess(), handle, ::GetCurrentProcess(), &childHandle, access, TRUE, 0))
            return false;
        m_childHandles.append(childHandle);
    }
    return true;
}

void CrashWatcher::appendArguments(StringBuilder& commandLine) const
{
    commandLine.append(" -crashHandles "_s);
    for (size_t i = 0; i < m_childHandles.size(); ++i) {
        if (i)
            commandLine.append(',');
        commandLine.append(String::number(reinterpret_cast<uintptr_t>(m_childHandles[i])));
    }
}

void CrashWatcher::watch(std::unique_ptr<CrashWatcher>&& watcher, HANDLE process, DWORD processID)
{
    watcher->closeChildHandles();
    HANDLE ownProcess;
    if (!::DuplicateHandle(::GetCurrentProcess(), process, ::GetCurrentProcess(), &ownProcess, PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, 0))
        return;
    watcher->m_process = Win32Handle::adopt(ownProcess);
    watcher->m_processID = processID;
    Thread::create("CrashWatcher"_s, [watcher = WTF::move(watcher)] {
        watcher->run();
    })->detach();
}

void CrashWatcher::run()
{
    HANDLE handles[] = { m_crashed.get(), m_process.get() };
    bool crashed = ::WaitForMultipleObjects(std::size(handles), handles, FALSE, INFINITE) == WAIT_OBJECT_0;
    if (crashed) {
        if (takeFromSessionLimit())
            saveDump();
        ::SetEvent(m_done.get());
        return;
    }
    // Fail-fast exceptions, such as the one a corrupted heap ends in, run no handler in the process.
    DWORD exitCode;
    if (::GetExitCodeProcess(m_process.get(), &exitCode) && exitCode >= 0xC0000000 && exitCode != STATUS_CONTROL_C_EXIT && takeFromSessionLimit())
        noteExitCode(exitCode);
}

Win32Handle CrashWatcher::createFile(const wchar_t* extension) const
{
    SYSTEMTIME time;
    ::GetLocalTime(&time);
    wchar_t name[80];
    swprintf_s(name, std::size(name), L"\\%04u%02u%02u-%02u%02u%02u-%ls-%lu%ls", time.wYear, time.wMonth, time.wDay,
        time.wHour, time.wMinute, time.wSecond, processTypeName(m_processType), m_processID, extension);
    SECURITY_ATTRIBUTES attributes { sizeof(attributes), nullptr, TRUE };
    HANDLE file = ::CreateFileW((m_directory + name).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    return file == INVALID_HANDLE_VALUE ? Win32Handle() : Win32Handle::adopt(file);
}

void CrashWatcher::noteExitCode(DWORD exitCode)
{
    auto text = createFile(L".txt");
    if (!text)
        return;
    char line[120];
    int length = sprintf_s(line, std::size(line), "%ls process ended with exit code 0x%08lX; no dump\r\n", processTypeName(m_processType), exitCode);
    DWORD written;
    ::WriteFile(text.get(), line, length, &written, nullptr);
}

// The helper reads what the crashed process left in its memory, so it gets no privilege and starts
// no process. It cannot have low integrity: Windows then denies it the threads of an AppContainer's
// process, whose access lists name that container.
static Win32Handle createHelperToken()
{
    HANDLE ownToken;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &ownToken))
        return { };
    HANDLE token;
    bool created = ::CreateRestrictedToken(ownToken, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, &token);
    ::CloseHandle(ownToken);
    return created ? Win32Handle::adopt(token) : Win32Handle();
}

void CrashWatcher::saveDump()
{
    auto token = createHelperToken();
    if (!token)
        return;
    auto* slot = static_cast<const CrashSlot*>(::MapViewOfFile(m_section.get(), FILE_MAP_READ, 0, 0, sizeof(CrashSlot)));
    if (!slot)
        return;
    uint64_t exceptionPointers = slot->exceptionPointers;
    uint32_t threadID = slot->threadID;
    ::UnmapViewOfFile(slot);

    auto dump = createFile(L".dmp");
    auto text = createFile(L".txt");
    HANDLE inheritedProcess;
    if (!dump || !text || !::DuplicateHandle(::GetCurrentProcess(), m_process.get(), ::GetCurrentProcess(), &inheritedProcess, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return;
    auto process = Win32Handle::adopt(inheritedProcess);

    wchar_t commandLine[MAX_PATH + 200];
    if (swprintf_s(commandLine, std::size(commandLine), L"\"%ls\" --crash-dump %llu %u %llu %llu %llu %ls", m_helper.c_str(),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(process.get())), threadID, static_cast<unsigned long long>(exceptionPointers),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(dump.get())), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(text.get())),
        processTypeName(m_processType)) < 0)
        return;

    HANDLE inheritedHandles[] = { process.get(), dump.get(), text.get() };
    SIZE_T attributeListSize = 0;
    ::InitializeProcThreadAttributeList(nullptr, 3, 0, &attributeListSize);
    Vector<uint8_t> attributeListStorage(attributeListSize);
    STARTUPINFOEXW startupInfo { };
    startupInfo.StartupInfo.cb = sizeof(startupInfo);
    startupInfo.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeListStorage.mutableSpan().data());
    if (!::InitializeProcThreadAttributeList(startupInfo.lpAttributeList, 3, 0, &attributeListSize))
        return;
    DWORD childProcessPolicy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    DWORD64 mitigations = PROCESS_CREATION_MITIGATION_POLICY_PROHIBIT_DYNAMIC_CODE_ALWAYS_ON
        | PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON
        | PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON
        | PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;
    PROCESS_INFORMATION processInformation { };
    if (::UpdateProcThreadAttribute(startupInfo.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritedHandles, sizeof(inheritedHandles), nullptr, nullptr)
        && ::UpdateProcThreadAttribute(startupInfo.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &childProcessPolicy, sizeof(childProcessPolicy), nullptr, nullptr)
        && ::UpdateProcThreadAttribute(startupInfo.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigations, sizeof(mitigations), nullptr, nullptr)
        && ::CreateProcessAsUserW(token.get(), m_helper.c_str(), commandLine, nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startupInfo.StartupInfo, &processInformation)) {
        if (::WaitForSingleObject(processInformation.hProcess, helperTimeout) == WAIT_TIMEOUT)
            ::TerminateProcess(processInformation.hProcess, 1);
        ::CloseHandle(processInformation.hThread);
        ::CloseHandle(processInformation.hProcess);
    }
    ::DeleteProcThreadAttributeList(startupInfo.lpAttributeList);
}

} // namespace WebKit
