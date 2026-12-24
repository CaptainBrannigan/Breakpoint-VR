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
// THE POOL (2026-12-24, live: "no boxes for the lmg or m4 reloading mechanisms showed" -- bpvr.log: "overlay bpvr.slot.16.5 not made
// (13) ... (89 made)": SteamVR's overlay limit, shared with the VR HUD, ran out before the new mechanism boxes 19..23 got any). A
// fixed pool of face overlays, given out each tick: per box only the faces turned toward the headset (up to 3 -- the box reads the
// same, its far edges hidden), the boxes in priority order (held / hovered / picked in the dashboard, then the gun's own boxes --
// magazine, grip, attachments, NVG, the reload mechanism -- then the body slots), so whatever is short is a body slot's face.
constexpr int kPool = 48;
FaceOverlay g_faces[kPool];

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
    for (FaceOverlay& o : g_faces)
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
    for (FaceOverlay& o : g_faces)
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
        // THE POOL: the headset's position in the same space (the compositor's last render pose) picks each box's front faces.
        float hmd[3] = {0.0f, 0.0f, 0.0f};
        bool haveHmd = false;
        if (g_compositor)
        {
            ::vr::TrackedDevicePose_t poses[1] = {};
            if (g_compositor->GetLastPoses(poses, 1, nullptr, 0) == ::vr::VRCompositorError_None && poses[0].bPoseIsValid)
            {
                for (int k = 0; k < 3; ++k)
                    hmd[k] = poses[0].mDeviceToAbsoluteTracking.m[k][3];
                haveHmd = true;
            }
        }
        // The boxes come in the mod's rig space (bp_math PoseFromOpenVR: OpenVR's (x, y, z) = rig (x, -z, y), +Z up); SteamVR wants
        // its own (+Y up): rig (x, y, z) -> (x, z, -y). (2026-12-06, user: without it the slots lay on the ground -- up had become back.)
        auto toVr = [](const float in[3], float out[3]) {
            out[0] = in[0];
            out[1] = in[2];
            out[2] = -in[1];
        };
        // A face's quad in SteamVR's space: its axes, normal, centre and size.
        auto faceVr = [&](const Box& box, int f, float u2[3], float v2[3], float n2[3], float p2[3], float* w, float* h) {
            float u[3], v[3], c[3];
            FaceOf(f, box.size, u, v, c, w, h);
            float U[3], V[3], N[3], C[3], P[3];
            Rotate(box.rot, u, U);
            Rotate(box.rot, v, V);
            Rotate(box.rot, c, C);
            N[0] = U[1] * V[2] - U[2] * V[1];
            N[1] = U[2] * V[0] - U[0] * V[2];
            N[2] = U[0] * V[1] - U[1] * V[0];
            for (int k = 0; k < 3; ++k)
                P[k] = box.pos[k] + C[k];
            toVr(U, u2);
            toVr(V, v2);
            toVr(N, n2);
            toVr(P, p2);
        };
        // The order: held / hovered / picked, then the gun's boxes (index >= the body slots'), then the body slots.
        int order[kBoxes];
        int nOrder = 0;
        for (int rank = 0; rank < 3; ++rank)
            for (int b = 0; b < kBoxes; ++b)
            {
                if (!boxes[b].valid)
                    continue;
                const int st = boxes[b].state;
                const int r = st == kHeld || st == kHover || st == kEdited ? 0 : b >= settings::kSlotCount ? 1 : 2;
                if (r == rank)
                    order[nOrder++] = b;
            }
        int used = 0;
        for (int i = 0; i < nOrder && used < kPool && !createBlocked; ++i)
        {
            const Box& box = boxes[order[i]];
            // the faces turned toward the headset (all six when it is inside the box, or with no pose)
            bool front[kFaces] = {};
            int nFront = 0;
            for (int f = 0; f < kFaces; ++f)
            {
                float u2[3], v2[3], n2[3], p2[3], w = 0.0f, h = 0.0f;
                faceVr(box, f, u2, v2, n2, p2, &w, &h);
                front[f] = !haveHmd || n2[0] * (hmd[0] - p2[0]) + n2[1] * (hmd[1] - p2[1]) + n2[2] * (hmd[2] - p2[2]) > 0.0f;
                nFront += front[f] ? 1 : 0;
            }
            for (int f = 0; f < kFaces && used < kPool && !createBlocked; ++f)
            {
                if (nFront > 0 && !front[f])
                    continue;
                const int b = order[i];
                FaceOverlay& o = g_faces[used];
                std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                if (o.handle == ::vr::k_ulOverlayHandleInvalid)
                {
                    char key[48], name[48];
                    snprintf(key, sizeof(key), "bpvr.slot.pool.%d", used);
                    snprintf(name, sizeof(name), "Breakpoint grip box face %d (box %d face %d)", used, b, f);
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
                        break;
                    }
                    g_overlay->SetOverlayRaw(o.handle, tex.data(), kTex, kTex, 4);
                    g_overlay->SetOverlayAlpha(o.handle, 0.9f);
                    g_overlay->SetOverlaySortOrder(o.handle, 1);
                    ++created;
                }
                float u2[3], v2[3], n2[3], p2[3], w = 0.0f, h = 0.0f;
                faceVr(box, f, u2, v2, n2, p2, &w, &h);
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
                ++used;
            }
        }
        // the pool's rest: hidden (kept made for the next tick)
        for (int i = used; i < kPool; ++i)
            if (g_faces[i].shown)
            {
                std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                g_overlay->HideOverlay(g_faces[i].handle);
                g_faces[i].shown = false;
            }
        {
            static int lastShort = 0;
            int wanted = 0;
            for (int i = 0; i < nOrder; ++i)
                wanted += haveHmd ? 3 : kFaces;
            const int shortBy = wanted > used ? wanted - used : 0;
            if ((shortBy > 0) != (lastShort > 0))
            {
                static int shortLogs = 0;
                if (shortLogs++ < 20)
                    BPVR_LOG("body slots view: %s (%d boxes, %d faces drawn of the pool's %d%s)", shortBy ? "some body-slot faces not drawn" : "every box drawn",
                             nOrder, used, kPool, createBlocked ? "; SteamVR's overlay limit reached" : "");
            }
            lastShort = shortBy;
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
    for (FaceOverlay& o : g_faces)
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
