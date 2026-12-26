#include "thermalown.h"
#include "dxbc.h"
#include "glass.h"
#include "nvg.h"
#include "vrs.h"

#include "log.h"
#include "settings.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

// THERMAL: COOL YOUR OWN BODY (thermalown.h; 2026-12-24, untested in game). User: "Thermal: the player's own heat glow ... go
// ahead". Why: with thermal on, the player's own arms, gun and gear glow white right in front of the eyes; earlier hunts for a
// per-object heat value on the player's mesh pieces / render nodes found nothing (memory scans, halving hunt -- don't repeat).
// Research (2026-12-24, offline; analysis\thermal_movc.csv, thermal_families.csv, thermal_patch\ThermalOwnHeat.cs; FUNCTION_MAP.md
// "Thermal: cool your own body"): the scene's heat is the G-buffer's albedo RED, written by the forge MATERIAL pixel shaders, each
// through exactly one `movc o0.xyz, cb1[82].zzzz, rHeat.xyzx, rAlbedo.xyzx` (cb1[82].z = cb_g_Frame m_ThermalVision @1320); the
// heat value is the material's own (cb3 constants, emissive maps), so the player's body and anyone else's are the same shader
// with the same heat. What is per player: the pixel's linear view depth, SV_Position.w -- the body, arms and gun are the only
// things within ~1 m of the eye. The patch (dxbc.h MakeThermalOwnCopy) scales the heat operand's red before the movc by
//   f = keep + (1 - keep) * saturate((depth - within) / 0.25 m)
// -- and leaves the albedo path (thermal off) exactly as the game's. Checked offline: the C# prototype of the same token edits over
// the 600 collected material shaders (bpvr_thermal\) -- 521 patched (146 with an SV_Position dcl inserted), all 521 accepted by
// D3D11 CreatePixelShader and disassembled by fxc; 79 had only an immediate heat (forward shaders' l(0)).
// What: nvg.cpp's CreatePixelShader hook hands every pixel shader here; a G-buffer one (5-6 targets) with a heat movc is kept (by
// its checksum id, once) and its object's address noted (no reference -- a streamed-out shader isn't kept alive; every creation
// re-judges its address, as glass.cpp does). At a draw (hudeye.cpp: DrawIndexed, DrawIndexedInstanced,
// DrawIndexedInstancedIndirect, and the NVG lens cut's own draw through nvgcut::Draw's AroundFn -- all through GlassBefore /
// GlassAfter, after glass had none) while Active() -- the setting on, real thermal on (nvg::ThermalOn: the game's own
// HDRLighting_THERMAL pass drew in the last 0.25 s; not the faked lens-only thermal, settings::gThermalWanted, where the view's
// thermal flag is cleared and no material writes heat), first person -- the context's pixel shader one of them, its vertex shader
// a character one (scope "Characters only"; glass::IsCharacterVs, cb_g_Pass row 81): the copy for the settings now is bound with
// the original PSSetShader, the draw made, the game's shader bound back. Copies are made lazily (the first draw that wants one
// queues it) on a worker thread through the ORIGINAL CreatePixelShader (they never pass the hook), the container checksum
// recomputed (nvg::ContainerChecksum); a settings change makes new ones (the old copy serves until then, released 10 s after being
// replaced). No game calls, no game memory written: D3D only. Reads: the bytecode the game hands to CreatePixelShader; the
// context's bound vertex / pixel shader (hudeye.cpp's own Ctx record).
// Log: "thermal own: ..." -- each shader's first swap, copies made / failed, on / off, every 5 s while active the counts.

namespace bpvr::thermalown {
namespace {

// ADDRESS TABLE (pixel shader object -> index into g_shaders; open addressing, written under g_mutex, read lock-free) -- glass.cpp's.
constexpr int kTableBits = 15, kTable = 1 << kTableBits;
struct AddrTable
{
    std::atomic<const void*> key[kTable];
    std::atomic<int> val[kTable];
    std::atomic<int> live{0};
    int used = 0;          // (under g_mutex)
    bool fullTold = false; // (under g_mutex)

    static unsigned Hash(const void* p)
    {
        return static_cast<unsigned>((static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)) * 0x9E3779B97F4A7C15ull) >> (64 - kTableBits));
    }
    int Find(const void* p) const
    {
        if (!p || live.load(std::memory_order_relaxed) == 0)
            return -1;
        unsigned h = Hash(p);
        for (int i = 0; i < kTable; ++i, h = (h + 1) & (kTable - 1))
        {
            const void* k = key[h].load(std::memory_order_acquire);
            if (k == p)
                return val[h].load(std::memory_order_acquire);
            if (!k)
                return -1;
        }
        return -1;
    }
    // (under g_mutex) p -> v (v < 0 forgets it; an address not in the table is only added for v >= 0). false = full.
    bool Set(const void* p, int v)
    {
        unsigned h = Hash(p);
        for (int i = 0; i < kTable; ++i, h = (h + 1) & (kTable - 1))
        {
            const void* k = key[h].load(std::memory_order_relaxed);
            if (k == p)
            {
                const int was = val[h].exchange(v, std::memory_order_acq_rel);
                if (was >= 0 && v < 0)
                    live.fetch_sub(1, std::memory_order_relaxed);
                else if (was < 0 && v >= 0)
                    live.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            if (!k)
            {
                if (v < 0)
                    return true; // (nothing to forget)
                if (used >= kTable * 3 / 4)
                    return false;
                val[h].store(v, std::memory_order_relaxed);
                key[h].store(p, std::memory_order_release);
                ++used;
                live.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        return false;
    }
};
AddrTable g_ps;

// (the offline collection saw 521 patchable in 600 thermal-branch shaders, capped there; a session's material count is larger)
constexpr int kShaders = 8192;
struct Shader
{
    uint64_t id = 0; // the bytecode's checksum, first 8 bytes
    uint32_t size = 0;
    std::vector<uint8_t> code; // (filled before the entry is published, never changed after)
    dxbc::ThermalOwnInfo info;
    std::atomic<ID3D11PixelShader*> copy{nullptr}; // the latest made (maybe for an older key)
    std::atomic<uint32_t> copyKey{0};               // the key the copy was made for
    std::atomic<uint32_t> queuedKey{0};             // the key last queued (not queued again)
    std::atomic<uint32_t> failedKey{0};             // the key a copy failed for (not tried again)
    std::atomic<bool> told{false};                  // its first swap logged
    std::atomic<unsigned> seenWin{0};               // the 5 s window it was last drawn in (distinct count)
};
Shader g_shaders[kShaders];
std::atomic<int> g_shaderCount{0};
std::mutex g_mutex; // the table's writers, the shader list, the job queue
std::unordered_map<uint64_t, int> g_byId; // (id, size) -> shader index (under g_mutex)

std::atomic<ID3D11Device*> g_device{nullptr};
std::atomic<CreatePsFn> g_create{nullptr};
std::atomic<bool> g_deviceChanged{false};
std::atomic<bool> g_active{false};

// Totals (session) and the 5 s window's counts.
std::atomic<long long> g_psMade{0}, g_candMade{0}, g_unpatchable{0};
std::atomic<int> g_unique{0}, g_uniquePosInserted{0};
std::atomic<long long> g_copiesMade{0}, g_copiesFailed{0};
struct Window
{
    std::atomic<long long> character{0}, world{0}, scoped{0}, noCopy{0}, swapI{0}, swapi{0}, swapX{0}, distinct{0};
};
Window g_win;
std::atomic<unsigned> g_winNo{1};

void Bump(std::atomic<long long>& n) { n.fetch_add(1, std::memory_order_relaxed); }

constexpr float kRamp = 0.25f; // (the soft edge beyond "within", metres; fixed)

// The copy key from the settings now: "within" in cm, "keep" in percent.
uint32_t KeyNow()
{
    long cm = std::lround(settings::kThermalOwnDist * 100.0f);
    cm = cm < 1 ? 1 : cm > 1000 ? 1000 : cm;
    long pct = std::lround(settings::kThermalOwnKeepPct);
    pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    return 0x80000000u | (static_cast<uint32_t>(cm) << 8) | static_cast<uint32_t>(pct);
}
void KeyValues(uint32_t key, float* dist, float* keep)
{
    *dist = static_cast<float>((key >> 8) & 0xFFFF) / 100.0f;
    *keep = static_cast<float>(key & 0xFF) / 100.0f;
}

// COPY WORKER: one thread, started by the first request; made copies replace the older one (released 10 s later).
struct Job
{
    int shader = 0;
    uint32_t key = 0;
};
std::deque<Job> g_jobs; // (under g_mutex)
std::condition_variable g_cv;
bool g_workerStarted = false; // (under g_mutex)
struct Grave
{
    ID3D11PixelShader* ps;
    unsigned long long at;
};
std::vector<Grave> g_graves; // (the worker's own)

void MakeCopy(const Job& j)
{
    Shader& s = g_shaders[j.shader];
    if (s.copyKey.load(std::memory_order_relaxed) == j.key)
        return;
    if (s.queuedKey.load(std::memory_order_relaxed) != j.key)
        return; // (a stale job: the latest key is queued behind it -- as glass.cpp)
    ID3D11Device* d = g_device.load(std::memory_order_acquire);
    const CreatePsFn create = g_create.load(std::memory_order_acquire);
    float dist = 0.0f, keep = 0.0f;
    KeyValues(j.key, &dist, &keep);
    std::vector<uint8_t> copy;
    const char* why = "";
    HRESULT hr = E_FAIL;
    ID3D11PixelShader* ps = nullptr;
    if (!d || !create)
        why = "no device yet";
    else if (dxbc::MakeThermalOwnCopy(s.code.data(), s.code.size(), dist, kRamp, keep, &copy, &why))
    {
        nvg::ContainerChecksum(copy.data(), copy.size(), copy.data() + 4);
        hr = create(d, copy.data(), copy.size(), nullptr, &ps);
        if (FAILED(hr))
            why = "CreatePixelShader refused it";
    }
    if (FAILED(hr) || !ps)
    {
        s.failedKey.store(j.key, std::memory_order_relaxed);
        const long long n = g_copiesFailed.fetch_add(1) + 1;
        if (n <= 20)
            BPVR_LOG("thermal own: copy (%.2f m, keep %.0f%%) of pixel shader %016llX (%u bytes) FAILED: %s (%08lX); the game's shader stays",
                     dist, keep * 100.0f, static_cast<unsigned long long>(s.id), s.size, why, static_cast<unsigned long>(hr));
        return;
    }
    vrs::NoteShader(copy.data(), copy.size(), ps); // (made past the hook: its address re-judged)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_ps.Set(ps, -1); // (our copy's address: never a candidate, whatever was there before)
    }
    ID3D11PixelShader* old = s.copy.exchange(ps, std::memory_order_acq_rel);
    s.copyKey.store(j.key, std::memory_order_release);
    if (old)
        g_graves.push_back({old, GetTickCount64()});
    const long long n = g_copiesMade.fetch_add(1) + 1;
    if (n <= 12)
        BPVR_LOG("thermal own: copy (%.2f m, keep %.0f%%) of pixel shader %016llX made (%zu -> %zu bytes, %d heat site(s)%s)%s", dist,
                 keep * 100.0f, static_cast<unsigned long long>(s.id), s.code.size(), copy.size(), s.info.sites,
                 s.info.posDeclared ? "" : ", SV_Position dcl inserted", n == 12 ? " (further copies counted only)" : "");
}

void Worker()
{
    for (;;)
    {
        Job j;
        bool have = false;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_cv.wait_for(lock, std::chrono::seconds(2), [] { return !g_jobs.empty(); });
            if (!g_jobs.empty())
            {
                j = g_jobs.front();
                g_jobs.pop_front();
                have = true;
            }
        }
        const unsigned long long now = GetTickCount64();
        for (size_t k = 0; k < g_graves.size();)
            if (now - g_graves[k].at >= 10000)
            {
                g_graves[k].ps->Release();
                g_graves[k] = g_graves.back();
                g_graves.pop_back();
            }
            else
                ++k;
        if (have)
            MakeCopy(j);
    }
}

void Request(int i, uint32_t key)
{
    Shader& s = g_shaders[i];
    if (s.queuedKey.load(std::memory_order_relaxed) == key || s.failedKey.load(std::memory_order_relaxed) == key)
        return;
    if (s.queuedKey.exchange(key, std::memory_order_relaxed) == key)
        return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_jobs.push_back({i, key});
        if (!g_workerStarted)
        {
            g_workerStarted = true;
            std::thread(Worker).detach();
        }
    }
    g_cv.notify_one();
}

} // namespace

void NotePixelShader(ID3D11Device* device, const void* code, size_t size, ID3D11PixelShader* ps, CreatePsFn create)
{
    if (!ps || !code || size < 32)
        return;
    g_psMade.fetch_add(1, std::memory_order_relaxed);
    const dxbc::ThermalOwnInfo t = dxbc::ReadThermalOwn(code, size);
    if (!(t.parsed && t.candidate))
    {
        if (g_ps.live.load(std::memory_order_relaxed) > 0)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_ps.Set(ps, -1); // (a reused address: no longer a heat shader)
        }
        return;
    }
    g_candMade.fetch_add(1, std::memory_order_relaxed);
    uint64_t id = 0;
    memcpy(&id, static_cast<const uint8_t*>(code) + 4, sizeof(id));
    if (!t.patchable)
    {
        const long long n = g_unpatchable.fetch_add(1) + 1;
        if (n <= 8)
            BPVR_LOG("thermal own: G-buffer pixel shader %016llX (%zu bytes, %d targets, %d heat site(s)) can't be patched: %s",
                     static_cast<unsigned long long>(id), size, t.targets, t.sites, t.why);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_ps.Set(ps, -1);
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (device && create)
    {
        ID3D11Device* had = g_device.load(std::memory_order_relaxed);
        if (!had)
        {
            device->AddRef(); // (kept for the session: the worker makes the copies on it)
            g_create.store(create, std::memory_order_release);
            g_device.store(device, std::memory_order_release);
        }
        else if (had != device && !g_deviceChanged.exchange(true))
            BPVR_LOG("thermal own: a second D3D11 device made heat shaders (%p, first %p) -- cooling your own body stays off for the session",
                     static_cast<void*>(device), static_cast<void*>(had));
    }
    const uint64_t mapKey = id ^ (static_cast<uint64_t>(size) << 40);
    int idx = -1;
    if (auto it = g_byId.find(mapKey); it != g_byId.end() && g_shaders[it->second].size == size && g_shaders[it->second].id == id)
        idx = it->second;
    else
    {
        const int count = g_shaderCount.load(std::memory_order_relaxed);
        if (count >= kShaders)
        {
            static bool told = false;
            if (!told)
            {
                told = true;
                BPVR_LOG("thermal own: more than %d heat pixel shaders -- the rest are left as the game's", kShaders);
            }
            g_ps.Set(ps, -1);
            return;
        }
        Shader& s = g_shaders[count];
        s.id = id;
        s.size = static_cast<uint32_t>(size);
        s.info = t;
        s.code.assign(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + size);
        g_byId[mapKey] = count;
        g_shaderCount.store(count + 1, std::memory_order_release);
        idx = count;
        g_unique.fetch_add(1, std::memory_order_relaxed);
        if (!t.posDeclared)
            g_uniquePosInserted.fetch_add(1, std::memory_order_relaxed);
    }
    if (!g_ps.Set(ps, idx) && !g_ps.fullTold)
    {
        g_ps.fullTold = true;
        BPVR_LOG("thermal own: the pixel shader table is full (%d addresses) -- heat shaders made from now on are left as the game's", g_ps.used);
    }
}

bool Active()
{
    return g_active.load(std::memory_order_relaxed);
}

ID3D11PixelShader* ForDraw(ID3D11DeviceContext* c, void* vs, void* ps, char kind)
{
    if (!c || !ps || !g_active.load(std::memory_order_relaxed))
        return nullptr;
    const int i = g_ps.Find(ps);
    if (i < 0 || i >= g_shaderCount.load(std::memory_order_acquire))
        return nullptr;
    Shader& s = g_shaders[i];
    const bool character = glass::IsCharacterVs(vs);
    Bump(character ? g_win.character : g_win.world);
    const unsigned win = g_winNo.load(std::memory_order_relaxed);
    if (s.seenWin.load(std::memory_order_relaxed) != win)
    {
        s.seenWin.store(win, std::memory_order_relaxed);
        Bump(g_win.distinct);
    }
    if (settings::kThermalOwnScope == 0 && !character)
    {
        Bump(g_win.scoped);
        return nullptr;
    }
    const uint32_t want = KeyNow();
    if (s.copyKey.load(std::memory_order_relaxed) != want)
        Request(i, want);
    ID3D11PixelShader* copy = s.copy.load(std::memory_order_acquire);
    if (!copy)
    {
        Bump(g_win.noCopy); // (its copy is being made: the game's shader this time)
        return nullptr;
    }
    if (!s.told.exchange(true))
    {
        static std::atomic<int> logs{0};
        if (logs.fetch_add(1, std::memory_order_relaxed) < 80)
            BPVR_LOG("thermal own: pixel shader %016llX (%u bytes, %d targets, %d heat site(s)) at a '%c' draw with a %s vertex shader: COOLED near the eye",
                     static_cast<unsigned long long>(s.id), s.size, s.info.targets, s.info.sites, kind, character ? "character" : "world");
    }
    Bump(kind == 'I' ? g_win.swapI : kind == 'i' ? g_win.swapi : g_win.swapX);
    return copy;
}

void Frame()
{
    // The state, every Present: the game's own thermal pass drew in the last 0.25 s (and not the faked lens-only one), first person.
    const bool thermal = nvg::ThermalOn() && !settings::gThermalWanted;
    const bool on = settings::kThermalOwnCool && thermal && settings::FirstPersonFeatures() && !g_deviceChanged.load(std::memory_order_relaxed);
    const bool was = g_active.exchange(on, std::memory_order_relaxed);
    static int stateLogs = 0;
    if (on != was && stateLogs < 100)
    {
        ++stateLogs;
        BPVR_LOG("thermal own: %s (within %.2f m, keep %.0f%%, %s; %d heat shaders known)", on ? "ON -- real thermal, first person" : "off",
                 settings::kThermalOwnDist, settings::kThermalOwnKeepPct, settings::kThermalOwnScopeNames[settings::kThermalOwnScope ? 1 : 0],
                 g_unique.load());
    }
    static long long lastSwaps = 0;
    const int unique = g_unique.load(std::memory_order_relaxed);
    if (!settings::kThermalOwnCool)
        snprintf(settings::gThermalOwnNote, sizeof(settings::gThermalOwnNote), "%d heat shaders known", unique);
    else if (g_deviceChanged.load(std::memory_order_relaxed))
        snprintf(settings::gThermalOwnNote, sizeof(settings::gThermalOwnNote), "off: a second D3D device");
    else if (settings::gThermalWanted)
        snprintf(settings::gThermalOwnNote, sizeof(settings::gThermalOwnNote), "real thermal only (not the faked one)");
    else if (!nvg::ThermalOn())
        snprintf(settings::gThermalOwnNote, sizeof(settings::gThermalOwnNote), "waits for thermal (%d heat shaders known)", unique);
    else if (!settings::FirstPersonFeatures())
        snprintf(settings::gThermalOwnNote, sizeof(settings::gThermalOwnNote), "first person only");
    else
        snprintf(settings::gThermalOwnNote, sizeof(settings::gThermalOwnNote), "%lld draws cooled / 5 s (%d shaders known)", lastSwaps, unique);
    static unsigned long long next = 0;
    static int logs = 0, idleLogs = 0;
    static int lastUnique = -1;
    static unsigned long long nextIdle = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 5000;
    g_winNo.fetch_add(1, std::memory_order_relaxed);
    const long long character = g_win.character.exchange(0), world = g_win.world.exchange(0), scoped = g_win.scoped.exchange(0),
                    noCopy = g_win.noCopy.exchange(0), swapI = g_win.swapI.exchange(0), swapi = g_win.swapi.exchange(0),
                    swapX = g_win.swapX.exchange(0), distinct = g_win.distinct.exchange(0);
    const long long swaps = swapI + swapi + swapX;
    lastSwaps = swaps;
    if (on && logs < 300)
    {
        ++logs;
        BPVR_LOG("thermal own (5 s, within %.2f m, keep %.0f%%, %s): %lld draws with a heat shader (%lld distinct; character VS %lld, world %lld) -> "
                 "cooled %lld (DrawIndexed %lld, instanced %lld, indirect / NVG cut %lld); left: not a character %lld, no copy yet %lld. Session: %lld PS made, "
                 "%lld G-buffer heat (%d unique, %d without an SV_Position dcl; not patchable %lld); copies made %lld, failed %lld",
                 settings::kThermalOwnDist, settings::kThermalOwnKeepPct, settings::kThermalOwnScopeNames[settings::kThermalOwnScope ? 1 : 0],
                 character + world, distinct, character, world, swaps, swapI, swapi, swapX, scoped, noCopy, g_psMade.load(), g_candMade.load(), unique,
                 g_uniquePosInserted.load(), g_unpatchable.load(), g_copiesMade.load(), g_copiesFailed.load());
    }
    else if (!on && unique != lastUnique && idleLogs < 20 && now >= nextIdle)
    {
        ++idleLogs;
        lastUnique = unique;
        nextIdle = now + 60000; // (the totals while off: when they changed, at most once a minute)
        BPVR_LOG("thermal own (not active): %lld PS made, %lld G-buffer heat (%d unique, %d without an SV_Position dcl; not patchable %lld)",
                 g_psMade.load(), g_candMade.load(), unique, g_uniquePosInserted.load(), g_unpatchable.load());
    }
}

} // namespace bpvr::thermalown
