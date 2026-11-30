/*
 * Copyright (C) 2026 Lyra.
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

// Speech synthesis on Windows through SAPI 5: the desktop voices and the OneCore ones (the
// voices Windows Settings installs), spoken asynchronously; SAPI reports progress on the thread
// that made the voice (the UI process main thread, which pumps messages).

#include "config.h"
#include "PlatformSpeechSynthesizer.h"

#if ENABLE(SPEECH_SYNTHESIS) && PLATFORM(WIN)

#include "COMPtr.h"
#include "PlatformSpeechSynthesisUtterance.h"
#include "PlatformSpeechSynthesisVoice.h"
#include <cmath>
#include <sapi.h>
#include <wtf/HashMap.h>
#include <wtf/HashSet.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/StringHash.h>

namespace WebCore {

static constexpr ASCIILiteral uriPrefix = "urn:webkit-tts:sapi:"_s;
static constexpr const wchar_t* oneCoreVoices = L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Speech_OneCore\\Voices";

class SapiSpeechWrapper {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(SapiSpeechWrapper);
    WTF_MAKE_NONCOPYABLE(SapiSpeechWrapper);
public:
    explicit SapiSpeechWrapper(const PlatformSpeechSynthesizer&);
    ~SapiSpeechWrapper();

    Vector<Ref<PlatformSpeechSynthesisVoice>> initializeVoiceList();
    void speakUtterance(RefPtr<PlatformSpeechSynthesisUtterance>&&);
    void pause();
    void resume();
    void cancel();

private:
    static void CALLBACK notify(WPARAM, LPARAM);
    void handleEvents();
    void addVoices(const wchar_t* category, bool isDefaultCategory, Vector<Ref<PlatformSpeechSynthesisVoice>>&, HashSet<String>& names);
    void finish(bool error);

    const PlatformSpeechSynthesizer& m_platformSynthesizer;
    COMPtr<ISpVoice> m_voice;
    HashMap<String, COMPtr<ISpObjectToken>> m_tokens;
    RefPtr<PlatformSpeechSynthesisUtterance> m_utterance;
    ULONG m_stream { 0 };            // the stream of m_utterance; 0: none
    // SAPI numbers streams per queue, so after a purge the next utterance can get the number of
    // the purged one, whose late events would then end it. Each utterance's XML therefore starts
    // and ends with a bookmark of its own number: 2 * m_mark and 2 * m_mark + 1.
    long m_mark { 0 };
    bool m_heardStart { false };     // the start bookmark of m_utterance came
    bool m_startSent { false };
    bool m_bookmarks { false };      // the voice reports bookmarks (else streams have to do)
    bool m_paused { false };
    size_t m_prefixLength { 0 };     // the XML put before the text
    Vector<unsigned> m_textIndex;    // per character of the escaped text: its index in the utterance
};

SapiSpeechWrapper::SapiSpeechWrapper(const PlatformSpeechSynthesizer& synthesizer)
    : m_platformSynthesizer(synthesizer)
{
    // (S_FALSE or RPC_E_CHANGED_MODE when the thread has COM already: SAPI works in either.)
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_ISpVoice, reinterpret_cast<void**>(&m_voice))) || !m_voice) {
        WTFLogAlways("speech synthesis: no SAPI voice object");
        m_voice = nullptr;
        return;
    }
    const ULONGLONG interest = SPFEI(SPEI_START_INPUT_STREAM) | SPFEI(SPEI_END_INPUT_STREAM)
        | SPFEI(SPEI_TTS_BOOKMARK) | SPFEI(SPEI_WORD_BOUNDARY) | SPFEI(SPEI_SENTENCE_BOUNDARY);
    m_voice->SetInterest(interest, interest);
    m_voice->SetNotifyCallbackFunction(&SapiSpeechWrapper::notify, 0, reinterpret_cast<LPARAM>(this));
}

SapiSpeechWrapper::~SapiSpeechWrapper()
{
    if (!m_voice)
        return;
    m_voice->SetNotifySink(nullptr);
    m_voice->Speak(nullptr, SPF_ASYNC | SPF_PURGEBEFORESPEAK, nullptr);
}

void SapiSpeechWrapper::addVoices(const wchar_t* category, bool isDefaultCategory, Vector<Ref<PlatformSpeechSynthesisVoice>>& voices, HashSet<String>& names)
{
    COMPtr<ISpObjectTokenCategory> tokenCategory;
    if (FAILED(CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL, IID_ISpObjectTokenCategory, reinterpret_cast<void**>(&tokenCategory))) || !tokenCategory)
        return;
    if (FAILED(tokenCategory->SetId(category, FALSE)))
        return;
    String defaultId;
    if (isDefaultCategory) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(tokenCategory->GetDefaultTokenId(&id)) && id) {
            defaultId = String(id);
            CoTaskMemFree(id);
        }
    }
    COMPtr<IEnumSpObjectTokens> tokens;
    if (FAILED(tokenCategory->EnumTokens(nullptr, nullptr, &tokens)) || !tokens)
        return;
    for (;;) {
        COMPtr<ISpObjectToken> token;
        ULONG fetched = 0;
        if (tokens->Next(1, &token, &fetched) != S_OK || !fetched || !token)
            break;
        LPWSTR text = nullptr;
        String name, id, lang;
        if (SUCCEEDED(token->GetStringValue(nullptr, &text)) && text) {
            name = String(text);
            CoTaskMemFree(text);
        }
        if (SUCCEEDED(token->GetId(&text)) && text) {
            id = String(text);
            CoTaskMemFree(text);
        }
        COMPtr<ISpDataKey> attributes;
        if (SUCCEEDED(token->OpenKey(L"Attributes", &attributes)) && attributes) {
            // "409" or "409;9": hexadecimal LCIDs, the first is the voice's language.
            if (SUCCEEDED(attributes->GetStringValue(L"Language", &text)) && text) {
                const LCID lcid = static_cast<LCID>(wcstoul(text, nullptr, 16));
                CoTaskMemFree(text);
                wchar_t locale[LOCALE_NAME_MAX_LENGTH] = { };
                if (LCIDToLocaleName(lcid, locale, LOCALE_NAME_MAX_LENGTH, 0) > 0)
                    lang = String(locale);
            }
            if (name.isEmpty() && SUCCEEDED(attributes->GetStringValue(L"Name", &text)) && text) {
                name = String(text);
                CoTaskMemFree(text);
            }
        }
        if (name.isEmpty() || id.isEmpty() || !names.add(name).isNewEntry)
            continue;                                    // (a OneCore voice that is a desktop one too)
        const String uri = makeString(uriPrefix, id);
        const bool isDefault = !defaultId.isEmpty() && equalIgnoringASCIICase(defaultId, id);
        voices.append(PlatformSpeechSynthesisVoice::create(uri, name, lang, true, isDefault));
        m_tokens.set(uri, WTF::move(token));
    }
}

Vector<Ref<PlatformSpeechSynthesisVoice>> SapiSpeechWrapper::initializeVoiceList()
{
    Vector<Ref<PlatformSpeechSynthesisVoice>> voices;
    m_tokens.clear();
    if (!m_voice)
        return voices;
    HashSet<String> names;
    addVoices(SPCAT_VOICES, true, voices, names);
    addVoices(oneCoreVoices, false, voices, names);
    return voices;
}

void SapiSpeechWrapper::speakUtterance(RefPtr<PlatformSpeechSynthesisUtterance>&& utterance)
{
    if (!utterance)
        return;
    RefPtr client = m_platformSynthesizer.client();
    if (!m_voice) {
        if (client)
            client->speakingErrorOccurred(*utterance);
        return;
    }
    if (m_utterance)
        cancel();

    if (utterance->voice()) {
        auto it = m_tokens.find(utterance->voice()->voiceURI());
        if (it != m_tokens.end())
            m_voice->SetVoice(it->value.get());
    } else
        m_voice->SetVoice(nullptr);                      // the system's default voice
    m_voice->SetVolume(static_cast<USHORT>(std::lround(std::clamp(utterance->volume(), 0.0f, 1.0f) * 100)));
    // SAPI's rate -10..10 is about 3x slower..faster; the page's 0.1..10 is a multiple of normal.
    const double rate = std::clamp(10.0 * std::log(std::max(utterance->rate(), 0.1f)) / std::log(3.0), -10.0, 10.0);
    m_voice->SetRate(static_cast<long>(std::lround(rate)));

    // The text as SAPI XML, for the pitch (-10..10; the page's 0..2 with 1 normal): escaped, and
    // each character of it mapped to the utterance's for the word boundary events.
    const long pitch = std::lround(std::clamp((utterance->pitch() - 1.0f) * 10.0f, -10.0f, 10.0f));
    m_mark = m_mark >= 0x3FFFFFFF ? 1 : m_mark + 1;
    const String prefix = makeString("<bookmark mark=\""_s, 2 * m_mark, "\"/><pitch absmiddle=\""_s, pitch, "\">"_s);
    StringBuilder xml;
    xml.append(prefix);
    m_prefixLength = prefix.length();
    m_textIndex.clear();
    const String& text = utterance->text();
    for (unsigned i = 0; i < text.length(); ++i) {
        const char16_t c = text[i];
        ASCIILiteral escaped;
        switch (c) {
        case '<': escaped = "&lt;"_s; break;
        case '>': escaped = "&gt;"_s; break;
        case '&': escaped = "&amp;"_s; break;
        case '"': escaped = "&quot;"_s; break;
        default: break;
        }
        if (!escaped.isNull()) {
            xml.append(escaped);
            for (size_t k = 0; k < escaped.length(); ++k)
                m_textIndex.append(i);
        } else {
            xml.append(c);
            m_textIndex.append(i);
        }
    }
    m_textIndex.append(text.length());
    xml.append("</pitch><bookmark mark=\""_s, 2 * m_mark + 1, "\"/>"_s);

    m_utterance = WTF::move(utterance);
    m_paused = false;
    m_heardStart = false;
    m_startSent = false;
    ULONG stream = 0;
    const String spoken = xml.toString();
    if (FAILED(m_voice->Speak(spoken.wideCharacters().span().data(), SPF_ASYNC | SPF_IS_XML | SPF_PURGEBEFORESPEAK, &stream))) {
        finish(true);
        return;
    }
    m_stream = stream;
}

void SapiSpeechWrapper::pause()
{
    if (!m_utterance || m_paused || !m_voice)
        return;
    m_voice->Pause();
    m_paused = true;
    if (RefPtr client = m_platformSynthesizer.client())
        client->didPauseSpeaking(*m_utterance);
}

void SapiSpeechWrapper::resume()
{
    if (!m_utterance || !m_paused || !m_voice)
        return;
    m_voice->Resume();
    m_paused = false;
    if (RefPtr client = m_platformSynthesizer.client())
        client->didResumeSpeaking(*m_utterance);
}

void SapiSpeechWrapper::cancel()
{
    if (!m_utterance || !m_voice)
        return;
    if (m_paused)
        m_voice->Resume();                               // (a paused voice keeps the purge waiting)
    m_voice->Speak(nullptr, SPF_ASYNC | SPF_PURGEBEFORESPEAK, nullptr);
    finish(false);                                       // the late events of that stream are ignored
}

void SapiSpeechWrapper::finish(bool error)
{
    RefPtr utterance = WTF::move(m_utterance);
    m_stream = 0;
    m_paused = false;
    if (!utterance)
        return;
    if (RefPtr client = m_platformSynthesizer.client()) {
        if (error)
            client->speakingErrorOccurred(*utterance);
        else
            client->didFinishSpeaking(*utterance);
    }
}

void CALLBACK SapiSpeechWrapper::notify(WPARAM, LPARAM self)
{
    reinterpret_cast<SapiSpeechWrapper*>(self)->handleEvents();
}

void SapiSpeechWrapper::handleEvents()
{
    if (!m_voice)
        return;
    SPEVENT event { };
    ULONG fetched = 0;
    while (m_voice->GetEvents(1, &event, &fetched) == S_OK && fetched) {
        const ULONG stream = event.ulStreamNum;
        const auto kind = static_cast<SPEVENTENUM>(event.eEventId);
        const LPARAM position = event.lParam;
        const WPARAM length = event.wParam;
        // (an object or string in the event must be freed; these four carry numbers)
        if (event.elParamType == SPET_LPARAM_IS_OBJECT && event.lParam)
            reinterpret_cast<IUnknown*>(event.lParam)->Release();
        else if ((event.elParamType == SPET_LPARAM_IS_POINTER || event.elParamType == SPET_LPARAM_IS_STRING) && event.lParam)
            CoTaskMemFree(reinterpret_cast<void*>(event.lParam));
        if (!m_utterance)
            continue;
        RefPtr client = m_platformSynthesizer.client();
        if (kind == SPEI_TTS_BOOKMARK) {             // (wParam: the mark as a number)
            m_bookmarks = true;
            if (static_cast<long>(length) == 2 * m_mark) {
                m_heardStart = true;
                if (client && !m_startSent) {
                    m_startSent = true;
                    client->didStartSpeaking(*m_utterance);
                }
            } else if (static_cast<long>(length) == 2 * m_mark + 1 && m_heardStart)
                finish(false);
            continue;
        }
        if (stream != m_stream || (m_bookmarks && !m_heardStart))
            continue;
        switch (kind) {
        case SPEI_START_INPUT_STREAM:
            if (client && !m_startSent) {
                m_startSent = true;
                client->didStartSpeaking(*m_utterance);
            }
            break;
        case SPEI_END_INPUT_STREAM:
            finish(false);
            break;
        case SPEI_WORD_BOUNDARY:
        case SPEI_SENTENCE_BOUNDARY: {
            if (!client)
                break;
            // Positions count in the XML given to Speak: back to the utterance's text.
            const size_t start = static_cast<size_t>(position) >= m_prefixLength ? static_cast<size_t>(position) - m_prefixLength : 0;
            if (start >= m_textIndex.size())
                break;
            const size_t end = std::min(start + static_cast<size_t>(length), m_textIndex.size() - 1);
            const unsigned from = m_textIndex[start];
            const unsigned to = std::max(from, m_textIndex[end]);
            client->boundaryEventOccurred(*m_utterance, kind == SPEI_WORD_BOUNDARY ? SpeechBoundary::SpeechWordBoundary : SpeechBoundary::SpeechSentenceBoundary, from, to - from);
            break;
        }
        default:
            break;
        }
    }
}

Ref<PlatformSpeechSynthesizer> PlatformSpeechSynthesizer::create(PlatformSpeechSynthesizerClient& client)
{
    return adoptRef(*new PlatformSpeechSynthesizer(client));
}

PlatformSpeechSynthesizer::PlatformSpeechSynthesizer(PlatformSpeechSynthesizerClient& client)
    : m_speechSynthesizerClient(client)
{
}

PlatformSpeechSynthesizer::~PlatformSpeechSynthesizer() = default;

void PlatformSpeechSynthesizer::initializeVoiceList()
{
    if (!m_platformSpeechWrapper)
        lazyInitialize(m_platformSpeechWrapper, makeUnique<SapiSpeechWrapper>(*this));
    m_voiceList = m_platformSpeechWrapper->initializeVoiceList();
}

void PlatformSpeechSynthesizer::pause()
{
    if (m_platformSpeechWrapper)
        m_platformSpeechWrapper->pause();
}

void PlatformSpeechSynthesizer::resume()
{
    if (m_platformSpeechWrapper)
        m_platformSpeechWrapper->resume();
}

void PlatformSpeechSynthesizer::speak(RefPtr<PlatformSpeechSynthesisUtterance>&& utterance)
{
    if (!m_platformSpeechWrapper)
        lazyInitialize(m_platformSpeechWrapper, makeUnique<SapiSpeechWrapper>(*this));
    m_platformSpeechWrapper->speakUtterance(WTF::move(utterance));
}

void PlatformSpeechSynthesizer::cancel()
{
    if (m_platformSpeechWrapper)
        m_platformSpeechWrapper->cancel();
}

void PlatformSpeechSynthesizer::resetState()
{
    if (m_platformSpeechWrapper)
        m_platformSpeechWrapper->cancel();
}

} // namespace WebCore

#endif // ENABLE(SPEECH_SYNTHESIS) && PLATFORM(WIN)
