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

#pragma once

#include "ProcessLauncher.h"
#include <wtf/Noncopyable.h>
#include <wtf/Vector.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/win/Win32Handle.h>

namespace WebKit {

// Saves a minidump when a process of WebKit's crashes, if the embedder asks for it with two
// environment variables: WEBKIT_CRASH_HANDLER, a program that writes it, and
// WEBKIT_CRASH_DIRECTORY, where to. The program is started with
//     --crash-dump <process> <thread id> <exception pointers> <dump file> <text file> <name>
// where the process and the files are inherited handles and the pointers are an address in the
// process. It runs outside the UI process, and at low integrity for web content, since what it
// reads may come from an exploited process.
class CrashWatcher {
    WTF_MAKE_NONCOPYABLE(CrashWatcher);
public:
    // Null when the embedder did not ask.
    static std::unique_ptr<CrashWatcher> create(ProcessLauncher::ProcessType);
    ~CrashWatcher();

    // Before the process starts: handles it has to inherit, and how it learns of them.
    const Vector<HANDLE, 3>& inheritedHandles() const { return m_childHandles; }
    void appendArguments(StringBuilder&) const;

    // After it started. Watches it, on a thread of its own, until it exits.
    static void watch(std::unique_ptr<CrashWatcher>&&, HANDLE process, DWORD processID, Win32Handle&& helperToken);

private:
    explicit CrashWatcher(ProcessLauncher::ProcessType);
    bool initialize();
    void closeChildHandles();
    void run();
    void saveDump();
    void noteExitCode(DWORD);
    Win32Handle createFile(const wchar_t* extension) const;

    const ProcessLauncher::ProcessType m_processType;
    std::wstring m_helper;
    std::wstring m_directory;
    Win32Handle m_section;
    Win32Handle m_crashed;
    Win32Handle m_done;
    Win32Handle m_process;
    Win32Handle m_helperToken;
    DWORD m_processID { 0 };
    Vector<HANDLE, 3> m_childHandles;
};

} // namespace WebKit
