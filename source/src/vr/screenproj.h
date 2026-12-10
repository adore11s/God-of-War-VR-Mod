// D-341: the flat 2D screen drawn into the eye images (a projection layer) instead of a quad-only frame.
//
// Owner 2026-12-10: "it likes shows old frames in 2D" / "2D lag" - the same mod build lags on SteamVR OpenXR 2.19.6 and does
// not on 2.18.4 (owner logs owner_20261210_release_1415 / _after_1420). The 2D screen (D-083) was the only frame the mod
// sends with nothing but a quad layer (XrCompositionLayerQuad) - public 2.19 reports: quad-only frames low resolution / lag.
// Now each eye image gets the screen as the OpenXR quad layer would show it: a w x h rectangle at the screen pose (centre,
// faces +Z of its pose, X right, Y up, the picture's v going down), black around it, seen from the eye's located pose with
// its frustum. The pixel shader (xr.cpp ps_screen) runs ScreenUv's maths per pixel; this header is the CPU twin that
// tools/screenprojtest checks against an independent pinhole projection.
#pragma once
#include <cmath>

namespace gowvr::vr::screenproj {

struct Pose { float q[4]; float p[3]; };  // orientation (x y z w), position - reference space
struct Tan { float l, r, u, d; };         // tan of the eye's fov angles (left / down negative)

// The shader's constant buffer (8 float4, 128 bytes):
// tan l r u d | eye->world rotation rows 0..2 (.w 0) | eye position | screen centre | screen X / width | screen Y / height
struct Params { float v[32]; };

inline void QuatRows(const float q[4], float m[3][3]) {  // (x y z w) -> rotation, rows; local -> reference space
    const float x = q[0], y = q[1], z = q[2], s = q[3];
    m[0][0] = 1 - 2 * (y * y + z * z); m[0][1] = 2 * (x * y - z * s);     m[0][2] = 2 * (x * z + y * s);
    m[1][0] = 2 * (x * y + z * s);     m[1][1] = 1 - 2 * (x * x + z * z); m[1][2] = 2 * (y * z - x * s);
    m[2][0] = 2 * (x * z - y * s);     m[2][1] = 2 * (y * z + x * s);     m[2][2] = 1 - 2 * (x * x + y * y);
}

inline Params Make(const Pose& eye, const Tan& t, const Pose& screen, float width, float height) {
    Params P{};
    float* v = P.v;
    v[0] = t.l; v[1] = t.r; v[2] = t.u; v[3] = t.d;
    float e[3][3], s[3][3];
    QuatRows(eye.q, e);
    QuatRows(screen.q, s);
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) v[4 + r * 4 + c] = e[r][c];
    v[16] = eye.p[0]; v[17] = eye.p[1]; v[18] = eye.p[2];
    v[20] = screen.p[0]; v[21] = screen.p[1]; v[22] = screen.p[2];
    const float iw = width > 1e-6f ? 1.f / width : 0.f, ih = height > 1e-6f ? 1.f / height : 0.f;
    for (int r = 0; r < 3; ++r) {
        v[24 + r] = s[r][0] * iw;  // the screen's X axis (column 0) per metre of width
        v[28 + r] = s[r][1] * ih;  // its Y axis (column 1) per metre of height
    }
    return P;
}

// Eye image position (u, v in 0..1, v down) -> the screen picture's (su, sv); false = this pixel misses the screen (black).
// Line for line what ps_screen does.
inline bool ScreenUv(const Params& P, float u, float v, float* su, float* sv) {
    const float* k = P.v;
    const float d[3] = {k[0] + (k[1] - k[0]) * u, k[2] + (k[3] - k[2]) * v, -1.f};  // eye space (x right, y up, -z ahead)
    float w[3];
    for (int r = 0; r < 3; ++r) w[r] = k[4 + r * 4] * d[0] + k[5 + r * 4] * d[1] + k[6 + r * 4] * d[2];
    const float* X = k + 24;
    const float* Y = k + 28;
    float n[3] = {X[1] * Y[2] - X[2] * Y[1], X[2] * Y[0] - X[0] * Y[2], X[0] * Y[1] - X[1] * Y[0]};  // the screen's normal
    const float den = n[0] * w[0] + n[1] * w[1] + n[2] * w[2];
    if (std::fabs(den) < 1e-12f) return false;
    const float c[3] = {k[20] - k[16], k[21] - k[17], k[22] - k[18]};
    const float t = (n[0] * c[0] + n[1] * c[1] + n[2] * c[2]) / den;
    if (!(t > 0.f)) return false;  // behind the eye
    const float h[3] = {k[16] + t * w[0] - k[20], k[17] + t * w[1] - k[21], k[18] + t * w[2] - k[22]};
    // (X, Y hold the unit axes divided by the size: the dot product is the offset along the axis as a fraction of the size;
    // the normal's length cancels out of t)
    const float x = X[0] * h[0] + X[1] * h[1] + X[2] * h[2];
    const float y = Y[0] * h[0] + Y[1] * h[1] + Y[2] * h[2];
    *su = 0.5f + x;
    *sv = 0.5f - y;
    return *su >= 0.f && *su <= 1.f && *sv >= 0.f && *sv <= 1.f;
}

}  // namespace gowvr::vr::screenproj
