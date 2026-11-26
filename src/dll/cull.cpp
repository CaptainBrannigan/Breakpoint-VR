#include "cull.h"

#include "game.h"
#include "log.h"
#include "settings.h"

#include <windows.h>

#include <atomic>
#include <thread>

// GPU OCCLUSION SWITCH (2026-11-25, branch gpu-occlusion-and-draw-walker; untested live).
// The game's GPU culling (compute shaders from shadercontainer_engine_win64_f.dll) tests instance / cluster boxes
// against a Hi-Z depth buffer (cb_g_HZB), clamping boxes outside it to its edge. With stereo that buffer belongs to
// another eye: in two-view mode 2 the left view's, so the right eye's outer band was culled; in alternating eye the
// previous frame's, which is always the other eye, so static props on and around the terrain (rocks, cliffs, ferns,
// vines) popped every frame, even up close. The game registers every culling shader next to a no-occlusion twin in
// one shader table (GRB.exe+79CE70 fills the pointer array at [shaderManager+0x44]):
//   ClusterCulling 0x25 -> NoOcclusion 0x26, ClusterCullingNoTriangleCulling 0x28 -> NoOcclusionNoTriangleCulling
//   0x27, ClusteredInstanceCulling 0x2B -> NoOcclusion 0x2D, ClusteredInstanceCullingNoClusters 0x2C ->
//   NoOcclusionNoClusters 0x2E, IndexedInstanceCulling 0xE8 -> NoOcclusion 0xE9.
// With kGpuOcclusion off, while stereo runs each occlusion slot points at its twin (a data pointer, no code patched),
// and the game's pointer goes back when stereo stops or the setting is on again. The table is found once: a
// background scan for compute-shader objects (vtable GRB.exe+4580680, bytecode size at +0x18) of
// ClusteredInstanceCulling's size, then for the table slot pointing at one, checked by all ten slots' sizes.

namespace bpvr::cull {
namespace {

using namespace bpvr::game;

constexpr uintptr_t kShaderVtable = 0x4580680; // compute shader object (0x38 bytes)
struct Pair
{
    int slot, twin;
    unsigned slotSize, twinSize;
};
constexpr Pair kPairs[] = {
    {0x25, 0x26, 12688, 9744},
    {0x28, 0x27, 8236, 5252},
    {0x2B, 0x2D, 9548, 6220},
    {0x2C, 0x2E, 8568, 5276},
    {0xE8, 0xE9, 6644, 3776},
};
constexpr int kPairCount = sizeof(kPairs) / sizeof(kPairs[0]);
constexpr int kKey = 2; // ClusteredInstanceCulling: the size the first scan looks for

std::atomic<uintptr_t> g_table{0};
std::atomic<bool> g_scanning{false};
bool g_scanned = false;
uintptr_t g_original[kPairCount] = {};
bool g_swapped = false;

bool ShaderOfSize(uintptr_t object, unsigned size)
{
    uintptr_t vt = 0;
    unsigned s = 0;
    return object && Read(object, &vt) && vt == Base() + kShaderVtable && Read(object + 0x18, &s) && s == size;
}

bool TableChecks(uintptr_t table)
{
    for (const Pair& p : kPairs)
    {
        uintptr_t a = 0, b = 0;
        if (!Read(table + p.slot * 8, &a) || !Read(table + p.twin * 8, &b) || !ShaderOfSize(a, p.slotSize) || !ShaderOfSize(b, p.twinSize))
            return false;
    }
    return true;
}

// Committed read-write private memory: pass 0 collects objects (vtable, size), pass 1 the slots pointing at them.
int ScanRegions(int pass, const uintptr_t* targets, int targetCount, uintptr_t* found, int maxFound)
{
    const uintptr_t vt = Base() + kShaderVtable;
    int count = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; a < 0x7FFFFFFF0000ull && count < maxFound;)
    {
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)))
            break;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        const DWORD prot = mbi.Protect & 0xFF;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) &&
            (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE))
        {
            __try
            {
                const uintptr_t* q = reinterpret_cast<const uintptr_t*>(base);
                const size_t n = size / sizeof(uintptr_t);
                for (size_t i = 0; i < n && count < maxFound; ++i)
                {
                    if (pass == 0)
                    {
                        if (q[i] == vt && i + 3 < n && static_cast<unsigned>(q[i + 3]) == kPairs[kKey].slotSize)
                            found[count++] = base + i * 8;
                    }
                    else
                    {
                        for (int t = 0; t < targetCount; ++t)
                            if (q[i] == targets[t])
                            {
                                found[count++] = base + i * 8;
                                break;
                            }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }
        a = base + size;
    }
    return count;
}

void Scan()
{
    const unsigned long long t0 = GetTickCount64();
    uintptr_t objects[8] = {}, slots[16] = {};
    const int nObjects = ScanRegions(0, nullptr, 0, objects, 8);
    const int nSlots = nObjects ? ScanRegions(1, objects, nObjects, slots, 16) : 0;
    uintptr_t table = 0;
    for (int i = 0; i < nSlots && !table; ++i)
    {
        const uintptr_t candidate = slots[i] - kPairs[kKey].slot * 8;
        if (TableChecks(candidate))
            table = candidate;
    }
    BPVR_LOG("GPU occlusion switch: %d shader object(s), %d slot(s), table %s%p (%llu ms)", nObjects, nSlots,
             table ? "" : "NOT FOUND ", reinterpret_cast<void*>(table), GetTickCount64() - t0);
    g_table.store(table);
    g_scanning.store(false);
}

} // namespace

void Restore()
{
    const uintptr_t table = g_table.load();
    if (!g_swapped || !table)
        return;
    for (int i = 0; i < kPairCount; ++i)
    {
        uintptr_t now = 0, twin = 0;
        // Only where the slot still holds the twin we put there.
        if (Read(table + kPairs[i].slot * 8, &now) && Read(table + kPairs[i].twin * 8, &twin) && now == twin)
            Write(table + kPairs[i].slot * 8, g_original[i]);
    }
    g_swapped = false;
    BPVR_LOG("GPU occlusion switch: the game's occlusion culling back");
}

void OnStereoFrame()
{
    if (!g_scanned && !settings::kGpuOcclusion && !g_scanning.load())
    {
        g_scanned = true; // once per session, and only once the setting asks for it
        g_scanning.store(true);
        std::thread(Scan).detach();
    }
    const uintptr_t table = g_table.load();
    if (!table)
        return;
    if (!settings::kGpuOcclusion && !g_swapped)
    {
        if (!TableChecks(table))
        {
            BPVR_LOG("GPU occlusion switch: the shader table no longer checks out: left alone");
            g_table.store(0);
            return;
        }
        for (int i = 0; i < kPairCount; ++i)
        {
            uintptr_t twin = 0;
            Read(table + kPairs[i].slot * 8, &g_original[i]);
            if (Read(table + kPairs[i].twin * 8, &twin))
                Write(table + kPairs[i].slot * 8, twin);
        }
        g_swapped = true;
        BPVR_LOG("GPU occlusion switch: occlusion culling OFF (5 culling shaders swapped for their no-occlusion twins)");
    }
    else if (settings::kGpuOcclusion && g_swapped)
        Restore();
}

} // namespace bpvr::cull
