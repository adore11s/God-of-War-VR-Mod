#pragma once
// Small 3-vector helpers for the first-person body (row-vector matrices of core/mat.h: p' = p * M, basis rows).
#include "mat.h"
#include <cmath>

namespace gowvr {

struct V3 {
    float x = 0, y = 0, z = 0;
};
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float Len(V3 a) { return sqrtf(Dot(a, a)); }
inline V3 Norm(V3 a, V3 fallback = {0, 1, 0}) {
    const float l = Len(a);
    return l > 1e-6f && std::isfinite(l) ? a * (1.f / l) : fallback;
}
inline V3 Row(const Mat4& m, int r) { return {m.m[r][0], m.m[r][1], m.m[r][2]}; }
inline void SetRow(Mat4& m, int r, V3 v) { m.m[r][0] = v.x; m.m[r][1] = v.y; m.m[r][2] = v.z; }
inline V3 Pos(const Mat4& m) { return Row(m, 3); }
inline void SetPos(Mat4& m, V3 p) { SetRow(m, 3, p); }
// point / direction through a row-vector matrix
inline V3 XformPoint(V3 p, const Mat4& m) {
    return {p.x * m.m[0][0] + p.y * m.m[1][0] + p.z * m.m[2][0] + m.m[3][0],
            p.x * m.m[0][1] + p.y * m.m[1][1] + p.z * m.m[2][1] + m.m[3][1],
            p.x * m.m[0][2] + p.y * m.m[1][2] + p.z * m.m[2][2] + m.m[3][2]};
}
inline V3 XformDir(V3 p, const Mat4& m) {
    return {p.x * m.m[0][0] + p.y * m.m[1][0] + p.z * m.m[2][0], p.x * m.m[0][1] + p.y * m.m[1][1] + p.z * m.m[2][1],
            p.x * m.m[0][2] + p.y * m.m[1][2] + p.z * m.m[2][2]};
}
inline Mat4 Identity() {
    Mat4 r{};
    r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1.f;
    return r;
}
// rotation of row vectors by `rad` about the unit axis `a` (v' = v * Q), no translation
inline Mat4 AxisAngle(V3 a, float rad) {
    const float c = cosf(rad), s = sinf(rad), t = 1.f - c;
    Mat4 q = Identity();
    // column-convention Rodrigues R = cI + t aa^T + s[a]x; row convention Q = R^T
    q.m[0][0] = c + t * a.x * a.x;       q.m[1][0] = t * a.x * a.y - s * a.z; q.m[2][0] = t * a.x * a.z + s * a.y;
    q.m[0][1] = t * a.x * a.y + s * a.z; q.m[1][1] = c + t * a.y * a.y;       q.m[2][1] = t * a.y * a.z - s * a.x;
    q.m[0][2] = t * a.x * a.z - s * a.y; q.m[1][2] = t * a.y * a.z + s * a.x; q.m[2][2] = c + t * a.z * a.z;
    return q;
}
// the shortest rotation taking unit vector `from` onto unit vector `to` (row convention)
inline Mat4 RotBetween(V3 from, V3 to) {
    const V3 ax = Cross(from, to);
    const float s = Len(ax), c = Dot(from, to);
    if (s < 1e-6f) {
        if (c > 0.f) return Identity();
        V3 o = fabsf(from.x) < 0.9f ? V3{1, 0, 0} : V3{0, 1, 0};
        return AxisAngle(Norm(Cross(from, o)), 3.14159265f);
    }
    return AxisAngle(ax * (1.f / s), atan2f(s, c));
}
// 3x3 part only (translation 0, w 1)
inline Mat4 RotPart(const Mat4& m) {
    Mat4 r = m;
    r.m[3][0] = r.m[3][1] = r.m[3][2] = 0.f;
    r.m[0][3] = r.m[1][3] = r.m[2][3] = 0.f;
    r.m[3][3] = 1.f;
    return r;
}
// rows normalised (scale removed), translation kept
inline Mat4 Unscaled(const Mat4& m) {
    Mat4 r = m;
    for (int i = 0; i < 3; ++i) SetRow(r, i, Norm(Row(m, i), i == 0 ? V3{1, 0, 0} : i == 1 ? V3{0, 1, 0} : V3{0, 0, 1}));
    return r;
}
inline bool Finite(const Mat4& m) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            if (!std::isfinite(m.m[i][j])) return false;
    return true;
}
// yaw of the +Z ("back") row, the engine's facing convention
inline float YawOf(const Mat4& m) { return atan2f(m.m[2][0], m.m[2][2]); }
inline float WrapPi(float a) {
    while (a > 3.14159265f) a -= 6.2831853f;
    while (a < -3.14159265f) a += 6.2831853f;
    return a;
}
// rotation of world points about the vertical axis through `pivot` by `rad` (same sense as the yaw above)
inline Mat4 YawAbout(V3 pivot, float rad) {
    const float c = cosf(rad), s = sinf(rad);
    Mat4 r = Identity();
    // LocalYaw convention (mat.h): back row (0,0,1) -> (sin, 0, cos)
    r.m[0][0] = c;  r.m[0][2] = -s;
    r.m[2][0] = s;  r.m[2][2] = c;
    // p' = (p - pivot) R + pivot
    const V3 t = pivot - XformDir(pivot, r);
    SetPos(r, t);
    return r;
}

// The hand frame used by the arm IK (fp/drawplan.h): rows lateral (index -> little), palm normal, forward (wrist ->
// knuckles); right hand: palm = forward x lateral, left hand: lateral x forward (mirror images); origin = wrist.
inline Mat4 HandFrame(V3 forward, V3 lateral, bool right, V3 wrist) {
    const V3 f = Norm(forward, {0, 0, -1});
    const V3 l = Norm(lateral - f * Dot(lateral, f), {1, 0, 0});
    const V3 n = right ? Cross(f, l) : Cross(l, f);
    Mat4 h = Identity();
    SetRow(h, 0, l);
    SetRow(h, 1, n);
    SetRow(h, 2, f);
    SetPos(h, wrist);
    return h;
}

}  // namespace gowvr
