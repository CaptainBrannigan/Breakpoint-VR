// THE GAME'S CONSTANT BUFFERS IN THE VULKAN HOST (vkconst.h; 2026-12-30). How verified: build only -- untested in game.
#include "vkconst.h"

#include "aerconst.h"
#include "log.h"
#include "settings.h"
#include "vkhost.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

namespace bpvr::vkconst {
namespace {

template <typename T>
uint64_t H64(T handle)
{
    return (uint64_t)(handle);
}

PFN_vkFlushMappedMemoryRanges g_flush = nullptr;

struct Memory
{
    uint32_t type = 0xFFFFFFFFu;
    VkDeviceSize size = 0;
    uint8_t* mapped = nullptr; // the pointer for offset 0 (the mapping's pointer minus its offset)
    VkDeviceSize mapOffset = 0, mapEnd = 0;
};
struct Buffer
{
    uint64_t memory = 0;
    VkDeviceSize offset = 0;
};
std::shared_mutex g_objMutex;
std::unordered_map<uint64_t, Memory> g_memory;
std::unordered_map<uint64_t, Buffer> g_buffers;

// the blocks handed on this frame (address), cleared at each frame boundary
std::mutex g_seenMutex;
std::unordered_set<uintptr_t> g_seen;

std::atomic<long long> g_writes{0}, g_candidates{0}, g_handed{0}, g_dup{0}, g_unresolved{0}, g_flushes{0}, g_flushFailed{0};
std::atomic<long long> g_bySize[4];
// the first 10 s of uniform-buffer descriptor ranges (are the watched sizes there at all?)
std::mutex g_rangeMutex;
std::unordered_map<uint64_t, long long> g_ranges;
std::atomic<bool> g_rangesOpen{true};

int SizeIndex(VkDeviceSize s) { return s == 1312 ? 0 : s == 2128 ? 1 : s == 192 ? 2 : s == 320 ? 3 : -1; }

bool Wanted()
{
    return settings::VulkanHost() && (settings::kAerMotionPerEye != 0 || settings::kAerTaaNoMotion || settings::kAerSsbnTemporalOff);
}

bool Coherent(uint32_t type)
{
    const vkhost::DeviceInfo* d = vkhost::Device();
    if (!d || type >= d->memory.memoryTypeCount)
        return true; // (unknown: no flush)
    return (d->memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
}

} // namespace

void SetRealFns(PFN_vkFlushMappedMemoryRanges flush) { g_flush = flush; }

void NoteAllocate(VkDeviceMemory memory, const VkMemoryAllocateInfo* info)
{
    if (!memory || !info)
        return;
    std::unique_lock<std::shared_mutex> lock(g_objMutex);
    Memory& m = g_memory[H64(memory)];
    m.type = info->memoryTypeIndex;
    m.size = info->allocationSize;
}

void NoteFree(VkDeviceMemory memory)
{
    if (!memory)
        return;
    std::unique_lock<std::shared_mutex> lock(g_objMutex);
    g_memory.erase(H64(memory));
}

void NoteMap(VkDeviceMemory memory, VkDeviceSize offset, void* data)
{
    if (!memory || !data)
        return;
    std::unique_lock<std::shared_mutex> lock(g_objMutex);
    Memory& m = g_memory[H64(memory)];
    m.mapped = static_cast<uint8_t*>(data) - offset;
    m.mapOffset = offset;
    m.mapEnd = m.size ? m.size : ~0ull;
}

void NoteUnmap(VkDeviceMemory memory)
{
    if (!memory)
        return;
    std::unique_lock<std::shared_mutex> lock(g_objMutex);
    auto it = g_memory.find(H64(memory));
    if (it != g_memory.end())
        it->second.mapped = nullptr;
}

void NoteBindBuffer(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
    if (!buffer || !memory)
        return;
    std::unique_lock<std::shared_mutex> lock(g_objMutex);
    g_buffers[H64(buffer)] = Buffer{H64(memory), offset};
}

void NoteDestroyBuffer(VkBuffer buffer)
{
    if (!buffer)
        return;
    std::unique_lock<std::shared_mutex> lock(g_objMutex);
    g_buffers.erase(H64(buffer));
}

void OnUpdateDescriptorSets(VkDevice device, uint32_t writeCount, const VkWriteDescriptorSet* writes)
{
    if (!writes || !writeCount)
        return;
    const bool wanted = Wanted();
    const bool ranges = g_rangesOpen.load(std::memory_order_relaxed);
    if (!wanted && !ranges)
        return;
    for (uint32_t w = 0; w < writeCount; ++w)
    {
        const VkWriteDescriptorSet& wr = writes[w];
        if (wr.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || !wr.pBufferInfo)
            continue;
        for (uint32_t k = 0; k < wr.descriptorCount; ++k)
        {
            const VkDescriptorBufferInfo& bi = wr.pBufferInfo[k];
            g_writes.fetch_add(1, std::memory_order_relaxed);
            if (ranges)
            {
                std::lock_guard<std::mutex> lock(g_rangeMutex);
                ++g_ranges[bi.range];
            }
            const int si = SizeIndex(bi.range);
            if (!wanted || si < 0 || !bi.buffer)
                continue;
            g_candidates.fetch_add(1, std::memory_order_relaxed);
            uint8_t* p = nullptr;
            uint32_t type = 0xFFFFFFFFu;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkDeviceSize memOffset = 0;
            if (!Resolve(bi.buffer, bi.offset, bi.range, &p, &mem, &memOffset, &type)) // (2026-12-30: the resolver factored out, unchanged)
            {
                g_unresolved.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(g_seenMutex);
                if (!g_seen.insert(reinterpret_cast<uintptr_t>(p)).second)
                {
                    g_dup.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
            aerconst::OnUpload(static_cast<unsigned>(bi.range), p);
            g_handed.fetch_add(1, std::memory_order_relaxed);
            g_bySize[si].fetch_add(1, std::memory_order_relaxed);
            const int fl = FlushIfNonCoherent(device, mem, type, memOffset, bi.range); // (2026-12-30: factored out, below)
            if (fl)
                (fl > 0 ? g_flushes : g_flushFailed).fetch_add(1, std::memory_order_relaxed);
        }
    }
}

bool Resolve(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize range, uint8_t** cpu, VkDeviceMemory* memory, VkDeviceSize* memOffset, uint32_t* type)
{
    if (!buffer || !cpu)
        return false;
    std::shared_lock<std::shared_mutex> lock(g_objMutex);
    auto b = g_buffers.find(H64(buffer));
    if (b == g_buffers.end())
        return false;
    auto m = g_memory.find(b->second.memory);
    if (m == g_memory.end() || !m->second.mapped)
        return false;
    const VkDeviceSize at = b->second.offset + offset;
    if (at < m->second.mapOffset || at + range > m->second.mapEnd)
        return false;
    *cpu = m->second.mapped + at;
    if (memory)
        *memory = reinterpret_cast<VkDeviceMemory>(b->second.memory);
    if (memOffset)
        *memOffset = at;
    if (type)
        *type = m->second.type;
    return true;
}

int FlushIfNonCoherent(VkDevice device, VkDeviceMemory memory, uint32_t type, VkDeviceSize memOffset, VkDeviceSize range)
{
    if (Coherent(type) || !g_flush || !memory || !device)
        return 0;
    // (the written range, widened to 256-byte atoms -- a multiple of any nonCoherentAtomSize this hardware has; 2026-12-30: past the
    // allocation's end -> to its end, VK_WHOLE_SIZE, as VUID-VkMappedMemoryRange-size-01390 asks)
    VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    r.memory = memory;
    r.offset = memOffset & ~static_cast<VkDeviceSize>(255);
    r.size = ((memOffset + range + 255) & ~static_cast<VkDeviceSize>(255)) - r.offset;
    {
        std::shared_lock<std::shared_mutex> lock(g_objMutex);
        auto m = g_memory.find(H64(memory));
        if (m != g_memory.end() && m->second.size && r.offset + r.size > m->second.size)
            r.size = VK_WHOLE_SIZE;
    }
    return g_flush(device, 1, &r) == VK_SUCCESS ? 1 : -1;
}

void Frame()
{
    {
        std::lock_guard<std::mutex> lock(g_seenMutex);
        g_seen.clear();
    }
    static unsigned long long started = 0, next = 0;
    const unsigned long long now = GetTickCount64();
    if (!started)
        started = now;
    if (g_rangesOpen.load() && now - started > 20000)
    {
        // (once, 20 s in: the uniform-buffer ranges the game wrote, the most frequent first -- are the watched sizes among them?)
        g_rangesOpen.store(false);
        std::lock_guard<std::mutex> lock(g_rangeMutex);
        char text[900] = "";
        size_t used = 0;
        for (int shown = 0; shown < 24 && !g_ranges.empty(); ++shown)
        {
            auto best = g_ranges.begin();
            for (auto it = g_ranges.begin(); it != g_ranges.end(); ++it)
                if (it->second > best->second)
                    best = it;
            used += static_cast<size_t>(snprintf(text + used, sizeof(text) - used, " %llu:%lld", static_cast<unsigned long long>(best->first),
                                                 best->second));
            g_ranges.erase(best);
            if (used + 32 > sizeof(text))
                break;
        }
        BPVR_LOG("game constants (Vulkan): uniform-buffer descriptor ranges in the first 20 s (bytes:writes):%s", text);
        g_ranges.clear();
    }
    if (now < next)
        return;
    next = now + 10000;
    static int lines = 0;
    const long long cand = g_candidates.exchange(0);
    if (Wanted() && lines++ < 60)
        BPVR_LOG("game constants (Vulkan, 10 s): uniform-buffer descriptor writes %lld; of the watched sizes %lld -- handed to the AER fixes %lld "
                 "(pass %lld, frame %lld, TAA %lld, bent-normal %lld), the same block again %lld, not in mapped memory %lld; flushes %lld (failed %lld)",
                 g_writes.exchange(0), cand, g_handed.exchange(0), g_bySize[0].exchange(0), g_bySize[1].exchange(0), g_bySize[2].exchange(0),
                 g_bySize[3].exchange(0), g_dup.exchange(0), g_unresolved.exchange(0), g_flushes.exchange(0), g_flushFailed.exchange(0));
    else
        g_writes.store(0);
}

} // namespace bpvr::vkconst
