/*
 * Copyright (C) 2027 Lyra contributors. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include <wtf/text/MakeString.h>
#include <wtf/text/StringView.h>

namespace WTF::FileSystemImpl {

// Windows takes paths of more than 259 characters (247 for a folder) only with this prefix, unless
// both the application and the system are set up for them. Only for calls that open or look at a file:
// the path itself stays as it is, as others compare it.
inline String pathForSystemCall(StringView path)
{
    constexpr unsigned longestShortPath = 240;
    if (path.length() <= longestShortPath || !isASCIIAlpha(path[0]) || path[1] != ':' || (path[2] != '\\' && path[2] != '/'))
        return path.toString();
    // With the prefix Windows takes the path as it is: only this separator, and ".." is a name.
    auto result = makeString("\\\\?\\"_s, path);
    result = makeStringByReplacingAll(result, '/', '\\');
    if (result.contains("\\..\\"_s) || result.contains("\\.\\"_s) || result.endsWith("\\.."_s))
        return path.toString();
    return result;
}

} // namespace WTF::FileSystemImpl
