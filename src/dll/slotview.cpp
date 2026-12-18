#include "slotview.h"

#include "dashboard.h"
#include "log.h"
#include "settings.h"

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace bpvr::slotview {
namespace {

constexpr int kFaces = 6;
constexpr int kTex = 32; // the face texture: a solid border, a faint fill (tinted per state with SetOverlayColor)

std::atomic<bool> g_stop{false};
std::thread g_thread;
::vr::IVROverlay* g_overlay = nullptr;
::vr::IVRCompositor* g_compositor = nullptr;

std::mutex g_mutex;
Box g_boxes[kBoxes];
unsigned long long g_published = 0;

struct FaceOverlay
{
    ::vr::VROverlayHandle_t handle = ::vr::k_ulOverlayHandleInvalid;
    bool shown = false;
    int state = -1;
    float width = -1.0f, aspect = -1.0f;
};
FaceOverlay g_faces[kBoxes][kFaces];

void Rotate(const float q[4], const float v[3], float out[3])
{
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float tx = 2.0f * (y * v[2] - z * v[1]), ty = 2.0f * (z * v[0] - x * v[2]), tz = 2.0f * (x * v[1] - y * v[0]);
    out[0] = v[0] + w * tx + (y * tz - z * ty);
    out[1] = v[1] + w * ty + (z * tx - x * tz);
    out[2] = v[2] + w * tz + (x * ty - y * tx);
}

void Tint(int state, float* r, float* g, float* b)
{
    switch (state)
    {
    case kReady: *r = 0.30f, *g = 0.60f, *b = 1.00f; break;
    case kEdited: *r = 1.00f, *g = 0.55f, *b = 0.15f; break;
    case kHover: *r = 1.00f, *g = 0.90f, *b = 0.20f; break;
    case kHeld: *r = 0.30f, *g = 1.00f, *b = 0.40f; break;
    default: *r = *g = *b = 0.55f; break;
    }
}

// Face f of a box: the quad's x (u) and y (v) axes and its centre's offset, in the box's frame, and its size.
void FaceOf(int f, const float size[3], float u[3], float v[3], float c[3], float* w, float* h)
{
    for (int k = 0; k < 3; ++k)
        u[k] = v[k] = c[k] = 0.0f;
    switch (f)
    {
    case 0: u[1] = 1, v[2] = 1, c[0] = 0.5f * size[0], *w = size[1], *h = size[2]; break;   // +x (normal u x v = +x)
    case 1: u[1] = -1, v[2] = 1, c[0] = -0.5f * size[0], *w = size[1], *h = size[2]; break; // -x
    case 2: u[0] = -1, v[2] = 1, c[1] = 0.5f * size[1], *w = size[0], *h = size[2]; break;  // +y
    case 3: u[0] = 1, v[2] = 1, c[1] = -0.5f * size[1], *w = size[0], *h = size[2]; break;  // -y
    case 4: u[0] = 1, v[1] = 1, c[2] = 0.5f * size[2], *w = size[0], *h = size[1]; break;   // +z
    default: u[0] = 1, v[1] = -1, c[2] = -0.5f * size[2], *w = size[0], *h = size[1]; break; // -z
    }
}

void HideAll()
{
    for (auto& box : g_faces)
        for (FaceOverlay& o : box)
            if (o.shown)
            {
                std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                g_overlay->HideOverlay(o.handle);
                o.shown = false;
            }
}

// THE OVERLAY BUDGET (2026-12-15 batch 2, review slots-1: SteamVR's 128 overlays are for the whole system, and 18 boxes x 6
// faces would be 108 of them): with "Show grip slots" off every face overlay made so far is destroyed (made again, lazily,
// the next time it is on). Returns how many went.
int DestroyAll()
{
    int destroyed = 0;
    for (auto& box : g_faces)
        for (FaceOverlay& o : box)
            if (o.handle != ::vr::k_ulOverlayHandleInvalid)
            {
                std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                g_overlay->DestroyOverlay(o.handle);
                o = FaceOverlay{};
                ++destroyed;
            }
    return destroyed;
}

void ThreadProc()
{
    std::vector<uint8_t> tex(static_cast<size_t>(kTex) * kTex * 4);
    for (int y = 0; y < kTex; ++y)
        for (int x = 0; x < kTex; ++x)
        {
            const bool edge = x < 2 || y < 2 || x >= kTex - 2 || y >= kTex - 2;
            uint8_t* p = &tex[(static_cast<size_t>(y) * kTex + x) * 4];
            p[0] = p[1] = p[2] = 255;
            p[3] = edge ? 255 : 48;
        }
    ::vr::ETrackingUniverseOrigin origin = ::vr::TrackingUniverseStanding;
    unsigned long long originAt = 0;
    int created = 0;
    bool createBlocked = false; // (batch 2 review L8: after a failed CreateOverlay -- SteamVR's overlay limit -- no more tries)
    while (!g_stop.load())
    {
        Sleep(33);
        Box boxes[kBoxes];
        unsigned long long at = 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            memcpy(boxes, g_boxes, sizeof(boxes));
            at = g_published;
        }
        const unsigned long long now = GetTickCount64();
        if (!settings::kShowBodySlots)
        {
            // (THE OVERLAY BUDGET: the view off = none of its overlays left in SteamVR)
            const int destroyed = DestroyAll();
            static int destroyLogs = 0;
            if (destroyed && destroyLogs++ < 40)
                BPVR_LOG("body slots view: off -- %d face overlays destroyed (%d were made)", destroyed, created);
            created = 0;
            createBlocked = false; // (batch 2 review L8: toggling the view off and on tries again)
            continue;
        }
        if (!at || now - at > 500)
        {
            HideAll();
            continue;
        }
        if (g_compositor && now - originAt > 1000)
        {
            origin = g_compositor->GetTrackingSpace();
            originAt = now;
        }
        for (int b = 0; b < kBoxes; ++b)
            for (int f = 0; f < kFaces; ++f)
            {
                FaceOverlay& o = g_faces[b][f];
                const Box& box = boxes[b];
                if (!box.valid)
                {
                    if (o.shown)
                    {
                        std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                        g_overlay->HideOverlay(o.handle);
                        o.shown = false;
                    }
                    continue;
                }
                std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                if (o.handle == ::vr::k_ulOverlayHandleInvalid)
                {
                    if (createBlocked)
                        continue;
                    char key[48], name[48];
                    snprintf(key, sizeof(key), "bpvr.slot.%d.%d", b, f);
                    snprintf(name, sizeof(name), "Breakpoint slot %d face %d", b, f);
                    const ::vr::EVROverlayError e = g_overlay->CreateOverlay(key, name, &o.handle);
                    if (e != ::vr::VROverlayError_None)
                    {
                        // (2026-12-16 review L5: with VR HUD on -- the default -- its panels are made first, so at SteamVR's
                        // overlay limit it is this view that fails; the line points at them)
                        static int warned = 0;
                        if (warned++ < 3)
                            BPVR_LOG("body slots view: overlay %s not made (%d) -- no more made until the view is turned off and on (%d made); "
                                     "VR HUD panels also use overlays (up to 6 with the wrist screen): turning VR HUD off frees them",
                                     key, e, created);
                        o.handle = ::vr::k_ulOverlayHandleInvalid;
                        createBlocked = true;
                        continue;
                    }
                    g_overlay->SetOverlayRaw(o.handle, tex.data(), kTex, kTex, 4);
                    g_overlay->SetOverlayAlpha(o.handle, 0.9f);
                    g_overlay->SetOverlaySortOrder(o.handle, 1);
                    ++created;
                }
                float u[3], v[3], c[3], w = 0.0f, h = 0.0f;
                FaceOf(f, box.size, u, v, c, &w, &h);
                w = std::fmax(w, 0.005f);
                h = std::fmax(h, 0.005f);
                if (std::fabs(w - o.width) > 1e-4f)
                {
                    g_overlay->SetOverlayWidthInMeters(o.handle, w);
                    o.width = w;
                }
                const float aspect = w / h; // texel aspect: a square texture drawn w x h
                if (std::fabs(aspect - o.aspect) > 1e-4f)
                {
                    g_overlay->SetOverlayTexelAspect(o.handle, aspect);
                    o.aspect = aspect;
                }
                if (box.state != o.state)
                {
                    float r, g, bl;
                    Tint(box.state, &r, &g, &bl);
                    g_overlay->SetOverlayColor(o.handle, r, g, bl);
                    o.state = box.state;
                }
                float U[3], V[3], N[3], C[3];
                Rotate(box.rot, u, U);
                Rotate(box.rot, v, V);
                Rotate(box.rot, c, C);
                N[0] = U[1] * V[2] - U[2] * V[1];
                N[1] = U[2] * V[0] - U[0] * V[2];
                N[2] = U[0] * V[1] - U[1] * V[0];
                // The boxes come in the mod's rig space (bp_math PoseFromOpenVR: OpenVR's (x, y, z) = rig (x, -z, y), +Z
                // up); SteamVR wants its own (+Y up): rig (x, y, z) -> (x, z, -y). (2026-12-06, user: without it the slots
                // lay on the ground -- up had become back.)
                auto toVr = [](const float in[3], float out[3]) {
                    out[0] = in[0];
                    out[1] = in[2];
                    out[2] = -in[1];
                };
                float P[3], u2[3], v2[3], n2[3], p2[3];
                for (int k = 0; k < 3; ++k)
                    P[k] = box.pos[k] + C[k];
                toVr(U, u2);
                toVr(V, v2);
                toVr(N, n2);
                toVr(P, p2);
                ::vr::HmdMatrix34_t m{};
                for (int r = 0; r < 3; ++r)
                {
                    m.m[r][0] = u2[r];
                    m.m[r][1] = v2[r];
                    m.m[r][2] = n2[r];
                    m.m[r][3] = p2[r];
                }
                g_overlay->SetOverlayTransformAbsolute(o.handle, origin, &m);
                if (!o.shown)
                {
                    g_overlay->ShowOverlay(o.handle);
                    o.shown = true;
                }
            }
        // (2026-12-15 batch 2: logged again each time the view is turned on and makes overlays -- they are destroyed when off)
        static int loggedCount = 0, madeLogs = 0;
        if (created != loggedCount && created && madeLogs < 40)
        {
            ++madeLogs;
            BPVR_LOG("body slots view: %d face overlays made (only the boxes in use: a slot of priority 0 makes none)", created);
        }
        loggedCount = created;
    }
    std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
    for (auto& box : g_faces)
        for (FaceOverlay& o : box)
        {
            if (o.handle != ::vr::k_ulOverlayHandleInvalid)
                g_overlay->DestroyOverlay(o.handle);
            o = FaceOverlay{};
        }
}

} // namespace

void Publish(const Box boxes[kBoxes])
{
    std::lock_guard<std::mutex> lock(g_mutex);
    memcpy(g_boxes, boxes, sizeof(g_boxes));
    g_published = GetTickCount64();
}

void Start(::vr::IVROverlay* overlay, ::vr::IVRCompositor* compositor)
{
    if (!overlay || g_thread.joinable())
        return;
    g_overlay = overlay;
    g_compositor = compositor;
    g_stop.store(false);
    g_thread = std::thread(ThreadProc);
}

void Stop()
{
    if (!g_thread.joinable())
        return;
    g_stop.store(true);
    g_thread.join();
    g_overlay = nullptr;
    g_compositor = nullptr;
}

} // namespace bpvr::slotview
