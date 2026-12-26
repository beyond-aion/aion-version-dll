#include "mods.h"
#include <cmath>
#include <intrin.h>
#include <detours/detours.h>
#include "install_report.h"
#include "module_load.h"
#include <unordered_map>
#include "ping.h"

namespace {

struct ReportPlaces {
    HMODULE game = nullptr;
    BYTE* window = nullptr;
    BYTE* distance = nullptr;
    BYTE* turn = nullptr;
    CodePatch windowLimit;     // the immediate of cmp edx, 150
    CodePatch distanceOperand; // the displacement of comiss xmm3, [1.0]
    CodePatch turnOperand;     // the displacement of movss xmm0, [0.866]
};

/// The client reports the movement of the player's character from its per-frame update. Between reports the server carries
/// the character on along the last reported direction, and the client predicts the same position every frame. A report is
/// due when the character is further than a distance from that prediction, when the movement direction turned further than
/// an angle or the speed changed, when it starts or stops, and 667 ms after the last one. A report due while moving is held
/// back for a while and replaced by later ones, so the server receives at most one of them per window.
ReportPlaces LocateReports(HMODULE game) {
    ReportPlaces places;
    places.game = game;
    // sub edx, [rbx+firstHeldBack]; cmp edx, 150; jbe (near in 4.x, short in 5.x)
    BYTE* window = FindPattern(game, "2B 93 ?? ?? 00 00 81 FA 96 00 00 00 0F 86");
    if (!window) {
        window = FindPattern(game, "2B 93 ?? ?? 00 00 81 FA 96 00 00 00 76");
    }
    // squared distance from the predicted position: mulss/addss of the three axes; comiss with [1.0]; jbe in 4.x, seta in 5.x
    int distanceAt = 23;
    BYTE* distance = FindPattern(game, "F3 0F 59 DB F3 0F 59 ED F3 0F 59 E4 F3 0F 58 DD F3 0F 58 DC 0F 2F 1D ?? ?? ?? ?? 76");
    if (!distance) {
        distanceAt = 25;
        distance = FindPattern(game, "F3 0F 59 F6 F3 45 0F 59 C9 F3 41 0F 58 F1 F3 0F 59 FF F3 0F 58 F7 0F 2F 35 ?? ?? ?? ?? 0F 97 C0");
    }
    // cosine between the movement direction and the reported one: movss xmm0, [0.866]; addss; addss; comiss xmm0, xmm7; ja (near in 4.x,
    // short in 5.x)
    BYTE* turn = FindPattern(game, "F3 0F 10 05 ?? ?? ?? ?? F3 41 0F 58 FD F3 41 0F 58 FC 0F 2F C7 0F 87");
    if (!turn) {
        turn = FindPattern(game, "F3 0F 10 05 ?? ?? ?? ?? F3 41 0F 58 FD F3 41 0F 58 FC 0F 2F C7 77");
    }
    places.window = window;
    places.distance = distance;
    places.turn = turn;
    if (window && distance && turn) {
        places.windowLimit = ExpectBytes(window + 8, sizeof(DWORD));
        places.distanceOperand = ExpectBytes(distance + distanceAt, sizeof(INT32));
        places.turnOperand = ExpectBytes(turn + 4, sizeof(INT32));
    }
    return places;
}

/// Running freely the prediction stays close and nothing changes. Running into a wall or along a pillar it runs away at the
/// running speed: at 8.6 m/s, 1 m and 150 ms give one report per 0.23 s and let the reported path stray up to 1 m from the
/// real one; 0.5 m gives one per 0.06 s, which a window up to 58 ms does not hold back further. The window also holds back the
/// start of a run: others' clients start the character that much later and then draw him behind by the window times his speed,
/// 1.5 m at 10 m/s with the client's 150 ms. 20 ms leaves 0.2 m; measured on 04.12, it sent 2 reports a second running straight
/// and at most 10 turning, as 50 ms did. The values are fixed rather than settings: they keep the path the server checks within
/// half a meter at a packet rate the server takes, and lower ones only send more packets.
constexpr DWORD REPORT_WINDOW_MS = 20;  // the client: 150
constexpr float REPORT_DISTANCE = 0.5f;  // meters, the client: 1
constexpr float REPORT_TURN_DEGREES = 15;  // the client: 30

void ApplyReports(const ReportPlaces& places) {
    if (!places.windowLimit) {
        ModsLog("move reports: not found (window %p, distance %p, turn %p)", places.window, places.distance, places.turn);
        return;
    }
    float* values = AllocateNear(places.game, 2 * sizeof(float));
    if (!values) {
        ModsLog("move reports: no memory near Game.dll");
        return;
    }
    values[0] = REPORT_DISTANCE * REPORT_DISTANCE;
    values[1] = cosf(REPORT_TURN_DEGREES * 3.14159265f / 180);
    DWORD windowMs = REPORT_WINDOW_MS;
    bool ok = ApplyPatch(places.windowLimit, &windowMs);
    ok &= RedirectOperand(places.distanceOperand, &values[0]);
    ok &= RedirectOperand(places.turnOperand, &values[1]);
    ModsLog("move reports: window at %p, distance at %p, turn at %p: %lu ms, %g m, %g degrees%s", places.window, places.distance, places.turn,
        REPORT_WINDOW_MS, REPORT_DISTANCE, REPORT_TURN_DEGREES, ok ? "" : ", patch failed");
}

} // namespace

void InstallMoveReports(HMODULE game) {
    LocateThenApply(game, LocateReports, ApplyReports);
}

typedef INT64(__fastcall* SnapToServerPos_t)(void* entity, float* reported, float* position, float maxDistance, char keepHeight);
static SnapToServerPos_t real_SnapToServerPos;
/// Where the calls of the move packet handler return to, so the snap distance of other packets stays as it is.
static std::vector<BYTE*> s_moveSnapReturns;
static float s_snapScale = 1;

/// The time of their speed others may drift before the client puts them at the reported position: half a second in 4.x, a second in 5.x.
static float SnapTime(bool client5) {
    return client5 ? 1.0f : 0.5f;
}

/// Walking another character the rest of the way to where it stopped. The client walks it to the stop point a stop packet names, but takes it
/// as arrived once it crossed the plane through that point across its course, while it still turns out of its previous one; so it comes to
/// rest up to a meter or two to the side or beyond (0.2-1.8 m, about 1 m typical, measured 30.11 in 4.8) and stays there until the player
/// moves on, the hard correction starting at 3-4 m only. Once the client has stopped it, the mod moves it on to the stop point.
///
/// The walk is in three dimensions (4.8 CharacterObject::GoalReached, 0x1027A220, and Char::SetMoveGoal): the course is the unit vector to the
/// point, z included, and it arrives once 3D-closer than speed * 1.5 / 46 (0.2 m at 6 m/s) or once the point is behind it along that course.
/// A point on a box or a ledge a meter above a copy that came down beside it is neither: the copy walks on along the course, grinding
/// along the wall, until a long frame lifts it over the edge and it runs off (01.12). Nothing puts it back before the player moves on, so
/// the mod keeps watching a stopped character until its next packet and puts it on the point once it is plainly elsewhere.
struct Settle {
    void* entity = nullptr;   // the physical entity, as the stop's snap check names it
    float point[3] = {};      // the stop point
    float last[3] = {};       // where the character was in the frame before
    LARGE_INTEGER lastTime = {};
    LARGE_INTEGER started = {};
    bool active = false;
    bool verified = false;    // the entity's position reads as the client's own
    bool heldAt8 = false;     // the character held the entity at +8 at the stop, so that field tells whether it still is the same character
    bool pin = false;         // hold it at the stop point for a moment, it was put there out of the air
    int rewalks = 0;          // how often the stop was handed to the client again
    int putBacks = 0;         // how often the mod put it on the point while watching
    LARGE_INTEGER offSince = {}; // since when it has been off the point after the walk-in, 0 while it is not
    // the stop packet, to hand it to the client again: its own handler walks the character there, with the walk animation
    float heading = 0;
    float vector[3] = {};
    float stopPoint[3] = {};
    float carrier[3] = {};
    bool hasVector = false, hasStopPoint = false, hasCarrier = false;
    int mask = 0;
    INT64 a7 = 0, a8 = 0, a9 = 0;
    // the last move packet's speed, given to the copy once it flies without a goal (see FlyAtPacketSpeed)
    bool fly = false;
    bool flySeenAir = false;
    float flySpeed[2] = {};
    float runSpeed = 0; // m/s across of its last move packet with a vector on the ground, for the lead of a point move
};
static bool s_stopSnapped = false; // the stop being handled put the character there out of the air
static bool s_stopLetFall = false; // the stop being handled leaves the character to come down on the point by itself
static bool s_snapped = false;     // the client's own check put the character at the packet's position
static std::unordered_map<BYTE*, Settle> s_settle;
static BYTE* s_receiving = nullptr; // the character whose move packet is being handled
static bool s_receivingStop = false;
typedef void(__fastcall* CharUpdate_t)(BYTE* self);
typedef void(__fastcall* RecvMove_t)(BYTE* self, const float* position, float heading, const float* vector, const float* point, int mask,
    INT64 a7, INT64 a8, INT64 a9, INT64 a10);
static CharUpdate_t real_CharUpdate;
static RecvMove_t real_RecvMove;
constexpr float SETTLE_SPEED = 3.0f;        // m/s, a walk
constexpr float SETTLE_MAX_DISTANCE = 3.0f; // farther from the point it is put there: the client's own correction waits for a packet
constexpr float SETTLE_DONE = 0.02f;
constexpr double SETTLE_MAX_SECONDS = 1.5;  // the walk-in; after it the mod only watches
constexpr float STOP_SNAP_HEIGHT = 0.5f; // m between the character and a stop point that puts it there at once
constexpr double PIN_SECONDS = 0.3;
constexpr float LET_FALL_DISTANCE = 2.0f; // m beside the stop point within which a copy in the air comes down by itself
// m below the stop point the ground under it may lie; deeper it is another level (the floor beside a box the player landed on, 0.97 m
// on 01.12), from which the walk cannot climb back
constexpr float LET_FALL_DROP = 0.5f;
constexpr float REWALK_MIN = 0.15f;   // m; closer it is moved there unseen, farther the client walks it there
constexpr int REWALK_MAX = 2;
constexpr float REWALK_MAX_RISE = 0.6f; // m the point may lie above it for the walk; higher (a box, a ledge) it is put there
constexpr float FELL_BELOW = 1.0f;      // m below the point that puts it back at once: it went over an edge
constexpr float WATCH_OFF = 0.5f;       // m off the point, across or in height, that counts after the walk-in
constexpr double WATCH_SECONDS = 0.3;   // that long off before it is put back, so a slide still settling is not cut
constexpr int PUT_BACK_MAX = 3;         // per stop, should the place not hold it

/// IEntity::GetPhysics, at 0x180 of its vtable in 4.6-5.8; trusted only if what it returns is CryPhysics' CLivingEntity.
static HMODULE s_physics = nullptr;
static void* LivingEntity(void* entity) {
    if (!s_physics) {
        s_physics = GetModuleHandleW(L"CryPhysics.dll");
    }
    void* physics = (*(void* (__fastcall***)(void*))entity)[0x180 / 8](entity);
    if (!physics || !s_physics) {
        return nullptr;
    }
    BYTE* base = (BYTE*)s_physics;
    void** vtable = *(void***)physics;
    if (!InModule(s_physics, vtable, sizeof(void*)) || !InModule(s_physics, vtable[-1], 24)) {
        return nullptr;
    }
    DWORD descriptor = ((DWORD*)vtable[-1])[3];
    static const char NAME[] = ".?AVCLivingEntity@@";
    return InModule(s_physics, base + descriptor + 16, sizeof(NAME)) && memcmp(base + descriptor + 16, NAME, sizeof(NAME)) == 0 ? physics : nullptr;
}

/// pe_status_living (type 2) through IPhysicalEntity::GetStatus, slot 3: [9..11] its speed, [18] the height of the ground under it.
static bool LivingStatus(void* living, float speed[3], float* ground) {
    alignas(16) int status[64] = {};
    status[0] = 2;
    if (!(*(int(__fastcall***)(void*, int*))living)[3](living, status)) {
        return false;
    }
    const float* f = (const float*)status;
    speed[0] = f[9];
    speed[1] = f[10];
    speed[2] = f[11];
    *ground = f[18];
    return true;
}

/// pe_action_move (type 1) with iJump 3: CLivingEntity::Action sets the speed to the given vector. Keeps the vertical one, takes the horizontal away.
static void DropStraight(void* entity) {
    void* living = LivingEntity(entity);
    float speed[3], ground;
    if (!living || !LivingStatus(living, speed, &ground)) {
        return;
    }
    alignas(16) float move[8] = {};
    ((int*)move)[0] = 1;
    move[1] = 0;
    move[2] = 0;
    move[3] = speed[2];
    ((int*)move)[4] = 3;
    (*(int(__fastcall***)(void*, void*, int))living)[4](living, move, 0);
}

/// pe_action_reset (type 4 in CLivingEntity::Action): no speed and no requested speed left, through IPhysicalEntity::Action, slot 4.
static void StopPhysics(void* entity) {
    void* living = LivingEntity(entity);
    static bool logged;
    if (!logged) {
        logged = true;
        ModsLog("others snap: speed reset after a landing %s", living ? "through CLivingEntity" : "not available (no CLivingEntity behind the entity)");
    }
    if (living) {
        int reset[4] = { 4, 0, 0, 0 };
        (*(int(__fastcall***)(void*, void*, int))living)[4](living, reset, 0);
    }
}       // the snap leaves the speed it flew with, held there until the client sees it on the ground

/// pe_action_move (type 1) with iJump 3: sets the speed to the packet's across, the vertical one kept. True once set.
static bool SetFlightSpeed(void* entity, const float across[2]) {
    void* living = LivingEntity(entity);
    float speed[3], ground;
    if (!living || !LivingStatus(living, speed, &ground)) {
        return false;
    }
    float have = sqrtf(speed[0] * speed[0] + speed[1] * speed[1]);
    float want = sqrtf(across[0] * across[0] + across[1] * across[1]);
    if (fabsf(have - want) > 0.05f * max(want, 1.0f)) {
        alignas(16) float move[8] = {};
        ((int*)move)[0] = 1;
        move[1] = across[0];
        move[2] = across[1];
        move[3] = speed[2];
        ((int*)move)[4] = 3;
        (*(int(__fastcall***)(void*, void*, int))living)[4](living, move, 0);
    }
    return true;
}

/// IEntity::GetPos(bWorld), slot 1 of the entity; trusted only once it agreed with the position the client hands the snap check.
static const float* EntityPosition(void* entity) {
    return (*(const float* (__fastcall***)(void*, bool))entity)[1](entity, true);
}

/// No snap at the start of another character's jump: putting the entity where the jump started, right after the client set the jump up,
/// takes the jump away (the copy then runs to its goal on the ground; 22 of 23 jumps at 60 fps, 30.11).
/// Leading a running character by the round trip. Its move packet was sent when the player was there; it reaches this client the trip from his
/// client to the server and from the server here later, and the copy starts only then and runs at his speed, so it stays behind by that
/// time of his speed: 1.1 m at 12 m/s and a 60 ms ping, against 0.3 m with no ping (04.12). The packet's position is moved on by its
/// speed for this client's round trip before the client takes it; the client walks the copy there at its catch-up speed, without a jump,
/// and the snap check compares with the same point. That leaves 0.65-0.75 m at 12 m/s and 60 ms, close to where the server has the
/// player: it hears of him the trip from his client and the report window later. On stops the copy is still 0.4 m short of the stop
/// point when the stop arrives (19 stops, 04.12). On the ground only: a jump, a glide and a stop keep their position. A point move (a
/// click) has no vector: it is led by the speed of the character's last packet with one, and not past the point.
constexpr float LEAD_MAX_SECONDS = 0.3f;

static const float* LeadPosition(Settle& settle, const float* position, const float* vector, const float* point, int mask, float out[3]) {
    if (!position || (mask & 0x80) == 0 || (mask & 0x04) != 0) {
        return position;
    }
    float across[2];
    bool pointMove = false;
    if (vector && (vector[0] != 0 || vector[1] != 0)) {
        if (vector[2] > 0.01f || vector[2] < -0.01f) {
            return position; // a jump or a fall
        }
        across[0] = vector[0];
        across[1] = vector[1];
        settle.runSpeed = sqrtf(vector[0] * vector[0] + vector[1] * vector[1]);
    } else if (point && settle.runSpeed > 0) {
        float dx = point[0] - position[0], dy = point[1] - position[1];
        float length = sqrtf(dx * dx + dy * dy);
        if (length < 0.5f) {
            return position;
        }
        across[0] = dx / length * settle.runSpeed;
        across[1] = dy / length * settle.runSpeed;
        pointMove = true;
    } else {
        return position;
    }
    int ping = GetLeadPingMs();
    if (ping <= 0) {
        return position;
    }
    float seconds = min(ping / 1000.0f, LEAD_MAX_SECONDS);
    if (pointMove) {
        // not past the point it runs to
        float dx = point[0] - position[0], dy = point[1] - position[1];
        float room = sqrtf(dx * dx + dy * dy) - 0.2f;
        float step = sqrtf(across[0] * across[0] + across[1] * across[1]) * seconds;
        if (room <= 0) {
            return position;
        }
        if (step > room) {
            seconds *= room / step;
        }
    }
    out[0] = position[0] + across[0] * seconds;
    out[1] = position[1] + across[1] * seconds;
    out[2] = position[2];
    return out;
}

static void __fastcall zzRecvMove(BYTE* self, const float* position, float heading, const float* vector, const float* point, int mask, INT64 a7,
    INT64 a8, INT64 a9, INT64 a10) {
    // a move (POSITION) ends any walk-in, a stop or a fall report (no POSITION, no glide) starts one
    bool stop = (mask & 0x80) == 0 && (mask & 0x04) == 0;
    Settle& settle = s_settle[self];
    float led[3];
    position = LeadPosition(settle, position, vector, point, mask, led);
    settle.active = false;
    s_receiving = self;
    s_receivingStop = stop;
    s_stopSnapped = false;
    s_stopLetFall = false;
    s_snapped = false;
    real_RecvMove(self, position, heading, vector, point, mask, a7, a8, a9, a10);
    // the start of a jump that the client had to put the character back for: its snap dropped the goal and the jump with it, so the copy runs
    // instead of jumping. Handed over again, the character is at the takeoff already and the client sets the jump up
    if ((mask & 0xE0) == 0xC0 && vector && vector[2] > 0.01f && s_snapped) {
        s_snapped = false;
        real_RecvMove(self, position, heading, vector, point, mask, a7, a8, a9, a10);
    }
    s_receiving = nullptr;
    settle.fly = (mask & 0xE0) == 0xC0 && vector != nullptr;
    settle.flySeenAir = false;
    if (settle.fly) {
        settle.flySpeed[0] = vector[0];
        settle.flySpeed[1] = vector[1];
    }
    if (stop && s_stopLetFall && settle.entity) {
        __try {
            DropStraight(settle.entity); // it comes down on the stop point instead of flying on past it
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (stop && !s_stopSnapped && !s_stopLetFall && settle.entity) {
        __try {
            // on the ground the client turns it to the stop point at full speed and takes it as arrived once past it: with the speed it ran with,
            // it runs on a meter or two, over an edge too. From a standstill it walks there straight and stops at the point
            StopPhysics(settle.entity);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (stop && s_stopSnapped && settle.entity) {
        __try {
            StopPhysics(settle.entity); // the snap left it the speed of the jump, which would carry it past the stop point
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (stop && settle.entity) {
        settle.rewalks = 0;
        settle.putBacks = 0;
        settle.offSince.QuadPart = 0;
        settle.heading = heading;
        settle.mask = mask;
        settle.a7 = a7;
        settle.a8 = a8;
        settle.a9 = a9;
        settle.hasVector = vector != nullptr;
        if (vector) {
            memcpy(settle.vector, vector, sizeof(settle.vector));
        }
        settle.hasStopPoint = point != nullptr;
        if (point) {
            memcpy(settle.stopPoint, point, sizeof(settle.stopPoint));
        }
        settle.hasCarrier = a10 != 0;
        if (a10) {
            memcpy(settle.carrier, (const float*)a10, sizeof(settle.carrier));
        }
        memcpy(settle.point, position, sizeof(settle.point));
        memset(settle.last, 0, sizeof(settle.last));
        QueryPerformanceCounter(&settle.started);
        settle.lastTime = settle.started;
        settle.active = settle.verified;
        settle.heldAt8 = *(void**)(self + 8) == settle.entity;
        settle.pin = s_stopSnapped;
    }
}

/// Flying at the packet's speed. On a move packet the client sends the copy to the packet's position plus half a second of its vector, at
/// the speed that gets it there in that half second: the packet's own plus what the copy lags behind (x1.3 on average, 9 -> 13 m/s,
/// 03.12). On the ground the copy slows to its own speed once the goal is reached; in the air the client drops the goal and the copy
/// flies on with the speed it has, nothing steering it, and comes down 0.5-1 m past the player, whose landing then walks it back
/// facing forward. The lag is made up by the time the goal is dropped, so from then on the copy flies at the packet's speed; a move
/// packet that comes in while the copy is in the air (the client drops its goal at once) gives it that one's. Once per packet.
/// Where a character keeps what the flight needs, which moves between clients: the state the move handler checks for the air, and
/// whether the client still steers it to a goal (bit 8 of a flags dword in 4.6-5.6, a byte of its own in 5.8). Zero where not found.
struct FlyFields {
    DWORD state = 0;
    DWORD goal = 0;
    bool goalByte = false;
};
static FlyFields s_fly;
static void FlyAtPacketSpeed(BYTE* self, Settle& settle) {
    __try {
        if (!settle.entity || !settle.verified || *(void**)(self + 8) != settle.entity) {
            settle.fly = false;
            return;
        }
        int state = *(int*)(self + s_fly.state);
        bool inAir = state == 3 || state == 4;
        if (!inAir) {
            if (settle.flySeenAir) {
                settle.fly = false; // landed; a fall later on is not this packet's
            }
            return;
        }
        settle.flySeenAir = true;
        if (s_fly.goalByte ? *(self + s_fly.goal) != 0 : (*(unsigned*)(self + s_fly.goal) & 8) != 0) {
            return; // the client still steers it to the goal
        }
        if (SetFlightSpeed(settle.entity, settle.flySpeed)) {
            settle.fly = false;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        settle.fly = false;
    }
}

static void __fastcall zzCharUpdate(BYTE* self) {
    real_CharUpdate(self);
    auto it = s_settle.find(self);
    if (it == s_settle.end()) {
        return;
    }
    if (it->second.fly && s_fly.goal) {
        FlyAtPacketSpeed(self, it->second);
    }
    if (!it->second.active) {
        return;
    }
    Settle& settle = it->second;
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    double dt = (double)(now.QuadPart - settle.lastTime.QuadPart) / frequency.QuadPart;
    settle.lastTime = now;
    bool watching = (double)(now.QuadPart - settle.started.QuadPart) / frequency.QuadPart > SETTLE_MAX_SECONDS;
    __try {
        // the character keeps its entity at +8 (4.8, IEntity, as CharacterObject::MoveToGoal reads it); the mod lets go once that is no
        // longer the one the stop named. Checked from the start where it held it then: a character gone in the walk-in and another one made
        // at its address would otherwise be moved with the gone one's entity. In a client where that field is something else it lets go
        // after the walk-in, as before
        if ((watching || settle.heldAt8) && *(void**)(self + 8) != settle.entity) {
            settle.active = false;
            return;
        }
        const float* at = EntityPosition(settle.entity);
        float pos[3] = { at[0], at[1], at[2] };
        float ox = settle.point[0] - pos[0], oy = settle.point[1] - pos[1], oz = settle.point[2] - pos[2];
        float across = sqrtf(ox * ox + oy * oy);
        auto putBack = [&] {
            settle.putBacks++;
            real_SnapToServerPos(settle.entity, settle.point, pos, 0.0f, 0); // any difference puts it there, height too
            StopPhysics(settle.entity); // nor run on with what it had: the client's walk takes the point as reached
            memcpy(settle.last, settle.point, sizeof(settle.last));
            settle.offSince.QuadPart = 0;
        };
        if (settle.putBacks >= PUT_BACK_MAX) {
            settle.active = false;
            return;
        }
        if (!settle.pin && (oz > FELL_BELOW || across > SETTLE_MAX_DISTANCE)) {
            putBack(); // over an edge or carried off; the client would leave it there until the player moves on
            return;
        }
        if (watching) {
            if (across <= WATCH_OFF && fabsf(oz) <= WATCH_OFF) {
                settle.offSince.QuadPart = 0;
            } else if (settle.offSince.QuadPart == 0) {
                settle.offSince = now;
            } else if ((double)(now.QuadPart - settle.offSince.QuadPart) / frequency.QuadPart > WATCH_SECONDS) {
                putBack();
            }
            return;
        }
        if (settle.pin) {
            if ((double)(now.QuadPart - settle.started.QuadPart) / frequency.QuadPart < PIN_SECONDS) {
                float dx = settle.point[0] - pos[0], dy = settle.point[1] - pos[1], dz = settle.point[2] - pos[2];
                if (dx * dx + dy * dy + dz * dz > SETTLE_DONE * SETTLE_DONE) {
                    real_SnapToServerPos(settle.entity, settle.point, pos, 0.0f, 1);
                }
                memcpy(settle.last, settle.point, sizeof(settle.last));
                return;
            }
            settle.pin = false;
        }
        // the client still moves it: let it finish
        bool resting = fabsf(pos[0] - settle.last[0]) < 1e-4f && fabsf(pos[1] - settle.last[1]) < 1e-4f && fabsf(pos[2] - settle.last[2]) < 1e-4f;
        memcpy(settle.last, pos, sizeof(pos));
        if (!resting) {
            return;
        }
        float dx = ox, dy = oy;
        float distance = across;
        if (distance < SETTLE_DONE) {
            return; // there; watched on until the next packet
        }
        if (oz > REWALK_MAX_RISE) {
            putBack(); // up on a box or a ledge: the client's walk would never take it as arrived
            return;
        }
        if (distance >= REWALK_MIN && settle.rewalks < REWALK_MAX) {
            // from a standstill the client walks it straight to the point, with the walk animation
            settle.rewalks++;
            real_RecvMove(self, settle.point, settle.heading, settle.hasVector ? settle.vector : nullptr, settle.hasStopPoint ? settle.stopPoint : nullptr,
                settle.mask, settle.a7, settle.a8, settle.a9, settle.hasCarrier ? (INT64)settle.carrier : 0);
            QueryPerformanceCounter(&settle.started); // its own time again
            return;
        }
        float step = (float)min((double)distance, SETTLE_SPEED * min(dt, 0.1));
        float target[3] = { pos[0] + dx / distance * step, pos[1] + dy / distance * step, pos[2] };
        real_SnapToServerPos(settle.entity, target, pos, 0.0f, 1); // any difference puts it there
        memcpy(settle.last, target, sizeof(target));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        settle.active = false;
    }
}

static INT64 __fastcall zzSnapToServerPos(void* entity, float* reported, float* position, float maxDistance, char keepHeight) {
    BYTE* caller = (BYTE*)_ReturnAddress();
    if (s_receiving) {
        Settle& settle = s_settle[s_receiving];
        if (settle.entity != entity) {
            settle.entity = entity;
            settle.verified = false;
            __try {
                const float* at = EntityPosition(entity);
                settle.verified = fabsf(at[0] - position[0]) < 0.01f && fabsf(at[1] - position[1]) < 0.01f && fabsf(at[2] - position[2]) < 0.01f;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        // a stop says the player stands on the ground there. One the client still has in the air or on another level, for instance in the jump
        // that brought him to the edge of a cliff, would fly on past it, as nothing steers him in the air: put him there
        if (s_receivingStop && fabsf(position[2] - reported[2]) > STOP_SNAP_HEIGHT) {
            // still in the arc above the stop point, with ground under it about as high: the copy of a jump runs 0.2-0.3 s behind the jump, and
            // putting it down at once cuts the arc short. Let it come down by itself, straight, the client's height rule held off for this stop
            float dx = position[0] - reported[0], dy = position[1] - reported[1];
            float speed[3], ground = -1e9f;
            void* living = nullptr;
            __try {
                living = LivingEntity(entity);
                if (living && !LivingStatus(living, speed, &ground)) {
                    living = nullptr;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                living = nullptr;
            }
            if (living && position[2] > reported[2] && dx * dx + dy * dy < LET_FALL_DISTANCE * LET_FALL_DISTANCE && ground > reported[2] - LET_FALL_DROP) {
                keepHeight = 1;
                maxDistance = 1e9f; // nor the distance, which counts the height as well
                s_stopLetFall = true;
            } else {
                maxDistance = 0;
                s_stopSnapped = true;
            }
        }
    }
    for (BYTE* ret : s_moveSnapReturns) {
        if (ret == caller) {
            maxDistance *= s_snapScale;
            break;
        }
    }
    INT64 snapped = real_SnapToServerPos(entity, reported, position, maxDistance, keepHeight);
    if (s_receiving && snapped) {
        s_snapped = true;
    }
    return snapped;
}

namespace {

struct SnapPlaces {
    BYTE* snap = nullptr; // Char::SnapToServerPos
    size_t inAirChecks = 0;
    // where the calls of the move packet handler return to
    std::vector<BYTE*> moveReturns;
    // the jumps that keep the height in the air, to become nops
    std::vector<CodePatch> heightJumps;
    bool client5 = false;
    FlyFields fly;
    // the vtable of CharacterObject, the class of other characters, and the slots of its update and of the move packet handler
    void** charVtable = nullptr;
    int recvSlot = -1;
};

/// The vtable of a class by its RTTI name: the type descriptor, the complete object locator naming it, the vtable right after a pointer to it.
static void** FindVtable(HMODULE module, const char* name) {
    BYTE* base = (BYTE*)module;
    BYTE* text = FindBytes(module, name, strlen(name) + 1);
    if (!text) {
        return nullptr;
    }
    DWORD descriptor = (DWORD)(text - 16 - base);
    size_t size = ModuleImageSize(module);
    for (size_t offset = 0; offset + 24 <= size; offset += 4) {
        DWORD* col = (DWORD*)(base + offset);
        // signature 1 with a self reference in 5.x; 4.x has signature 0 and no self reference. The class hierarchy has to lie in the module,
        // which tells a locator from a base class descriptor naming the same type
        bool locator = col[3] == descriptor && col[1] == 0 && ((col[0] == 1 && col[5] == (DWORD)offset) || (col[0] == 0 && col[5] == 0));
        if (!locator || col[4] < 0x1000 || col[4] >= size) {
            continue;
        }
        BYTE* address = base + offset;
        for (size_t at = 0; at + 16 <= size; at += 8) {
            if (*(BYTE**)(base + at) == address) {
                return (void**)(base + at + 8);
            }
        }
    }
    return nullptr;
}

/// The goal flag from Char::SetMoveGoal, which sets it first thing: and dword [rcx+flags], ~8 in its prologue (4.x: mov rax, rsp;
/// sub rsp, 78h; 5.6: mov rax, rsp; mov [rax+18h], rbp; push rdi; sub rsp, 70h), or in 5.8 mov [rcx+X], r9d; movaps; setne al;
/// mov [rcx+goal], al. Every match has to name the same field.
static FlyFields LocateFlyFields(HMODULE game, DWORD state) {
    FlyFields fly;
    struct Shape {
        const char* pattern;
        int displacement;
        bool byte;
    };
    static const Shape SHAPES[] = {
        { "48 8B C4 48 83 EC 78 83 A1 ?? ?? 00 00 F7", 9, false },
        { "48 8B C4 48 89 68 18 57 48 83 EC 70 83 A1 ?? ?? 00 00 F7", 14, false },
        { "44 89 89 ?? ?? 00 00 44 0F 29 48 B8 0F 95 C0 88 81 ?? ?? 00 00", 17, true },
    };
    for (const Shape& shape : SHAPES) {
        std::vector<BYTE*> found = FindAllPatterns(game, shape.pattern);
        if (found.empty()) {
            continue;
        }
        DWORD goal = *(DWORD*)(found[0] + shape.displacement);
        for (BYTE* at : found) {
            if (*(DWORD*)(at + shape.displacement) != goal) {
                return fly;
            }
        }
        fly.state = state;
        fly.goal = goal;
        fly.goalByte = shape.byte;
        break;
    }
    return fly;
}

/// The client carries another character towards where its last move packet sends it and only puts it at the position a new packet
/// reports when it got further away than half a second of its speed in 4.x (3-4 m running) or a second in 5.x, or, unless it is in the
/// air, more than 1 m off in height. So others can be shown meters from where the server has them, and one that fell off a ledge in the
/// client stays down until it moves on (in the air the height is never corrected).
SnapPlaces LocateSnap(HMODULE game) {
    SnapPlaces places;
    // in Char::SnapToServerPos: unless keepHeight, fabs(reported z - z) compared with 1.0
    BYTE* body = FindPattern(game, "80 BC 24 80 00 00 00 00 75 1E F3 0F 5C 7B 08 F3 0F 5A C7 66 0F 54 05 ?? ?? ?? ?? F2 0F 5A C0 0F 2F 05 ?? ?? ?? ?? 77 04");
    // the move packet handler decides keepHeight: mov eax, [rdi+2DCh] (4.9: 2F4h); cmp eax, 3; je; cmp eax, 4; je (in the air or
    // falling), at the stop, the move and the move to a point
    std::vector<BYTE*> inAir = FindAllPatterns(game, "8B 87 ?? 02 00 00 83 F8 03 74 ?? 83 F8 04 74 ??");
    if (!body) {
        // 5.x: the same with other registers, and the state check is mov eax, [rdi+2ECh]; sub eax, 3; cmp eax, r14d (1); jbe
        body = FindPattern(game, "80 7C 24 ?? 00 75 1C F3 0F 5C 7B 08 0F 5A C7 0F 54 05 ?? ?? ?? ?? 66 0F 5A C0 0F 2F 05 ?? ?? ?? ?? 77 04");
        inAir = FindAllPatterns(game, "8B 87 ?? 02 00 00 83 E8 03 41 3B C6 76 ??");
        places.client5 = body != nullptr;
    }
    places.snap = body ? FunctionStart(body) : nullptr;
    places.inAirChecks = inAir.size();
    if (!places.snap || inAir.size() != 3) {
        return places;
    }
    BYTE* handler = FunctionStart(inAir[0]);
    BYTE* handlerEnd = FunctionBodyEnd(handler, 0x10000);
    places.charVtable = FindVtable(game, ".?AVCharacterObject@@");
    // the slot whose function holds the handler's checks; in 4.x SecureEngine splits it, so its unwind start is not the vtable's entry
    for (int slot = 2; places.charVtable && slot < 400; slot++) {
        BYTE* function = (BYTE*)places.charVtable[slot];
        if (!InModule(game, function, 1)) {
            break;
        }
        if (function == handler || (function <= inAir[0] && inAir[0] < FunctionBodyEnd(function, 0x10000))) {
            places.recvSlot = slot;
            break;
        }
    }
    for (BYTE* call : FindAllCallsTo(game, places.snap)) {
        if (call >= handler && call < handlerEnd) {
            places.moveReturns.push_back(call + 5);
        }
    }
    static const BYTE NOPS[2] = { 0x90, 0x90 };
    for (BYTE* check : inAir) {
        if (places.client5) {
            places.heightJumps.push_back(PlanPatch(check + 12, NOPS, 2));
            // the move also keeps the height at the start of a jump: test r13d, r13d; jne
            if (check[14] == 0x45 && check[15] == 0x85 && check[16] == 0xED && check[17] == 0x75) {
                places.heightJumps.push_back(PlanPatch(check + 17, NOPS, 2));
            }
            continue;
        }
        places.heightJumps.push_back(PlanPatch(check + 9, NOPS, 2));
        places.heightJumps.push_back(PlanPatch(check + 14, NOPS, 2));
        // the move also keeps the height at the start of a jump: test ebx, ebx; jne (4.8) or test r14d, r14d; jne (4.6)
        if (check[16] == 0x85 && check[17] == 0xDB && check[18] == 0x75) {
            places.heightJumps.push_back(PlanPatch(check + 18, NOPS, 2));
        } else if (check[16] == 0x45 && check[17] == 0x85 && check[18] == 0xF6 && check[19] == 0x75) {
            places.heightJumps.push_back(PlanPatch(check + 19, NOPS, 2));
        }
    }
    places.fly = LocateFlyFields(game, *(DWORD*)(inAir[0] + 2));
    return places;
}

/// A quarter of a second of their speed in place of the client's half second (a whole one in 5.x), and the height corrected in the air
/// too, so that one the client let fall off a ledge comes back up. Fixed rather than settings, like the move reports: shorter ones put
/// them back on every small difference, which shows as jitter, and longer ones bring back what the mod is for.
constexpr float SNAP_SECONDS = 0.25f;

void ApplySnap(const SnapPlaces& places) {
    real_SnapToServerPos = (SnapToServerPos_t)places.snap;
    if (!places.snap || places.inAirChecks != 3) {
        ModsLog("others snap: not found (snap %p, %zu in-air checks)", places.snap, places.inAirChecks);
        return;
    }
    s_moveSnapReturns = places.moveReturns;
    bool ok = true;
    for (const CodePatch& jump : places.heightJumps) {
        ok &= ApplyPatch(jump);
    }
    float clientTime = SnapTime(places.client5);
    if (s_moveSnapReturns.size() == 3) {
        s_snapScale = SNAP_SECONDS / clientTime;
        AttachHook(&(PVOID&)real_SnapToServerPos, zzSnapToServerPos);
        if (places.recvSlot > 0) {
            real_CharUpdate = (CharUpdate_t)places.charVtable[1];
            real_RecvMove = (RecvMove_t)places.charVtable[places.recvSlot];
            void* hooks[2] = { (void*)&zzCharUpdate, (void*)&zzRecvMove };
            int slots[2] = { 1, places.recvSlot };
            for (int i = 0; i < 2; i++) {
                ok &= PatchMemory(&places.charVtable[slots[i]], &hooks[i], sizeof(void*));
            }
            s_fly = places.fly;
            if (s_fly.goal) {
                ModsLog("others snap: walking others to where they stopped (vtable %p, handler in slot %d), jumps flown at the packet's speed (state "
                    "+%lX, goal %s +%lX)", places.charVtable, places.recvSlot, s_fly.state, s_fly.goalByte ? "byte" : "bit 8 of", s_fly.goal);
            } else {
                ModsLog("others snap: walking others to where they stopped (vtable %p, handler in slot %d), jumps as the client flies them (goal "
                    "flag not found)", places.charVtable, places.recvSlot);
            }
        } else {
            ModsLog("others snap: CharacterObject vtable not found (%p), no walk to the stop point", places.charVtable);
        }
    }
    ModsLog("others snap: snap at %p, %zu calls from the move handler, %g s (client %g s), height in the air (%zu jumps)%s",
        real_SnapToServerPos, s_moveSnapReturns.size(), SNAP_SECONDS, clientTime, places.heightJumps.size(),
        ok ? "" : ", patch failed");
}

} // namespace

void InstallOthersSnap(HMODULE game) {
    LocateThenApply(game, LocateSnap, ApplySnap);
}
