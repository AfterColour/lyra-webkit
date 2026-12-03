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
#include "RemoteUserFileProvider.h"

#include "NetworkConnectionToWebProcessMessages.h"
#include "NetworkProcessConnection.h"
#include "WebProcess.h"
#include <wtf/NeverDestroyed.h>

namespace WebKit {

void RemoteUserFileProvider::install()
{
    static NeverDestroyed<RemoteUserFileProvider> provider;
    setSingleton(provider.get());
}

auto RemoteUserFileProvider::getInfo(const String& path) -> std::optional<Info>
{
    auto sendResult = protect(WebProcess::singleton().ensureNetworkProcessConnection().connection())->sendSync(Messages::NetworkConnectionToWebProcess::UserFileInfo(path), 0);
    auto [exists, isDirectory, isSymbolicLink, modificationTime] = sendResult.takeReplyOr(false, false, false, std::nullopt);
    if (!exists)
        return std::nullopt;
    auto targetType = isDirectory ? FileSystem::FileType::Directory : FileSystem::FileType::Regular;
    return Info { isSymbolicLink ? FileSystem::FileType::SymbolicLink : targetType, targetType, modificationTime };
}

auto RemoteUserFileProvider::getChildren(const String& path) -> Children
{
    auto sendResult = protect(WebProcess::singleton().ensureNetworkProcessConnection().connection())->sendSync(Messages::NetworkConnectionToWebProcess::UserFileChildren(path), 0);
    auto [directories, files] = sendResult.takeReplyOr(Vector<String> { }, Vector<String> { });
    Children children;
    for (auto& name : directories)
        children.append({ name, FileSystem::FileType::Directory });
    for (auto& name : files)
        children.append({ name, FileSystem::FileType::Regular });
    return children;
}

} // namespace WebKit
