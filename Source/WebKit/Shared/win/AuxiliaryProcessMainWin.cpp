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
#include <algorithm>
#include <array>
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
// The report is made right here: raised as an exception, it would not reach the filter with JavaScript
// on the stack (see reportCrashBelowJavaScript).
static void reportAbort()
{
    CONTEXT context;
    ::RtlCaptureContext(&context);
    EXCEPTION_RECORD record { };
    record.ExceptionCode = abortExceptionCode;
    record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    record.ExceptionAddress = reinterpret_cast<void*>(context.Rip);
    EXCEPTION_POINTERS pointers { &record, &context };
    reportCrash(&pointers);
    ::TerminateProcess(::GetCurrentProcess(), abortExceptionCode);
}

static DWORD64 moduleOf(DWORD64 address)
{
    void* base;
    return reinterpret_cast<DWORD64>(::RtlPcToFileHeader(reinterpret_cast<void*>(address), &base));
}

// None of them handles such exceptions (their handlers are for C++ and stack checks).
static std::array<DWORD64, 3> engineModules;

// Windows looks for a handler by walking the stack. Compiled JavaScript and the interpreter have no unwind
// data, so the walk ends at them, and the process with it: the filter, at the very end of the stack, is never
// asked. This handler is asked first and walks the stack the same way. It makes the report if the walk cannot
// get to the end and no code of another module, such as a driver that tries an address, could handle it.
static LONG CALLBACK reportCrashBelowJavaScript(EXCEPTION_POINTERS* pointers)
{
    switch (pointers->ExceptionRecord->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_STACK_OVERFLOW:
    case STATUS_HEAP_CORRUPTION:
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }

    static constexpr unsigned maximumFrames = 512;
    auto* teb = reinterpret_cast<NT_TIB*>(::NtCurrentTeb());
    auto stackLimit = reinterpret_cast<DWORD64>(teb->StackLimit);
    auto stackBase = reinterpret_cast<DWORD64>(teb->StackBase);
    CONTEXT context = *pointers->ContextRecord;
    for (unsigned i = 0; i < maximumFrames && context.Rip; ++i) {
        if (context.Rsp < stackLimit || context.Rsp > stackBase - sizeof(DWORD64) || context.Rsp % sizeof(DWORD64))
            return reportCrash(pointers);
        DWORD64 module;
        auto* function = ::RtlLookupFunctionEntry(context.Rip, &module, nullptr);
        if (!function) {
            // Only the innermost function can do without unwind data, if it leaves the stack alone. A call
            // through a bad pointer looks the same.
            static constexpr DWORD64 lowestAddress = 64 * 1024;
            auto caller = *reinterpret_cast<DWORD64*>(context.Rsp);
            if (!i && (context.Rip < lowestAddress || moduleOf(context.Rip)) && moduleOf(caller)) {
                context.Rip = caller;
                context.Rsp += sizeof(DWORD64);
                continue;
            }
            return reportCrash(pointers);
        }
        void* handlerData;
        DWORD64 establisherFrame;
        auto handler = ::RtlVirtualUnwind(UNW_FLAG_EHANDLER, module, context.Rip, function, &context, &handlerData, &establisherFrame, nullptr);
        if (handler && std::ranges::find(engineModules, module) == engineModules.end())
            return EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_SEARCH;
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
    engineModules = { moduleOf(reinterpret_cast<DWORD64>(&reportCrash)), reinterpret_cast<DWORD64>(::GetModuleHandleW(L"WebCore.dll")), reinterpret_cast<DWORD64>(::GetModuleHandleW(L"JavaScriptCore.dll")) };
    ::AddVectoredExceptionHandler(0, reportCrashBelowJavaScript);
    signal(SIGABRT, [](int) { reportAbort(); });
    _set_abort_behavior(0, _WRITE_ABORT_MSG);
    _set_purecall_handler(reportAbort);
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
