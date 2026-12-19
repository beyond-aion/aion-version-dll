#include "mods.h"
#include "ping.h"
#include <winsock2.h>
#include <algorithm>
#include <atomic>
#include <detours/detours.h>
#include "install_report.h"

// A ping that got no answer within this time counts as lost.
static constexpr ULONGLONG PING_TIMEOUT_MS = 10000;
// length header, opcode, static code, inverted opcode and the one byte of the answer
static constexpr int PING_RESPONSE_LENGTH = 8;

typedef void(__fastcall* OnPingResponse_t)(void* router, unsigned char serverType);
typedef void(__fastcall* SendPingRequest_t)(void* owner, int force);
typedef char(__fastcall* DispatchPacket_t)(void* router, void* packet, void* a3, void* a4);

static OnPingResponse_t real_OnPingResponse = nullptr;
static SendPingRequest_t sendPingRequest = nullptr;
static DispatchPacket_t real_DispatchPacket = nullptr;

// 5.x builds the request on an object that also counts the player's /ping requests, which the mod's requests must not change
static void* s_pingOwner = nullptr;
static int s_pingStateOffset = -1;

// The client reads the game connection on its own thread (recv), while the answer is handled on the game thread once per frame,
// and the overlay reads the ping where Direct3D draws. What more than one of them uses is atomic; the rest stays on the game thread.
static std::atomic<DWORD> s_gameThreadId = 0;
static std::atomic<int> s_outstanding = 0;
// answers to pings that timed out, which may still arrive and must not reach the chat
static int s_lost = 0;
static ULONGLONG s_lastSendTick = 0;
static std::atomic<LONGLONG> s_sentAt = 0;
static LARGE_INTEGER s_frequency;

static std::atomic<LONG> s_lastPingMs = -1;
// the last round trips measured, for the lead of [OthersPosition]: their median, so one late answer does not throw others ahead
static constexpr int LEAD_SAMPLES = 5;
static LONG s_samples[LEAD_SAMPLES] = {};
static int s_sampleCount = 0, s_sampleNext = 0;
static std::atomic<LONG> s_leadPingMs = -1;

static std::atomic<bool> s_pingOverlayToggled = false;
static int s_pingResponseCount = 0;
// The time an answer of the ping's length arrived is taken from the reading thread, so that the frame rate does not count.
static bool s_sendingPing = false;
static std::atomic<SOCKET> s_gameSocket = INVALID_SOCKET;
static std::atomic<LONGLONG> s_answerArrivedAt = 0;
static SOCKET s_trackedSocket = INVALID_SOCKET;
static bool s_streamSynced = false;
static BYTE s_header[2];
static int s_headerBytes = 0;
static int s_packetLength = 0;
static int s_bodyLeft = 0;

bool IsPingOverlayVisible() {
    // Always visible when configured; otherwise controlled by the /ping toggle.
    return IsInWorld() && (g_modsConfig.pingOverlayMode == 2 || s_pingOverlayToggled);
}

static double MillisBetween(LONGLONG start, LONGLONG end) {
    return (end - start) * 1000.0 / s_frequency.QuadPart;
}

static LONGLONG Now() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

static double MillisSince(LONGLONG start) {
    return MillisBetween(start, Now());
}

/// Splits the bytes read from the game connection into packets by their length headers. Starts with a read of a header,
/// which the client reads on its own.
static void TrackReceived(const BYTE* data, int size, int requested) {
    if (!s_streamSynced) {
        if (requested != sizeof(s_header)) {
            return;
        }
        s_streamSynced = true;
        s_headerBytes = 0;
        s_bodyLeft = 0;
    }
    while (size > 0) {
        if (s_bodyLeft == 0) {
            s_header[s_headerBytes++] = *data++;
            size--;
            if (s_headerBytes == sizeof(s_header)) {
                s_headerBytes = 0;
                s_packetLength = *(USHORT*)s_header;
                s_bodyLeft = s_packetLength - (int)sizeof(s_header);
                if (s_bodyLeft <= 0) {
                    s_streamSynced = false;
                    return;
                }
            }
            continue;
        }
        int taken = min(size, s_bodyLeft);
        data += taken;
        size -= taken;
        s_bodyLeft -= taken;
        if (s_bodyLeft == 0 && s_packetLength == PING_RESPONSE_LENGTH) {
            s_answerArrivedAt = Now();
        }
    }
}

static decltype(recv)* real_recv = recv;
static int WSAAPI zzrecv(_In_ SOCKET s, _Out_writes_bytes_to_(len, return) char FAR* buf, _In_ int len, _In_ int flags) {
    int result = real_recv(s, buf, len, flags);
    if (result > 0 && s == s_gameSocket && !(flags & MSG_PEEK)) {
        if (s != s_trackedSocket) {
            s_trackedSocket = s;
            s_streamSynced = false;
        }
        TrackReceived((const BYTE*)buf, result, len);
    }
    return result;
}

static decltype(send)* real_send = send;
static int WSAAPI zzsend(_In_ SOCKET s, _In_reads_bytes_(len) const char FAR* buf, _In_ int len, _In_ int flags) {
    if (s_sendingPing && GetCurrentThreadId() == s_gameThreadId) {
        s_gameSocket = s;
    }
    return real_send(s, buf, len, flags);
}

/// Whether an answer of the ping's length arrived after the last request.
static bool AnswerArrived() {
    return s_answerArrivedAt >= s_sentAt;
}

/// Sends the next ping request once the interval has passed. Only runs on the thread that handles incoming packets,
/// because sending shares the connection's cipher state with that thread.
static void PingTick() {
    KeepOverlayHooks();
    if (!sendPingRequest || GetCurrentThreadId() != s_gameThreadId) {
        return;
    }
    if (!IsPingOverlayVisible() && !(g_modsConfig.othersSnap && IsInWorld())) {
        s_lastPingMs = -1;
        s_leadPingMs = -1;
        s_sampleCount = 0;
        s_sampleNext = 0; // the median is taken over the first samples
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (s_outstanding > 0) {
        if (now - s_lastSendTick < PING_TIMEOUT_MS) {
            return;
        }
        s_lost += s_outstanding;
        s_outstanding = 0;
    }
    if (now - s_lastSendTick < (ULONGLONG)g_modsConfig.pingInterval) {
        return;
    }
    s_lastSendTick = now;
    s_outstanding = 1;
    s_sentAt = Now();
    s_sendingPing = true;
    if (s_pingOwner && s_pingStateOffset >= 0) {
        UINT64* state = (UINT64*)((BYTE*)s_pingOwner + s_pingStateOffset);
        UINT64 saved = *state;
        sendPingRequest(s_pingOwner, 1);
        *state = saved;
    } else {
        sendPingRequest(nullptr, 1);
    }
    s_sendingPing = false;
}

static void __fastcall zzOnPingResponse(void* router, unsigned char serverType) {
    if (s_outstanding <= 0) {
        if (s_lost > 0) {
            s_lost--;
        } else {
            // an answer to the player's own /ping command
            if (g_modsConfig.pingOverlayMode == 1 && s_pingResponseCount++ % 5 == 0) { // toggle once per 5 responses, as the client sends 5 packets
                s_pingOverlayToggled = !s_pingOverlayToggled;
            }
            real_OnPingResponse(router, serverType);
        }
        return;
    }
    s_outstanding = 0;
    LONGLONG sentAt = s_sentAt;
    LONGLONG arrivedAt = s_answerArrivedAt;
    LONG ping = (LONG)((arrivedAt >= sentAt ? MillisBetween(sentAt, arrivedAt) : MillisSince(sentAt)) + 0.5);
    s_lastPingMs = ping;
    s_samples[s_sampleNext] = ping;
    s_sampleNext = (s_sampleNext + 1) % LEAD_SAMPLES;
    if (s_sampleCount < LEAD_SAMPLES) {
        s_sampleCount++;
    }
    LONG sorted[LEAD_SAMPLES];
    memcpy(sorted, s_samples, sizeof(sorted));
    std::sort(sorted, sorted + s_sampleCount);
    s_leadPingMs = sorted[s_sampleCount / 2];
}

int GetLeadPingMs() {
    return IsInWorld() ? (int)s_leadPingMs : -1;
}

static char __fastcall zzDispatchPacket(void* router, void* packet, void* a3, void* a4) {
    s_gameThreadId = GetCurrentThreadId();
    char result = real_DispatchPacket(router, packet, a3, a4);
    PingTick();
    return result;
}

static decltype(PeekMessageW)* real_PeekMessageW = PeekMessageW;
static BOOL WINAPI zzPeekMessageW(_Out_ LPMSG lpMsg, _In_opt_ HWND hWnd, _In_ UINT wMsgFilterMin, _In_ UINT wMsgFilterMax, _In_ UINT wRemoveMsg) {
    PingTick();
    return real_PeekMessageW(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg);
}

static decltype(PeekMessageA)* real_PeekMessageA = PeekMessageA;
static BOOL WINAPI zzPeekMessageA(_Out_ LPMSG lpMsg, _In_opt_ HWND hWnd, _In_ UINT wMsgFilterMin, _In_ UINT wMsgFilterMax, _In_ UINT wRemoveMsg) {
    PingTick();
    return real_PeekMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg);
}

int GetDisplayedPing() {
    // read once, as the game thread can change it meanwhile
    LONG lastPingMs = s_lastPingMs;
    if (!IsInWorld() || lastPingMs < 0) {
        return -1;
    }
    // while an answer is overdue, show how long it has been missing so that a lag spike is visible right away; in steps of
    // 100 ms, as each new value renders the text again
    if (s_outstanding > 0 && !AnswerArrived()) {
        int waiting = (int)MillisSince(s_sentAt) / 100 * 100;
        if (waiting > lastPingMs) {
            return waiting;
        }
    }
    return lastPingMs;
}

// push rbx; sub rsp, imm32
static const BYTE BUILDER_START[] = { 0x40, 0x53, 0x48, 0x81, 0xEC };
static const wchar_t PING_RESULT[] = L"ping result for %s(%d) : %d milisecond";

namespace {

struct Place {
    BYTE* response = nullptr; // the handler of the ping response
    BYTE* request = nullptr;  // the builder of the request
    void* owner = nullptr;    // the object that holds the request state, in 3.9 and 5.x
    int stateOffset = -1;     // where in it the send time sits
    BYTE* dispatch = nullptr; // the packet dispatch that calls the handler
};

/// The request builder is the call in the response handler whose target has the shape of a builder for a packet without a body:
/// push rbx; sub rsp, imm32; ... the packet size 7 stored directly (mov word ptr [rsp+x], 7) or through a register (mov r32, 7)
void FindRequestBuilder(HMODULE game, Place& place) {
    BYTE* handler = place.response;
    for (BYTE* p = handler; p < handler + 0x400; p++) {
        if (p[0] != 0xE8) {
            continue;
        }
        BYTE* target = ResolveRip(p + 1, p + 5);
        if (!InModule(game, target, 0x80) || memcmp(target, BUILDER_START, sizeof(BUILDER_START)) != 0) {
            continue;
        }
        for (BYTE* q = target; q < target + 0x80; q++) {
            bool storesSize = q[0] == 0x66 && q[1] == 0xC7 && q[2] == 0x44 && q[3] == 0x24 && q[5] == 7 && q[6] == 0;
            bool loadsSize = q[0] >= 0xB8 && q[0] <= 0xBF && q[1] == 7 && q[2] == 0 && q[3] == 0 && q[4] == 0;
            if (storesSize || loadsSize) {
                // 3.9 and 5.x pass the object that holds the request state: lea rcx, [owner]
                if (p[-7] == 0x48 && p[-6] == 0x8D && p[-5] == 0x0D) {
                    place.owner = ResolveRip(p - 4, p);
                    // the count is compared first, cmp [rcx+count], edx in 5.x or cmp dword ptr [rcx+count], 0 in 3.9; the send
                    // time sits right before it
                    for (BYTE* r = target; r < target + 0x40; r++) {
                        if ((r[0] == 0x39 && (r[1] & 0xC7) == 0x81) || (r[0] == 0x83 && r[1] == 0xB9)) {
                            place.stateOffset = *(INT32*)(r + 2) - 4;
                            break;
                        }
                    }
                }
                place.request = target;
                return;
            }
        }
    }
}

Place Locate(HMODULE game) {
    Place place;
    place.response = FindFunctionByString(game, PING_RESULT);
    if (place.response) {
        FindRequestBuilder(game, place);
    }
    BYTE* dispatchCall = place.response ? FindCallTo(game, place.response) : nullptr;
    place.dispatch = dispatchCall ? FunctionStart(dispatchCall) : nullptr;
    return place;
}

void Apply(const Place& place) {
    QueryPerformanceFrequency(&s_frequency);
    real_OnPingResponse = (OnPingResponse_t)place.response;
    sendPingRequest = (SendPingRequest_t)place.request;
    s_pingOwner = place.owner;
    s_pingStateOffset = place.stateOffset;
    real_DispatchPacket = (DispatchPacket_t)place.dispatch;
    ModsLog("ping: response=%p request=%p owner=%p+%d dispatch=%p", real_OnPingResponse, sendPingRequest, s_pingOwner, s_pingStateOffset,
        real_DispatchPacket);
    // a builder that takes the owner writes its state into it, so it cannot be called without knowing where that state is
    if (!real_OnPingResponse || !sendPingRequest || !real_DispatchPacket || !g_gameState || (s_pingOwner && s_pingStateOffset < 0)) {
        sendPingRequest = nullptr;
        return;
    }
    AttachHook(&(PVOID&)real_OnPingResponse, zzOnPingResponse);
    AttachHook(&(PVOID&)real_DispatchPacket, zzDispatchPacket);
    AttachHook(&(PVOID&)real_PeekMessageW, zzPeekMessageW);
    AttachHook(&(PVOID&)real_PeekMessageA, zzPeekMessageA);
    AttachHook(&(PVOID&)real_recv, zzrecv);
    AttachHook(&(PVOID&)real_send, zzsend);
}

} // namespace

void InstallPing(HMODULE game) {
    LocateThenApply(game, Locate, Apply);
}
