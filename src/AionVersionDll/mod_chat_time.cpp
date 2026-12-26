#include "mods.h"
#include "chat_log_fix.h"
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <detours/detours.h>
#include "install_report.h"

// Message types below 73 are chat channels, which go through a text filter first; 203..205 are GM alerts that also go to the screen
// center, which gets them without the time; from 206 on they are debug output.
static constexpr int FIRST_SYSTEM_CHAT_TYPE = 53; // MT_SYSMSG_HIGH_PRI
static constexpr int FIRST_SYSTEM_TYPE = 73;
static constexpr int FIRST_ALERT_TYPE = 203;
static constexpr int FIRST_NON_CHAT_TYPE = 206;
static constexpr size_t MAX_CHAT_TEXT = 4096;
static const char GM_ALERT_STYLE[] = "v3_system_gm_alert";
// The server can put a zero-width space in front subsequent message parts of a long system chat message it had to split: those parts get no time prefix
static constexpr wchar_t CONTINUATION_MARK = L'\u200B';

typedef __int64(__fastcall* ChatAddMessage_t)(void* chat, int type, const wchar_t* text);
typedef __int64(__fastcall* FilterChatText_t)(void* filter, wchar_t* text, int size);
typedef __int64(__fastcall* ShowAlert_t)(void* alerts, const wchar_t* text, __int64 a3, const char* style, __int64 a5, __int64 a6, __int64 a7,
    __int64 a8);

static ChatAddMessage_t real_ChatAddMessage = nullptr;
// The channel part of the entry point, which the client also calls directly, as for the echo of a whisper sent or its own system messages
static ChatAddMessage_t real_ChatAddChannelMessage = nullptr;
static FilterChatText_t real_FilterChatText = nullptr;
static ShowAlert_t real_ShowAlert = nullptr;

static thread_local wchar_t s_prefix[64];
static thread_local size_t s_prefixLength = 0;
// the channel message waiting for the filter, which would mangle the markup of the time if it came before
static thread_local bool s_prefixPending = false;

/// Grey time in brackets, the way later clients show it.
static void MakePrefix() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    int length;
    if (g_modsConfig.chatTimeFormat == 1) {
        length = swprintf_s(s_prefix, L"[color:(%02d:%02d);0.678 0.678 0.678] ", t.wHour, t.wMinute);
    } else {
        length = swprintf_s(s_prefix, L"[color:(%02d:%02d:%02d);0.678 0.678 0.678] ", t.wHour, t.wMinute, t.wSecond);
    }
    s_prefixLength = length > 0 ? length : 0;
}

/// Shows the message with the time in front: a channel message gets it from the filter, which would mangle its markup if it came before.
static __int64 AddWithTime(ChatAddMessage_t add, void* chat, int type, const wchar_t* text) {
    MakePrefix();
    __int64 result;
    if (type < FIRST_SYSTEM_TYPE && real_FilterChatText) {
        s_prefixPending = true;
        result = add(chat, type, text);
        s_prefixPending = false;
    } else {
        wchar_t buffer[MAX_CHAT_TEXT + 64];
        wcscpy_s(buffer, s_prefix);
        wcsncpy_s(buffer + s_prefixLength, _countof(buffer) - s_prefixLength, text, MAX_CHAT_TEXT - s_prefixLength);
        result = add(chat, type, buffer);
    }
    s_prefixLength = 0;
    return result;
}

static __int64 __fastcall zzChatAddMessage(void* chat, int type, const wchar_t* text) {
    // channel messages are timed where the entry point hands them over
    if (type < FIRST_SYSTEM_TYPE && real_ChatAddChannelMessage) {
        return real_ChatAddMessage(chat, type, text);
    }
    if (text && type >= FIRST_SYSTEM_CHAT_TYPE && *text == CONTINUATION_MARK) {
        return real_ChatAddMessage(chat, type, text + 1);
    }
    if (!text || !*text || type >= FIRST_NON_CHAT_TYPE || (type >= FIRST_ALERT_TYPE && !real_ShowAlert)) {
        return real_ChatAddMessage(chat, type, text);
    }
    return AddWithTime(real_ChatAddMessage, chat, type, text);
}

static __int64 __fastcall zzChatAddChannelMessage(void* chat, int type, const wchar_t* text) {
    if (text && type >= FIRST_SYSTEM_CHAT_TYPE && *text == CONTINUATION_MARK) {
        return real_ChatAddChannelMessage(chat, type, text + 1);
    }
    if (!text || !*text || type >= FIRST_SYSTEM_TYPE) {
        return real_ChatAddChannelMessage(chat, type, text);
    }
    return AddWithTime(real_ChatAddChannelMessage, chat, type, text);
}

/// Puts the time in front of a channel message once the filter is done with it.
static __int64 __fastcall zzFilterChatText(void* filter, wchar_t* text, int size) {
    __int64 result = real_FilterChatText(filter, text, size);
    if (s_prefixPending && text && size > 0 && (size_t)size > s_prefixLength) {
        s_prefixPending = false;
        size_t length = wcsnlen(text, size);
        size_t kept = min(length, (size_t)size - 1 - s_prefixLength);
        memmove(text + s_prefixLength, text, kept * sizeof(wchar_t));
        memcpy(text, s_prefix, s_prefixLength * sizeof(wchar_t));
        text[s_prefixLength + kept] = 0;
    }
    return result;
}

/// Chat.log has its own date and time on every line, so the time is kept out of it.
static const wchar_t* SkipChatTime(const wchar_t* text) {
    if (s_prefixLength && text && wcsncmp(text, s_prefix, s_prefixLength) == 0) {
        text += s_prefixLength;
    }
    return text;
}

/// The alert in the screen center shows a GM alert as it came, without the time.
static __int64 __fastcall zzShowAlert(void* alerts, const wchar_t* text, __int64 a3, const char* style, __int64 a5, __int64 a6, __int64 a7,
    __int64 a8) {
    if (s_prefixLength && text && wcsncmp(text, s_prefix, s_prefixLength) == 0) {
        text += s_prefixLength;
    }
    return real_ShowAlert(alerts, text, a3, style, a5, a6, a7, a8);
}

/// The function whose code loads the given string.
static BYTE* FunctionUsing(HMODULE game, const char* text) {
    return FindFunctionByString(game, text, strlen(text) + 1);
}

/// The channel function the message entry point hands channel messages over to: cmp edx, 73; ...; jge; call channel
static BYTE* FindChannelFunction(BYTE* addMessage) {
    for (BYTE* p = addMessage; p < addMessage + 0x30; p++) {
        if (p[0] == 0x7D && p[2] == 0xE8) {
            return ResolveRip(p + 3, p + 7);
        }
    }
    return nullptr;
}

/// The filter the channel function runs over a message: lea rcx, [filter]; mov r8d, 4096; ...; call
static FilterChatText_t FindChatFilter(BYTE* channel) {
    for (BYTE* p = channel; p && p < channel + 0x100; p++) {
        if (p[0] == 0x48 && p[1] == 0x8D && p[2] == 0x0D && memcmp(p + 7, "\x41\xB8\x00\x10\x00\x00", 6) == 0) {
            for (BYTE* q = p + 13; q < p + 0x30; q++) {
                if (q[0] == 0xE8) {
                    return (FilterChatText_t)ResolveRip(q + 1, q + 5);
                }
            }
        }
    }
    return nullptr;
}

/// The alert the message entry point shows GM alerts with: lea r9, [style]; ...; call
static ShowAlert_t FindShowAlert(HMODULE game) {
    BYTE* lea = FindStringLea(game, GM_ALERT_STYLE);
    for (BYTE* p = lea; p && p < lea + 0x40; p++) {
        if (p[0] == 0xE8) {
            BYTE* target = ResolveRip(p + 1, p + 5);
            return InModule(game, target, 16) ? (ShowAlert_t)target : nullptr;
        }
    }
    return nullptr;
}

namespace {

struct Place {
    bool builtIn = false; // the client shows the time itself
    BYTE* addMessage = nullptr;
    BYTE* channel = nullptr; // nullptr unless the filter was found too
    BYTE* filter = nullptr;
    BYTE* alert = nullptr;
};

Place Locate(HMODULE game) {
    Place place;
    // 5.x clients can show the time themselves, set per chat tab
    static const wchar_t BUILT_IN_TIME[] = L"[color:(%s);%f %f %f] %s";
    if (FindBytes(game, BUILT_IN_TIME, sizeof(BUILT_IN_TIME))) {
        place.builtIn = true;
        return place;
    }
    // the message entry point also shows GM alerts on screen
    place.addMessage = FunctionUsing(game, GM_ALERT_STYLE);
    BYTE* channel = place.addMessage ? FindChannelFunction(place.addMessage) : nullptr;
    // the filter is looked for in the first bytes of the channel function, and its call a little further
    place.filter = channel && InModule(game, channel, 0x130) ? (BYTE*)FindChatFilter(channel) : nullptr;
    if (place.filter && !InModule(game, place.filter, 16)) {
        place.filter = nullptr;
    }
    // the filter puts the time in, so without it the channel function is left to the entry point as before
    place.channel = place.filter ? channel : nullptr;
    place.alert = place.addMessage ? (BYTE*)FindShowAlert(game) : nullptr;
    return place;
}

void Apply(const Place& place) {
    if (place.builtIn) {
        ModsLog("chat time: the client has its own");
        ReportStatus(InstallStatus::NotApplicable);
        return;
    }
    real_ChatAddMessage = (ChatAddMessage_t)place.addMessage;
    real_ChatAddChannelMessage = (ChatAddMessage_t)place.channel;
    real_FilterChatText = (FilterChatText_t)place.filter;
    real_ShowAlert = (ShowAlert_t)place.alert;
    ModsLog("chat time: add=%p channel=%p filter=%p alert=%p", real_ChatAddMessage, real_ChatAddChannelMessage, real_FilterChatText,
        real_ShowAlert);
    if (!real_ChatAddMessage) {
        return;
    }
    if (real_ShowAlert) {
        AttachHook(&(PVOID&)real_ShowAlert, zzShowAlert);
    }
    AttachHook(&(PVOID&)real_ChatAddMessage, zzChatAddMessage);
    if (real_ChatAddChannelMessage) {
        AttachHook(&(PVOID&)real_ChatAddChannelMessage, zzChatAddChannelMessage);
    }
    SetChatLogFilter(SkipChatTime);
    if (real_FilterChatText) {
        AttachHook(&(PVOID&)real_FilterChatText, zzFilterChatText);
    }
}

} // namespace

void InstallChatTime(HMODULE game) {
    LocateThenApply(game, Locate, Apply);
}
