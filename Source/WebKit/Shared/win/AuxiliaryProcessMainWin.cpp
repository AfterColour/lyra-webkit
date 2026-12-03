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
#include "AuxiliaryProcessMain.h"

#include "CrashSlotWin.h"
#include <JavaScriptCore/ExecutableAllocator.h>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <wtf/text/StringToIntegerConversion.h>
#include <wtf/win/WTFCRTDebug.h>

namespace WebKit {

AuxiliaryProcessMainCommon::AuxiliaryProcessMainCommon() = default;

// How long a crashed process waits for its minidump (see CrashWatcher).
static constexpr DWORD crashDumpTimeout = 20000;
static constexpr DWORD abortExceptionCode = 0xE0414254; // "ABT"

static CrashSlot* crashSlot;
static HANDLE crashedEvent;
static HANDLE crashDumpDoneEvent;

static LONG WINAPI reportCrash(EXCEPTION_POINTERS* pointers)
{
    static LONG crashingThread;
    LONG threadID = ::GetCurrentThreadId();
    LONG firstThread = ::InterlockedCompareExchange(&crashingThread, threadID, 0);
    if (firstThread == threadID)
        return EXCEPTION_CONTINUE_SEARCH; // Crashed in here.
    if (!firstThread) {
        crashSlot->exceptionPointers = reinterpret_cast<uintptr_t>(pointers);
        crashSlot->threadID = threadID;
        ::SetEvent(crashedEvent);
    }
    ::WaitForSingleObject(crashDumpDoneEvent, crashDumpTimeout);
    return EXCEPTION_CONTINUE_SEARCH;
}

// abort() and the C runtime's parameter checks end the process without an exception a filter sees.
static void raiseAbortException()
{
    ::RaiseException(abortExceptionCode, EXCEPTION_NONCONTINUABLE, 0, nullptr);
}

static void installCrashReporter(const char* argument)
{
    HANDLE handles[3];
    for (auto& handle : handles) {
        char* end;
        handle = reinterpret_cast<HANDLE>(strtoull(argument, &end, 10));
        if (!handle || end == argument)
            return;
        argument = *end == ',' ? end + 1 : end;
    }
    crashSlot = static_cast<CrashSlot*>(::MapViewOfFile(handles[0], FILE_MAP_WRITE, 0, 0, sizeof(CrashSlot)));
    if (!crashSlot)
        return;
    crashedEvent = handles[1];
    crashDumpDoneEvent = handles[2];

    // Room for the filter when the stack ran out.
    ULONG stackGuarantee = 32 * 1024;
    ::SetThreadStackGuarantee(&stackGuarantee);
    ::SetUnhandledExceptionFilter(reportCrash);
    signal(SIGABRT, [](int) { raiseAbortException(); });
    _set_abort_behavior(0, _WRITE_ABORT_MSG);
    _set_purecall_handler(raiseAbortException);
}

void AuxiliaryProcess::platformInitialize(const AuxiliaryProcessInitializationParameters&)
{
    WTF::disableCRTDebugAssertDialog();
    // DLLs loaded by name come from the application's folder and System32 only: not from the
    // current directory or PATH, where a planted DLL could be picked up.
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}

bool AuxiliaryProcessMainCommon::parseCommandLine(int argc, char** argv)
{
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-clientIdentifier") && i + 1 < argc)
            m_parameters.connectionIdentifier = IPC::Connection::Identifier { reinterpret_cast<HANDLE>(parseIntegerAllowingTrailingJunk<uint64_t>(StringView::fromLatin1(argv[++i])).value_or(0)) };
        else if (!strcmp(argv[i], "-processIdentifier") && i + 1 < argc)
            m_parameters.processIdentifier = ObjectIdentifier<WebCore::ProcessIdentifierType>(parseIntegerAllowingTrailingJunk<uint64_t>(StringView::fromLatin1(argv[++i])).value_or(0));
        else if (!strcmp(argv[i], "-crashHandles") && i + 1 < argc)
            installCrashReporter(argv[++i]);
        else if (!strcmp(argv[i], "-configure-jsc-for-testing"))
            JSC::Config::configureForTesting();
        else if (!strcmp(argv[i], "-disable-jit"))
            JSC::ExecutableAllocator::disableJIT();
    }
    return true;
}

} // namespace WebKit
