#include "mods.h"
#include "code_patch.h"
#include "install_report.h"
#include "mods_log.h"
#include "module_load.h"
#include <intrin.h>
#include <string.h>
#include <string>
#include <string_view>
#include <vector>
#include <detours/detours.h>
#include <pugixml.hpp>

// [Performance] FastXml=1: CrySystem's XML DOM (XmlDom) reads its files with the expat it carries, 15-25 ms for the larger files of a
// map, all on the main thread while a map loads. pugixml reads them in a fifth of that, and its tree is handed to the same handlers
// expat would call, in the same order, so the DOM CrySystem builds stays the same.
//
// The handlers cut the text of an element at expat's own seams: each piece expat hands over, which ends at a line break, a reference
// (&amp;, &#32;) and, in a CDATA section, before a ]. Each piece loses the white space at its ends, then the pieces are joined. The text
// handed over here is that join, made the same way, in one piece per run of text.
//
// Files pugixml cannot tell to be well-formed the way expat would (another encoding, a DOCTYPE, an unknown entity, a stray character,
// junk after the root) and files pugixml fails to read go to expat as before, and so does every file when the handlers found do not look
// like the ones of the client. [Debug] XmlVerify=1 reads every file with expat as well and logs where the two disagree; expat's reading
// is used then.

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
volatile LONG64 s_fastTicks = 0;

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
            if (_strnicmp(name.data(), "UTF-8", 5) != 0 || name.size() != 5) {
                return false;
            }
        }
    }
    static const char DOCTYPE[] = "<!DOCTYPE";
    for (const char* q = p; (q = (const char*)memchr(q, '<', data + length - q)) != nullptr; q++) {
        if ((size_t)(data + length - q) >= sizeof(DOCTYPE) - 1 && memcmp(q, DOCTYPE, sizeof(DOCTYPE) - 1) == 0) {
            return false;
        }
        if (q[1] != '?' && q[1] != '!') {
            break; // the root element: a DOCTYPE comes before it
        }
    }
    return IsValidXmlUtf8((const BYTE*)p, (const BYTE*)data + length);
}

/// The events of pugixml's tree, false where expat would not have read it the same way.
bool CollectEvents(const pugi::xml_node& element, std::vector<Event>& events, std::string& text) {
    Event start{ Event::Start, element.name() };
    for (pugi::xml_attribute attribute : element.attributes()) {
        for (size_t i = 0; i < start.attributes.size(); i += 2) {
            if (start.attributes[i] == attribute.name()) {
                return false; // expat rejects a repeated attribute
            }
        }
        start.attributes.emplace_back(attribute.name());
        std::string value;
        if (!NormalizeAttribute(attribute.value(), value)) {
            return false;
        }
        start.attributes.push_back(std::move(value));
    }
    events.push_back(std::move(start));
    for (pugi::xml_node child = element.first_child(); child; child = child.next_sibling()) {
        switch (child.type()) {
        case pugi::node_element:
            if (!text.empty()) {
                events.push_back({ Event::Text, std::move(text) });
                text.clear();
            }
            if (!CollectEvents(child, events, text)) {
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
    if (!text.empty()) {
        events.push_back({ Event::Text, std::move(text) });
        text.clear();
    }
    events.push_back({ Event::End, element.name() });
    return true;
}

bool ReadWithPugixml(const char* data, int length, std::vector<Event>& events) {
    size_t skip;
    if (length <= 0 || !IsPlainUtf8(data, length, skip)) {
        return false;
    }
    pugi::xml_document document;
    // the text as it stands: no references decoded, no line breaks changed, which the cutting above needs to see
    unsigned options = pugi::parse_cdata;
    if (!document.load_buffer(data + skip, length - skip, options, pugi::encoding_utf8)) {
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
    std::string text;
    return CollectEvents(root, events, text);
}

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

bool SameEvents(const std::vector<Event>& a, const std::vector<Event>& b, size_t& at) {
    for (at = 0; at < a.size() && at < b.size(); at++) {
        if (a[at].kind != b[at].kind || a[at].name != b[at].name || a[at].attributes != b[at].attributes) {
            return false;
        }
    }
    return a.size() == b.size();
}

int __fastcall zzXmlParse(void* parser, const char* data, int length, int isFinal) {
    if (_ReturnAddress() != s_parseReturn || !isFinal) {
        return real_XmlParse(parser, data, length, isFinal);
    }
    // expat's parser begins with its user data and the argument it passes to the handlers
    void* handlerArgument = ((void**)parser)[1];
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    std::vector<Event> events;
    events.reserve(length / 32);
    bool read = ReadWithPugixml(data, length, events);
    QueryPerformanceCounter(&t1);
    if (s_verify) {
        Recorder recorder;
        void* user = ((void**)parser)[0];
        ((void**)parser)[0] = ((void**)parser)[1] = &recorder;
        s_setElementHandler(parser, RecordStart, RecordEnd);
        s_setCharacterDataHandler(parser, RecordText);
        int result = real_XmlParse(parser, data, length, isFinal);
        recorder.Flush();
        ((void**)parser)[0] = user;
        ((void**)parser)[1] = handlerArgument;
        s_setElementHandler(parser, s_start, s_end);
        s_setCharacterDataHandler(parser, s_characterData);
        size_t at = 0;
        if (read && (!result || !SameEvents(events, recorder.events, at))) {
            InterlockedIncrement(&s_differ);
            ModsLog("fast xml: differs from expat (%d bytes, expat %s, event %zu of %zu/%zu, <%.60s>)", length, result ? "read it" : "failed", at,
                events.size(), recorder.events.size(), at < recorder.events.size() ? recorder.events[at].name.c_str() : "");
        }
        Replay(recorder.events, handlerArgument);
        // an error is reported through expat, so its message and line stay the parser's
        return result;
    }
    if (!read) {
        InterlockedIncrement(&s_slow);
        return real_XmlParse(parser, data, length, isFinal);
    }
    Replay(events, handlerArgument);
    LONG fast = InterlockedIncrement(&s_fast);
    InterlockedAdd64(&s_fastTicks, t1.QuadPart - t0.QuadPart);
    if (fast == 1 || fast % 500 == 0) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        ModsLog("fast xml: %ld files read by pugixml in %.1f ms, %ld by expat", fast, s_fastTicks * 1000.0 / frequency.QuadPart, s_slow);
    }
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
