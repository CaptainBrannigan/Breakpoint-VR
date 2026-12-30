#include "reloadlearn.h"

#include "game.h"
#include "log.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// RELOAD LEARN (2026-12-24, v0.1): see reloadlearn.h. Reads of the game's memory are game::Read / ReadBytes (guarded); the one
// write-free game call is GRB.exe+10E3B00 (CallPlay2D below, game thread only).

namespace bpvr::reloadlearn {
namespace {

// ---- THE PROFILES ----
std::mutex g_mutex; // the profiles, the generation
std::map<unsigned, Profile> g_profiles;
bool g_loaded = false;
std::atomic<unsigned> g_generation{1};
std::mutex g_fileMutex; // the worker threads' writes, one at a time

const char* const kFileName = "bpvr_reload_profiles.txt";

void AppendF(std::string& s, const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    s += buf;
}

std::string Serialize(const std::map<unsigned, Profile>& all)
{
    std::string s;
    s += "# Breakpoint VR -- learnt reload profiles (dashboard: Weapons column, Reload, \"Learn this gun's reload\").\n"
         "# One block per weapon key (the weapon profiles' W<key>), from \"weapon\" to \"end\"; loaded once when the game starts.\n"
         "# Times: s from the reload's start (-1 = not seen). Distances: cm in the gun's frame (x right, y forward along the barrel,\n"
         "# z up). path: the magazine's last cm before the seat, by insertion fraction (0 = path_from_cm out, 1 = seated):\n"
         "#   fraction  x y z (cm from the seated magazine)  qx qy qz qw (its turn on the seated rotation, the gun's frame)\n"
         "# sound: <moment> <Wwise event id> <s>; moment \"-\" = not mapped to a mechanical moment (kept by its time).\n"
         "# Delete a block (or the file) to forget a gun; learn again to replace it.\n\n";
    for (const auto& kv : all)
    {
        const Profile& p = kv.second;
        AppendF(s, "weapon W%08X\n", p.key);
        AppendF(s, "learnt %s\n", p.when[0] ? p.when : "-");
        AppendF(s, "kind %s\n", p.kind[0] ? p.kind : "-");
        AppendF(s, "empty_reload %d\n", p.emptyReload ? 1 : 0);
        AppendF(s, "length_s %.3f\n", p.lengthS);
        AppendF(s, "handle_travel_cm %.2f\n", p.handleTravelCm);
        AppendF(s, "handle_back_s %.3f\n", p.handleBackS);
        AppendF(s, "handle_forward_s %.3f\n", p.handleForwardS);
        AppendF(s, "pull_is_carrier %d\n", p.pullIsCarrier ? 1 : 0);
        AppendF(s, "carrier_travel_cm %.2f\n", p.carrierTravelCm);
        AppendF(s, "carrier_lock_cm %.2f\n", p.carrierLockCm);
        AppendF(s, "bolt_release_s %.3f\n", p.boltReleaseS);
        AppendF(s, "cover_max_deg %.1f\n", p.coverMaxDeg);
        AppendF(s, "cover_open_s %.3f\n", p.coverOpenS);
        AppendF(s, "cover_close_s %.3f\n", p.coverCloseS);
        AppendF(s, "mag_out_s %.3f\n", p.magOutS);
        AppendF(s, "mag_seat_s %.3f\n", p.magSeatS);
        AppendF(s, "belt_grab_s %.3f\n", p.beltGrabS);
        AppendF(s, "belt_place_s %.3f\n", p.beltPlaceS);
        AppendF(s, "path_from_cm %.2f\n", p.pathN > 1 ? p.pathFromCm : 0.0f);
        for (int i = 0; i < p.pathN && i < kPathSamples; ++i)
        {
            const float* x = p.path[i];
            AppendF(s, "path %.4f %+.3f %+.3f %+.3f %+.5f %+.5f %+.5f %+.5f\n", p.pathN > 1 ? static_cast<float>(i) / static_cast<float>(p.pathN - 1) : 1.0f,
                    x[0] * 100.0f, x[1] * 100.0f, x[2] * 100.0f, x[3], x[4], x[5], x[6]);
        }
        for (int i = 0; i < p.soundN && i < kMaxSounds; ++i)
        {
            const Sound& d = p.sounds[i];
            AppendF(s, "sound %s 0x%08X %.3f\n", d.moment >= 0 && d.moment < kMoments ? kMomentNames[d.moment] : "-", d.id, d.t);
        }
        s += "end\n\n";
    }
    return s;
}

void ParseFile(const char* path)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path, "r") != 0 || !f)
        return;
    char line[512];
    Profile cur;
    bool in = false;
    int blocks = 0;
    while (fgets(line, sizeof(line), f))
    {
        char key[48] = "";
        if (sscanf_s(line, "%47s", key, static_cast<unsigned>(sizeof(key))) != 1 || key[0] == '#')
            continue;
        const char* rest = line + strlen(key);
        while (*rest == ' ' || *rest == '\t')
            ++rest;
        auto num = [&](float* v) { sscanf_s(rest, "%f", v); };
        if (!strcmp(key, "weapon"))
        {
            cur = Profile{};
            unsigned k = 0;
            in = sscanf_s(rest, "W%x", &k) == 1 && k;
            cur.key = k;
            continue;
        }
        if (!in)
            continue;
        if (!strcmp(key, "end"))
        {
            g_profiles[cur.key] = cur;
            ++blocks;
            in = false;
        }
        else if (!strcmp(key, "learnt") || !strcmp(key, "kind"))
        {
            char* dst = key[0] == 'l' ? cur.when : cur.kind;
            const size_t cap = key[0] == 'l' ? sizeof(cur.when) : sizeof(cur.kind);
            size_t n = strcspn(rest, "\r\n");
            n = std::min(n, cap - 1);
            memcpy(dst, rest, n);
            dst[n] = 0;
        }
        else if (!strcmp(key, "empty_reload"))
        {
            float v = 0.0f;
            num(&v);
            cur.emptyReload = v != 0.0f;
        }
        else if (!strcmp(key, "length_s"))
            num(&cur.lengthS);
        else if (!strcmp(key, "handle_travel_cm"))
            num(&cur.handleTravelCm);
        else if (!strcmp(key, "handle_back_s"))
            num(&cur.handleBackS);
        else if (!strcmp(key, "handle_forward_s"))
            num(&cur.handleForwardS);
        else if (!strcmp(key, "pull_is_carrier"))
            cur.pullIsCarrier = atoi(rest) != 0;
        else if (!strcmp(key, "carrier_travel_cm"))
            num(&cur.carrierTravelCm);
        else if (!strcmp(key, "carrier_lock_cm"))
            num(&cur.carrierLockCm);
        else if (!strcmp(key, "bolt_release_s"))
            num(&cur.boltReleaseS);
        else if (!strcmp(key, "cover_max_deg"))
            num(&cur.coverMaxDeg);
        else if (!strcmp(key, "cover_open_s"))
            num(&cur.coverOpenS);
        else if (!strcmp(key, "cover_close_s"))
            num(&cur.coverCloseS);
        else if (!strcmp(key, "mag_out_s"))
            num(&cur.magOutS);
        else if (!strcmp(key, "mag_seat_s"))
            num(&cur.magSeatS);
        else if (!strcmp(key, "belt_grab_s"))
            num(&cur.beltGrabS);
        else if (!strcmp(key, "belt_place_s"))
            num(&cur.beltPlaceS);
        else if (!strcmp(key, "path_from_cm"))
            num(&cur.pathFromCm);
        else if (!strcmp(key, "path") && cur.pathN < kPathSamples)
        {
            float fr = 0.0f, v[7] = {};
            if (sscanf_s(rest, "%f %f %f %f %f %f %f %f", &fr, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 8)
            {
                float* x = cur.path[cur.pathN++];
                for (int k = 0; k < 3; ++k)
                    x[k] = v[k] * 0.01f;
                for (int k = 3; k < 7; ++k)
                    x[k] = v[k];
            }
        }
        else if (!strcmp(key, "sound") && cur.soundN < kMaxSounds)
        {
            char m[32] = "";
            unsigned id = 0;
            float t = 0.0f;
            if (sscanf_s(rest, "%31s %x %f", m, static_cast<unsigned>(sizeof(m)), &id, &t) == 3 && id)
            {
                Sound& d = cur.sounds[cur.soundN++];
                d.moment = MomentIndex(m);
                d.id = id;
                d.t = t;
            }
        }
    }
    fclose(f);
    BPVR_LOG("reload learn: %d learnt reload profile(s) loaded from %s", blocks, kFileName);
}

// ---- THE EVENT QUEUE ----
std::atomic<bool> g_rec{false};
// (2026-12-24 review) The reads' own time cap: a recording whose frame (ReloadLearnFrame, IkFrame) stopped running -- third person,
// a menu, the IK off -- never reaches EndEvents until it runs again; the animation stages stop reading 8 s after BeginEvents.
std::atomic<double> g_recStart{0.0};
std::mutex g_evMutex;
std::vector<EventRec> g_events;
struct Seen
{
    uintptr_t ev;
    double last;
};
std::vector<Seen> g_seen;
std::atomic<unsigned> g_reads[kSites], g_nonEmpty[kSites], g_new[kSites], g_newByStage[8];
int g_otherLogs = 0, g_bLogs = 0;
constexpr uintptr_t kQueue = 0x130, kQueueCount = 0x13A; // comp+0x130: event*[] at +0x00, u16 count at +0x0A
constexpr uintptr_t kAudioEventVt = 0x46CAE48, kSoundBVt = 0x46CAF10, kSoundCVt = 0x46CAFD8;

// ---- THE GAME'S OWN SOUND ----
constexpr uintptr_t kPlay2D = 0x10E3B00;
// Its first 32 bytes in the analysed build (Scylla\GRB_dump.exe file offset 0x10E3100; analysis\reloadanim_2d_dis.txt).
const unsigned char kPlay2DBytes[32] = {0x40, 0x55, 0x48, 0x8D, 0x6C, 0x24, 0xB0, 0x48, 0x81, 0xEC, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8B,
                                        0x05, 0x9B, 0x2A, 0x7B, 0x04, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x45, 0x40, 0x33, 0xD2, 0x33, 0xC0};
std::atomic<int> g_soundState{0}; // 0 not checked, 1 usable, -1 off for the session
std::atomic<bool> g_soundPending{false};
std::mutex g_soundMutex;
struct QueuedSound
{
    uint32_t id;
    double at;
    char why[24];
};
std::vector<QueuedSound> g_soundQueue;
// The descriptor (game thread only): a zeroed block in mod memory, only the u32 at +0x10 = the event id. 0x40 bytes zeroed (the
// play reads +0x00..+0x1F: u16 flags +0x00, id +0x10, u32 +0x14, range +0x18, bytes +0x1C / +0x1D, u16 +0x1E -- all 0 here).
alignas(16) unsigned char g_desc[0x40];

// (a function of its own: the game's call in __try, no C++ objects to unwind -- MSVC C2712)
bool CallPlay2D(uintptr_t fn, void* desc, uint64_t* ret)
{
    __try
    {
        *ret = reinterpret_cast<uint64_t (*)(void*)>(fn)(desc);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

} // namespace

int MomentIndex(const char* name)
{
    for (int i = 0; name && i < kMoments; ++i)
        if (!strcmp(name, kMomentNames[i]))
            return i;
    return -1;
}

void EnsureLoaded()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_loaded)
        return;
    g_loaded = true;
    ParseFile((ModuleFolder() + kFileName).c_str());
    g_generation.fetch_add(1);
}

bool Get(unsigned key, Profile* out)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_profiles.find(key);
    if (it == g_profiles.end())
        return false;
    *out = it->second;
    return true;
}

unsigned Generation() { return g_generation.load(std::memory_order_relaxed); }

void WriteTextAsync(const char* fileName, const char* text)
{
    std::string path = ModuleFolder() + fileName, body = text ? text : "";
    std::thread([path = std::move(path), body = std::move(body)]() {
        std::lock_guard<std::mutex> lock(g_fileMutex);
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "w") == 0 && f)
        {
            fwrite(body.data(), 1, body.size(), f);
            fclose(f);
        }
        else
            BPVR_LOG("reload learn: could not write %s", path.c_str());
    }).detach();
}

void Put(const Profile& p)
{
    std::string text;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_profiles[p.key] = p;
        text = Serialize(g_profiles);
    }
    g_generation.fetch_add(1);
    WriteTextAsync(kFileName, text.c_str());
}

uint32_t SoundForAny(const char* moment, const char* kind, unsigned exceptKey, unsigned* fromKey)
{
    const int m = MomentIndex(moment);
    if (m < 0)
        return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    uint32_t any = 0;
    unsigned anyKey = 0;
    for (const auto& kv : g_profiles)
    {
        if (kv.first == exceptKey)
            continue;
        const Profile& p = kv.second;
        for (int i = 0; i < p.soundN && i < kMaxSounds; ++i)
            if (p.sounds[i].moment == m && p.sounds[i].id)
            {
                if (kind && *kind && !strcmp(p.kind, kind))
                {
                    if (fromKey)
                        *fromKey = kv.first;
                    return p.sounds[i].id; // (the same kind of gun first)
                }
                if (!any)
                {
                    any = p.sounds[i].id;
                    anyKey = kv.first;
                }
                break;
            }
    }
    if (fromKey)
        *fromKey = anyKey;
    return any;
}

uint32_t SoundFor(const Profile& p, const char* moment)
{
    const int m = MomentIndex(moment);
    for (int i = 0; m >= 0 && i < p.soundN && i < kMaxSounds; ++i)
        if (p.sounds[i].moment == m && p.sounds[i].id)
            return p.sounds[i].id;
    return 0;
}

double Seconds()
{
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(freq.QuadPart);
}

bool Recording() { return g_rec.load(std::memory_order_relaxed); }

void BeginEvents()
{
    {
        std::lock_guard<std::mutex> lock(g_evMutex);
        g_events.clear();
        g_seen.clear();
        g_otherLogs = g_bLogs = 0;
    }
    for (int i = 0; i < kSites; ++i)
        g_reads[i] = g_nonEmpty[i] = g_new[i] = 0;
    for (auto& x : g_newByStage)
        x = 0;
    g_recStart.store(Seconds());
    g_rec.store(true);
}

void EndEvents()
{
    g_rec.store(false);
    static const char* const kSiteName[kSites] = {"player stages", "gun stages", "player at the frame callback", "gun at the frame callback"};
    char line[600];
    size_t used = 0;
    for (int i = 0; i < kSites; ++i)
        used += snprintf(line + used, sizeof(line) - used, "%s%s %u reads / %u non-empty / %u new", i ? "; " : "", kSiteName[i], g_reads[i].load(),
                         g_nonEmpty[i].load(), g_new[i].load());
    BPVR_LOG("reload learn: the animation event queue (comp+0x130) -- %s; new by edit point 2 / 3 / 6: %u / %u / %u (gun's: same counters)", line,
             g_newByStage[2].load(), g_newByStage[3].load(), g_newByStage[6].load());
}

void SampleQueue(uintptr_t comp, int site, int stage)
{
    if (!g_rec.load(std::memory_order_relaxed) || !comp || site < 0 || site >= kSites)
        return;
    uintptr_t arr = 0;
    uint16_t n = 0;
    if (Seconds() - g_recStart.load(std::memory_order_relaxed) > 8.0)
        return; // (a stalled recording: see g_recStart)
    if (!game::Read(comp + kQueue, &arr) || !game::Read(comp + kQueueCount, &n))
        return;
    g_reads[site].fetch_add(1, std::memory_order_relaxed);
    if (!arr || !n || (arr & 7))
        return;
    g_nonEmpty[site].fetch_add(1, std::memory_order_relaxed);
    n = std::min<uint16_t>(n, 64);
    uintptr_t evs[64];
    if (!game::ReadBytes(arr, evs, sizeof(uintptr_t) * n))
        return;
    const double t = Seconds();
    const uintptr_t base = game::Base();
    std::lock_guard<std::mutex> lock(g_evMutex);
    for (unsigned i = 0; i < n; ++i)
    {
        const uintptr_t ev = evs[i];
        uintptr_t vt = 0;
        if (!ev || (ev & 7) || !game::Read(ev, &vt))
            continue;
        const int cls = vt == game::HostAddr(kAudioEventVt) ? 1 : vt == game::HostAddr(kSoundBVt) ? 2 : vt == game::HostAddr(kSoundCVt) ? 3 : 0;
        // DEDUPE (the same event object -- the clip's own -- read at several stages / frames before the dispatch clears it): once
        // per 0.25 s.
        bool again = false;
        for (Seen& s : g_seen)
            if (s.ev == ev)
            {
                again = t - s.last < 0.25;
                s.last = t;
                break;
            }
        if (again)
            continue;
        if (std::none_of(g_seen.begin(), g_seen.end(), [ev](const Seen& s) { return s.ev == ev; }) && g_seen.size() < 512)
            g_seen.push_back({ev, t});
        if (!cls)
        {
            if (g_otherLogs < 12)
            {
                ++g_otherLogs;
                BPVR_LOG("reload learn: a queued event of another class (vtable GRB.exe+%llX -- a contact event or unknown) at %s %d", vt >= base ? static_cast<unsigned long long>(vt - base) : 0ull,
                         site == kSitePlayerStage || site == kSitePlayerFrame ? "the player's" : "the gun's", stage);
            }
            continue;
        }
        EventRec r;
        r.t = t;
        r.ev = ev;
        r.cls = cls;
        r.site = site;
        r.stage = stage;
        uintptr_t data = 0, cond = 0;
        game::Read(ev + 0x08, &data);
        game::Read(ev + 0x10, &cond);
        game::Read(ev + 0x18, &r.delay);
        if (!(r.delay >= 0.0f && r.delay < 10.0f))
            r.delay = 0.0f;
        r.condition = cond != 0;
        if (cls == 1 && data && !(data & 3))
            game::Read(data + 0x30, &r.id);
        else if (cls == 2 && data && g_bLogs < 8)
        {
            ++g_bLogs;
            uint32_t f[5] = {};
            game::ReadBytes(data + 0x20, f, sizeof(f));
            BPVR_LOG("reload learn: a sound event of class B (vtable GRB.exe+46CAF10, its id field not pinned down): data %p +0x20.. %08X %08X %08X %08X %08X",
                     reinterpret_cast<void*>(data), f[0], f[1], f[2], f[3], f[4]);
        }
        if (g_events.size() < 512)
            g_events.push_back(r);
        g_new[site].fetch_add(1, std::memory_order_relaxed);
        if (stage >= 0 && stage < 8)
            g_newByStage[stage].fetch_add(1, std::memory_order_relaxed);
    }
}

int TakeEvents(EventRec* out, int max)
{
    std::lock_guard<std::mutex> lock(g_evMutex);
    const int n = std::min(max, static_cast<int>(g_events.size()));
    for (int i = 0; i < n; ++i)
        out[i] = g_events[static_cast<size_t>(i)];
    return n;
}

bool GameSoundsUsable()
{
    int s = g_soundState.load(std::memory_order_relaxed);
    if (s)
        return s > 0;
    unsigned char b[32] = {};
    const bool ok = game::ReadBytes(game::HostAddr(kPlay2D), b, sizeof(b)) && !memcmp(b, game::IsVulkanHost() ? game::kPlay2DBytesVk : kPlay2DBytes, sizeof(b));
    int expect = 0;
    if (g_soundState.compare_exchange_strong(expect, ok ? 1 : -1))
        BPVR_LOG("reload learn: the game's 2D sound play GRB.exe+10E3B00 %s", ok ? "matches the analysed build: the game's own reload sounds can be played"
                                                                                 : "DIFFERS from the analysed build: the game's sounds stay off (the WAVs play)");
    return g_soundState.load() > 0;
}

bool QueueGameSound(uint32_t id, const char* why)
{
    if (!id || !GameSoundsUsable())
        return false;
    std::lock_guard<std::mutex> lock(g_soundMutex);
    if (g_soundQueue.size() >= 8)
        g_soundQueue.erase(g_soundQueue.begin()); // (the frame callback silent: never a backlog)
    QueuedSound q{id, Seconds(), ""};
    snprintf(q.why, sizeof(q.why), "%s", why ? why : "");
    g_soundQueue.push_back(q);
    g_soundPending.store(true, std::memory_order_release);
    return true;
}

void GameCalls()
{
    if (!g_soundPending.load(std::memory_order_acquire))
        return; // (idle: one atomic load)
    if (game::InPresent())
        return; // (never from the Present fallback's FrameUpdate; the frame callback only)
    std::vector<QueuedSound> take;
    {
        std::lock_guard<std::mutex> lock(g_soundMutex);
        take.swap(g_soundQueue);
        g_soundPending.store(false, std::memory_order_release);
    }
    static int logs = 0;
    static DWORD thread = 0;
    const double now = Seconds();
    for (const QueuedSound& q : take)
    {
        if (g_soundState.load() <= 0)
            return;
        if (now - q.at > 0.5)
        {
            if (logs < 40)
            {
                ++logs;
                BPVR_LOG("reload learn: game sound 0x%08X (%s) dropped -- queued %.0f ms ago (the frame callback was silent)", q.id, q.why, (now - q.at) * 1000.0);
            }
            continue;
        }
        memset(g_desc, 0, sizeof(g_desc));
        memcpy(g_desc + 0x10, &q.id, sizeof(q.id));
        uint64_t ret = 0;
        if (!CallPlay2D(game::HostAddr(kPlay2D), g_desc, &ret))
        {
            g_soundState.store(-1);
            BPVR_LOG("reload learn: the game's 2D sound play GRB.exe+10E3B00 FAULTED on event 0x%08X (%s) -- the game's sounds are OFF for this session "
                     "(the mechanism sounds play the WAVs)",
                     q.id, q.why);
            return;
        }
        // (2026-12-25: the auditions have their own 40 lines, so the reloads' posts after them are still logged -- 200)
        static int auditionLogs = 0;
        const bool audition = !strncmp(q.why, "audition", 8);
        int& cap = audition ? auditionLogs : logs;
        if (cap < (audition ? 40 : 200))
        {
            ++cap;
            if (!thread)
                thread = GetCurrentThreadId();
            // (the return value: RAX left by GRB.exe+132B4B0 -- most likely 132B550's result, the playing id or 0; unverified)
            BPVR_LOG("reload learn: game sound 0x%08X (%s) posted through GRB.exe+10E3B00 on thread %lu (first: %lu): returned 0x%llX", q.id, q.why,
                     GetCurrentThreadId(), thread, static_cast<unsigned long long>(ret));
        }
    }
}

} // namespace bpvr::reloadlearn
