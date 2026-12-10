#pragma once
// Owner 2026-12-09 ("can you port over to gow 2018 vr mod these things from this mod: ... +compass ui shows where im looking in
// vr (third person or first person)" - the GoW Ragnarok VR mod's stereo/compasshead.h, 1:1). STATIC (GoW.exe decompile,
// reverse_engineering/ghidra_export decomp_06): the HUD compass' layout sub_1408aa670 - run every frame by the compass tick
// sub_1406c0550 (after the compass helper's update sub_1408afd40; the compass object DAT_142c4ad80, which the LuaCompass
// requests Show / Hide / SetHaveCompass act on) and by the HUD update sub_14075a0d0 - copies the output camera's world matrix
// once: `mov rax, [0x1422a93d0]` at 0x1408aa76d, then the rows [rax + 0xaa0 .. + 0xadf] (right / up / back / place; the camera
// looks down -Z) onto its stack, and lays the bar and its markers out by -(row 2's x, z) normalised (Ragnarok's FUN_140b002f0
// does the same maths on its camera + 0xec0). In VR that camera is not where the player looks: in first person it swings behind
// Kratos on its own, in third person the head looks around inside it.
//
// CompassHeadMatrix: the matrix the layout reads instead - the head camera's direction kept level (no pitch, no roll: the
// compass is a horizontal bearing), at the head camera's place. Rows 0 .. 2 orthonormal, row 3 = the head's place (w 1).
// When the head looks (almost) straight up or down its forward has no horizontal part: the top of the head points the way
// the face turns then (looking down: up's horizontal part = forward's; looking up: -up's), so the bearing never jumps.
// Pure (rows as float[16], row-major like the game's), shared with tools/compasstest.
#include <cmath>

namespace gowvr::stereo {

// the compass' own heading (the layout's maths): -(row 2's x, z) normalised; false when it has no length
inline bool CompassHeading(const float m[16], float* fx, float* fz) {
    const float x = -m[8], z = -m[10], n = sqrtf(x * x + z * z);
    if (!(n > 1e-6f)) return false;
    *fx = x / n;
    *fz = z / n;
    return true;
}

// game: the camera's matrix (output camera + 0xaa0); head: the head camera (mutate.cpp HeadCameraForUi - view A's head
// camera at the eye midpoint, the same world and row convention).
// out = the level head matrix at the head's place. False (out = game) when the head has no usable direction.
inline bool CompassHeadMatrix(const float game[16], const float head[16], float out[16]) {
    for (int i = 0; i < 16; ++i) out[i] = game[i];
    // the head's forward = -row 2, its up = row 1 (both normalised: the rows may carry a scale)
    float f[3] = {-head[8], -head[9], -head[10]}, u[3] = {head[4], head[5], head[6]};
    const float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]), ul = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    if (!(fl > 1e-6f) || !(ul > 1e-6f) || !std::isfinite(fl) || !std::isfinite(ul)) return false;
    for (int i = 0; i < 3; ++i) { f[i] /= fl; u[i] /= ul; }
    float hx = f[0], hz = f[2];
    float hn = sqrtf(hx * hx + hz * hz);
    if (hn < 0.05f) {  // (within ~3 deg of straight up / down: the top of the head shows the way the face turns)
        const float s = f[1] < 0.f ? 1.f : -1.f;  // looking down: up's horizontal part points forward; looking up: back
        const float ux = s * u[0], uz = s * u[2], un = sqrtf(ux * ux + uz * uz);
        // blend: the forward's own bearing while it still has one, the head's top's as it vanishes
        const float w = hn / 0.05f;
        if (un > 1e-6f) {
            hx = hx / fmaxf(hn, 1e-6f) * w + ux / un * (1.f - w);
            hz = hz / fmaxf(hn, 1e-6f) * w + uz / un * (1.f - w);
        }
        hn = sqrtf(hx * hx + hz * hz);
    }
    if (!(hn > 1e-6f)) return false;
    hx /= hn;
    hz /= hn;
    // rows: right = up x back, up = +Y, back = -forward (level)
    const float bx = -hx, bz = -hz;
    out[0] = bz;  out[1] = 0.f; out[2] = -bx; out[3] = 0.f;  // (0,1,0) x (bx,0,bz) = (bz, 0, -bx)
    out[4] = 0.f; out[5] = 1.f; out[6] = 0.f;  out[7] = 0.f;
    out[8] = bx;  out[9] = 0.f; out[10] = bz;  out[11] = 0.f;
    out[12] = head[12];
    out[13] = head[13];
    out[14] = head[14];
    out[15] = 1.f;
    return std::isfinite(out[12]) && std::isfinite(out[13]) && std::isfinite(out[14]);
}

// GoW 2018: the layout reads the camera inline (no call to take over, as Ragnarok's), so its one read becomes a stub
// (core/detour DetourStub at 0x1408aa76d, the 7-byte `mov rax, [rip -> 0x1422a93d0]`; the stub jumps back to 0x1408aa774):
//   rax = *slot (the head matrix - 0xaa0, set by the layout's entry hook for that one call), or with none (0) the game's
//   camera pointer, as the replaced instruction loaded it.
// Only rax and the flags change: rax is the replaced instruction's own result, and the flags are dead there (a call at
// 0x1408aa75c precedes it, nothing between sets them, no branch lands in between - tools/compasstest + capstone, D-338).
// Position-independent (absolute addresses). Writes 31 bytes, returns 31.
constexpr int kCompassStubLen = 31;
inline int CompassStubBytes(unsigned long long slotAddr, unsigned long long gameCamPtrAddr, unsigned char* s) {
    int n = 0;
    auto q = [&](unsigned long long v) { for (int i = 0; i < 8; ++i) s[n++] = (unsigned char)(v >> (8 * i)); };
    s[n++] = 0x48; s[n++] = 0xb8; q(slotAddr);        //  0 mov rax, imm64 (&slot)
    s[n++] = 0x48; s[n++] = 0x8b; s[n++] = 0x00;      // 10 mov rax, [rax]
    s[n++] = 0x48; s[n++] = 0x85; s[n++] = 0xc0;      // 13 test rax, rax
    s[n++] = 0x75; s[n++] = 0x0d;                     // 16 jnz 31 (the head's matrix)
    s[n++] = 0x48; s[n++] = 0xb8; q(gameCamPtrAddr);  // 18 mov rax, imm64 (&the game's camera pointer)
    s[n++] = 0x48; s[n++] = 0x8b; s[n++] = 0x00;      // 28 mov rax, [rax]
    return n;                                         // 31: DetourStub's jmp back
}

}  // namespace gowvr::stereo
