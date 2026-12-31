#include "featurebank.h"

#include "game.h"
#include "log.h"
#include "scoperender.h"
#include "settings.h"

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>

#pragma intrinsic(_ReturnAddress)

// PER-VIEW FEATURE BANKS (2026-12-30; featurebank.h has the what and the why). HOW, in the order of a frame:
//  - The Present thread (Frame): with the setting on and the render path R = [[GRB.exe+5A4FE08]+0x10] holding the engine's own table,
//    our copy of the table is built once (the slots checked against this build's addresses first: any other value refuses the feature
//    for the session) and R+0 swapped to it with a compare-exchange. With the setting off nothing is written there: our slot 21 puts
//    the engine's table back itself at its next call with the main bank live -- right after the switch back to it when the scope bank
//    was live (a parked main bank would be ~225 MB left behind; the scope bank, a few MB at 512 px, stays parked for the session and is
//    used again if the setting comes back on).
//  - A job worker, RenderStartTask of each view -> our slot 21 (BankSlot21): the role from the scene renderer it is passed; the owners
//    read again (an owner that is a different object now loses its banks -- old bytes are never written into a new object); the engine's
//    rebuilds since our last call counted (phase 0); a role change saves the live bytes into the outgoing role's bank and loads the
//    incoming one's; then the engine's own slot 21. The previous view is finished by then: the job chain makes each view's RenderStartTask
//    wait for the previous view's ViewPostRender (static evidence; research_pool.md 3) / 4)).
//  - Any thread, the game's image creation (NoteCreation): while the setting is on and the scope output live, the creation stack tallied
//    (KeyOfStack: by its first two frames past the engine's own texture creation in the render range).
// RULES (the user's): heap data only -- R's vtable pointer (our copy of its class table) and the owners' bytes, never the image statics
// that hold S and P, never the game's tables; the engine's slot functions are called where the engine called them (no new game call);
// nothing is logged on the job threads (counters only; the Present thread logs every 10 s); no lock shared with the Present thread (our
// slot 21 serialises itself with a try-only flag: a call that finds it taken forwards without touching the banks -- the engine then
// rebuilds as it does without the feature).

namespace bpvr::featurebank {
namespace {

using namespace bpvr::game;

// ---- the engine (DX11 keys; HostAddr gives the running exe's address; checked by disassembly of both exes, 2026-12-30) ----
constexpr uintptr_t kRendererGlobal = 0x5A4FE08; // [ ] = the renderer; [ ]+0x10 = the render path R (prof.cpp; Vulkan factory vk+700BD0)
constexpr uintptr_t kRenderPathOff = 0x10;
constexpr uintptr_t kRTable = 0x45EE930;         // R's class table (vk+460BDD0): 26 slots; only R's factory and dtor reference it
constexpr int kCopySlots = 32;                   // copied: its 26 slots and 6 qwords past them, as they are (aermark / InstallO3Vtable)
constexpr int kBankSlot = 21;                    // +0xA8 (R, scene renderer [R+0xB58], [R+0xB48], [R+0xB50]) -> AL; Vulkan [R+0xBE0 / BD0 / BD8]
constexpr uintptr_t kBankSlotFn = 0x6C8E50;      // vk+707D70
struct CountedSlot
{
    int slot;
    uintptr_t fn;
    const char* what;
};
constexpr CountedSlot kCounted[] = {
    {5, 0x6C83F0, "slot 5 (+0x28, the view's size)"},                    // vk+707360; ViewPreRender GRB.exe+719850 / vk+707570
    {6, 0x714530, "slot 6 (+0x30, the serial per-view loop)"},           // vk+755DE0; expected never called in the job graph
    {9, 0x6E2F50, "slot 9 (+0x48, the view / output / scene renderer)"}, // vk+71AC40; ViewPreRender
    {17, 0x717B80, "slot 17 (+0x88, the per-view job chain)"},           // vk+759070
};
constexpr int kCountedN = static_cast<int>(sizeof(kCounted) / sizeof(kCounted[0]));
constexpr uintptr_t kRetRenderStart = 0x71CD4B;  // slot 21's return address in RenderStartTask GRB.exe+71CCF0 (vk+75D6A1)
constexpr uintptr_t kRetLoop = 0x71458C;         // ... in slot 6's serial loop (vk+755E3C)
constexpr uintptr_t kOceanHolder = 0x59B8158;    // the static 4-qword holder (getter GRB.exe+5E75E0 / vk+5EF5E0): [ ] = S (vk+6233AE8)
constexpr uintptr_t kParticleStatic = 0x5A4F290; // the particle object itself, in the image (getter GRB.exe+6493F0 / vk+68A5C0; vk+62DBB30)
constexpr uintptr_t kParticleHolderOff = 0x18;   // [ ] = P, a heap holder: +0x00 texture, +0x08 its wrapper (Ensure GRB.exe+6E3C70 / vk+71B000)
// R's fields: not the same in both builds (the Vulkan class is 0x80 longer: 0x21E0 against 0x2160 bytes)
uintptr_t LightTilesOff() { return IsVulkanHost() ? 0xBB8 : 0xB30; } // thunk GRB.exe+6C9360 / vk+7081C0 -> Ensure GRB.exe+724BA0 / vk+766D50
uintptr_t FroxelsOff() { return IsVulkanHost() ? 0xC78 : 0xBF8; }    // read in slot 21 at GRB.exe+6C92AE / vk+7080F0 -> Ensure +75D030 / vk+7909A0
uintptr_t RSize() { return IsVulkanHost() ? 0x21E0 : 0x2160; }
// The creation tally's render range: the per-view set-up code (the Ensures, slot 21, RenderStartTask, the Setup task, the target-set
// builder) -- the research's vk+690000..7A0000; in GRB.exe the same functions sit ~0x5000-0x43000 lower: GRB.exe+650000..75F000.
// CREATION STACKS IN DX11 (review round, 2026-12-30; the tally's job: name the owners of the images the banks don't cover yet). The
// DX11 range first ended at +770000, which takes in GRB.exe's D3D11 back end (the AMD ADL GPU queries at +75E1E0, the texture class and
// its creation chain below, the CreateTexture3D / CreateBuffer calls, the window-size read +76C5F0 whose Vulkan twin vk+2DD9C1 lies in
// the Vulkan back end, vk+2B0000..2E0000, outside the Vulkan range): every DX11 target then had f0 = +763DB7 and f1 = +7633BE / +763409,
// its owner the 4th frame, never recorded. Now it ends at +75F000: above the froxel Ensure +75D030 (the highest known owner), below the
// texture constructor +75F720. Checked on the dump: no caller of either constructor lies in [+75F000, +770000) but the back end's own
// wrapper +764830, so no owner is lost.
uint32_t RenderLo() { return IsVulkanHost() ? 0x690000u : 0x650000u; }
uint32_t RenderHi() { return IsVulkanHost() ? 0x7A0000u : 0x75F000u; }
const char* HostTag() { return IsVulkanHost() ? "vk" : "GRB.exe"; }
// The engine's own texture creation (review round, 2026-12-30): the generic functions between an owner and the API call, never an
// owner themselves. A creation stack is read from the first frame past the OUTERMOST frame inside one of them (the inner ones are
// cut with it), in the render range and for the fallback alike -- without the cut the fallback ("the first game frame", for owners
// outside the range) is always the API call's own site: GRB.exe+763DB7, or deep in vk+2C0D10's chain. RUNTIME_FUNCTION (.pdata)
// ranges of each exe (every chunk of a function; DX11 = Scylla\GRB_dump.exe), call sites checked by disassembly; direct callers by
// a scan of every E8 / E9 call:
struct RvaRange
{
    uint32_t lo, hi;
};
constexpr RvaRange kCreationChainDx[] = {
    {0x75F720, 0x75F865}, // the texture constructor (197 callers: the Ensures, e.g. +6A69E0 at +6A6B1B) -> +7632E0 at +75F83F
    {0x75F870, 0x75F9D8}, // its second overload (16 callers) -> +7632E0 at +75F9B3
    {0x7632E0, 0x7634AC}, // the creation dispatcher (called only by the two) -> +763BC0 at +7633B9 / +763404 (+764110: 3D, not counted)
    {0x763BC0, 0x763FA4}, // ID3D11Device::CreateTexture2D, call [r10+28h] at +763DB3: the only game call site the allocation watch shows
    {0x764830, 0x764B3E}, // a texture from a description + initial data (called at +6F7ABA, +70C17D) -> +75F870 at +764AC7
    {0x764B40, 0x764C9E}, // re-create, then CopySubresourceRegion (three chunks) -> +763BC0 at +764BD2
    {0x76E330, 0x76E501}, // twice the size: -> +764B40 at +76E3A9, then UpdateSubresource (three chunks; called at +72D94D)
    {0x7716E0, 0x7717B3}, // -> +764B40 at +77175E (three chunks; called at +72730B)
};
constexpr RvaRange kCreationChainVk[] = {
    {0x2B2540, 0x2B26CC}, // the texture constructor (198 callers) -> the dispatcher vk+2C0D10 at +2B2693
    {0x2B26D0, 0x2B2880}, // its second overload (16 callers) -> vk+2C0D10 at +2B2847
    {0x2C6100, 0x2C62BC}, // the dispatcher's only other caller (itself aside): -> vk+2C0D10 at +2C619A
};
bool InCreationChain(uint32_t rva)
{
    const bool vk = IsVulkanHost();
    const RvaRange* t = vk ? kCreationChainVk : kCreationChainDx;
    const size_t n = vk ? sizeof(kCreationChainVk) / sizeof(kCreationChainVk[0]) : sizeof(kCreationChainDx) / sizeof(kCreationChainDx[0]);
    for (size_t i = 0; i < n; ++i)
        if (rva >= t[i].lo && rva < t[i].hi)
            return true;
    return false;
}

// ---- the owners and their banked ranges (the same object offsets in both exes) ----
struct Range
{
    uint16_t off, len;
};
struct OwnerDef
{
    const char* name;
    const char* what;
    Range r[2];
    int n;
};
constexpr OwnerDef kOwners[] = {
    // OceanGBuffer Normal / FoamSSS / OpticalDepth + their wrappers, ClipDepthBeforeWater Tex / Surf, WaterClassificationDownscale X4 /
    // X16 (Ensures GRB.exe+6A8260 / 6A6450 / 6A8F20); DeferredOceanShadow, DeferredOceanDiffuse A / B / TempA / TempB (6A69E0 / 6A6640)
    {"S", "ocean view targets", {{0x00, 0x60}, {0xD8, 0x28}}, 2},
    {"L", "light tiles", {{0x28, 0x28}, {0, 0}}, 1},
    // the froxel dims; m_LightingLookupRGBA, m_FinalLightingLookup, m_DensityLookup, LightingCullMask
    {"C", "volumetric fog froxels", {{0x08, 0x0C}, {0x48, 0x20}}, 2},
    {"P", "low-res particles", {{0x00, 0x10}, {0, 0}}, 1},
};
constexpr int kOwnerN = static_cast<int>(sizeof(kOwners) / sizeof(kOwners[0]));
enum OwnerId
{
    kS = 0,
    kL = 1,
    kC = 2,
    kP = 3
};
constexpr int kMaxBytes = 0x88;
constexpr int BankBytes(const OwnerDef& d)
{
    int n = 0;
    for (int i = 0; i < d.n; ++i)
        n += d.r[i].len;
    return n;
}
constexpr int Extent(const OwnerDef& d)
{
    int e = 0;
    for (int i = 0; i < d.n; ++i)
        e = e > d.r[i].off + d.r[i].len ? e : d.r[i].off + d.r[i].len;
    return e;
}
static_assert(kOwnerN == 4 && BankBytes(kOwners[kS]) <= kMaxBytes && BankBytes(kOwners[kL]) <= kMaxBytes && BankBytes(kOwners[kC]) <= kMaxBytes &&
                  BankBytes(kOwners[kP]) <= kMaxBytes,
              "the banks' size");

enum Role : int
{
    kMain = 0, // everything that isn't our scope view (the eye view(s), menus, the loadout preview): the engine's own behaviour
    kScope = 1
};
const char* RoleName(int r) { return r == kScope ? "scope" : r == kMain ? "main" : "none yet"; }

// ---- memory ----
std::atomic<uintptr_t> g_imageLo{0}, g_imageHi{0};
// The exe's span from its PE header (Present thread, before anything else here runs).
void NoteImage()
{
    if (g_imageHi.load(std::memory_order_relaxed))
        return;
    const uintptr_t b = Base();
    int32_t lfanew = 0;
    uint32_t size = 0;
    if (!Read(b + 0x3C, &lfanew) || lfanew <= 0 || lfanew > 0x1000 || !Read(b + static_cast<uintptr_t>(lfanew) + 0x50, &size) || !size)
        size = 0x21000000u; // (both builds are below this)
    g_imageLo.store(b, std::memory_order_relaxed);
    g_imageHi.store(b + size, std::memory_order_relaxed);
}
bool InImage(uintptr_t p) { return p >= g_imageLo.load(std::memory_order_relaxed) && p < g_imageHi.load(std::memory_order_relaxed); }

// [p, p + n) committed read-write memory that is no image's: the engine's heap -- the only memory the banks ever write. Checked once per
// object (a VirtualQuery per region); junk is never followed (an SEH-caught guard-page fault would clear another thread's stack guard).
bool HeapObject(uintptr_t p, size_t n)
{
    if (p < 0x10000 || (p & 7) || InImage(p) || InImage(p + n - 1))
        return false;
    for (uintptr_t a = p; a < p + n;)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(reinterpret_cast<const void*>(a), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || mbi.Type == MEM_IMAGE ||
            (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
            return false;
        a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
}

bool Gather(uintptr_t p, const OwnerDef& d, uint8_t* out)
{
    int k = 0;
    for (int i = 0; i < d.n; ++i)
    {
        if (!ReadBytes(p + d.r[i].off, out + k, d.r[i].len))
            return false;
        k += d.r[i].len;
    }
    return true;
}
bool Scatter(uintptr_t p, const OwnerDef& d, const uint8_t* in)
{
    int k = 0;
    for (int i = 0; i < d.n; ++i)
    {
        if (!WriteBytes(p + d.r[i].off, in + k, d.r[i].len))
            return false;
        k += d.r[i].len;
    }
    return true;
}

// ---- the banks (our slot 21 only, under g_busy) ----
struct OwnerState
{
    uintptr_t ptr = 0;    // the object its banks belong to (0 = not resolved)
    bool ok = false;      // ptr is a heap object: written; otherwise left alone
    bool parked[2] = {};  // bank[role] holds that role's objects (never the live role's: an object is live or parked, never both)
    bool afterValid = false;
    uint8_t bank[2][kMaxBytes] = {};
    uint8_t after[kMaxBytes] = {}; // the live bytes our last call left: the engine's rebuilds since show as a difference
};
OwnerState g_own[kOwnerN];
int g_liveRole = -1;       // the role whose bytes are live (-1: none yet -- adopted at the next call)
uintptr_t g_bankR = 0;     // the render path the banks belong to
int g_dropSeen = 0;
std::atomic_flag g_busy = ATOMIC_FLAG_INIT;
uintptr_t g_addrHolder = 0, g_addrParticle = 0; // (Build, on the Present thread, before the install publishes our table)

// ---- what the Present thread reads (atomics; our slot 21 and the thunks write) ----
std::atomic<bool> g_want{false};   // the setting (Present)
std::atomic<int> g_dropReq{0};     // bumped by the Present thread when the device changed: every bank dropped at the next call
std::atomic<long long> g_calls{0}, g_toScope{0}, g_toMain{0}, g_overlap{0}, g_leakedSets{0}, g_drops{0}, g_failedWrites{0};
std::atomic<long long> g_rebuilt[kOwnerN] = {}, g_changes[kOwnerN] = {}, g_refusedOwner[kOwnerN] = {};
std::atomic<uintptr_t> g_ownerNow[kOwnerN] = {};
std::atomic<int> g_ownerOk[kOwnerN] = {};
std::atomic<int> g_liveRoleNow{-1};
std::atomic<int> g_parkedNow[2] = {};     // owners with a parked main / scope set (after our last call)
std::atomic<uintptr_t> g_uninstalled{0}; // R, when our slot 21 put the engine's table back (logged at the next Present)

// Slot 21's return addresses, exact (8 kinds).
struct RetTally
{
    std::atomic<uintptr_t> addr[8];
    std::atomic<long long> n[8];
    std::atomic<long long> other;
};
RetTally g_ret21;
void TallyReturn(uintptr_t a)
{
    for (int i = 0; i < 8; ++i)
    {
        uintptr_t cur = g_ret21.addr[i].load(std::memory_order_relaxed);
        if (!cur)
        {
            uintptr_t expected = 0;
            if (g_ret21.addr[i].compare_exchange_strong(expected, a, std::memory_order_relaxed))
                cur = a;
            else
                cur = expected;
        }
        if (cur == a)
        {
            g_ret21.n[i].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_ret21.other.fetch_add(1, std::memory_order_relaxed);
}

// One frame's scene renderers, in call order (the frame = the Present count when the call came).
struct SeqEntry
{
    std::atomic<uint64_t> frame;
    std::atomic<uintptr_t> sr;
    std::atomic<uint32_t> tid;
    std::atomic<int> role;
};
SeqEntry g_seq[64];
std::atomic<uint64_t> g_seqNext{0};
std::atomic<uint64_t> g_frameNo{0};
void NoteSequence(uintptr_t sr, int role)
{
    SeqEntry& e = g_seq[g_seqNext.fetch_add(1, std::memory_order_relaxed) & 63];
    e.frame.store(g_frameNo.load(std::memory_order_relaxed), std::memory_order_relaxed);
    e.sr.store(sr, std::memory_order_relaxed);
    e.tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    e.role.store(role, std::memory_order_relaxed);
}

// ---- the counting thunks (slots 5, 6, 9, 17: log only) ----
// Our own executable page (never the game's image), one 64-byte thunk per slot:
//   mov r10, rec; mov eax, 1; lock xadd [r10+8], rax; and eax, 63; mov r11, [rsp]; mov [r10+rax*8+0x10], r11; lock inc qword [r10];
//   jmp [rip+0]; dq engine's function
// rax, r10, r11 and the flags only (volatile, and never an argument in the Windows x64 convention), the stack untouched: the engine's
// function runs with its caller's arguments and return address exactly, whatever its signature (floats, stack arguments). The ring keeps
// the last 64 return addresses (samples); the count is exact.
struct alignas(64) ThunkRec
{
    volatile uint64_t count;    // +0x00
    volatile uint64_t next;     // +0x08: the ring's next index
    volatile uint64_t ring[64]; // +0x10
};
static_assert(offsetof(ThunkRec, next) == 8 && offsetof(ThunkRec, ring) == 0x10, "the thunk's offsets");
ThunkRec g_rec[kCountedN];
constexpr size_t kThunkStride = 64;
uint8_t* g_thunkPage = nullptr;

size_t EmitThunk(uint8_t* p, const ThunkRec* rec, uintptr_t target)
{
    size_t k = 0;
    const uint64_t r = reinterpret_cast<uint64_t>(rec);
    const uint64_t t = target;
    p[k++] = 0x49; // mov r10, imm64
    p[k++] = 0xBA;
    memcpy(p + k, &r, 8);
    k += 8;
    const uint8_t body[] = {
        0xB8, 0x01, 0x00, 0x00, 0x00,       // mov eax, 1
        0xF0, 0x49, 0x0F, 0xC1, 0x42, 0x08, // lock xadd [r10+8], rax
        0x83, 0xE0, 0x3F,                   // and eax, 63
        0x4C, 0x8B, 0x1C, 0x24,             // mov r11, [rsp]
        0x4D, 0x89, 0x5C, 0xC2, 0x10,       // mov [r10+rax*8+0x10], r11
        0xF0, 0x49, 0xFF, 0x02,             // lock inc qword ptr [r10]
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00, // jmp qword ptr [rip+0]
    };
    memcpy(p + k, body, sizeof(body));
    k += sizeof(body);
    memcpy(p + k, &t, 8);
    k += 8;
    return k;
}

// The thunks for kCounted (orig = the engine's functions), made once (Build). False: no page (the slots keep the engine's functions,
// uncounted; the page is given back -- never left writable or half made).
bool MakeThunks(const uintptr_t (&orig)[kCountedN], uintptr_t (&out)[kCountedN])
{
    uint8_t* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!page)
        return false;
    bool ok = true;
    for (int i = 0; i < kCountedN && ok; ++i)
        ok = EmitThunk(page + i * kThunkStride, &g_rec[i], orig[i]) <= kThunkStride;
    DWORD old = 0;
    if (!ok || !VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old))
    {
        VirtualFree(page, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 4096);
    g_thunkPage = page;
    for (int i = 0; i < kCountedN; ++i)
        out[i] = reinterpret_cast<uintptr_t>(g_thunkPage + i * kThunkStride);
    return true;
}

// ---- the bank switch ----
const uint8_t kZeros[kMaxBytes] = {};

bool AnyParked(int role)
{
    for (const OwnerState& s : g_own)
        if (s.parked[role])
            return true;
    return false;
}

// Every bank forgotten (the parked objects left where they are: never swapped back -- a new render path or device would get stale
// objects). Counted per owner that had a parked set.
void DropAll()
{
    for (OwnerState& s : g_own)
    {
        if (s.parked[kMain] || s.parked[kScope])
            g_leakedSets.fetch_add(1, std::memory_order_relaxed);
        s = OwnerState{};
    }
    g_liveRole = -1;
    g_drops.fetch_add(1, std::memory_order_relaxed);
}

// The owner is another object now (or the first time): its banks dropped (old bytes are never written into a new object); its live
// bytes are the live role's from here on.
void OwnerChanged(int o, uintptr_t p)
{
    OwnerState& s = g_own[o];
    if (s.ptr)
    {
        g_changes[o].fetch_add(1, std::memory_order_relaxed);
        if (s.parked[kMain] || s.parked[kScope])
            g_leakedSets.fetch_add(1, std::memory_order_relaxed);
    }
    s = OwnerState{};
    s.ptr = p;
    s.ok = p && HeapObject(p, static_cast<size_t>(Extent(kOwners[o])));
    if (p && !s.ok)
        g_refusedOwner[o].fetch_add(1, std::memory_order_relaxed);
    g_ownerNow[o].store(p, std::memory_order_relaxed);
    g_ownerOk[o].store(s.ok ? 1 : 0, std::memory_order_relaxed);
}

// An owner whose bytes can't be read or written any more: never touched again until it is another object (its parked set left).
void OwnerLost(int o)
{
    OwnerState& s = g_own[o];
    if (s.parked[kMain] || s.parked[kScope])
        g_leakedSets.fetch_add(1, std::memory_order_relaxed);
    s.ok = false;
    s.parked[kMain] = s.parked[kScope] = false;
    s.afterValid = false;
    g_refusedOwner[o].fetch_add(1, std::memory_order_relaxed);
    g_ownerOk[o].store(0, std::memory_order_relaxed);
}

// SAVE THE OUTGOING ROLE'S LIVE BYTES, LOAD THE INCOMING ROLE'S (research_pool.md's correction: an exchange with the incoming bank
// would mislabel the banks after the first round trip). A role with no bank yet gets zeros: every Ensure takes its null path and makes
// that role's objects at its size -- the state the engine itself starts in.
void Swap(int from, int to)
{
    for (int o = 0; o < kOwnerN; ++o)
    {
        OwnerState& s = g_own[o];
        if (!s.ok)
            continue;
        const OwnerDef& d = kOwners[o];
        uint8_t live[kMaxBytes];
        if (!Gather(s.ptr, d, live))
        {
            OwnerLost(o);
            continue;
        }
        if (!Scatter(s.ptr, d, s.parked[to] ? s.bank[to] : kZeros))
        {
            Scatter(s.ptr, d, live); // (what was there, as far as it goes)
            g_failedWrites.fetch_add(1, std::memory_order_relaxed);
            OwnerLost(o);
            continue;
        }
        memcpy(s.bank[from], live, static_cast<size_t>(BankBytes(d)));
        s.parked[from] = true;
        s.parked[to] = false;
    }
    g_liveRole = to;
    (to == kScope ? g_toScope : g_toMain).fetch_add(1, std::memory_order_relaxed);
}

bool CasVtable(uintptr_t r, uintptr_t from, uintptr_t to)
{
    __try
    {
        return InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(r), reinterpret_cast<PVOID>(to), reinterpret_cast<PVOID>(from)) ==
               reinterpret_cast<PVOID>(from);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

uintptr_t g_tableAddr = 0;                         // the engine's table (HostAddr(kRTable))
uintptr_t g_table[1 + kCopySlots] = {};            // as read: [0] the qword before it (a code pointer here, not RTTI), [1..] the slots
alignas(16) uintptr_t g_copy[1 + kCopySlots] = {}; // ours: R+0 = &g_copy[1]; never freed
uintptr_t CopyAddr() { return reinterpret_cast<uintptr_t>(&g_copy[1]); }

void BankStep(uintptr_t r, int role)
{
    const bool want = g_want.load(std::memory_order_relaxed);
    const int drop = g_dropReq.load(std::memory_order_relaxed);
    if (drop != g_dropSeen)
    {
        g_dropSeen = drop;
        DropAll(); // (the device changed)
    }
    if (r != g_bankR)
    {
        if (g_bankR)
            DropAll(); // (another render path: its owners are other objects)
        g_bankR = r;
    }
    // The owners now: an owner that is another object loses its banks.
    uintptr_t now[kOwnerN] = {};
    Read(g_addrHolder, &now[kS]);
    Read(r + LightTilesOff(), &now[kL]);
    Read(r + FroxelsOff(), &now[kC]);
    Read(g_addrParticle + kParticleHolderOff, &now[kP]);
    for (int o = 0; o < kOwnerN; ++o)
        if (now[o] != g_own[o].ptr)
            OwnerChanged(o, now[o]);
    // PHASE 0: the engine's rebuilds since our last call (between two views), before anything is swapped.
    for (int o = 0; o < kOwnerN; ++o)
    {
        OwnerState& s = g_own[o];
        if (!s.ok || !s.afterValid)
            continue;
        uint8_t live[kMaxBytes];
        if (Gather(s.ptr, kOwners[o], live) && memcmp(live, s.after, static_cast<size_t>(BankBytes(kOwners[o]))) != 0)
            g_rebuilt[o].fetch_add(1, std::memory_order_relaxed);
    }
    // The live role, adopted at the first call (or after a drop): the main view's -- it renders last in every frame (off-screen outputs
    // first), so between two frames the live bytes are its own; a parked main set would say the scope's are live instead. Installed
    // mid-frame, after the scope view, the guess is wrong once and costs one rebuild (every Ensure checks the size). (research_pool.md B
    // adopts the first call's role -- the scope view's, first in a frame: one needless rebuild at every install.)
    if (g_liveRole < 0)
        g_liveRole = AnyParked(kMain) ? kScope : kMain;
    // The switch. Off: only back to the main bank (then the uninstall below).
    if (role != g_liveRole && (want || role == kMain))
        Swap(g_liveRole, role);
    int parked[2] = {};
    for (int o = 0; o < kOwnerN; ++o)
    {
        OwnerState& s = g_own[o];
        s.afterValid = s.ok && Gather(s.ptr, kOwners[o], s.after);
        parked[kMain] += s.parked[kMain] ? 1 : 0;
        parked[kScope] += s.parked[kScope] ? 1 : 0;
    }
    g_liveRoleNow.store(g_liveRole, std::memory_order_relaxed);
    g_parkedNow[kMain].store(parked[kMain], std::memory_order_relaxed);
    g_parkedNow[kScope].store(parked[kScope], std::memory_order_relaxed);
    // OFF: the engine's table back, right after the main bank is live again (only the small scope bank stays parked).
    if (!want && !AnyParked(kMain) && CasVtable(r, CopyAddr(), g_tableAddr))
        g_uninstalled.store(r, std::memory_order_relaxed);
}

using Slot21Fn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
Slot21Fn g_orig21 = nullptr;

// R's slot 21 in our copy: (R, the view's scene renderer, [R+0xB48], [R+0xB50]); the full RAX of the engine's function back (its
// callers test AL). The banks first, then the engine's own call -- its froxel Ensure and the Setup task's Ensures see this view's bank.
uintptr_t BankSlot21(uintptr_t r, uintptr_t sr, uintptr_t a3, uintptr_t a4)
{
    TallyReturn(reinterpret_cast<uintptr_t>(_ReturnAddress()));
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const uintptr_t scopeSr = scoperender::SceneRenderer();
    const int role = sr && sr == scopeSr ? kScope : kMain;
    NoteSequence(sr, role);
    if (!g_busy.test_and_set(std::memory_order_acquire))
    {
        BankStep(r, role);
        g_busy.clear(std::memory_order_release);
    }
    else
        g_overlap.fetch_add(1, std::memory_order_relaxed);
    return g_orig21(r, sr, a3, a4);
}

// ---- the install (Present thread) ----
int g_built = 0;          // 0 not yet, 1 built, -1 refused for the session (this exe's table isn't the analysed one)
char g_refusal[128] = "";
long long g_installs = 0;

void Refuse(const char* why)
{
    g_built = -1;
    snprintf(g_refusal, sizeof(g_refusal), "%s", why);
    BPVR_ERROR("feature banks: NOT installed -- %s: the feature is off for this session (nothing was written)", why);
}

// Our table: the engine's, read and checked slot by slot against this build's addresses; slot 21 ours, slots 5 / 6 / 9 / 17 counted.
bool Build()
{
    g_tableAddr = HostAddr(kRTable);
    g_addrHolder = HostAddr(kOceanHolder);
    g_addrParticle = HostAddr(kParticleStatic);
    if (!g_tableAddr || !g_addrHolder || !g_addrParticle)
    {
        Refuse("an address it needs has no counterpart in this exe (the address table)");
        return false;
    }
    if (!ReadBytes(g_tableAddr - 8, g_table, sizeof(g_table)))
    {
        Refuse("the render path's class table can't be read");
        return false;
    }
    char why[128];
    const uintptr_t b = Base();
    const auto check = [&](int slot, uintptr_t fn) {
        const uintptr_t want = HostAddr(fn), have = g_table[1 + slot];
        if (want && have == want)
            return true;
        snprintf(why, sizeof(why), "R's table slot %d holds %s+%llX, this build's is %s+%llX", slot, HostTag(),
                 static_cast<unsigned long long>(have - b), HostTag(), static_cast<unsigned long long>(want - b));
        return false;
    };
    if (!check(kBankSlot, kBankSlotFn))
    {
        Refuse(why);
        return false;
    }
    for (const CountedSlot& c : kCounted)
        if (!check(c.slot, c.fn))
        {
            Refuse(why);
            return false;
        }
    memcpy(g_copy, g_table, sizeof(g_copy));
    g_orig21 = reinterpret_cast<Slot21Fn>(g_table[1 + kBankSlot]);
    g_copy[1 + kBankSlot] = reinterpret_cast<uintptr_t>(&BankSlot21);
    uintptr_t orig[kCountedN] = {}, thunks[kCountedN] = {};
    for (int i = 0; i < kCountedN; ++i)
        orig[i] = g_table[1 + kCounted[i].slot];
    if (MakeThunks(orig, thunks))
    {
        for (int i = 0; i < kCountedN; ++i)
            g_copy[1 + kCounted[i].slot] = thunks[i];
    }
    else
        BPVR_ERROR("feature banks: no executable page for the counting thunks (error %lu) -- slots 5 / 6 / 9 / 17 not counted, the banks "
                   "work without them",
                   GetLastError());
    g_built = 1;
    return true;
}

// The render path now (a changed one checked once: a heap object of R's size; one that fails is not asked again).
uintptr_t CurrentR()
{
    static uintptr_t checked = 0, failed = 0;
    static int lines = 0;
    uintptr_t renderer = 0, r = 0;
    const uintptr_t g = HostAddr(kRendererGlobal);
    if (!g || !Read(g, &renderer) || renderer < 0x10000 || !Read(renderer + kRenderPathOff, &r) || r < 0x10000 || r == failed)
        return 0;
    if (r != checked)
    {
        if (!HeapObject(r, static_cast<size_t>(RSize())))
        {
            failed = r;
            if (lines++ < 20)
                BPVR_LOG("feature banks: the render path [renderer %p + 0x10] = %p isn't a heap object of %llu bytes: left alone",
                         reinterpret_cast<void*>(renderer), reinterpret_cast<void*>(r), static_cast<unsigned long long>(RSize()));
            return 0;
        }
        if (lines++ < 20)
            BPVR_LOG("feature banks: the render path R is %p (renderer %p)%s", reinterpret_cast<void*>(r), reinterpret_cast<void*>(renderer),
                     checked ? " -- a new one: its banks start again (the old ones are dropped at its first slot-21 call)" : "");
        checked = r;
    }
    return r;
}

void TryInstall(uintptr_t r, uintptr_t vt)
{
    static unsigned long long nextComplaint = 0;
    if (g_built == 0 && !Build())
        return;
    if (g_built < 0)
        return;
    if (vt != g_tableAddr)
    {
        const unsigned long long now = GetTickCount64();
        if (now >= nextComplaint)
        {
            nextComplaint = now + 10000;
            BPVR_LOG("feature banks: R %p's vtable is %p -- neither the engine's (%p) nor ours: not installed (10 s lines while this lasts)",
                     reinterpret_cast<void*>(r), reinterpret_cast<void*>(vt), reinterpret_cast<void*>(g_tableAddr));
        }
        return;
    }
    if (!CasVtable(r, vt, CopyAddr()))
        return; // (changed under us: tried again next Present)
    ++g_installs;
    uintptr_t own[kOwnerN] = {};
    Read(g_addrHolder, &own[kS]);
    Read(r + LightTilesOff(), &own[kL]);
    Read(r + FroxelsOff(), &own[kC]);
    Read(g_addrParticle + kParticleHolderOff, &own[kP]);
    BPVR_LOG("feature banks: installed (%lld) -- R %p's vtable %p -> our copy %p: slot 21 (+0xA8, %s+%llX) switches the scope view's banks of "
             "S %p (%s), L %p (%s), C %p (%s), P %p (%s); %s counted (log only); live bank %s",
             g_installs, reinterpret_cast<void*>(r), reinterpret_cast<void*>(g_tableAddr), reinterpret_cast<void*>(CopyAddr()), HostTag(),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_orig21) - Base()), reinterpret_cast<void*>(own[kS]), kOwners[kS].what,
             reinterpret_cast<void*>(own[kL]), kOwners[kL].what, reinterpret_cast<void*>(own[kC]), kOwners[kC].what, reinterpret_cast<void*>(own[kP]),
             kOwners[kP].what, g_thunkPage ? "slots 5 / 6 / 9 / 17" : "no other slot", RoleName(g_liveRoleNow.load(std::memory_order_relaxed)));
}

// ---- the creation tally (any thread) ----
std::atomic<bool> g_tallyOn{false};
std::atomic<long long> g_made{0}, g_captured{0}, g_notCaptured{0};
constexpr long long kMaxCaptures = 4000; // a 10 s window's stacks (~10-30 us each): a sample names the owners
struct TallyEntry
{
    uint32_t w, h, d, fmt, usage;
    uint32_t f0, f1; // (StackKey) the first two frames in the render range (RVAs); else the first two game frames (inRange false)
    bool inRange;
    long long n;
};
std::mutex g_tallyMutex;
TallyEntry g_tally[128];
int g_tallyN = 0;
long long g_tallyOver = 0;

// A creation stack's key (review round, 2026-12-30; a function of the frames alone): the frames up to the outermost one inside the
// engine's own texture creation (kCreationChainDx / Vk) cut off; then the first two game frames in the render range -- or, when none
// is in it, the first two game frames (marked * in the log). Frames outside the game's image (ours, the system DLLs) never count.
struct StackKey
{
    uint32_t f0, f1;
    bool inRange;
};
StackKey KeyOfStack(void* const* frames, int n)
{
    const uintptr_t base = Base();
    int start = 0;
    for (int i = 0; i < n; ++i)
    {
        const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
        if (InImage(a) && InCreationChain(static_cast<uint32_t>(a - base)))
            start = i + 1;
    }
    const uint32_t lo = RenderLo(), hi = RenderHi();
    StackKey k = {0, 0, false};
    uint32_t g0 = 0, g1 = 0;
    for (int i = start; i < n && !k.f1; ++i)
    {
        const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
        if (!InImage(a))
            continue;
        const uint32_t rva = static_cast<uint32_t>(a - base);
        if (!g0)
            g0 = rva;
        else if (!g1)
            g1 = rva;
        if (rva >= lo && rva < hi)
        {
            if (!k.f0)
                k.f0 = rva;
            else
                k.f1 = rva;
        }
    }
    k.inRange = k.f0 != 0;
    if (!k.inRange)
    {
        k.f0 = g0;
        k.f1 = g1;
    }
    return k;
}

// ---- the Present thread's lines ----
void Where(uintptr_t a, char* out, size_t n)
{
    if (!InImage(a))
    {
        snprintf(out, n, "%p", reinterpret_cast<void*>(a));
        return;
    }
    const uintptr_t rva = a - Base();
    const char* name = rva == HostRva(kRetRenderStart) ? " RenderStartTask" : rva == HostRva(kRetLoop) ? " slot 6's loop" : "";
    snprintf(out, n, "%s+%llX%s", HostTag(), static_cast<unsigned long long>(rva), name);
}

// slot 21's return addresses since the last line
void ReturnsText(char* out, size_t n)
{
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < 8; ++i)
    {
        const uintptr_t a = g_ret21.addr[i].load(std::memory_order_relaxed);
        const long long c = g_ret21.n[i].exchange(0, std::memory_order_relaxed);
        if (!a || !c || used >= n)
            continue;
        char where[64];
        Where(a, where, sizeof(where));
        used += static_cast<size_t>(snprintf(out + used, n - used, "%s%s x%lld", used ? ", " : "", where, c));
    }
    const long long other = g_ret21.other.exchange(0, std::memory_order_relaxed);
    if (other && used < n)
        snprintf(out + used, n - used, "%s%lld from elsewhere", used ? ", " : "", other);
}

// a counted slot's calls since the last line and the return addresses among its last 64
uint64_t g_recSeen[kCountedN] = {}, g_recCountSeen[kCountedN] = {};
void ThunkText(int i, char* out, size_t n)
{
    const uint64_t count = g_rec[i].count, next = g_rec[i].next;
    const uint64_t from = std::max(g_recSeen[i], next > 64 ? next - 64 : 0);
    uintptr_t a[4] = {};
    long long c[4] = {};
    long long other = 0;
    for (uint64_t k = from; k < next; ++k)
    {
        const uintptr_t v = static_cast<uintptr_t>(g_rec[i].ring[k & 63]);
        int j = 0;
        while (j < 4 && a[j] && a[j] != v)
            ++j;
        if (j == 4)
        {
            ++other;
            continue;
        }
        a[j] = v;
        ++c[j];
    }
    const unsigned long long calls = static_cast<unsigned long long>(count - g_recCountSeen[i]);
    g_recSeen[i] = next;
    g_recCountSeen[i] = count;
    size_t used = static_cast<size_t>(snprintf(out, n, "%s %llu", kCounted[i].what, calls));
    for (int j = 0; j < 4 && a[j] && used < n; ++j)
    {
        char where[64];
        Where(a[j], where, sizeof(where));
        used += static_cast<size_t>(snprintf(out + used, n - used, "%s%s x%lld", j ? ", " : " [returns, the last 64: ", where, c[j]));
    }
    if (a[0] && used < n)
        snprintf(out + used, n - used, "%s]", other ? ", others" : "");
}

// one frame's scene renderers in call order (the newest complete frame among the last 64 calls)
void SequenceText(char* out, size_t n)
{
    uint64_t newest = 0;
    for (const SeqEntry& e : g_seq)
        newest = std::max(newest, e.frame.load(std::memory_order_relaxed));
    const uint64_t next = g_seqNext.load(std::memory_order_relaxed);
    const uint64_t from = next > 64 ? next - 64 : 0;
    size_t used = 0;
    out[0] = '\0';
    for (int pass = 0; pass < 2 && !used; ++pass)
    {
        const uint64_t frame = newest - (pass == 0 ? 1 : 0); // (the one before the newest: complete)
        for (uint64_t k = from; k < next && used < n; ++k)
        {
            const SeqEntry& e = g_seq[k & 63];
            if (e.frame.load(std::memory_order_relaxed) != frame)
                continue;
            used += static_cast<size_t>(snprintf(out + used, n - used, "%s%s %p (thread %u)", used ? ", " : "",
                                                 RoleName(e.role.load(std::memory_order_relaxed)),
                                                 reinterpret_cast<void*>(e.sr.load(std::memory_order_relaxed)), e.tid.load(std::memory_order_relaxed)));
        }
    }
    if (!used)
        snprintf(out, n, "none");
}

long long g_swapsLast10s = 0;

void LogTenSeconds(uintptr_t r, bool installed, bool want)
{
    static unsigned long long next = 0;
    static int lines = 0;
    const unsigned long long now = GetTickCount64();
    if (!next)
        next = now + 10000;
    if (now < next)
        return;
    next = now + 10000;
    const long long calls = g_calls.exchange(0), toScope = g_toScope.exchange(0), toMain = g_toMain.exchange(0), overlap = g_overlap.exchange(0);
    long long rebuilt[kOwnerN];
    for (int o = 0; o < kOwnerN; ++o)
        rebuilt[o] = g_rebuilt[o].exchange(0);
    g_swapsLast10s = toScope + toMain;
    char returns[256], seq[512], slots[kCountedN][192];
    ReturnsText(returns, sizeof(returns));
    for (int i = 0; i < kCountedN; ++i)
        ThunkText(i, slots[i], sizeof(slots[i]));
    if (!installed && !calls)
        return;
    if (lines++ >= 300)
        return;
    SequenceText(seq, sizeof(seq));
    BPVR_LOG("feature banks (10 s): %s; slot 21 %lld call(s)%s%s%s; switches to the scope bank %lld / to the main bank %lld, %lld overlapping "
             "call(s) left alone; the engine rebuilt between two calls: S %lld, L %lld, C %lld, P %lld; live bank %s, parked sets main %d / scope "
             "%d; so far: bank drops %lld, parked sets left behind %lld, failed writes %lld",
             installed ? (want ? "installed" : "installed, leaving at the next main view") : "not installed", calls, returns[0] ? " [returns: " : "",
             returns, returns[0] ? "]" : "", toScope, toMain, overlap, rebuilt[kS], rebuilt[kL], rebuilt[kC], rebuilt[kP],
             RoleName(g_liveRoleNow.load(std::memory_order_relaxed)), g_parkedNow[kMain].load(std::memory_order_relaxed),
             g_parkedNow[kScope].load(std::memory_order_relaxed), g_drops.load(), g_leakedSets.load(), g_failedWrites.load());
    BPVR_LOG("feature banks (10 s): %s; %s; %s; %s -- one frame's views: %s; the scope view's scene renderer %p; R %p", slots[0], slots[1], slots[2],
             slots[3], seq, reinterpret_cast<void*>(scoperender::SceneRenderer()), reinterpret_cast<void*>(r));
}

// Owner changes and refusals (as they come; 40 lines a session).
void LogOwners()
{
    static uintptr_t logged[kOwnerN] = {};
    static int loggedOk[kOwnerN] = {};
    static long long refusedSeen[kOwnerN] = {};
    static int lines = 0;
    for (int o = 0; o < kOwnerN; ++o)
    {
        const uintptr_t p = g_ownerNow[o].load(std::memory_order_relaxed);
        const int ok = g_ownerOk[o].load(std::memory_order_relaxed);
        const long long refused = g_refusedOwner[o].load(std::memory_order_relaxed);
        if (p == logged[o] && ok == loggedOk[o] && refused == refusedSeen[o])
            continue;
        if (lines++ < 40)
        {
            if (p && !ok)
                BPVR_ERROR("feature banks: owner %s (%s) %p refused -- not a heap object of %d bytes, or its bytes couldn't be read / written: "
                           "never written (%lld refusal(s))",
                           kOwners[o].name, kOwners[o].what, reinterpret_cast<void*>(p), Extent(kOwners[o]), refused);
            else if (!logged[o])
                BPVR_LOG("feature banks: owner %s (%s) is %p%s", kOwners[o].name, kOwners[o].what, reinterpret_cast<void*>(p),
                         p ? " (a heap object: banked)" : " -- none: nothing to bank");
            else
                BPVR_LOG("feature banks: owner %s (%s) %p -> %p -- another object: its banks dropped (a parked set is left to the old one)",
                         kOwners[o].name, kOwners[o].what, reinterpret_cast<void*>(logged[o]), reinterpret_cast<void*>(p));
        }
        logged[o] = p;
        loggedOk[o] = ok;
        refusedSeen[o] = refused;
    }
}

void LogTally()
{
    static unsigned long long next = 0;
    static int lines = 0;
    const unsigned long long now = GetTickCount64();
    if (!next)
        next = now + 10000;
    if (now < next)
        return;
    next = now + 10000;
    const long long made = g_made.exchange(0), notCaptured = g_notCaptured.exchange(0), captured = g_captured.exchange(0) - notCaptured;
    TallyEntry top[128];
    int n = 0;
    long long over = 0;
    {
        std::lock_guard<std::mutex> lock(g_tallyMutex);
        n = g_tallyN;
        memcpy(top, g_tally, sizeof(TallyEntry) * static_cast<size_t>(n));
        over = g_tallyOver;
        g_tallyN = 0;
        g_tallyOver = 0;
    }
    if (!made || lines >= 120)
        return;
    std::sort(top, top + n, [](const TallyEntry& a, const TallyEntry& b) { return a.n > b.n; });
    ++lines;
    BPVR_LOG("creation stacks (10 s, the scope output live): %lld image(s) made, %lld stack(s) taken, %lld not (the cap), %d kind(s) (%lld past "
             "the table); by the first two frames past the engine's texture creation in the render range %s+%X..%X (else the first two game "
             "frames, marked *):",
             made, captured, notCaptured, n, over, HostTag(), RenderLo(), RenderHi());
    const int shown = std::min(n, 24);
    for (int i = 0; i < shown; i += 6)
    {
        char text[1600];
        size_t used = 0;
        text[0] = '\0';
        for (int j = i; j < shown && j < i + 6 && used < sizeof(text); ++j)
        {
            const TallyEntry& e = top[j];
            char caller[48] = "";
            if (e.f1)
                snprintf(caller, sizeof(caller), " < %s+%X", HostTag(), e.f1);
            used += static_cast<size_t>(snprintf(text + used, sizeof(text) - used, "%s%ux%ux%u fmt %u usage 0x%X x%lld at %s%s+%X%s", j > i ? "; " : "",
                                                 e.w, e.h, e.d, e.fmt, e.usage, e.n, e.inRange ? "" : "*", HostTag(), e.f0, caller));
        }
        BPVR_LOG("creation stacks: %s", text);
    }
}

} // namespace

void NoteCreation(uint32_t width, uint32_t height, uint32_t depthOrLayers, uint32_t format, uint32_t usage)
{
    if (!g_tallyOn.load(std::memory_order_relaxed))
        return;
    g_made.fetch_add(1, std::memory_order_relaxed);
    if (g_captured.fetch_add(1, std::memory_order_relaxed) >= kMaxCaptures)
    {
        g_notCaptured.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    void* frames[24] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    const StackKey key = KeyOfStack(frames, n);
    const uint32_t f0 = key.f0, f1 = key.f1;
    const bool inRange = key.inRange;
    std::lock_guard<std::mutex> lock(g_tallyMutex);
    for (int i = 0; i < g_tallyN; ++i)
    {
        TallyEntry& e = g_tally[i];
        if (e.w == width && e.h == height && e.d == depthOrLayers && e.fmt == format && e.usage == usage && e.f0 == f0 && e.f1 == f1)
        {
            ++e.n;
            return;
        }
    }
    if (g_tallyN >= static_cast<int>(sizeof(g_tally) / sizeof(g_tally[0])))
    {
        ++g_tallyOver;
        return;
    }
    g_tally[g_tallyN++] = TallyEntry{width, height, depthOrLayers, format, usage, f0, f1, inRange, 1};
}

void Frame(uintptr_t deviceId)
{
    NoteImage();
    g_frameNo.fetch_add(1, std::memory_order_relaxed);
    const bool want = settings::kScopeRenderFeatureBanks;
    g_want.store(want, std::memory_order_relaxed);
    static uintptr_t lastDevice = 0;
    if (deviceId)
    {
        if (lastDevice && deviceId != lastDevice)
        {
            g_dropReq.fetch_add(1, std::memory_order_relaxed);
            BPVR_LOG("feature banks: the game's device changed (%p -> %p): every bank is dropped at the next slot-21 call (the parked objects "
                     "belonged to the old device: left alone, never swapped back)",
                     reinterpret_cast<void*>(lastDevice), reinterpret_cast<void*>(deviceId));
        }
        lastDevice = deviceId;
    }
    // (the creation tally: the setting on and the scope output live)
    g_tallyOn.store(want && scoperender::LiveSize() > 0, std::memory_order_relaxed);
    if (!want && !g_installs)
    {
        // (never installed this session: nothing written, nothing to watch -- no read of the engine's objects at all)
        if (strcmp(settings::gFeatureBankNote, "off") != 0)
            snprintf(settings::gFeatureBankNote, sizeof(settings::gFeatureBankNote), "off");
        return;
    }
    if (const uintptr_t u = g_uninstalled.exchange(0))
        BPVR_LOG("feature banks: uninstalled (the setting is off) by our slot 21 with the main bank live -- R %p has the engine's vtable %p "
                 "again; %d owner(s) keep a parked scope set for the session (used again if the setting comes back on), %d a parked main set",
                 reinterpret_cast<void*>(u), reinterpret_cast<void*>(g_tableAddr), g_parkedNow[kScope].load(std::memory_order_relaxed),
                 g_parkedNow[kMain].load(std::memory_order_relaxed));
    const uintptr_t r = CurrentR();
    uintptr_t vt = 0;
    const bool readable = r && Read(r, &vt);
    if (want && readable && vt != CopyAddr() && g_built >= 0)
    {
        TryInstall(r, vt);
        Read(r, &vt);
    }
    const bool installed = readable && vt == CopyAddr();
    LogOwners();
    LogTenSeconds(r, installed, want);
    LogTally();
    // (the dashboard row's note)
    if (want && g_built < 0)
        snprintf(settings::gFeatureBankNote, sizeof(settings::gFeatureBankNote), "refused: %s", g_refusal);
    else if (want && installed)
        snprintf(settings::gFeatureBankNote, sizeof(settings::gFeatureBankNote), "on: %lld switch(es) / 10 s, live bank %s", g_swapsLast10s,
                 RoleName(g_liveRoleNow.load(std::memory_order_relaxed)));
    else if (want)
        snprintf(settings::gFeatureBankNote, sizeof(settings::gFeatureBankNote), "on: waiting for the render path");
    else if (installed)
        snprintf(settings::gFeatureBankNote, sizeof(settings::gFeatureBankNote), "off: leaves at the next main view");
    else
        snprintf(settings::gFeatureBankNote, sizeof(settings::gFeatureBankNote), "off");
}

} // namespace bpvr::featurebank
