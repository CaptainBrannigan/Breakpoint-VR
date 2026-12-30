// WEAPON FEEL (2026-12-24; weaponfeel.h for the design; settings.h kWeaponFeel...; untested). User: "We need to add a weightiness
// and recoil to guns. We can base the weight on the weapon's handling stat ... that sense of lagging behind movement is a good place
// to start. If you know of other ways to give a sense of weight to a weapon held in hand please add them as testing alternatives."
//
// The game's numbers (static, Ghidra on GRB_dump.exe; analysis\weapon-weight_*.txt; FUNCTION_MAP "Weapon weight and recoil"):
// every per-weapon recoil / aim-time value the game uses is read through the player's stat object's slot +0xE0 (the generic
// weapon-stat getter GRB.exe+26D9E30 -> [[statComp+0x48]] vt+0xE0(statObj, descriptor)) -- the slot the mod already wraps for the
// move speeds (game.cpp StatHook). So OnStat sees the game's own reads and keeps the values; nothing is called or written. The
// descriptors are heap pointers in .arch globals (the weapon block GRB.exe+5B144A8..+5B14758, bound by GRB.exe+26E4D70):
//   +5B14558 vertical recoil per shot (deg; AddKick GRB.exe+36A5B90 rolls the kick's pitch in [min x V, V])
//   +5B14548 / +5B14550 horizontal recoil right / left (deg; yaw = rand x R - rand x L)
//   +5B14540 the overall recoil multiplier
//   +5B145C0 the aim-down-sights time (s; x 30000 game ticks for the aim-state timer GRB.exe+3659AC0) -- the core of "handling"
//   +5B145C8 (corrected 2026-12-24: the optic zoom record's split, not a "base value" of the aim time); +5B145B0 the ADS zoom rate
// Which UI bar the game calls "Handling" is set in data (enum 1/2 inferred, medium confidence): the census below logs what the
// stat object is asked, so one session settles it.
// (2026-12-24, the game's own stats read from the table; user: "This was my original intention, I would prefer to use the game's
// stats".) With ADS from alignment the game itself almost never reads the ADS time, so every gun fell back to its length. Now GunFrame
// reads the stats the way the game's own getter does (GRB.exe+26DA450 -> GRB.exe+263AA60: the stat object's float table at +0x160,
// count u16 +0x16A, guarded by the lock word +0x150; analysis\weaponstat_*.txt), every 250 ms per weapon and on a weapon change,
// from (A) the player's stat object (game.cpp's, the one StatHook wraps: the current weapon's values, base + attachments), else (B)
// the held item's own stat object (item+0xD8 -> S, S+0xC8 -> X, X+0xA0 -> SO), else (C) the raw firearm data (base only: F+0x3E4 the
// ADS time, RP+0x7C / +0x80 / +0x84 the vertical / right / left recoil, the multiplier RP+0x108 when RP+0x10D is set, else F+0x3AC).
// Reads only: no game call, no write. The game's own read (OnStat) still wins while it is fresh, and is compared with the scan in the log.

#include "weaponfeel.h"

#include "game.h"
#include "log.h"
#include "settings.h"
#include "vr_input.h"
#include "vr_runtime.h"

#include "../vr/bp_math.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>

namespace bpvr::weaponfeel {
namespace {

using game::Base;
using game::CanonRva;
using game::HostAddr;
using game::Read;
using game::ReadBytes;

constexpr float kDeg = 0.017453293f;
constexpr float kE = 2.7182818f;

// ---- the stats ----
enum StatId
{
    kRecoilMult,
    kRecoilRight,
    kRecoilLeft,
    kRecoilVert,
    kAimTime,
    kAimBase,
    kZoomRate,
    kStatCount
};
constexpr uintptr_t kStatGlobal[kStatCount] = {0x5B14540, 0x5B14548, 0x5B14550, 0x5B14558, 0x5B145C0, 0x5B145C8, 0x5B145B0};
const char* const kStatName[kStatCount] = {"recoil x", "recoil right", "recoil left", "recoil vertical", "aim time", "aim time base", "zoom rate"};
std::atomic<uintptr_t> g_desc[kStatCount];
// The weapon descriptor block, for the census's labels (87 globals).
constexpr uintptr_t kBlockFirst = 0x5B144A8, kBlockLast = 0x5B14758;
constexpr int kBlockN = static_cast<int>((kBlockLast - kBlockFirst) / 8 + 1);
std::atomic<uintptr_t> g_blockDesc[kBlockN];
std::atomic<bool> g_haveDesc{false};

struct WeaponStats
{
    float v[kStatCount] = {};
    bool have[kStatCount] = {};
    long long reads[kStatCount] = {};
};
std::mutex g_statsMutex;
std::map<unsigned, WeaponStats> g_stats; // per weapon key (WEAPON PROFILES)
std::atomic<unsigned> g_curKey{0};
std::atomic<float> g_curStat[kStatCount];
std::atomic<bool> g_curHave[kStatCount];
std::atomic<long long> g_kickReads{0}; // the vertical recoil read: AddKick ran (a shot), the secondary shot signal
// (2026-12-24, the stats from the table) Where g_curStat[k] came from: 'A' / 'B' / 'C' the scan's path, 'G' the game's own read,
// 0 seen before (this weapon key's entry) or none. The scan's last value per stat, for OnStat's comparison; when the game last read it.
std::atomic<char> g_curSrc[kStatCount];
std::atomic<float> g_scanVal[kStatCount];
std::atomic<bool> g_scanHave[kStatCount];
std::atomic<char> g_scanPath[kStatCount];
std::atomic<unsigned long long> g_gameReadMs[kStatCount];

// ---- the census: every distinct descriptor the player's stat object is asked while the feel is on ----
constexpr int kCensusSlots = 128;
struct CensusSlot
{
    std::atomic<uintptr_t> desc{0};
    std::atomic<uintptr_t> ret{0};
    std::atomic<float> last{0.0f}, lo{0.0f}, hi{0.0f};
    std::atomic<long long> n{0};
    std::atomic<bool> logged{false};
};
CensusSlot g_census[kCensusSlots];
std::atomic<int> g_censusFull{0};

// ---- game thread -> the solve ----
std::atomic<long long> g_shots{0};
std::atomic<unsigned long long> g_lastShotMs{0}, g_gunFrameMs{0};
std::atomic<bool> g_inHands{false}, g_twoHanded{false}, g_pistol{false};
// RELOAD MECHANICS (merged): ReloadMechFrame -> the solve (gun frame; impulses summed until taken, targets the latest).
std::atomic<float> g_mechImp[6]{}, g_mechTgt[6]{};
std::atomic<unsigned long long> g_mechTgtMs{0};
std::atomic<int> g_hand{1};
std::atomic<float> g_weight{0.5f};
std::atomic<float> g_classPitchDeg{1.0f}, g_classPushCm{1.5f};
std::atomic<float> g_minFrac{0.6f};       // the kick's least share of V (RP+0xD8 when it reads as a fraction, else 0.6)
std::atomic<float> g_recoilNorm{0.4f};    // 0..1, the vibration's strength share
std::atomic<float> g_gameKickPitch{0.0f}, g_gameKickYaw{0.0f}; // NoRecoilFrame -> the solve (degrees, summed until taken; pitch = muzzle
                                                                // RISE only, already signed and windowed by NoteGameKick)
std::atomic<float> g_kickTimeS{0.15f};    // the gun's kick time (RP+0xC4 when it reads as seconds, else 0.15): the measured kick's window

// ---- the solve -> the logs / ADS hold ----
std::atomic<unsigned long long> g_lastKickMs{0};
std::atomic<long long> g_impulses{0};
std::atomic<float> g_lagCmMax{0.0f}, g_lagDegMax{0.0f}, g_kickDegMax{0.0f}, g_pushCmMax{0.0f}, g_droopDegNow{0.0f};
std::atomic<int> g_lastSource{-1}; // the last kick's source: 0 stats, 1 class, 2 measured

unsigned long long NowMs() { return GetTickCount64(); }

double NowS()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void AtomicAdd(std::atomic<float>& a, float v)
{
    float cur = a.load(std::memory_order_relaxed);
    while (!a.compare_exchange_weak(cur, cur + v, std::memory_order_relaxed))
    {
    }
}
void AtomicMax(std::atomic<float>& a, float v)
{
    float cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed))
    {
    }
}

uint32_t g_rng = 0x9E3779B9u;
float Rand01()
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return static_cast<float>(g_rng >> 8) * (1.0f / 16777216.0f);
}

// A handle at `at` (Anvil: entity = (*(int*)(h+0xc) < 0) ? *h : 0), as game.cpp ResolveHandle. Read only.
uintptr_t Resolve(uintptr_t at)
{
    uintptr_t p = 0, o = 0;
    int f = 0;
    if (!Read(at, &p) || p < 0x10000 || !Read(p + 0xC, &f) || f >= 0 || !Read(p, &o))
        return 0;
    return o;
}

int BlockIndexOf(uintptr_t desc)
{
    for (int i = 0; i < kBlockN; ++i)
        if (g_blockDesc[i].load(std::memory_order_relaxed) == desc)
            return i;
    return -1;
}

void CensusNote(uintptr_t desc, float value, uintptr_t ret)
{
    const size_t h = static_cast<size_t>(((desc >> 4) * 0x9E3779B97F4A7C15ull) >> 40);
    for (int probe = 0; probe < kCensusSlots; ++probe)
    {
        CensusSlot& s = g_census[(h + probe) & (kCensusSlots - 1)];
        uintptr_t d = s.desc.load(std::memory_order_relaxed);
        if (d == 0)
        {
            if (!s.desc.compare_exchange_strong(d, desc))
            {
                if (d != desc)
                    continue; // (another thread took it for another descriptor)
            }
            else
            {
                s.ret.store(ret, std::memory_order_relaxed);
                s.lo.store(value, std::memory_order_relaxed);
                s.hi.store(value, std::memory_order_relaxed);
            }
        }
        else if (d != desc)
            continue;
        s.last.store(value, std::memory_order_relaxed);
        if (value < s.lo.load(std::memory_order_relaxed))
            s.lo.store(value, std::memory_order_relaxed);
        if (value > s.hi.load(std::memory_order_relaxed))
            s.hi.store(value, std::memory_order_relaxed);
        s.n.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_censusFull.fetch_add(1, std::memory_order_relaxed);
}

// The game thread (GunFrame): each newly seen descriptor once (capped), and a summary of the known ones every 20 s while firing.
void CensusLog(unsigned key)
{
    static int newLogs = 0;
    for (CensusSlot& s : g_census)
    {
        const uintptr_t d = s.desc.load(std::memory_order_relaxed);
        if (!d || s.logged.load(std::memory_order_relaxed) || newLogs >= 160)
            continue;
        s.logged.store(true, std::memory_order_relaxed);
        ++newLogs;
        const int bi = BlockIndexOf(d);
        const uintptr_t ret = s.ret.load(std::memory_order_relaxed);
        const char* name = "";
        for (int k = 0; k < kStatCount; ++k)
            if (g_desc[k].load(std::memory_order_relaxed) == d)
                name = kStatName[k];
        char where[48] = "not in the weapon block";
        if (bi >= 0)
            snprintf(where, sizeof(where), "global GRB.exe+%llX", static_cast<unsigned long long>(kBlockFirst + 8 * static_cast<uintptr_t>(bi)));
        BPVR_LOG("weapon feel stat census: descriptor %p (%s%s%s) = %.4f, asked from GRB.exe+%llX (weapon %08X)%s", reinterpret_cast<void*>(d), where,
                 *name ? ", " : "", name, s.last.load(std::memory_order_relaxed),
                 ret >= Base() ? static_cast<unsigned long long>(ret - Base()) : 0ull, key,
                 newLogs == 160 ? " -- the last new-descriptor line this session" : "");
    }
}

void CensusSummary(unsigned key)
{
    static int logs = 0;
    if (logs >= 30)
        return;
    ++logs;
    char line[1400];
    size_t used = 0;
    int shown = 0;
    for (CensusSlot& s : g_census)
    {
        const uintptr_t d = s.desc.load(std::memory_order_relaxed);
        if (!d || used + 80 > sizeof(line))
            continue;
        const int bi = BlockIndexOf(d);
        if (bi < 0)
            continue; // (the weapon block's only: the posture / other stats are not this feature's)
        used += static_cast<size_t>(snprintf(line + used, sizeof(line) - used, " +%llX=%.3f[%.3f..%.3f]x%lld",
                                             static_cast<unsigned long long>(kBlockFirst + 8 * static_cast<uintptr_t>(bi)),
                                             s.last.load(std::memory_order_relaxed), s.lo.load(std::memory_order_relaxed),
                                             s.hi.load(std::memory_order_relaxed), s.n.load(std::memory_order_relaxed)));
        ++shown;
    }
    BPVR_LOG("weapon feel stat census (weapon %08X, the weapon block's descriptors seen, value [lo..hi] x reads; GRB.exe offsets):%s%s%s", key,
             shown ? line : " none yet", g_censusFull.load() ? " (census table full)" : "", logs == 30 ? " -- the last summary this session" : "");
}

// The firearm data chain, once per weapon (read only; FUNCTION_MAP "Weapon weight and recoil" 2): S = Resolve(item+0xD8) (the
// attachment state object, vtable GRB.exe+4877FD0), F = Resolve(S+0x80) (S's slot +0xB8 GRB.exe+1369F20 returns it), RP =
// Resolve(F+0x290) (the recoil parameters). RP+0xD8 (the kick's least vertical share) is used when it reads as a fraction.
void FirearmChain(uintptr_t item, unsigned key)
{
    static int logs = 0;
    const uintptr_t S = item ? Resolve(item + 0xD8) : 0;
    const uintptr_t F = S ? Resolve(S + 0x80) : 0;
    const uintptr_t RP = F ? Resolve(F + 0x290) : 0;
    float minFrac = 0.6f;
    float rp[0x124 / 4] = {};
    const bool haveRp = RP && ReadBytes(RP, rp, sizeof(rp));
    if (haveRp)
    {
        const float f = rp[0xD8 / 4];
        if (std::isfinite(f) && f >= 0.0f && f <= 1.0f)
            minFrac = f;
    }
    g_minFrac.store(minFrac, std::memory_order_relaxed);
    {
        const float kt = haveRp ? rp[0xC4 / 4] : 0.0f;
        g_kickTimeS.store(std::isfinite(kt) && kt >= 0.02f && kt <= 1.0f ? kt : 0.15f, std::memory_order_relaxed);
    }
    if (logs >= 24)
        return;
    ++logs;
    uintptr_t vtS = 0, vtF = 0, vtR = 0;
    Read(S, &vtS);
    Read(F, &vtF);
    Read(RP, &vtR);
    auto rel = [](uintptr_t v) { return v >= Base() && v < Base() + 0x8000000 ? static_cast<unsigned long long>(v - Base()) : 0ull; };
    BPVR_LOG("weapon feel: weapon %08X item %p -> state S %p (vtable GRB.exe+%llX; expected +4877FD0) -> firearm F %p (vtable GRB.exe+%llX) -> recoil "
             "parameters RP %p (vtable GRB.exe+%llX)%s",
             key, reinterpret_cast<void*>(item), reinterpret_cast<void*>(S), rel(vtS), reinterpret_cast<void*>(F), rel(vtF), reinterpret_cast<void*>(RP),
             rel(vtR), haveRp ? "" : ": not read");
    if (!haveRp)
        return;
    BPVR_LOG("weapon feel: RP %08X: +0xC4 kick time %.4f s, +0xD8 least vertical share %.4f (used %.2f), +0xDC layer blend %.4f, +0xC8 / +0xCC "
             "max angles %.4f / %.4f, +0xB4 push back %.4f, +0x9C %.4f, +0xA4 %.4f, +0xB8 / +0xBC %.4f / %.4f, +0x7C / +0x80 / +0x84 %.4f / %.4f / %.4f",
             key, rp[0xC4 / 4], rp[0xD8 / 4], minFrac, rp[0xDC / 4], rp[0xC8 / 4], rp[0xCC / 4], rp[0xB4 / 4], rp[0x9C / 4], rp[0xA4 / 4], rp[0xB8 / 4],
             rp[0xBC / 4], rp[0x7C / 4], rp[0x80 / 4], rp[0x84 / 4]);
    for (int row = 0; row < 0x120; row += 0x30)
    {
        char line[400];
        size_t used = 0;
        for (int o = row; o < row + 0x30 && o < 0x120; o += 4)
            used += static_cast<size_t>(snprintf(line + used, sizeof(line) - used, " %03X:%.4g", o, rp[o / 4]));
        BPVR_LOG("weapon feel: RP %08X floats%s", key, line);
    }
}

float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---- (2026-12-24) THE GAME'S OWN STATS, READ FROM THE STAT TABLE (reads only; see the top comment) ----
constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr int kScanN = 5;
constexpr StatId kScanId[kScanN] = {kAimTime, kRecoilVert, kRecoilRight, kRecoilLeft, kRecoilMult}; // (the log's order: ADS V R L mult)

// One descriptor's value in a stat object's float table, as the game's getter GRB.exe+263AA60 finds it: the lock word obj+0x150 (a
// writer holds it while (lock & 0x7FF00000) != 0: skipped, tried again next time), the entry pointers arr = [obj+0x160], n = u16
// [obj+0x16A]; each entry: +0 the descriptor, +8 the float; the first non-null entry with desc. Missing = not found (the game returns
// 0.0 then: missing here, never 0) or not finite. The lock word is read again after the scan (a writer in between: discarded).
// (2026-12-24, review) Three answers, not two: Locked (a writer holds the table, or it could not be read -- a table being rebuilt on a
// weapon or attachment change) is kept apart from Missing, so ReadGunStats holds that stat for this read instead of taking it from
// the next path (B, or C's base value without attachments) for 250 ms.
enum class Scan
{
    Found,
    Missing,
    Locked
};
Scan ScanStat(uintptr_t obj, uintptr_t desc, float* value, unsigned* count = nullptr)
{
    if (count)
        *count = 0;
    if (!obj || !desc)
        return Scan::Missing;
    uint32_t lock = 0;
    uintptr_t arr = 0;
    uint16_t n = 0;
    if (!Read(obj + 0x150, &lock) || (lock & 0x7FF00000u) || !Read(obj + 0x160, &arr) || !Read(obj + 0x16A, &n))
        return Scan::Locked;
    if (count)
        *count = n;
    if (n == 0)
        return Scan::Missing;
    if (n >= 1024 || arr < 0x10000)
        return Scan::Locked;
    uintptr_t ptrs[1024];
    if (!ReadBytes(arr, ptrs, n * sizeof(uintptr_t)))
        return Scan::Locked;
    bool found = false, unreadable = false;
    float v = 0.0f;
    for (unsigned i = 0; i < n && !found; ++i)
    {
        if (!ptrs[i])
            continue;
        uintptr_t d = 0;
        if (!Read(ptrs[i], &d))
        {
            unreadable = true;
            continue;
        }
        if (d != desc)
            continue;
        found = Read(ptrs[i] + 8, &v);
        if (!found)
            unreadable = true;
    }
    if (!Read(obj + 0x150, &lock) || (lock & 0x7FF00000u))
        return Scan::Locked;
    if (!found)
        return unreadable ? Scan::Locked : Scan::Missing;
    if (!std::isfinite(v))
        return Scan::Missing;
    *value = v;
    return Scan::Found;
}

// The sane range per scanned stat (kScanId's order): the ADS time in seconds, recoil in degrees, the multiplier.
bool ScanSane(int i, float v)
{
    if (!std::isfinite(v))
        return false;
    switch (i)
    {
    case 0:
        return v >= 0.03f && v <= 3.0f;
    case 1:
        return v >= 0.0f && v < 20.0f;
    case 2:
    case 3:
        return std::fabs(v) < 20.0f;
    default:
        return v >= 0.01f && v <= 10.0f;
    }
}

const char* SrcName(char c)
{
    switch (c)
    {
    case 'A':
        return "stat table";
    case 'B':
        return "the gun's stat table";
    case 'C':
        return "firearm data";
    case 'G':
        return "the game's read";
    default:
        return "seen before";
    }
}

// One read of every path (for the choice and the log).
struct StatRead
{
    uintptr_t item = 0, S = 0, X = 0, SO = 0, chr = 0, F = 0, RP = 0;
    unsigned vtX = 0, vtSO = 0, nSO = 0, nChr = 0, flag10D = 0;
    int stateX = -1; // (-1: not read)
    float so[kScanN], ch[kScanN], c[kScanN];
    float f3E4 = kNaN, f3AC = kNaN, rp7C = kNaN, rp80 = kNaN, rp84 = kNaN, rp108 = kNaN;
    float used[kScanN];
    char path[kScanN] = {};
    bool chLock[kScanN] = {}, soLock[kScanN] = {}; // (2026-12-24, review) that object's table was locked or unreadable for the stat
    bool held[kScanN] = {};                        // the path to use was locked: the stat is left as it was for this read
};

unsigned RelVt(uintptr_t vt) { return vt >= Base() && vt < Base() + 0x8000000 ? static_cast<unsigned>(CanonRva(vt - Base())) : 0u; }

// The game thread (GunFrame). preferItem: just after a weapon change the player's stat object may still hold the previous weapon's
// table for a few frames, so the held item's own (B) goes first then.
void ReadGunStats(uintptr_t item, bool preferItem, StatRead* r)
{
    for (int i = 0; i < kScanN; ++i)
        r->so[i] = r->ch[i] = r->c[i] = r->used[i] = kNaN;
    r->item = item;
    uintptr_t desc[kScanN];
    for (int i = 0; i < kScanN; ++i)
        desc[i] = g_desc[kScanId[i]].load(std::memory_order_relaxed);
    // (A) the player's stat object
    r->chr = game::PlayerStatObject();
    if (r->chr)
        for (int i = 0; i < kScanN; ++i)
        {
            float v = 0.0f;
            unsigned n = 0;
            const Scan s = ScanStat(r->chr, desc[i], &v, &n);
            if (s == Scan::Found)
                r->ch[i] = v;
            r->chLock[i] = s == Scan::Locked;
            if (n)
                r->nChr = n;
        }
    // (B) the item's own: S = Resolve(item+0xD8) (vtable GRB.exe+4877FD0), X = [S+0xC8] (vtable GRB.exe+4880608), SO = [X+0xA0]
    // (vtable GRB.exe+4886730, or GRB.exe+48869C0 / GRB.exe+488D230 with the same table; any other: not scanned)
    r->S = item ? Resolve(item + 0xD8) : 0;
    uintptr_t vt = 0;
    if (r->S && Read(r->S + 0xC8, &r->X) && r->X >= 0x10000)
    {
        if (Read(r->X, &vt))
            r->vtX = RelVt(vt);
        Read(r->X + 0xD0, &r->stateX);
        if (Read(r->X + 0xA0, &r->SO) && r->SO >= 0x10000 && Read(r->SO, &vt))
        {
            r->vtSO = RelVt(vt);
            if (r->vtSO == 0x4886730 || r->vtSO == 0x48869C0 || r->vtSO == 0x488D230)
                for (int i = 0; i < kScanN; ++i)
                {
                    float v = 0.0f;
                    unsigned n = 0;
                    const Scan s = ScanStat(r->SO, desc[i], &v, &n);
                    if (s == Scan::Found)
                        r->so[i] = v;
                    r->soLock[i] = s == Scan::Locked;
                    if (n)
                        r->nSO = n;
                }
        }
        else if (r->SO < 0x10000)
            r->SO = 0;
    }
    else
        r->X = 0;
    // (C) the raw firearm data (base only): F = Resolve(S+0x80), RP = Resolve(F+0x290)
    r->F = r->S ? Resolve(r->S + 0x80) : 0;
    r->RP = r->F ? Resolve(r->F + 0x290) : 0;
    if (r->F)
    {
        Read(r->F + 0x3E4, &r->f3E4);
        Read(r->F + 0x3AC, &r->f3AC);
    }
    unsigned char flag = 0;
    if (r->RP)
    {
        Read(r->RP + 0x7C, &r->rp7C);
        Read(r->RP + 0x80, &r->rp80);
        Read(r->RP + 0x84, &r->rp84);
        Read(r->RP + 0x108, &r->rp108);
        if (Read(r->RP + 0x10D, &flag))
            r->flag10D = flag;
    }
    r->c[0] = r->f3E4;
    r->c[1] = r->rp7C;
    r->c[2] = r->rp80;
    r->c[3] = r->rp84;
    r->c[4] = r->RP ? (flag ? r->rp108 : r->f3AC) : kNaN;
    // the choice per stat: A, else B, else C (B first just after a weapon change); each only when present and sane. (2026-12-24,
    // review) A path whose table is locked (being rebuilt) stops the choice there: the stat is held as it was for this read (FileGunStats
    // leaves it, the next 250 ms read tries again) instead of falling through to the next path's value for 250 ms.
    for (int i = 0; i < kScanN; ++i)
    {
        const float* src[3] = {r->ch, r->so, r->c};
        const bool* locked[3] = {r->chLock, r->soLock, nullptr};
        const char names[3] = {'A', 'B', 'C'};
        const int order[3] = {preferItem ? 1 : 0, preferItem ? 0 : 1, 2};
        for (const int o : order)
        {
            if (ScanSane(i, src[o][i]))
            {
                r->used[i] = src[o][i];
                r->path[i] = names[o];
                break;
            }
            if (locked[o] && locked[o][i])
            {
                r->held[i] = true;
                break;
            }
        }
    }
}

// Files the read for this weapon key: the current stats (unless the game read that stat itself within the last 250 ms -- its value
// is the authoritative one and stays) and the key's entry. A stat found nowhere is left as it was; a held one (its table locked)
// is not touched at all.
void FileGunStats(unsigned key, const StatRead& r)
{
    const unsigned long long now = NowMs();
    std::lock_guard<std::mutex> lock(g_statsMutex);
    WeaponStats* w = key ? &g_stats[key] : nullptr;
    for (int i = 0; i < kScanN; ++i)
    {
        const int k = kScanId[i];
        if (r.held[i])
            continue;
        if (!r.path[i])
        {
            g_scanHave[k].store(false, std::memory_order_relaxed);
            continue;
        }
        g_scanVal[k].store(r.used[i], std::memory_order_relaxed);
        g_scanPath[k].store(r.path[i], std::memory_order_relaxed);
        g_scanHave[k].store(true, std::memory_order_relaxed);
        const unsigned long long game = g_gameReadMs[k].load(std::memory_order_relaxed);
        if (game && now - game < 250 && g_curSrc[k].load(std::memory_order_relaxed) == 'G')
            continue;
        g_curStat[k].store(r.used[i], std::memory_order_relaxed);
        g_curHave[k].store(true, std::memory_order_relaxed);
        g_curSrc[k].store(r.path[i], std::memory_order_relaxed);
        if (w)
        {
            w->v[k] = r.used[i];
            w->have[k] = true;
        }
    }
}

// Once per weapon key, and again when a used value moves by more than 1% (or one appears / goes); capped.
void LogGunStats(unsigned key, const StatRead& r, float weight)
{
    static int logs = 0;
    static std::map<unsigned, StatRead> logged;
    if (logs >= 200)
        return;
    for (int i = 0; i < kScanN; ++i)
        if (r.held[i])
            return; // (2026-12-24, review) a read with a locked table is not compared or logged; the next one is

    const auto it = logged.find(key);
    bool changed = it == logged.end();
    for (int i = 0; i < kScanN && !changed; ++i)
    {
        const float a = it->second.used[i], b = r.used[i];
        if (std::isfinite(a) != std::isfinite(b))
            changed = true;
        else if (std::isfinite(a) && std::fabs(a - b) > 0.01f * std::max(std::fabs(a), std::fabs(b)))
            changed = true;
    }
    if (!changed)
        return;
    logged[key] = r;
    ++logs;
    auto p = [](uintptr_t v) { return reinterpret_cast<void*>(v); };
    BPVR_LOG("weapon feel stat read: item %p S %p X %p (vt GRB.exe+%X, expect 4880608) SO %p (vt GRB.exe+%X) n=%u state(X+0xD0)=%d | SO: ADS %.3f V %.3f "
             "R %.3f L %.3f mult %.3f | char %p n=%u: ADS %.3f V %.3f R %.3f L %.3f mult %.3f | F %p +3E4 %.3f +3AC %.3f RP %p +7C %.3f +80 %.3f +84 "
             "%.3f +108 %.3f flag10D %u -> used: ADS %.3f (path %c) weight %.2f",
             p(r.item), p(r.S), p(r.X), r.vtX, p(r.SO), r.vtSO, r.nSO, r.stateX, r.so[0], r.so[1], r.so[2], r.so[3], r.so[4], p(r.chr), r.nChr,
             r.ch[0], r.ch[1], r.ch[2], r.ch[3], r.ch[4], p(r.F), r.f3E4, r.f3AC, p(r.RP), r.rp7C, r.rp80, r.rp84, r.rp108, r.flag10D, r.used[0],
             r.path[0] ? r.path[0] : '-', weight);
}

// ---- the solve's own state (one thread: ApplyPoseEdits under g_ikMutex) ----
// The exact critically damped step toward 0 (x the error, v its rate; the target held for dt): no overshoot from rest or a ramp.
void Cd(float& x, float& v, float omega, float dt)
{
    const float e = std::exp(-omega * dt);
    const float a = v + omega * x;
    x = (x + a * dt) * e;
    v = (v - omega * a * dt) * e;
}
void Cd3(Vec3& x, Vec3& v, float omega, float dt)
{
    Cd(x.x, v.x, omega, dt);
    Cd(x.y, v.y, omega, dt);
    Cd(x.z, v.z, omega, dt);
}
// |x| at most m: the part of the rate pushing further out is dropped.
void Clamp3(Vec3& x, Vec3& v, float m)
{
    const float len = Length(x);
    if (len <= m || len < 1e-9f)
        return;
    const Vec3 n = x * (1.0f / len);
    x = n * m;
    const float out = Dot(v, n);
    if (out > 0.0f)
        v = v - n * out;
}
Vec3 LogQ(Quat q)
{
    if (q.w < 0.0f)
        q = Q(-q.x, -q.y, -q.z, -q.w);
    const float s = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z);
    if (s < 1e-7f)
        return V3(2.0f * q.x, 2.0f * q.y, 2.0f * q.z);
    const float ang = 2.0f * std::atan2(s, q.w);
    return V3(q.x, q.y, q.z) * (ang / s);
}
Quat ExpV(const Vec3& r)
{
    const float ang = Length(r);
    if (ang < 1e-7f)
        return NormalizeQ(Q(0.5f * r.x, 0.5f * r.y, 0.5f * r.z, 1.0f));
    return FromAxisAngle(r, ang);
}

struct Lag
{
    bool have = false;
    int hand = -1;
    Vec3 e, ev; // the followed pose's position less the controller's, and its rate (tracking space, rig axes, m)
    Vec3 r, rv; // its rotation off the controller's (rotation vector, world side), and its rate
    Pose last;  // the controller sample the error is against
};
struct Spring
{
    float x = 0.0f, v = 0.0f;
};
struct Solve
{
    double lastT = 0.0;
    Lag lag;
    Spring pitch, yaw, roll, push, settle;
    float mx[6] = {}, mv[6] = {}; // RELOAD MECHANICS' spring (gun frame: turn rad xyz, move m xyz) and its rate
    float droop = 0.0f;
    long long shotsTaken = 0;
    bool haveShots = false, adsWas = false;
} g_solve;

void ResetKick(Solve& s)
{
    s.pitch = s.yaw = s.roll = s.push = s.settle = Spring{};
    s.droop = 0.0f;
    memset(s.mx, 0, sizeof(s.mx));
    memset(s.mv, 0, sizeof(s.mv));
}

} // namespace

void OnShot()
{
    g_shots.fetch_add(1, std::memory_order_relaxed);
    const unsigned long long now = NowMs();
    g_lastShotMs.store(now, std::memory_order_relaxed);
    // VIBRATION (2026-12-24): the gun hand at once (the game thread, right after the provider); the support hand at half while it
    // holds the gun. Stronger and a little longer for a harder-kicking gun.
    if (!settings::kWeaponFeel || !settings::FirstPersonFeatures() || !(settings::kWeaponFeelHaptics > 0.0f) || !g_inHands.load(std::memory_order_relaxed) ||
        now - g_gunFrameMs.load(std::memory_order_relaxed) > 500) // (IkFrame not running: no gun known to be in the hands)
        return;
    const float norm = Clamp(g_recoilNorm.load(std::memory_order_relaxed), 0.0f, 1.0f);
    const float amp = Clamp(settings::kWeaponFeelHaptics * (0.45f + 0.55f * norm), 0.0f, 1.0f);
    const float secs = 0.025f + 0.030f * norm;
    const bool legacy = settings::kWeaponFeelHapticsVia == 1;
    const int hand = g_hand.load(std::memory_order_relaxed);
    vrinput::Haptic(hand, secs, 140.0f, amp, legacy);
    if (g_twoHanded.load(std::memory_order_relaxed))
        vrinput::Haptic(1 - hand, secs, 140.0f, 0.5f * amp, legacy);
}

void OnStat(uintptr_t desc, float value, uintptr_t ret)
{
    if (!desc || !settings::kWeaponFeel)
        return;
    CensusNote(desc, value, ret);
    for (int k = 0; k < kStatCount; ++k)
    {
        if (desc != g_desc[k].load(std::memory_order_relaxed))
            continue;
        if (!std::isfinite(value))
            return;
        if (k == kRecoilVert)
            g_kickReads.fetch_add(1, std::memory_order_relaxed);
        // (2026-12-24 review fix: filed only while the feel's key is current -- first person with GunFrame running; a read in Third
        // Person went into the previous weapon's entry, which then kept the other gun's weight.)
        if (!settings::FirstPersonFeatures() || NowMs() > g_gunFrameMs.load(std::memory_order_relaxed) + 500) // (no underflow on a race)
            return;
        const unsigned key = g_curKey.load(std::memory_order_relaxed);
        g_curStat[k].store(value, std::memory_order_relaxed);
        g_curHave[k].store(true, std::memory_order_relaxed);
        // (2026-12-24, the stats from the table) The game's own read wins over the scan while fresh (FileGunStats leaves it for
        // 250 ms); the ADS time and the vertical recoil are compared with the scan's last value: once per weapon and stat, and on a
        // mismatch over 1% (at most once a second); capped.
        g_curSrc[k].store('G', std::memory_order_relaxed);
        const unsigned long long nowMs = NowMs();
        g_gameReadMs[k].store(nowMs, std::memory_order_relaxed);
        if ((k == kAimTime || k == kRecoilVert) && g_scanHave[k].load(std::memory_order_relaxed))
        {
            static std::atomic<int> cmpLogs{0};
            static std::atomic<unsigned> cmpKey[2];
            static std::atomic<unsigned long long> nextMismatch{0};
            const int slot = k == kAimTime ? 0 : 1;
            const float scan = g_scanVal[k].load(std::memory_order_relaxed);
            const bool mismatch = std::fabs(scan - value) > 0.01f * std::max(std::fabs(scan), std::fabs(value));
            const bool first = cmpKey[slot].exchange(key, std::memory_order_relaxed) != key;
            if (cmpLogs.load(std::memory_order_relaxed) < 40 && (first || (mismatch && nowMs >= nextMismatch.load(std::memory_order_relaxed))))
            {
                if (mismatch)
                    nextMismatch.store(nowMs + 1000, std::memory_order_relaxed);
                const int n = cmpLogs.fetch_add(1, std::memory_order_relaxed) + 1;
                BPVR_LOG("weapon feel: scan %.4f vs the game's read %.4f (desc GRB.exe+%X, path %c)%s", scan, value, static_cast<unsigned>(kStatGlobal[k]),
                         g_scanPath[k].load(std::memory_order_relaxed), n == 40 ? " -- the last of these lines this session" : "");
            }
        }
        if (key)
        {
            std::lock_guard<std::mutex> lock(g_statsMutex);
            WeaponStats& w = g_stats[key];
            w.v[k] = value;
            w.have[k] = true;
            ++w.reads[k];
        }
        return;
    }
}

void RefreshDescriptors()
{
    for (int k = 0; k < kStatCount; ++k)
    {
        uintptr_t d = 0;
        Read(HostAddr(kStatGlobal[k]), &d);
        g_desc[k].store(d, std::memory_order_relaxed);
    }
    for (int i = 0; i < kBlockN; ++i)
    {
        uintptr_t d = 0;
        Read(HostAddr(kBlockFirst) + 8 * static_cast<uintptr_t>(i), &d);
        g_blockDesc[i].store(d, std::memory_order_relaxed);
    }
    if (!g_haveDesc.exchange(true))
        BPVR_LOG("weapon feel: weapon stat descriptors: recoil x %p, right %p, left %p, vertical %p, aim time %p, aim base %p, zoom rate %p",
                 reinterpret_cast<void*>(g_desc[0].load()), reinterpret_cast<void*>(g_desc[1].load()), reinterpret_cast<void*>(g_desc[2].load()),
                 reinterpret_cast<void*>(g_desc[3].load()), reinterpret_cast<void*>(g_desc[4].load()), reinterpret_cast<void*>(g_desc[5].load()),
                 reinterpret_cast<void*>(g_desc[6].load()));
}

void NoteGameKick(float pitchDeg, float yawDeg)
{
    // (2026-12-24 review fix: the per-frame deltas are SIGNED -- 36E0620 moves its kicks along curves, so a falling curve gives a
    // negative delta; fabs() of it turned the game's recovery into more rise.) Now: only the deltas within the gun's kick time after
    // a shot (RP+0xC4, else 0.15 s; + 50 ms) count -- the rest is the game's own recovery, which our springs already do. The game's
    // pitch-UP sign is learnt by vote: each shot's first non-zero pitch delta in that window is its rise. Pitch passes on as the
    // muzzle rise only (sign x delta, the falling part dropped), yaw signed. No sign known yet: pitch dropped. Logged signed (the
    // first 200 non-zero frames while Weapon feel is on) so one session shows the curve's shape and the sign.
    static long long votedShot = -1;
    static int votes = 0, logs = 0;
    if (!std::isfinite(pitchDeg))
        pitchDeg = 0.0f;
    if (!std::isfinite(yawDeg))
        yawDeg = 0.0f;
    if (pitchDeg == 0.0f && yawDeg == 0.0f)
        return;
    const unsigned long long shotMs = g_lastShotMs.load(std::memory_order_relaxed);
    const unsigned long long since = shotMs ? NowMs() - shotMs : ~0ull;
    const float kt = g_kickTimeS.load(std::memory_order_relaxed);
    const unsigned long long windowMs = static_cast<unsigned long long>(Clamp(kt, 0.02f, 1.0f) * 1000.0f) + 50ull;
    const bool inWindow = since <= windowMs;
    const long long shots = g_shots.load(std::memory_order_relaxed);
    if (inWindow && pitchDeg != 0.0f && shots != votedShot)
    {
        votedShot = shots;
        votes = std::max(-20, std::min(20, votes + (pitchDeg > 0.0f ? 1 : -1)));
    }
    const float upSign = votes > 0 ? 1.0f : votes < 0 ? -1.0f : 0.0f;
    const float rise = inWindow ? std::max(0.0f, upSign * pitchDeg) : 0.0f;
    if (inWindow)
    {
        AtomicAdd(g_gameKickPitch, rise);
        AtomicAdd(g_gameKickYaw, yawDeg);
    }
    if (settings::kWeaponFeel && logs < 200)
    {
        ++logs;
        BPVR_LOG("weapon feel: game kick delta pitch %+.4f yaw %+.4f deg, %lld ms after shot %lld (window %llu ms) -> %s; up sign %+.0f (votes %d), rise "
                 "%.4f%s",
                 pitchDeg, yawDeg, since == ~0ull ? -1ll : static_cast<long long>(since), shots, windowMs, inWindow ? "taken" : "dropped", upSign, votes, rise,
                 logs == 200 ? " -- the last of these lines this session" : "");
    }
}

void GunFrame(const GunInfo& g)
{
    const unsigned long long now = NowMs();
    static unsigned long long nextDesc = 0;
    if (now >= nextDesc) // (the descriptors again every 5 s: MoveSpeedFrame does it too once its stat hook is in)
    {
        nextDesc = now + 5000;
        RefreshDescriptors();
    }
    const bool on = settings::kWeaponFeel && settings::FirstPersonFeatures();
    g_gunFrameMs.store(now, std::memory_order_relaxed);
    g_inHands.store(on && g.inHands, std::memory_order_relaxed);
    g_hand.store(g.hand, std::memory_order_relaxed);
    g_twoHanded.store(g.twoHanded, std::memory_order_relaxed);
    g_pistol.store(g.pistol, std::memory_order_relaxed);
    // A new weapon: its stats as seen before (per weapon key). (2026-12-24 review fix: the key is followed even while the feel is off
    // -- Third Person -- so the stats are never filed under the previous weapon.)
    static unsigned lastKey = 0;
    WeaponStats seen;
    bool newKey = false;
    if (g.key && g.key != lastKey)
    {
        lastKey = g.key;
        newKey = true;
        g_curKey.store(g.key, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(g_statsMutex);
            const auto it = g_stats.find(g.key);
            if (it != g_stats.end())
                seen = it->second;
        }
        for (int k = 0; k < kStatCount; ++k)
        {
            g_curStat[k].store(seen.v[k], std::memory_order_relaxed);
            g_curHave[k].store(seen.have[k], std::memory_order_relaxed);
            g_curSrc[k].store(0, std::memory_order_relaxed);
            g_scanHave[k].store(false, std::memory_order_relaxed);
        }
    }
    if (!on)
    {
        snprintf(settings::gWeaponFeelNote, sizeof(settings::gWeaponFeelNote), "%s", settings::kWeaponFeel ? "Third Person: off" : "off");
        return;
    }
    // (2026-12-24) THE GAME'S OWN STATS, READ FROM THE STAT TABLE (ReadGunStats): every 250 ms per weapon, and at once on a weapon
    // (key or item) change; B before A for the first second after a change. The weight and the recoil below then have the gun's ADS
    // time and recoil before the game's first ADS or shot.
    static unsigned long long nextScan = 0, keyChangeMs = 0;
    static uintptr_t scanItem = 0;
    static unsigned scanKey = 0;
    StatRead rd;
    bool haveRd = false;
    if (g.key && g.item)
    {
        const bool change = g.key != scanKey || g.item != scanItem;
        if (change)
        {
            scanKey = g.key;
            scanItem = g.item;
            keyChangeMs = now;
        }
        if (change || now >= nextScan)
        {
            nextScan = now + 250;
            ReadGunStats(g.item, now - keyChangeMs < 1000, &rd);
            FileGunStats(g.key, rd);
            haveRd = true;
        }
    }
    // The firearm chain logged once per weapon while the feel is on.
    static unsigned chainKey = 0;
    if (g.key && g.key != chainKey)
    {
        chainKey = g.key;
        if (!newKey)
        {
            std::lock_guard<std::mutex> lock(g_statsMutex);
            const auto it = g_stats.find(g.key);
            if (it != g_stats.end())
                seen = it->second;
        }
        FirearmChain(g.item, g.key);
        static int logs = 0;
        if (logs++ < 40)
            BPVR_LOG("weapon feel: weapon %08X in the hands: %s, length %s%.2f m; stats seen before: aim time %s%.3f, recoil vertical %s%.3f, right %.3f, "
                     "left %.3f, x %.3f",
                     g.key, g.pistol ? "a pistol" : "not a pistol", g.lengthValid ? "" : "unknown ", g.lengthM, seen.have[kAimTime] ? "" : "(none) ",
                     seen.v[kAimTime], seen.have[kRecoilVert] ? "" : "(none) ", seen.v[kRecoilVert], seen.v[kRecoilRight], seen.v[kRecoilLeft],
                     seen.v[kRecoilMult]);
    }
    CensusLog(g.key);
    // THE WEIGHT (0 light .. 1 heavy, x the gun's scale): from the game's aim-down-sights time (0.15 s -> 0, 0.45 s -> 1; the
    // range is a guess until the census shows real values), else the gun's length (its root -- the back -- to wb-Muzzle: 0.45 m -> 0,
    // 1.20 m -> 1; also a guess, logged per weapon); a pistol at most 0.1. (2026-12-24: the ADS time now comes from the stat table
    // at once for every gun -- ReadGunStats -- so the length is only used when no ADS time is found anywhere, or "Weight from" =
    // Gun length.)
    const char* from = "default";
    float w = 0.5f;
    float aimT = g_curStat[kAimTime].load(std::memory_order_relaxed);
    if (aimT > 30.0f && aimT < 3000.0f)
        aimT *= 0.001f; // (in ms after all)
    const bool aimOk = g_curHave[kAimTime].load(std::memory_order_relaxed) && aimT > 0.03f && aimT < 3.0f;
    if (settings::kWeaponFeelWeightFrom == 0 && aimOk)
    {
        w = Clamp((aimT - 0.15f) / 0.30f, 0.0f, 1.0f);
        from = "aim time";
    }
    else if (g.lengthValid)
    {
        w = Clamp((g.lengthM - 0.45f) / 0.75f, 0.0f, 1.0f);
        from = "length";
    }
    if (g.pistol)
        w = std::min(w, 0.1f);
    w = Clamp(w * settings::kWeaponFeelWeightScale, 0.0f, 2.0f);
    g_weight.store(w, std::memory_order_relaxed);
    // THE CLASS (the recoil's fallback; degrees of muzzle rise and cm of push back a shot, before the strength): a pistol 1.6 / 1.0;
    // by length (root to muzzle): under 0.70 m (SMG, carbine) 0.8 / 1.2, under 1.00 m (rifle) 1.0 / 1.5, longer (sniper, LMG)
    // 1.5 / 2.5. (Bolt / pump, fire rate and capacity are not used: the stats path is the real one; this is its fallback.)
    float cp = 1.0f, cc = 1.5f;
    if (g.pistol)
        cp = 1.6f, cc = 1.0f;
    else if (g.lengthValid)
    {
        if (g.lengthM < 0.70f)
            cp = 0.8f, cc = 1.2f;
        else if (g.lengthM < 1.00f)
            cp = 1.0f, cc = 1.5f;
        else
            cp = 1.5f, cc = 2.5f;
    }
    g_classPitchDeg.store(cp, std::memory_order_relaxed);
    g_classPushCm.store(cc, std::memory_order_relaxed);
    // the vibration's share: the gun's own vertical recoil when known (x its multiplier), else the class -- 3 deg = full
    const bool haveV = g_curHave[kRecoilVert].load(std::memory_order_relaxed);
    float mult = g_curHave[kRecoilMult].load(std::memory_order_relaxed) ? g_curStat[kRecoilMult].load(std::memory_order_relaxed) : 1.0f;
    if (!(mult > 0.0f && mult < 10.0f))
        mult = 1.0f;
    const float V = haveV ? g_curStat[kRecoilVert].load(std::memory_order_relaxed) * mult : cp;
    g_recoilNorm.store(Clamp(V / 3.0f, 0.0f, 1.0f), std::memory_order_relaxed);
    // The note (twice a second) and the 5 s log line.
    static unsigned long long nextNote = 0, nextLog = 0;
    static long long lastShots = 0, lastReads = 0, lastImp = 0;
    if (now >= nextNote)
    {
        nextNote = now + 500;
        if (!g.inHands)
            snprintf(settings::gWeaponFeelNote, sizeof(settings::gWeaponFeelNote), "no gun driven in the hands");
        else
        {
            // (2026-12-24) where the weight came from, e.g. "ADS time 0.32 s (stat table)" or "length 0.85 m, no ADS time found"
            char src[64];
            if (from[0] == 'a')
                snprintf(src, sizeof(src), "ADS time %.2f s (%s)", aimT, SrcName(g_curSrc[kAimTime].load(std::memory_order_relaxed)));
            else if (from[0] == 'l')
                snprintf(src, sizeof(src), "length %.2f m%s", g.lengthM, aimOk ? "" : ", no ADS time found");
            else
                snprintf(src, sizeof(src), "default%s", aimOk ? "" : ", no ADS time found");
            snprintf(settings::gWeaponFeelNote, sizeof(settings::gWeaponFeelNote), "weight %.2f (%s); kick %.1f deg (%s)%s", w, src, V,
                     haveV ? "stats" : "class", g.twoHanded ? "; two hands" : "");
        }
    }
    if (haveRd)
        LogGunStats(g.key, rd, w);
    if (now >= nextLog)
    {
        static int logs = 0;
        const long long shots = g_shots.load(std::memory_order_relaxed), reads = g_kickReads.load(std::memory_order_relaxed),
                        imp = g_impulses.load(std::memory_order_relaxed);
        const bool any = shots != lastShots || g_lagCmMax.load() > 0.2f || g_lagDegMax.load() > 0.2f;
        if (nextLog && g.inHands && any && logs < 300)
        {
            ++logs;
            long long sent = 0, failed = 0;
            int err = 0;
            vrinput::HapticStats(&sent, &failed, &err);
            BPVR_LOG("weapon feel (5 s): weapon %08X weight %.2f (%s, aim time %s%.3f s, length %.2f m%s); shots %lld (the game's kick reads %lld, kicks "
                     "applied %lld, source %d); lag up to %.1f cm / %.1f deg; kick up to %.2f deg, push %.1f cm; droop now %.1f deg; %s; vibration sent "
                     "%lld, failed %lld (error %d)%s",
                     g.key, w, from, aimOk ? "" : "none ", aimT, g.lengthM, g.pistol ? ", pistol" : "", shots - lastShots, reads - lastReads, imp - lastImp,
                     g_lastSource.load(), g_lagCmMax.load(), g_lagDegMax.load(), g_kickDegMax.load(), g_pushCmMax.load(), g_droopDegNow.load(),
                     g.twoHanded ? "two hands" : "one hand", sent, failed, err, logs == 300 ? " -- the last of these lines this session" : "");
            if (shots != lastShots)
                CensusSummary(g.key);
        }
        lastShots = shots;
        lastReads = reads;
        lastImp = imp;
        g_lagCmMax.store(0.0f);
        g_lagDegMax.store(0.0f);
        g_kickDegMax.store(0.0f);
        g_pushCmMax.store(0.0f);
        nextLog = now + 5000;
    }
}

void ReloadHaptic(int kind, int offHand)
{
    if (!settings::kWeaponFeel || !settings::kWeaponFeelHapticReload || !settings::FirstPersonFeatures() || !(settings::kWeaponFeelHaptics > 0.0f))
        return;
    static const float kAmp[4] = {0.30f, 0.55f, 0.60f, 0.85f}, kSecs[4] = {0.020f, 0.035f, 0.035f, 0.050f};
    if (kind < 0 || kind > 3 || offHand < 0 || offHand > 1)
        return;
    const bool legacy = settings::kWeaponFeelHapticsVia == 1;
    const float amp = Clamp(settings::kWeaponFeelHaptics * kAmp[kind], 0.0f, 1.0f);
    vrinput::Haptic(offHand, kSecs[kind], 120.0f, amp, legacy);
    if (kind > 0)
        vrinput::Haptic(1 - offHand, kSecs[kind], 120.0f, 0.7f * amp, legacy); // (the gun hand feels the magazine leave / seat)
}

bool TakesMechKick()
{
    return settings::kWeaponFeel && settings::FirstPersonFeatures() && g_inHands.load(std::memory_order_relaxed) &&
           NowMs() - g_gunFrameMs.load(std::memory_order_relaxed) <= 500;
}

void MechKick(const float impulse[6], const float target[6])
{
    for (int i = 0; i < 6; ++i)
    {
        if (impulse[i] != 0.0f && std::isfinite(impulse[i]))
            AtomicAdd(g_mechImp[i], impulse[i]);
        g_mechTgt[i].store(std::isfinite(target[i]) ? target[i] : 0.0f, std::memory_order_relaxed);
    }
    g_mechTgtMs.store(NowMs(), std::memory_order_relaxed);
}

void MechHaptic(int kind, int offHand)
{
    if (!settings::kWeaponFeel || !settings::kWeaponFeelHapticReload || !settings::FirstPersonFeatures() || !(settings::kWeaponFeelHaptics > 0.0f))
        return;
    // the off hand works the part; the gun hand feels the slams (the bolt home, the cover shut)
    static const float kOff[5] = {0.35f, 0.50f, 0.30f, 0.55f, 0.25f}, kGun[5] = {0.0f, 0.70f, 0.0f, 0.40f, 0.0f};
    static const float kSecs[5] = {0.025f, 0.045f, 0.025f, 0.040f, 0.020f};
    if (kind < 0 || kind > 4 || offHand < 0 || offHand > 1)
        return;
    const bool legacy = settings::kWeaponFeelHapticsVia == 1;
    vrinput::Haptic(offHand, kSecs[kind], 120.0f, Clamp(settings::kWeaponFeelHaptics * kOff[kind], 0.0f, 1.0f), legacy);
    if (kGun[kind] > 0.0f)
        vrinput::Haptic(1 - offHand, kSecs[kind], 120.0f, Clamp(settings::kWeaponFeelHaptics * kGun[kind], 0.0f, 1.0f), legacy);
}

bool HoldAds()
{
    if (!settings::kWeaponFeel || !settings::FirstPersonFeatures() || !(settings::kWeaponFeelRecoil > 0.0f))
        return false;
    const unsigned long long k = g_lastKickMs.load(std::memory_order_relaxed);
    return k && NowMs() - k < 400;
}

bool Step(const StepIn& in, float outP[3], float outQ[4])
{
    Solve& s = g_solve;
    outP[0] = outP[1] = outP[2] = 0.0f;
    outQ[0] = outQ[1] = outQ[2] = 0.0f;
    outQ[3] = 1.0f;
    const double t = NowS();
    float dt = s.lastT > 0.0 ? static_cast<float>(t - s.lastT) : 0.0f;
    s.lastT = t;
    const long long shotsNow = g_shots.load(std::memory_order_relaxed);
    if (!in.on)
    {
        s.lag.have = false;
        ResetKick(s);
        s.shotsTaken = shotsNow;
        s.haveShots = true;
        s.adsWas = in.adsNow;
        g_droopDegNow.store(0.0f, std::memory_order_relaxed);
        g_gameKickPitch.store(0.0f, std::memory_order_relaxed); // (none piles up for a later "measured" kick)
        g_gameKickYaw.store(0.0f, std::memory_order_relaxed);
        for (auto& a : g_mechImp)
            a.store(0.0f, std::memory_order_relaxed); // (nor a reload jolt)
        return false;
    }
    const bool gap = !(dt > 0.0f) || dt > 0.25f;
    if (gap)
    {
        s.lag.have = false;
        ResetKick(s);
        dt = 0.0f;
    }
    if (!s.haveShots)
    {
        s.shotsTaken = shotsNow;
        s.haveShots = true;
    }
    const float w = g_weight.load(std::memory_order_relaxed);
    const Quat Cq = NormalizeQ(Q(in.ctrlRot[0], in.ctrlRot[1], in.ctrlRot[2], in.ctrlRot[3]));
    const Vec3 Cp = V3(in.ctrlPos[0], in.ctrlPos[1], in.ctrlPos[2]);

    // ---- (1) LAG + (2) two hands / gunstock: the weapon controller followed in tracking space ----
    Quat Lq;
    Vec3 Lp = V3(0, 0, 0);
    {
        float scale = settings::kWeaponFeelLag;
        if (in.twoHanded)
            scale *= settings::kWeaponFeelTwoHandLag;
        if (in.gunstock)
            scale *= settings::kWeaponFeelGunstockLag;
        vr::HeadSample hands[2];
        const bool have = scale > 0.001f && vr::LatestHands(hands) && hands[in.hand].valid;
        if (!have || s.lag.hand != in.hand)
        {
            s.lag = Lag{};
            s.lag.hand = in.hand;
        }
        if (have)
        {
            const Pose c = PoseFromOpenVR(hands[in.hand].m);
            // 12 Hz (light) .. 4 Hz (heavy) at strength 1; the strength (and the two hands / gunstock) scales the time constant
            const float hz = std::max(1.5f, 12.0f - 8.0f * w);
            const float omega = 6.2831853f * hz / scale;
            const float turn = settings::kWeaponFeelLagTurn;
            const float maxM = settings::kWeaponFeelLagMaxCm * 0.01f, maxR = settings::kWeaponFeelLagMaxDeg * kDeg;
            if (s.lag.have)
            {
                // The followed pose stayed where it was; the hand moved: the error against THIS controller sample first (the
                // followed pose F = the last sample + the error)...
                const Vec3 Fp = s.lag.last.position + s.lag.e;
                const Quat Fq = NormalizeQ(Mul(ExpV(s.lag.r), s.lag.last.rotation));
                s.lag.e = Fp - c.position;
                s.lag.r = LogQ(NormalizeQ(Mul(Fq, Conjugate(c.rotation))));
                // (a jump -- tracking lost and back, the space recentred in SteamVR -- snaps)
                if (Length(s.lag.e) > 0.5f || Length(s.lag.r) > 60.0f * kDeg)
                    s.lag.e = s.lag.ev = s.lag.r = s.lag.rv = V3(0, 0, 0);
                Clamp3(s.lag.e, s.lag.ev, maxM);
                // ...then the spring pulls it in over this step (critically damped: it closes without passing the hand)
                if (dt > 0.0f)
                    Cd3(s.lag.e, s.lag.ev, omega, dt);
                Clamp3(s.lag.e, s.lag.ev, maxM);
                if (turn > 0.001f)
                {
                    Clamp3(s.lag.r, s.lag.rv, maxR);
                    if (dt > 0.0f)
                        Cd3(s.lag.r, s.lag.rv, omega / turn, dt);
                    Clamp3(s.lag.r, s.lag.rv, maxR);
                }
                else
                    s.lag.r = s.lag.rv = V3(0, 0, 0);
            }
            s.lag.last = c;
            s.lag.have = true;
            // the followed pose F = (c.p + e, exp(r) * c.q); its offset in the controller's own frame D = c^-1 F, which is the same
            // in any frame: in the character's, L = C D C^-1 (C = the weapon controller there)
            const Quat Fq = NormalizeQ(Mul(ExpV(s.lag.r), c.rotation));
            const Quat cInv = Conjugate(c.rotation);
            const Quat Dq = NormalizeQ(Mul(cInv, Fq));
            const Vec3 Dp = Rotate(cInv, s.lag.e);
            Lq = NormalizeQ(Mul(Mul(Cq, Dq), Conjugate(Cq)));
            Lp = Cp + Rotate(Cq, Dp) - Rotate(Lq, Cp);
            AtomicMax(g_lagCmMax, Length(s.lag.e) * 100.0f);
            AtomicMax(g_lagDegMax, Length(s.lag.r) / kDeg);
        }
    }

    // ---- (3) RECOIL: one impulse per shot on critically damped springs (peak at 1/omega, ~95% back by the recovery time) ----
    const float omegaK = 6.0f / Clamp(settings::kWeaponFeelRecoverS, 0.1f, 0.8f);
    // (2026-12-24 review fix: "Game's measured kick" needs No recoil on -- only its clearing measures the kick -- so with No recoil off
    // it falls back to the stats (else the class), as settings.h says; it gave no rise at all before.)
    int source = settings::kWeaponFeelRecoilFrom;
    if (source == 2 && (!settings::kNoRecoil || !settings::FirstPersonFeatures()))
        source = 0;
    const float recoilScale = settings::kWeaponFeelRecoil * settings::kWeaponFeelRecoilScale * (in.twoHanded ? settings::kWeaponFeelTwoHandRecoil : 1.0f);
    long long newShots = shotsNow - s.shotsTaken;
    s.shotsTaken = shotsNow;
    if (newShots > 4)
        newShots = 4; // (a backlog -- a stall -- is not a burst)
    if (gap)
        newShots = 0;
    if (newShots > 0 && recoilScale > 0.0f)
    {
        float mult = g_curHave[kRecoilMult].load(std::memory_order_relaxed) ? g_curStat[kRecoilMult].load(std::memory_order_relaxed) : 1.0f;
        if (!(mult > 0.0f && mult < 10.0f))
            mult = 1.0f;
        const float V = g_curStat[kRecoilVert].load(std::memory_order_relaxed);
        const bool stats = source == 0 && g_curHave[kRecoilVert].load(std::memory_order_relaxed) && V > 0.0f && V < 20.0f;
        const float R = g_curHave[kRecoilRight].load(std::memory_order_relaxed) ? g_curStat[kRecoilRight].load(std::memory_order_relaxed) : 0.0f;
        const float Lf = g_curHave[kRecoilLeft].load(std::memory_order_relaxed) ? g_curStat[kRecoilLeft].load(std::memory_order_relaxed) : 0.0f;
        const float minFrac = g_minFrac.load(std::memory_order_relaxed);
        const float pushCm = g_classPushCm.load(std::memory_order_relaxed) * settings::kWeaponFeelRecoilPush;
        for (long long i = 0; i < newShots; ++i)
        {
            float pitchDeg = 0.0f, yawDeg = 0.0f;
            if (source == 2)
                pitchDeg = yawDeg = 0.0f; // (MEASURED: the game's own kick is added below as it happens; the push from the class)
            else if (stats)
            {
                pitchDeg = std::max(0.3f, V * mult * (minFrac + (1.0f - minFrac) * Rand01()));
                yawDeg = (std::fabs(R) < 20.0f && std::fabs(Lf) < 20.0f) ? (Rand01() * R - Rand01() * Lf) * mult : 0.0f;
            }
            else
            {
                const float cp = g_classPitchDeg.load(std::memory_order_relaxed);
                pitchDeg = cp * (0.75f + 0.25f * Rand01());
                yawDeg = (Rand01() - 0.5f) * 0.5f * cp;
            }
            g_lastSource.store(source == 2 ? 2 : stats ? 0 : 1, std::memory_order_relaxed);
            pitchDeg = Clamp(pitchDeg * recoilScale, 0.0f, 3.0f);
            yawDeg = Clamp(yawDeg * recoilScale, -1.5f, 1.5f);
            const float rollDeg = (Rand01() - 0.5f) * 0.6f * pitchDeg;
            // (2026-12-24 review fix: "Recoil kick" scales the push too, like the rise -- it was only an on / off for it)
            const float back = Clamp(pushCm * 0.01f * settings::kWeaponFeelRecoil *
                                         (in.twoHanded ? settings::kWeaponFeelTwoHandRecoil : 1.0f) * settings::kWeaponFeelRecoilScale,
                                     0.0f, 0.04f);
            const float k = omegaK * kE; // (an impulse of v0 = A omega e peaks at A after 1/omega)
            s.pitch.v += pitchDeg * kDeg * k;
            s.yaw.v += yawDeg * kDeg * k;
            s.roll.v += rollDeg * kDeg * k;
            s.push.v += back * k;
            g_impulses.fetch_add(1, std::memory_order_relaxed);
            g_lastKickMs.store(NowMs(), std::memory_order_relaxed);
        }
    }
    {
        // MEASURED (source 2): the game's own kick, as No recoil cleared it from the aim angles this frame, added as it comes
        // (its pitch as muzzle rise -- NoteGameKick signs it and keeps only the rise within the kick time -- its yaw signed) -- the
        // springs bring it back. Taken every frame so none piles up.
        const float gp = g_gameKickPitch.exchange(0.0f, std::memory_order_relaxed), gy = g_gameKickYaw.exchange(0.0f, std::memory_order_relaxed);
        if (source == 2 && recoilScale > 0.0f && !gap && (gp != 0.0f || gy != 0.0f))
        {
            s.pitch.x += Clamp(gp * recoilScale, 0.0f, 3.0f) * kDeg;
            s.yaw.x += Clamp(gy * recoilScale, -1.5f, 1.5f) * kDeg;
            g_lastKickMs.store(NowMs(), std::memory_order_relaxed);
        }
    }
    if (dt > 0.0f)
    {
        Cd(s.pitch.x, s.pitch.v, omegaK, dt);
        Cd(s.yaw.x, s.yaw.v, omegaK, dt);
        Cd(s.roll.x, s.roll.v, omegaK, dt);
        Cd(s.push.x, s.push.v, omegaK, dt);
    }
    // (full auto can't climb past 12 deg up / 6 deg sideways / 6 cm back, whatever the settings)
    s.pitch.x = Clamp(s.pitch.x, -2.0f * kDeg, 12.0f * kDeg);
    s.yaw.x = Clamp(s.yaw.x, -6.0f * kDeg, 6.0f * kDeg);
    s.roll.x = Clamp(s.roll.x, -4.0f * kDeg, 4.0f * kDeg);
    s.push.x = Clamp(s.push.x, -0.01f, 0.06f);
    AtomicMax(g_kickDegMax, s.pitch.x / kDeg);
    AtomicMax(g_pushCmMax, s.push.x * 100.0f);

    // ---- (7) RELOAD MECHANICS' jolts and drags (merged 2026-12-24; MechKick): the reload's own spring, x'' = w^2 (target - x) -
    // 2 z w x' (12 Hz, damping 0.7, 2 ms steps -- its tuned feel kept), with impulses and targets scaled by the weight (1.25x for the
    // lightest gun .. 0.75x for the heaviest; 1.0 at 0.5) and by "Two hands: recoil" while the support hand holds the gun ----
    {
        const float massScale = Clamp(1.25f - 0.5f * w, 0.75f, 1.25f) * (in.twoHanded ? Clamp(settings::kWeaponFeelTwoHandRecoil, 0.0f, 2.0f) : 1.0f);
        const bool tgtFresh = NowMs() - g_mechTgtMs.load(std::memory_order_relaxed) <= 250;
        float tgt[6];
        for (int i = 0; i < 6; ++i)
        {
            const float imp = g_mechImp[i].exchange(0.0f, std::memory_order_relaxed);
            if (!gap)
                s.mv[i] += imp * massScale;
            tgt[i] = tgtFresh ? g_mechTgt[i].load(std::memory_order_relaxed) * massScale : 0.0f;
        }
        const float wm = 6.2831853f * 12.0f, zm = 0.7f;
        for (float left = dt; left > 1e-6f;)
        {
            const float h = std::min(left, 0.002f);
            left -= h;
            for (int i = 0; i < 6; ++i)
            {
                const float a = wm * wm * (tgt[i] - s.mx[i]) - 2.0f * zm * wm * s.mv[i];
                s.mv[i] += a * h;
                s.mx[i] += s.mv[i] * h;
            }
        }
        for (int i = 0; i < 6; ++i)
            s.mx[i] = Clamp(s.mx[i], i < 3 ? -0.09f : -0.025f, i < 3 ? 0.09f : 0.025f); // (<= ~5 deg, 2.5 cm, as the reload's)
    }

    // ---- (6) ADS SETTLE: the sights lining up (ADS from alignment's rising edge) dip the muzzle a little and settle back ----
    const float omegaS = 12.0f;
    if (in.adsNow && !s.adsWas && settings::kWeaponFeelAdsSettleDeg > 0.0f && !gap)
        s.settle.v -= Clamp(settings::kWeaponFeelAdsSettleDeg, 0.0f, 2.0f) * kDeg * omegaS * kE;
    s.adsWas = in.adsNow;
    if (dt > 0.0f)
        Cd(s.settle.x, s.settle.v, omegaS, dt);

    // ---- (5) ONE-HANDED DROOP: a heavy gun (weight over 0.6, not a pistol) held in one hand sags slowly (2 s) toward its limit, and
    // comes back up fast (0.3 s) once the support hand takes it ----
    {
        float target = 0.0f;
        if (settings::kWeaponFeelDroopDeg > 0.0f && !in.twoHanded && !in.gunstock && !g_pistol.load(std::memory_order_relaxed) && w > 0.6f)
            target = -Clamp(settings::kWeaponFeelDroopDeg, 0.0f, 15.0f) * kDeg * std::min(1.0f, (w - 0.6f) / 0.4f);
        const float tau = std::fabs(target) > std::fabs(s.droop) ? 2.0f : 0.3f;
        if (dt > 0.0f)
            s.droop += (target - s.droop) * (1.0f - std::exp(-dt / tau));
        g_droopDegNow.store(s.droop / kDeg, std::memory_order_relaxed);
    }

    // ---- T = K after L: K turns about the wrist (moved by L) on the gun's axes and pushes back along its barrel ----
    const Quat G = in.gunValid ? NormalizeQ(Q(in.gunQ[0], in.gunQ[1], in.gunQ[2], in.gunQ[3])) : Cq;
    const Vec3 right = Rotate(G, V3(1, 0, 0)), barrel = Rotate(G, V3(0, 1, 0)), up = Rotate(G, V3(0, 0, 1));
    const float pitch = s.pitch.x + s.settle.x + s.droop;
    // (RELOAD MECHANICS: its turn on the gun's axes first, about the same wrist; its move along them)
    const Quat qm = ExpV(right * s.mx[0] + barrel * s.mx[1] + up * s.mx[2]);
    const Quat qk = NormalizeQ(Mul(qm, Mul(Mul(FromAxisAngle(right, pitch), FromAxisAngle(up, s.yaw.x)), FromAxisAngle(barrel, s.roll.x))));
    const Vec3 pv0 = V3(in.pivot[0], in.pivot[1], in.pivot[2]);
    const Vec3 pv = Rotate(Lq, pv0) + Lp;
    const Quat Tq = NormalizeQ(Mul(qk, Lq));
    const Vec3 Tp = Rotate(qk, Lp) + pv - Rotate(qk, pv) - barrel * s.push.x + right * s.mx[3] + barrel * s.mx[4] + up * s.mx[5];
    bool finite = std::isfinite(Tp.x) && std::isfinite(Tp.y) && std::isfinite(Tp.z) && std::isfinite(Tq.x) && std::isfinite(Tq.y) && std::isfinite(Tq.z) &&
                  std::isfinite(Tq.w);
    if (!finite)
    {
        s.lag = Lag{};
        ResetKick(s);
        return false;
    }
    outP[0] = Tp.x;
    outP[1] = Tp.y;
    outP[2] = Tp.z;
    outQ[0] = Tq.x;
    outQ[1] = Tq.y;
    outQ[2] = Tq.z;
    outQ[3] = Tq.w;
    return std::fabs(Tq.w) < 0.9999999f || Length(Tp) > 1e-5f;
}

} // namespace bpvr::weaponfeel
