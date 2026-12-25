/*
 * Copyright (C) 2006, 2007, 2013-2014 Apple Inc. All rights reserved.
 * Copyright (C) 2013 Xueqing Huang <huangxueqing@baidu.com>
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
#include "Pasteboard.h"

#include "BitmapInfo.h"
#include "CachedImage.h"
#include "ClipboardUtilitiesWin.h"
#include "Color.h"
#include "CommonAtomStrings.h"
#include "ContainerNodeInlines.h"
#include "Document.h"
#include "DocumentFragment.h"
#include "Editor.h"
#include "ElementInlines.h"
#include "HTMLNames.h"
#include "HTMLParserIdioms.h"
#include "HWndDC.h"
#include "HitTestResult.h"
#include "LocalFrameInlines.h"
#include "NotImplemented.h"
#include "PasteboardStrategy.h"
#include "PlatformStrategies.h"
#include "Range.h"
#include "RenderImage.h"
#include "SharedBuffer.h"
#include "SimpleRange.h"
#include "WCDataObject.h"
#include "WebCoreInstanceHandle.h"
#include "markup.h"
#include <pal/text/TextEncoding.h>
#include <wtf/StdLibExtras.h>
#include <wtf/URL.h>
#include <wtf/URLEscapeSequences.h>
#include <wtf/WindowsExtras.h>
#include <wtf/text/Base64.h>
#include <wtf/text/CString.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringView.h>
#include <wtf/text/win/WCharStringExtras.h>
#include <wtf/win/GDIObject.h>

namespace WebCore {

// We provide the IE clipboard types (URL and Text), and the clipboard types specified in the WHATWG Web Applications 1.0 draft
// see http://www.whatwg.org/specs/web-apps/current-work/ Section 6.3.5.3

static UINT HTMLClipboardFormat = 0;
static UINT BookmarkClipboardFormat = 0;
static UINT WebSmartPasteFormat = 0;

static LRESULT CALLBACK PasteboardOwnerWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    LRESULT lresult = 0;

    switch (message) {
    case WM_RENDERFORMAT:
        // This message comes when SetClipboardData was sent a null data handle 
        // and now it's come time to put the data on the clipboard.
        break;
    case WM_RENDERALLFORMATS:
        // This message comes when SetClipboardData was sent a null data handle
        // and now this application is about to quit, so it must put data on 
        // the clipboard before it exits.
        break;
    case WM_DESTROY:
        break;
    case WM_DRAWCLIPBOARD:
        break;
    case WM_CHANGECBCHAIN:
        break;
    default:
        lresult = DefWindowProc(hWnd, message, wParam, lParam);
        break;
    }
    return lresult;
}

// OLE's clipboard is closed to the AppContainer of a sandboxed web process; the clipboard itself is not.
static COMPtr<IDataObject> copyClipboardData(HWND owner)
{
    if (!::OpenClipboard(owner))
        return nullptr;
    COMPtr<WCDataObject> dataObject;
    WCDataObject::createInstance(&dataObject);
    for (auto* format : { plainTextWFormat(), plainTextFormat(), urlWFormat(), urlFormat(), htmlFormat(), filenameWFormat(), filenameFormat(), cfHDropFormat() }) {
        if (!::IsClipboardFormatAvailable(format->cfFormat))
            continue;
        HANDLE data = ::GetClipboardData(format->cfFormat);
        SIZE_T size = data ? ::GlobalSize(data) : 0;
        if (!size)
            continue;
        STGMEDIUM medium { };
        medium.tymed = TYMED_HGLOBAL;
        medium.hGlobal = ::GlobalAlloc(GMEM_MOVEABLE, size);
        if (!medium.hGlobal)
            continue;
        memcpySpan(std::span { static_cast<uint8_t*>(::GlobalLock(medium.hGlobal)), size }, std::span { static_cast<const uint8_t*>(::GlobalLock(data)), size });
        ::GlobalUnlock(data);
        ::GlobalUnlock(medium.hGlobal);
        if (FAILED(dataObject->SetData(format, &medium, TRUE)))
            ::GlobalFree(medium.hGlobal);
    }
    ::CloseClipboard();
    return COMPtr<IDataObject> { dataObject.get() };
}

std::unique_ptr<Pasteboard> Pasteboard::createForCopyAndPaste(std::unique_ptr<PasteboardContext>&& context)
{
    auto pasteboard = makeUnique<Pasteboard>(WTF::move(context));
    COMPtr<IDataObject> clipboardData;
    if (!SUCCEEDED(OleGetClipboard(&clipboardData)))
        clipboardData = copyClipboardData(pasteboard->m_owner);
    pasteboard->setExternalDataObject(clipboardData.get());
    return pasteboard;
}

#if ENABLE(DRAG_SUPPORT)
std::unique_ptr<Pasteboard> Pasteboard::createForDragAndDrop(std::unique_ptr<PasteboardContext>&& context)
{
    return makeUnique<Pasteboard>(WTF::move(context), DragDataMap { });
}

// static
std::unique_ptr<Pasteboard> Pasteboard::create(const DragData& dragData)
{
    if (dragData.platformData())
        return makeUnique<Pasteboard>(dragData.createPasteboardContext(), dragData.platformData());
    return makeUnique<Pasteboard>(dragData.createPasteboardContext(), dragData.dragDataMap());
}
#endif

void Pasteboard::finishCreatingPasteboard()
{
    WNDCLASS wc;
    memset(&wc, 0, sizeof(WNDCLASS));
    wc.lpfnWndProc    = PasteboardOwnerWndProc;
    wc.hInstance      = WebCore::instanceHandle();
    wc.lpszClassName  = L"PasteboardOwnerWindowClass";
    RegisterClass(&wc);

    m_owner = ::CreateWindow(L"PasteboardOwnerWindowClass", L"PasteboardOwnerWindow", 0, 0, 0, 0, 0,
        HWND_MESSAGE, 0, 0, 0);

    HTMLClipboardFormat = ::RegisterClipboardFormat(L"HTML Format");
    BookmarkClipboardFormat = ::RegisterClipboardFormat(L"UniformResourceLocatorW");
    WebSmartPasteFormat = ::RegisterClipboardFormat(L"WebKit Smart Paste Format");
}

Pasteboard::Pasteboard(std::unique_ptr<PasteboardContext>&& context)
    : m_context(WTF::move(context))
    , m_dataObject(0)
    , m_forCopyAndPaste(true)
    , m_changeCount(platformStrategies()->pasteboardStrategy()->changeCount(name()))
{
    finishCreatingPasteboard();
}

Pasteboard::Pasteboard(std::unique_ptr<PasteboardContext>&& context, IDataObject* dataObject)
    : m_context(WTF::move(context))
    , m_dataObject(dataObject)
{
    finishCreatingPasteboard();
}

Pasteboard::Pasteboard(std::unique_ptr<PasteboardContext>&& context, const DragDataMap& dataMap)
    : m_context(WTF::move(context))
    , m_dataObject(0)
    , m_dragDataMap(dataMap)
{
    finishCreatingPasteboard();
}

static void setDragData(DragDataMap& map, const FORMATETC* format, const String& data)
{
    map.set(format->cfFormat, Vector<String> { data });
}

static void setDragHTML(DragDataMap& map, const String& markup, const String& sourceURL)
{
    Vector<char> cfhtml;
    markupToCFHTML(markup, sourceURL, cfhtml);
    if (!cfhtml.isEmpty())
        setDragData(map, htmlFormat(), String::fromUTF8(cfhtml.span()));
}

static void setDragPlainText(DragDataMap& map, const String& text)
{
    String string = text;
    replaceNewlinesWithWindowsStyleNewlines(string);
    replaceNBSPWithSpace(string);
    setDragData(map, plainTextWFormat(), string);
}

static void setDragURL(DragDataMap& map, const URL& url, const String& passedTitle)
{
    String title = passedTitle;
    if (title.isEmpty()) {
        title = url.lastPathComponent().toString();
        if (title.isEmpty())
            title = url.host().toString();
    }
    setDragData(map, urlWFormat(), makeString(url.string(), '\n', title));
}

void Pasteboard::clear()
{
    if (!m_forCopyAndPaste) {
        m_dragDataMap.clear();
        return;
    }

    if (::OpenClipboard(m_owner)) {
        ::EmptyClipboard();
        ::CloseClipboard();
    }
}

enum ClipboardDataType { ClipboardDataTypeNone, ClipboardDataTypeURL, ClipboardDataTypeText, ClipboardDataTypeTextHTML };

static ClipboardDataType clipboardTypeFromMIMEType(const String& type)
{
    // two special cases for IE compatibility
    if (equalLettersIgnoringASCIICase(type, "text/plain"_s))
        return ClipboardDataTypeText;
    if (equalLettersIgnoringASCIICase(type, "text/uri-list"_s))
        return ClipboardDataTypeURL;
    if (equalLettersIgnoringASCIICase(type, "text/html"_s))
        return ClipboardDataTypeTextHTML;

    return ClipboardDataTypeNone;
}

void Pasteboard::clear(const String& type)
{
    if (m_forCopyAndPaste)
        return;

    switch (clipboardTypeFromMIMEType(type)) {
    case ClipboardDataTypeURL:
        m_dragDataMap.remove(urlWFormat()->cfFormat);
        m_dragDataMap.remove(urlFormat()->cfFormat);
        break;
    case ClipboardDataTypeText:
        m_dragDataMap.remove(plainTextFormat()->cfFormat);
        m_dragDataMap.remove(plainTextWFormat()->cfFormat);
        break;
    case ClipboardDataTypeTextHTML:
        m_dragDataMap.remove(htmlFormat()->cfFormat);
        break;
    case ClipboardDataTypeNone:
        break;
    }
}

bool Pasteboard::hasData()
{
    if (!m_dataObject && m_dragDataMap.isEmpty())
        return false;

    if (m_dataObject) {
        COMPtr<IEnumFORMATETC> itr;
        if (FAILED(m_dataObject->EnumFormatEtc(DATADIR_GET, &itr)))
            return false;

        if (!itr)
            return false;

        FORMATETC data;

        // IEnumFORMATETC::Next returns S_FALSE if there are no more items.
        if (itr->Next(1, &data, 0) == S_OK) {
            // There is at least one item in the IDataObject
            return true;
        }

        return false;
    }
    return !m_dragDataMap.isEmpty();
}

static void addMIMETypesForFormat(OrderedHashSet<String>& results, const FORMATETC& format)
{
    if (format.cfFormat == urlFormat()->cfFormat || format.cfFormat == urlWFormat()->cfFormat)
        results.add("text/uri-list"_s);
    if (format.cfFormat == plainTextWFormat()->cfFormat || format.cfFormat == plainTextFormat()->cfFormat)
        results.add(textPlainContentTypeAtom());
}

std::optional<PasteboardCustomData> Pasteboard::readPasteboardCustomData()
{
    if (!m_forCopyAndPaste) {
        auto found = m_dragDataMap.find(customDataClipboardFormat());
        if (found == m_dragDataMap.end() || found->value.isEmpty())
            return std::nullopt;
        auto data = base64Decode(found->value.first());
        if (!data)
            return std::nullopt;
        return PasteboardCustomData::fromPersistenceDecoder({ data->span() });
    }

    if (::IsClipboardFormatAvailable(customDataClipboardFormat()) && ::OpenClipboard(m_owner)) {
        if (HANDLE cbData = ::GetClipboardData(customDataClipboardFormat())) {
            size_t size = GlobalSize(cbData);
            auto data = static_cast<uint8_t*>(GlobalLock(cbData));
            auto customData = PasteboardCustomData::fromPersistenceDecoder({{ data, size }});

            GlobalUnlock(cbData);
            ::CloseClipboard();

            return customData;
        }
        ::CloseClipboard();
    }

    return std::nullopt;
}

int64_t Pasteboard::changeCount() const
{
    if (!m_forCopyAndPaste)
        return 0;

    return platformStrategies()->pasteboardStrategy()->changeCount(name());
}

Vector<String> Pasteboard::typesSafeForBindings(const String& origin)
{
    OrderedHashSet<String> domPasteboardTypes;

    std::optional<PasteboardCustomData> customData = readPasteboardCustomData();

    if (customData && customData->origin() == origin) {
        for (const auto& type : customData->orderedTypes())
            domPasteboardTypes.add(type);
    }

    if (!m_forCopyAndPaste) {
        if (m_dragDataMap.contains(plainTextWFormat()->cfFormat) || m_dragDataMap.contains(plainTextFormat()->cfFormat))
            domPasteboardTypes.add(textPlainContentTypeAtom());
        if (m_dragDataMap.contains(urlWFormat()->cfFormat) || m_dragDataMap.contains(urlFormat()->cfFormat))
            domPasteboardTypes.add("text/uri-list"_s);
        if (containsHTML(&m_dragDataMap))
            domPasteboardTypes.add(textHTMLContentTypeAtom());
        return copyToVector(domPasteboardTypes);
    }

    domPasteboardTypes.add(textPlainContentTypeAtom());
    domPasteboardTypes.add("text/uri-list"_s);
    domPasteboardTypes.add(textHTMLContentTypeAtom());

    return copyToVector(domPasteboardTypes);
}

Vector<String> Pasteboard::typesForLegacyUnsafeBindings()
{
    OrderedHashSet<String> results;

    if (!m_dataObject && m_dragDataMap.isEmpty())
        return Vector<String>();

    if (m_dataObject) {
        COMPtr<IEnumFORMATETC> itr;

        if (FAILED(m_dataObject->EnumFormatEtc(DATADIR_GET, &itr)))
            return Vector<String>();

        if (!itr)
            return Vector<String>();

        FORMATETC data;

        // IEnumFORMATETC::Next returns S_FALSE if there are no more items.
        while (itr->Next(1, &data, 0) == S_OK)
            addMIMETypesForFormat(results, data);
    } else {
        for (DragDataMap::const_iterator it = m_dragDataMap.begin(); it != m_dragDataMap.end(); ++it) {
            FORMATETC data;
            data.cfFormat = (*it).key;
            addMIMETypesForFormat(results, data);
        }
    }

    return copyToVector(results);
}

String Pasteboard::readOrigin()
{
    std::optional<PasteboardCustomData> customData = readPasteboardCustomData();

    if (customData)
        return customData->origin();

    return { };
}

String Pasteboard::readString(const String& type)
{
    if (!m_dataObject && m_dragDataMap.isEmpty())
        return emptyString();

    ClipboardDataType dataType = clipboardTypeFromMIMEType(type);
    if (dataType == ClipboardDataTypeText)
        return m_dataObject ? getPlainText(m_dataObject.get()) : getPlainText(&m_dragDataMap);
    if (dataType == ClipboardDataTypeURL)
        return m_dataObject ? getURL(m_dataObject.get(), DragData::DoNotConvertFilenames) : getURL(&m_dragDataMap, DragData::DoNotConvertFilenames);
    if (dataType == ClipboardDataTypeTextHTML) {
        String data = m_dataObject ? getTextHTML(m_dataObject.get()) : getTextHTML(&m_dragDataMap);
        if (!data.isEmpty())
            return data;
        return m_dataObject ? getCFHTML(m_dataObject.get()) : getCFHTML(&m_dragDataMap);
    }

    return emptyString();
}

String Pasteboard::readStringInCustomData(const String& type)
{
    std::optional<PasteboardCustomData> customData = readPasteboardCustomData();

    if (customData)
        return customData->readStringInCustomData(type);

    return { };
}

struct PasteboardFileCounter final : PasteboardFileReader {
    void readFilename(const String&) final { ++count; }
    void readBuffer(const String&, const String&, Ref<SharedBuffer>&&) final { ++count; }

    unsigned count { 0 };
};

Pasteboard::FileContentState Pasteboard::fileContentState()
{
    // FIXME: This implementation can be slightly more efficient by avoiding calls to DragQueryFileW.
    PasteboardFileCounter reader;
    read(reader);
    return reader.count ? FileContentState::MayContainFilePaths : FileContentState::NoFileOrImageData;
}

void Pasteboard::read(PasteboardFileReader& reader, std::optional<size_t>)
{
    if (m_dataObject) {
        STGMEDIUM medium;
        if (FAILED(m_dataObject->GetData(cfHDropFormat(), &medium)))
            return;

        HDROP hdrop = reinterpret_cast<HDROP>(GlobalLock(medium.hGlobal));
        if (!hdrop)
            return;

        WCHAR filename[MAX_PATH];
        UINT fileCount = DragQueryFileW(hdrop, 0xFFFFFFFF, 0, 0);
        for (UINT i = 0; i < fileCount; i++) {
            if (!DragQueryFileW(hdrop, i, filename, std::size(filename)))
                continue;
            reader.readFilename(filename);
        }

        GlobalUnlock(medium.hGlobal);
        ReleaseStgMedium(&medium);
        return;
    }
    auto list = m_dragDataMap.find(cfHDropFormat()->cfFormat);
    if (list == m_dragDataMap.end())
        return;

    for (auto& filename : list->value)
        reader.readFilename(filename);
}

void Pasteboard::writeString(const String& type, const String& data)
{
    if (m_forCopyAndPaste)
        return;

    switch (clipboardTypeFromMIMEType(type)) {
    case ClipboardDataTypeURL:
        setDragURL(m_dragDataMap, URL { data.impl() }, { });
        break;
    case ClipboardDataTypeText:
        setDragData(m_dragDataMap, plainTextWFormat(), data);
        break;
    case ClipboardDataTypeTextHTML:
        setDragHTML(m_dragDataMap, data, { });
        break;
    case ClipboardDataTypeNone:
        break;
    }
}

#if ENABLE(DRAG_SUPPORT)
void Pasteboard::setDragImage(DragImage&&, const IntPoint&)
{
    // Do nothing in Windows.
}
#endif

void Pasteboard::writeSelection(const std::optional<SimpleRange>& selectedRange, bool canSmartCopyOrDelete, LocalFrame& frame, ShouldSerializeSelectedTextForDataTransfer shouldSerializeSelectedTextForDataTransfer)
{
    clear();

    if (!selectedRange)
        return;

    if (!m_forCopyAndPaste) {
        setDragHTML(m_dragDataMap, serializePreservingVisualAppearance(*selectedRange, nullptr, AnnotateForInterchange::Yes), selectedRange->start.container->document().url().string());
        setDragPlainText(m_dragDataMap, frame.editor().selectedTextForDataTransfer());
        if (canSmartCopyOrDelete)
            setDragData(m_dragDataMap, smartPasteFormat(), emptyString());
        return;
    }

    // Put CF_HTML format on the pasteboard 
    if (::OpenClipboard(m_owner)) {
        Vector<char> data;
        // FIXME: Use ResolveURLs::YesExcludingURLsForPrivacy.
        markupToCFHTML(serializePreservingVisualAppearance(frame.selection().selection()),
            selectedRange->start.container->document().url().string(), data);
        HGLOBAL cbData = createGlobalData(data);
        if (!::SetClipboardData(HTMLClipboardFormat, cbData))
            ::GlobalFree(cbData);
        ::CloseClipboard();
    }

    // Put plain string on the pasteboard. CF_UNICODETEXT covers CF_TEXT as well
    String str = shouldSerializeSelectedTextForDataTransfer == IncludeImageAltTextForDataTransfer ? frame.editor().selectedTextForDataTransfer() : frame.editor().selectedText();
    replaceNewlinesWithWindowsStyleNewlines(str);
    replaceNBSPWithSpace(str);
    if (::OpenClipboard(m_owner)) {
        HGLOBAL cbData = createGlobalData(str);
        if (!::SetClipboardData(CF_UNICODETEXT, cbData))
            ::GlobalFree(cbData);
        ::CloseClipboard();
    }

    // enable smart-replacing later on by putting dummy data on the pasteboard
    if (canSmartCopyOrDelete) {
        if (::OpenClipboard(m_owner)) {
            ::SetClipboardData(WebSmartPasteFormat, 0);
            ::CloseClipboard();
        }
    }
}

void Pasteboard::writePlainText(const String& text, SmartReplaceOption smartReplaceOption)
{
    clear();

    if (!m_forCopyAndPaste) {
        setDragPlainText(m_dragDataMap, text);
        if (smartReplaceOption == CanSmartReplace)
            setDragData(m_dragDataMap, smartPasteFormat(), emptyString());
        return;
    }

    // Put plain string on the pasteboard. CF_UNICODETEXT covers CF_TEXT as well
    String str = text;
    replaceNewlinesWithWindowsStyleNewlines(str);
    if (::OpenClipboard(m_owner)) {
        HGLOBAL cbData = createGlobalData(str);
        if (!::SetClipboardData(CF_UNICODETEXT, cbData))
            ::GlobalFree(cbData);
        ::CloseClipboard();
    }

    // enable smart-replacing later on by putting dummy data on the pasteboard
    if (smartReplaceOption == CanSmartReplace) {
        if (::OpenClipboard(m_owner)) {
            ::SetClipboardData(WebSmartPasteFormat, 0);
            ::CloseClipboard();
        }
    }
}

void Pasteboard::write(const PasteboardURL& pasteboardURL)
{
    ASSERT(!pasteboardURL.url.isEmpty());

    clear();

    if (!m_forCopyAndPaste) {
        setDragURL(m_dragDataMap, pasteboardURL.url, pasteboardURL.title);
        setDragHTML(m_dragDataMap, urlToMarkup(pasteboardURL.url, pasteboardURL.title.isEmpty() ? pasteboardURL.url.string() : pasteboardURL.title), { });
        setDragData(m_dragDataMap, plainTextWFormat(), pasteboardURL.url.string());
        return;
    }

    String title(pasteboardURL.title);
    if (title.isEmpty()) {
        title = pasteboardURL.url.lastPathComponent().toString();
        if (title.isEmpty())
            title = pasteboardURL.url.host().toString();
    }

    // write to clipboard in format com.apple.safari.bookmarkdata to be able to paste into the bookmarks view with appropriate title
    if (::OpenClipboard(m_owner)) {
        HGLOBAL cbData = createGlobalData(pasteboardURL.url, title);
        if (!::SetClipboardData(BookmarkClipboardFormat, cbData))
            ::GlobalFree(cbData);
        ::CloseClipboard();
    }

    // write to clipboard in format CF_HTML to be able to paste into contenteditable areas as a link
    if (::OpenClipboard(m_owner)) {
        Vector<char> data;
        markupToCFHTML(urlToMarkup(pasteboardURL.url, title), emptyString(), data);
        HGLOBAL cbData = createGlobalData(data);
        if (!::SetClipboardData(HTMLClipboardFormat, cbData))
            ::GlobalFree(cbData);
        ::CloseClipboard();
    }

    // bare-bones CF_UNICODETEXT support
    if (::OpenClipboard(m_owner)) {
        HGLOBAL cbData = createGlobalData(pasteboardURL.url.string());
        if (!::SetClipboardData(CF_UNICODETEXT, cbData))
            ::GlobalFree(cbData);
        ::CloseClipboard();
    }
}

void Pasteboard::writeTrustworthyWebURLsPboardType(const PasteboardURL&)
{
    notImplemented();
}

bool Pasteboard::canSmartReplace()
{
    if (!m_forCopyAndPaste)
        return m_dragDataMap.contains(smartPasteFormat()->cfFormat);
    return ::IsClipboardFormatAvailable(WebSmartPasteFormat);
}

void Pasteboard::read(PasteboardPlainText& text, PlainTextURLReadingPolicy, std::optional<size_t> index)
{
    if (!m_forCopyAndPaste) {
        text.text = getPlainText(&m_dragDataMap);
        return;
    }

    if (index) {
        text.text = platformStrategies()->pasteboardStrategy()->readStringFromPasteboard(index.value_or(0), textPlainContentTypeAtom(), name(), context());
        return;
    }

    if (::IsClipboardFormatAvailable(CF_UNICODETEXT) && ::OpenClipboard(m_owner)) {
        if (HANDLE cbData = ::GetClipboardData(CF_UNICODETEXT)) {
            text.text = static_cast<wchar_t*>(GlobalLock(cbData));
            GlobalUnlock(cbData);
            ::CloseClipboard();
            return;
        }
        ::CloseClipboard();
    }

    if (::IsClipboardFormatAvailable(CF_TEXT) && ::OpenClipboard(m_owner)) {
        if (HANDLE cbData = ::GetClipboardData(CF_TEXT)) {
            // FIXME: This treats the characters as Latin-1, not UTF-8 or even Windows Latin-1. Is that the right encoding?
            text.text = String::fromLatin1(static_cast<char*>(GlobalLock(cbData)));
            GlobalUnlock(cbData);
            ::CloseClipboard();
            return;
        }
        ::CloseClipboard();
    }
}

RefPtr<DocumentFragment> Pasteboard::documentFragment(LocalFrame& frame, const SimpleRange& context, bool allowPlainText, bool& chosePlainText)
{
    chosePlainText = false;

    if (!m_forCopyAndPaste) {
        if (RefPtr fragment = fragmentFromHTML(protect(frame.document()).get(), &m_dragDataMap))
            return fragment;
        auto text = allowPlainText ? getPlainText(&m_dragDataMap) : String();
        if (text.isEmpty())
            return nullptr;
        chosePlainText = true;
        return createFragmentFromText(context, text);
    }

    if (::IsClipboardFormatAvailable(HTMLClipboardFormat) && ::OpenClipboard(m_owner)) {
        // get data off of clipboard
        HANDLE cbData = ::GetClipboardData(HTMLClipboardFormat);
        if (cbData) {
            std::span data { static_cast<uint8_t*>(GlobalLock(cbData)), ::GlobalSize(cbData) };
            String cfhtml(PAL::UTF8Encoding().decode(data));
            GlobalUnlock(cbData);
            ::CloseClipboard();

            return fragmentFromCFHTML(frame.document(), cfhtml);
        } else 
            ::CloseClipboard();
    }
     
    if (allowPlainText && ::IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        chosePlainText = true;
        if (::OpenClipboard(m_owner)) {
            HANDLE cbData = ::GetClipboardData(CF_UNICODETEXT);
            if (cbData) {
                auto* buffer = static_cast<wchar_t*>(GlobalLock(cbData));
                String str(buffer);
                GlobalUnlock(cbData);
                ::CloseClipboard();
                return createFragmentFromText(context, str);
            } else 
                ::CloseClipboard();
        }
    }

    if (allowPlainText && ::IsClipboardFormatAvailable(CF_TEXT)) {
        chosePlainText = true;
        if (::OpenClipboard(m_owner)) {
            HANDLE cbData = ::GetClipboardData(CF_TEXT);
            if (cbData) {
                char* buffer = static_cast<char*>(GlobalLock(cbData));
                auto str = String::fromLatin1(buffer);
                GlobalUnlock(cbData);
                ::CloseClipboard();
                return createFragmentFromText(context, str);
            } else
                ::CloseClipboard();
        }
    }

    return nullptr;
}

void Pasteboard::setExternalDataObject(IDataObject *dataObject)
{
    m_dataObject = dataObject;
}

void Pasteboard::writeURLForDrag(const URL& url, const String& title)
{
    setDragURL(m_dragDataMap, url, title);
    setDragData(m_dragDataMap, plainTextWFormat(), url.string());
}

void Pasteboard::writeMarkup(const String& markup)
{
    if (!m_forCopyAndPaste)
        setDragHTML(m_dragDataMap, markup, { });
}

void Pasteboard::write(const PasteboardWebContent&)
{
}

void Pasteboard::read(PasteboardWebContentReader& reader, WebContentReadingPolicy, std::optional<size_t>)
{
    reader.setContentOrigin(readOrigin());
    auto markup = readString(textHTMLContentTypeAtom());
    if (!markup.isEmpty())
        reader.readHTML(markup);
}

void Pasteboard::write(PasteboardImage&& pasteboardImage)
{
    if (!m_forCopyAndPaste)
        return;

    RefPtr bitmap = WTF::move(pasteboardImage.bitmap);
    if (!bitmap)
        return;

    auto size = bitmap->size();
    BitmapInfo bitmapInfo = BitmapInfo::create(size);
    void* pixels = nullptr;
    auto hBitmap = adoptGDIObject(::CreateDIBSection(nullptr, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0));
    if (!hBitmap || !pixels)
        return;

    size_t rowLength = size.width() * 4;
    auto destination = unsafeMakeSpan(static_cast<uint8_t*>(pixels), rowLength * size.height());
    auto source = bitmap->span();
    for (int y = 0; y < size.height(); ++y)
        memcpySpan(destination.subspan((size.height() - 1 - y) * rowLength, rowLength), source.subspan(y * bitmap->bytesPerRow(), rowLength));

    clear();

    if (::OpenClipboard(m_owner)) {
        ::SetClipboardData(CF_BITMAP, hBitmap.leak());
        ::CloseClipboard();
    }
}

void Pasteboard::write(const PasteboardBuffer&)
{
}

void Pasteboard::writeCustomData(const Vector<PasteboardCustomData>& data, PasteboardWriteType type)
{
    if (data.isEmpty() || data.size() > 1) {
        // We don't support more than one custom item in the clipboard.
        return;
    }

    if (type == PasteboardWriteType::AsyncClipboard) {
        m_changeCount = platformStrategies()->pasteboardStrategy()->writeCustomData(data, name(), context());
        return;
    }

    clear();

    const auto& customData = data.first();
    if (!m_forCopyAndPaste) {
        customData.forEachPlatformStringOrBuffer([&](auto& type, auto& stringOrBuffer) {
            if (auto* string = std::get_if<String>(&stringOrBuffer))
                writeString(type, *string);
        });
        if (customData.hasSameOriginCustomData() || !customData.origin().isEmpty())
            m_dragDataMap.set(customDataClipboardFormat(), Vector<String> { base64EncodeToString(customData.createSharedBuffer()->span()) });
        return;
    }

    if (::OpenClipboard(m_owner)) {
        customData.forEachPlatformStringOrBuffer([](auto& type, auto& stringOrBuffer) {
            if (!std::holds_alternative<String>(stringOrBuffer))
                return;

            ClipboardDataType dataType = clipboardTypeFromMIMEType(type);
            String str = std::get<String>(stringOrBuffer);
            replaceNewlinesWithWindowsStyleNewlines(str);
            HGLOBAL cbData;
            if (dataType == ClipboardDataTypeTextHTML) {
                Vector<char> cfhtml;
                markupToCFHTML(std::get<String>(stringOrBuffer), emptyString(), cfhtml);
                cbData = createGlobalData(cfhtml);
            } else
                cbData = createGlobalData(str);

            if (dataType == ClipboardDataTypeText) {
                if (cbData && !::SetClipboardData(CF_UNICODETEXT, cbData))
                    ::GlobalFree(cbData);
            } else if (dataType == ClipboardDataTypeURL) {
                if (cbData && !::SetClipboardData(BookmarkClipboardFormat, cbData))
                    ::GlobalFree(cbData);
            } else if (dataType == ClipboardDataTypeTextHTML) {
                if (cbData && !::SetClipboardData(HTMLClipboardFormat, cbData))
                    ::GlobalFree(cbData);
            }
        });

        if (customData.hasSameOriginCustomData() || !customData.origin().isEmpty()) {
            auto sharedBuffer = customData.createSharedBuffer();
            HGLOBAL cbData = createGlobalData(sharedBuffer->span());
            if (cbData && !::SetClipboardData(customDataClipboardFormat(), cbData))
                ::GlobalFree(cbData);
        }

        ::CloseClipboard();
    }
}

void Pasteboard::write(const Color&)
{
}

} // namespace WebCore
