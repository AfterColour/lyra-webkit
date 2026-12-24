/*
 * Copyright (C) 2007-2020 Apple Inc. All rights reserved.
 * Copyright (C) 2012 Baidu Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#include "config.h"
#include "DragData.h"

#include "COMPtr.h"
#include "ClipboardUtilitiesWin.h"
#include "WCDataObject.h"
#include <objidl.h>
#include <pal/text/TextEncoding.h>
#include <shlwapi.h>
#include <wininet.h>
#include <wtf/FileSystem.h>
#include <wtf/Forward.h>
#include <wtf/HashMap.h>
#include <wtf/RefPtr.h>
#include <wtf/text/WTFString.h>

namespace WebCore {

DragData::DragData(const DragDataMap& data, const IntPoint& clientPosition, const IntPoint& globalPosition, OptionSet<DragOperation> sourceOperationMask, OptionSet<DragApplicationFlags> flags, OptionSet<DragDestinationAction> destinationActionMask, std::optional<PageIdentifier> pageID)
    : m_clientPosition(clientPosition)
    , m_globalPosition(globalPosition)
    , m_platformDragData(0)
    , m_draggingSourceOperationMask(sourceOperationMask)
    , m_applicationFlags(flags)
    , m_dragDestinationActionMask(destinationActionMask)
    , m_pageID(pageID)
    , m_dragDataMap(data)
{
}

bool DragData::containsURL(FilenameConversionPolicy filenamePolicy) const
{
    if (m_platformDragData)
        return SUCCEEDED(m_platformDragData->QueryGetData(urlWFormat())) 
            || SUCCEEDED(m_platformDragData->QueryGetData(urlFormat()))
            || (filenamePolicy == ConvertFilenames
                && (SUCCEEDED(m_platformDragData->QueryGetData(filenameWFormat()))
                    || SUCCEEDED(m_platformDragData->QueryGetData(filenameFormat()))));
    return m_dragDataMap.contains(urlWFormat()->cfFormat) || m_dragDataMap.contains(urlFormat()->cfFormat)
        || (filenamePolicy == ConvertFilenames && (m_dragDataMap.contains(filenameWFormat()->cfFormat) || m_dragDataMap.contains(filenameFormat()->cfFormat)));
}

DragDataMap DragData::readDataObject(IDataObject* dataObject)
{
    DragDataMap map;
    COMPtr<IEnumFORMATETC> formats;
    if (FAILED(dataObject->EnumFormatEtc(DATADIR_GET, &formats)) || !formats)
        return map;

    FORMATETC format;
    while (formats->Next(1, &format, nullptr) == S_OK) {
        if (format.ptd)
            ::CoTaskMemFree(format.ptd);
        // The names of files come only from CF_HDROP.
        if (!format.cfFormat || map.contains(format.cfFormat) || format.cfFormat == filenameFormat()->cfFormat || format.cfFormat == filenameWFormat()->cfFormat)
            continue;
        Vector<String> dataStrings;
        getClipboardData(dataObject, &format, dataStrings);
        if (!dataStrings.isEmpty())
            map.set(format.cfFormat, WTF::move(dataStrings));
    }
    return map;
}

COMPtr<IDataObject> DragData::createDataObject(const DragDataMap& map)
{
    COMPtr<WCDataObject> dataObject;
    WCDataObject::createInstance(&dataObject);
    for (auto* format : { urlWFormat(), htmlFormat(), plainTextWFormat(), customDataFormat(), smartPasteFormat() }) {
        auto found = map.find(format->cfFormat);
        if (found != map.end() && !found->value.isEmpty())
            setClipboardData(dataObject.get(), format->cfFormat, found->value);
    }
    return COMPtr<IDataObject> { dataObject.get() };
}

unsigned DragData::fileListFormat()
{
    return CF_HDROP;
}

DragDataMap DragData::withoutContents(const DragDataMap& map)
{
    DragDataMap result;
    for (auto& [format, strings] : map) {
        if (format == fileListFormat())
            result.set(format, strings.map([](auto& path) { return String { FileSystem::pathFileName(path.impl()) }; }));
        else if (format == customDataClipboardFormat())
            result.set(format, strings); // Its types are visible to pages of the origin that started the drag.
        else
            result.set(format, Vector<String> { emptyString() });
    }
    return result;
}

String DragData::asURL(FilenameConversionPolicy filenamePolicy, String* title) const
{
    return (m_platformDragData) ? getURL(m_platformDragData, filenamePolicy, title) : getURL(&m_dragDataMap, filenamePolicy, title);
}

bool DragData::containsFiles() const
{
    return (m_platformDragData) ? SUCCEEDED(m_platformDragData->QueryGetData(cfHDropFormat())) : m_dragDataMap.contains(cfHDropFormat()->cfFormat);
}

unsigned DragData::numberOfFiles() const
{
    return asFilenames().size();
}

Vector<String> DragData::asFilenames() const
{
    Vector<String> result;

    if (m_platformDragData) {
        getClipboardData(m_platformDragData, cfHDropFormat(), result);
        return result;
    }
    result = m_dragDataMap.get(cfHDropFormat()->cfFormat);

    return result;
}

bool DragData::containsPlainText() const
{
    if (m_platformDragData)
        return SUCCEEDED(m_platformDragData->QueryGetData(plainTextWFormat()))
            || SUCCEEDED(m_platformDragData->QueryGetData(plainTextFormat()));
    return m_dragDataMap.contains(plainTextWFormat()->cfFormat) || m_dragDataMap.contains(plainTextFormat()->cfFormat);
}

String DragData::asPlainText() const
{
    return (m_platformDragData) ? getPlainText(m_platformDragData) : getPlainText(&m_dragDataMap);
}

bool DragData::containsColor() const
{
    return false;
}

bool DragData::canSmartReplace() const
{
    if (m_platformDragData)
        return SUCCEEDED(m_platformDragData->QueryGetData(smartPasteFormat()));
    return m_dragDataMap.contains(smartPasteFormat()->cfFormat);
}

bool DragData::containsCompatibleContent(DraggingPurpose purpose) const
{
    if (purpose == DraggingPurpose::ForFileUpload)
        return containsFiles();
    return containsPlainText() || containsURL()
        || ((m_platformDragData) ? (containsHTML(m_platformDragData) || containsFilenames(m_platformDragData))
            : (containsHTML(&m_dragDataMap) || containsFilenames(&m_dragDataMap)))
        || containsColor();
}

Color DragData::asColor() const
{
    return Color();
}

bool DragData::shouldMatchStyleOnDrop() const
{
    return false;
}

}
