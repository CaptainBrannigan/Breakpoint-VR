// GRB AI Tuner engine: finds the AI records (db.cpp), reads their fields (reflect.cpp), applies the user's overrides and
// group scales about once a second while the master switch is on, and puts every original back when they are no longer
// wanted. Runs on its own thread; the API (bpai_api.h) is thread-safe under one lock.

#include "bpai_api.h"

#include "behaviour.h"
#include "catalogue.h"
#include "db.h"
#include "log.h"
#include "mem.h"
#include "reflect.h"
#include "settings.h"
#include "ui.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace bpai {

namespace {

constexpr const char* kVersion = "0.4.0";
constexpr DWORD kApplyIntervalMs = 1000;
constexpr ULONGLONG kRescanMissingMs = 30000; // while some catalogued records are missing
constexpr ULONGLONG kRescanAllMs = 120000;    // otherwise
constexpr int kLogLinesPerPass = 24;

const char* const kSections[] = {"Teammates", "Enemies", "Drones and vehicles", "Animals", "Other"};

// ---- group scales: only fields whose CRC32 names were matched and fit their class (see NOTES.md) ----
enum class Who
{
    Teammates,
    Enemies,
};
enum class Target
{
    Fields, // float fields / float arrays of the matching records
    Curves, // the curves (XCurve records) the matching records' curve-handle arrays point at: their y values
};
struct ScaleDef
{
    const char* key;
    const char* label;
    const char* section;
    const char* help;
    uint32_t classHash;
    Who who;
    const char* exactName; // only this record (nullptr: every matching record)
    uint32_t fields[4];    // property hashes (0 = unused): Fields: float fields or float arrays; Curves: curve-handle arrays
    bool divide;           // value = original / scale (a speed expressed through a time)
    double minValue, maxValue, step;
    Target target;
};

// The visual detection configs' fill-time curve slots (handle arrays of 7, one per gauge stage): MinTimeToFill and
// MaxTimeToFill (named), then the two the shipped data fills with the *_OutOfScreen curves.
constexpr uint32_t kFillTimeSlots[4] = {0x689BCFFE, 0x28D4B788, 0xFB51F03E, 0xD22F0D26};
// XCurve: points (array of XCurvePoint {pos (x, y), previousTangent, nextTangent: vec2}), minY / maxY (its y range, used
// when isYClamped). Scaling a curve's y = every y of its points, their tangent handles and the range: the curve's shape
// is kept, its values are multiplied.
constexpr uint32_t kCurveClass = 0x0165AE97, kCurvePoints = 0x17E626E4, kPointPos = 0x80D9E6AC, kPointPrevTangent = 0xE770E959,
                   kPointNextTangent = 0x4B41D04B, kCurveMinY = 0x46C7AF14, kCurveMaxY = 0x544C4B7B;
constexpr uint32_t kMaxCurvePoints = 64;

const ScaleDef kScales[] = {
    {"TeammateDetectionSpeed", "Teammate detection speed", "Teammates",
     "Divides the seconds the teammates' detection gauge takes to fill: the y values of the Teammate_DetectionSpeed curve "
     "(0.1 s in the game's data) that every fill-time slot of DBSoldierVisualDetectionConfig_Teammate uses. 2 = half the "
     "time, 0.5 = twice the time.",
     0xC35EBF27, Who::Teammates, nullptr, {kFillTimeSlots[0], kFillTimeSlots[1], kFillTimeSlots[2], kFillTimeSlots[3]}, true,
     0.25, 4.0, 0.05, Target::Curves},
    {"TeammateTargetingRange", "Teammate targeting range", "Teammates",
     "Multiplies MaxTargetingRange of DBTeammateTargetConfig: how far away teammates pick their targets.", 0x24747461,
     Who::Teammates, nullptr, {0x8B8E8A9C, 0, 0, 0}, false, 0.25, 4.0, 0.05, Target::Fields},
    {"TeammateTeleportDistance", "Teammate catch-up distance (experimental)", "Teammates",
     "Multiplies TeleportDistance of DBAIFollowConfig_Teammate (15 in the game's data). Our guess, not verified in the "
     "game: how far behind a teammate may fall before the game moves it to you.",
     0xBD3987FB, Who::Teammates, "DBAIFollowConfig_Teammate", {0x0CCD405F, 0, 0, 0}, false, 0.25, 4.0, 0.05, Target::Fields},
    {"EnemyDetectionSpeed", "Enemy detection speed", "Enemies",
     "Divides the seconds the enemies' detection gauge takes to fill: the y values of the MinTimeToFill / MaxTimeToFill "
     "curves (and their out-of-screen pair) of every enemy soldier's DBSoldierVisualDetectionConfig. 2 = half the time, "
     "0.5 = twice the time. A curve teammates use too is skipped; curves the soldiers share with drones or civilians "
     "change for them as well.",
     0xC35EBF27, Who::Enemies, nullptr, {kFillTimeSlots[0], kFillTimeSlots[1], kFillTimeSlots[2], kFillTimeSlots[3]}, true,
     0.25, 4.0, 0.05, Target::Curves},
    {"EnemyCloseDetectionRange", "Enemy close detection range (experimental)", "Enemies",
     "Multiplies CloseRange of every enemy soldier's DBSoldierVisualDetectionConfig. What it does is our guess, not "
     "verified in the game: the distance within which they spot you at once.",
     0xC35EBF27, Who::Enemies, nullptr, {0x3446C27D, 0, 0, 0}, false, 0.25, 4.0, 0.05, Target::Fields},
    {"EnemyAimTime", "Enemy aim time (experimental)", "Enemies",
     "Multiplies InitialTimeMin and InitialTimeMax of the enemies' DBSoldierAimingModifierConfig. Not verified in the "
     "game: a delay before they open fire, or an accuracy ramp. The riflemen's InitialTimeMin is 0 in the game's data, so "
     "for them only the upper end stretches.",
     0xA88736F5, Who::Enemies, nullptr, {0x23A37A00, 0x1FAE4559, 0, 0}, false, 0.1, 4.0, 0.05, Target::Fields},
};
constexpr int kScaleCount = static_cast<int>(sizeof(kScales) / sizeof(kScales[0]));

struct RecState
{
    uintptr_t obj = 0, vtable = 0, ti = 0;
    bool found = false, idChecked = false;
    int liveTeam = 0, liveOther = 0;
    bool usersLive = false;
};

// One value the mod has changed (or tracks), by address. The address is only ever written after the record's field path
// resolves to it again (RestoreOne): a field reached through a pointer (an array's data, an indirect sub-object) may
// have moved since.
struct Written
{
    int rec = -1;
    uintptr_t obj = 0, addr = 0;
    uint8_t kind = 0;
    int size = 0;
    uint64_t original = 0, written = 0;
    std::string path, source;
    // What the user asked for: an override's value, or a scale's factor and direction. Only a change of this (not a value
    // derived from the original) starts the fight with the game over again.
    bool intentScale = false, intentDivide = false;
    double intentFactor = 1.0;
    uint64_t intentRaw = 0;
    bool intentHasBase = false; // (2026-12-20, Behaviour tab) a factor on a given base (a formation shape) instead of the original
    double intentBase = 0.0, intentClamp = 0.0;
    int fights = 0;          // times the game wrote the field again within kFightWindowMs of the last time
    ULONGLONG lastFight = 0; // (rewrites further apart than kFightWindowMs are not a fight: e.g. a data reload)
    bool gaveUp = false;     // the game keeps rewriting it: left at the game's value, which is tracked as the original
};
constexpr int kMaxFights = 3;
constexpr ULONGLONG kFightWindowMs = 30000;

struct Desired
{
    int rec = -1;
    uintptr_t obj = 0;
    uint8_t kind = 0;
    std::string path, source;
    bool isScale = false;
    double factor = 1.0;
    bool divide = false;
    uint64_t raw = 0;
    // (2026-12-20, Behaviour tab) isScale: the value is base (hasBase) or the game's original, times / divided by factor,
    // then capped at clampMax (> 0)
    bool hasBase = false;
    double base = 0.0, clampMax = 0.0;
};

// Per scale, refreshed every engine pass: the records it changes (Fields: the matching records; Curves: the curves).
struct ScaleTargetSet
{
    bool known = false;
    std::vector<int> recs;
    int skippedShared = 0, configs = 0;
};

// "Safe start": bpai_session.lock in the game folder exists for as long as any value of the mod's is in the game
// (written right before a write when it isn't there; no time limit). It is deleted only when nothing of the mod's is
// left in the game (master switch off, Reset, Stop, every value cleared, put back or given up) and on a clean close of
// the game window (WM_DESTROY of the window the menu subclassed: api::NoteCleanExit). Found at the next start, it means
// the game ended without a clean close (a crash, or it was ended from outside) while values were in it: that start has
// the master switch off, the values kept.
// g_markerArmed = the file was written. A file that couldn't be written (or was removed from outside) is tried again at
// the end of every engine pass while values are in the game (CheckMarkerLocked; the error logged at most once a minute).
// A window the game re-creates mid-session: the marker is written again as soon as the in-game menu takes the new window
// (api::NoteGameWindow), or, when that never happens, when the engine still runs with values in the game
// kRearmAfterCloseMs after the clean-close note.
constexpr ULONGLONG kRearmAfterCloseMs = 10000;
constexpr ULONGLONG kMarkerErrorLogMs = 60000;

SRWLOCK g_lock = SRWLOCK_INIT;
struct Guard
{
    Guard() { AcquireSRWLockExclusive(&g_lock); }
    ~Guard() { ReleaseSRWLockExclusive(&g_lock); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

settings::Data g_cfg;
std::vector<RecState> g_recs;
std::unordered_map<uintptr_t, int> g_objToRec;
std::map<uintptr_t, Written> g_written;
std::map<std::string, std::string> g_overrideState;
std::atomic<int> g_state{static_cast<int>(api::State::Starting)};
char g_buildNote[200] = "";
std::atomic<uint64_t> g_change{1};
std::atomic<bool> g_stop{false}, g_started{false}, g_discoverRequested{false}, g_dumpRequested{false};
HANDLE g_wake = nullptr, g_thread = nullptr;
std::string g_dumpNote = "not written yet";
int g_found = 0, g_idChecked = 0, g_rootRefs = 0;
bool g_usersLive = false;
ULONGLONG g_lastDiscovery = 0;
int g_logBudget = 0; // lines left in the current pass
ScaleTargetSet g_scaleTargets[kScaleCount];
std::set<uintptr_t> g_aliasLogged; // shared scale addresses already logged
// safe start
bool g_markerArmed = false;   // bpai_session.lock was written (set only after the file is)
int g_markerFailures = 0;     // failed tries to write it since the last success
ULONGLONG g_markerErrorAt = 0; // when that error was last logged (at most once every kMarkerErrorLogMs)
ULONGLONG g_cleanCloseAt = 0; // when the game window closed normally (0: not, or already checked kRearmAfterCloseMs later,
                              // or a write / a new game window since)
std::string g_safeNote;

void Bump() { g_change.fetch_add(1); }

void Wake()
{
    if (g_wake)
        SetEvent(g_wake);
}

std::string Hex16(uint64_t v)
{
    char b[24];
    snprintf(b, sizeof(b), "0x%016llX", static_cast<unsigned long long>(v));
    return b;
}

std::string OKey(uint64_t id, const std::string& path) { return Hex16(id) + ":" + path; }

std::string Fmt(const char* fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof(b), fmt, a);
    va_end(a);
    return b;
}

const char* RecName(int rec) { return rec >= 0 ? catalogue::At(rec).name : "?"; }

std::string FieldText(int rec, const std::string& path) { return std::string(RecName(rec)) + "." + catalogue::PathLabel(path); }

// A line in the current pass, until the pass's budget is used (then one "more lines" note).
template <typename... A> void PassLog(const char* fmt, A... args)
{
    if (g_logBudget > 0)
        BPAI_LOG(fmt, args...);
    else if (g_logBudget == 0)
        BPAI_LOG("(more changes this pass not logged)");
    --g_logBudget;
}

// Config roots using a record. Live counts (read from the loaded roots) can miss roots that aren't loaded, so each side
// is the larger of the live and the shipped-data count: "shared" errs on the safe side.
void Users(int rec, int* team, int* other, bool* live)
{
    const RecState& r = g_recs[rec];
    const catalogue::Row& row = catalogue::At(rec);
    *live = r.usersLive;
    *team = r.usersLive ? std::max(r.liveTeam, row.staticTeamUsers) : row.staticTeamUsers;
    *other = r.usersLive ? std::max(r.liveOther, row.staticOtherUsers) : row.staticOtherUsers;
}

bool Shared(int rec)
{
    int t, o;
    bool live;
    Users(rec, &t, &o, &live);
    return t > 0 && o > 0;
}

// The record is still where discovery found it: same vtable, and the id still maps to the object.
bool RecordValidNow(int rec, mem::PageCache* pc)
{
    if (rec < 0 || rec >= static_cast<int>(g_recs.size()))
        return false;
    const RecState& r = g_recs[rec];
    if (!r.found)
        return false;
    uint64_t vt = 0;
    return mem::ReadHeap(r.obj, &vt, pc) && vt == r.vtable && db::FindObject(catalogue::At(rec).id, pc) == r.obj;
}

const ScaleDef* FindScale(const std::string& key)
{
    for (const ScaleDef& s : kScales)
        if (_stricmp(s.key, key.c_str()) == 0)
            return &s;
    return nullptr;
}

// The user's value for a scale, kept inside its range (the ini is normalised at load; this is the last guard).
double ScaleValue(const ScaleDef& s)
{
    auto it = g_cfg.scales.find(s.key);
    const double v = it == g_cfg.scales.end() ? 1.0 : it->second;
    return std::isfinite(v) ? std::max(s.minValue, std::min(s.maxValue, v)) : 1.0;
}

const char* SectionOf(Who who) { return who == Who::Teammates ? "Teammates" : "Enemies"; }

// The matching records of a side; shared ones (teammates and others) are counted in skipped. withShared: all of them.
void ScaleRecords(const ScaleDef& s, Who who, bool withShared, std::vector<int>* recs, int* skipped)
{
    recs->clear();
    if (skipped)
        *skipped = 0;
    if (g_recs.empty())
        return;
    const char* section = SectionOf(who);
    for (int i = 0; i < catalogue::Count(); ++i)
    {
        const catalogue::Row& row = catalogue::At(i);
        if (row.classHash != s.classHash || strcmp(row.section, section) != 0 || (s.exactName && strcmp(row.name, s.exactName) != 0))
            continue;
        if (!g_recs[i].found)
            continue;
        if (!withShared && Shared(i))
        {
            if (skipped)
                ++*skipped;
            continue;
        }
        recs->push_back(i);
    }
}

// The catalogued records a record's handle fields point at (single handles and handle arrays; only the listed
// properties when props is given).
void HandleTargets(uintptr_t obj, uintptr_t ti, const uint32_t* props, int propCount, std::set<int>* out, mem::PageCache* pc)
{
    reflect::ForEachProp(ti, [&](const reflect::Prop& p) {
        if (p.setterOnly)
            return;
        if (props)
        {
            bool listed = false;
            for (int k = 0; k < propCount; ++k)
                listed = listed || (props[k] && props[k] == p.hash);
            if (!listed)
                return;
        }
        const bool single = p.kind == 0x1C, array = reflect::IsArray(p.kind) && p.elemKind == 0x1C;
        if (!single && !array)
            return;
        const uintptr_t addr = reflect::FieldAddress(obj, p, pc);
        if (!addr)
            return;
        uintptr_t data = addr;
        uint32_t count = 1;
        if (array && (!reflect::ArrayInfo(addr, p, &data, &count, pc) || reflect::ElementSize(p, pc) != 8))
            return;
        for (uint32_t i = 0; i < count && i < reflect::kMaxElements; ++i)
        {
            uint64_t h = 0;
            uintptr_t target = 0;
            uint64_t id = 0;
            if (mem::ReadHeap(data + 8ull * i, &h, pc) && db::ReadHandle(static_cast<uintptr_t>(h), &target, &id, pc) && id)
            {
                const int j = catalogue::Find(id);
                if (j >= 0)
                    out->insert(j);
            }
        }
    });
}

// The curves a Curves scale changes: those the side's (unshared) configs point at through the scale's slots, minus any
// the other side's configs use too and any shared by the users' count (skipped).
void ScaleCurves(const ScaleDef& s, const std::vector<int>& configs, std::vector<int>* curves, int* skipped, mem::PageCache* pc)
{
    curves->clear();
    std::set<int> mine, theirs;
    for (int rec : configs)
        HandleTargets(g_recs[rec].obj, g_recs[rec].ti, s.fields, 4, &mine, pc);
    std::vector<int> other;
    ScaleRecords(s, s.who == Who::Teammates ? Who::Enemies : Who::Teammates, true, &other, nullptr);
    for (int rec : other)
        HandleTargets(g_recs[rec].obj, g_recs[rec].ti, s.fields, 4, &theirs, pc);
    for (int j : mine)
    {
        if (catalogue::At(j).classHash != kCurveClass || !g_recs[j].found)
            continue;
        if (theirs.count(j) || Shared(j))
        {
            ++*skipped;
            continue;
        }
        curves->push_back(j);
    }
}

// Every scale's records, refreshed each engine pass (master switch on or off: the menus show the counts).
void UpdateScaleTargetsLocked(mem::PageCache* pc)
{
    for (int i = 0; i < kScaleCount; ++i)
    {
        const ScaleDef& s = kScales[i];
        ScaleTargetSet& t = g_scaleTargets[i];
        t = ScaleTargetSet{};
        if (g_recs.empty())
            continue;
        t.known = true;
        std::vector<int> recs;
        ScaleRecords(s, s.who, false, &recs, &t.skippedShared);
        t.configs = static_cast<int>(recs.size());
        if (s.target == Target::Curves)
            ScaleCurves(s, recs, &t.recs, &t.skippedShared, pc);
        else
            t.recs = recs;
    }
}

std::string PathOf(uint32_t hash, int index = -1)
{
    char b[24];
    if (index >= 0)
        snprintf(b, sizeof(b), "%08X[%d]", hash, index);
    else
        snprintf(b, sizeof(b), "%08X", hash);
    return b;
}

// The float leaves a scale changes on one record: {address, field path}. Every address comes from resolving its path
// (the same resolution a restore repeats before it writes).
void ScaleLeaves(int rec, const ScaleDef& s, std::vector<std::pair<uintptr_t, std::string>>* leaves, mem::PageCache* pc)
{
    const RecState& r = g_recs[rec];
    auto add = [&](const std::string& path) {
        reflect::Leaf leaf;
        if (reflect::Resolve(r.obj, r.ti, path, &leaf, nullptr, pc) && leaf.kind == 0x0A && leaf.editable)
            leaves->emplace_back(leaf.address, path);
    };
    if (s.target == Target::Curves)
    {
        reflect::Prop p;
        uintptr_t data = 0;
        uint32_t count = 0;
        if (!reflect::FindProp(r.ti, kCurvePoints, &p) || p.setterOnly || !reflect::IsArray(p.kind) ||
            !reflect::ArrayInfo(reflect::FieldAddress(r.obj, p, pc), p, &data, &count, pc))
            return;
        for (uint32_t i = 0; i < count && i < kMaxCurvePoints; ++i)
            for (uint32_t member : {kPointPos, kPointPrevTangent, kPointNextTangent})
                add(PathOf(kCurvePoints, static_cast<int>(i)) + "." + PathOf(member, 1));
        add(PathOf(kCurveMinY));
        add(PathOf(kCurveMaxY));
        return;
    }
    for (uint32_t h : s.fields)
    {
        if (!h)
            continue;
        reflect::Prop p;
        if (!reflect::FindProp(r.ti, h, &p) || p.setterOnly)
            continue;
        if (p.kind == 0x0A)
            add(PathOf(h));
        else if (reflect::IsArray(p.kind) && p.elemKind == 0x0A)
        {
            uintptr_t data = 0;
            uint32_t count = 0;
            if (!reflect::ArrayInfo(reflect::FieldAddress(r.obj, p, pc), p, &data, &count, pc))
                continue;
            for (uint32_t i = 0; i < count && i < 256; ++i)
                add(PathOf(h, static_cast<int>(i)));
        }
    }
}

// A scaled value: the game's original (or the Behaviour tab's base, e.g. a formation shape's slot) times / divided by the
// factor, capped at clampMax when set.
uint64_t ScaledRaw(uint64_t original, const Desired& d)
{
    double v = d.hasBase ? d.base : reflect::RawToDouble(0x0A, original);
    v = d.divide ? v / d.factor : v * d.factor;
    if (d.clampMax > 0.0)
        v = std::min(v, d.clampMax);
    uint64_t raw = original;
    reflect::DoubleToRaw(0x0A, v, &raw);
    return raw;
}

// ---- intents and the safe-start marker ----

void SetIntent(Written& w, const Desired& d)
{
    w.intentScale = d.isScale;
    w.intentFactor = d.factor;
    w.intentDivide = d.divide;
    w.intentRaw = d.raw;
    w.intentHasBase = d.hasBase;
    w.intentBase = d.base;
    w.intentClamp = d.clampMax;
}

bool SameIntent(const Written& w, const Desired& d)
{
    if (w.intentScale != d.isScale)
        return false;
    return d.isScale ? std::fabs(w.intentFactor - d.factor) < 1e-9 && w.intentDivide == d.divide && w.intentHasBase == d.hasBase &&
                           std::fabs(w.intentBase - d.base) < 1e-9 && std::fabs(w.intentClamp - d.clampMax) < 1e-9
                     : w.intentRaw == d.raw;
}

// ======================================================================================================================
// The Behaviour tab (2026-12-20). The user: "Build it as a separate tab, and ensure that the settings are very human
// readable ... It would be good to make these as profiles that can be swapped between, so snipers can still go to the
// default assault behavior. For teammates, if we can create squad clusters ..." The rows (behaviour.cpp) name records by
// class / section / name and reach their fields through paths, handle hops and owned pointers; every leaf belongs to the
// first row that reaches it; final = game value x umbrella x row. The values are the active profile's.
// ======================================================================================================================

struct BehStat
{
    bool known = false;
    int records = 0, values = 0, skipped = 0, active = 0;
};
std::vector<BehStat> g_behStats;
std::map<std::string, std::string> g_behLogged; // row key -> its last summary line (logged when it changes)
ULONGLONG g_behStatsAt = 0;
std::string g_behNote;

const settings::Profile* SavedProfileLocked(const std::string& name)
{
    for (const settings::Profile& p : g_cfg.profiles)
        if (_stricmp(p.name.c_str(), name.c_str()) == 0)
            return &p;
    return nullptr;
}

const settings::Profile& ProfileLocked(const std::string& name)
{
    if (const settings::Profile* p = SavedProfileLocked(name))
        return *p;
    for (const settings::Profile& p : behaviour::Presets())
        if (_stricmp(p.name.c_str(), name.c_str()) == 0)
            return p;
    return behaviour::Presets()[0];
}

const settings::Profile& ActiveProfileLocked() { return ProfileLocked(g_cfg.activeProfile); }

// "A|B|Prefix*|!Excluded": a name matches an entry (exact, or its prefix before '*') and no '!' entry.
bool NameMatches(const char* names, const char* name)
{
    if (!names)
        return true;
    bool positive = false, hit = false;
    const char* s = names;
    while (*s)
    {
        const char* e = strchr(s, '|');
        const size_t n = e ? static_cast<size_t>(e - s) : strlen(s);
        std::string tok(s, n);
        const bool neg = !tok.empty() && tok[0] == '!';
        if (neg)
            tok.erase(0, 1);
        bool match;
        if (!tok.empty() && tok.back() == '*')
            match = strncmp(name, tok.c_str(), tok.size() - 1) == 0;
        else
            match = tok == name;
        if (neg && match)
            return false;
        if (!neg)
        {
            positive = true;
            hit = hit || match;
        }
        s += n;
        if (*s == '|')
            ++s;
    }
    return !positive || hit;
}

void BaseRecords(const behaviour::Target& t, const char* section, std::vector<int>* out)
{
    out->clear();
    for (int i = 0; i < catalogue::Count() && i < static_cast<int>(g_recs.size()); ++i)
    {
        const catalogue::Row& row = catalogue::At(i);
        if (row.classHash != t.classHash || !g_recs[i].found || (section && strcmp(row.section, section) != 0) ||
            !NameMatches(t.names, row.name))
            continue;
        out->push_back(i);
    }
}

// The records a target writes: its records, or the ones its handle hops reach -- minus records used by teammates and
// other NPCs alike (shared) and, for hops, any record the other side's records reach the same way (skipped counts them).
void TargetRecords(const behaviour::Target& t, std::vector<int>* out, int* skipped, mem::PageCache* pc)
{
    out->clear();
    std::vector<int> base;
    BaseRecords(t, t.section, &base);
    if (!t.via[0][0])
    {
        for (int rec : base)
        {
            if (Shared(rec))
                ++*skipped;
            else
                out->push_back(rec);
        }
        return;
    }
    auto follow = [&](const std::vector<int>& from, std::set<int>* reach) {
        std::set<int> hop;
        for (int rec : from)
            HandleTargets(g_recs[rec].obj, g_recs[rec].ti, t.via[0], 4, &hop, pc);
        if (!t.via[1][0])
        {
            *reach = hop;
            return;
        }
        for (int j : hop)
            if (g_recs[j].found)
                HandleTargets(g_recs[j].obj, g_recs[j].ti, t.via[1], 4, reach, pc);
    };
    std::set<int> mine, theirs;
    follow(base, &mine);
    if (t.section)
    {
        std::vector<int> other;
        BaseRecords(t, strcmp(t.section, "Teammates") == 0 ? "Enemies" : "Teammates", &other);
        follow(other, &theirs);
    }
    for (int j : mine)
    {
        if (!g_recs[j].found)
            continue;
        if (theirs.count(j) || Shared(j))
        {
            ++*skipped;
            continue;
        }
        out->push_back(j);
    }
}

// Every concrete path of a pattern ("[*]" = each element of that array, read now).
void ExpandPath(int rec, const std::string& pattern, std::vector<std::string>* out, mem::PageCache* pc, int depth = 0)
{
    const size_t star = pattern.find("[*]");
    if (star == std::string::npos)
    {
        out->push_back(pattern);
        return;
    }
    if (depth > 3)
        return;
    const std::string prefix = pattern.substr(0, star), rest = pattern.substr(star + 3);
    uint32_t n = 0;
    if (!reflect::ArrayCount(g_recs[rec].obj, g_recs[rec].ti, prefix, &n, pc))
        return;
    for (uint32_t i = 0; i < n && i < reflect::kMaxElements; ++i)
        ExpandPath(rec, prefix + "[" + std::to_string(i) + "]" + rest, out, pc, depth + 1);
}

struct BehLeaf
{
    uintptr_t addr;
    std::string path;
    uint8_t kind;
};

void TargetLeaves(int rec, const behaviour::Target& t, std::vector<BehLeaf>* out, mem::PageCache* pc)
{
    const RecState& r = g_recs[rec];
    auto add = [&](const std::string& path) {
        reflect::Leaf leaf;
        if (reflect::Resolve(r.obj, r.ti, path, &leaf, nullptr, pc) && leaf.editable)
            out->push_back(BehLeaf{leaf.address, path, leaf.kind});
    };
    if (t.leaves == behaviour::Leaves::Paths)
    {
        const char* s = t.paths ? t.paths : "";
        while (*s)
        {
            const char* e = strchr(s, '|');
            const size_t n = e ? static_cast<size_t>(e - s) : strlen(s);
            std::vector<std::string> paths;
            ExpandPath(rec, std::string(s, n), &paths, pc);
            for (const std::string& p : paths)
                add(p);
            s += n;
            if (*s == '|')
                ++s;
        }
        return;
    }
    if (catalogue::At(rec).classHash != kCurveClass)
        return;
    uint32_t count = 0;
    if (!reflect::ArrayCount(r.obj, r.ti, PathOf(kCurvePoints), &count, pc))
        return;
    const int comp = t.leaves == behaviour::Leaves::CurveY ? 1 : 0;
    for (uint32_t i = 0; i < count && i < kMaxCurvePoints; ++i)
        for (uint32_t member : {kPointPos, kPointPrevTangent, kPointNextTangent})
            add(PathOf(kCurvePoints, static_cast<int>(i)) + "." + PathOf(member, comp));
    if (comp == 1)
    {
        add(PathOf(kCurveMinY));
        add(PathOf(kCurveMaxY));
    }
}

// The Behaviour rows' wanted values (apply) and their counts for the menus. want: the overrides' addresses are already in
// it (an override wins); every Behaviour value is added to it (before the old group sliders, so a row wins over them).
void GatherBehaviourLocked(std::map<uintptr_t, Desired>* want, const std::function<bool(int)>& isValid, mem::PageCache* pc)
{
    const std::vector<behaviour::Row>& rows = behaviour::Rows();
    const settings::Profile& prof = ActiveProfileLocked();
    std::vector<BehStat> stats(rows.size());
    std::set<uintptr_t> claimed;
    // The formation shape: the new base of the slots it writes (the spacing rows multiply it).
    std::map<uintptr_t, std::pair<double, BehLeaf>> shapeBase;
    std::map<uintptr_t, int> shapeRec;
    float slots[3][2];
    const int shapeRow = behaviour::RowIndex("FormationShape");
    if (behaviour::ShapeSlots(prof, slots))
    {
        behaviour::Target t{};
        t.classHash = 0x427EB427;
        t.section = "Teammates";
        t.names = behaviour::ShapeFormations();
        std::vector<int> recs;
        BaseRecords(t, t.section, &recs);
        for (int rec : recs)
        {
            if (!isValid(rec))
                continue;
            uint32_t n = 0;
            if (!reflect::ArrayCount(g_recs[rec].obj, g_recs[rec].ti, "3B9AE62E", &n, pc))
                continue;
            if (shapeRow >= 0)
                ++stats[static_cast<size_t>(shapeRow)].records;
            for (uint32_t i = 0; i < n && i < 3; ++i) // (existing elements only: nothing is ever allocated)
                for (int j = 0; j < 2; ++j)
                {
                    const std::string path = "3B9AE62E[" + std::to_string(i) + "][" + std::to_string(j) + "]";
                    reflect::Leaf leaf;
                    if (reflect::Resolve(g_recs[rec].obj, g_recs[rec].ti, path, &leaf, nullptr, pc) && leaf.editable && leaf.kind == 0x0A)
                    {
                        shapeBase[leaf.address] = {slots[i][j], BehLeaf{leaf.address, path, leaf.kind}};
                        shapeRec[leaf.address] = rec;
                    }
                }
        }
    }
    for (size_t ri = 0; ri < rows.size(); ++ri)
    {
        const behaviour::Row& row = rows[ri];
        BehStat& st = stats[ri];
        st.known = true;
        if (row.targets.empty())
            continue;
        const double value = behaviour::ValueOf(prof, row), factor = behaviour::EffectiveFactor(prof, row);
        std::set<int> recsSeen;
        for (const behaviour::Target& t : row.targets)
        {
            std::vector<int> recs;
            TargetRecords(t, &recs, &st.skipped, pc);
            for (int rec : recs)
            {
                if (!isValid(rec))
                    continue;
                std::vector<BehLeaf> leaves;
                TargetLeaves(rec, t, &leaves, pc);
                bool any = false;
                for (const BehLeaf& leaf : leaves)
                {
                    if (row.type != behaviour::RowType::Switch && leaf.kind != 0x0A)
                        continue; // (factors and distances: float fields only)
                    if ((want && want->count(leaf.addr)) || !claimed.insert(leaf.addr).second)
                        continue; // (a single value on it, or an earlier row owns it)
                    any = true;
                    ++st.values;
                    Desired d;
                    d.rec = rec;
                    d.obj = g_recs[rec].obj;
                    d.kind = leaf.kind;
                    d.path = leaf.path;
                    d.source = std::string("behaviour ") + row.key;
                    bool active = false;
                    if (row.type == behaviour::RowType::Factor)
                    {
                        auto sb = shapeBase.find(leaf.addr);
                        d.isScale = true;
                        d.factor = factor;
                        d.divide = row.op == behaviour::Op::Div;
                        d.clampMax = t.leaves == behaviour::Leaves::CurveX && row.clampX > 0.0 ? row.clampX : 0.0;
                        if (sb != shapeBase.end())
                        {
                            d.hasBase = true;
                            d.base = sb->second.first;
                            shapeBase.erase(sb);
                        }
                        active = d.hasBase || std::fabs(factor - 1.0) >= 1e-6;
                    }
                    else if (row.type == behaviour::RowType::Distance)
                    {
                        active = std::fabs(value - row.defaultValue) >= 1e-6 && reflect::DoubleToRaw(leaf.kind, value * t.k, &d.raw);
                    }
                    else if (row.type == behaviour::RowType::Switch)
                        active = value != 0.0 && reflect::DoubleToRaw(leaf.kind, t.k, &d.raw);
                    if (active)
                    {
                        ++st.active;
                        if (want)
                            (*want)[leaf.addr] = d;
                    }
                }
                if (any)
                    recsSeen.insert(rec);
            }
        }
        st.records = static_cast<int>(recsSeen.size());
    }
    // Shape slots no spacing row took: written as they are.
    for (const auto& kv : shapeBase)
    {
        if ((want && want->count(kv.first)) || !claimed.insert(kv.first).second)
            continue;
        if (shapeRow >= 0)
        {
            ++stats[static_cast<size_t>(shapeRow)].values;
            ++stats[static_cast<size_t>(shapeRow)].active;
        }
        if (!want)
            continue;
        Desired d;
        d.rec = shapeRec[kv.first];
        d.obj = g_recs[d.rec].obj;
        d.kind = 0x0A;
        d.path = kv.second.second.path;
        d.source = "behaviour FormationShape";
        d.isScale = true;
        d.hasBase = true;
        d.base = kv.second.first;
        d.factor = 1.0;
        (*want)[kv.first] = d;
    }
    g_behStats.swap(stats);
    g_behStatsAt = GetTickCount64();
    if (!want)
        return;
    // One summary line per row whose setting changed (the single writes are logged by the pass: set ... old -> new).
    for (size_t ri = 0; ri < rows.size(); ++ri)
    {
        const behaviour::Row& row = rows[ri];
        if (row.type == behaviour::RowType::Umbrella)
            continue;
        const BehStat& st = g_behStats[ri];
        const double value = behaviour::ValueOf(prof, row);
        const bool isDefault = std::fabs(value - row.defaultValue) < 1e-9 &&
                               (row.type != behaviour::RowType::Factor || std::fabs(behaviour::EffectiveFactor(prof, row) - 1.0) < 1e-9);
        const std::string line =
            isDefault ? std::string()
                      : behaviour::ValueText(row, row.type == behaviour::RowType::Factor ? behaviour::EffectiveFactor(prof, row) : value) +
                            Fmt(": %d value(s) in %d record(s)", st.active, st.records) +
                            (st.skipped ? Fmt(", %d shared record(s) skipped", st.skipped) : std::string());
        std::string& last = g_behLogged[row.key];
        if (line == last)
            continue;
        if (!line.empty())
            BPAI_LOG("behaviour (profile \"%s\"): %s = %s", prof.name.c_str(), row.label, line.c_str());
        else if (!last.empty())
            BPAI_LOG("behaviour (profile \"%s\"): %s back to the game's values", prof.name.c_str(), row.label);
        last = line;
    }
}

std::string MarkerPath() { return GameFolder() + "bpai_session.lock"; }

// A value of the mod's went into the game: the marker is there from now on, until nothing of the mod's is left in the
// game or the game window closes normally. Any write (also one after a clean-close note: the game still runs) arms it.
// Armed only once the file is written: when it can't be (the folder not writable, the name taken by a folder...), the
// error is logged (the first time, then at most once a minute) and CheckMarkerLocked tries again every engine pass while
// values are in the game.
void ArmMarkerLocked()
{
    g_cleanCloseAt = 0;
    if (g_markerArmed)
        return;
    const std::string path = MarkerPath();
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "w") != 0 || !f)
    {
        ++g_markerFailures;
        const ULONGLONG now = GetTickCount64();
        if (g_markerFailures == 1 || now - g_markerErrorAt >= kMarkerErrorLogMs)
        {
            g_markerErrorAt = now;
            BPAI_ERROR("could not write %s (%d tries so far): no safe start after a crash until it is written -- tried again "
                       "every engine pass while AI Tuner values are in the game",
                       path.c_str(), g_markerFailures);
        }
        return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "GRB AI Tuner: AI values went into the game at %02u:%02u:%02u. This file stays for as long as any AI Tuner value "
               "is in the game. It goes away when the game window closes normally, when the master switch goes off, or when "
               "no AI Tuner value is left in the game (Reset all, values cleared). If it is still here when the game starts "
               "(the game crashed, or was ended from outside), the AI Tuner starts with its master switch off (your values "
               "are kept).\n",
            t.wHour, t.wMinute, t.wSecond);
    fclose(f);
    g_markerArmed = true;
    if (g_markerFailures)
    {
        BPAI_LOG("safe start: %s written (after %d failed tries)", path.c_str(), g_markerFailures);
        g_markerFailures = 0;
    }
}

void DisarmMarkerLocked()
{
    if (!g_markerArmed)
        return;
    g_markerArmed = false;
    DeleteFileA(MarkerPath().c_str());
}

int ActiveCountLocked()
{
    int n = 0;
    for (const auto& kv : g_written)
        n += kv.second.gaveUp ? 0 : 1;
    return n;
}

// Values of the mod's in the game right now: tracked, not given up, and different from the game's value.
int InGameCountLocked()
{
    int n = 0;
    for (const auto& kv : g_written)
        n += !kv.second.gaveUp && kv.second.written != kv.second.original ? 1 : 0;
    return n;
}

// Each engine pass: the marker goes when nothing of the mod's is left in the game; kRearmAfterCloseMs after a clean
// close of the game window, a game still running with values in it (a re-created window the menu didn't take) gets it
// back. Otherwise, with values in the game, a marker that isn't there (it couldn't be written, or was removed from
// outside) is written again -- not while a clean-close note is pending (then no marker is the point).
void CheckMarkerLocked()
{
    const int inGame = InGameCountLocked();
    if (g_cleanCloseAt && GetTickCount64() - g_cleanCloseAt >= kRearmAfterCloseMs)
    {
        g_cleanCloseAt = 0;
        if (inGame && !g_markerArmed)
            BPAI_LOG("safe start: the game still runs %llu s after its window closed, with %d AI Tuner value(s) in it (a new "
                     "window?): bpai_session.lock written again",
                     kRearmAfterCloseMs / 1000, inGame);
    }
    if (!inGame)
    {
        DisarmMarkerLocked(); // (nothing of the mod's is in the game any more)
        return;
    }
    if (g_cleanCloseAt)
        return; // (the game window closed normally less than kRearmAfterCloseMs ago: no marker until a write or a new window)
    if (g_markerArmed && GetFileAttributesA(MarkerPath().c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        const ULONGLONG now = GetTickCount64();
        if (now - g_markerErrorAt >= kMarkerErrorLogMs)
        {
            g_markerErrorAt = now;
            BPAI_ERROR("safe start: bpai_session.lock is gone (removed from outside?) while %d AI Tuner value(s) are in the "
                       "game: written again",
                       inGame);
        }
        g_markerArmed = false;
    }
    if (!g_markerArmed)
        ArmMarkerLocked();
}

// The record's field path still leads to this address (and kind): the only case a cached address may be written.
bool StillResolves(const Written& w, mem::PageCache* pc)
{
    if (!RecordValidNow(w.rec, pc) || g_recs[w.rec].obj != w.obj)
        return false;
    reflect::Leaf leaf;
    return reflect::Resolve(w.obj, g_recs[w.rec].ti, w.path, &leaf, nullptr, pc) && leaf.address == w.addr && leaf.kind == w.kind;
}

// Puts one value back if it is still the one the mod wrote (else the game has changed it since: left alone), and only
// after the record's field path resolves to the same address again (a moved array or sub-object is left to the game).
// True when the original was written back.
bool RestoreOne(const Written& w, const char* reason, bool quiet, mem::PageCache* pc)
{
    if (w.gaveUp)
        return false; // (the game's own value is there: nothing of the mod's to undo)
    if (!RecordValidNow(w.rec, pc) || g_recs[w.rec].obj != w.obj)
    {
        if (!quiet)
            PassLog("%s: record gone, nothing to restore", FieldText(w.rec, w.path).c_str());
        return false;
    }
    {
        reflect::Leaf leaf;
        std::string err;
        if (!reflect::Resolve(w.obj, g_recs[w.rec].ti, w.path, &leaf, &err, pc) || leaf.address != w.addr || leaf.kind != w.kind)
        {
            if (!quiet)
                PassLog("%s: the field moved (%s): nothing written, left to the game", FieldText(w.rec, w.path).c_str(),
                        err.empty() ? "now at another address" : err.c_str());
            return false;
        }
    }
    uint64_t cur = 0;
    if (!reflect::ReadRaw(w.addr, w.kind, &cur, pc))
        return false;
    if (cur != w.written)
    {
        if (!quiet)
            PassLog("%s left at %s (changed by the game since; original %s)", FieldText(w.rec, w.path).c_str(),
                    reflect::FormatValue(w.kind, cur).c_str(), reflect::FormatValue(w.kind, w.original).c_str());
        return false;
    }
    if (cur == w.original)
        return false;
    const bool ok = mem::WriteHeap(w.addr, &w.original, static_cast<size_t>(w.size));
    if (!quiet)
    {
        if (ok)
            PassLog("restored %s %s -> %s (%s)", FieldText(w.rec, w.path).c_str(), reflect::FormatValue(w.kind, cur).c_str(),
                    reflect::FormatValue(w.kind, w.original).c_str(), reason);
        else
            BPAI_ERROR("restore of %s at %p refused (not a writable heap page any more)", FieldText(w.rec, w.path).c_str(),
                       reinterpret_cast<void*>(w.addr));
    }
    return ok;
}

void RestoreAllLocked(const char* reason, bool quiet)
{
    if (g_written.empty())
    {
        DisarmMarkerLocked();
        return;
    }
    mem::PageCache pc;
    g_logBudget = kLogLinesPerPass;
    const size_t n = g_written.size();
    int restored = 0;
    for (const auto& kv : g_written)
        restored += RestoreOne(kv.second, reason, quiet, &pc) ? 1 : 0;
    g_written.clear();
    DisarmMarkerLocked();
    if (!quiet)
        BPAI_LOG("restore (%s): %d of %d changed value(s) put back", reason, restored, static_cast<int>(n));
    Bump();
}

// An object the id table no longer gives for a record: is it provably still that record (same vtable, same class, and
// the game's own object -> id mapping still names the record)? Only then may its values be written back.
bool StillThatRecord(uintptr_t obj, uintptr_t vtable, int rec, mem::PageCache* pc)
{
    db::ObjectInfo info;
    return db::Inspect(obj, &info, pc) && info.vtable == vtable && info.classHash == catalogue::At(rec).classHash &&
           info.id == catalogue::At(rec).id;
}

// Stops tracking the mod's values on a record that moved or went away. The old object's values are put back only when
// it is provably still that record, and only for fields inside the object itself: its pointers (array data, indirect
// sub-objects) can't be trusted any more. Otherwise nothing is written (its memory may belong to something else by now).
void ForgetRecordLocked(int rec, const char* why)
{
    mem::PageCache pc;
    int n = 0, restored = 0;
    reflect::TypeHeader type;
    const bool haveType = rec >= 0 && rec < static_cast<int>(g_recs.size()) && reflect::ReadType(g_recs[rec].ti, &type) && type.size > 0;
    for (auto it = g_written.begin(); it != g_written.end();)
    {
        if (it->second.rec != rec)
        {
            ++it;
            continue;
        }
        const Written& w = it->second;
        uint64_t cur = 0;
        const uintptr_t vt = rec < static_cast<int>(g_recs.size()) ? g_recs[rec].vtable : 0;
        const bool inside = haveType && w.addr >= w.obj && w.addr - w.obj + static_cast<uintptr_t>(w.size) <= type.size;
        if (vt && inside && !w.gaveUp && StillThatRecord(w.obj, vt, rec, &pc) && reflect::ReadRaw(w.addr, w.kind, &cur, &pc) &&
            cur == w.written && cur != w.original && mem::WriteHeap(w.addr, &w.original, static_cast<size_t>(w.size)))
            ++restored;
        it = g_written.erase(it);
        ++n;
    }
    if (n)
        BPAI_LOG("%s %s: %d changed value(s) no longer tracked (%d put back on the old object; re-applied when found again)",
                 RecName(rec), why, n, restored);
}

void ApplyLocked()
{
    if (g_state.load() != static_cast<int>(api::State::Ready) || g_recs.empty())
        return;
    if (!g_cfg.enabled)
    {
        if (!g_written.empty())
            RestoreAllLocked("master switch off", false);
        for (const settings::Override& o : g_cfg.overrides)
            g_overrideState[OKey(o.id, o.path)] = "master switch off";
        g_behLogged.clear(); // (the Behaviour summaries are logged again when the switch goes on)
        if (g_behStats.empty() || GetTickCount64() - g_behStatsAt > 5000)
        {
            // The Behaviour rows' counts for the menus (nothing written)
            mem::PageCache spc;
            GatherBehaviourLocked(nullptr, [](int rec) { return g_recs[rec].found; }, &spc);
        }
        return;
    }
    mem::PageCache pc;
    // (every write and restore is logged at the "Everything" log level; otherwise kLogLinesPerPass a pass)
    g_logBudget = g_logLevel >= 2 ? 1000000 : kLogLinesPerPass;
    std::vector<signed char> valid(g_recs.size(), -1);
    std::vector<int> lost;
    auto isValid = [&](int rec) {
        if (valid[rec] < 0)
        {
            valid[rec] = RecordValidNow(rec, &pc) ? 1 : 0;
            if (!valid[rec] && g_recs[rec].found)
                lost.push_back(rec);
        }
        return valid[rec] == 1;
    };

    std::map<uintptr_t, Desired> want;
    std::map<std::string, std::pair<uintptr_t, int>> overrideAddr; // override key -> {address, record}
    for (const settings::Override& o : g_cfg.overrides)
    {
        const std::string key = OKey(o.id, o.path);
        const int rec = catalogue::Find(o.id);
        if (rec < 0)
        {
            g_overrideState[key] = "not a catalogued record";
            continue;
        }
        if (!g_recs[rec].found)
        {
            g_overrideState[key] = "record not loaded";
            continue;
        }
        if (!isValid(rec))
        {
            g_overrideState[key] = "record moved: rescanning";
            continue;
        }
        reflect::Leaf leaf;
        std::string err;
        if (!reflect::Resolve(g_recs[rec].obj, g_recs[rec].ti, o.path, &leaf, &err, &pc))
        {
            g_overrideState[key] = err;
            continue;
        }
        if (!leaf.editable)
        {
            g_overrideState[key] = "read-only field";
            continue;
        }
        Desired d;
        if (!reflect::DoubleToRaw(leaf.kind, o.value, &d.raw))
        {
            g_overrideState[key] = std::string("value out of range for a ") + reflect::KindName(leaf.kind);
            continue;
        }
        d.rec = rec;
        d.obj = g_recs[rec].obj;
        d.kind = leaf.kind;
        d.path = o.path;
        d.source = "override";
        want[leaf.address] = d;
        overrideAddr[key] = {leaf.address, rec};
    }
    // The Behaviour tab's rows (2026-12-20): after the single values (an override on the same field wins), before the
    // group sliders (a row wins over the Main page's slider on the same field).
    GatherBehaviourLocked(&want, isValid, &pc);
    // Scales. Every scale's leaves are gathered (set or not) to find memory reached from both a teammate and an enemy
    // record (a buffer the game shares between them): such an address is skipped, as a shared record would be.
    struct Claim
    {
        int rec = -1;
        Who who = Who::Teammates;
        bool aliased = false;
    };
    std::map<uintptr_t, Claim> claims;
    std::vector<std::pair<uintptr_t, Desired>> scaled;
    for (int si = 0; si < kScaleCount; ++si)
    {
        const ScaleDef& s = kScales[si];
        const double v = ScaleValue(s);
        const bool active = std::fabs(v - 1.0) >= 1e-6 && v > 0.0;
        for (int rec : g_scaleTargets[si].recs)
        {
            if (rec < 0 || rec >= static_cast<int>(g_recs.size()) || !g_recs[rec].found || !isValid(rec))
                continue;
            std::vector<std::pair<uintptr_t, std::string>> leaves;
            ScaleLeaves(rec, s, &leaves, &pc);
            for (const auto& leaf : leaves)
            {
                auto c = claims.find(leaf.first);
                if (c == claims.end())
                    claims[leaf.first] = Claim{rec, s.who, false};
                else if (c->second.rec != rec && c->second.who != s.who)
                    c->second.aliased = true;
                if (!active)
                    continue;
                Desired d;
                d.rec = rec;
                d.obj = g_recs[rec].obj;
                d.kind = 0x0A;
                d.path = leaf.second;
                d.source = std::string("scale ") + s.key;
                d.isScale = true;
                d.factor = v;
                d.divide = s.divide;
                scaled.emplace_back(leaf.first, d);
            }
        }
    }
    for (const auto& sd : scaled)
    {
        if (want.count(sd.first))
            continue; // an override on the same field wins (and the first scale to claim an address)
        if (claims[sd.first].aliased)
        {
            if (g_aliasLogged.insert(sd.first).second)
                PassLog("%s: the same memory belongs to a teammate and an enemy record: skipped by the sliders",
                        FieldText(sd.second.rec, sd.second.path).c_str());
            continue;
        }
        want[sd.first] = sd.second;
    }
    for (int rec : lost)
    {
        ForgetRecordLocked(rec, "moved or went away");
        g_discoverRequested = true;
    }

    int writes = 0;
    bool armTried = false; // (a marker that can't be written is tried once here, and again by the pass's CheckMarkerLocked)
    std::set<uintptr_t> touched;
    std::map<uintptr_t, const char*> failed;
    for (const auto& kv : want)
    {
        const uintptr_t addr = kv.first;
        const Desired& d = kv.second;
        const int size = reflect::KindSize(d.kind);
        uint64_t cur = 0;
        if (size <= 0 || !reflect::ReadRaw(addr, d.kind, &cur, &pc))
        {
            failed[addr] = "not readable right now";
            if (g_written.count(addr))
                touched.insert(addr); // (kept with its original: a passing read failure must not lose it)
            continue;
        }
        auto it = g_written.find(addr);
        const bool fresh = it == g_written.end() || it->second.kind != d.kind || it->second.obj != d.obj || it->second.rec != d.rec ||
                           it->second.path != d.path;
        bool carry = false;
        uint64_t carried = 0;
        if (it != g_written.end() && fresh)
        {
            // Another field's entry at this address. If that field still resolves here, it is the same memory reached
            // from two records: while it holds the old entry's value, the old entry's original is the game's value.
            // Otherwise the memory belongs to this field now and holds the game's value for it.
            const Written& o = it->second;
            if (o.kind == d.kind && !o.gaveUp && cur == o.written && cur != o.original && StillResolves(o, &pc))
            {
                carry = true;
                carried = o.original;
            }
            g_written.erase(it);
        }
        Written& w = g_written[addr];
        if (fresh)
        {
            w.rec = d.rec;
            w.obj = d.obj;
            w.addr = addr;
            w.kind = d.kind;
            w.size = size;
            w.original = carry ? carried : cur;
            w.written = cur;
            SetIntent(w, d);
        }
        else
        {
            if (!SameIntent(w, d))
            {
                SetIntent(w, d); // the user asked for something else: the game gets another try
                w.fights = 0;
                w.gaveUp = false;
            }
            if (w.gaveUp)
            {
                // The game owns this value now: its current value is the original (a restore then writes nothing).
                w.original = cur;
                w.written = cur;
                w.path = d.path;
                w.source = d.source;
                touched.insert(addr);
                continue;
            }
            if (cur != w.written)
            {
                // The game (a data reload, Ubisoft's live tuning) wrote the field. A new value is the new original; the
                // mod's value is applied again -- unless the game keeps doing it, then the game's value is left alone.
                const ULONGLONG nowMs = GetTickCount64();
                if (nowMs - w.lastFight > kFightWindowMs)
                    w.fights = 0;
                w.lastFight = nowMs;
                if (cur != w.original)
                {
                    PassLog("%s changed by the game (%s -> %s): that is the new original", FieldText(w.rec, d.path).c_str(),
                            reflect::FormatValue(w.kind, w.written).c_str(), reflect::FormatValue(w.kind, cur).c_str());
                    w.original = cur;
                }
                if (++w.fights >= kMaxFights)
                {
                    PassLog("%s: the game keeps writing it -- left at the game's value (%s) until you change the value",
                            FieldText(w.rec, d.path).c_str(), reflect::FormatValue(w.kind, cur).c_str());
                    w.gaveUp = true;
                    w.written = cur;
                    w.path = d.path;
                    w.source = d.source;
                    touched.insert(addr);
                    Bump();
                    continue;
                }
            }
        }
        w.path = d.path;
        w.source = d.source;
        touched.insert(addr);
        const uint64_t target = d.isScale ? ScaledRaw(w.original, d) : d.raw;
        if (cur == target)
        {
            w.written = target;
            continue;
        }
        if (!armTried)
        {
            armTried = true;
            ArmMarkerLocked(); // (before the write: the marker is there before the value is; after a refused write the
                               // pass's CheckMarkerLocked takes it away again when nothing of the mod's is in the game)
        }
        if (mem::WriteHeap(addr, &target, static_cast<size_t>(size)))
        {
            PassLog("set %s %s -> %s (%s)", FieldText(d.rec, d.path).c_str(), reflect::FormatValue(d.kind, cur).c_str(),
                    reflect::FormatValue(d.kind, target).c_str(), d.source.c_str());
            w.written = target;
            ++writes;
        }
        else if (cur == w.written && w.written != w.original)
        {
            // A value of the mod's written earlier is still in the game (the user asked for another one, or the entry
            // carries the original of another field's value at this memory): kept, original and all, so the marker stays
            // and master off / Reset / Stop still put it back. The new value is tried again next pass.
            BPAI_ERROR("write to %s at %p refused (not a writable heap page): the value set before (%s; original %s) stays",
                       FieldText(d.rec, d.path).c_str(), reinterpret_cast<void*>(addr), reflect::FormatValue(d.kind, cur).c_str(),
                       reflect::FormatValue(d.kind, w.original).c_str());
            failed[addr] = "write refused (not a writable heap page): the value set before is still in the game";
        }
        else
        {
            // Nothing of the mod's at this address (a fresh entry, or the game's value is there): not tracked.
            BPAI_ERROR("write to %s at %p refused (not a writable heap page): left unchanged", FieldText(d.rec, d.path).c_str(),
                       reinterpret_cast<void*>(addr));
            failed[addr] = "write refused (not a writable heap page)";
            touched.erase(addr);
            g_written.erase(addr);
        }
    }
    int restored = 0;
    for (auto it = g_written.begin(); it != g_written.end();)
    {
        if (touched.count(it->first))
        {
            ++it;
            continue;
        }
        RestoreOne(it->second, "no longer set", false, &pc);
        it = g_written.erase(it);
        ++restored;
    }
    for (const auto& kv : overrideAddr)
    {
        auto it = g_written.find(kv.second.first);
        auto f = failed.find(kv.second.first);
        if (it != g_written.end() && (it->second.rec != kv.second.second || it->second.source != "override" ||
                                      OKey(catalogue::At(it->second.rec).id, it->second.path) != kv.first))
            g_overrideState[kv.first] = "not applied: another single value sets the same memory";
        else // (a failure this pass first: a refused write can leave an entry with the value set before)
            g_overrideState[kv.first] = f != failed.end()     ? f->second
                                        : it != g_written.end() ? (it->second.gaveUp ? "the game keeps resetting it (not applied)" : "applied")
                                                                : "not applied";
    }
    if (writes || restored)
        Bump();
}

void Discover(bool first)
{
    const ULONGLONG t0 = GetTickCount64();
    mem::PageCache pc;
    const int n = catalogue::Count();
    std::vector<RecState> fresh(n);
    int found = 0, idChecked = 0, mismatch = 0;
    for (int i = 0; i < n; ++i)
    {
        const catalogue::Row& row = catalogue::At(i);
        const uintptr_t obj = db::FindObject(row.id, &pc);
        if (!obj)
            continue;
        db::ObjectInfo info;
        bool idUnknown = false;
        if (!db::Validate(obj, row.id, row.classHash, &info, &idUnknown, &pc))
        {
            ++mismatch;
            if (first)
                BPAI_DETAIL("%s (%s): the id table gives %p, which doesn't validate (class %08X, id %s): ignored", row.name,
                            Hex16(row.id).c_str(), reinterpret_cast<void*>(obj), info.classHash, Hex16(info.id).c_str());
            continue;
        }
        RecState& r = fresh[i];
        r.obj = obj;
        r.vtable = info.vtable;
        r.ti = info.typeInfo;
        r.found = true;
        r.idChecked = !idUnknown;
        ++found;
        idChecked += r.idChecked ? 1 : 0;
    }
    // Live users: each found config root's handle members name the records that kind of NPC uses, and those records'
    // own handles one hop further (a root -> its visual detection config -> that config's fill-time curves). Never
    // through another root.
    int roots = 0, refs = 0;
    std::vector<std::set<int>> hop(n);
    std::vector<char> hopDone(n, 0);
    for (int i = 0; i < n; ++i)
    {
        const catalogue::Row& row = catalogue::At(i);
        if (!fresh[i].found || !catalogue::IsRootClass(row.classHash))
            continue;
        ++roots;
        const bool team = catalogue::IsTeammateRoot(row);
        std::set<int> direct;
        HandleTargets(fresh[i].obj, fresh[i].ti, nullptr, 0, &direct, &pc);
        refs += static_cast<int>(direct.size());
        std::set<int> uses = direct;
        for (int j : direct)
        {
            if (!fresh[j].found || catalogue::IsRootClass(catalogue::At(j).classHash))
                continue;
            if (!hopDone[j])
            {
                hopDone[j] = 1;
                HandleTargets(fresh[j].obj, fresh[j].ti, nullptr, 0, &hop[j], &pc);
            }
            uses.insert(hop[j].begin(), hop[j].end());
        }
        uses.erase(i);
        for (int j : uses)
            (team ? fresh[j].liveTeam : fresh[j].liveOther)++;
    }
    const bool usersLive = roots > 0 && refs > 0;
    for (RecState& r : fresh)
        r.usersLive = usersLive;
    const ULONGLONG ms = GetTickCount64() - t0;
    int bySec[5] = {}, totSec[5] = {};
    std::vector<int> missing;
    for (int i = 0; i < n; ++i)
    {
        for (int s = 0; s < 5; ++s)
            if (strcmp(catalogue::At(i).section, kSections[s]) == 0)
            {
                ++totSec[s];
                bySec[s] += fresh[i].found ? 1 : 0;
            }
        if (!fresh[i].found)
            missing.push_back(i);
    }

    int before;
    {
        Guard g;
        before = g_found;
        for (int i = 0; i < n && i < static_cast<int>(g_recs.size()); ++i)
            if (g_recs[i].found && (!fresh[i].found || fresh[i].obj != g_recs[i].obj))
                ForgetRecordLocked(i, fresh[i].found ? "moved" : "went away");
        g_recs.swap(fresh);
        g_objToRec.clear();
        for (int i = 0; i < n; ++i)
            if (g_recs[i].found)
                g_objToRec[g_recs[i].obj] = i;
        g_found = found;
        g_idChecked = idChecked;
        g_rootRefs = refs;
        g_usersLive = usersLive;
        g_lastDiscovery = GetTickCount64();
    }
    Bump();
    if (first || found != before)
    {
        BPAI_LOG("records: %d of %d found (%d id-checked, %d rejected by validation) in %llu ms -- teammates %d/%d, enemies "
                 "%d/%d, drones and vehicles %d/%d, animals %d/%d, other %d/%d; %d config roots -> %d record references (%s)",
                 found, n, idChecked, mismatch, ms, bySec[0], totSec[0], bySec[1], totSec[1], bySec[2], totSec[2], bySec[3],
                 totSec[3], bySec[4], totSec[4], roots, refs, usersLive ? "live users" : "users from the shipped data");
        if (first && !missing.empty())
        {
            for (size_t k = 0; k < missing.size() && k < 40; ++k)
            {
                const catalogue::Row& row = catalogue::At(missing[k]);
                BPAI_LOG("  missing: %s / %s / %s (%s)", row.section, row.group, row.name, Hex16(row.id).c_str());
            }
            if (missing.size() > 40)
                BPAI_LOG("  ... and %d more missing (the dump lists them all)", static_cast<int>(missing.size()) - 40);
        }
    }
}

// ---- dump ----

std::string DescribeTarget(uintptr_t target, uint64_t targetId, const std::unordered_map<uintptr_t, int>& objToRec)
{
    if (targetId)
    {
        const int j = catalogue::Find(targetId);
        std::string s = "-> ";
        s += j >= 0 ? catalogue::At(j).name : ("id " + Hex16(targetId));
        if (!target)
            s += " (not loaded)";
        return s;
    }
    if (!target)
        return "none";
    auto it = objToRec.find(target);
    if (it != objToRec.end())
        return std::string("-> ") + catalogue::At(it->second).name;
    char b[48];
    snprintf(b, sizeof(b), "-> object %p", reinterpret_cast<void*>(target));
    return b;
}

bool WriteDumpImpl(std::string* pathOut, std::string* note)
{
    std::vector<RecState> recs;
    std::map<uintptr_t, Written> written;
    std::unordered_map<uintptr_t, int> objToRec;
    settings::Data cfg;
    {
        Guard g;
        if (g_state.load() != static_cast<int>(api::State::Ready) || g_recs.empty())
        {
            if (note)
                *note = "the game's data isn't ready yet";
            return false;
        }
        recs = g_recs;
        written = g_written;
        objToRec = g_objToRec;
        cfg = g_cfg;
    }
    const ULONGLONG t0 = GetTickCount64();
    const std::string path = GameFolder() + "bpai_configs.txt";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "w") != 0 || !f)
    {
        if (note)
            *note = "could not create bpai_configs.txt";
        return false;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    int found = 0;
    for (const RecState& r : recs)
        found += r.found ? 1 : 0;
    fprintf(f, "GRB AI Tuner %s -- AI config dump, %04u-%02u-%02u %02u:%02u:%02u\n", kVersion, t.wYear, t.wMonth, t.wDay, t.wHour,
            t.wMinute, t.wSecond);
    int active = 0;
    for (const auto& kv : written)
        active += kv.second.gaveUp ? 0 : 1;
    fprintf(f, "GRB.exe base %p. Master switch %s. %d of %d catalogued records found; %d value(s) changed by the mod right now.\n",
            reinterpret_cast<void*>(mem::Base()), cfg.enabled ? "ON" : "off", found, catalogue::Count(), active);
    fprintf(f, "Per record: section / group, name, 64-bit id, class, address, vtable, users (config roots that reference it:\n"
               "teammate / other; live = read from the game now, static = the shipped data), SHARED when both use it.\n"
               "Per field: offset from the record, name (CRC32 match) or property hash, kind, value. 'mod:' = the mod changed\n"
               "it (original shown). '(setter)' = set through a setter: read-only here. Field paths for overrides are in [].\n\n");
    std::string lastGroup;
    mem::PageCache pc;
    int fields = 0;
    for (int i = 0; i < catalogue::Count(); ++i)
    {
        const catalogue::Row& row = catalogue::At(i);
        const RecState& r = recs[i];
        if (!r.found)
            continue;
        const std::string group = std::string(row.section) + " / " + row.group;
        if (group != lastGroup)
        {
            fprintf(f, "\n======== %s ========\n", group.c_str());
            lastGroup = group;
        }
        const bool live = r.usersLive;
        const int team = live ? std::max(r.liveTeam, row.staticTeamUsers) : row.staticTeamUsers;
        const int other = live ? std::max(r.liveOther, row.staticOtherUsers) : row.staticOtherUsers;
        fprintf(f, "\n%s  id %s  class %s (0x%08X)  @ %p  vt GRB+%IX  users %d teammate / %d other (%s)%s%s\n", row.name,
                Hex16(row.id).c_str(), catalogue::HashLabel(row.classHash).c_str(), row.classHash, reinterpret_cast<void*>(r.obj),
                r.vtable - mem::Base(), team, other, live ? "live" : "static", team > 0 && other > 0 ? "  SHARED" : "",
                r.idChecked ? "" : "  (id not cross-checked)");
        std::vector<reflect::FieldRow> rows;
        reflect::Enumerate(r.obj, r.ti, &rows, &pc);
        for (const reflect::FieldRow& row2 : rows)
        {
            ++fields;
            std::string off;
            char b[32];
            if (row2.address >= r.obj && row2.address - r.obj < 0x100000)
                snprintf(b, sizeof(b), "+0x%03IX", row2.address - r.obj);
            else if (row2.address)
                snprintf(b, sizeof(b), "@%p", reinterpret_cast<void*>(row2.address));
            else
                snprintf(b, sizeof(b), "(setter)");
            off = b;
            std::string label = catalogue::PathLabel(row2.path);
            const int indent = 4 + 2 * row2.depth;
            std::string value;
            if (row2.leaf)
            {
                uint64_t raw = 0;
                value = reflect::ReadRaw(row2.address, row2.kind, &raw, &pc) ? reflect::FormatValue(row2.kind, raw) : "(unreadable)";
                auto w = written.find(row2.address);
                if (w != written.end())
                    value += w->second.gaveUp ? "   mod: the game keeps resetting it (" + w->second.source + "): left at the game's value"
                                              : "   mod: original " + reflect::FormatValue(w->second.kind, w->second.original) + " (" +
                                                    w->second.source + ")";
            }
            else if (!row2.address)
                value = "(set through a setter: read-only)";
            else if (reflect::IsArray(row2.kind))
                value = std::to_string(row2.count) + " element(s)" + (row2.count > reflect::kMaxElements ? " (first 64 listed)" : "");
            else if (reflect::VectorComponents(row2.kind))
                value = std::to_string(reflect::VectorComponents(row2.kind)) + " floats";
            else if (reflect::IsStruct(row2.kind))
                value = "struct";
            else if (row2.kind == 0x1C || row2.kind == 0x12 || row2.kind == 0x14 || row2.kind == 0x15 || row2.kind == 0x1E)
                value = DescribeTarget(row2.target, row2.targetId, objToRec);
            else
                value = "(not shown)";
            fprintf(f, "%*s%-9s %-40s %-8s = %s   [%s]\n", indent, "", off.c_str(), label.c_str(), reflect::KindName(row2.kind),
                    value.c_str(), row2.path.c_str());
        }
    }
    fprintf(f, "\n\n======== Not found in memory (not loaded, or not this build's data) ========\n");
    for (int i = 0; i < catalogue::Count(); ++i)
        if (!recs[i].found)
            fprintf(f, "%s / %s / %s  id %s  class 0x%08X\n", catalogue::At(i).section, catalogue::At(i).group, catalogue::At(i).name,
                    Hex16(catalogue::At(i).id).c_str(), catalogue::At(i).classHash);
    const bool ok = fflush(f) == 0;
    fclose(f);
    char b[200];
    snprintf(b, sizeof(b), "bpai_configs.txt written: %d records, %d fields (%llu ms)", found, fields, GetTickCount64() - t0);
    BPAI_LOG("%s", b);
    if (pathOut)
        *pathOut = path;
    if (note)
        *note = ok ? b : "bpai_configs.txt: write error";
    return ok;
}

// Settings are written at most every half second (a dragged slider would otherwise rewrite the file every frame): a
// change marks them dirty and the engine thread writes them; without the engine thread they are written at once.
std::atomic<bool> g_workerRunning{false};
bool g_saveDirty = false;
ULONGLONG g_saveDue = 0;

void FlushSaveLocked(bool force)
{
    if (!g_saveDirty || (!force && GetTickCount64() < g_saveDue))
        return;
    g_saveDirty = false;
    static const std::vector<settings::ProfileLine> layout = [] {
        std::vector<settings::ProfileLine> l;
        for (const behaviour::Row& r : behaviour::Rows())
            l.push_back({r.key, r.heading, std::string(r.label) + (r.experimental ? " (experimental)" : "")});
        return l;
    }();
    if (!settings::Save(
            g_cfg,
            [](uint64_t id, const std::string& path) {
                const int rec = catalogue::Find(id);
                return std::string(rec >= 0 ? catalogue::At(rec).name : "?") + "." + catalogue::PathLabel(path);
            },
            &layout))
    {
        BPAI_ERROR("could not write %s", settings::Path().c_str());
        return;
    }
    std::string scales;
    for (const auto& kv : g_cfg.scales)
    {
        char b[96];
        snprintf(b, sizeof(b), "%s%s %.3g", scales.empty() ? "" : ", ", kv.first.c_str(), kv.second);
        scales += b;
    }
    BPAI_LOG("settings saved: master switch %s, %d override(s), scales: %s", g_cfg.enabled ? "ON" : "off",
             static_cast<int>(g_cfg.overrides.size()), scales.empty() ? "all 1 (the game's values)" : scales.c_str());
}

void SaveLocked()
{
    g_saveDirty = true;
    g_saveDue = GetTickCount64() + 500;
    if (!g_workerRunning)
        FlushSaveLocked(true);
    Bump();
}

bool HostIsGame()
{
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* name = strrchr(exe, '\\');
    return _stricmp(name ? name + 1 : exe, "GRB.exe") == 0;
}

// The settings at start: bpai_settings.ini read, its [Scales] matched to the known scales (any case) and kept inside
// their ranges, and the safe start: a bpai_session.lock left by the last session (it ended without a clean close of the
// game window while AI Tuner values were in the game: a crash?) turns the master switch off for this start, the values
// kept. Lines for the log go to notes.
void LoadSettingsLocked(std::vector<std::string>* notes)
{
    std::string note;
    g_cfg = settings::Load(&note);
    g_logLevel = g_cfg.logLevel;
    notes->push_back(note);
    std::vector<settings::ScaleLimit> limits;
    for (const ScaleDef& s : kScales)
        limits.push_back({s.key, s.minValue, s.maxValue});
    settings::NormalizeScales(&g_cfg, limits, notes);
    // (2026-12-20) the profiles' keys matched to the Behaviour rows in any case (a key no row has is kept and written back,
    // unused), values kept inside the rows' ranges
    for (settings::Profile& p : g_cfg.profiles)
    {
        std::map<std::string, double> values;
        for (const auto& kv : p.values)
        {
            const behaviour::Row* r = behaviour::FindRow(kv.first);
            if (!r)
            {
                notes->push_back("bpai_settings.ini [Profile: " + p.name + "]: \"" + kv.first + "\" is not a Behaviour row of this version (kept, unused)");
                values[kv.first] = kv.second;
                continue;
            }
            const double c = behaviour::Clamp(*r, kv.second);
            if (c != kv.second)
                notes->push_back("bpai_settings.ini [Profile: " + p.name + "]: " + r->key + "=" + Fmt("%.6g", kv.second) + " outside its range: " +
                                 Fmt("%.6g", c) + " used");
            values[r->key] = c;
        }
        p.values.swap(values);
    }
    // (2026-12-20) the Behaviour profile in effect must exist
    if (!SavedProfileLocked(g_cfg.activeProfile) && !behaviour::IsPresetName(g_cfg.activeProfile))
    {
        notes->push_back("bpai_settings.ini [Behaviour]: profile \"" + g_cfg.activeProfile + "\" doesn't exist: \"" +
                         behaviour::kGameDefault() + "\" used");
        g_cfg.activeProfile = behaviour::kGameDefault();
    }
    else
        g_cfg.activeProfile = ProfileLocked(g_cfg.activeProfile).name; // (its own spelling)
    notes->push_back("behaviour profile: \"" + g_cfg.activeProfile + "\" (" + std::to_string(g_cfg.profiles.size()) +
                     " saved profile(s)); next-profile key " + g_cfg.profileHotkey);
    const std::string marker = MarkerPath();
    if (GetFileAttributesA(marker.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        DeleteFileA(marker.c_str());
        if (g_cfg.enabled)
        {
            g_cfg.enabled = false;
            g_safeNote = "Safe start: the last session ended while AI Tuner values were in the game, without the game window "
                         "closing normally (a crash?), so the master switch is OFF for now. Your values are kept: turn it on "
                         "when you are ready, or clear the value you suspect first (Changes page).";
            notes->push_back("safe start: bpai_session.lock was left by the last session (it ended while AI Tuner values were "
                             "in the game, without a clean close of the game window: a crash?): master switch OFF for this "
                             "start (saved); values kept");
            SaveLocked();
        }
        else
            notes->push_back("safe start: bpai_session.lock left by the last session removed (the master switch is off already)");
    }
}

DWORD WINAPI EngineThread(void*)
{
    // Another program that loads version.dll from the game folder (a launcher, a crash reporter) gets the plain proxy
    // and nothing else: no settings, no log (its bpai.log would push the game's own session log out).
    if (!HostIsGame())
    {
        g_state = static_cast<int>(api::State::WrongHost);
        return 0;
    }
    std::vector<std::string> notes;
    {
        Guard g;
        LoadSettingsLocked(&notes);
    }
    char self[MAX_PATH] = {};
    HMODULE me = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(&EngineThread), &me);
    GetModuleFileNameA(me, self, MAX_PATH);
    BPAI_LOG("GRB AI Tuner %s loaded from %s", kVersion, self);
    for (const std::string& n : notes)
        BPAI_LOG("%s", n.c_str());
    // The menus (in-game overlay + SteamVR tab) on their own threads: they wait for the game window themselves, and they
    // show the status even when the build check below fails.
    ui::Start();
    // Build check, retried while the protection unpacks the game's code.
    const ULONGLONG start = GetTickCount64();
    char last[200] = "";
    for (;;)
    {
        if (g_stop)
            return 0;
        char n[200];
        if (db::VerifyBuild(n, sizeof(n)))
        {
            BPAI_LOG("GRB.exe base %p: %s", reinterpret_cast<void*>(mem::Base()), n);
            break;
        }
        const bool sizeWrong = mem::SizeOfImage() != 0 && mem::SizeOfImage() != db::kAnalysedSizeOfImage;
        if (sizeWrong || GetTickCount64() - start > 600000)
        {
            g_state = static_cast<int>(api::State::WrongBuild);
            snprintf(g_buildNote, sizeof(g_buildNote), "%s", n);
            BPAI_ERROR("build check failed: %s -- the AI Tuner stays inactive (nothing is ever written)", n);
            Bump();
            return 0;
        }
        if (strcmp(n, last) != 0)
        {
            BPAI_DETAIL("build check: waiting (%s)", n);
            snprintf(last, sizeof(last), "%s", n);
        }
        WaitForSingleObject(g_wake, 2000);
    }
    g_state = static_cast<int>(api::State::WaitingForGame);
    Bump();
    bool said = false;
    while (!db::TablesReady())
    {
        if (!said)
        {
            BPAI_LOG("waiting for the game's data tables");
            said = true;
        }
        if (g_stop)
            return 0;
        WaitForSingleObject(g_wake, 2000);
    }
    // The tables fill while the game loads: give them a moment before the first full pass.
    WaitForSingleObject(g_wake, 3000);
    g_state = static_cast<int>(api::State::Ready);
    Discover(true);
    g_workerRunning = true;
    while (!g_stop)
    {
        const ULONGLONG now = GetTickCount64();
        int found;
        {
            Guard g;
            found = g_found;
        }
        const ULONGLONG interval = found < catalogue::Count() ? kRescanMissingMs : kRescanAllMs;
        if (g_discoverRequested.exchange(false) || now - g_lastDiscovery > interval)
            Discover(false);
        {
            Guard g;
            {
                mem::PageCache pc;
                UpdateScaleTargetsLocked(&pc);
            }
            ApplyLocked();
            CheckMarkerLocked();
            FlushSaveLocked(false);
        }
        if (g_dumpRequested.exchange(false))
        {
            std::string p, n;
            WriteDumpImpl(&p, &n);
            Guard g;
            g_dumpNote = n;
            Bump();
        }
        WaitForSingleObject(g_wake, kApplyIntervalMs);
    }
    Guard g;
    g_workerRunning = false;
    FlushSaveLocked(true);
    RestoreAllLocked("stopping", false);
    return 0;
}

} // namespace

// (No restore at process exit: the values live only in the game's memory and go with it. DllMain does nothing then.)

namespace api {

const char* Version() { return kVersion; }

void Start()
{
    bool expected = false;
    if (!g_started.compare_exchange_strong(expected, true))
        return;
    // One engine per process: a second copy of the mod (e.g. version.dll plus a renamed copy under another loader)
    // stays passive, or both would write the same fields and take each other's values for the originals.
    char name[64];
    snprintf(name, sizeof(name), "Local\\GRB_AI_Tuner_%lu", GetCurrentProcessId());
    HANDLE one = CreateMutexA(nullptr, FALSE, name);
    if (!one || GetLastError() == ERROR_ALREADY_EXISTS)
    {
        g_state = static_cast<int>(State::Duplicate);
        return;
    }
    g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, EngineThread, nullptr, 0, nullptr);
}

void Stop()
{
    if (!g_started)
        return;
    ui::Stop(); // (the menus first: they call the API)
    g_stop = true;
    Wake();
    if (g_thread)
        WaitForSingleObject(g_thread, 5000);
    Guard g;
    g_workerRunning = false;
    FlushSaveLocked(true);
    RestoreAllLocked("stopped", false);
}

State GetState() { return static_cast<State>(g_state.load()); }

std::string StatusText()
{
    Guard g;
    char b[400];
    switch (GetState())
    {
    case State::Starting: return "Starting (checking the game build)";
    case State::WrongHost: return "Inactive: the host is not GRB.exe";
    case State::Duplicate: return "Inactive: another copy of the AI Tuner already runs in this game (remove one)";
    case State::WrongBuild:
        snprintf(b, sizeof(b), "Inactive: not the analysed GRB.exe build (%s); nothing is changed", g_buildNote);
        return b;
    case State::WaitingForGame: return "Waiting for the game's data";
    case State::Ready:
    {
        int scales = 0;
        for (const auto& kv : g_cfg.scales)
            scales += std::fabs(kv.second - 1.0) > 1e-6 && FindScale(kv.first) ? 1 : 0;
        const int active = ActiveCountLocked(), gaveUp = static_cast<int>(g_written.size()) - active;
        char extra[96] = "";
        if (gaveUp)
            snprintf(extra, sizeof(extra), ", %d left to the game (it keeps resetting them)", gaveUp);
        snprintf(b, sizeof(b), "%s | %d of %d records found | profile \"%s\" | %d override(s), %d scale(s) set | %d value(s) changed%s",
                 g_cfg.enabled ? "ON" : "OFF (nothing changed)", g_found, catalogue::Count(), ActiveProfileLocked().name.c_str(),
                 static_cast<int>(g_cfg.overrides.size()), scales, active, extra);
        return b;
    }
    }
    return "?";
}

uint64_t ChangeCounter() { return g_change.load(); }

bool Enabled()
{
    Guard g;
    return g_cfg.enabled;
}

void SetEnabled(bool on)
{
    Guard g;
    if (g_cfg.enabled == on)
        return;
    g_cfg.enabled = on;
    BPAI_LOG("master switch %s", on ? "ON" : "off");
    if (!on)
        RestoreAllLocked("master switch off", false);
    else
        g_safeNote.clear(); // (the user turned it back on after a safe start)
    SaveLocked();
    Wake();
}

std::string SafeStartNote()
{
    Guard g;
    return g_safeNote;
}

void NoteCleanExit()
{
    const State s = GetState();
    if (s == State::WrongHost || s == State::Duplicate)
        return; // (nothing of ours ran: and no log in a host that isn't the game)
    Guard g;
    const int inGame = InGameCountLocked();
    const bool armed = g_markerArmed;
    DisarmMarkerLocked();
    g_cleanCloseAt = std::max<ULONGLONG>(GetTickCount64(), 1);
    if (inGame || armed)
        BPAI_LOG("safe start: the game window closed normally: bpai_session.lock removed (%d AI Tuner value(s) still in the "
                 "game; written again at once if the game makes a new window, or if it still runs with them in %llu s)",
                 inGame, kRearmAfterCloseMs / 1000);
    else
        BPAI_LOG("safe start: the game window closed normally (no AI Tuner value in the game)");
}

void NoteGameWindow()
{
    const State s = GetState();
    if (s == State::WrongHost || s == State::Duplicate)
        return;
    Guard g;
    if (!g_cleanCloseAt)
        return; // (no clean-close note pending: the first game window, or a write / the 10 s check came first)
    g_cleanCloseAt = 0;
    const int inGame = InGameCountLocked();
    if (!inGame)
    {
        BPAI_LOG("safe start: the game made a new window after its window closed (no AI Tuner value in the game)");
        return;
    }
    BPAI_LOG("safe start: the game made a new window after its window closed, with %d AI Tuner value(s) in the game: "
             "bpai_session.lock written again",
             inGame);
    ArmMarkerLocked(); // (if it can't be written, every engine pass tries again: CheckMarkerLocked)
}

int SectionCount() { return 5; }
const char* SectionName(int index) { return index >= 0 && index < 5 ? kSections[index] : ""; }

int RecordCount() { return catalogue::Count(); }
int FindRecord(uint64_t id) { return catalogue::Find(id); }

bool GetRecord(int index, RecordInfo* out)
{
    if (index < 0 || index >= catalogue::Count())
        return false;
    Guard g;
    const catalogue::Row& row = catalogue::At(index);
    RecordInfo r;
    r.index = index;
    r.id = row.id;
    r.classHash = row.classHash;
    r.className = catalogue::HashLabel(row.classHash);
    r.name = row.name;
    r.section = row.section;
    r.group = row.group;
    if (!g_recs.empty())
    {
        const RecState& s = g_recs[index];
        r.found = s.found;
        r.address = s.obj;
        r.idChecked = s.idChecked;
        Users(index, &r.teammateUsers, &r.otherUsers, &r.usersLive);
    }
    else
    {
        r.teammateUsers = row.staticTeamUsers;
        r.otherUsers = row.staticOtherUsers;
    }
    r.shared = r.teammateUsers > 0 && r.otherUsers > 0;
    for (const settings::Override& o : g_cfg.overrides)
        r.overrides += o.id == row.id ? 1 : 0;
    for (const auto& kv : g_written)
        r.changed += kv.second.rec == index && !kv.second.gaveUp ? 1 : 0;
    *out = r;
    return true;
}

bool GetFields(uint64_t id, std::vector<FieldInfo>* out, std::string* error)
{
    out->clear();
    Guard g;
    const int rec = catalogue::Find(id);
    auto fail = [&](const char* why) {
        if (error)
            *error = why;
        return false;
    };
    if (rec < 0)
        return fail("not a catalogued record");
    if (g_recs.empty() || !g_recs[rec].found)
        return fail("not found in the game's memory (not loaded yet?)");
    mem::PageCache pc;
    if (!RecordValidNow(rec, &pc))
    {
        g_discoverRequested = true;
        Wake();
        return fail("the record moved: looking for it again");
    }
    const RecState& r = g_recs[rec];
    std::vector<reflect::FieldRow> rows;
    reflect::Enumerate(r.obj, r.ti, &rows, &pc);
    out->reserve(rows.size());
    for (const reflect::FieldRow& row : rows)
    {
        FieldInfo fi;
        fi.path = row.path;
        fi.label = catalogue::PathLabel(row.path);
        fi.depth = row.depth;
        fi.kind = row.kind;
        fi.kindName = reflect::KindName(row.kind);
        fi.isValue = row.leaf;
        fi.editable = row.editable;
        fi.count = row.count;
        fi.offset = row.address >= r.obj && row.address - r.obj < 0x100000 ? static_cast<uint32_t>(row.address - r.obj) : 0xFFFFFFFFu;
        if (row.leaf)
        {
            uint64_t raw = 0;
            if (reflect::ReadRaw(row.address, row.kind, &raw, &pc))
            {
                fi.value = reflect::RawToDouble(row.kind, raw);
                fi.text = reflect::FormatValue(row.kind, raw);
            }
            else
                fi.text = "(unreadable)";
            auto w = g_written.find(row.address);
            if (w != g_written.end() && w->second.gaveUp)
                fi.note = "the game keeps resetting it: left at the game's value (" + w->second.source + ")";
            else if (w != g_written.end())
            {
                fi.changed = true;
                fi.original = reflect::RawToDouble(w->second.kind, w->second.original);
                fi.note = "changed by the " + w->second.source;
            }
        }
        else if (!row.address)
        {
            fi.text = "-";
            fi.note = "set through a setter (read-only)";
        }
        else if (reflect::IsArray(row.kind))
            fi.text = std::to_string(row.count) + " element(s)" + (row.count > reflect::kMaxElements ? " (first 64 shown)" : "");
        else if (reflect::VectorComponents(row.kind))
            fi.text = std::to_string(reflect::VectorComponents(row.kind)) + " floats";
        else if (reflect::IsStruct(row.kind))
            fi.text = "struct";
        else if (row.kind == 0x1C || row.kind == 0x12 || row.kind == 0x14 || row.kind == 0x15 || row.kind == 0x1E)
            fi.text = DescribeTarget(row.target, row.targetId, g_objToRec);
        else
            fi.text = "(not shown)";
        for (const settings::Override& o : g_cfg.overrides)
            if (o.id == id && o.path == row.path)
            {
                fi.hasOverride = true;
                fi.overrideValue = o.value;
            }
        out->push_back(std::move(fi));
    }
    return true;
}

bool ReadField(uint64_t id, const std::string& path, double* value, std::string* error)
{
    Guard g;
    const int rec = catalogue::Find(id);
    if (rec < 0 || g_recs.empty() || !g_recs[rec].found)
    {
        if (error)
            *error = "record not found";
        return false;
    }
    mem::PageCache pc;
    reflect::Leaf leaf;
    uint64_t raw = 0;
    if (!reflect::Resolve(g_recs[rec].obj, g_recs[rec].ti, path, &leaf, error, &pc))
        return false;
    if (!reflect::ReadRaw(leaf.address, leaf.kind, &raw, &pc))
    {
        if (error)
            *error = "unreadable";
        return false;
    }
    *value = reflect::RawToDouble(leaf.kind, raw);
    return true;
}

bool SetOverride(uint64_t id, const std::string& pathIn, double value, std::string* error)
{
    std::string path = pathIn;
    for (char& c : path)
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    std::vector<std::pair<uint32_t, int>> segs;
    auto fail = [&](const std::string& why) {
        if (error)
            *error = why;
        return false;
    };
    if (!reflect::ParsePath(path, &segs))
        return fail("bad field path");
    if (!std::isfinite(value))
        return fail("not a number");
    Guard g;
    const int rec = catalogue::Find(id);
    if (rec < 0)
        return fail("not a catalogued record");
    if (!g_recs.empty() && g_recs[rec].found)
    {
        // Checked now when the record is loaded; otherwise kept and checked when it is found.
        mem::PageCache pc;
        reflect::Leaf leaf;
        std::string err;
        if (!reflect::Resolve(g_recs[rec].obj, g_recs[rec].ti, path, &leaf, &err, &pc))
            return fail(err);
        uint64_t raw;
        if (!leaf.editable)
            return fail("read-only field");
        if (!reflect::DoubleToRaw(leaf.kind, value, &raw))
            return fail(std::string("value out of range for a ") + reflect::KindName(leaf.kind));
    }
    bool replaced = false;
    for (settings::Override& o : g_cfg.overrides)
        if (o.id == id && o.path == path)
        {
            o.value = value;
            replaced = true;
        }
    if (!replaced)
        g_cfg.overrides.push_back({id, path, value});
    BPAI_LOG("override %s = %.6g%s", FieldText(rec, path).c_str(), value, g_cfg.enabled ? "" : " (applies when the master switch is on)");
    SaveLocked();
    Wake();
    return true;
}

bool ClearOverride(uint64_t id, const std::string& pathIn)
{
    std::string path = pathIn;
    for (char& c : path)
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    Guard g;
    const size_t before = g_cfg.overrides.size();
    g_cfg.overrides.erase(std::remove_if(g_cfg.overrides.begin(), g_cfg.overrides.end(),
                                         [&](const settings::Override& o) { return o.id == id && o.path == path; }),
                          g_cfg.overrides.end());
    if (g_cfg.overrides.size() == before)
        return false;
    g_overrideState.erase(OKey(id, path));
    BPAI_LOG("override cleared: %s", FieldText(catalogue::Find(id), path).c_str());
    SaveLocked();
    ApplyLocked(); // puts the original back now
    CheckMarkerLocked();
    Wake();
    return true;
}

void ClearAllOverrides()
{
    Guard g;
    if (g_cfg.overrides.empty())
        return;
    g_cfg.overrides.clear();
    g_overrideState.clear();
    BPAI_LOG("all overrides cleared");
    SaveLocked();
    ApplyLocked();
    CheckMarkerLocked();
    Wake();
}

std::vector<OverrideInfo> GetOverrides()
{
    Guard g;
    std::vector<OverrideInfo> out;
    for (const settings::Override& o : g_cfg.overrides)
    {
        OverrideInfo i;
        i.id = o.id;
        i.path = o.path;
        i.label = catalogue::PathLabel(o.path);
        const int rec = catalogue::Find(o.id);
        i.recordName = rec >= 0 ? catalogue::At(rec).name : Hex16(o.id);
        i.value = o.value;
        auto it = g_overrideState.find(OKey(o.id, o.path));
        i.state = it != g_overrideState.end() ? it->second : (g_cfg.enabled ? "pending" : "master switch off");
        i.applied = i.state == "applied";
        out.push_back(std::move(i));
    }
    return out;
}

int ScaleCount() { return kScaleCount; }

bool GetScale(int index, ScaleInfo* out)
{
    if (index < 0 || index >= ScaleCount())
        return false;
    Guard g;
    const ScaleDef& s = kScales[index];
    const ScaleTargetSet& t = g_scaleTargets[index];
    ScaleInfo i;
    i.key = s.key;
    i.label = s.label;
    i.section = s.section;
    i.help = s.help;
    i.value = ScaleValue(s);
    i.minValue = s.minValue;
    i.maxValue = s.maxValue;
    i.step = s.step;
    i.targets = static_cast<int>(t.recs.size());
    i.skippedShared = t.skippedShared;
    char b[160];
    if (g_recs.empty() || !t.known)
        snprintf(b, sizeof(b), "waiting for the game's data");
    else if (!i.targets && !i.skippedShared)
        snprintf(b, sizeof(b), "no matching record found in memory");
    else if (s.target == Target::Curves)
        snprintf(b, sizeof(b), "%d curve(s) of %d config(s)%s", i.targets, t.configs,
                 i.skippedShared ? (", " + std::to_string(i.skippedShared) + " shared skipped").c_str() : "");
    else
        snprintf(b, sizeof(b), "%d record(s)%s", i.targets,
                 i.skippedShared ? (", " + std::to_string(i.skippedShared) + " shared with the other side skipped").c_str() : "");
    i.note = b;
    *out = i;
    return true;
}

bool SetScale(const char* key, double value)
{
    if (!key || !std::isfinite(value))
        return false;
    Guard g;
    const ScaleDef* s = FindScale(key);
    if (!s)
        return false;
    value = std::max(s->minValue, std::min(s->maxValue, value));
    if (std::fabs(value - 1.0) < 1e-6)
        g_cfg.scales.erase(s->key);
    else
        g_cfg.scales[s->key] = value;
    BPAI_DETAIL("scale %s = %.3g%s", s->key, value, g_cfg.enabled ? "" : " (applies when the master switch is on)");
    SaveLocked();
    Wake();
    return true;
}

void ResetAll()
{
    Guard g;
    g_cfg.overrides.clear();
    g_cfg.scales.clear();
    g_overrideState.clear();
    g_cfg.activeProfile = behaviour::kGameDefault(); // (the saved profiles are kept)
    RestoreAllLocked("reset", false);
    BPAI_LOG("reset: every override and scale cleared, behaviour profile \"%s\" in effect", behaviour::kGameDefault());
    SaveLocked();
    Wake();
}

void RequestDump()
{
    {
        Guard g;
        g_dumpNote = "writing bpai_configs.txt...";
    }
    g_dumpRequested = true;
    Wake();
    Bump();
}

std::string DumpNote()
{
    Guard g;
    return g_dumpNote;
}

bool WriteDump(std::string* path, std::string* note)
{
    std::string n;
    const bool ok = WriteDumpImpl(path, &n);
    {
        Guard g;
        g_dumpNote = n;
    }
    if (note)
        *note = n;
    Bump();
    return ok;
}

std::string Hotkey()
{
    Guard g;
    return g_cfg.hotkey;
}

bool SetHotkey(const std::string& text)
{
    unsigned vk, mods;
    if (!settings::ParseHotkey(text, &vk, &mods))
        return false;
    Guard g;
    g_cfg.hotkey = settings::FormatHotkey(vk, mods);
    SaveLocked();
    return true;
}

void HotkeyKey(unsigned* vk, unsigned* mods)
{
    Guard g;
    if (!settings::ParseHotkey(g_cfg.hotkey, vk, mods))
    {
        *vk = VK_F10;
        *mods = 1;
    }
}

int LogLevel()
{
    Guard g;
    return g_cfg.logLevel;
}

void SetLogLevel(int level)
{
    Guard g;
    g_cfg.logLevel = std::max(0, std::min(2, level));
    g_logLevel = g_cfg.logLevel;
    SaveLocked();
}

bool VrTab()
{
    Guard g;
    return g_cfg.vrTab;
}

void SetVrTab(bool on)
{
    Guard g;
    g_cfg.vrTab = on;
    SaveLocked();
}

double MenuScale()
{
    Guard g;
    return g_cfg.menuScale;
}

void SetMenuScale(double scale)
{
    if (!std::isfinite(scale))
        return;
    Guard g;
    g_cfg.menuScale = std::max(settings::kMenuScaleMin, std::min(settings::kMenuScaleMax, scale));
    SaveLocked();
}

bool MenuGamepad()
{
    Guard g;
    return g_cfg.menuGamepad;
}

void SetMenuGamepad(bool on)
{
    Guard g;
    g_cfg.menuGamepad = on;
    SaveLocked();
}

bool BlockGameInput()
{
    Guard g;
    return g_cfg.blockGameInput;
}

void SetBlockGameInput(bool on)
{
    Guard g;
    g_cfg.blockGameInput = on;
    SaveLocked();
}

std::string NameOfHash(uint32_t hash) { return catalogue::HashLabel(hash); }
std::string PathLabel(const std::string& path) { return catalogue::PathLabel(path); }

// ---- the Behaviour tab (2026-12-20) ----

int BehaviourRowCount() { return static_cast<int>(behaviour::Rows().size()); }

bool GetBehaviourRow(int index, BehaviourRow* out)
{
    const std::vector<behaviour::Row>& rows = behaviour::Rows();
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return false;
    const behaviour::Row& r = rows[static_cast<size_t>(index)];
    Guard g;
    const settings::Profile& prof = ActiveProfileLocked();
    BehaviourRow b;
    b.key = r.key;
    b.label = r.label;
    b.heading = r.heading;
    b.parent = r.parent ? r.parent : "";
    b.type = static_cast<int>(r.type);
    b.experimental = r.experimental;
    b.isDiv = r.op == behaviour::Op::Div;
    b.value = behaviour::ValueOf(prof, r);
    b.minValue = r.minValue;
    b.maxValue = r.maxValue;
    b.step = r.step;
    b.defaultValue = r.defaultValue;
    b.valueText = behaviour::ValueText(r, b.value);
    b.effectText = behaviour::EffectText(prof, r);
    b.description = r.description;
    b.details = r.details;
    for (const char* c : r.choices)
        b.choices.push_back(c);
    if (index < static_cast<int>(g_behStats.size()))
    {
        const BehStat& st = g_behStats[static_cast<size_t>(index)];
        b.known = st.known;
        b.records = st.records;
        b.values = st.values;
        b.active = st.active;
        b.skippedShared = st.skipped;
    }
    *out = b;
    return true;
}

namespace {

std::string UniqueProfileNameLocked(const std::string& base)
{
    std::string name = base;
    for (int n = 2; SavedProfileLocked(name) || behaviour::IsPresetName(name); ++n)
        name = base + " " + std::to_string(n);
    return name;
}

// The profile in effect as one the user may edit: a shipped one becomes its saved copy; "Game default" is copied to a
// new profile first (it stays the game's values, the baseline to compare with).
settings::Profile* EditableActiveLocked(std::string* note)
{
    for (settings::Profile& p : g_cfg.profiles)
        if (_stricmp(p.name.c_str(), g_cfg.activeProfile.c_str()) == 0)
            return &p;
    const settings::Profile& preset = ActiveProfileLocked();
    settings::Profile copy;
    copy.values = behaviour::FullSet(preset);
    if (_stricmp(preset.name.c_str(), behaviour::kGameDefault()) == 0)
    {
        copy.name = UniqueProfileNameLocked("My profile");
        if (note)
            *note = "\"Game default\" stays the game's values: your change went into a new profile, \"" + copy.name + "\"";
        BPAI_LOG("behaviour: \"Game default\" is never edited: new profile \"%s\" made and put in effect", copy.name.c_str());
    }
    else
    {
        copy.name = preset.name;
        BPAI_LOG("behaviour: shipped profile \"%s\" edited (Reset to preset brings its shipped values back)", copy.name.c_str());
    }
    g_cfg.profiles.push_back(copy);
    g_cfg.activeProfile = copy.name;
    return &g_cfg.profiles.back();
}

} // namespace

bool SetBehaviourValue(const std::string& key, double value, std::string* note)
{
    const behaviour::Row* r = behaviour::FindRow(key);
    if (!r || !std::isfinite(value))
        return false;
    Guard g;
    settings::Profile* p = EditableActiveLocked(note);
    const double v = behaviour::Clamp(*r, value);
    p->values[r->key] = v;
    BPAI_DETAIL("behaviour (profile \"%s\"): %s = %s%s", p->name.c_str(), r->label, behaviour::ValueText(*r, v).c_str(),
                g_cfg.enabled ? "" : " (applies when the master switch is on)");
    SaveLocked();
    Wake();
    return true;
}

std::vector<std::string> ProfileNames()
{
    Guard g;
    std::vector<std::string> names;
    for (const settings::Profile& p : behaviour::Presets())
        names.push_back(p.name);
    for (const settings::Profile& p : g_cfg.profiles)
        if (!behaviour::IsPresetName(p.name))
            names.push_back(p.name);
    return names;
}

std::string ActiveProfile()
{
    Guard g;
    return ActiveProfileLocked().name;
}

bool SetActiveProfile(const std::string& name)
{
    Guard g;
    if (!SavedProfileLocked(name) && !behaviour::IsPresetName(name))
        return false;
    const std::string from = ActiveProfileLocked().name, to = ProfileLocked(name).name;
    if (from == to)
        return true;
    g_cfg.activeProfile = to;
    BPAI_LOG("behaviour profile: \"%s\" -> \"%s\"%s", from.c_str(), to.c_str(),
             g_cfg.enabled ? " (the fields the new profile doesn't change go back to the game's values next pass)"
                           : " (applies when the master switch is on)");
    SaveLocked();
    Wake();
    return true;
}

std::string CycleProfile(int dir)
{
    const std::vector<std::string> names = ProfileNames();
    const std::string cur = ActiveProfile();
    int at = 0;
    for (size_t i = 0; i < names.size(); ++i)
        if (_stricmp(names[i].c_str(), cur.c_str()) == 0)
            at = static_cast<int>(i);
    const int n = static_cast<int>(names.size());
    const std::string next = names[static_cast<size_t>(((at + (dir >= 0 ? 1 : -1)) % n + n) % n)];
    SetActiveProfile(next);
    return next;
}

bool ProfileIsPreset(const std::string& name) { return behaviour::IsPresetName(name); }

bool ProfileEdited(const std::string& name)
{
    Guard g;
    return behaviour::IsPresetName(name) && SavedProfileLocked(name) != nullptr;
}

bool CopyProfile(const std::string& from, std::string* newName)
{
    Guard g;
    if (!SavedProfileLocked(from) && !behaviour::IsPresetName(from))
        return false;
    const settings::Profile& src = ProfileLocked(from);
    settings::Profile copy;
    copy.name = UniqueProfileNameLocked(src.name + " copy");
    copy.values = behaviour::FullSet(src);
    g_cfg.profiles.push_back(copy);
    g_cfg.activeProfile = copy.name;
    BPAI_LOG("behaviour profile: \"%s\" copied to \"%s\" (now in effect)", src.name.c_str(), copy.name.c_str());
    if (newName)
        *newName = copy.name;
    SaveLocked();
    Wake();
    return true;
}

bool RenameProfile(const std::string& from, const std::string& toIn, std::string* error)
{
    auto fail = [&](const char* why) {
        if (error)
            *error = why;
        return false;
    };
    std::string to;
    for (char c : toIn)
        if (static_cast<unsigned char>(c) >= 32 && c != ';' && c != '[' && c != ']' && c != '=')
            to.push_back(c);
    while (!to.empty() && to.back() == ' ')
        to.pop_back();
    while (!to.empty() && to.front() == ' ')
        to.erase(0, 1);
    if (to.empty())
        return fail("the name is empty");
    if (to.size() > 40)
        return fail("at most 40 characters");
    Guard g;
    if (behaviour::IsPresetName(from))
        return fail("a shipped profile keeps its name (copy it first)");
    settings::Profile* p = nullptr;
    for (settings::Profile& e : g_cfg.profiles)
        if (_stricmp(e.name.c_str(), from.c_str()) == 0)
            p = &e;
    if (!p)
        return fail("no such profile");
    if (behaviour::IsPresetName(to) || (SavedProfileLocked(to) && _stricmp(to.c_str(), from.c_str()) != 0))
        return fail("that name is taken");
    BPAI_LOG("behaviour profile renamed: \"%s\" -> \"%s\"", p->name.c_str(), to.c_str());
    if (_stricmp(g_cfg.activeProfile.c_str(), p->name.c_str()) == 0)
        g_cfg.activeProfile = to;
    p->name = to;
    SaveLocked();
    return true;
}

bool ResetProfile(const std::string& name, std::string* note)
{
    Guard g;
    for (size_t i = 0; i < g_cfg.profiles.size(); ++i)
        if (_stricmp(g_cfg.profiles[i].name.c_str(), name.c_str()) == 0)
        {
            const std::string n = g_cfg.profiles[i].name;
            g_cfg.profiles.erase(g_cfg.profiles.begin() + static_cast<long>(i));
            const bool preset = behaviour::IsPresetName(n);
            if (!preset && _stricmp(g_cfg.activeProfile.c_str(), n.c_str()) == 0)
                g_cfg.activeProfile = behaviour::kGameDefault();
            BPAI_LOG("behaviour profile \"%s\" %s", n.c_str(), preset ? "back to its shipped values" : "deleted");
            if (note)
                *note = preset ? "\"" + n + "\" is back to its shipped values" : "\"" + n + "\" deleted";
            SaveLocked();
            Wake();
            return true;
        }
    if (note)
        *note = behaviour::IsPresetName(name) ? "\"" + name + "\" has its shipped values already" : "no such profile";
    return false;
}

std::string ProfileHotkey()
{
    Guard g;
    return g_cfg.profileHotkey;
}

bool SetProfileHotkey(const std::string& text)
{
    unsigned vk, mods;
    std::string v;
    if (_stricmp(text.c_str(), "None") == 0 || text.empty())
        v = "None";
    else if (settings::ParseHotkey(text, &vk, &mods))
        v = settings::FormatHotkey(vk, mods);
    else
        return false;
    Guard g;
    g_cfg.profileHotkey = v;
    SaveLocked();
    return true;
}

} // namespace api

#ifdef BPAI_TESTS
// Offline engine tests (tests\engine_tests.cpp): the engine's passes on synthetic records, without its thread.
namespace enginetest {

void Reset()
{
    Guard g;
    g_recs.assign(static_cast<size_t>(catalogue::Count()), RecState{});
    g_written.clear();
    g_overrideState.clear();
    g_cfg = settings::Data{};
    g_state = static_cast<int>(api::State::Ready);
    g_markerArmed = false;
    g_markerFailures = 0;
    g_markerErrorAt = 0;
    g_cleanCloseAt = 0;
    g_safeNote.clear();
    g_aliasLogged.clear();
    g_behStats.clear();
    g_behLogged.clear();
    g_behStatsAt = 0;
    for (ScaleTargetSet& t : g_scaleTargets)
        t = ScaleTargetSet{};
    g_workerRunning = true; // (settings saves are only marked, never written)
}

void SetRecord(uint64_t id, uintptr_t obj, uintptr_t vtable, uintptr_t ti)
{
    Guard g;
    const int rec = catalogue::Find(id);
    if (rec < 0)
        return;
    RecState& r = g_recs[rec];
    r.obj = obj;
    r.vtable = vtable;
    r.ti = ti;
    r.found = obj != 0;
    r.idChecked = true;
}

void Pass()
{
    Guard g;
    mem::PageCache pc;
    UpdateScaleTargetsLocked(&pc);
    ApplyLocked();
    CheckMarkerLocked();
}

bool Tracked(uintptr_t addr, uint64_t* original, bool* gaveUp)
{
    Guard g;
    auto it = g_written.find(addr);
    if (it == g_written.end())
        return false;
    if (original)
        *original = it->second.original;
    if (gaveUp)
        *gaveUp = it->second.gaveUp;
    return true;
}

size_t TrackedCount()
{
    Guard g;
    return g_written.size();
}

bool MarkerArmed()
{
    Guard g;
    return g_markerArmed;
}

// The clean-close note made ms earlier (false: there is none pending).
bool AgeCleanClose(unsigned long long ms)
{
    Guard g;
    if (!g_cleanCloseAt)
        return false;
    g_cleanCloseAt = g_cleanCloseAt > ms ? g_cleanCloseAt - ms : 1;
    return true;
}

void LoadSettings(std::vector<std::string>* notes)
{
    Guard g;
    LoadSettingsLocked(notes);
}

settings::Data Config()
{
    Guard g;
    return g_cfg;
}

int ScaleTargets(const char* key, int* skipped)
{
    Guard g;
    for (int i = 0; i < kScaleCount; ++i)
        if (strcmp(kScales[i].key, key) == 0)
        {
            if (skipped)
                *skipped = g_scaleTargets[i].skippedShared;
            return static_cast<int>(g_scaleTargets[i].recs.size());
        }
    return -1;
}

} // namespace enginetest
#endif

} // namespace bpai
