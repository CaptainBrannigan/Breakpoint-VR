#include "audiolistener.h"

#include "game.h"
#include "log.h"
#include "settings.h"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstring>

// AUDIO LISTENER AT THE EYES (settings::kAudioListenerAtEyes; 2026-12-20, user: "Audio direction is not always accurate, I'm
// guessing this is due to the difference in eye forward and game forward" ... "It's really only noticeable with AI dialogue,
// sometimes it's slightly off directionally"; asked for the listener's source to be traced).
//
// Static trace (analysis/audio_dec1..9.txt, FUNCTION_MAP "Audio listener"): Wwise is linked into GRB.exe. The default listener
// is the game object L = [[GRB.exe+5A65FF8]+0x2D8]. Every frame the camera manager's final-pose writer GRB.exe+2444EA0 calls
// GRB.exe+1346AC0 on the listener component comp = [GRB.exe+5A67D90], whose GRB.exe+13418A0 (comp+0x30) builds the listener:
// in gameplay (camera mode 3) target = the GAME CAMERA's position cm+0x190 + R(cm+0x180) * (cm+0x140 offset + forward push
// comp+0x4C), smoothed: comp+0x120 (position float4) lerped and comp+0x110 (quaternion) slerped toward the camera by
// t = min(dt / comp+0x54, 1); rows comp+0x60.. and position comp+0x90 come from them and go to AK::SoundEngine::SetPosition.
// So the listener is at the game's (third-person shoulder) camera, facing its yaw -- not the eyes, not the capsule.
// Here: comp+0x54 (the smoothing time) is set huge, so t ~ 0 and the game's blend keeps what we write, and comp+0x110 /
// comp+0x120 are written with the centre eye's rotation and position. The component runs before our callback, so the
// listener uses the eyes one frame late. Off: comp+0x54 restored (the listener eases back to the camera). Heap data only.
namespace bpvr::audiolistener {
namespace {
constexpr uintptr_t kListenerComp = 0x5A67D90; // [GRB.exe+5A67D90] = the listener component (getter GRB.exe+1320F90)
constexpr uintptr_t kSmoothTime = 0x54, kQuat = 0x110, kPos = 0x120, kForwardRow = 0x70, kOutPos = 0x90, kMode = 0x38;

uintptr_t g_comp = 0;
float g_savedSmooth = 0.0f;
bool g_haveSaved = false, g_conjugate = false, g_checkNext = false;
float g_wroteFwd[3] = {};
int g_checks = 0, g_checkBad = 0;

// Rows (world = right*x + forward*y + up*z: columns of the rotation) -> quaternion (x y z w).
void BasisQuat(const float r[3], const float f[3], const float u[3], float q[4])
{
    const float m00 = r[0], m01 = f[0], m02 = u[0];
    const float m10 = r[1], m11 = f[1], m12 = u[1];
    const float m20 = r[2], m21 = f[2], m22 = u[2];
    const float tr = m00 + m11 + m22;
    if (tr > 0.0f)
    {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (m21 - m12) / s;
        q[1] = (m02 - m20) / s;
        q[2] = (m10 - m01) / s;
    }
    else if (m00 > m11 && m00 > m22)
    {
        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q[3] = (m21 - m12) / s;
        q[0] = 0.25f * s;
        q[1] = (m01 + m10) / s;
        q[2] = (m02 + m20) / s;
    }
    else if (m11 > m22)
    {
        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q[3] = (m02 - m20) / s;
        q[0] = (m01 + m10) / s;
        q[1] = 0.25f * s;
        q[2] = (m12 + m21) / s;
    }
    else
    {
        const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q[3] = (m10 - m01) / s;
        q[0] = (m02 + m20) / s;
        q[1] = (m12 + m21) / s;
        q[2] = 0.25f * s;
    }
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (int i = 0; i < 4; ++i)
        q[i] /= n > 1e-6f ? n : 1.0f;
}

void Restore(const char* why)
{
    if (g_comp && g_haveSaved)
    {
        game::Write(g_comp + kSmoothTime, g_savedSmooth);
        BPVR_LOG("audio listener: back to the game camera (%s); smoothing time %.3f restored", why, g_savedSmooth);
    }
    g_haveSaved = false;
    g_checkNext = false;
}
} // namespace

void Frame(bool active, const double eye[3], const float right[3], const float forward[3], const float up[3])
{
    uintptr_t comp = 0;
    if (!game::Read(game::HostAddr(kListenerComp), &comp) || comp < 0x10000)
        comp = 0;
    if (comp != g_comp)
    {
        if (g_comp && g_haveSaved)
            BPVR_LOG("audio listener: the component changed (%p -> %p)", reinterpret_cast<void*>(g_comp), reinterpret_cast<void*>(comp));
        g_comp = comp;
        g_haveSaved = false;
        g_checkNext = false;
    }
    if (!comp)
        return;
    int mode = -1;
    game::Read(comp + kMode, &mode);
    const bool want = settings::kAudioListenerAtEyes && active && mode != 0 && mode != 1; // (0: on an entity, 1: identity -- leave them)
    if (!want)
    {
        if (g_haveSaved)
            Restore(!settings::kAudioListenerAtEyes ? "setting off" : !active ? "stereo off" : "listener mode changed");
        return;
    }
    // Orientation check (the frame after a write): the game's rows from our quaternion -- forward row comp+0x70 -- should be our
    // forward; if they aren't, the convention is the other way and the conjugate is used from then on.
    if (g_checkNext)
    {
        float row[4] = {};
        if (game::ReadBytes(comp + kForwardRow, row, sizeof(row)))
        {
            const float d = row[0] * g_wroteFwd[0] + row[1] * g_wroteFwd[1] + row[2] * g_wroteFwd[2];
            ++g_checks;
            if (d < 0.9f)
            {
                ++g_checkBad;
                if (g_checkBad >= 3 && g_checkBad * 2 > g_checks)
                {
                    g_conjugate = !g_conjugate;
                    g_checks = g_checkBad = 0;
                    BPVR_LOG("audio listener: the game's forward row didn't match ours (dot %.2f) -- quaternion convention flipped (%s)", d,
                             g_conjugate ? "conjugate" : "direct");
                }
            }
        }
        g_checkNext = false;
    }
    if (!g_haveSaved)
    {
        float t = 0.0f;
        if (!game::Read(comp + kSmoothTime, &t) || !std::isfinite(t) || t > 1.0e20f)
            t = 0.1f; // (ours left behind by an earlier load: a sane default)
        g_savedSmooth = t;
        g_haveSaved = true;
        BPVR_LOG("audio listener: placed at the eyes (component %p, mode %d, game smoothing time %.3f s)", reinterpret_cast<void*>(comp), mode, t);
    }
    game::Write(comp + kSmoothTime, 1.0e30f);
    float q[4];
    BasisQuat(right, forward, up, q);
    if (g_conjugate)
        q[0] = -q[0], q[1] = -q[1], q[2] = -q[2];
    const float p[4] = {static_cast<float>(eye[0]), static_cast<float>(eye[1]), static_cast<float>(eye[2]), 1.0f};
    game::WriteBytes(comp + kQuat, q, sizeof(q));
    game::WriteBytes(comp + kPos, p, sizeof(p));
    memcpy(g_wroteFwd, forward, sizeof(g_wroteFwd));
    g_checkNext = true;
    static unsigned long long nextLog = 0;
    const unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        nextLog = now + 10000;
        float out[4] = {}, row[4] = {};
        game::ReadBytes(comp + kOutPos, out, sizeof(out));
        game::ReadBytes(comp + kForwardRow, row, sizeof(row));
        const double dx = out[0] - eye[0], dy = out[1] - eye[1], dz = out[2] - eye[2];
        const float yawL = std::atan2(-row[0], row[1]) * 57.2958f, yawE = std::atan2(-forward[0], forward[1]) * 57.2958f;
        BPVR_LOG("audio listener (10 s): the game's listener %.2f m from the eyes, yaw %.1f vs the eyes' %.1f deg (%s quaternion)",
                 std::sqrt(dx * dx + dy * dy + dz * dz), yawL, yawE, g_conjugate ? "conjugate" : "direct");
    }
}
} // namespace bpvr::audiolistener
