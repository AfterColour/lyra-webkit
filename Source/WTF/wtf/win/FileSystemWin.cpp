/*
 * Copyright (C) 2007-2017 Apple Inc. All rights reserved.
 * Copyright (C) 2008 Collabora, Ltd. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1.  Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 * 2.  Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 * 3.  Neither the name of Apple Inc. ("Apple") nor the names of
 *     its contributors may be used to endorse or promote products derived
 *     from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE AND ITS CONTRIBUTORS "AS IS" AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL APPLE OR ITS CONTRIBUTORS BE LIABLE FOR ANY
 * DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
 * ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include <wtf/FileSystem.h>

#include <io.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <sys/stat.h>
#include <windows.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/FileHandle.h>
#include <wtf/Function.h>
#include <wtf/HashMap.h>
#include <wtf/Lock.h>
#include <wtf/MappedFileData.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/StdLibExtras.h>
#include <wtf/text/CString.h>
#include <wtf/text/StringHash.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/win/WCharStringExtras.h>
#include <wtf/win/LongPathWin.h>
#include <wtf/win/PathWalker.h>

namespace WTF::FileSystemImpl {

static const ULONGLONG kSecondsFromFileTimeToTimet = 11644473600;

static bool getFindData(StringImpl* path, WIN32_FIND_DATAW& findData)
{
    HANDLE handle = FindFirstFileW(pathForSystemCall(path).wideCharacters().span().data(), &findData);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    FindClose(handle);
    return true;
}

static void fileCreationTimeFromFindData(const WIN32_FIND_DATAW& findData, time_t& time)
{
    ULARGE_INTEGER fileTime;
    fileTime.HighPart = findData.ftCreationTime.dwHighDateTime;
    fileTime.LowPart = findData.ftCreationTime.dwLowDateTime;

    // Information about converting time_t to FileTime is available at http://msdn.microsoft.com/en-us/library/ms724228%28v=vs.85%29.aspx
    time = fileTime.QuadPart / 10000000 - kSecondsFromFileTimeToTimet;
}

bool fileIDsAreEqual(std::optional<PlatformFileID>, std::optional<PlatformFileID>)
{
    // FIXME (246118): Implement this function properly.
    return true;
}

std::optional<WallTime> fileCreationTime(StringImpl* path)
{
    WIN32_FIND_DATAW findData;
    if (!getFindData(path, findData))
        return std::nullopt;

    time_t time = 0;
    fileCreationTimeFromFindData(findData, time);
    return WallTime::fromRawSeconds(time);
}

UTF8CString fileSystemRepresentation(StringImpl* path)
{
    auto characters = StringView(path).upconvertedCharacters();
    int size = WideCharToMultiByte(CP_UTF8, 0, wcharFrom(characters), length(path), 0, 0, 0, 0);

    std::span<char8_t> buffer;
    auto string = UTF8CString::newUninitialized(size, buffer);

    WideCharToMultiByte(CP_UTF8, 0, wcharFrom(characters), length(path), byteCast<char>(buffer).data(), buffer.size(), 0, 0);

    return string;
}

static RefPtr<StringImpl> storageDirectory(DWORD pathIdentifier)
{
    Vector<char16_t> buffer(MAX_PATH);
    if (FAILED(SHGetFolderPathW(nullptr, pathIdentifier | CSIDL_FLAG_CREATE, nullptr, 0, wcharFrom(buffer.mutableSpan().data()))))
        return nullptr;

    buffer.shrink(wcslen(wcharFrom(buffer.span().data())));
    RefPtr directory = StringImpl::adopt(WTF::move(buffer));

    directory = pathByAppendingComponent(directory, "Apple Computer\\WebKit"_s);
    if (!makeAllDirectories(directory.get()))
        return nullptr;

    return directory;
}

static RefPtr<StringImpl> cachedStorageDirectory(DWORD pathIdentifier)
{
    static HashMap<DWORD, RefPtr<StringImpl>> directories;

    HashMap<DWORD, RefPtr<StringImpl>>::iterator it = directories.find(pathIdentifier);
    if (it != directories.end())
        return it->value;

    RefPtr directory = storageDirectory(pathIdentifier);
    directories.add(pathIdentifier, directory);

    return directory;
}

static RefPtr<StringImpl> generateTemporaryPath(NOESCAPE const Function<bool(StringImpl*)>& action)
{
    wchar_t tempPath[MAX_PATH];
    int tempPathLength = ::GetTempPathW(std::size(tempPath), tempPath);
    if (tempPathLength <= 0 || static_cast<size_t>(tempPathLength) >= std::size(tempPath))
        return nullptr;

    RefPtr<StringImpl> proposedPath;
    do {
        wchar_t tempFile[] = L"XXXXXXXX.tmp"; // Use 8.3 style name (more characters aren't helpful due to 8.3 short file names)
        const int randomPartLength = 8;
        cryptographicallyRandomValues({ reinterpret_cast<uint8_t*>(tempFile), randomPartLength * sizeof(wchar_t) });

        // Limit to valid filesystem characters, also excluding others that could be problematic, like punctuation.
        // don't include both upper and lowercase since Windows file systems are typically not case sensitive.
        const char validChars[] = "0123456789abcdefghijklmnopqrstuvwxyz";
        for (int i = 0; i < randomPartLength; ++i)
            tempFile[i] = validChars[tempFile[i] % (sizeof(validChars) - 1)];

        ASSERT(wcslen(tempFile) == std::size(tempFile) - 1);

        proposedPath = pathByAppendingComponent(String(tempPath), String(tempFile));
        if (isEmpty(proposedPath))
            break;
    } while (!action(proposedPath.get()));

    return proposedPath;
}

std::pair<RefPtr<StringImpl>, FileHandle> openTemporaryFile(StringView, StringView suffix, StringImpl*)
{
    // FIXME: Suffix is not supported, but OK for now since the code using it is macOS-port-only.
    ASSERT_UNUSED(suffix, suffix.isEmpty());

    FileHandle handle;

    RefPtr proposedPath = generateTemporaryPath([&handle](StringImpl* proposedPath) {
        // use CREATE_NEW to avoid overwriting an existing file with the same name
        handle = FileHandle::adopt(::CreateFileW(wideCharacters(proposedPath).span().data(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));

        return handle || GetLastError() == ERROR_ALREADY_EXISTS;
    });

    if (!handle)
        return { nullptr, FileHandle() };

    return { proposedPath, WTF::move(handle) };
}

struct BrokeredFile {
    Win32Handle handle;
    bool writable { false };
};

static Lock brokeredFilesLock;

static HashMap<String, BrokeredFile>& brokeredFiles() WTF_REQUIRES_LOCK(brokeredFilesLock)
{
    static NeverDestroyed<HashMap<String, BrokeredFile>> files;
    return files;
}

void addBrokeredFile(const String& path, Win32Handle&& handle, bool writable)
{
    if (path.isEmpty() || !handle)
        return;
    Locker locker { brokeredFilesLock };
    brokeredFiles().set(path, BrokeredFile { WTF::move(handle), writable });
}

static Vector<String>& brokeredPaths() WTF_REQUIRES_LOCK(brokeredFilesLock)
{
    static NeverDestroyed<Vector<String>> paths;
    return paths;
}

static Function<Win32Handle(const String&)>& brokeredPathOpener()
{
    static NeverDestroyed<Function<Win32Handle(const String&)>> opener;
    return opener;
}

void setBrokeredPathOpener(Function<Win32Handle(const String&)>&& opener)
{
    ASSERT(!brokeredPathOpener());
    brokeredPathOpener() = WTF::move(opener);
}

void addBrokeredPath(const String& path)
{
    if (path.isEmpty())
        return;
    Locker locker { brokeredFilesLock };
    if (!brokeredPaths().contains(path))
        brokeredPaths().append(path);
}

// The path as the other process knows it, or null if it is not one to ask for. Paths made from
// file URLs have slashes in place of backslashes.
static String pathToOpenByBroker(const String& originalPath)
{
    Locker locker { brokeredFilesLock };
    if (brokeredPaths().isEmpty())
        return { };
    auto path = makeStringByReplacingAll(originalPath, '/', '\\');
    bool isBrokered = brokeredPaths().containsIf([&](auto& brokeredPath) {
        if (!path.startsWith(brokeredPath))
            return false;
        return path.length() == brokeredPath.length() || brokeredPath.endsWith('\\') || path[brokeredPath.length()] == '\\';
    });
    return isBrokered ? path : String { };
}

// Not with the lock held: the opener waits for the other process.
static Win32Handle openBrokeredPath(const String& originalPath)
{
    auto path = pathToOpenByBroker(originalPath);
    if (path.isNull() || !brokeredPathOpener())
        return { };
    return brokeredPathOpener()(path);
}

static std::optional<FileHandle> openBrokeredFile(const String& path, FileOpenMode mode)
{
    if (mode == FileOpenMode::Read) {
        if (auto file = openBrokeredPath(path))
            return FileHandle::adopt(file.leak());
        return std::nullopt;
    }

    Locker locker { brokeredFilesLock };
    auto& files = brokeredFiles();
    if (files.isEmpty())
        return std::nullopt;
    auto iterator = files.find(path);
    if (iterator == files.end() || !iterator->value.writable)
        return std::nullopt;

    auto file = FileHandle::adopt(files.take(iterator).handle.leak());
    if (mode == FileOpenMode::Truncate && !file.truncate(0))
        return FileHandle { };
    return file;
}

static std::optional<BrokeredFileStatus> statusOfOpenFile(const Win32Handle& file)
{
    BY_HANDLE_FILE_INFORMATION information { };
    if (!::GetFileInformationByHandle(file.get(), &information))
        return std::nullopt;

    ULARGE_INTEGER size;
    size.HighPart = information.nFileSizeHigh;
    size.LowPart = information.nFileSizeLow;
    ULARGE_INTEGER writeTime;
    writeTime.HighPart = information.ftLastWriteTime.dwHighDateTime;
    writeTime.LowPart = information.ftLastWriteTime.dwLowDateTime;
    // FILETIME counts 100 ns intervals since 1601-01-01.
    constexpr uint64_t unixEpochAsFileTime = 116444736000000000;
    double secondsSinceUnixEpoch = (static_cast<double>(writeTime.QuadPart) - unixEpochAsFileTime) / 10000000;

    return BrokeredFileStatus {
        size.QuadPart,
        WallTime::fromRawSeconds(secondsSinceUnixEpoch),
        !!(information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
    };
}

std::optional<BrokeredFileStatus> brokeredFileStatus(const String& path)
{
    {
        Locker locker { brokeredFilesLock };
        auto& files = brokeredFiles();
        if (auto iterator = files.find(path); iterator != files.end())
            return statusOfOpenFile(iterator->value.handle);
    }
    if (auto file = openBrokeredPath(path))
        return statusOfOpenFile(file);
    return std::nullopt;
}

void traverseBrokeredDirectory(const String& path, NOESCAPE const Function<void(StringImpl*, FileType)>& function)
{
    auto directory = openBrokeredPath(path);
    if (!directory)
        return;

    // The structure's own size is spare, as the last entry can be shorter than it.
    constexpr size_t bufferSize = 64 * KB;
    Vector<uint64_t> buffer((bufferSize + sizeof(FILE_FULL_DIR_INFO)) / sizeof(uint64_t));
    while (::GetFileInformationByHandleEx(directory.get(), FileFullDirectoryInfo, buffer.mutableSpan().data(), bufferSize)) {
        auto bytes = asByteSpan(buffer.span());
        while (true) {
            auto& entry = reinterpretCastSpanStartTo<const FILE_FULL_DIR_INFO>(bytes);
            auto nameBytes = bytes.subspan(offsetof(FILE_FULL_DIR_INFO, FileName), entry.FileNameLength);
            String name { spanReinterpretCast<const char16_t>(nameBytes) };
            if (name != "."_s && name != ".."_s) {
                // For a reparse point EaSize is its tag. Files kept in a cloud have one too, and are files.
                bool isLink = entry.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && IsReparseTagNameSurrogate(entry.EaSize);
                bool isDirectory = entry.FileAttributes & FILE_ATTRIBUTE_DIRECTORY;
                function(name.impl(), isLink ? FileType::SymbolicLink : isDirectory ? FileType::Directory : FileType::Regular);
            }
            if (!entry.NextEntryOffset)
                break;
            skip(bytes, entry.NextEntryOffset);
        }
    }
}

FileHandle openFile(StringImpl* path, FileOpenMode mode, FileAccessPermission, OptionSet<FileLockMode> lockMode, bool failIfFileExists)
{
    if (auto file = openBrokeredFile(path, mode))
        return WTF::move(*file);

    DWORD desiredAccess = 0;
    DWORD creationDisposition = 0;
    DWORD shareMode = 0;
    switch (mode) {
    case FileOpenMode::Read:
        desiredAccess = GENERIC_READ;
        creationDisposition = OPEN_EXISTING;
        // As on other systems: a file that somebody writes to can be read.
        shareMode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        break;
    case FileOpenMode::Truncate:
        desiredAccess = GENERIC_WRITE;
        creationDisposition = CREATE_ALWAYS;
        break;
    case FileOpenMode::ReadWrite:
        desiredAccess = GENERIC_READ | GENERIC_WRITE;
        creationDisposition = OPEN_ALWAYS;
        shareMode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        break;
    }

    if (failIfFileExists)
        creationDisposition = CREATE_NEW;

    return FileHandle::adopt(CreateFile(pathForSystemCall(path).wideCharacters().span().data(), desiredAccess, shareMode, nullptr, creationDisposition, FILE_ATTRIBUTE_NORMAL, nullptr), lockMode);
}

RefPtr<StringImpl> localUserSpecificStorageDirectory()
{
    return cachedStorageDirectory(CSIDL_LOCAL_APPDATA);
}

RefPtr<StringImpl> roamingUserSpecificStorageDirectory()
{
    return cachedStorageDirectory(CSIDL_APPDATA);
}

std::optional<int32_t> getFileDeviceId(StringImpl* fsFile)
{
    auto handle = openFile(fsFile, FileOpenMode::Read);
    if (!handle)
        return std::nullopt;

    BY_HANDLE_FILE_INFORMATION fileInformation = { };
    if (!::GetFileInformationByHandle(handle.platformHandle(), &fileInformation))
        return std::nullopt;

    return fileInformation.dwVolumeSerialNumber;
}

RefPtr<StringImpl> createTemporaryDirectory()
{
    return generateTemporaryPath([](StringImpl* proposedPath) {
        return makeAllDirectories(proposedPath);
    });
}

std::optional<uint32_t> volumeFileBlockSize(StringImpl* path)
{
    DWORD sectorsPerCluster, bytesPerSector, freeClusters, totalClusters;
    if (!GetDiskFreeSpaceW(wideCharacters(path).span().data(), &sectorsPerCluster, &bytesPerSector, &freeClusters, &totalClusters))
        return std::nullopt;

    return sectorsPerCluster * bytesPerSector;
}

} // namespace WTF::FileSystemImpl
