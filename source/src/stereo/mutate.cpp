#include "mutate.h"
#include "compasshead.h"  // D-338
#include "../core/addr.h"
#include "r1.h"
#include "../core/detour.h"
#include "../core/log.h"
#include "../core/mat.h"
#include "headcam.h"
#include "dlsseyes.h"
#include "sharpui.h"
#include "../fp/firstperson.h"
#include "../fp/body.h"
#include "../fp/arms.h"
#include "../fp/combat.h"
#include "../fp/walls.h"
#include "../fp/movelog.h"
#include "../fp/manual.h"
#include "../core/config.h"
#include "../input/vrmap.h"
#include "../input/vpad.h"
#include "../input/turning.h"
#include "../vr/xr.h"
#include "../diag/crashlog.h"
#include <cmath>
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cctype>

namespace gowvr::stereo {
namespace {

// tools/re/hookgen.py output for GoW.exe a3b83b87...
constexpr HookSite kBuildRenderViewTable{"BuildRenderViewTable", 0x14045b600, 5,
    {0x48, 0x89, 0x5c, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x4c, 0x8b, 0x05, 0xc7, 0x2f, 0x8f}};
constexpr HookSite kViewUpdate{"ViewUpdate", 0x1404e81a0, 7,
    {0x4c, 0x8b, 0xdc, 0x49, 0x89, 0x5b, 0x10, 0x49, 0x89, 0x6b, 0x18, 0x56, 0x57, 0x41, 0x56, 0x48}};

constexpr HookSite kRenderViewBuild{"RenderViewBuild", 0x1404d25b0, 5,
    {0x4c, 0x8b, 0xdc, 0x55, 0x53, 0x57, 0x49, 0x8d, 0xab, 0x18, 0xff, 0xff, 0xff, 0x48, 0x81, 0xec}};
constexpr uint64_t kMainRenderViewVa = 0x142448450;  // RenderView kind 0 (0x590 bytes), CAMERA_FINDINGS.md

constexpr uint64_t kViewTableVa = 0x1425314f0;  // 0xa0-byte entries (CAMERA_FINDINGS.md)
constexpr uint64_t kViewAPtrVa = 0x142d4e5d8;
constexpr int kEntryStride = 0xa0;
constexpr int kFrameMainIndex = 0x4ce0;

using PFN_Build = void(__fastcall*)(uint8_t* frameCtx);
using PFN_ViewUpdate = void(__fastcall*)(uint8_t* view);
PFN_Build o_Build = nullptr;
PFN_ViewUpdate o_ViewUpdate = nullptr;
uint8_t* g_base = nullptr;

using PFN_RVBuild = void(__fastcall*)(uint8_t* rv, int kind, uint8_t* view, uint64_t p4);
PFN_RVBuild o_RVBuild = nullptr;

enum Seam { kNone, kTable, kView, kRenderView };
std::atomic<int> g_seam{kNone};
std::atomic<int> g_framesLeft{0};
std::atomic<bool> g_readbackDue{false};
float g_yawRad = 0, g_offX = 0;
uint64_t g_applied = 0;

template <class T> T* At(uint64_t staticVa) { return (T*)((uint8_t*)GameVa(staticVa)); }

Mat4 Load(const void* p) { Mat4 m; memcpy(&m, p, sizeof(m)); return m; }
void Store(void* p, const Mat4& m) { memcpy(p, &m, sizeof(m)); }

const Mat4* g_deltaOverride = nullptr;  // full local-space delta (head-tracked eye), replaces offX/yaw when set
Mat4 Delta() { return g_deltaOverride ? *g_deltaOverride : Mul(LocalOffsetX(g_offX), LocalYaw(g_yawRad)); }

// Camera->world with pitch and roll removed (world up +Y assumed; logged by SetEyePoses): the head supplies them.
Mat4 Level(const Mat4& c) {
    float bx = c.m[2][0], bz = c.m[2][2];  // back axis projected on the horizontal plane
    float n = sqrtf(bx * bx + bz * bz);
    if (n < 1e-4f) return c;
    bx /= n; bz /= n;
    Mat4 r = c;
    r.m[2][0] = bx; r.m[2][1] = 0.f; r.m[2][2] = bz;
    r.m[1][0] = 0.f; r.m[1][1] = 1.f; r.m[1][2] = 0.f;
    r.m[0][0] = bz; r.m[0][1] = 0.f; r.m[0][2] = -bx;  // X = Y x Z
    return r;
}

// Mutates a (cam->world C, view*proj VP) pair consistently: P = C*VP, C' = D*C, VP' = inv(C')*P.
void Apply(uint8_t* camWorld, uint8_t* viewProj, uint8_t* viewOut, uint8_t* vpvOut, const uint8_t* viewport) {
    Mat4 C = Load(camWorld), VP = Load(viewProj);
    Mat4 P = Mul(C, VP);
    Mat4 C2 = Mul(Delta(), C);
    Mat4 V2 = RigidInverse(C2);
    Mat4 VP2 = Mul(V2, P);
    Store(camWorld, C2);
    Store(viewProj, VP2);
    if (viewOut) Store(viewOut, V2);
    if (vpvOut && viewport) Store(vpvOut, Mul(VP2, Load(viewport)));
}

void __fastcall hk_Build(uint8_t* frameCtx) {
    o_Build(frameCtx);
    if (g_seam != kTable) {
        if (g_readbackDue.exchange(false)) {
            int idx = *(int*)(frameCtx + kFrameMainIndex);
            uint8_t* e = At<uint8_t>(kViewTableVa) + idx * kEntryStride;
            uint8_t* viewA = *At<uint8_t*>(kViewAPtrVa);
            Log("mutate: readback after window: table C == viewA C ? %d", memcmp(e, viewA + 0x150, 64) == 0);
        }
        return;
    }
    int idx = *(int*)(frameCtx + kFrameMainIndex);
    if (idx < 0 || idx > 8) return;
    uint8_t* e = At<uint8_t>(kViewTableVa) + idx * kEntryStride;
    if (g_applied == 0) Log("mutate[table]: first apply idx=%d entry=%p yaw=%.3f rad offx=%.4f", idx, e, g_yawRad, g_offX);
    Apply(e + 0x00, e + 0x40, nullptr, nullptr, nullptr);
    ++g_applied;
    if (--g_framesLeft <= 0) {
        g_seam = kNone;
        g_readbackDue = true;
        Log("mutate[table]: window over after %llu frames", (unsigned long long)g_applied);
    }
}

std::atomic<bool> g_freeze{false};
uint8_t g_frozen[0x1d0];  // view A +0x10 .. +0x1e0 snapshot
bool g_haveFrozen = false;

// Head camera (owner report: shadows cut off behind Kratos). Shadow cascades, culling and secondary views are fitted
// from view A before the frame-graph kick, so the head-centred camera with the VR frustum is written into view A right
// after View::Update; the original game camera is kept (g_viewAOrig) as the base for the per-eye RenderView builds.
bool g_headCamOn = false;
bool g_armsDiag = false;
// ---- camera steering (camera yaw sync). In gameplay first person the VIEW turns only
// with the headset and the player's own right stick: God of War's camera swings behind Kratos on its own, and a view
// following it turned the world around the player (owner: "turning is broken"). The game camera still decides where
// the axe throw and Atreus' shots go, so a virtual right stick steers it toward where the head looks:
//   - while aiming (LT): yaw and pitch, so the throw lands where the player looks;
//   - otherwise only with gowvr.ini camsync=1 (in God of War right-stick flicks switch lock-on targets).
// Stick law (proportional, full stick a few degrees off, no fighting the player's own stick) plus its guards:
// a spin detector (camera runs away while the physical head is still -> pause) and a stuck detector (the camera does
// not answer, e.g. a scripted camera -> pause). The stick directions are learned from the player's own stick use.
struct CamSync {
    bool init = false, loaded = false, stickHeld = false;
    float renderYaw = 0.f, camPrev = 0.f, pitchPrev = 0.f, hmdPrev = 0.f;
    float sign = 0.f, signY = 1.f, learn = 0.f, learnY = 0.f;  // stick +X / +Y -> camera yaw / pitch direction
    float prevErr = 0.f, prevErrY = 0.f, spin = 0.f, stuck = 0.f, badY = 0.f;
    double pauseUntil = 0.0, lastT = 0.0;
    uint64_t trips = 0;
    // snap turning: how far the game camera still has to turn to face the view again (radians, the view yaw's sense) -
    // a snap turns only the view (owner: "after two 90 deg snaps the axe throw goes 45 - 90 deg off": throws follow the
    // game camera, which was up to 180 deg behind - and at 180 deg the aim steering could not tell left from right)
    float alignLeft = 0.f, alignStuck = 0.f;
    double alignSince = 0.0;
    uint64_t aligns = 0;
    // D-342: the standing catch-up (the game camera brought to the head while Kratos stands) - a gentler stick (lock-on
    // flicks), stopped when the camera jumps (a lock-on target switch), then paused
    float alignCap = 1.f;
    bool autoAlign = false;
    double autoOffSince = 0.0, autoPauseUntil = 0.0;
    uint64_t autoAligns = 0;
};
CamSync g_cs;
std::atomic<bool> g_camSyncOn{false};                 // steering outside aiming (gowvr.ini camsync)
float g_csFull = 8.f, g_csMin = 0.18f, g_csDead = 1.f;  // degrees to full stick, least stick that moves, deadband
float WrapPi(float a) {
    while (a > 3.14159265f) a -= 6.2831853f;
    while (a < -3.14159265f) a += 6.2831853f;
    return a;
}
double Seconds() {
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}
float StickFor(float errDeg, float sign) {
    const float a = fabsf(errDeg);
    if (sign == 0.f || a <= g_csDead) return 0.f;
    const float m = fminf((a - g_csDead) / g_csFull, 1.f);
    return sign * (errDeg > 0.f ? 1.f : -1.f) * (g_csMin + (1.f - g_csMin) * m);
}
// Returns the yaw the first-person view is built on this frame (the game camera's yaw while inactive).
float CamSyncYaw(float camYaw, float camPitch, float hmdYaw, float hmdPitch, bool active, bool aiming) {
    if (!g_cs.loaded) {
        g_cs.loaded = true;
        g_cs.sign = config::GetFloat("camsync_sign", 0.f);
        g_cs.signY = config::GetFloat("camsync_sign_y", 1.f) >= 0.f ? 1.f : -1.f;
        g_camSyncOn = config::GetFloat("camsync", 0.f) > 0.5f;
        g_csFull = fmaxf(config::GetFloat("camsync_full_deg", 8.f), 1.f);
        g_csMin = config::GetFloat("camsync_min", 0.18f);
        g_csDead = config::GetFloat("camsync_dead_deg", 1.f);
    }
    const double now = Seconds();
    const float dt = (float)fmin(fmax(now - g_cs.lastT, 0.001), 0.1);
    g_cs.lastT = now;
    if (!active || !g_cs.init) {
        input::SnapTakeSteps();  // (pushes outside gameplay first person do nothing)
        g_cs.renderYaw = g_cs.camPrev = camYaw;
        g_cs.pitchPrev = camPitch;
        g_cs.hmdPrev = hmdYaw;
        g_cs.init = active;
        g_cs.spin = g_cs.stuck = g_cs.badY = 0.f;
        input::SetCameraSyncStick(0.f, 0.f);
        return camYaw;
    }
    const float d = WrapPi(camYaw - g_cs.camPrev), dp = camPitch - g_cs.pitchPrev;
    g_cs.camPrev = camYaw;
    g_cs.pitchPrev = camPitch;
    const float hmdRate = fabsf(WrapPi(hmdYaw - g_cs.hmdPrev)) / dt * 57.2958f;  // deg/s of the physical head
    // D-316 (diagnostic, a Quest 3 / Virtual Desktop player with smooth turning: "Kratos' body sometimes fails to follow
    // the VR rotation and glitches; the interaction icon doesn't appear because his body isn't facing the interaction"):
    // a head yaw jump of > 25 deg in one frame is a tracking glitch / runtime recenter, not a head turn
    {
        const float hj = WrapPi(hmdYaw - g_cs.hmdPrev) * 57.2958f;
        static int logs = 0;
        if (fabsf(hj) > 25.f && logs++ < 40)
            Log("facing: HEAD YAW JUMP %.0f deg in one frame (%.1f -> %.1f deg, pitch %.0f, frame %.1f ms) - tracking glitch / "
                "recenter? (D-316)", hj, g_cs.hmdPrev * 57.2958f, hmdYaw * 57.2958f, hmdPitch * 57.2958f, dt * 1000.f);
    }
    g_cs.hmdPrev = hmdYaw;
    const vr::InputSnapshot in = vr::XrInput();
    // D-316: smooth turning - the right stick pushed but the game camera (which the view and the body follow) does not
    // turn: the turn never reaches the game (pad merge, focus, a scripted camera, lock-on)
    {
        static float pushedFor = 0.f, turnedDeg = 0.f;
        static int logs = 0;
        const float sx = in.focused && in.hand[1].active ? in.hand[1].stick[0] : 0.f;
        if (!input::SnapMode() && fabsf(sx) > 0.5f) {
            pushedFor += dt;
            turnedDeg += fabsf(d) * 57.2958f;
            if (pushedFor >= 0.5f) {
                if (turnedDeg < 3.f && logs++ < 40)
                    Log("facing: right stick pushed %.2f for 0.5 s but the game camera turned only %.1f deg - the turn does not "
                        "reach the game (focused %d, body-locked %d, cinematic %d, boat %d, turn_speed %.2f) (D-316)", sx,
                        turnedDeg, (int)in.focused, (int)fp::ContextBodyLocked(), (int)fp::InCinematic(), (int)fp::InBoat(),
                        config::GetFloat("turn_speed", 1.f));
                pushedFor = 0.f;
                turnedDeg = 0.f;
            }
        } else {
            pushedFor = 0.f;
            turnedDeg = 0.f;
        }
    }
    // snap turning (input/turning.cpp, the VR settings panel): a push turns the view's own yaw at once - and the drawn
    // body with it - the way the stick turns the camera in smooth turning (camsync_sign); the game camera is left alone,
    // and the stick's X is not "the player turns" then (the view does not follow the camera's own swings)
    const bool snap = input::SnapMode();
    if (const int n = input::SnapTakeSteps()) {
        const float dy = (g_cs.sign != 0.f ? g_cs.sign : -1.f) * (float)n * input::SnapStepRad();
        g_cs.renderYaw = WrapPi(g_cs.renderYaw + dy);
        fp::BodySnapYaw(dy);
        if (g_cs.autoAlign) g_cs.alignLeft = 0.f;  // D-342: a standing catch-up's rest is measured again later
        g_cs.alignLeft += dy;  // the game camera follows in the background (below)
        g_cs.alignSince = now;
        g_cs.alignStuck = 0.f;
        g_cs.autoAlign = false;
        g_cs.alignCap = 1.f;
        static int snapLogs = 0;
        if (snapLogs++ < 5) Log("turning: snap %+d x %.0f deg (view and body turned %.0f deg)", n, input::SnapStepRad() * 57.2958f, dy * 57.2958f);
    }
    // D-251 (owner: "I get on a rope and quickly get off it - the body breaks (I see it a bit in front of me), no button
    // prompts to get on the rope again, I can't jump over edges; going to third person and back fixes it"; owner log
    // before the toggle: the head looked at (-0.85 0.52), the game's camera at (0.23 -0.96) - ~150 deg apart): in F1 the
    // view follows the game camera only when the player turns it (or it jumps > 20 deg in a frame); a scripted camera's
    // slower swing (the rope's) is not followed - right for automatic camera moves, but after the quick get-off the game
    // camera stayed pointing behind the player, and the game's traversal prompts / look-at / jumps read that camera
    // (view B). When a body-locked context (rope, ladder, climbing, sync moves ...) ends, the game camera now catches up
    // with the view in the background (the snap turn's catch-up: steering only, the view does not move)
    // D-255 (owner: "approaching a rope that goes down a wall facing away from me, Kratos flips his whole body to face the
    // wall for the climb, but the view does not flip 180 deg - maybe like the boat fix"): in a body-locked context the
    // drawn body keeps the GAME's facing, but the view's yaw only followed turns the player made (D-181 put the view at the
    // body's current eye - its place, not its direction). During a body-locked traversal move (nav*: ropes, ladders,
    // climbing, chains - not the boat, which has its own rule) every turn the game gives Kratos' body now turns the view
    // with it, so a flip to face the wall flips the view. gowvr.ini climb_view_follows 0 = off
    bool traversal = false;  // (also: no camera-cut following meanwhile - the body turn is the view's turn)
    {
        static const bool followOn = config::GetFloat("climb_view_follows", 1.f) > 0.5f;
        static bool haveGy = false;
        static float lastGy = 0.f, turned = 0.f;
        float gp[3], gy = 0.f;
        if (followOn && fp::ContextBodyLocked() && !fp::InBoat()) {
            char prim[96];
            fp::HeroPrimaryAnim(prim, sizeof(prim));
            const char* act = fp::ActiveMoveAnim();
            // D-278 (owner: "make chest opening animations like the F1 boat or climbing scenes"): the chests' moves
            // (r_heroa00.as: envTripleChestUnlocked, envRunicChest*, envLegendaryChest*, envContainerCommon / Legendary /
            // Coffin*) - already body-locked (the view at the body's eye, D-164) - turn the view with Kratos' body too
            auto chest = [](const char* n) {
                if (!n || _strnicmp(n, "env", 3) != 0) return false;
                char l[96];
                size_t i = 0;
                for (; n[i] && i < sizeof(l) - 1; ++i) l[i] = (char)tolower((unsigned char)n[i]);
                l[i] = 0;
                return (strstr(l, "chest") || strstr(l, "container")) && !strstr(l, "vendor");
            };
            traversal = _strnicmp(prim, "nav", 3) == 0 || (act && _strnicmp(act, "nav", 3) == 0) || chest(prim) || chest(act);
        }
        if (traversal && fp::GameRoot(gp, &gy)) {
            if (haveGy) {
                const float dg = WrapPi(gy - lastGy);
                if (fabsf(dg) < 0.6f) {  // a turn over frames (not a teleport / respawn)
                    g_cs.renderYaw = WrapPi(g_cs.renderYaw + dg);
                    turned += dg;
                }
            }
            lastGy = gy;
            haveGy = true;
        } else {
            if (haveGy && fabsf(turned) > 0.5f) {
                static int logs = 0;
                if (logs++ < 20) Log("camsync: the view turned with Kratos' body in a climb / rope / chest move (%.0f deg) (D-255 / D-278)", turned * 57.2958f);
            }
            haveGy = false;
            turned = 0.f;
        }
    }
    {
        static bool wasLocked = false;
        const bool locked = fp::ContextBodyLocked();
        if (wasLocked && !locked) {
            const float off = WrapPi(g_cs.renderYaw + hmdYaw - camYaw);
            if (fabsf(off) > 0.44f) {  // 25 deg
                g_cs.alignLeft = off;
                g_cs.alignSince = now;
                g_cs.alignStuck = 0.f;
                g_cs.autoAlign = false;
                g_cs.alignCap = 1.f;
                static int realigns = 0;
                if (realigns++ < 20)
                    Log("camsync: body-locked move over - the game camera turned back toward the view (%.0f deg) (D-251)",
                        off * 57.2958f);
            }
        }
        wasLocked = locked;
    }
    const float rx = snap ? 0.f : in.hand[1].stick[0], ry = in.hand[1].stick[1];
    g_cs.stickHeld = g_cs.stickHeld ? (fabsf(rx) > 0.05f || fabsf(ry) > 0.05f) : (fabsf(rx) > 0.15f || fabsf(ry) > 0.15f);
    // D-245: a physical pad's right stick or the mouse turning the camera is the player turning too (the view follows;
    // no steering against it) - it was only the VR stick, so with those the F1 view did not turn and aiming fought them
    const bool extLook = input::ExternalLookActive();
    // D-342: the standing catch-up's own steering made the game camera jump (a lock-on target switch, not the player):
    // stop it and pause it for 15 s; the view does not turn with that jump
    if (g_cs.autoAlign && g_cs.alignLeft != 0.f && !g_cs.stickHeld && !extLook && fabsf(d) > 0.35f) {
        g_cs.alignLeft = 0.f;
        g_cs.autoAlign = false;
        g_cs.alignCap = 1.f;
        g_cs.autoPauseUntil = now + 15.0;
        static int logs = 0;
        if (logs++ < 20)
            Log("camsync: standing catch-up stopped - the game camera jumped %.0f deg (lock-on target switch?), paused 15 s "
                "(D-342)", d * 57.2958f);
        input::SetCameraSyncStick(0.f, 0.f);
        return g_cs.renderYaw;
    }
    if (g_cs.stickHeld || extLook || fabsf(d) > 0.35f) {  // the player turns (or a quick turn / cut): the view turns with it
        if (g_cs.autoAlign) {  // D-342: the player (or a cut) turns - the standing catch-up is measured again later
            g_cs.alignLeft = 0.f;
            g_cs.autoAlign = false;
            g_cs.alignCap = 1.f;
        }
        if (fabsf(rx) > 0.05f || extLook || (fabsf(d) > 0.35f && !traversal)) g_cs.renderYaw = WrapPi(g_cs.renderYaw + d);
        {   // D-316: which kind of follow moved the view (a camera jump without the player's stick = a cut / game turn)
            static int logs = 0;
            if (fabsf(d) > 0.35f && logs++ < 60)
                Log("facing: game camera jumped %.0f deg in one frame - the view %s (right stick %.2f, external look %d, "
                    "traversal %d) (D-316)", d * 57.2958f,
                    fabsf(rx) > 0.05f || extLook || !traversal ? "turned with it" : "did NOT turn with it", rx, (int)extLook,
                    (int)traversal);
        }
        if (fabsf(rx) > 0.5f && fabsf(d) < 0.35f) {
            g_cs.learn += d * (rx > 0.f ? 1.f : -1.f);
            if (fabsf(g_cs.learn) > 0.6f) {
                const float s = g_cs.learn > 0.f ? 1.f : -1.f;
                if (s != g_cs.sign) {
                    g_cs.sign = s;
                    config::SetFloat("camsync_sign", s);
                    Log("camsync: learned stick direction %+.0f (right stick +X %s the camera yaw)", s, s > 0.f ? "increases" : "decreases");
                }
                g_cs.learn = 0.f;
            }
        }
        if (fabsf(ry) > 0.5f && fabsf(rx) < 0.3f && fabsf(dp) < 0.2f) {
            g_cs.learnY += dp * (ry > 0.f ? 1.f : -1.f);
            if (fabsf(g_cs.learnY) > 0.25f) {
                const float s = g_cs.learnY > 0.f ? 1.f : -1.f;
                if (s != g_cs.signY) {
                    g_cs.signY = s;
                    config::SetFloat("camsync_sign_y", s);
                    Log("camsync: learned pitch stick direction %+.0f", s);
                }
                g_cs.learnY = 0.f;
            }
        }
        g_cs.spin = g_cs.stuck = g_cs.badY = 0.f;
        input::SetCameraSyncStick(0.f, 0.f);
        return g_cs.renderYaw;
    }
    // the snap's camera catch-up: what the camera turned this frame comes off; done when it got there, after 3 s, or
    // when the camera does not answer (lock-on, a scripted camera: steering there would switch lock-on targets)
    const float csSign = g_cs.sign != 0.f ? g_cs.sign : -1.f;
    if (g_cs.alignLeft != 0.f) {
        const float before = g_cs.alignLeft;
        g_cs.alignLeft -= d;
        const float camRateA = fabsf(d) / dt * 57.2958f;
        g_cs.alignStuck = camRateA < 5.f ? g_cs.alignStuck + dt : 0.f;
        if (before * g_cs.alignLeft <= 0.f || fabsf(g_cs.alignLeft) < 0.03f || now - g_cs.alignSince > 3.0 ||
            g_cs.alignStuck > 0.3f) {
            if (++g_cs.aligns <= 5 || g_cs.aligns % 50 == 0)
                Log("camsync: snap catch-up %s (%.0f deg left, %llu)",
                    g_cs.alignStuck > 0.3f ? "stopped - the camera does not answer" : "done", g_cs.alignLeft * 57.2958f,
                    (unsigned long long)g_cs.aligns);
            if (g_cs.autoAlign && g_cs.alignStuck > 0.3f) g_cs.autoPauseUntil = now + 5.0;  // D-342: no retry at once
            g_cs.alignLeft = 0.f;
            g_cs.autoAlign = false;
            g_cs.alignCap = 1.f;
        }
    }
    const bool steerYaw = aiming || g_camSyncOn.load();
    // D-342 (a player: "the 3rd person character angle is not synchronised with 1st person - ledge climbing is not active
    // because of that"): standing, the game camera stayed where the last stick turn / walk left it while the player turned
    // the headset (or snapped, and the snap's catch-up gave up), up to 176 deg off - and the game's traversal prompts /
    // look-at / jumps read that camera (D-251). Standing in gameplay F1 (not aiming, sticks at rest, not moving, no attack,
    // not body-locked / traversing, climbing or rowing by hand, no R3 - lock-on / finisher - in the last 10 s), a game
    // camera > 45 deg off the head for 0.8 s is brought to the head in the background like the snap's catch-up (steering
    // only, the view does not move), at most 0.6 stick (a full flick switches lock-on targets). gowvr.ini
    // standing_camera 0 = off (read live); camsync 1 steers always, as before
    {
        const bool on = config::GetFloat("standing_camera", 1.f) > 0.5f;
        float plx = 0.f, ply = 0.f;
        input::PlayerLeftStick(&plx, &ply);
        const float lsx = in.focused && in.hand[0].active ? in.hand[0].stick[0] : 0.f;
        const float lsy = in.focused && in.hand[0].active ? in.hand[0].stick[1] : 0.f;
        const bool standing = !fp::HeroMoving() && plx * plx + ply * ply < 0.04f && lsx * lsx + lsy * lsy < 0.04f;
        const float errA = WrapPi(g_cs.renderYaw + hmdYaw - camYaw);
        const bool can = on && !steerYaw && !aiming && g_cs.alignLeft == 0.f && now >= g_cs.pauseUntil &&
                         now >= g_cs.autoPauseUntil && standing && !traversal && !fp::ContextBodyLocked() &&
                         !fp::CombatBusy() && !fp::CombatR3Recent(10000) && !fp::ManualClimbActive() &&
                         !fp::ManualRowActive();
        if (can && fabsf(errA) > 45.f * 0.0174533f) {
            if (g_cs.autoOffSince == 0.0) g_cs.autoOffSince = now;
            if (now - g_cs.autoOffSince >= 0.8) {
                g_cs.autoOffSince = 0.0;
                g_cs.alignLeft = errA;
                g_cs.alignSince = now;
                g_cs.alignStuck = 0.f;
                g_cs.autoAlign = true;
                g_cs.alignCap = 0.6f;
                if (++g_cs.autoAligns <= 20 || g_cs.autoAligns % 50 == 0)
                    Log("camsync: standing - the game camera is brought to the head (%.0f deg off) (%llu, D-342)",
                        errA * 57.2958f, (unsigned long long)g_cs.autoAligns);
            }
        } else {
            g_cs.autoOffSince = 0.0;
        }
    }
    if (g_cs.alignLeft != 0.f && !aiming && now >= g_cs.pauseUntil) {
        g_cs.prevErr = WrapPi(g_cs.renderYaw + hmdYaw - camYaw) * 57.2958f;
        const float sx = StickFor(g_cs.alignLeft * 57.2958f, csSign);
        input::SetCameraSyncStick(fmaxf(-g_cs.alignCap, fminf(g_cs.alignCap, sx)), 0.f);
        return g_cs.renderYaw;
    }
    float err = WrapPi(g_cs.renderYaw + hmdYaw - camYaw) * 57.2958f;  // head's world yaw vs the game camera
    // a snap's catch-up still running: the far side of 180 deg is the way the snap went, not the shorter-looking one
    if (g_cs.alignLeft != 0.f && fabsf(err) > 90.f && err * g_cs.alignLeft < 0.f) err += g_cs.alignLeft > 0.f ? 360.f : -360.f;
    const float errY = (hmdPitch - camPitch) * 57.2958f;                   // head pitch vs the game camera's
    if (!steerYaw || now < g_cs.pauseUntil) {
        g_cs.spin = g_cs.stuck = g_cs.badY = 0.f;
        g_cs.prevErr = err;
        g_cs.prevErrY = errY;
        input::SetCameraSyncStick(0.f, 0.f);
        return g_cs.renderYaw;
    }
    float x = StickFor(err, g_cs.sign);
    float y = aiming ? StickFor(errY, g_cs.signY) : 0.f;
    const float camRate = fabsf(d) / dt * 57.2958f;
    // spin detector: the camera keeps turning, the physical head is still and the error does not close
    if (fabsf(x) > 0.5f && camRate > 30.f && hmdRate < 35.f && fabsf(err) >= fabsf(g_cs.prevErr) - 0.1f) g_cs.spin += dt;
    else g_cs.spin = 0.f;
    // stuck detector: steering hard, the camera does not answer (scripted camera, lock-on)
    if (fabsf(x) > 0.8f && fabsf(err) > 30.f && camRate < 5.f) g_cs.stuck += dt;
    else g_cs.stuck = 0.f;
    if (g_cs.spin > 0.25f || g_cs.stuck > 1.f) {
        ++g_cs.trips;
        g_cs.pauseUntil = now + (g_cs.spin > 0.25f ? 0.5 : 2.0);
        if (g_cs.trips <= 20 || g_cs.trips % 100 == 0)
            Log("camsync: %s (error %.0f deg, camera %.0f deg/s, head %.0f deg/s) -> steering paused (%llu)",
                g_cs.spin > 0.25f ? "camera runs away" : "camera does not answer", err, camRate, hmdRate,
                (unsigned long long)g_cs.trips);
        g_cs.spin = g_cs.stuck = 0.f;
        x = y = 0.f;
    }
    // pitch: the stick direction is only learned from the player's own stick; a pitch error that grows while steering
    // means the direction is inverted in the game's settings -> flip it
    if (fabsf(y) > 0.5f && fabsf(errY) > 8.f && fabsf(errY) > fabsf(g_cs.prevErrY) + 0.05f) g_cs.badY += dt;
    else g_cs.badY = 0.f;
    if (g_cs.badY > 0.3f) {
        g_cs.signY = -g_cs.signY;
        config::SetFloat("camsync_sign_y", g_cs.signY);
        Log("camsync: pitch error grows while steering -> pitch stick direction flipped to %+.0f", g_cs.signY);
        g_cs.badY = 0.f;
        y = 0.f;
    }
    g_cs.prevErr = err;
    g_cs.prevErrY = errY;
    static uint64_t steered = 0;
    if (++steered % 90 == 1)  // live evidence for tuning (how fast God of War's camera answers the stick)
        Log("camsync: %s err %.1f deg pitchErr %.1f deg stick(%.2f %.2f) camera %.0f deg/s sign(%+.0f %+.0f) (%llu frames)",
            aiming ? "aim" : "always", err, errY, x, y, camRate, g_cs.sign, g_cs.signY, (unsigned long long)steered);
    input::SetCameraSyncStick(x, y);
    return g_cs.renderYaw;
}
void CamSyncEnable(bool on) { g_camSyncOn = on; config::SetFloat("camsync", on ? 1.f : 0.f); g_cs.init = false; Log("camsync: %s (outside aiming)", on ? "on" : "off"); }
  // diagnostic: arms driven without the head camera
// Headset aiming (owner: "implement headset based throwing of the axe"): while aiming in gameplay first person the
// head camera is also written into view B, the gameplay-facing view (26 read sites: traversal prompts, look-at,
// animation, Lua - CAMERA_FINDINGS.md), so the game's aim reads where the head looks without waiting for the stick
// steering. Position and orientation of the head (eye midpoint); the game's projection is kept.
constexpr uint64_t kViewBPtrVa = 0x142d4e5e0;
std::atomic<bool> g_aimHead{false};
Mat4 g_headWorld;           // last frame's head camera (view A after the head camera), game thread
// D-147: the same with view A's projection tangents, for the enemy health bars (read on the animation job threads)
SRWLOCK g_uiCamLock = SRWLOCK_INIT;
Mat4 g_uiCam{};
float g_uiCamTan[2] = {0.f, 0.f};
ULONGLONG g_uiCamAt = 0;

uint64_t g_aimViewBWrites = 0;
// Owner: "when i throw something it throws it a bit lower than it should" -> the aim view is pitched up by this
// (degrees, gowvr.ini aim_pitch_deg, Alt+F5/F6 -/+0.5).
float g_aimPitchDeg = -1000.f;
bool g_fpBaseValid = false;  // this frame's first-person base (set at View::Update)
Mat4 g_fpBase;
void HeadCameraIntoViewA(uint8_t* view);

// D-083 (owner: "make the UI on the screen like 75% size"): in the headset the UI covered the whole eye image, its edges
// out at the borders of the view. The 2D views C / D (UI; ortho, CAMERA_FINDINGS.md) get their clip x/y scaled about the
// centre: projection and view x projection columns 0/1, the inverse projection rows 0/1, and the two viewport products
// rebuilt from them. Stereo frames only (the flat 2D screen keeps the full UI). Trade-off: markers the UI places over
// 3D points (prompts, enemy bars) move toward the centre by the same factor.
constexpr uint64_t kViewCPtrVa = 0x142d4e5e8, kViewDPtrVa = 0x142d4e5f0;
constexpr uint64_t kInPauseMenuVa = 0x1422e795b;  // byte set by the Lua binding inPauseMenu (0x140906a40)
constexpr uint64_t kVideoHandleVa = 0x142d4df18;   // the Bink player's open video (BinkOpen result, 0 = none)
constexpr uint64_t kVideoClosingVa = 0x142d1b5d4;  // its closing-frame count (0 while it plays)
float g_uiScale = -1.f;
int g_screen2DMode = -1;
std::atomic<bool> g_screen2D{false};
std::atomic<uint64_t> g_viewAUpdates{0};  // D-083 loadwatch
uint64_t g_uiScaled = 0, g_uiUpdates = 0;
// VR check (log): why a UI view update was not scaled here, and the flat screen's signals (UiDiagText). On another
// game build a view laid out differently would show up as "not orthographic" / never marked instead of scaled.
uint64_t g_uiSkipCam = 0, g_uiSkipPersp = 0, g_uiSharp = 0;
bool g_lastPause = false, g_lastLoading = false, g_lastFaded = false, g_lastVideo = false;
std::atomic<int> g_loadsDone{0};  // D-271: loading screens that ended this session
float g_lastFadeA = 0.f;

// D-102 (owner: "make the aiming icon bigger in F3 and F1 mode"): the UI is one layer (D-101), so in the first-person
// modes it gets its own scale - ui_scale_fp 0.5 (third person keeps ui_scale 0.35). In F1 the Combat HUD (health / rage /
// runic bars) is hidden anyway (CombatHudTick), so mainly the reticle, prompts and subtitles grow. "uiscalefp <s>"
float g_uiScaleFp = -1.f;
// D-257 (owner: "the UI is way too big - shrink it by about 25 %; in F1, checking my health with the left hand at the
// head, I barely see the health bar at the edge - but don't break the shop's UI"): one overall multiplier on ui_scale /
// ui_scale_fp (so a gowvr.ini holding the old numbers shrinks too), not on the shop's UI. gowvr.ini ui_size (0.75; 1 = as
// before), read live
float UiSizeMul() {
    const float m = config::GetFloat("ui_size", 0.75f);
    return m > 0.1f && m <= 2.f ? m : 1.f;
}
// D-335 (owner: "make the shop UI 10 percent smaller", then "10 percent smaller again"): the shop's UI size (D-257) times
// ui_size_shop (0.81 = 0.9 x 0.9) - the whole UI picture (sharp UI / HUD layer), the hacksilver and other money counters included
static float ShopUiMul() {
    static const float m = config::GetFloat("ui_size_shop", 0.81f);
    return m > 0.1f && m <= 2.f ? m : 1.f;
}
// D-285 (owner, a Steam Link player on Quest: "the UI is tiny and low resolution"; their log: rendered eye frustum tanX
// 1.192 (100 deg) - the owner's PS VR2 2.300 (133 deg)): the HUD is a share of the rendered frustum, tuned on the
// PS VR2 - on a narrower headset it came out about half as wide in the view. The scale now keeps the HUD at the same
// angle as on the PS VR2: x ui_ref_tan (2.3) / the rendered tanX, 0.5 .. 2.5, the result at most 0.95 of the frustum.
// gowvr.ini ui_same_angle 0 = a share of the frustum, as before
float EyeTanXForAim();
float UiHeadsetFactor() {
    static const float ref = config::GetFloat("ui_ref_tan", 2.3f);
    const float tx = EyeTanXForAim();
    if (tx <= 0.1f || ref <= 0.1f || config::GetFloat("ui_same_angle", 1.f) < 0.5f) return 1.f;
    return fminf(fmaxf(ref / tx, 0.5f), 2.5f);
}
float UiFit(float s) { return fminf(s * UiHeadsetFactor(), 0.95f); }
void UiScaleView(uint8_t* view) {
    if (g_uiScale < 0.f) g_uiScale = config::GetFloat("ui_scale", 0.35f);  // D-094b: 0.35 (owner; 0.75, 0.55, 0.4 were too big)
    if (g_uiScaleFp < 0.f) g_uiScaleFp = config::GetFloat("ui_scale_fp", 0.42f);
    ++g_uiUpdates;
    const int fpm = fp::FpMode();
    // D-103 (owner: "the bigger aiming icon also in normal, non F1 / F3"): the reticle shows only while aiming, so in
    // third person the UI takes the first-person scale while the aim trigger (left) is held and 400 ms after (the reticle
    // fades out); the HUD bars on screen grow with it while aiming (one UI layer, D-101)
    static ULONGLONG aimSeen = 0;
    {
        const vr::InputSnapshot in = vr::XrInput();
        if ((in.focused && in.hand[0].active && in.hand[0].trigger > 0.25f) || input::PlayerAimInput())  // D-245
            aimSeen = GetTickCount64();
    }
    const bool aiming = aimSeen && GetTickCount64() - aimSeen < 400;
    // D-257: the overall size (ui_size) shrinks everything but the shop's UI, which keeps its own size
    const float s = UiFit(fp::InShop() ? g_uiScale * ShopUiMul()  // D-335
                                       : ((fpm == 1 || fpm == 2 || aiming) && g_uiScaleFp > 0.05f ? g_uiScaleFp : g_uiScale) * UiSizeMul());  // D-285
    if (!g_headCamOn || g_screen2D.load()) { ++g_uiSkipCam; return; }
    float* P = (float*)(view + 0xd0);
    if (P[11] != 0.f || P[15] != 1.f) { ++g_uiSkipPersp; return; }  // orthographic only (a perspective P has P23 = -1)
    // D-104 sharp HUD: the UI is drawn unscaled into the mod's own target and pasted in scaled (sharpui.cpp)
    if (SharpUiMarkView(view)) { ++g_uiSharp; return; }
    if (s <= 0.05f || fabsf(s - 1.f) < 1e-3f) return;
    float* VP = (float*)(view + 0x50);
    float* iP = (float*)(view + 0x190);
    // the headset's vertical stretch undone (UiVerticalFix; the orthographic P gives the UI's width / height)
    const float sy = s * UiVerticalFix(fabsf(P[0]) > 1e-9f ? fabsf(P[5] / P[0]) : 0.f);
    for (int r = 0; r < 4; ++r) {
        P[r * 4 + 0] *= s; P[r * 4 + 1] *= sy;
        VP[r * 4 + 0] *= s; VP[r * 4 + 1] *= sy;
        iP[r] /= s; iP[4 + r] /= sy;
    }
    const Mat4 vp = Load(view + 0x1d0);
    const Mat4 a = Mul(Load(view + 0x50), vp), b = Mul(Load(view + 0xd0), vp);
    memcpy(view + 0x90, &a, sizeof(a));
    memcpy(view + 0x110, &b, sizeof(b));
    if (++g_uiScaled <= 3 || g_uiScaled % 5000 == 0)
        Log("ui: 2D view %p drawn at %.2f (scaled %llu of %llu updates)", (void*)view, s, (unsigned long long)g_uiScaled,
            (unsigned long long)g_uiUpdates);
}

// D-102 (owner: "in F1 hide the health / Spartan Rage / runic bars so they only show on some action"): the game's own HUD
// option Combat HUD ("Display Kratos and Atreus combat information"; Lua SetUserCombatHUDSetting 0x140763130 -> byte
// 0x141078feb; LIVE harness 2026-10-04: 0 Off, 1 On, 2 Touch - a direct write hides / shows the bars at once, and with
// Touch a touchpad (Back) tap shows them for a few seconds). Entering F1 sets f1_combat_hud (default 2 Touch: hidden
// until called; -1 leaves the game's setting); leaving F1 puts the player's own value back (kept in gowvr.ini
// combat_hud_restore, so a setting saved by the game while in F1 is not taken as the player's)
// D-262 (owner, D-260 build: "it only works when I hover my hand first - nothing appears - then hold L2, it appears";
// "the rule shouldn't apply outside first person"; owner log: F1 "Combat HUD 2 -> 0", F1 off "back to 2", gowvr.ini
// combat_hud_restore=2). STATIC (win_platform_009 sub_14075a2xx, game_objects_070, unattributed_140700000_034 / _038):
// the bars' visibility is byte 0x141078feb == 1, or == 2 (Touch) with the touch timer 0x141079150 < 3.5 s; the timer is
// reset to 0 while the pad's FingerOnTouchpad is set (EVT_TOUCH_STARTED to the UI scripts), counts up with the frame time
// and sends EVT_TOUCH_ENDED when it passes 3.5. Off -> On by a write alone leaves the bars hidden until the scripts get
// an event (aiming, as the owner found). Now F1 is Touch again (f1_combat_hud 2) and the peek is a TOUCH: in the
// PlayStation mode the virtual pad reports a finger on the touchpad (vpad.cpp), so the game calls the bars up its own
// way; when the hand comes down the timer is put at 3.45 s, so they go at once (not 3.5 s later). Without a PlayStation
// pad (the Xbox mode) the peek writes On as before. Touch never comes up by itself in fights (only a touch resets the
// timer); the peek no longer fires with the shield raised (vrmap.cpp). Outside first person (F1 / F3) no peek at all.
// On a 2D screen (pause menu, settings) the byte is the player's own setting even in F1, so the menu shows it and the
// game saves it - the old builds' F1 value got saved that way and came back in third person as "Touch". A 2 found in
// combat_hud_restore (or, until the pause menu is first opened, in the byte outside F1) is taken as that leftover once
// (gowvr.ini combat_hud_v262): the player's setting becomes On
// D-338 (owner 2026-12-09: "can you port over to gow 2018 vr mod these things from this mod: ... +compass ui shows where im
// looking in vr (third person or first person)" - the GoW Ragnarok VR mod's compass by the head): the HUD compass' layout
// sub_1408aa670 reads the output camera's matrix once, inline - `mov rax, [0x1422a93d0]` at 0x1408aa76d, then its rows
// + 0xaa0 .. + 0xadf (stereo/compasshead.h: the decompile). Its entry hook points that one read (a stub, compasshead.h
// CompassStubBytes) at the head camera for the call (HeadCameraForUi: view A's head camera this frame - in first person at
// Kratos' eyes, in third person the game's camera with the head's look in it), kept level, at the head's place: the bar and
// its markers turn with the head. Every other reader of the camera keeps the game's. No fresh head camera (VR off, a 2D
// screen) = the game's. gowvr.ini compass_head 0 = the game camera's (read live). D-311's Always / Head (when it shows) is
// unchanged
constexpr HookSite kCompassLayout{"CompassLayout", 0x1408aa670, 6,
    {0x48, 0x8b, 0xc4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8d, 0xa8, 0x08}};
constexpr HookSite kCompassCamRead{"CompassCameraRead", 0x1408aa76d, 7,
    {0x48, 0x8b, 0x05, 0x5c, 0xec, 0x9f, 0x01, 0x0f, 0x10, 0x80, 0xa0, 0x0a, 0x00, 0x00, 0x0f, 0x29}};
constexpr uint64_t kOutputCameraPtr = 0x1422a93d0;  // ADDR-009 (the camera system; + 0xaa0 its world matrix)
using PFN_CompassLayout = void(__fastcall*)(void*, void*, void*, void*);
PFN_CompassLayout o_CompassLayout = nullptr;
alignas(16) float g_compassMat[16];        // the head's level matrix (the layout copies it at once, on its own thread)
volatile uint64_t g_compassCamBase = 0;    // the stub's slot: g_compassMat - 0xaa0 during a call by the head, 0 = the game's
std::atomic<uint32_t> g_compassHead{0}, g_compassGame{0};
bool CompassGameMatSeh(const uint8_t* cam, float* out) {
    __try {
        memcpy(out, cam + 0xaa0, 16 * sizeof(float));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
void __fastcall hk_CompassLayout(void* a, void* b, void* c, void* d) {
    static ULONGLONG readAt = 0;
    static bool on = true;
    if (const ULONGLONG t = GetTickCount64(); !readAt || t - readAt > 1000) {
        readAt = t;
        const bool was = on;
        on = config::GetFloat("compass_head", 1.f) > 0.5f;
        if (was != on) Log("compass: %s (compass_head)", on ? "follows the head" : "the game camera's again");
    }
    Mat4 h;
    float tx = 0.f, ty = 0.f, game[16];
    bool byHead = false;
    if (on && HeadCameraForUi(&h, &tx, &ty)) {
        const uintptr_t slot = GameVa(kOutputCameraPtr);
        const uint8_t* cam = slot ? *(const uint8_t* const*)slot : nullptr;
        byHead = cam && CompassGameMatSeh(cam, game) && CompassHeadMatrix(game, &h.m[0][0], g_compassMat);
    }
    if (byHead) {
        g_compassCamBase = (uint64_t)(uintptr_t)g_compassMat - 0xaa0;
        const uint32_t n = g_compassHead.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || n % 5400 == 0) {
            float gx = 0.f, gz = -1.f, hx = 0.f, hz = -1.f;
            CompassHeading(game, &gx, &gz);
            CompassHeading(g_compassMat, &hx, &hz);
            Log("compass: the HUD compass reads where the head looks - head bearing %.0f deg, the game camera's %.0f deg (%u "
                "layouts by the head, %u by the game camera)", atan2f(hx, -hz) * 57.2958f, atan2f(gx, -gz) * 57.2958f, n,
                g_compassGame.load());
        }
    } else {
        g_compassGame.fetch_add(1, std::memory_order_relaxed);
    }
    o_CompassLayout(a, b, c, d);
    g_compassCamBase = 0;
}
// D-311 (owner: "add an option in VR settings: Compass (first person) Always / Head - with Head it only displays the
// compass UI as long as you hold the left hand near the left side of your head"; "Always should just be the game's
// normal rendering"). STATIC - r_ui.wad mainhud.lua (Lua 5.2 bytecode read with tools/re/_luadis.py): UpdateCompass =
// compassPriorityList:GetAvailable() ? ShowCompass (Compass.Show, AlphaFade("Compass", 0.6, 0.5 s)) : HideCompass
// (Compass.Hide, AlphaFade("Compass", 0, 0.5 s)); its "HUD Display Setting" item is HandleDisplaySetting(
// game.UI.GetUserCompassSetting()) = hidden for 0 (Off), or 2 (Touch) without a touch - the Combat HUD's own rule (D-102:
// 0 Off, 1 On, 2 Touch). SetUserCompassSetting (sub_140763250) writes byte 0x14107910a (profile bits 12-13,
// win_platform_008 / _009). UpdateCompass runs from UpdateHUD - on EVT_REFRESH_HUD (the settings menu sends it after
// SetUserCompassSetting) and on EVT_TOUCH_STARTED / _ENDED; the game itself sends EVT_TOUCH_ENDED (sub_14075a0d0,
// UI_CALL_EVENT, its own thread) the frame its touch timer 0x141079150 passes 3.5 s (EVT_TOUCH_ENDED = touchPad false +
// UpdateHUD(false): the same refresh as 3.5 s after any touchpad touch). So with Head, in gameplay first person, the
// byte is 1 while the left hand is at the left side of the head (input::LeftHandAtHead) and 0 otherwise, and on each
// change the timer is put just under 3.5 s: next frame the game refreshes the HUD and the compass fades in / out its
// own way, markers and distance labels with it (a second nudge 200 ms later covers a write lost to the game's own
// timer update). The player's own setting stays underneath: it is back in the byte outside first person, on every 2D
// screen (the pause menu shows / changes / saves it), and while a profile save is pending (0x1422c6930, set before
// sub_140663b70 writes the profile; held at most 3 s); gowvr.ini compass_restore / compass_forced put it back next
// session if the game ended while forced. Always (compass_fp 0, the default): the mod does not touch the compass
void CompassTick(bool menu) {
    uint8_t* c = (uint8_t*)GameVa(0x14107910aull);
    float* touchT = (float*)GameVa(0x141079150ull);
    const uint8_t* savePending = (const uint8_t*)GameVa(0x1422c6930ull);
    const ULONGLONG now = GetTickCount64();
    static bool forcing = false;
    static uint8_t real = 1;
    static int shown = -1, leftover = -1;
    static ULONGLONG nudgeAgain = 0, saveSince = 0;
    auto nudge = [&](bool again) {
        *touchT = 3.499f;  // the game passes 3.5 next frame -> EVT_TOUCH_ENDED -> UpdateHUD -> UpdateCompass
        nudgeAgain = again ? now + 200 : 0;
    };
    if (nudgeAgain && now >= nudgeAgain) { nudgeAgain = 0; *touchT = 3.499f; }
    if (leftover < 0) leftover = config::GetFloat("compass_forced", 0.f) > 0.5f ? 1 : 0;
    const bool head = config::GetFloat("compass_fp", 0.f) > 0.5f;
    const bool f1 = fp::FpMode() == 1 && !menu;
    if (f1 && head) {
        if (!forcing) {
            forcing = true;
            leftover = 0;
            real = *c <= 2 ? *c : (uint8_t)1;
            config::SetFloat("compass_restore", (float)real);
            config::SetFloat("compass_forced", 1.f);
            shown = -1;
            Log("hud: Compass (first person) = Head - shown only with the left hand at the left side of the head (the "
                "game's own compass setting %d kept underneath, D-311)", (int)real);
        }
        if (*savePending) { if (!saveSince) saveSince = now; } else saveSince = 0;
        const bool holdReal = saveSince && now - saveSince < 3000;  // a profile save is being written: the player's value
        const int want = input::LeftHandAtHead() ? 1 : 0;
        const uint8_t put = holdReal ? real : (uint8_t)want;
        if (*c != put) *c = put;
        if (want != shown) {
            shown = want;
            nudge(true);
        }
    } else if (forcing) {
        forcing = false;
        *c = real;
        config::SetFloat("compass_forced", 0.f);
        nudge(true);
        Log("hud: compass back to the game's own setting %d (%s, D-311)", (int)real,
            menu ? "a menu / 2D screen" : !head ? "Compass = Always" : "not in gameplay first person");
    } else if (leftover == 1 && !menu) {
        // the game ended while the compass was forced - the profile may hold the forced value: the player's own goes back
        // until the pause menu is first opened (from then on the player's own changes count)
        const int restore = (int)config::GetFloat("compass_restore", 1.f);
        if (restore >= 0 && restore <= 2 && *c != (uint8_t)restore) {
            *c = (uint8_t)restore;
            nudge(false);
            static int logs = 0;
            if (logs++ < 5) Log("hud: compass setting %d put back (the game ended while Head mode forced it, D-311)", restore);
        }
        if (PauseMenuOpen()) {
            leftover = 0;
            config::SetFloat("compass_forced", 0.f);
        }
    }
}

void CombatHudTick() {
    static int want = -2;
    if (want == -2) want = (int)config::GetFloat("f1_combat_hud", 2.f);
    uint8_t* v = (uint8_t*)GameVa(0x141078febull);
    // (D-311: the D-218 / D-262 head peek - the byte On / a touchpad touch while the left hand was at the head - is gone)
    uint8_t real = *v;
    static bool repair = config::GetFloat("combat_hud_v262", 0.f) < 0.5f;
    static bool repairArmed = repair;
    if (repairArmed) {
        repairArmed = false;
        config::SetFloat("combat_hud_v262", 1.f);
        if ((int)config::GetFloat("combat_hud_restore", 1.f) == 2) {
            config::SetFloat("combat_hud_restore", 1.f);
            Log("hud: combat_hud_restore 2 was the old first-person value saved by the game - the player's setting is On (D-262)");
        }
    }
    const bool menu = Screen2DFrame();
    if (PauseMenuOpen()) repair = false;
    // D-284: health bars on the left hand: in F1 the Combat HUD is On (the bars always there - xr.cpp puts them on the
    // hand). D-311: always (the head option and its peek are gone; f1_combat_hud -1 still leaves the game's setting alone)
    if (want >= 0 && want <= 2) {
        static bool applied = false;
        constexpr int wantNow = 1;
        const bool f1 = fp::FpMode() == 1 && !menu;
        if (f1 && !applied) {
            applied = true;
            int cur = real;
            if (repair && cur == 2) cur = 1;
            if (cur != want && cur <= 2) config::SetFloat("combat_hud_restore", (float)cur);
            real = (uint8_t)wantNow;
            Log("hud: F1 - Combat HUD %d -> %d (%s)", cur, wantNow, wantNow == 2 ? "Touch: hidden until called" : wantNow == 0 ? "Off" : "On");
        } else if (!f1 && applied) {
            applied = false;
            const int restore = (int)config::GetFloat("combat_hud_restore", 1.f);
            if (real == want || real == wantNow) {
                real = (uint8_t)restore;
                Log("hud: %s - Combat HUD back to %d", menu ? "menu open in F1 (the player's own setting meanwhile)" : "F1 off",
                    restore);
            }
        } else if (!f1 && !applied && repair && real == 2 && !menu) {
            real = 1;
            repair = false;
            Log("hud: third person - Combat HUD 2 (the old first-person value saved by the game) -> 1 On (D-262)");
        }
    }
    if (*v != real) *v = real;
    CompassTick(menu);  // D-311
}

// D-107 (owner: "make the cursor move to the centre of the view - in the flat game it's on the right"; "the cursor is
// head tracked but it's not showing where I shoot"). LIVE capture in the owner's game, the "help Atreus aim at the deer"
// sequence: the game draws its crosshair at UI (0.623, 0.5) and aims through it; its aim view (view B) is zoomed to
// tan 0.296 x 0.167 (33 deg), the eye images are tan 2.30 x 1.60 (133 deg). With the head as view B the arrow went ~4 deg
// right of where the head looks, and the HUD showed the crosshair elsewhere again. Now view B is also turned so the ray
// through the game's reticle IS the head's (aim_pitch_deg-pitched) forward, and the sharp HUD draws the reticle there:
// at the centre of the view (raised by aim_pitch_deg) - cursor, head and shot agree. Reticle spots (UI uv): gameplay
// (axe; LIVE hudshot) ui_reticle_x / _y 0.5 / 0.4366, radius ui_reticle_r 0.045; cinematic aim sections (Atreus'
// crosshair) ui_reticle_cine_x / _y / _r 0.623 / 0.5 / 0.06. Only while the sharp HUD runs (otherwise the reticle is not
// drawn at the centre, so the shot is left as before); gowvr.ini aim_reticle_align 0 turns it off.
struct AimRet { float srcU, srcV, srcR, dstU, dstV; };
AimRet g_aimRet{0.5f, 0.4366f, 0.045f, 0.5f, 0.5f};
std::atomic<ULONGLONG> g_aimRetTick{0};
float EyeTanYForAim();
float EyeTanXForAim();
// the game's reticle spot (UI uv) and its D-104 circle radius: gameplay or a cinematic aim section
void ReticleSpot(float* u, float* v, float* r) {
    static float g[6] = {-1.f};
    if (g[0] < 0.f) {
        g[0] = config::GetFloat("ui_reticle_x", 0.5f);
        g[1] = config::GetFloat("ui_reticle_y", 0.4366f);
        g[2] = config::GetFloat("ui_reticle_r", 0.0225f);  // D-152: half (was 0.045)
        g[3] = config::GetFloat("ui_reticle_cine_x", 0.623f);
        g[4] = config::GetFloat("ui_reticle_cine_y", 0.5f);
        g[5] = config::GetFloat("ui_reticle_cine_r", 0.07f);  // D-152: half (was 0.06); D-238: 0.07 (Atreus' whole crosshair)
    }
    const bool cine = fp::InCinematic();
    *u = cine ? g[3] : g[0];
    *v = cine ? g[4] : g[1];
    *r = cine ? g[5] : g[2];
}
// ui_reticle_mode 2: where the ordinary sharp-HUD paste draws the game's reticle in the eye image (sharpui.cpp
// Composite: about the image centre, x the HUD scale, vertically x UiVerticalFix)
void DrawnReticle(float* du, float* dv) {
    float u, v, r;
    ReticleSpot(&u, &v, &r);
    const float s = UiScaleCurrent(), fy = UiVerticalFix(SharpUiAspect());
    *du = 0.5f + (u - 0.5f) * s;
    *dv = 0.5f + (v - 0.5f) * s * fy;
}
// The rotation (row vectors) that turns the ray (x, y, -1) onto -Z: yaw about Y, then pitch about X
Mat4 RayToForward(float x, float y) {
    const float a = atanf(x), L = sqrtf(1.f + x * x), b = atan2f(-y, L);
    Mat4 Ry{}, Rx{};
    Ry.m[0][0] = cosf(a); Ry.m[0][2] = -sinf(a); Ry.m[1][1] = 1.f; Ry.m[2][0] = sinf(a); Ry.m[2][2] = cosf(a); Ry.m[3][3] = 1.f;
    Rx.m[0][0] = 1.f; Rx.m[1][1] = cosf(b); Rx.m[1][2] = sinf(b); Rx.m[2][1] = -sinf(b); Rx.m[2][2] = cosf(b); Rx.m[3][3] = 1.f;
    return Mul(Ry, Rx);
}
void AlignReticleToHead(uint8_t* view, Mat4* hw) {
    static int align = -1;
    if (align < 0) align = config::GetFloat("aim_reticle_align", 1.f) > 0.5f ? 1 : 0;
    if (!align || !SharpUiActive()) return;
    float u, v, r;
    ReticleSpot(&u, &v, &r);
    const bool cine = fp::InCinematic();
    const float* P = (const float*)(view + 0xd0);  // view B's own projection (kept): P00 = 1/tanX, P11 = 1/tanY
    if (P[0] <= 0.f || P[5] <= 0.f) return;
    // the reticle ray in view B's camera space (looks down -Z): (x, y, -1)
    const float x = (u - 0.5f) * 2.f / P[0], y = (0.5f - v) * 2.f / P[5];
    // Q turns that ray onto -Z (row vectors: yaw about Y, then pitch about X); view B = Q * the aiming head
    const float a = atanf(x), L = sqrtf(1.f + x * x), b = atan2f(-y, L);
    *hw = Mul(RayToForward(x, y), *hw);
    // where that is in the eye image: mode 2 the drawn reticle (hk_ViewUpdate turned the head toward it), otherwise the
    // head's forward raised by aim_pitch_deg (the D-104 circle is pasted there)
    const float ty = EyeTanYForAim();
    float du = 0.5f, dv = ty > 0.f ? 0.5f - tanf(g_aimPitchDeg * 0.0174533f) / (2.f * ty) : 0.5f;
    if (SharpUiReticleMode() == 2) DrawnReticle(&du, &dv);
    g_aimRet = {u, v, r, du, dv};
    g_aimRetTick = GetTickCount64();
    static uint64_t n = 0;
    if (++n == 1 || n % 900 == 0)
        Log("aim: reticle (%.3f %.3f)%s aligned to the head - view B turned %.1f deg yaw %.1f deg pitch (tan %.3f x %.3f); "
            "drawn at (%.3f %.3f)",
            u, v, cine ? " cinematic" : "", -a * 57.2958f, b * 57.2958f, 1.f / P[0], 1.f / P[5], g_aimRet.dstU,
            g_aimRet.dstV);
}

void __fastcall hk_ViewUpdate(uint8_t* view) {
    o_ViewUpdate(view);
    if (view == *At<uint8_t*>(kViewAPtrVa)) {  // D-083: latched once per frame (the kick and xr.cpp read it)
        ++g_viewAUpdates;
        CombatHudTick();  // D-102
        diag::PassTableWatch();  // D-220g
        if (g_screen2DMode < 0) g_screen2DMode = config::GetFloat("screen_2d_menus", 1.f) > 0.5f ? 1 : 0;
        // loading screens (owner: "make loadings be in the 2D floating space too"): LIVE loadwatch through a Continue
        // load - the tip / spinning-logo screen is drawn by ordinary stereo kicks, none of the game's flags tested
        // marks it, but Kratos is not posed at all for its whole length (no hero world pass, ~570 frames) while he is
        // posed every frame on the title scene and in gameplay (F1: eyesync even forces his pass each frame; cutscenes
        // not measured). screen_2d_loading_frames frames without a hero pass = a loading screen. (A pause stops his
        // passes too: the 2D screen then stays ~10 frames after the pause menu closes.)
        // (LIVE: single hero passes happen inside a load - left only after 10 posed frames in a row, no on/off flash)
        // D-085 (owner: "loading starts, ~1 s full VR, then 2D, and again ~1 s VR before it loads up"): those seconds are
        // the game's full-screen FADES around the load - 0x1422ae730..74c are two fade overlay colours (RGBA; "Quitting
        // to main menu" sets the first to opaque black 0,0,0,1), LIVE loadwatch: alpha 74c = 1 through the fade-out
        // before the load and the fade-in after it, alpha 73c = 1 for ~2 s after that - while Kratos is still / again
        // posed. A screen covered by a fade (alpha >= 0.9) is a 2D screen too; Kratos-not-posed now after 10 frames
        // (was 30). IsInCinematicMode: his passes may pause while a cutscene shows others (not measured) - there the
        // no-pose rule waits 240 frames. A fade left on for 1200 posed frames in a row is ignored (stuck overlay).
        static uint64_t lastHeroPasses = 0;
        static int noHero = 0, heroRun = 0;
        static bool loading = false;
        const uint64_t hp = fp::HeroWorldPassCount();
        if (hp != lastHeroPasses) { noHero = 0; ++heroRun; } else { ++noHero; heroRun = 0; }
        lastHeroPasses = hp;
        static const int loadFrames = (int)config::GetFloat("screen_2d_loading_frames", 10.f);
        const int needNoHero = fp::InCinematic() ? (loadFrames > 0 ? 240 : 0) : loadFrames;
        if (needNoHero > 0 && noHero >= needNoHero) loading = true;
        else if (needNoHero <= 0 || heroRun >= 10) loading = false;
        const float fadeA = fmaxf(*At<float>(0x1422ae74c), *At<float>(0x1422ae73c));
        static int fadePosed = 0;
        const bool fadeCover = fadeA >= 0.9f && fadeA <= 1.01f;
        fadePosed = fadeCover && heroRun > 0 ? fadePosed + 1 : 0;
        static const bool fadeOn = config::GetFloat("screen_2d_fades", 1.f) > 0.5f;
        const bool faded = fadeOn && fadeCover && fadePosed < 1200;
        const bool pause = *At<uint8_t>(kInPauseMenuVa) != 0;
        // a full-screen video (owner + a tester: the PlayStation Studios logo at startup was stretched over the whole
        // view): the game's one Bink player (video_bink: BinkOpen -> 0x142d4df18, cleared after its 3 closing frames
        // counted in 0x142d1b5d4). The title scene behind the logo already poses Kratos, so the loading rule switched
        // to stereo. "Playing" as the game itself tests it: handle set and not closing. (The other videos are the skill
        // previews in the menus - a 2D screen anyway.)
        const bool video = *At<uint64_t>(kVideoHandleVa) != 0 && *At<int32_t>(kVideoClosingVa) == 0;
        if (g_lastLoading && !loading) ++g_loadsDone;  // D-271
        g_lastPause = pause; g_lastLoading = loading; g_lastFaded = faded; g_lastFadeA = fadeA; g_lastVideo = video;
        // D-327 (owner: "in the shop make it a flat 2D screen floating in black"): at the shop (fp::InShop - the vendor's
        // moves envVendor*, D-257) the same flat screen as the pause menu. gowvr.ini screen_2d_shop 0 = off
        // D-333 (owner: "when you opt out of the shop it still stays 2D"): the shop test now runs here every frame -
        // inside FirstPersonBase it stopped as soon as the 2D screen skipped the head camera, so InShop stayed true
        // D-334 (owner: "nah, make the shop still 3D"): off by default - the shop is stereo third person (D-207)
        static const bool shopOn = config::GetFloat("screen_2d_shop", 0.f) > 0.5f;
        fp::ShopTick();
        const bool shop = shopOn && fp::InShop();
        const bool on = g_headCamOn &&
                        (g_screen2DMode == 2 || (g_screen2DMode == 1 && (pause || loading || faded || video || shop)));
        if (on != g_screen2D.load())
            Log("ui: %s", on ? (shop && !pause ? "2D screen (shop): flat game camera, one kick"
                                      : pause ? "2D screen (pause menu): flat game camera, one kick"
                                      : video ? "2D screen (video playing): flat game camera, one kick"
                                      : loading ? "2D screen (loading: Kratos not posed): flat game camera, one kick"
                                      : faded ? "2D screen (screen faded out): flat game camera, one kick"
                                                : "2D screen (forced)")
                             : "2D screen off: stereo");
        g_screen2D = on;
    }
    if (view == *At<uint8_t*>(kViewCPtrVa) || view == *At<uint8_t*>(kViewDPtrVa)) UiScaleView(view);
    if (g_freeze && view == *At<uint8_t*>(kViewAPtrVa)) {
        if (!g_haveFrozen) {
            memcpy(g_frozen, view + 0x10, sizeof(g_frozen));
            g_haveFrozen = true;
            Log("mutate: view A frozen (cam pos %.4f %.4f %.4f)", *(float*)(view + 0x180), *(float*)(view + 0x184),
                *(float*)(view + 0x188));
        }
        memcpy(view + 0x10, g_frozen, sizeof(g_frozen));
        // fall through: a view-seam mutation may be applied on top of the frozen pose
    }
    if (view == *At<uint8_t*>(kViewAPtrVa)) {
        fp::BodyPostAnim();
        if (!g_headCamOn) {
            // armsdiag: drive the arms in the flat third-person view (simulated hands) so the hands can be inspected
            Mat4 b, hands[2];
            bool valid[2] = {false, false};
            bool on = g_armsDiag && fp::DiagBodyBase(&b);
            if (on) HeadcamHandsWorld(b, hands, valid);
            fp::ArmsUpdate(on, on ? hands : nullptr, on ? valid : nullptr);
            fp::BodyFollowYaw(0.f, false, false);  // VR off: hand the facing back to the game
        }
    }
    if (g_headCamOn && !g_screen2D.load() && view == *At<uint8_t*>(kViewAPtrVa)) HeadCameraIntoViewA(view);
    if (g_aimHead.load() && view == *At<uint8_t*>(kViewBPtrVa)) {
        if (g_aimPitchDeg < -999.f) g_aimPitchDeg = config::GetFloat("aim_pitch_deg", 3.f);
        Mat4 hw = g_headWorld;  // pitch up about the camera's right axis (it looks down -Z)
        if (SharpUiReticleMode() == 2 && SharpUiActive() && EyeTanXForAim() > 0.f && EyeTanYForAim() > 0.f) {
            // ui_reticle_mode 2: the head's ray through the drawn reticle (eye-image uv -> the eye frustum's tangents)
            float du, dv;
            DrawnReticle(&du, &dv);
            const Mat4 q = RayToForward((2.f * du - 1.f) * EyeTanXForAim(), (1.f - 2.f * dv) * EyeTanYForAim());
            Mat4 qt{};  // its inverse (a rotation: the transpose) turns -Z onto that ray
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) qt.m[i][j] = q.m[j][i];
            qt.m[3][3] = 1.f;
            hw = Mul(qt, g_headWorld);
        } else {
            const float ap = g_aimPitchDeg * 0.0174533f, ca = cosf(ap), sa = sinf(ap);
            for (int j = 0; j < 3; ++j) {
                const float y = g_headWorld.m[1][j], z = g_headWorld.m[2][j];
                hw.m[1][j] = y * ca + z * sa;
                hw.m[2][j] = z * ca - y * sa;
            }
        }
        AlignReticleToHead(view, &hw);  // D-107
        Mat4 d = Mul(hw, RigidInverse(Load(view + 0x150)));
        g_deltaOverride = &d;
        Apply(view + 0x150, view + 0x50, view + 0x10, view + 0x90, view + 0x1d0);
        g_deltaOverride = nullptr;
        if (++g_aimViewBWrites == 1 || g_aimViewBWrites % 900 == 0)
            Log("aim: head camera written into view B (%llu frames)", (unsigned long long)g_aimViewBWrites);
    }
    if (g_seam != kView || view != *At<uint8_t*>(kViewAPtrVa)) return;
    if (g_applied == 0) Log("mutate[view]: first apply view=%p yaw=%.3f rad offx=%.4f", view, g_yawRad, g_offX);
    Apply(view + 0x150, view + 0x50, view + 0x10, view + 0x90, view + 0x1d0);
    ++g_applied;
    if (--g_framesLeft <= 0) {
        g_seam = kNone;
        g_readbackDue = true;
        Log("mutate[view]: window over after %llu frames", (unsigned long long)g_applied);
    }
}

// Camera delivery by parameter: the RenderView builder reads the engine view it is given; hand it a modified copy of
// view A instead of view A itself. View A (and its gameplay/job readers) never sees the delta.
alignas(16) uint8_t g_viewCopy[0x380];
// View A write-back (owner report: fog/smoke drawn as flat walls in both eyes): systems inside the kick besides the
// RenderView builder (particle billboarding, fog volume) read view A directly, so each eye's camera is also written into
// view A. The original of this frame is kept (g_viewAOrig) so eye 1 is built from it, not from eye 0's result; if no
// View::Update ran since (view A still equals what we last wrote), the previous original is reused.
bool g_viewAWrite = true;
alignas(16) uint8_t g_viewAOrig[0x380];
alignas(16) uint8_t g_viewALast[0x380];
bool g_viewAOrigValid = false;

// Per-eye offset set by the R1 double kick around each kick (eye camera through the same parameter override).
std::atomic<bool> g_eyeOn{false};
float g_eyeOffX = 0.f, g_eyeYaw = 0.f;
int g_eyeIndex = 0;
bool g_eyePoseMode = false, g_eyeLevel = true;
Mat4 g_eyeDelta[2];
float g_eyeTan[2][2] = {{0, 0}, {0, 0}};
float g_fovTan[2] = {0, 0};  // requested symmetric tanX/tanY for the eye views (0 = keep the game's projection)
// D-281 (an LOD camera hook at 0x140484480) is gone (D-283): its condition never matched - the LOD camera is
// built from the game's own view, which keeps the game's field of view - and its per-call counters on the job
// threads made the game stutter (owner)
float EyeTanYForAim() { return g_fovTan[1]; }
float EyeTanXForAim() { return g_fovTan[0]; }

// Rewrites every projection-derived field of a view copy for a symmetric frustum (tanX, tanY), keeping near/far and the
// reverse-Z terms. Layout (LIVE-ext dump of view A, 2026-09-27): +0x10 view, +0x50 view*proj, +0x90 view*proj*viewport,
// +0xd0 proj (P00=1/tanX, P11=1/tanY), +0x110 proj*viewport, +0x190 inverse proj (tanX, tanY on the diagonal),
// +0x1d0 viewport, +0x250 tanX,tanY,.., +0x260/+0x270 side-plane normals (-k,0,-tanX*k)/(0,-k,-tanY*k) with
// k=1/sqrt(1+tanX^2), +0x280/+0x290 tanX/tanY splats.
void OverrideProjection(uint8_t* v, float tx, float ty) {
    float* P = (float*)(v + 0xd0);
    P[0] = 1.f / tx;
    P[5] = 1.f / ty;
    float* Pi = (float*)(v + 0x190);
    Pi[0] = tx;
    Pi[5] = ty;
    Mat4 vp = Load(v + 0x1d0);
    Store(v + 0x110, Mul(Load(v + 0xd0), vp));
    Mat4 VP = Mul(Load(v + 0x10), Load(v + 0xd0));
    Store(v + 0x50, VP);
    Store(v + 0x90, Mul(VP, vp));
    float* t = (float*)(v + 0x250);
    t[0] = tx;
    t[1] = ty;
    float k = 1.f / sqrtf(1.f + tx * tx);
    float* nx = (float*)(v + 0x260);
    nx[0] = -k; nx[1] = 0.f; nx[2] = -tx * k;
    float* ny = (float*)(v + 0x270);
    ny[0] = 0.f; ny[1] = -k; ny[2] = -ty * k;
    float* sx = (float*)(v + 0x280);
    float* sy = (float*)(v + 0x290);
    for (int i = 0; i < 4; ++i) { sx[i] = tx; sy[i] = ty; }
}  // rendered tanX, tanY per eye (from the built RenderView projection)
uint8_t g_eyeHist[2][192];
bool g_eyeHistValid[2] = {false, false};
std::atomic<int> g_rvProbe{0};
int g_rvProbeEye = 1;
uint8_t g_rvSnap[2][0x590];

std::atomic<int> g_camLog{0};

void __fastcall hk_RVBuild(uint8_t* rv, int kind, uint8_t* view, uint64_t p4) {
    if (g_camLog > 0 && kind == 0 && rv == At<uint8_t>(kMainRenderViewVa)) {
        const float* c = (const float*)(view + 0x150);
        Log("camlog: eyeOn=%d eye=%d view=%p T(%.4f %.4f %.4f) Z(%.4f %.4f %.4f) tid=%lu", g_eyeOn.load(), g_eyeIndex,
            view, c[12], c[13], c[14], c[8], c[9], c[10], GetCurrentThreadId());
        --g_camLog;
    }
    if (g_eyeOn && kind == 0 && rv == At<uint8_t>(kMainRenderViewVa) && view == *At<uint8_t*>(kViewAPtrVa)) {
        if (g_viewAWrite && g_eyePoseMode && g_viewAOrigValid) memcpy(view, g_viewAOrig, sizeof(g_viewAOrig));
        memcpy(g_viewCopy, view, sizeof(g_viewCopy));
        float savedOff = g_offX, savedYaw = g_yawRad;
        g_offX = g_eyeOffX;
        g_yawRad = g_eyeYaw;
        Mat4 d;
        if (g_eyePoseMode) {  // head-tracked eye: C' = E_eye * Level(C) expressed as one local delta on C
            Mat4 c = Load(g_viewCopy + 0x150);
            Mat4 base = (g_headCamOn && g_fpBaseValid) ? g_fpBase : (g_eyeLevel ? Level(c) : c);
            Mat4 lv = Mul(base, RigidInverse(c));
            Mat4 e = g_eyeDelta[g_eyeIndex];
            // D-161 (owner: "it knows when I go into the wall with the headset but doesn't push me out"): D-160 pulled
            // back only view A's head camera (center); the headset's eye views are built here from their own poses
            // relative to the same base - they get the same wall shift (F1 gameplay; zero otherwise)
            if (g_headCamOn && g_fpBaseValid) fp::WallsEyeShift(e);
            d = Mul(e, lv);
            g_deltaOverride = &d;
        }
        Apply(g_viewCopy + 0x150, g_viewCopy + 0x50, g_viewCopy + 0x10, g_viewCopy + 0x90, g_viewCopy + 0x1d0);
        g_deltaOverride = nullptr;
        if (g_eyePoseMode && g_fovTan[0] > 0.f && g_fovTan[1] > 0.f) OverrideProjection(g_viewCopy, g_fovTan[0], g_fovTan[1]);
        if (g_viewAWrite && g_eyePoseMode) {
            memcpy(view, g_viewCopy, sizeof(g_viewCopy));
            memcpy(g_viewALast, g_viewCopy, sizeof(g_viewALast));
        }
        g_offX = savedOff;
        g_yawRad = savedYaw;
        // Per-eye previous camera (velocity / TAA / DLSS reprojection). dlss-vr fix (owner 2026-10-18: "DLSS shimmers
        // around edges, like showing squares"; STATIC sub_1404d25b0, as the GoWR mod's rvseam.cpp): BEFORE writing this
        // build's matrices the builder derives the previous ones from the OLD contents - previous view*proj +0x100 =
        // old +0x40 (world->view) x old +0x00 (projection), previous cam->world +0x80 = old +0xc0. This seeded +0x80 /
        // +0x240 instead, which the builder overwrites / never reads: every eye's "previous" camera was the OTHER eye's
        // last build. LIVE dlssmv with a still head: eye 0 motion vectors -5.6 px, eye 1 +5.7 px (max 28 px near), 97 %
        // of pixels over 0.5 px (flat: 0) - DLSS / TAA rejected their history every frame. Now +0x00..+0x7f and
        // +0xc0..+0xff get THIS eye's last values before its build. gowvr.ini eye_history_fix 0 = as before.
        int eye = g_eyeIndex;
        static const bool histFixCfg = config::GetFloat("eye_history_fix", 1.f) > 0.5f;
        const bool histFix = histFixCfg && DlssFixesActive();  // D-242: with DLSS on only
        if (g_eyeHistValid[eye]) {
            if (histFix) {
                memcpy(rv + 0x00, g_eyeHist[eye], 128);
                memcpy(rv + 0xc0, g_eyeHist[eye] + 128, 64);
            } else {
                memcpy(rv + 0x80, g_eyeHist[eye], 64);
                memcpy(rv + 0x240, g_eyeHist[eye] + 64, 64);
            }
        }
        o_RVBuild(rv, kind, g_viewCopy, p4);
        DlssNoteProjection(g_eyeIndex, (const float*)rv);  // dlss-vr diagnostic (dlsslog)
        const float* proj = (const float*)rv;  // +0x0 projection: P00 = 1/tanX, P11 = 1/tanY
        if (proj[0] != 0.f && proj[5] != 0.f) { g_eyeTan[eye][0] = 1.f / proj[0]; g_eyeTan[eye][1] = 1.f / proj[5]; }
        if (histFix) {
            memcpy(g_eyeHist[eye], rv + 0x00, 128);
            memcpy(g_eyeHist[eye] + 128, rv + 0xc0, 64);
        } else {
            memcpy(g_eyeHist[eye], rv + 0x80, 64);
            memcpy(g_eyeHist[eye] + 64, rv + 0x240, 64);
        }
        g_eyeHistValid[eye] = true;
        if (g_rvProbe > 0) {  // diagnostic: find RenderView fields that carry the previous build's current matrices
            int pe = g_rvProbeEye ^= 1;
            memcpy(g_rvSnap[pe], rv, 0x590);
            if (pe == 1) {
                char line[1024];
                int len = sprintf_s(line, "rvprobe: eye1 blocks equal to eye0 blocks:");
                for (int a = 0; a + 64 <= 0x590; a += 16)
                    for (int b = 0; b + 64 <= 0x590; b += 16)
                        if (memcmp(g_rvSnap[1] + a, g_rvSnap[0] + b, 64) == 0 &&
                            memcmp(g_rvSnap[1] + a, g_rvSnap[1] + b, 64) != 0 && len < 980)
                            len += sprintf_s(line + len, sizeof(line) - len, " eye1+%x=eye0+%x", a, b);
                Log("%s", line);
                --g_rvProbe;
            }
        }
        return;
    }
    if (g_seam != kRenderView || kind != 0 || rv != At<uint8_t>(kMainRenderViewVa) ||
        view != *At<uint8_t*>(kViewAPtrVa)) {
        o_RVBuild(rv, kind, view, p4);
        if (kind == 0 && rv == At<uint8_t>(kMainRenderViewVa)) DlssNoteProjection(-1, (const float*)rv);  // dlss-vr
        return;
    }
    memcpy(g_viewCopy, view, sizeof(g_viewCopy));
    if (g_applied == 0) Log("mutate[renderview]: first apply rv=%p view=%p yaw=%.3f rad offx=%.4f", rv, view, g_yawRad, g_offX);
    Apply(g_viewCopy + 0x150, g_viewCopy + 0x50, g_viewCopy + 0x10, g_viewCopy + 0x90, g_viewCopy + 0x1d0);
    o_RVBuild(rv, kind, g_viewCopy, p4);
    ++g_applied;
    if (--g_framesLeft <= 0) {
        g_seam = kNone;
        Log("mutate[renderview]: window over after %llu frames", (unsigned long long)g_applied);
    }
}

// D-159: the sound listener = the head in F1 / F3 (owner: "the 8D audio doesn't work as I wanted - I want it based on
// where I look: standing still, a voice is always in my left ear even when I look at it"). D-157 put the head into view
// B, but the listener never reads view B. STATIC (decompile + GoW.exe disassembly): sub_1405f4c00, once per frame, takes
// the listener object DAT_1422c31a8 (+0x00 an offset matrix, +0x40 the result, +0x80 the camera object - the same one
// views A / B are fed from), puts offset x camera world at +0x40 and calls Wwise SetListenerPosition sub_140bc1820
// (AkListenerPosition*, listener index) for listeners 0 and 1 with front = normalize(+0x60 row) with z negated, top =
// (0, 1, 0), position = (-x, y, z) (Wwise space = the game's mirrored in x). In F1 / F3 that camera is the game's
// third-person camera, which does not turn with the headset - sounds kept their side whatever way the player looked.
// The hook hands Wwise the head camera instead (eye midpoint: view A's camera-to-world after the head write, the same
// convention - it looks down -Z, row 2 = back), built by the game's own formula. Checked in the binary: the function
// reads only rcx (the struct) and edx (the index), nothing from the caller's stack, so a C hook is exact. The game's
// own distance checks (listener +0x70) are left alone. gowvr.ini audio_head_f1 / audio_head_f3 0 = the game's listener.
constexpr HookSite kSetListenerPos{"SetListenerPosition", 0x140bc1820, 6,
    {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x70, 0x8b, 0xfa, 0x0f, 0x29, 0x74, 0x24}};
using PFN_SetListenerPos = int(__fastcall*)(const float* pos, uint32_t index);
PFN_SetListenerPos o_setListenerPos = nullptr;
int g_audioHeadF1 = -1, g_audioHeadF3 = -1;
// the head as an AkListenerPosition (front, top, position in Wwise space), by the game's own formula
bool HeadListenerPose(float p[9]) {
    Mat4 hw;
    float tx, ty;
    if (!HeadCameraForUi(&hw, &tx, &ty)) return false;
    // the back row's horizontal part gives the facing; looking almost straight down / up it vanishes - then the up
    // row's horizontal part does (looking down the up row points forward, looking up it points back)
    float bx = hw.m[2][0], bz = hw.m[2][2];
    if (bx * bx + bz * bz < 0.04f) {
        const float s = hw.m[2][1] > 0.f ? -1.f : 1.f;
        bx = s * hw.m[1][0];
        bz = s * hw.m[1][2];
    }
    const float l = sqrtf(bx * bx + bz * bz);
    const float* t = hw.m[3];
    if (!(l > 1e-3f) || !std::isfinite(l) || !std::isfinite(t[0]) || !std::isfinite(t[1]) || !std::isfinite(t[2])) return false;
    const float q[9] = {bx / l, 0.f, -bz / l, 0.f, 1.f, 0.f, -t[0], t[1], t[2]};
    memcpy(p, q, sizeof(q));
    return true;
}
int __fastcall hk_SetListenerPos(const float* pos, uint32_t index) {
    const int fpm = fp::FpMode();
    if (pos && ((fpm == 1 && g_audioHeadF1 > 0) || (fpm == 2 && g_audioHeadF3 > 0))) {
        float p[9];
        if (HeadListenerPose(p)) {
            static uint64_t n = 0;
            if (index == 0 && (++n == 1 || n % 5400 == 0)) {
                Log("audio: listener = head (F%d, %llu frames) - head front %.2f %.2f pos %.2f %.2f %.2f | game's camera front "
                    "%.2f %.2f pos %.2f %.2f %.2f",
                    fpm == 1 ? 1 : 3, (unsigned long long)n, p[0], p[2], p[6], p[7], p[8], pos[0], pos[2], pos[6], pos[7], pos[8]);
            }
            return o_setListenerPos(p, index);
        }
    }
    return o_setListenerPos(pos, index);
}

// D-162 (owner: "8D audio - Kratos' grunts and attacks should not be 8D in F1"): with the listener on the head (D-159)
// Kratos' own sounds came from his emitters - his head / mouth joint, his weapons - a few cm to a metre around the
// headset, so they panned as the player turned the head. STATIC (decompile + disassembly): the game's per-emitter update
// sub_1405efac0(emitter) (one argument: only rcx is read, nothing from the caller's stack) takes the emitter's world (its
// own link, or the joint emitter+0x2a2 of its owner emitter+0x28 - the object at +0x238 is the skeleton) and queues Wwise
// SetPosition messages (type 0xd, 0x30 B: game object id emitter+0x228, AkSoundPosition front / top / position); the
// message processor (sub_140c14fd0 case 0xd) applies them in order. Wwise's own SetPosition is sub_140bc1db0(id,
// AkSoundPosition*) (reads rcx / rdx only). After the game's update, an emitter owned by Kratos (or his axe / shield /
// Blades while not thrown) gets one more SetPosition - 0.25 m straight in front of the head listener, facing as the head -
// so it is heard centred, in both ears. F1 only; gowvr.ini audio_self_centre 0 = off.
constexpr HookSite kEmitterUpdate{"SoundEmitterUpdate", 0x1405efac0, 5,
    {0x4c, 0x8b, 0xdc, 0x55, 0x53, 0x49, 0x8d, 0xab, 0x38, 0xfc, 0xff, 0xff, 0x48, 0x81, 0xec, 0xb8}};
using PFN_EmitterUpdate = void(__fastcall*)(uint8_t* e);
PFN_EmitterUpdate o_emitterUpdate = nullptr;
using PFN_SoundSetPosition = int(__fastcall*)(uint64_t gameObj, const float* pos);
constexpr uint64_t kSoundSetPositionVa = 0x140bc1db0;
int g_selfCentre = -1;
void __fastcall hk_EmitterUpdate(uint8_t* e) {
    o_emitterUpdate(e);
    if (!e || g_selfCentre <= 0 || g_audioHeadF1 <= 0 || fp::FpMode() != 1) return;
    // the game's own guard (sub_1405efac0 returns at once without it) and Wwise's message queue (DAT_14242e268)
    if (!*At<uint8_t>(0x1422e36ea) || !*At<void*>(0x14242e268)) return;
    uint8_t* owner = *(uint8_t**)(e + 0x28);
    if (!owner || !fp::IsKratosSoundOwner(owner)) return;
    const uint64_t id = *(const uint64_t*)(e + 0x228);
    if (id == 0 || id == ~0ull) return;
    float p[9];
    if (!HeadListenerPose(p)) return;
    static const float ahead = config::GetFloat("audio_self_ahead", 0.25f);
    p[6] += p[0] * ahead;  // Wwise space: front and position alike
    p[7] += p[1] * ahead;
    p[8] += p[2] * ahead;
    ((PFN_SoundSetPosition)At<uint8_t>(kSoundSetPositionVa))(id, p);
    static std::atomic<uint64_t> n{0};
    const uint64_t k = ++n;
    if (k == 1 || k % 20000 == 0)
        Log("audio: Kratos' own sound centred in front of the head (game object %llx, %llu updates)", (unsigned long long)id,
            (unsigned long long)k);
}

}  // namespace

bool InstallMutationHooks() {
    static bool done = false;
    if (done) return true;
    g_base = (uint8_t*)GetModuleHandleW(nullptr);
    bool a = DetourInstall(kBuildRenderViewTable, (void*)&hk_Build, (void**)&o_Build);
    bool b = DetourInstall(kViewUpdate, (void*)&hk_ViewUpdate, (void**)&o_ViewUpdate);
    bool c = DetourInstall(kRenderViewBuild, (void*)&hk_RVBuild, (void**)&o_RVBuild);
    done = a && b && c;
    static bool compassTried = false;  // D-338 (once; not needed for the view: a failure leaves the game camera's compass)
    if (!compassTried) {
        compassTried = true;
        const bool lay = DetourInstall(kCompassLayout, (void*)&hk_CompassLayout, (void**)&o_CompassLayout);
        bool rd = false;
        if (lay && GameVa(kOutputCameraPtr)) {
            uint8_t stub[kCompassStubLen];
            const int n = CompassStubBytes((uint64_t)(uintptr_t)&g_compassCamBase, (uint64_t)GameVa(kOutputCameraPtr), stub);
            rd = DetourStub(kCompassCamRead, stub, n);
        }
        Log("compass: the HUD compass' layout %s, its camera read %s (in VR it reads where the head looks; compass_head 0 = the "
            "game camera's, D-338)", lay ? "taken over" : "NOT taken over", rd ? "taken over" : "NOT taken over");
    }
    if (g_audioHeadF1 < 0) {  // D-159 (not needed for the view: a failure only leaves the game's listener)
        g_audioHeadF1 = config::GetFloat("audio_head_f1", 1.f) > 0.5f ? 1 : 0;
        g_audioHeadF3 = config::GetFloat("audio_head_f3", 1.f) > 0.5f ? 1 : 0;
        if (g_audioHeadF1 || g_audioHeadF3)
            Log("audio: listener hook %s (the head is the listener in%s%s)",
                DetourInstall(kSetListenerPos, (void*)&hk_SetListenerPos, (void**)&o_setListenerPos) ? "installed" : "FAILED",
                g_audioHeadF1 ? " F1" : "", g_audioHeadF3 ? " F3" : "");
        g_selfCentre = config::GetFloat("audio_self_centre", 1.f) > 0.5f ? 1 : 0;  // D-162
        if (g_selfCentre && g_audioHeadF1)
            Log("audio: Kratos' own sounds centred in F1 - emitter hook %s",
                DetourInstall(kEmitterUpdate, (void*)&hk_EmitterUpdate, (void**)&o_emitterUpdate) ? "installed" : "FAILED");
    }
    return done;
}

void MutateArm(const char* seam, const char* kind, float amount, int frames) {
    g_seam = kNone;
    g_yawRad = !strcmp(kind, "yaw") ? amount * 3.14159265f / 180.f : 0.f;
    g_offX = !strcmp(kind, "offx") ? amount : 0.f;
    g_applied = 0;
    g_framesLeft = frames;
    g_seam = !strcmp(seam, "table") ? kTable : !strcmp(seam, "view") ? kView : !strcmp(seam, "rv") ? kRenderView : kNone;
    Log("mutate: armed seam=%s kind=%s amount=%.4f frames=%d", seam, kind, amount, frames);
}

void MutateOff() {
    g_seam = kNone;
    Log("mutate: off");
}

void Freeze(bool on) {
    if (on) g_haveFrozen = false;
    g_freeze = on;
    Log("mutate: freeze %s", on ? "on" : "off");
}

const uint8_t* FrozenCamWorld() { return g_haveFrozen ? g_frozen + (0x150 - 0x10) : nullptr; }

void RvProbe(int n) {
    g_rvProbeEye = 1;
    g_rvProbe = n;
}

void SetEyeIndex(int eye) { g_eyeIndex = eye & 1; }

void ResetEyeHistory() { g_eyeHistValid[0] = g_eyeHistValid[1] = false; }
void SetEyePoses(bool on, const Mat4* eye0, const Mat4* eye1, bool level) {
    static bool logged = false;
    if (on) {
        g_eyeDelta[0] = *eye0;
        g_eyeDelta[1] = *eye1;
        g_eyeLevel = level;
        if (!logged && *At<uint8_t*>(kViewAPtrVa)) {
            const float* c = (const float*)(*At<uint8_t*>(kViewAPtrVa) + 0x150);
            Log("headcam: view A camera rows X(%.3f %.3f %.3f) Y(%.3f %.3f %.3f) Z(%.3f %.3f %.3f) T(%.2f %.2f %.2f)",
                c[0], c[1], c[2], c[4], c[5], c[6], c[8], c[9], c[10], c[12], c[13], c[14]);
            logged = true;
        }
    }
    g_eyePoseMode = on;
    g_eyeOn = on;
}

void CamLog(int n) { g_camLog = n; }

namespace {
// D-316 (diagnostic only, no behaviour change): a Quest 3 / Virtual Desktop player with smooth turning reports Kratos'
// body sometimes not following the headset's turn (glitching) and interaction icons missing because his body does not
// face the interaction. Logged, game thread, every gameplay-F1 view update:
//  - "facing:" every 2 s (the first 400 lines, then every 10 s): head / view / game camera / game facing / drawn body
//    yaws and their differences, the follow state, sticks, turning mode, frame time;
//  - "facing: body lags": the drawn body > 30 deg from the view for > 0.4 s while it should follow (start + end);
//  - "facing: follow flickers": the body-follow switched on / off >= 6 times in 2 s (and why);
//  - "facing: standing, game facing": standing still with the game's Kratos > 50 deg from the view for > 1.5 s (the
//    game's own facing / camera decide interaction prompts; the mod turns only the drawn body);
//  - "facing: frame hitch" (> 100 ms) and head-pose loss (HeadcamCenter failing in F1).
void FacingDiag(float hmdYaw, float ry, float viewYaw, float camYaw, bool gameplayFp, bool active, bool aiming,
                const vr::InputSnapshot& in) {
    static double lastT = 0.0;
    const double now = Seconds();
    const float dt = lastT > 0.0 ? (float)(now - lastT) : 0.f;
    lastT = now;
    if (!gameplayFp) return;
    const float D = 57.2958f;
    float gp[3], gameYaw = 0.f, rp[3], drawnYaw = 0.f;
    const bool haveGame = fp::GameRoot(gp, &gameYaw), haveDrawn = fp::RenderRoot(rp, &drawnYaw);
    const float bodyOff = haveDrawn ? WrapPi(drawnYaw - viewYaw) * D : 0.f;
    const float gameOff = haveGame ? WrapPi(gameYaw - viewYaw) * D : 0.f;
    const float camOff = WrapPi(camYaw - viewYaw) * D;
    const bool locked = fp::ContextBodyLocked();
    const bool walking = fp::HeroMoving();
    char prim[96] = "";
    fp::HeroPrimaryAnim(prim, sizeof(prim));
    const char* act = fp::ActiveMoveAnim();
    if (!act) act = "";
    const vr::HandState& L = in.hand[0];
    const vr::HandState& R = in.hand[1];
    auto state = [&](char* b, size_t n) {
        sprintf_s(b, n,
                  "head %.0f, view %.0f (stick yaw %.0f), game camera %.0f (%+.0f), game facing %s%.0f (%+.0f), drawn body %s%.0f "
                  "(%+.0f) | follow %d, body-locked %d, walking %d, aiming %d, boat %d, cinematic %d | turning %s speed %.2f, "
                  "right stick %.2f %.2f (held %d), left stick %.2f %.2f, focused %d, steering pause %d, snap catch-up %.0f | "
                  "anim %s / %s",
                  hmdYaw * D, viewYaw * D, ry * D, camYaw * D, camOff, haveGame ? "" : "(none) ", gameYaw * D, gameOff,
                  haveDrawn ? "" : "(none) ", drawnYaw * D, bodyOff, (int)active, (int)locked, (int)walking, (int)aiming,
                  (int)fp::InBoat(), (int)fp::InCinematic(), input::SnapMode() ? "snap" : "smooth",
                  config::GetFloat("turn_speed", 1.f), R.stick[0], R.stick[1], (int)g_cs.stickHeld, L.stick[0], L.stick[1],
                  (int)in.focused, (int)(now < g_cs.pauseUntil), g_cs.alignLeft * D, prim[0] ? prim : "-", act[0] ? act : "-");
    };
    char b[700];
    // periodic
    {
        static double at = 0.0;
        static int lines = 0;
        if (now - at >= (lines < 400 ? 2.0 : 10.0)) {
            at = now;
            ++lines;
            state(b, sizeof(b));
            Log("facing: %s (D-316)", b);
        }
    }
    // frame hitch
    {
        static int logs = 0;
        if (dt > 0.1f && dt < 5.f && logs++ < 40) Log("facing: frame hitch %.0f ms in gameplay F1 (D-316)", dt * 1000.f);
    }
    // body lags the head while it should follow
    {
        static double since = 0.0;
        static bool lagging = false;
        static float maxOff = 0.f;
        static int logs = 0;
        const bool lag = active && haveDrawn && fabsf(bodyOff) > 30.f;
        if (lag) {
            if (since == 0.0) since = now;
            maxOff = fmaxf(maxOff, fabsf(bodyOff));
            if (!lagging && now - since > 0.4) {
                lagging = true;
                if (logs++ < 60) { state(b, sizeof(b)); Log("facing: body lags the head %.0f deg for 0.4 s: %s (D-316)", bodyOff, b); }
            }
        } else {
            if (lagging && logs < 120) {
                ++logs;
                Log("facing: body caught up after %.1f s (worst %.0f deg; now follow %d, drawn %+.0f) (D-316)", now - since, maxOff,
                    (int)active, bodyOff);
            }
            since = 0.0;
            lagging = false;
            maxOff = 0.f;
        }
    }
    // follow switching on / off quickly
    {
        static bool prev = false;
        static int flips = 0, logs = 0;
        static double winT = 0.0;
        if (active != prev) {
            prev = active;
            if (now - winT > 2.0) { winT = now; flips = 0; }
            if (++flips == 6 && logs++ < 30) {
                state(b, sizeof(b));
                Log("facing: body follow flickers on / off (6 times in %.1f s) - body-locked context changing? %s (D-316)", now - winT, b);
            }
        }
    }
    // standing still, the game's Kratos facing away from the view (interaction prompts)
    {
        static double since = 0.0;
        static bool logged = false;
        static int logs = 0;
        const bool away = haveGame && !walking && !locked && fabsf(gameOff) > 50.f;
        if (away) {
            if (since == 0.0) since = now;
            if (!logged && now - since > 1.5) {
                logged = true;
                if (logs++ < 40) {
                    state(b, sizeof(b));
                    Log("facing: standing, game facing %+.0f deg / game camera %+.0f deg from the view for 1.5 s - the game's "
                        "prompts use its own facing / camera: %s (D-316)", gameOff, camOff, b);
                }
            }
        } else {
            since = 0.0;
            logged = false;
        }
    }
}

void HeadCameraIntoViewA(uint8_t* view) {
    if (!HeadcamPrepare()) return;
    Mat4 center;
    float tx, ty;
    bool level;
    {
        // D-316: the head pose not available in gameplay F1 (the view / body freeze meanwhile)
        static bool lost = false;
        static double lostAt = 0.0;
        static int logs = 0;
        const bool ok = HeadcamCenter(&center, &tx, &ty, &level);
        if (!ok && !lost && fp::FpMode() == 1) {
            lost = true;
            lostAt = Seconds();
        } else if (ok && lost) {
            lost = false;
            if (logs++ < 40) Log("facing: head pose unavailable for %.2f s in F1 (HeadcamCenter) (D-316)", Seconds() - lostAt);
        }
        if (!ok) return;
    }
    static int logged = 0;
    if (g_camLog > 0 || logged < 4) {
        const float* o = (const float*)(view + 0x150);
        Log("headcam: viewA update #%d T(%.3f %.3f %.3f) Z(%.3f %.3f %.3f) sameAsLastWritten=%d", logged, o[12], o[13],
            o[14], o[8], o[9], o[10], memcmp(view, g_viewALast, sizeof(g_viewALast)) == 0);
        ++logged;
    }
    memcpy(g_viewAOrig, view, sizeof(g_viewAOrig));
    g_viewAOrigValid = true;
    Mat4 c = Load(view + 0x150);
    // first person (F1/F3): Kratos' eyes as the base; otherwise the game camera (levelled)
    // gameplay first person: the view yaw is detached from the game camera (see CamSync)
    {
        const bool syncActive = fp::FpMode() == 1 && !fp::InBoat() && !fp::InCinematic();
        const float camYaw = atan2f(c.m[2][0], c.m[2][2]);
        const float hmdYaw = atan2f(center.m[2][0], center.m[2][2]);
        // pitch, looking up positive: the camera looks down -Z, so its "back" row points down when it looks up
        const float camPitch = asinf(fmaxf(-1.f, fminf(1.f, -c.m[2][1])));
        const float hmdPitch = asinf(fmaxf(-1.f, fminf(1.f, -center.m[2][1])));
        const vr::InputSnapshot in = vr::XrInput();
        // D-245 (owner: "when using mouse or gamepad I can't do head-based aiming"): aiming was the VR left trigger only -
        // a pad's L2 or the keyboard's aim key (Left Ctrl) never turned the head aiming on. Any device now
        const bool aiming = (in.focused && in.hand[0].active && in.hand[0].trigger > 0.3f) || input::PlayerAimInput();
        const float ry = CamSyncYaw(camYaw, camPitch, hmdYaw, hmdPitch, syncActive, aiming);
        if (syncActive) {
            Mat4 cr = c;  // only the yaw of the "back" row is read in gameplay first person
            cr.m[2][0] = sinf(ry); cr.m[2][2] = cosf(ry);
            g_fpBaseValid = fp::FirstPersonBase(cr, &g_fpBase);
        } else {
            g_fpBaseValid = fp::FirstPersonBase(c, &g_fpBase);
        }
        const bool gameplayFp = syncActive && g_fpBaseValid && fp::FpMode() == 1;
        const float viewYaw = WrapPi(ry + hmdYaw);
        if (gameplayFp) {
            // D-037: the view sits fp_forward in front of the eyes along where the HEAD faces (the body follows the head),
            // not along the stick-only view yaw: with the head turned 90 deg the camera and the hand targets were 0.2 m
            // off to the side of Kratos' eyes (harness: the shoulder under the view, the arms reaching unevenly)
            const float f = fp::ViewForward();
            const float bx = sinf(viewYaw), bz = cosf(viewYaw);
            g_fpBase.m[3][0] += f * (g_fpBase.m[2][0] - bx);
            g_fpBase.m[3][2] += f * (g_fpBase.m[2][2] - bz);
        }
        // walking goes where the player looks and the body turns with the head, continuously. No spine
        // lean: leaning only moves the view (owner: "when you lean you actually lean with your body").
        input::SetLocomotionYaw(gameplayFp ? WrapPi(viewYaw - camYaw) : 0.f);
        fp::SetGameCamYaw(camYaw);  // D-064: the game-camera frame of the stick (movement during held attacks)
        // D-097: riding, climbing, chains, dragging, doors / chests, Atreus behind the shield ...: the body keeps the
        // game's facing instead of turning with the head (owner: "the body shouldn't move")
        fp::BodyFollowYaw(viewYaw, gameplayFp && !fp::ContextBodyLocked(), aiming);
        FacingDiag(hmdYaw, ry, viewYaw, camYaw, gameplayFp, gameplayFp && !fp::ContextBodyLocked(), aiming, in);  // D-316
        static const bool viewB = config::GetFloat("aim_viewb", 1.f) > 0.5f;
        // gameplay first person, and third person with VR on (owner: "fix the headtracking throwing axe mechanic in 3rd
        // person"); never in cutscenes or the boat
        const bool thirdPerson = fp::FpMode() == 0 && !fp::InCinematic() && !fp::InBoat();
        // D-106 (owner: "the Atreus bow aiming: the cursor icon is head tracked but it doesn't shoot where I look"):
        // the hunt section with Atreus' bow runs with IsInCinematicMode set the whole time (LIVE log: cinematic=1 from
        // the section's start, no "headset aiming on" while the owner aimed), so aiming there got the game camera.
        // Aiming in a cinematic section (any view mode; not the boat) also takes the head. In a real cutscene the aim
        // trigger does nothing in the game; view B is the head only while it is held.
        const bool cineAim = fp::InCinematic() && !fp::InBoat();
        const bool aimHead = viewB && aiming && (gameplayFp || thirdPerson || cineAim);
        if (aimHead != g_aimHead.load())
            Log("aim: headset aiming %s%s", aimHead ? "on (view B = head)" : "off",
                aimHead && cineAim ? " - cinematic section" : "");
        g_aimHead = aimHead;
    }
    HeadcamLockPosition(false);  // (pinning the view to the head was the wrong model: the body follows the head)
    Mat4 base = g_fpBaseValid ? g_fpBase : (level ? Level(c) : c);
    // [ROOMSCALE 2026-12-09] Detroit VR's body under the head (fp/body.cpp BodyHeadAsk; ported from the GoW Ragnarok VR mod):
    // the headset's offset from its re-centered place at a neck point (a head turn is no lean) - its horizontal part moves the
    // drawn body, going lower crouches it. Gameplay F1 with the body turning with the head; never in the boat, a cutscene, a
    // body-locked interaction or climbing / rowing by hand. Before the walls' push (WallsHead below). Reverse:
    // docs/reverse_bodyfollow_20261209/README.md
    fp::BodyHeadAsk(center, base, g_fpBaseValid && fp::FpMode() == 1 && !fp::InBoat() && !fp::InCinematic() &&
                                      !fp::ContextBodyLocked() && !fp::ManualClimbActive() && !fp::ManualRowActive());
    // D-160: gameplay F1 - the head (and below the hands) stop at walls between Kratos' eye point and them
    const bool wallsOn = g_fpBaseValid && fp::FpMode() == 1 && !fp::InBoat() && !fp::InCinematic();
    if (wallsOn) fp::WallsHead(center, base);
    else fp::WallsIdle();
    Mat4 lv = Mul(base, RigidInverse(c));
    Mat4 d = Mul(center, lv);
    g_deltaOverride = &d;
    Apply(view + 0x150, view + 0x50, view + 0x10, view + 0x90, view + 0x1d0);
    g_deltaOverride = nullptr;
    g_headWorld = Load(view + 0x150);  // head camera (eye midpoint) for view B while aiming
    if (tx > 0.f && ty > 0.f) OverrideProjection(view, tx, ty);
    memcpy(g_viewALast, view, sizeof(g_viewALast));
    {   // D-147
        const float* P = (const float*)(view + 0xd0);
        if (P[0] > 0.f && P[5] > 0.f) {
            AcquireSRWLockExclusive(&g_uiCamLock);
            g_uiCam = g_headWorld;
            g_uiCamTan[0] = 1.f / P[0];
            g_uiCamTan[1] = 1.f / P[5];
            g_uiCamAt = GetTickCount64();
            ReleaseSRWLockExclusive(&g_uiCamLock);
        }
    }
    // motion-controlled arms: gameplay first person only (cutscenes stay authored)
    Mat4 hands[2];
    bool valid[2] = {false, false};
    // boat: both hands authored - D-308: except rowing by hand (the arms on the controllers, the paddle between them)
    const bool armsOn = g_fpBaseValid && fp::FpMode() == 1 && (!fp::InBoat() || fp::ManualRowActive());
    if (armsOn) HeadcamHandsWorld(g_fpBase, hands, valid, fp::MotionControls() && fp::AxeInHand());  // D-295
    // D-307 / D-308: climbing / rowing by hand (pinned hands held on the climbing surface, pulls -> the stick, strokes ->
    // the boat's stick); every gameplay-F1 frame, hands valid only with the arms on
    bool wallsSkip[2] = {false, false};
    if (g_fpBaseValid && fp::FpMode() == 1) {
        const bool hv[2] = {armsOn && valid[0], armsOn && valid[1]};
        fp::ManualHands(hands, hv, wallsSkip, g_fpBase, Mul(center, g_fpBase));  // (the view = centre x base)
    } else {
        fp::ManualIdle();
    }
    if (armsOn && wallsOn) {
        bool wv[2] = {valid[0] && !wallsSkip[0], valid[1] && !wallsSkip[1]};
        fp::WallsHands(hands, wv, g_fpBase);  // D-160 (not the hands holding on to a climb)
    }
    fp::ArmsUpdate(armsOn, hands, valid);
}
}  // namespace

void ArmsDiag(bool on) { g_armsDiag = on; Log("arms: diagnostic third-person drive %s", on ? "on" : "off"); }

void CamSync(bool on) { CamSyncEnable(on); }

void AimAdjustPitch(float deltaDeg) {
    if (g_aimPitchDeg < -999.f) g_aimPitchDeg = config::GetFloat("aim_pitch_deg", 3.f);
    g_aimPitchDeg += deltaDeg;
    config::SetFloat("aim_pitch_deg", g_aimPitchDeg);
    Log("aim: pitch bias %.1f deg", g_aimPitchDeg);
}

// D-083 diagnostic "loadwatch on|off" (owner: "loadings are not in the 2D screen"): per presented frame, candidate
// loading-screen signals, logged when they change - the 8 timers sub_1406f3bf0 tests (0x1422ae730..74c), the pause
// menu byte, the byte PassVideo tests with it (0x1422e9cf9), and whether view A updated / the hero posed / kicks ran
std::atomic<bool> g_loadWatch{false};
void LoadWatch(bool on) { g_loadWatch = on; Log("loadwatch %s", on ? "on" : "off"); }
void LoadWatchTick() {
    if (!g_loadWatch.load() || !g_base) return;
    static uint64_t frame = 0, lastVa = 0, lastHp = 0, lastK = 0;
    static char last[160] = "";
    static int logs = 0;
    ++frame;
    const float* t = At<float>(0x1422ae730);
    char tm[80];
    sprintf_s(tm, "%.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f", t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
    int on = 0;
    for (int i = 0; i < 8; ++i) on |= (t[i] > 0.f) << i;
    const uint64_t va = g_viewAUpdates.load(), hp = fp::HeroWorldPassCount(), k = R1Kicks();
    char s[160];
    sprintf_s(s, "timers %02x pause %d b9cf9 %d viewA %d hero %d kicks %d", on, (int)*At<uint8_t>(0x1422e795b),
              (int)*At<uint8_t>(0x1422e9cf9), va != lastVa, hp != lastHp, (int)(k - lastK));
    lastVa = va; lastHp = hp; lastK = k;
    if (strcmp(s, last) && logs < 600) {
        ++logs;
        Log("loadwatch: frame %llu %s (timer values %s)", (unsigned long long)frame, s, tm);
        strcpy_s(last, s);
    }
}

bool Screen2DFrame() { return g_screen2D.load(); }
void Screen2DMode(int mode) { g_screen2DMode = mode; Log("ui: 2D screen mode %d (0 off, 1 pause menu, 2 always)", mode); }
void UiScale(float s) { g_uiScale = s; config::SetFloat("ui_scale", s); Log("ui: scale %.2f (from the next view update)", s); }
void UiScaleFp(float s) { g_uiScaleFp = s; config::SetFloat("ui_scale_fp", s); Log("ui: first-person scale %.2f", s); }
// D-104: the sharp HUD's paste scale (render thread) - ui_scale; in the first-person modes ui_scale_fp (D-102). While
// aiming only the reticle region grows (sharpui.cpp, ui_reticle_scale), so D-103's whole-UI aim scale is not used here.
// D-107: the reticle while head-aiming (and 400 ms after: the game fades it out) - render thread
bool AimReticleDisplay(float* srcU, float* srcV, float* srcR, float* dstU, float* dstV) {
    const ULONGLONG t = g_aimRetTick.load();
    if (!t || GetTickCount64() - t > 400) return false;
    const AimRet r = g_aimRet;
    *srcU = r.srcU; *srcV = r.srcV; *srcR = r.srcR; *dstU = r.dstU; *dstV = r.dstV;
    return true;
}

bool HeadCameraForUi(Mat4* camToWorld, float* tanX, float* tanY) {
    AcquireSRWLockShared(&g_uiCamLock);
    const bool ok = g_uiCamAt && GetTickCount64() - g_uiCamAt < 250 && g_uiCamTan[0] > 0.f;
    if (ok) { *camToWorld = g_uiCam; *tanX = g_uiCamTan[0]; *tanY = g_uiCamTan[1]; }
    ReleaseSRWLockShared(&g_uiCamLock);
    return ok;
}

bool PauseMenuOpen() { return g_lastPause; }
int LoadsFinished() { return g_loadsDone.load(); }

void UiDiagText(char* out, size_t n) {
    sprintf_s(out, n,
              "UI view updates %llu: scaled %llu, by the sharp HUD %llu, skipped (head camera off / 2D screen) %llu, "
              "skipped (not orthographic) %llu | 2D screen %s (mode %d; pause menu %d, video %d, loading %d, faded %d "
              "alpha %.2f; head camera %d)",
              (unsigned long long)g_uiUpdates, (unsigned long long)g_uiScaled, (unsigned long long)g_uiSharp,
              (unsigned long long)g_uiSkipCam, (unsigned long long)g_uiSkipPersp, g_screen2D.load() ? "ON" : "off",
              g_screen2DMode, g_lastPause ? 1 : 0, g_lastVideo ? 1 : 0, g_lastLoading ? 1 : 0, g_lastFaded ? 1 : 0,
              g_lastFadeA, g_headCamOn ? 1 : 0);
}

// The game lays its 2D UI out in square pixels of its frame, but each eye frame holds the eye frustum (tanX x tanY),
// so in the headset the UI is stretched vertically by (tanY / tanX) * (width / height) - LIVE logs: PSVR2 at 3840x2130
// 1.26, Quest 3 at 2560x1600 1.66 (a tester: "the apple of Idun pickup stretched the whole screen"); with the square
// picture (frame/rendersize) PSVR2 0.70 (owner: "the HUD is a bit squashed on the y axis"), Quest 3 1.04. The UI's
// vertical scale is divided by it. gowvr.ini ui_aspect_fix=0 turns it off.
float UiVerticalFix(float frameAspect) {
    static const bool on = config::GetFloat("ui_aspect_fix", 1.f) > 0.5f;
    if (!on || frameAspect <= 0.f || g_fovTan[0] <= 0.f || g_fovTan[1] <= 0.f) return 1.f;
    const float stretch = g_fovTan[1] / g_fovTan[0] * frameAspect;
    return fminf(fmaxf(1.f / stretch, 0.3f), 3.f);
}

float UiScaleCurrent() {
    const float s = g_uiScale < 0.f ? config::GetFloat("ui_scale", 0.35f) : g_uiScale;
    const float sFp = g_uiScaleFp < 0.f ? config::GetFloat("ui_scale_fp", 0.42f) : g_uiScaleFp;
    const int fpm = fp::FpMode();
    if (fp::InShop()) return UiFit(s * ShopUiMul());  // D-257, D-335 10 % smaller: the shop's UI keeps its size (D-285: at the same angle on every headset)
    return UiFit(((fpm == 1 || fpm == 2) && sFp > 0.05f ? sFp : s) * UiSizeMul());
}

void SetHeadCamera(bool on) {
    g_headCamOn = on;
    Log("headcam: head camera in view A %s", on ? "on" : "off");
}

void EyeFrameBegin() {
    if (g_headCamOn) return;  // the original was saved at View::Update
    uint8_t* viewA = *At<uint8_t*>(kViewAPtrVa);
    if (!viewA) { g_viewAOrigValid = false; return; }
    // a fresh View::Update since our last write -> new original; otherwise keep the previous one
    if (!g_viewAOrigValid || memcmp(viewA, g_viewALast, sizeof(g_viewALast)) != 0) memcpy(g_viewAOrig, viewA, sizeof(g_viewAOrig));
    g_viewAOrigValid = true;
}

void EyeViewAWrite(bool on) {
    g_viewAWrite = on;
    Log("headcam: view A write-back %s", on ? "on" : "off");
}

void SetEyeFov(float tanX, float tanY) {
    if (tanX != g_fovTan[0] || tanY != g_fovTan[1])
        Log("headcam: eye frustum tanX=%.3f tanY=%.3f (h %.1f deg, v %.1f deg)", tanX, tanY,
            2.f * atanf(tanX) * 57.2958f, 2.f * atanf(tanY) * 57.2958f);
    const bool changed = tanX != g_fovTan[0];
    g_fovTan[0] = tanX;
    g_fovTan[1] = tanY;
    if (changed) Log("headcam: HUD x %.2f (same angle as on a PS VR2, D-285)", UiHeadsetFactor());
}

bool EyeRenderedTan(int eye, float* tanX, float* tanY) {
    *tanX = g_eyeTan[eye & 1][0];
    *tanY = g_eyeTan[eye & 1][1];
    return *tanX > 0.f && *tanY > 0.f;
}

void SetEyeCamera(bool on, float offX, float yawDeg) {
    g_eyePoseMode = false;
    g_eyeOffX = offX;
    g_eyeYaw = yawDeg * 3.14159265f / 180.f;
    g_eyeOn = on;
}

}  // namespace gowvr::stereo
