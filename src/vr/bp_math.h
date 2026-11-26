#pragma once
// Small vector / quaternion / pose math for the Breakpoint VR layer.
//
// RIG SPACE (every pose this layer takes or returns): right-handed, metres, Anvil's own axes --
// +X right, +Y forward, +Z up. Weapon-local and hand-local frames use the same axes: +Y is where a gun points,
// +Z is the top of the gun, +X its right side. PoseFromOpenVR converts SteamVR's tracking space (+Y up, -Z forward).

#include <cmath>

namespace bpvr {

struct Vec2
{
    float x = 0.0f, y = 0.0f;
};

struct Vec3
{
    float x = 0.0f, y = 0.0f, z = 0.0f;
};

inline Vec3 V3(float x, float y, float z)
{
    Vec3 v;
    v.x = x;
    v.y = y;
    v.z = z;
    return v;
}
inline Vec3 operator+(const Vec3& a, const Vec3& b) { return V3(a.x + b.x, a.y + b.y, a.z + b.z); }
inline Vec3 operator-(const Vec3& a, const Vec3& b) { return V3(a.x - b.x, a.y - b.y, a.z - b.z); }
inline Vec3 operator-(const Vec3& a) { return V3(-a.x, -a.y, -a.z); }
inline Vec3 operator*(const Vec3& a, float s) { return V3(a.x * s, a.y * s, a.z * s); }
inline float Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 Cross(const Vec3& a, const Vec3& b)
{
    return V3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
inline float Length(const Vec3& a) { return std::sqrt(Dot(a, a)); }
inline float Distance(const Vec3& a, const Vec3& b) { return Length(a - b); }
// False (and *v untouched) when the vector is too short to have a direction.
inline bool Normalize(Vec3* v, float minLength = 1e-6f)
{
    float len = Length(*v);
    if (len < minLength)
        return false;
    *v = *v * (1.0f / len);
    return true;
}
inline Vec3 Lerp(const Vec3& a, const Vec3& b, float t) { return a + (b - a) * t; }

struct Quat
{
    float x = 0.0f, y = 0.0f, z = 0.0f, w = 1.0f;
};

inline Quat Q(float x, float y, float z, float w)
{
    Quat q;
    q.x = x;
    q.y = y;
    q.z = z;
    q.w = w;
    return q;
}
inline Quat Conjugate(const Quat& q) { return Q(-q.x, -q.y, -q.z, q.w); }
inline Quat Mul(const Quat& a, const Quat& b)
{
    return Q(a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
             a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
             a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
             a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z);
}
inline Quat NormalizeQ(const Quat& q)
{
    float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len < 1e-9f)
        return Quat{};
    float s = 1.0f / len;
    return Q(q.x * s, q.y * s, q.z * s, q.w * s);
}
inline Vec3 Rotate(const Quat& q, const Vec3& v)
{
    Vec3 u = V3(q.x, q.y, q.z);
    Vec3 t = Cross(u, v) * 2.0f;
    return v + t * q.w + Cross(u, t);
}
inline Quat FromAxisAngle(Vec3 axis, float radians)
{
    if (!Normalize(&axis))
        return Quat{};
    float s = std::sin(radians * 0.5f);
    return Q(axis.x * s, axis.y * s, axis.z * s, std::cos(radians * 0.5f));
}
// Shortest rotation taking unit vector a onto unit vector b.
inline Quat FromTo(const Vec3& a, const Vec3& b)
{
    float d = Dot(a, b);
    if (d < -0.999999f)
    {
        Vec3 axis = Cross(V3(1, 0, 0), a);
        if (Length(axis) < 1e-4f)
            axis = Cross(V3(0, 1, 0), a);
        return FromAxisAngle(axis, 3.14159265f);
    }
    Vec3 c = Cross(a, b);
    return NormalizeQ(Q(c.x, c.y, c.z, 1.0f + d));
}
inline Quat Slerp(const Quat& a, Quat b, float t)
{
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0.0f)
    {
        b = Q(-b.x, -b.y, -b.z, -b.w);
        d = -d;
    }
    if (d > 0.9995f)
        return NormalizeQ(Q(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t));
    float theta = std::acos(d);
    float s = std::sin(theta);
    float wa = std::sin((1.0f - t) * theta) / s, wb = std::sin(t * theta) / s;
    return Q(a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb);
}
// Angle between two rotations, radians.
inline float AngleBetween(const Quat& a, const Quat& b)
{
    float d = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0f * std::acos(d > 1.0f ? 1.0f : d);
}
// Rotation from its basis vectors (unit, orthogonal): local +X -> right, +Y -> forward, +Z -> up.
inline Quat FromBasis(const Vec3& right, const Vec3& forward, const Vec3& up)
{
    float m00 = right.x, m01 = forward.x, m02 = up.x;
    float m10 = right.y, m11 = forward.y, m12 = up.y;
    float m20 = right.z, m21 = forward.z, m22 = up.z;
    float trace = m00 + m11 + m22;
    Quat q;
    if (trace > 0.0f)
    {
        float s = std::sqrt(trace + 1.0f) * 2.0f;
        q = Q((m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s, 0.25f * s);
    }
    else if (m00 > m11 && m00 > m22)
    {
        float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q = Q(0.25f * s, (m01 + m10) / s, (m02 + m20) / s, (m21 - m12) / s);
    }
    else if (m11 > m22)
    {
        float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q = Q((m01 + m10) / s, 0.25f * s, (m12 + m21) / s, (m02 - m20) / s);
    }
    else
    {
        float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q = Q((m02 + m20) / s, (m12 + m21) / s, 0.25f * s, (m10 - m01) / s);
    }
    return NormalizeQ(q);
}
inline Vec3 RightOf(const Quat& q) { return Rotate(q, V3(1, 0, 0)); }
inline Vec3 ForwardOf(const Quat& q) { return Rotate(q, V3(0, 1, 0)); }
inline Vec3 UpOf(const Quat& q) { return Rotate(q, V3(0, 0, 1)); }

struct Pose
{
    Vec3 position;
    Quat rotation;
};

inline Pose MakePose(const Vec3& p, const Quat& q)
{
    Pose r;
    r.position = p;
    r.rotation = q;
    return r;
}
// parent * local: a local pose expressed in the parent's frame, returned in the parent's space.
inline Pose Compose(const Pose& parent, const Pose& local)
{
    return MakePose(parent.position + Rotate(parent.rotation, local.position), NormalizeQ(Mul(parent.rotation, local.rotation)));
}
inline Pose Inverse(const Pose& p)
{
    Quat inv = Conjugate(p.rotation);
    return MakePose(Rotate(inv, -p.position), inv);
}
inline Vec3 TransformPoint(const Pose& p, const Vec3& local) { return p.position + Rotate(p.rotation, local); }
// The pose seen through a mirror across its own YZ plane (local X flipped): what a right-hand offset becomes for the
// left hand. Still a proper rotation.
inline Pose MirrorX(const Pose& p) { return MakePose(V3(-p.position.x, p.position.y, p.position.z), Q(p.rotation.x, -p.rotation.y, -p.rotation.z, p.rotation.w)); }

// SteamVR tracking space (column-major 3x4: columns 0-2 = local +X/+Y/+Z, column 3 = position; +Y up, -Z forward)
// to rig space. Local axes convert too, so a controller's "points forward" (-Z) becomes rig +Y.
inline Pose PoseFromOpenVR(const float m[3][4])
{
    // rig = C * vr, C = +90 degrees about X: vr (x, y, z) -> rig (x, -z, y).
    auto toRig = [](float x, float y, float z) { return V3(x, -z, y); };
    Vec3 pos = toRig(m[0][3], m[1][3], m[2][3]);
    Vec3 vrX = toRig(m[0][0], m[1][0], m[2][0]);  // local +X (right)
    Vec3 vrY = toRig(m[0][1], m[1][1], m[2][1]);  // local +Y (up)
    Vec3 vrZ = toRig(m[0][2], m[1][2], m[2][2]);  // local +Z (back)
    return MakePose(pos, FromBasis(vrX, -vrZ, vrY));
}

} // namespace bpvr
