#pragma once
// [ROOMSCALE 2026-12-09] Ported from the GoW Ragnarok VR mod (gowrvr src/fp/roomscalerules.h, 1:1) - owner 2026-12-09: "can you
// port over to gow 2018 vr mod these things from this mod: +body follows head and physical crouching". The Ragnarok owner's
// words for the feature: "look at how detroit vr does this: the body follows where your head is and physical crouching ... But
// make it so that if i say reverse 'the body following head and phyiscal crouching' then its gonna be easy to reverse". The pure
// rules of the Detroit VR mod (NEW VR MOD src/injector: fp_walk.cpp - the seat eye's lean at a neck point, applyBodyTurn's shift
// (its 11.4.3); fp_crouch.cpp - crouchRequest / legCrouchLimit / solveCrouchLegs, 1:1). Shared by fp/body.cpp (what the headset
// asks for, the drawn body) and tools/roomscaletest. Row vectors, metres, +Y up, -Z forward (the game's character space).
// To reverse the whole feature: docs/reverse_bodyfollow_20261209/README.md.
#include "../core/vec3.h"
#include <algorithm>
#include <cmath>

namespace gowvr::fp::roomscale {

constexpr float kMaxLean = 0.5f;          // Detroit kMaxHeadLean (GoW3 11.4.3): the headset's horizontal offset followed
constexpr float kEyeAboveNeck = 0.11f;    // Detroit fp_pose: the lean / crouch measured at a neck point 11 cm under ...
constexpr float kEyeAheadOfNeck = 0.08f;  // ... and 8 cm behind the eyes, turned with the head
constexpr float kCrouchDeadBand = 0.03f;  // Detroit fp_crouch: the first 3 cm under the standing eye move the view only
constexpr float kCrouchMaxDrop = 0.80f;
constexpr float kCrouchMinReach = 0.42f;  // the deepest crouch: hip-to-ankle = 0.42 x (thigh + shin)

// The eye seen from the neck point of a head with this orientation (rows X right, Y up, Z back): what turning, nodding or
// tilting the head alone moves the eye by (Detroit neckPointOffset)
inline V3 NeckPointOffset(const Mat4& m) {
    const V3 up = Norm(Row(m, 1), {0, 1, 0}), fwd = Norm(Row(m, 2) * -1.f, {0, 0, -1});
    return up * kEyeAboveNeck + fwd * kEyeAheadOfNeck;
}

// Detroit crouchRequest: the drop the headset asks for - eyeBelow metres under the standing eye, past the dead band
inline float CrouchRequest(float eyeBelow, float deadBand = kCrouchDeadBand, float maxDrop = kCrouchMaxDrop) {
    if (!std::isfinite(eyeBelow) || !std::isfinite(deadBand) || !std::isfinite(maxDrop)) return 0.f;
    return std::clamp(eyeBelow - std::max(deadBand, 0.f), 0.f, std::max(maxDrop, 0.f));
}

struct HeadAsk {
    V3 lean;            // base frame (x right, z back), horizontal, at most kMaxLean
    float up = 0.f;     // the neck point over its re-centered place (under = a crouch)
    float crouch = 0.f; // the drop asked for (0 with crouchOn false)
    bool valid = false;
};
// center: the headset centre relative to the re-center origin (stereo::HeadcamCenter: the base's frame, metres, rows the
// head's axes). Detroit: (C - B) - neck(C) + neck(B), B the base (identity here); the horizontal part clamped
inline HeadAsk HeadAskFrom(const Mat4& center, bool crouchOn) {
    HeadAsk a;
    const V3 rest = NeckPointOffset(Identity()), now = NeckPointOffset(center);
    const V3 o = Pos(center) - now + rest;
    if (!std::isfinite(o.x) || !std::isfinite(o.y) || !std::isfinite(o.z)) return a;
    float lx = o.x, lz = o.z;
    const float l = sqrtf(lx * lx + lz * lz);
    if (l > kMaxLean) { lx *= kMaxLean / l; lz *= kMaxLean / l; }
    a.lean = {lx, 0.f, lz};
    a.up = o.y;
    a.crouch = crouchOn ? CrouchRequest(-o.y) : 0.f;
    a.valid = true;
    return a;
}

// Detroit legCrouchLimit: how far the hip may go straight down with the ankle fixed before hip-to-ankle is minReach x
// (thigh + shin) (never nearer than |thigh - shin|); kCrouchMaxDrop when it does not limit, 0 on bad input
inline float LegCrouchLimit(V3 h, V3 k, V3 a, float minReach = kCrouchMinReach) {
    auto fin = [](V3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    if (!fin(h) || !fin(k) || !fin(a) || !std::isfinite(minReach)) return 0.f;
    const float l1 = Len(k - h), l2 = Len(a - k);
    const float dMin = std::max(minReach * (l1 + l2), fabsf(l1 - l2) + 1e-3f);
    const float dx = h.x - a.x, dz = h.z - a.z;
    const float horizontal2 = dx * dx + dz * dz;
    const float vertical = h.y - a.y;
    if (dMin * dMin <= horizontal2) return kCrouchMaxDrop;
    return std::clamp(vertical - sqrtf(dMin * dMin - horizontal2), 0.f, kCrouchMaxDrop);
}

// Detroit bodyForward: the body's forward on the ground from the hips (left - right across, y up): across x up
inline bool BodyForward(V3 leftHip, V3 rightHip, V3* forward) {
    V3 across = leftHip - rightHip;
    across.y = 0.f;
    const float l = Len(across);
    if (!(l > 0.05f) || !forward) return false;
    *forward = Cross(across * (1.f / l), V3{0.f, 1.f, 0.f});
    return true;
}

// m turned about `pivot` by the shortest rotation taking direction `from` onto `to` (Detroit swungAbout)
inline Mat4 SwungAbout(const Mat4& m, V3 pivot, V3 from, V3 to) {
    const Mat4 R = RotBetween(Norm(from), Norm(to));
    Mat4 t1 = Identity(), t2 = Identity();
    SetPos(t1, pivot * -1.f);
    SetPos(t2, pivot);
    return Mul(Mul(Mul(m, t1), R), t2);
}

// Detroit solveCrouchLegs, one leg: thigh / shin / foot are the leg's joints in the frame the whole body went DOWN by
// `drop` in (here GoWR's character space - the root carries the drop). The foot back up by `drop` (orientation kept), the
// thigh and the shin keep their lengths and bend in the plane of the hip, the ankle and `forward` (the knee goes forward).
// kneeAhead: the knee in front of the hip-ankle line (m, along forward). False: nothing changed
inline bool SolveCrouchLeg(Mat4& thigh, Mat4& shin, Mat4& foot, float drop, V3 forward, float* kneeAhead = nullptr) {
    if (!(drop > 0.f) || !std::isfinite(drop)) return false;
    const V3 up{0.f, drop, 0.f};
    const Mat4 thighBefore = thigh, shinBefore = shin, footBefore = foot;
    const V3 h = Pos(thighBefore), k = Pos(shinBefore), a = Pos(footBefore);
    const V3 target = a + up;  // the ankle back where it was before the drop
    const float l1 = Len(k - h), l2 = Len(a - k);
    if (!(l1 > 0.05f) || !(l2 > 0.05f)) return false;
    const V3 to = target - h;
    const float raw = Len(to);
    if (!(raw > 1e-4f) || !std::isfinite(raw)) return false;
    const V3 u = to * (1.f / raw);
    const float dist = std::clamp(raw, fabsf(l1 - l2) + 1e-4f, l1 + l2 - 1e-4f);
    V3 pole = forward - u * Dot(forward, u);
    if (Len(pole) < 1e-4f) {
        const V3 f0{0.f, 0.f, -1.f};
        pole = f0 - u * Dot(f0, u);
    }
    const V3 w = Norm(pole, V3{0.f, 0.f, -1.f});
    const float cosA = std::clamp((l1 * l1 + dist * dist - l2 * l2) / (2.f * l1 * dist), -1.f, 1.f);
    const V3 knee = h + (u * cosA + w * sqrtf(std::max(0.f, 1.f - cosA * cosA))) * l1;
    // the thigh swung about the hip; the shin rigid with it first, then swung about the knee onto the ankle
    const Mat4 nThigh = SwungAbout(thighBefore, h, k - h, knee - h);
    const Mat4 thighDelta = Mul(AffineInverse(thighBefore), nThigh);
    Mat4 nShin = Mul(shinBefore, thighDelta);
    const V3 ankleAfterThigh = Pos(Mul(footBefore, thighDelta));
    nShin = SwungAbout(nShin, knee, ankleAfterThigh - knee, target - knee);
    Mat4 nFoot = footBefore;
    SetPos(nFoot, Pos(footBefore) + up);
    if (!Finite(nThigh) || !Finite(nShin) || !Finite(nFoot)) return false;
    thigh = nThigh;
    shin = nShin;
    foot = nFoot;
    if (kneeAhead) {
        const V3 line = target - h;
        const float ll = Len(line);
        *kneeAhead = 0.f;
        if (ll > 1e-4f) {
            const V3 lu = line * (1.f / ll);
            const V3 onLine = h + lu * Dot(knee - h, lu);
            *kneeAhead = Dot(knee - onLine, forward);
        }
    }
    return true;
}

}  // namespace gowvr::fp::roomscale
