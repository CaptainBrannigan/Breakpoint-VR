#include "texrecycle.h"

#include "log.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace bpvr::texrecycle {
namespace {

struct Kept
{
    ID3D11Texture2D* tex = nullptr; // our reference
    D3D11_TEXTURE2D_DESC desc{};
};

std::atomic<unsigned long long> g_until{0};
std::mutex g_mutex;
std::vector<Kept> g_kept; // (under g_mutex)
long long g_keptPixels = 0;
std::atomic<long long> g_hits{0}, g_misses{0}, g_noted{0};
constexpr size_t kMaxKept = 2048;
constexpr long long kMaxKeptPixels = 3000000000ll; // (~3 Gpx of targets: a few GB at most)

long long Pixels(const D3D11_TEXTURE2D_DESC& d)
{
    return static_cast<long long>(d.Width) * d.Height * (d.ArraySize ? d.ArraySize : 1) * (d.SampleDesc.Count ? d.SampleDesc.Count : 1);
}

// A render / depth / UAV target the game makes for its frames: GPU-only, no initial data, not shared, 64 x 64 or more.
bool Worth(const D3D11_TEXTURE2D_DESC* d, const D3D11_SUBRESOURCE_DATA* init)
{
    if (!d || init)
        return false;
    if (!(d->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)))
        return false;
    if (d->Usage != D3D11_USAGE_DEFAULT || d->CPUAccessFlags)
        return false;
    if (d->MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                        D3D11_RESOURCE_MISC_GDI_COMPATIBLE))
        return false;
    return d->Width >= 64 && d->Height >= 64;
}

// The references left on tex (ours included), without changing them.
ULONG Refs(ID3D11Texture2D* tex)
{
    tex->AddRef();
    return tex->Release();
}

} // namespace

void SetWanted(bool on)
{
    if (on)
        g_until.store(GetTickCount64() + 3000);
}

bool Active() { return GetTickCount64() < g_until.load(); }

bool Take(const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out)
{
    if (!out || !Active() || !Worth(desc, init))
        return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Kept& k : g_kept)
        if (memcmp(&k.desc, desc, sizeof(*desc)) == 0 && Refs(k.tex) == 1)
        {
            k.tex->AddRef(); // (the caller's)
            *out = k.tex;
            g_hits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    g_misses.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void Note(const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D* tex)
{
    if (!tex || !Active() || !Worth(desc, init))
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    const long long px = Pixels(*desc);
    if (g_kept.size() >= kMaxKept || g_keptPixels + px > kMaxKeptPixels)
    {
        // (full: the kept textures nobody holds any more make room first)
        for (size_t i = 0; i < g_kept.size();)
            if (Refs(g_kept[i].tex) == 1)
            {
                g_keptPixels -= Pixels(g_kept[i].desc);
                g_kept[i].tex->Release();
                g_kept[i] = g_kept.back();
                g_kept.pop_back();
            }
            else
                ++i;
        if (g_kept.size() >= kMaxKept || g_keptPixels + px > kMaxKeptPixels)
            return;
    }
    tex->AddRef(); // (ours)
    g_kept.push_back(Kept{tex, *desc});
    g_keptPixels += px;
    g_noted.fetch_add(1, std::memory_order_relaxed);
}

void Frame()
{
    if (!Active())
    {
        std::vector<Kept> all;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_kept.empty())
            {
                all.swap(g_kept);
                g_keptPixels = 0;
            }
        }
        if (!all.empty())
        {
            for (Kept& k : all)
                k.tex->Release();
            BPVR_LOG("texture recycling: off -- %zu kept texture(s) let go", all.size());
        }
    }
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (!next)
        next = now + 10000;
    else if (now >= next)
    {
        next = now + 10000;
        const long long hits = g_hits.exchange(0), misses = g_misses.exchange(0), noted = g_noted.exchange(0);
        size_t kept = 0;
        long long px = 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            kept = g_kept.size();
            px = g_keptPixels;
        }
        static int lines = 0;
        if ((hits || misses || noted || kept) && lines++ < 300)
            BPVR_LOG("texture recycling (10 s, %s): handed back %lld, not found %lld (made new), kept %lld new; %zu kept now (%.0f Mpx)",
                     Active() ? "on" : "off", hits, misses, noted, kept, px / 1e6);
    }
}

} // namespace bpvr::texrecycle
