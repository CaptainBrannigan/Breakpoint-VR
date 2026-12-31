#include "postfx.h"

#include "game.h"
#include "hudeye.h"
#include "log.h"
#include "settings.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

// DEPTH OF FIELD (2026-12-03, static; user: the arms / gun are blurred at the hip and sharp in ADS -- "it is actually a
// depth of field, but there is no depth of field setting in the game menus").
// The post-process owner (vtable GRB.exe+4A57B40, ctor GRB.exe+36F5640; also the render context the effects get, with
// getters +0x100 = the view, +0x110 = the post settings) keeps the DoF effect at +0xA0: class vtable GRB.exe+4A581D0,
// 0x2F0 bytes, embedded helpers at +0x1B0 (vtable GRB.exe+45D0790) and +0x210 (GRB.exe+45EA6C8). Slots:
//  - 2 enabled check GRB.exe+3713440(self, ctx): on when the view's +0x9D or +0x9B is set (forced: cinematics / photo
//    mode), or when [settings +0x300]->vt+0x58() says so and the view's byte +0xAF9 bit 0x02 is clear;
//  - 3 run GRB.exe+36FEE60 (near / far blur from the post settings +0x310..+0x32C and the camera's +0x213 / +0x214);
//  - 8 per-frame setup GRB.exe+3716BB0: copies its inputs / outputs, asks slot 2, and only then adds the
//    PFX_DepthOfField pass to the frame (GRB.exe+706B20(graph, type GRB.exe+57E7910, 2)). The pass's execute
//    (GRB.exe+36F3260) runs [[ctx+0x530]+0x48] +0xA0's slot 3.
// So "Depth of field" off: the object gets a copy of its vtable (a data pointer, no code patched) whose slot 2 answers
// false -- the pass is never added, the same as the game's own DoF off. On: the game's answer.
// Found by a background scan for the vtable (as taa.cpp), again every 30 s while none is hooked (rebuilt on settings
// changes).

namespace bpvr::postfx {
namespace {

using namespace bpvr::game;

constexpr uintptr_t kDofVtable = 0x4A581D0;
constexpr uintptr_t kDofHelperVt1 = 0x45D0790; // at +0x1B0
constexpr uintptr_t kDofHelperVt2 = 0x45EA6C8; // at +0x210
constexpr int kDofSlots = 10;
constexpr int kMaxObjects = 4;

using EnabledFn = uintptr_t (*)(uintptr_t self, uintptr_t ctx);
EnabledFn g_origEnabled = nullptr;
uintptr_t g_shadow[kDofSlots + 1] = {};
std::atomic<uintptr_t> g_objects[kMaxObjects] = {};
std::atomic<bool> g_scanning{false};
unsigned long long g_lastScan = 0;
std::atomic<long long> g_blocked{0}, g_asked{0};

uintptr_t DofEnabled(uintptr_t self, uintptr_t ctx)
{
    const uintptr_t game = g_origEnabled(self, ctx);
    ++g_asked;
    if ((game & 0xFF) && !settings::kDepthOfField)
    {
        ++g_blocked;
        return 0;
    }
    return game;
}

bool ShadowReady()
{
    if (g_shadow[1])
        return true;
    uintptr_t copy[kDofSlots + 1];
    if (!ReadBytes(HostAddr(kDofVtable) - sizeof(uintptr_t), copy, sizeof(copy)) || !copy[1 + 2])
        return false;
    g_origEnabled = reinterpret_cast<EnabledFn>(copy[1 + 2]);
    copy[1 + 2] = reinterpret_cast<uintptr_t>(&DofEnabled);
    memcpy(g_shadow, copy, sizeof(copy));
    return true;
}

bool LooksLikeDof(uintptr_t p, uintptr_t vt, uintptr_t shadow)
{
    uintptr_t v = 0, h1 = 0, h2 = 0;
    return Read(p, &v) && (v == vt || v == shadow) && Read(p + 0x1B0, &h1) && h1 == HostAddr(kDofHelperVt1) && Read(p + 0x210, &h2) &&
           h2 == HostAddr(kDofHelperVt2);
}

// Committed read-write private memory, for DoF objects by their vtable (no C++ objects here: __try).
// (2026-12-30, the first live Vulkan run: this scan took 125 s for 11.0 GB there, against 4.3 s for 5.4 GB in DX11 -- GRB_vulkan.exe
// maps gigabytes of GPU memory into the process write-combined, which reads uncached at ~90 MB/s; and the TAA scan, taa.cpp, never
// finished. Game objects never live there: write-combined pages are skipped, as game.cpp's scans already did with Protect ==
// PAGE_READWRITE exactly. DrbScanRegions below too.)
unsigned long long g_wcSkipped = 0; // (the last DoF scan's write-combined bytes skipped -- Scan's log line; one scan at a time)
int ScanRegions(uintptr_t vt, uintptr_t shadow, uintptr_t found[kMaxObjects], unsigned long long* scannedOut)
{
    int count = 0;
    unsigned long long scanned = 0;
    g_wcSkipped = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; a < 0x7FFFFFFF0000ull && count < kMaxObjects;)
    {
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)))
            break;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        const DWORD prot = mbi.Protect & 0xFF;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_WRITECOMBINE))
            g_wcSkipped += size;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) &&
            (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE))
        {
            scanned += size;
            __try
            {
                const uintptr_t* q = reinterpret_cast<const uintptr_t*>(base);
                const size_t n = size / sizeof(uintptr_t);
                for (size_t i = 0; i < n && count < kMaxObjects; ++i)
                    if ((q[i] == vt || q[i] == shadow) && LooksLikeDof(base + i * 8, vt, shadow))
                        found[count++] = base + i * 8;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }
        a = base + size;
    }
    *scannedOut = scanned;
    return count;
}


// DEPTH RANGE BLUR (settings::kDepthRangeBlur; 2026-12-10, user: the conversation's blur field). PFX_DepthRangeBlur's
// pass type is GRB.exe+57E7930 (the PFX type table entry next to the DoF's); the only code adding it is
// GRB.exe+3716C80, slot 8 of the effect class at vtable GRB.exe+4A580B0 (data ref GRB.exe+4A580F0). Like the DoF's,
// that slot asks slot 2 ("enabled", vt+0x10) and only then adds the pass (GRB.exe+706B20). So the same treatment: a
// vtable copy whose slot 2 answers false unless the setting is on. Objects found by their vtable alone (no known helpers).
constexpr uintptr_t kDrbVtable = 0x4A580B0;
EnabledFn g_origDrbEnabled = nullptr;
uintptr_t g_drbShadow[kDofSlots + 1] = {};
std::atomic<uintptr_t> g_drbObjects[kMaxObjects] = {};
std::atomic<bool> g_drbScanning{false};
unsigned long long g_drbLastScan = 0;
std::atomic<long long> g_drbBlocked{0}, g_drbAsked{0};
std::atomic<long long> g_drbAskedInScene{0}; // (2026-12-16: asks while a conversation / cutscene was up, for the window's line)

uintptr_t DrbEnabled(uintptr_t self, uintptr_t ctx)
{
    const uintptr_t game = g_origDrbEnabled(self, ctx);
    ++g_drbAsked;
    if (bpvr::game::CutsceneOn() || settings::gConversation)
        ++g_drbAskedInScene;
    if ((game & 0xFF) && !settings::kDepthRangeBlur && (settings::FirstPersonFeatures() || bpvr::game::CutsceneOn() || settings::gConversation)) // (first person; cutscenes and conversations whatever the profile)
    {
        ++g_drbBlocked;
        return 0;
    }
    return game;
}

bool DrbShadowReady()
{
    if (g_drbShadow[1])
        return true;
    uintptr_t copy[kDofSlots + 1];
    if (!ReadBytes(HostAddr(kDrbVtable) - sizeof(uintptr_t), copy, sizeof(copy)) || !copy[1 + 2] || copy[1 + 2] < Base() ||
        copy[1 + 8] != HostAddr(0x3716C80)) // (slot 8 must be the pass adder found statically)
        return false;
    g_origDrbEnabled = reinterpret_cast<EnabledFn>(copy[1 + 2]);
    copy[1 + 2] = reinterpret_cast<uintptr_t>(&DrbEnabled);
    memcpy(g_drbShadow, copy, sizeof(copy));
    return true;
}

// Background thread: objects whose first qword is the class vtable (or our copy).
// (2026-12-16, conversations trace "blur path 1": the one scan of the 12-16 session found 3 and hooked 1. The match had no
// structural check and the scan read its own thread's stack, where the `vt` / `shadow` values live across the loop -- a hit
// holding `shadow` can never be hooked. Now: this thread's stack is skipped, and a hit counts as the effect when it is LINKED
// to a post-process owner (vtable GRB.exe+4A57B40, which keeps the DoF at +0xA0): inside the owner's first 0x800 bytes or
// pointed to from them. The owners are collected by the same pass. If no hit is linked (the owner's layout for this effect is
// not traced), every hit outside the stack is hooked as before, and the log says so.)
constexpr uintptr_t kPostOwnerVtable = 0x4A57B40;
constexpr int kMaxHits = 16, kMaxOwners = 8;
constexpr size_t kOwnerSpan = 0x800;
// The pass (no C++ objects here: __try). Hits and owners outside [skipLo, skipHi) (this thread's stack).
int DrbScanRegions(uintptr_t vt, uintptr_t shadow, uintptr_t ownerVt, uintptr_t skipLo, uintptr_t skipHi, uintptr_t hits[kMaxHits], uintptr_t owners[kMaxOwners],
                   int* ownerCount, unsigned long long* scannedOut, int* stackSkipped)
{
    int count = 0, nOwners = 0;
    unsigned long long scanned = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; a < 0x7FFFFFFF0000ull && count < kMaxHits;)
    {
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)))
            break;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        const DWORD prot = mbi.Protect & 0xFF;
        if (base < skipHi && base + size > skipLo)
            ++*stackSkipped; // (this thread's own stack)
        else if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) &&
                 (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE))
        {
            scanned += size;
            __try
            {
                const uintptr_t* q = reinterpret_cast<const uintptr_t*>(base);
                const size_t n = size / sizeof(uintptr_t);
                for (size_t i = 0; i < n && count < kMaxHits; ++i)
                {
                    if (q[i] == vt || q[i] == shadow)
                        hits[count++] = base + i * 8;
                    else if (q[i] == ownerVt && nOwners < kMaxOwners)
                        owners[nOwners++] = base + i * 8;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }
        a = base + size;
    }
    *ownerCount = nOwners;
    *scannedOut = scanned;
    return count;
}

// LINKED: the hit lies inside an owner's first kOwnerSpan bytes (embedded) or one of those qwords points at it.
bool DrbLinked(uintptr_t hit, const uintptr_t* owners, int nOwners)
{
    static uintptr_t block[kOwnerSpan / sizeof(uintptr_t)];
    for (int o = 0; o < nOwners; ++o)
    {
        if (hit > owners[o] && hit < owners[o] + kOwnerSpan)
            return true;
        if (!ReadBytes(owners[o], block, sizeof(block)))
            continue;
        for (uintptr_t q : block)
            if (q == hit)
                return true;
    }
    return false;
}

void DrbScan()
{
    const unsigned long long t0 = GetTickCount64();
    const uintptr_t vt = HostAddr(kDrbVtable), shadow = reinterpret_cast<uintptr_t>(&g_drbShadow[1]);
    ULONG_PTR stackLo = 0, stackHi = 0;
    GetCurrentThreadStackLimits(&stackLo, &stackHi);
    uintptr_t hits[kMaxHits] = {}, owners[kMaxOwners] = {};
    int nOwners = 0, stackSkipped = 0;
    unsigned long long scanned = 0;
    const int nHits = DrbScanRegions(vt, shadow, HostAddr(kPostOwnerVtable), stackLo, stackHi, hits, owners, &nOwners, &scanned, &stackSkipped);
    // The effect objects: the linked hits; none linked -> every hit (the behaviour before), said in the log.
    bool linked[kMaxHits] = {};
    int nLinked = 0;
    for (int i = 0; i < nHits; ++i)
    {
        linked[i] = DrbLinked(hits[i], owners, nOwners);
        nLinked += linked[i] ? 1 : 0;
    }
    uintptr_t found[kMaxObjects] = {};
    int count = 0;
    for (int i = 0; i < nHits && count < kMaxObjects; ++i)
        if (linked[i] || !nLinked)
            found[count++] = hits[i];
    int hooked = 0, already = 0;
    for (int i = 0; i < count; ++i)
    {
        g_drbObjects[i].store(found[i]);
        uintptr_t v = 0;
        if (Read(found[i], &v) && v == vt && Write(found[i], shadow))
            ++hooked;
        else if (v == shadow)
            ++already;
    }
    for (int i = count; i < kMaxObjects; ++i)
        g_drbObjects[i].store(0);
    BPVR_LOG("depth range blur: %d hit(s) of the class vtable, %d post-process owner(s), %d hit(s) linked to one -> %d effect object(s)%s: %d hooked, %d "
             "already ours (%.1f GB scanned in %llu ms; this thread's stack skipped%s)",
             nHits, nOwners, nLinked, count, nLinked ? "" : " (none linked: every hit taken, as before)", hooked, already, scanned / 1073741824.0,
             GetTickCount64() - t0, stackSkipped ? "" : " -- not met");
    g_drbScanning.store(false);
}

void DrbFrame()
{
    if (!DrbShadowReady())
    {
        snprintf(settings::gDrbNote, sizeof(settings::gDrbNote), "not found in this build");
        return;
    }
    const uintptr_t shadow = reinterpret_cast<uintptr_t>(&g_drbShadow[1]);
    bool hooked = false;
    for (auto& o : g_drbObjects)
    {
        uintptr_t v = 0;
        const uintptr_t p = o.load();
        if (p && Read(p, &v) && v == shadow)
            hooked = true;
    }
    const unsigned long long now = GetTickCount64();
    if (!hooked && !settings::kDepthRangeBlur && !g_drbScanning.load() && (!g_drbLastScan || now - g_drbLastScan > 30000))
    {
        g_drbLastScan = now;
        g_drbScanning.store(true);
        std::thread(DrbScan).detach();
    }
    // (2026-12-17, DEPTH OF FIELD IN SCENES: hudeye.cpp's bokeh replacement goes by this setting in scenes too)
    const bool bokeh = !settings::kDepthRangeBlur && bpvr::hudeye::RecentBokehReplaced();
    snprintf(settings::gDrbNote, sizeof(settings::gDrbNote), "%s%s",
             settings::kDepthRangeBlur ? "game's blur" : hooked ? (bokeh ? "off" : "off (pass dropped)") : "looking for it", bokeh ? "; bokeh replaced" : "");
    static unsigned long long nextLog = 0;
    if (hooked && now >= nextLog)
    {
        nextLog = now + 30000;
        const long long asked = g_drbAsked.exchange(0), blocked = g_drbBlocked.exchange(0), inScene = g_drbAskedInScene.exchange(0);
        if (blocked)
            BPVR_LOG("depth range blur: asked %lld times in 30 s, %lld dropped (%lld of the asks in a conversation / cutscene)", asked, blocked, inScene);
        // (2026-12-16, conversations trace: with "dropped" 0 nothing was logged, so a window could not show the game's answer --
        // asked and never wanting the blur looked the same as never asked. Every window at detail level now, as the DoF's.)
        else if (asked)
            BPVR_DETAIL("depth range blur: asked %lld times in 30 s, 0 dropped -- the game never wanted it on (%lld of the asks in a conversation / "
                        "cutscene; setting %s)",
                        asked, inScene, settings::kDepthRangeBlur ? "on" : "off");
        // (2026-12-13: 3 objects found, 1 hooked and never asked -- not the one in use. Not asked in 30 s: look again, hooking
        // every object with the class's vtable.)
        if (!asked && !settings::kDepthRangeBlur && !g_drbScanning.load() && now - g_drbLastScan > 120000) // (a 4 s scan: every 2 min at most)
        {
            g_drbLastScan = now;
            g_drbScanning.store(true);
            std::thread(DrbScan).detach();
        }
    }
}
// Background thread.
void Scan()
{
    const unsigned long long t0 = GetTickCount64();
    const uintptr_t vt = HostAddr(kDofVtable), shadow = reinterpret_cast<uintptr_t>(&g_shadow[1]);
    uintptr_t found[kMaxObjects] = {};
    unsigned long long scanned = 0;
    const int count = ScanRegions(vt, shadow, found, &scanned);
    int hooked = 0;
    for (int i = 0; i < count; ++i)
    {
        g_objects[i].store(found[i]);
        uintptr_t v = 0;
        if (Read(found[i], &v) && v == vt && Write(found[i], shadow))
            ++hooked;
    }
    for (int i = count; i < kMaxObjects; ++i)
        g_objects[i].store(0);
    BPVR_LOG("depth of field: %d effect object(s) found, %d hooked (%.1f GB scanned in %llu ms; %.1f GB write-combined skipped)", count,
             hooked, scanned / 1073741824.0, GetTickCount64() - t0, g_wcSkipped / 1073741824.0);
    g_scanning.store(false);
}

} // namespace

void Frame()
{
    DrbFrame(); // DEPTH RANGE BLUR (the conversation blur)
    // The game's own DoF and nothing hooked yet: nothing to do (no scan).
    if (!ShadowReady())
        return;
    const uintptr_t shadow = reinterpret_cast<uintptr_t>(&g_shadow[1]);
    bool hooked = false;
    for (auto& o : g_objects)
    {
        uintptr_t v = 0;
        const uintptr_t p = o.load();
        if (p && Read(p, &v) && v == shadow)
            hooked = true;
    }
    const unsigned long long now = GetTickCount64();
    if (!hooked && !settings::kDepthOfField && !g_scanning.load() && (!g_lastScan || now - g_lastScan > 30000))
    {
        g_lastScan = now;
        g_scanning.store(true);
        std::thread(Scan).detach();
    }
    snprintf(settings::gDofNote, sizeof(settings::gDofNote), "%s", hooked ? (settings::kDepthOfField ? "game's DoF" : "off (pass dropped)")
                                                                           : (settings::kDepthOfField ? "game's DoF" : "looking for it"));
    static unsigned long long nextLog = 0;
    if (hooked && now >= nextLog)
    {
        nextLog = now + 30000;
        const long long asked = g_asked.exchange(0), blocked = g_blocked.exchange(0);
        if (asked)
            BPVR_DETAIL("depth of field: asked %lld times in 30 s, %lld dropped (setting %s)", asked, blocked,
                        settings::kDepthOfField ? "on" : "off");
    }
}

} // namespace bpvr::postfx
