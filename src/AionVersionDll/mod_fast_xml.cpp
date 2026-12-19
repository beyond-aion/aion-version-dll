#include "mods.h"
#include "code_patch.h"
#include "install_report.h"
#include "mods_log.h"
#include "module_load.h"
#include <intrin.h>
#include <string.h>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <detours/detours.h>
#include <pugixml.hpp>

// [Performance] FastXml=1: CrySystem's XML DOM (XmlDom) reads its files with the expat it carries, 20-45 ms for the larger files of a
// map, on the main thread while a map loads. pugixml reads them in less than half that time, and its tree is handed to the same handlers
// expat would call, in the same order, so the DOM CrySystem builds stays the same.
//
// The handlers cut the text of an element at expat's own seams: each piece expat hands over, which ends at a line break, a reference
// (&amp;, &#32;) and, in a CDATA section, before a ]. Each piece loses the white space at its ends, then the pieces are joined. The text
// handed over here is that join, made the same way, in one piece per run of text.
//
// Files pugixml cannot tell to be well-formed the way expat would (another encoding, a DOCTYPE, an unknown entity, a stray character,
// junk after the root) and files pugixml fails to read go to expat as before. [Debug] XmlVerify=1 reads every file with expat as well,
// logs each with both times and where the two disagree, and uses expat's reading.

namespace {

typedef int(__fastcall* XmlParse_t)(void* parser, const char* data, int length, int isFinal);
typedef void(__fastcall* SetElementHandler_t)(void* parser, void* start, void* end);
typedef void(__fastcall* SetCharacterDataHandler_t)(void* parser, void* handler);
typedef void(__fastcall* StartElement_t)(void* user, const char* name, const char** attributes);
typedef void(__fastcall* EndElement_t)(void* user, const char* name);
typedef void(__fastcall* CharacterData_t)(void* user, const char* text, int length);

XmlParse_t real_XmlParse = nullptr;
BYTE* s_parseReturn = nullptr; // after the call of XML_Parse in the DOM's loader
SetElementHandler_t s_setElementHandler = nullptr;
SetCharacterDataHandler_t s_setCharacterDataHandler = nullptr;
StartElement_t s_start = nullptr;
EndElement_t s_end = nullptr;
CharacterData_t s_characterData = nullptr;
bool s_verify = false;
volatile LONG s_fast = 0, s_slow = 0, s_differ = 0;
volatile LONG64 s_fastTicks = 0, s_expatTicks = 0; // the latter only when checking

/// One call of a handler: a start with its name and attributes, an end, or a run of text already cut and joined as the handlers do.
struct Event {
    enum Kind : BYTE { Start, End, Text } kind;
    std::string name; // the text for Text
    std::vector<std::string> attributes;
};

bool IsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/// Appends a piece without the white space at its ends.
void AppendTrimmed(std::string& out, const char* begin, const char* end) {
    while (begin < end && IsSpace(*begin)) {
        begin++;
    }
    while (end > begin && IsSpace(end[-1])) {
        end--;
    }
    out.append(begin, end);
}

bool IsXmlChar(unsigned c) {
    return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0x10FFFF);
}

void AppendUtf8(std::string& out, unsigned c) {
    if (c < 0x80) {
        out += (char)c;
    } else if (c < 0x800) {
        out += (char)(0xC0 | (c >> 6));
        out += (char)(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += (char)(0xE0 | (c >> 12));
        out += (char)(0x80 | ((c >> 6) & 0x3F));
        out += (char)(0x80 | (c & 0x3F));
    } else {
        out += (char)(0xF0 | (c >> 18));
        out += (char)(0x80 | ((c >> 12) & 0x3F));
        out += (char)(0x80 | ((c >> 6) & 0x3F));
        out += (char)(0x80 | (c & 0x3F));
    }
}

/// Decodes the reference at p (at its &) into out and moves p past it; false for one expat would reject without a DTD.
bool DecodeReference(const char*& p, std::string& out) {
    const char* semicolon = strchr(p, ';');
    if (!semicolon || semicolon - p > 12) {
        return false;
    }
    std::string_view name(p + 1, semicolon - p - 1);
    p = semicolon + 1;
    if (name == "lt") {
        out += '<';
    } else if (name == "gt") {
        out += '>';
    } else if (name == "amp") {
        out += '&';
    } else if (name == "apos") {
        out += '\'';
    } else if (name == "quot") {
        out += '"';
    } else if (name.size() >= 2 && name[0] == '#') {
        bool hex = name[1] == 'x';
        size_t i = hex ? 2 : 1;
        if (i >= name.size()) {
            return false;
        }
        unsigned value = 0;
        for (; i < name.size(); i++) {
            char c = name[i];
            unsigned digit;
            if (c >= '0' && c <= '9') {
                digit = c - '0';
            } else if (hex && c >= 'a' && c <= 'f') {
                digit = c - 'a' + 10;
            } else if (hex && c >= 'A' && c <= 'F') {
                digit = c - 'A' + 10;
            } else {
                return false;
            }
            value = value * (hex ? 16 : 10) + digit;
            if (value > 0x10FFFF) {
                return false;
            }
        }
        if (!IsXmlChar(value)) {
            return false;
        }
        AppendUtf8(out, value);
    } else {
        return false;
    }
    return true;
}

/// The text of a run of character data as the handlers leave it: cut at line breaks and references, each piece trimmed, then joined.
bool JoinText(const char* p, std::string& out) {
    while (*p) {
        if (*p == '\r' || *p == '\n') {
            p++;
        } else if (*p == '&') {
            std::string piece;
            if (!DecodeReference(p, piece)) {
                return false;
            }
            AppendTrimmed(out, piece.data(), piece.data() + piece.size());
        } else {
            const char* end = p;
            while (*end && *end != '&' && *end != '\r' && *end != '\n') {
                if (end[0] == ']' && end[1] == ']' && end[2] == '>') {
                    return false;
                }
                end++;
            }
            AppendTrimmed(out, p, end);
            p = end;
        }
    }
    return true;
}

/// The same for a CDATA section, which expat also cuts before every ] and where nothing is a reference.
void JoinCdata(const char* p, std::string& out) {
    while (*p) {
        if (*p == '\r' || *p == '\n') {
            p++;
            continue;
        }
        const char* end = p + 1;
        while (*end && *end != '\r' && *end != '\n' && *end != ']') {
            end++;
        }
        AppendTrimmed(out, p, end);
        p = end;
    }
}

/// An attribute value as expat hands it over: a tab or line break (\r\n counts once) becomes a space, then references are decoded.
bool NormalizeAttribute(const char* p, std::string& out) {
    while (*p) {
        char c = *p;
        if (c == '<') {
            return false;
        }
        if (c == '&') {
            if (!DecodeReference(p, out)) {
                return false;
            }
            continue;
        }
        if (c == '\r') {
            out += ' ';
            p += p[1] == '\n' ? 2 : 1;
            continue;
        }
        out += c == '\t' || c == '\n' ? ' ' : c;
        p++;
    }
    return true;
}

/// Whether the bytes are UTF-8 that expat takes: no characters XML forbids, no overlong forms, no surrogates, nothing beyond U+10FFFF.
bool IsValidXmlUtf8(const BYTE* p, const BYTE* end) {
    while (p < end) {
        BYTE c = *p;
        if (c < 0x80) {
            if (c < 0x20 && c != 0x9 && c != 0xA && c != 0xD) {
                return false;
            }
            p++;
            continue;
        }
        unsigned value;
        int extra;
        if (c >= 0xC2 && c <= 0xDF) {
            value = c & 0x1F;
            extra = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            value = c & 0x0F;
            extra = 2;
        } else if (c >= 0xF0 && c <= 0xF4) {
            value = c & 0x07;
            extra = 3;
        } else {
            return false;
        }
        if (end - p <= extra) {
            return false;
        }
        for (int i = 1; i <= extra; i++) {
            if ((p[i] & 0xC0) != 0x80) {
                return false;
            }
            value = (value << 6) | (p[i] & 0x3F);
        }
        if ((extra == 2 && value < 0x800) || (extra == 3 && value < 0x10000) || !IsXmlChar(value)) {
            return false;
        }
        p += extra + 1;
    }
    return true;
}

/// Whether the file is one this reading covers: UTF-8 (the default, or declared), without a DOCTYPE, which could define entities.
bool IsPlainUtf8(const char* data, size_t length, size_t& skip) {
    skip = length >= 3 && memcmp(data, "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
    const char* p = data + skip;
    size_t rest = length - skip;
    if (rest == 0 || *p != '<') {
        return false;
    }
    if (rest >= 5 && memcmp(p, "<?xml", 5) == 0) {
        const char* close = (const char*)memchr(p, '>', rest);
        if (!close) {
            return false;
        }
        std::string_view declaration(p, close - p);
        size_t at = declaration.find("encoding");
        if (at != std::string_view::npos) {
            size_t quote = declaration.find_first_of("\"'", at);
            if (quote == std::string_view::npos) {
                return false;
            }
            size_t closing = declaration.find(declaration[quote], quote + 1);
            if (closing == std::string_view::npos) {
                return false;
            }
            std::string_view name = declaration.substr(quote + 1, closing - quote - 1);
            if (name.size() != 5 || _strnicmp(name.data(), "UTF-8", 5) != 0) {
                return false;
            }
        }
    }
    static const char DOCTYPE[] = "<!DOCTYPE";
    for (const char* q = p; (q = (const char*)memchr(q, '<', data + length - q)) != nullptr; q++) {
        if ((size_t)(data + length - q) >= sizeof(DOCTYPE) - 1 && memcmp(q, DOCTYPE, sizeof(DOCTYPE) - 1) == 0) {
            return false;
        }
        if (q + 1 == data + length || (q[1] != '?' && q[1] != '!')) {
            break; // the root element: a DOCTYPE comes before it
        }
    }
    return IsValidXmlUtf8((const BYTE*)p, (const BYTE*)data + length);
}

/// Whether expat hands the attribute value over changed: a reference decoded, a tab or line break turned into a space; or rejects it.
bool NeedsNormalizing(const char* value) {
    for (const BYTE* c = (const BYTE*)value;; c++) {
        BYTE b = *c;
        if (b > '<') {
            continue;
        }
        if (b == 0) {
            return false;
        }
        if (b == '&' || b == '<' || b == '\t' || b == '\n' || b == '\r') {
            return true;
        }
    }
}

/// pugixml's tree and its events, which point into it: the names, the attribute values that expat would hand over unchanged, and the
/// text of a run of character data when it needs no cutting; the rest is kept in owned.
struct Reading {
    struct Step {
        Event::Kind kind;
        const char* text; // the name, or the text of a run
        size_t size; // the attributes' first index, or the length of the text
    };
    pugi::xml_document document;
    std::vector<Step> steps;
    std::vector<const char*> attributes; // name, value, ..., nullptr per element
    std::deque<std::string> owned;
    std::string text;
    std::vector<unsigned> hashes; // of the attribute names of the element being read

    void Flush() {
        if (!text.empty()) {
            owned.push_back(std::move(text));
            text.clear();
            steps.push_back({ Event::Text, owned.back().data(), owned.back().size() });
        }
    }

    bool Collect(const pugi::xml_node& element) {
        size_t first = attributes.size();
        hashes.clear();
        for (pugi::xml_attribute attribute : element.attributes()) {
            const char* name = attribute.name();
            // expat rejects a repeated attribute; a hash of each name keeps the check cheap for elements with dozens of them
            unsigned hash = 2166136261u;
            for (const char* c = name; *c; c++) {
                hash = (hash ^ (BYTE)*c) * 16777619u;
            }
            for (size_t i = 0; i < hashes.size(); i++) {
                if (hashes[i] == hash && strcmp(attributes[first + 2 * i], name) == 0) {
                    return false;
                }
            }
            hashes.push_back(hash);
            attributes.push_back(name);
            const char* value = attribute.value();
            if (!NeedsNormalizing(value)) {
                attributes.push_back(value);
            } else {
                std::string normalized;
                if (!NormalizeAttribute(value, normalized)) {
                    return false;
                }
                owned.push_back(std::move(normalized));
                attributes.push_back(owned.back().c_str());
            }
        }
        attributes.push_back(nullptr);
        steps.push_back({ Event::Start, element.name(), first });
        for (pugi::xml_node child = element.first_child(); child; child = child.next_sibling()) {
            switch (child.type()) {
            case pugi::node_element:
                Flush();
                if (!Collect(child)) {
                    return false;
                }
                break;
            case pugi::node_pcdata:
                if (!JoinText(child.value(), text)) {
                    return false;
                }
                break;
            case pugi::node_cdata:
                JoinCdata(child.value(), text);
                break;
            default:
                break;
            }
        }
        Flush();
        steps.push_back({ Event::End, element.name(), 0 });
        return true;
    }

    /// Reads the file, false where expat would not have read it the same way.
    bool Read(const char* data, int length) {
        size_t skip;
        if (length <= 0 || !IsPlainUtf8(data, length, skip)) {
            return false;
        }
        // the text as it stands: no references decoded, no line breaks changed, which the cutting above needs to see
        if (!document.load_buffer(data + skip, length - skip, pugi::parse_cdata, pugi::encoding_utf8)) {
            return false;
        }
        pugi::xml_node root;
        for (pugi::xml_node child = document.first_child(); child; child = child.next_sibling()) {
            if (child.type() == pugi::node_element) {
                if (root) {
                    return false; // a second root
                }
                root = child;
            } else if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
                return false; // text outside the root
            }
        }
        if (!root) {
            return false;
        }
        steps.reserve(length / 48);
        attributes.reserve(length / 16);
        return Collect(root);
    }

    void Replay(void* user) const {
        for (const Step& step : steps) {
            switch (step.kind) {
            case Event::Start:
                s_start(user, step.text, (const char**)&attributes[step.size]);
                break;
            case Event::End:
                s_end(user, step.text);
                break;
            case Event::Text:
                s_characterData(user, step.text, (int)step.size);
                break;
            }
        }
    }

    /// Whether expat's events are these, and where they part.
    bool Same(const std::vector<Event>& events, size_t& at) const {
        for (at = 0; at < steps.size() && at < events.size(); at++) {
            const Step& step = steps[at];
            const Event& event = events[at];
            if (step.kind != event.kind || std::string_view(step.text, step.kind == Event::Text ? step.size : strlen(step.text)) != event.name) {
                return false;
            }
            if (step.kind == Event::Start) {
                size_t i = 0;
                for (; attributes[step.size + i]; i++) {
                    if (i >= event.attributes.size() || event.attributes[i] != attributes[step.size + i]) {
                        return false;
                    }
                }
                if (i != event.attributes.size()) {
                    return false;
                }
            }
        }
        return steps.size() == events.size();
    }
};

void Replay(const std::vector<Event>& events, void* user) {
    std::vector<const char*> attributes;
    for (const Event& event : events) {
        switch (event.kind) {
        case Event::Start:
            attributes.clear();
            for (const std::string& part : event.attributes) {
                attributes.push_back(part.c_str());
            }
            attributes.push_back(nullptr);
            s_start(user, event.name.c_str(), attributes.data());
            break;
        case Event::End:
            s_end(user, event.name.c_str());
            break;
        case Event::Text:
            s_characterData(user, event.name.data(), (int)event.name.size());
            break;
        }
    }
}

/// expat's events, recorded in place of the client's handlers, with the text joined the same way.
struct Recorder {
    std::vector<Event> events;
    std::string text;

    void Flush() {
        if (!text.empty()) {
            events.push_back({ Event::Text, std::move(text) });
            text.clear();
        }
    }
};

void __fastcall RecordStart(void* user, const char* name, const char** attributes) {
    auto* recorder = (Recorder*)user;
    recorder->Flush();
    Event event{ Event::Start, name };
    for (; *attributes; attributes++) {
        event.attributes.emplace_back(*attributes);
    }
    recorder->events.push_back(std::move(event));
}

void __fastcall RecordEnd(void* user, const char* name) {
    auto* recorder = (Recorder*)user;
    recorder->Flush();
    recorder->events.push_back({ Event::End, name });
}

void __fastcall RecordText(void* user, const char* text, int length) {
    AppendTrimmed(((Recorder*)user)->text, text, text + length);
}

/// Counts a file read by pugixml or left to expat and logs the count now and then, and the start of the first files left to expat.
void CountRead(bool fast, LONG64 ticks, int length, const char* data) {
    LONG count;
    if (fast) {
        count = InterlockedIncrement(&s_fast);
        InterlockedAdd64(&s_fastTicks, ticks);
    } else {
        LONG slow = InterlockedIncrement(&s_slow);
        if (slow <= 5) {
            // the buffer is the file as read, not a string: no more of it than its length
            ModsLog("fast xml: left to expat (%d bytes, <%.*s>)", length, data && length > 0 ? min(length, 40) : 0, data ? data : "");
        }
        count = s_fast + slow;
    }
    if (count == 1 || count % 100 == 0) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        ModsLog("fast xml: %ld files read by pugixml in %.1f ms (expat %.1f ms when checking), %ld by expat, %ld differ", s_fast,
            s_fastTicks * 1000.0 / frequency.QuadPart, s_expatTicks * 1000.0 / frequency.QuadPart, s_slow, s_differ);
    }
}

int __fastcall zzXmlParse(void* parser, const char* data, int length, int isFinal) {
    if (_ReturnAddress() != s_parseReturn || !isFinal) {
        return real_XmlParse(parser, data, length, isFinal);
    }
    // expat's parser begins with its user data and the argument it passes to the handlers
    void* handlerArgument = ((void**)parser)[1];
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    auto reading = std::make_unique<Reading>();
    bool read = reading->Read(data, length);
    QueryPerformanceCounter(&t1);
    if (s_verify) {
        Recorder recorder;
        void* user = ((void**)parser)[0];
        ((void**)parser)[0] = ((void**)parser)[1] = &recorder;
        s_setElementHandler(parser, RecordStart, RecordEnd);
        s_setCharacterDataHandler(parser, RecordText);
        LARGE_INTEGER e0, e1;
        QueryPerformanceCounter(&e0);
        int result = real_XmlParse(parser, data, length, isFinal);
        recorder.Flush();
        QueryPerformanceCounter(&e1);
        if (read) {
            InterlockedAdd64(&s_expatTicks, e1.QuadPart - e0.QuadPart);
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            ModsLog("fast xml: %d bytes, pugixml %.2f ms, expat %.2f ms, %zu events", length, (t1.QuadPart - t0.QuadPart) * 1000.0 / frequency.QuadPart,
                (e1.QuadPart - e0.QuadPart) * 1000.0 / frequency.QuadPart, reading->steps.size());
        }
        ((void**)parser)[0] = user;
        ((void**)parser)[1] = handlerArgument;
        s_setElementHandler(parser, s_start, s_end);
        s_setCharacterDataHandler(parser, s_characterData);
        size_t at = 0;
        if (read && (!result || !reading->Same(recorder.events, at))) {
            InterlockedIncrement(&s_differ);
            ModsLog("fast xml: differs from expat (%d bytes, expat %s, event %zu of %zu/%zu, <%.60s>)", length, result ? "read it" : "failed", at,
                reading->steps.size(), recorder.events.size(), at < recorder.events.size() ? recorder.events[at].name.c_str() : "");
        }
        CountRead(read, t1.QuadPart - t0.QuadPart, length, data);
        Replay(recorder.events, handlerArgument);
        // an error is reported through expat, so its message and line stay the parser's
        return result;
    }
    if (!read) {
        CountRead(false, 0, length, data);
        return real_XmlParse(parser, data, length, isFinal);
    }
    reading->Replay(handlerArgument);
    CountRead(true, t1.QuadPart - t0.QuadPart, length, data);
    return 1;
}

struct Place {
    BYTE* parse = nullptr;
    BYTE* parseReturn = nullptr;
    BYTE* setElementHandler = nullptr;
    BYTE* setCharacterDataHandler = nullptr;
    BYTE* start = nullptr;
    BYTE* end = nullptr;
    BYTE* characterData = nullptr;
};

BYTE* CallTarget(BYTE* call) {
    return call + 5 + *(INT32*)(call + 1);
}

/// The DOM's loader sets the handlers in a row, then calls XML_Parse(parser, data, length, 1) with the parser in rbp:
/// lea r8, end; lea rdx, start; mov rcx, rbp; call XML_SetElementHandler; lea rdx, characterData; mov rcx, rbp;
/// call XML_SetCharacterDataHandler, and after a few instructions mov r9d, 1; ...; mov rcx, rbp; call XML_Parse.
Place Locate(HMODULE crySystem) {
    Place place;
    BYTE* handlers = FindPattern(crySystem, "4C 8D 05 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 48 8B CD E8 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 48 8B CD E8");
    if (!handlers) {
        return place;
    }
    place.end = ResolveRip(handlers + 3, handlers + 7);
    place.start = ResolveRip(handlers + 10, handlers + 14);
    place.setElementHandler = CallTarget(handlers + 17);
    place.characterData = ResolveRip(handlers + 25, handlers + 29);
    place.setCharacterDataHandler = CallTarget(handlers + 32);
    for (BYTE* p = handlers + 37; p < handlers + 37 + 48; p++) {
        if (p[0] == 0x41 && p[1] == 0xB9 && *(DWORD*)(p + 2) == 1) {
            for (BYTE* q = p + 6; q < p + 16; q++) {
                if (q[0] == 0x48 && q[1] == 0x8B && q[2] == 0xCD && q[3] == 0xE8) {
                    place.parse = CallTarget(q + 3);
                    place.parseReturn = q + 8;
                    break;
                }
            }
            break;
        }
    }
    if (!InModule(crySystem, place.parse, 1) || !InModule(crySystem, place.start, 1) || !InModule(crySystem, place.end, 1)
        || !InModule(crySystem, place.characterData, 1) || !InModule(crySystem, place.setElementHandler, 1)
        || !InModule(crySystem, place.setCharacterDataHandler, 1)) {
        place.parse = nullptr;
    }
    return place;
}

void Apply(const Place& place) {
    if (!place.parse) {
        ModsLog("fast xml: the DOM's expat calls not found");
        return;
    }
    s_parseReturn = place.parseReturn;
    s_setElementHandler = (SetElementHandler_t)place.setElementHandler;
    s_setCharacterDataHandler = (SetCharacterDataHandler_t)place.setCharacterDataHandler;
    s_start = (StartElement_t)place.start;
    s_end = (EndElement_t)place.end;
    s_characterData = (CharacterData_t)place.characterData;
    real_XmlParse = (XmlParse_t)place.parse;
    ReadSetting({ L"Debug", L"XmlVerify", Setting::Bool, &s_verify, 0 });
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    AttachHook(&(PVOID&)real_XmlParse, zzXmlParse);
    LONG error = CommitHooks();
    ModsLog("fast xml: XML_Parse at %p, called at %p%s%s", place.parse, place.parseReturn - 5, s_verify ? ", checked against expat" : "",
        error ? ", hook failed" : "");
}

void InstallOnCrySystem(HMODULE crySystem) {
    InstallScope scope("fast_xml");
    // the client loads CrySystem.dll once more when it closes
    if (real_XmlParse) {
        return;
    }
    LocateThenApply(crySystem, Locate, Apply);
}

} // namespace

void InstallFastXml() {
    OnModuleLoad(L"CrySystem.dll", InstallOnCrySystem, true);
}
