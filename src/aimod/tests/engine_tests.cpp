// Offline tests of the GRB AI Tuner engine's passes (engine.cpp, built with BPAI_TESTS) on synthetic records -- no game:
//  - a restore never writes to an address its field no longer resolves to (an array buffer the game replaced);
//  - a value the game keeps resetting is given up, tracked as the game's, and a restore leaves the game's value;
//  - memory reached from two records keeps the game's original when the other record's value takes it over;
//  - the detection speed scales act on the fill-time curves' y values (points, tangent handles, y range), and a curve
//    the other side's configs use too is skipped (and put back);
//  - the safe start: bpai_session.lock for as long as a value of the mod's is in the game (gone on master off, Reset, the
//    values cleared or given up, and on a clean close of the game window -- back at once when the menu takes a new game
//    window, when the game still runs with values 10 s after that, or at a new write); a file that can't be written is
//    not taken for written and is tried again every pass, one removed from outside is written again; a leftover one
//    turns the master switch off at the next start, the values kept; [Scales] lines matched in any case and kept inside
//    the slider ranges;
//  - a refused write (the page no longer writable) where the mod's earlier value is still in the game keeps that entry
//    and its original (marker, master off and Reset still account for it); a refused fresh write tracks nothing.
// Build + run: src\aimod\tests\build_tests.ps1

#include "../behaviour.h"
#include "../bpai_api.h"
#include "../catalogue.h"
#include "../db.h"
#include "../log.h"
#include "../mem.h"
#include "../reflect.h"
#include "../settings.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace bpai {
namespace ui {
void Start() {}
void Stop() {}
} // namespace ui
namespace enginetest {
void Reset();
void SetRecord(uint64_t id, uintptr_t obj, uintptr_t vtable, uintptr_t ti);
void Pass();
bool Tracked(uintptr_t addr, uint64_t* original, bool* gaveUp);
size_t TrackedCount();
bool MarkerArmed();
bool AgeCleanClose(unsigned long long ms);
void LoadSettings(std::vector<std::string>* notes);
settings::Data Config();
int ScaleTargets(const char* key, int* skipped);
} // namespace enginetest
} // namespace bpai

using namespace bpai;

namespace {

int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (cond)                                                                                                      \
            ++g_pass;                                                                                                  \
        else                                                                                                           \
        {                                                                                                              \
            ++g_fail;                                                                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
        }                                                                                                              \
    } while (0)

// Catalogue ids (the real catalogue: its sections and user counts decide what the scales touch).
constexpr uint64_t kTeamVisual = 0x000001BC67BF6D8Aull;  // DBSoldierVisualDetectionConfig_Teammate (Teammates, 7 / 0)
constexpr uint64_t kFighterVisual = 0x000001BC67BF6BBBull; // DBSoldierVisualDetectionConfig_Fighter (Enemies, 0 / 143)
constexpr uint64_t kTeamCurve = 0x00000140E706A6B3ull;   // Teammate_DetectionSpeed (XCurve)
constexpr uint64_t kEnemyCurve = 0x0000017E9F8EDBBDull;  // MinimumTimeToFill_Idle_GXPU (XCurve)

// Synthetic TypeInfos (in this exe's writable data, as GRB.exe's are) and their property tables (in its image).
struct FakeTypeInfo
{
    uint8_t bytes[0xD0];
};
FakeTypeInfo g_configTi{}, g_curveTi{}, g_pointTi{};
unsigned char g_configProps[0x38 * 3], g_curveProps[0x38 * 3], g_pointProps[0x38 * 3];
const void* const g_fakeVtable[2] = {nullptr, nullptr};

void MakeProp(unsigned char* e, uint32_t hash, uint8_t kind, uint8_t ek, uint32_t off, uint32_t typeHash)
{
    const uint64_t q0 = typeHash | (static_cast<uint64_t>(kind) << 48) | (static_cast<uint64_t>(ek) << 55);
    const uint64_t q1 = (static_cast<uint64_t>(off) << 18) | kind;
    const uint32_t flags = 0x02000001;
    memcpy(e, &q0, 8);
    memcpy(e + 8, &q1, 8);
    memcpy(e + 0x30, &flags, 4);
    memcpy(e + 0x34, &hash, 4);
}

void SetType(FakeTypeInfo& t, const void* props, uint16_t count, uint32_t cls, uint64_t size)
{
    const uint64_t p = reinterpret_cast<uint64_t>(props), par = 0;
    memcpy(t.bytes + 0x00, &p, 8);
    memcpy(t.bytes + 0x2C, &cls, 4);
    memcpy(t.bytes + 0x30, &size, 8);
    memcpy(t.bytes + 0x48, &par, 8);
    memcpy(t.bytes + 0xC0, &count, 2);
}

uint8_t* Block(size_t bytes)
{
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes + 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
}

float F(const void* p, size_t off)
{
    float v;
    memcpy(&v, static_cast<const uint8_t*>(p) + off, 4);
    return v;
}
void SetF(void* p, size_t off, float v) { memcpy(static_cast<uint8_t*>(p) + off, &v, 4); }

// A visual detection config: SuspiciousThreshold (dynamic float array) +0x20, MinTimeToFill (curve handles) +0x30,
// a float (TeleportDistance's hash, any float will do) +0x40.
uint8_t* MakeConfig(float* thresholds, uint16_t count, uint64_t* handles, uint16_t handleCount)
{
    uint8_t* o = Block(0x60);
    const uint64_t vt = reinterpret_cast<uint64_t>(g_fakeVtable);
    memcpy(o, &vt, 8);
    const uint64_t t = reinterpret_cast<uint64_t>(thresholds), h = reinterpret_cast<uint64_t>(handles);
    memcpy(o + 0x20, &t, 8);
    memcpy(o + 0x2A, &count, 2);
    memcpy(o + 0x30, &h, 8);
    memcpy(o + 0x3A, &handleCount, 2);
    SetF(o, 0x40, 15.0f);
    return o;
}

void SetThresholds(uint8_t* config, float* thresholds)
{
    const uint64_t t = reinterpret_cast<uint64_t>(thresholds);
    memcpy(config + 0x20, &t, 8);
}

// A handle record {object, counts (bit 63: loaded), id}.
uint64_t* MakeHandle(void* obj, uint64_t id)
{
    uint64_t* h = reinterpret_cast<uint64_t*>(Block(0x18));
    h[0] = reinterpret_cast<uint64_t>(obj);
    h[1] = 0x8000000100000000ull;
    h[2] = id;
    return h;
}

// An XCurve with two points: (0, y0) and (25, y1), their tangent handles, minY 0 / maxY 1.
uint8_t* MakeCurve(float y0, float y1)
{
    uint8_t* points = Block(0x40);
    const float p[2][6] = {{0, y0, -50, 0, 13, y0 + 0.1f}, {25, y1, 21, y1 - 0.2f, 30, y1 + 0.2f}};
    for (int i = 0; i < 2; ++i)
        for (int k = 0; k < 6; ++k)
            SetF(points, 0x20 * i + 4 + 4 * k, p[i][k]);
    uint8_t* c = Block(0x30);
    const uint64_t vt = reinterpret_cast<uint64_t>(g_fakeVtable);
    memcpy(c, &vt, 8);
    const uint64_t pts = reinterpret_cast<uint64_t>(points);
    const uint16_t n = 2;
    memcpy(c + 0x10, &pts, 8);
    memcpy(c + 0x1A, &n, 2);
    SetF(c, 0x24, 0.0f);
    SetF(c, 0x28, 1.0f);
    return c;
}
uint8_t* PointsOf(uint8_t* curve)
{
    uint64_t p;
    memcpy(&p, curve + 0x10, 8);
    return reinterpret_cast<uint8_t*>(p);
}

void SetupTypes()
{
    MakeProp(g_configProps + 0x38 * 0, 0xE817ECA5, 0x1D, 0x0A, 0x20, 0);
    MakeProp(g_configProps + 0x38 * 1, 0x689BCFFE, 0x1D, 0x1C, 0x30, 0x0165AE97);
    MakeProp(g_configProps + 0x38 * 2, 0x0CCD405F, 0x0A, 0, 0x40, 0);
    SetType(g_configTi, g_configProps, 3, 0xC35EBF27, 0x60);
    MakeProp(g_curveProps + 0x38 * 0, 0x17E626E4, 0x1D, 0x16, 0x10, 0xEFF1719C);
    MakeProp(g_curveProps + 0x38 * 1, 0x46C7AF14, 0x0A, 0, 0x24, 0);
    MakeProp(g_curveProps + 0x38 * 2, 0x544C4B7B, 0x0A, 0, 0x28, 0);
    SetType(g_curveTi, g_curveProps, 3, 0x0165AE97, 0x30);
    MakeProp(g_pointProps + 0x38 * 0, 0x80D9E6AC, 0x0B, 0, 0x04, 0);
    MakeProp(g_pointProps + 0x38 * 1, 0xE770E959, 0x0B, 0, 0x0C, 0);
    MakeProp(g_pointProps + 0x38 * 2, 0x4B41D04B, 0x0B, 0, 0x14, 0);
    SetType(g_pointTi, g_pointProps, 3, 0xEFF1719C, 0x20);
    db::SetTypeForTest(0xEFF1719C, reinterpret_cast<uintptr_t>(&g_pointTi));
}

void Place(uint64_t id, uint8_t* obj, const FakeTypeInfo& ti)
{
    db::SetObjectForTest(id, reinterpret_cast<uintptr_t>(obj));
    enginetest::SetRecord(id, reinterpret_cast<uintptr_t>(obj), reinterpret_cast<uintptr_t>(g_fakeVtable), reinterpret_cast<uintptr_t>(&ti));
}

// A restore re-resolves the field: an array buffer the game replaced is never written through the old address.
void TestRestoreMovedArray()
{
    enginetest::Reset();
    float* a = reinterpret_cast<float*>(Block(64));
    for (int i = 0; i < 7; ++i)
        a[i] = 50.0f;
    uint8_t* cfg = MakeConfig(a, 7, nullptr, 0);
    Place(kTeamVisual, cfg, g_configTi);
    std::string err;
    CHECK(api::SetOverride(kTeamVisual, "E817ECA5[1]", 77.0, &err));
    api::SetEnabled(true);
    enginetest::Pass();
    CHECK(a[1] == 77.0f);
    uint64_t orig = 0;
    CHECK(enginetest::Tracked(reinterpret_cast<uintptr_t>(&a[1]), &orig, nullptr) && reflect::RawToDouble(0x0A, orig) == 50.0);
    // The game replaces the array (new buffer, its own values); the old block still holds the mod's 77.
    float* b = reinterpret_cast<float*>(Block(64));
    for (int i = 0; i < 7; ++i)
        b[i] = 50.0f;
    SetThresholds(cfg, b);
    enginetest::Pass(); // the new element gets the value; the old address is dropped without a write
    CHECK(b[1] == 77.0f);
    CHECK(a[1] == 77.0f); // (the old code wrote the original 50 into the old block here)
    CHECK(!enginetest::Tracked(reinterpret_cast<uintptr_t>(&a[1]), nullptr, nullptr));
    // The game replaces it again; the master switch goes off within the same second: the restore resolves first.
    float* c = reinterpret_cast<float*>(Block(64));
    for (int i = 0; i < 7; ++i)
        c[i] = 60.0f;
    SetThresholds(cfg, c);
    api::SetEnabled(false);
    CHECK(b[1] == 77.0f); // (not written: the field lives in c now)
    CHECK(c[1] == 60.0f);
    CHECK(enginetest::TrackedCount() == 0);
    api::ClearAllOverrides();
}

// The game keeps resetting a value: given up, the game's value tracked as the original, a restore leaves it.
void TestGiveUp()
{
    enginetest::Reset();
    float* a = reinterpret_cast<float*>(Block(64));
    uint8_t* cfg = MakeConfig(a, 1, nullptr, 0);
    Place(kTeamVisual, cfg, g_configTi);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(cfg) + 0x40;
    std::string err;
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 20.0, &err));
    api::SetEnabled(true);
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 20.0f);
    for (int i = 0; i < 3; ++i)
    {
        SetF(cfg, 0x40, 30.0f); // the game writes it again
        enginetest::Pass();
    }
    bool gaveUp = false;
    uint64_t orig = 0;
    CHECK(enginetest::Tracked(addr, &orig, &gaveUp) && gaveUp);
    CHECK(F(cfg, 0x40) == 30.0f); // left at the game's value
    std::vector<api::OverrideInfo> ov = api::GetOverrides();
    CHECK(ov.size() == 1 && !ov[0].applied && ov[0].state.find("keeps resetting") != std::string::npos);
    CHECK(api::StatusText().find("0 value(s) changed, 1 left to the game") != std::string::npos);
    std::vector<api::FieldInfo> fields;
    CHECK(api::GetFields(kTeamVisual, &fields, &err));
    bool shownChanged = true;
    for (const api::FieldInfo& fi : fields)
        if (fi.path == "0CCD405F")
            shownChanged = fi.changed;
    CHECK(!shownChanged);
    // A later game value becomes the original; the master switch off writes nothing over it.
    SetF(cfg, 0x40, 40.0f);
    enginetest::Pass();
    CHECK(enginetest::Tracked(addr, &orig, &gaveUp) && gaveUp && reflect::RawToDouble(0x0A, orig) == 40.0);
    api::SetEnabled(false);
    CHECK(F(cfg, 0x40) == 40.0f); // (the old code wrote the stale 30 back here)
    // A different value from the user: tried again.
    api::SetEnabled(true);
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 25.0, &err));
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 25.0f);
    CHECK(enginetest::Tracked(addr, &orig, &gaveUp) && !gaveUp && reflect::RawToDouble(0x0A, orig) == 40.0);
    api::SetEnabled(false);
    CHECK(F(cfg, 0x40) == 40.0f);
    api::ClearAllOverrides();
}

// Memory the game shares between a teammate and an enemy record: when the teammate's value takes the address over from
// the enemy's, the game's original is carried over (not the enemy value the mod wrote).
void TestSharedBuffer()
{
    enginetest::Reset();
    float* s = reinterpret_cast<float*>(Block(64));
    s[0] = 50.0f;
    uint8_t* team = MakeConfig(s, 1, nullptr, 0);
    uint8_t* enemy = MakeConfig(s, 1, nullptr, 0);
    Place(kTeamVisual, team, g_configTi);
    Place(kFighterVisual, enemy, g_configTi);
    std::string err;
    CHECK(api::SetOverride(kTeamVisual, "E817ECA5[0]", 5.0, &err));
    CHECK(api::SetOverride(kFighterVisual, "E817ECA5[0]", 9.0, &err)); // (the later one wins the address)
    api::SetEnabled(true);
    enginetest::Pass();
    CHECK(s[0] == 9.0f);
    CHECK(api::ClearOverride(kFighterVisual, "E817ECA5[0]")); // the teammate value takes the address
    CHECK(s[0] == 5.0f);
    uint64_t orig = 0;
    CHECK(enginetest::Tracked(reinterpret_cast<uintptr_t>(&s[0]), &orig, nullptr) && reflect::RawToDouble(0x0A, orig) == 50.0);
    api::SetEnabled(false);
    CHECK(s[0] == 50.0f); // (the old code put the enemy's 9 back as the "original")
    api::ClearAllOverrides();
}

// The detection speed scales: the fill-time curves' y values.
void TestCurveScales()
{
    enginetest::Reset();
    uint8_t* teamCurve = MakeCurve(0.1f, 0.1f);
    uint8_t* enemyCurve = MakeCurve(0.45f, 1.5f);
    Place(kTeamCurve, teamCurve, g_curveTi);
    Place(kEnemyCurve, enemyCurve, g_curveTi);
    uint64_t* teamHandles = reinterpret_cast<uint64_t*>(Block(64));
    uint64_t* enemyHandles = reinterpret_cast<uint64_t*>(Block(64));
    for (int i = 0; i < 7; ++i)
        teamHandles[i] = reinterpret_cast<uint64_t>(MakeHandle(teamCurve, kTeamCurve));
    for (int i = 0; i < 7; ++i)
        enemyHandles[i] = reinterpret_cast<uint64_t>(MakeHandle(enemyCurve, kEnemyCurve));
    float th[7] = {50, 50, 50, 50, 50, 50, 50};
    uint8_t* team = MakeConfig(th, 7, teamHandles, 7);
    uint8_t* enemy = MakeConfig(th, 7, enemyHandles, 7);
    Place(kTeamVisual, team, g_configTi);
    Place(kFighterVisual, enemy, g_configTi);
    CHECK(api::SetScale("TeammateDetectionSpeed", 2.0));
    CHECK(api::SetScale("EnemyDetectionSpeed", 0.5));
    api::SetEnabled(true);
    enginetest::Pass();
    int skipped = -1;
    CHECK(enginetest::ScaleTargets("TeammateDetectionSpeed", &skipped) == 1 && skipped == 0);
    CHECK(enginetest::ScaleTargets("EnemyDetectionSpeed", &skipped) == 1 && skipped == 0);
    uint8_t* tp = PointsOf(teamCurve);
    uint8_t* ep = PointsOf(enemyCurve);
    // Teammates: twice as fast = half the seconds, on every y (points, tangent handles, the y range); x untouched.
    CHECK(std::fabs(F(tp, 0x08) - 0.05f) < 1e-6f && std::fabs(F(tp, 0x28) - 0.05f) < 1e-6f);
    CHECK(F(tp, 0x04) == 0.0f && F(tp, 0x24) == 25.0f && F(tp, 0x0C) == -50.0f);
    CHECK(std::fabs(F(tp, 0x18) - 0.1f) < 1e-6f); // nextTangent y of point 0: 0.2 / 2
    CHECK(F(teamCurve, 0x24) == 0.0f && F(teamCurve, 0x28) == 0.5f);
    // Enemies at 0.5: twice the seconds.
    CHECK(std::fabs(F(ep, 0x08) - 0.9f) < 1e-6f && std::fabs(F(ep, 0x28) - 3.0f) < 1e-6f);
    CHECK(F(enemyCurve, 0x28) == 2.0f);
    // The thresholds are no longer what the sliders touch.
    CHECK(th[0] == 50.0f);
    // The enemy config starts using the teammates' curve too: shared, so the teammate slider lets go of it and its
    // values go back.
    enemyHandles[3] = reinterpret_cast<uint64_t>(MakeHandle(teamCurve, kTeamCurve));
    enginetest::Pass();
    CHECK(enginetest::ScaleTargets("TeammateDetectionSpeed", &skipped) == 0 && skipped == 1);
    CHECK(std::fabs(F(tp, 0x08) - 0.1f) < 1e-6f && F(teamCurve, 0x28) == 1.0f);
    CHECK(std::fabs(F(ep, 0x08) - 0.9f) < 1e-6f); // (the enemy curve stays scaled)
    // A new curve buffer: the scale follows the points; the master switch off restores only through the curve's path.
    api::SetEnabled(false);
    CHECK(std::fabs(F(ep, 0x08) - 0.45f) < 1e-6f && std::fabs(F(ep, 0x28) - 1.5f) < 1e-6f && F(enemyCurve, 0x28) == 1.0f);
    CHECK(enginetest::TrackedCount() == 0);
    api::ResetAll();
}

// The Behaviour tab (2026-12-20): umbrella x row on the fill-time curves, an override wins over a row, a row wins over
// the old group slider, a profile switch puts back what the new profile doesn't change, "Game default" is never edited.
void TestBehaviour()
{
    enginetest::Reset();
    uint8_t* teamCurve = MakeCurve(0.1f, 0.1f);
    uint8_t* enemyCurve = MakeCurve(0.45f, 1.5f);
    Place(kTeamCurve, teamCurve, g_curveTi);
    Place(kEnemyCurve, enemyCurve, g_curveTi);
    uint64_t* teamHandles = reinterpret_cast<uint64_t*>(Block(64));
    uint64_t* enemyHandles = reinterpret_cast<uint64_t*>(Block(64));
    for (int i = 0; i < 7; ++i)
        teamHandles[i] = reinterpret_cast<uint64_t>(MakeHandle(teamCurve, kTeamCurve));
    for (int i = 0; i < 7; ++i)
        enemyHandles[i] = reinterpret_cast<uint64_t>(MakeHandle(enemyCurve, kEnemyCurve));
    float th[7] = {50, 50, 50, 50, 50, 50, 50};
    Place(kTeamVisual, MakeConfig(th, 7, teamHandles, 7), g_configTi);
    Place(kFighterVisual, MakeConfig(th, 7, enemyHandles, 7), g_configTi);
    uint8_t* tp = PointsOf(teamCurve);
    uint8_t* ep = PointsOf(enemyCurve);
    CHECK(api::ActiveProfile() == "Game default");
    std::string note;
    CHECK(api::SetBehaviourValue("EnemyPerception", 2.0, &note));
    CHECK(api::ActiveProfile() == "My profile" && note.find("My profile") != std::string::npos);
    CHECK(api::SetBehaviourValue("EnemyDetectionSpeed", 1.5, &note));
    CHECK(api::SetBehaviourValue("TeammateSpottingSpeed", 2.0, &note));
    CHECK(api::SetScale("EnemyDetectionSpeed", 0.5)); // (the old slider on the same curves: the row wins)
    api::SetEnabled(true);
    enginetest::Pass();
    // enemies: 2 (umbrella) x 1.5 = 3 times as fast = a third of the seconds, every y; x untouched
    CHECK(std::fabs(F(ep, 0x08) - 0.15f) < 1e-6f && std::fabs(F(ep, 0x28) - 0.5f) < 1e-6f && F(ep, 0x24) == 25.0f);
    CHECK(std::fabs(F(enemyCurve, 0x28) - 1.0f / 3.0f) < 1e-6f);
    CHECK(std::fabs(F(tp, 0x08) - 0.05f) < 1e-6f);
    api::BehaviourRow row;
    CHECK(api::GetBehaviourRow(behaviour::RowIndex("EnemyDetectionSpeed"), &row) && row.known && row.records == 1 && row.active > 0);
    CHECK(row.effectText.find("x3.00 (with the umbrella's x2.00)") == 0);
    // a single value on one leaf wins over the row
    std::string err;
    CHECK(api::SetOverride(kEnemyCurve, "17E626E4[0].80D9E6AC[1]", 0.7, &err));
    enginetest::Pass();
    CHECK(F(ep, 0x08) == 0.7f && std::fabs(F(ep, 0x28) - 0.5f) < 1e-6f);
    CHECK(api::ClearOverride(kEnemyCurve, "17E626E4[0].80D9E6AC[1]"));
    enginetest::Pass();
    CHECK(std::fabs(F(ep, 0x08) - 0.15f) < 1e-6f);
    // switching to "Game default" (the old slider back at 1 too): every curve goes back to the game's values
    api::SetScale("EnemyDetectionSpeed", 1.0);
    CHECK(api::SetActiveProfile("Game default"));
    enginetest::Pass();
    CHECK(std::fabs(F(ep, 0x08) - 0.45f) < 1e-6f && std::fabs(F(ep, 0x28) - 1.5f) < 1e-6f && F(enemyCurve, 0x28) == 1.0f);
    CHECK(std::fabs(F(tp, 0x08) - 0.1f) < 1e-6f);
    CHECK(enginetest::TrackedCount() == 0);
    // and back: applied again; the master switch off puts everything back
    CHECK(api::CycleProfile(-1) == "My profile");
    enginetest::Pass();
    CHECK(std::fabs(F(ep, 0x08) - 0.15f) < 1e-6f);
    api::SetEnabled(false);
    CHECK(std::fabs(F(ep, 0x08) - 0.45f) < 1e-6f && std::fabs(F(tp, 0x08) - 0.1f) < 1e-6f);
    // copy / rename / delete; a shipped profile edited and reset
    std::string copy;
    CHECK(api::CopyProfile("My profile", &copy) && copy == "My profile copy" && api::ActiveProfile() == copy);
    CHECK(api::RenameProfile(copy, "Assault pair", &err) && api::ActiveProfile() == "Assault pair");
    CHECK(!api::RenameProfile("Close support", "X", &err));
    CHECK(api::ResetProfile("Assault pair", &note) && api::ActiveProfile() == "Game default");
    CHECK(api::SetActiveProfile("Close support"));
    CHECK(api::SetBehaviourValue("ClearedHotReturn", 60.0, &note) && api::ActiveProfile() == "Close support" &&
          api::ProfileEdited("Close support"));
    CHECK(api::GetBehaviourRow(behaviour::RowIndex("ClearedHotReturn"), &row) && row.value == 60.0 && row.valueText == "60 m");
    CHECK(api::ResetProfile("Close support", &note) && !api::ProfileEdited("Close support"));
    CHECK(api::GetBehaviourRow(behaviour::RowIndex("ClearedHotReturn"), &row) && row.value == 40.0);
    // paths into vector elements of arrays
    std::vector<std::pair<uint32_t, int>> segs;
    CHECK(reflect::ParsePath("3B9AE62E[2][1]", &segs) && segs.size() == 2 && segs[1].first == 0 && segs[1].second == 1);
    CHECK(!reflect::ParsePath("3B9AE62E[2][1][0]", &segs));
    api::ResetAll();
    CHECK(api::ActiveProfile() == "Game default");
}

bool FileThere(const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::string FileText(const std::string& p)
{
    std::string s;
    FILE* f = nullptr;
    if (fopen_s(&f, p.c_str(), "r") != 0 || !f)
        return s;
    char b[512];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), f)) > 0)
        s.append(b, n);
    fclose(f);
    return s;
}

// The safe start: the marker for as long as a value of the mod's is in the game (no time limit); gone on master off,
// Reset, the values cleared or given up, and on a clean close of the game window -- written again when the game still
// runs with values in it 10 s after that (a re-created window), or at once on a new write; a leftover one turns the
// switch off at the next start, the values kept.
void TestSafeStart()
{
    const std::string marker = GameFolder() + "bpai_session.lock";
    DeleteFileA(marker.c_str());
    enginetest::Reset();
    float* a = reinterpret_cast<float*>(Block(64));
    uint8_t* cfg = MakeConfig(a, 1, nullptr, 0);
    Place(kTeamVisual, cfg, g_configTi);
    std::string err;
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 20.0, &err));
    enginetest::Pass();
    CHECK(!enginetest::MarkerArmed() && !FileThere(marker)); // (master switch off: nothing written, no marker)
    api::SetEnabled(true);
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 20.0f && enginetest::MarkerArmed() && FileThere(marker));
    CHECK(FileText(marker).find("for as long as") != std::string::npos);
    // No time limit: still there pass after pass while the value is in the game.
    for (int i = 0; i < 3; ++i)
        enginetest::Pass();
    CHECK(enginetest::MarkerArmed() && FileThere(marker) && !enginetest::AgeCleanClose(0));
    // The game window closes normally: gone, the value still in the game (a game that then ends leaves nothing).
    api::NoteCleanExit();
    CHECK(!enginetest::MarkerArmed() && !FileThere(marker) && F(cfg, 0x40) == 20.0f);
    enginetest::Pass(); // (within the 10 s: not back)
    CHECK(!FileThere(marker));
    CHECK(enginetest::AgeCleanClose(9000));
    enginetest::Pass();
    CHECK(!FileThere(marker));
    // ...but the game still runs with the value 10 s after the note (a re-created window): written again, checked once.
    CHECK(enginetest::AgeCleanClose(1500));
    enginetest::Pass();
    CHECK(enginetest::MarkerArmed() && FileThere(marker) && !enginetest::AgeCleanClose(0));
    // A clean close, then a write while the game still runs (a new value): armed again at once.
    api::NoteCleanExit();
    CHECK(!FileThere(marker));
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 21.0, &err));
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 21.0f && enginetest::MarkerArmed() && FileThere(marker) && !enginetest::AgeCleanClose(0));
    // A clean close, then the menu takes a new game window (the game re-created it) with the value in: written again at
    // once (not 10 s later), the pending note gone.
    api::NoteCleanExit();
    CHECK(!FileThere(marker) && !enginetest::MarkerArmed());
    api::NoteGameWindow();
    CHECK(enginetest::MarkerArmed() && FileThere(marker) && !enginetest::AgeCleanClose(0));
    // A window taken with no clean-close note pending (the first one): nothing changes.
    api::NoteGameWindow();
    CHECK(enginetest::MarkerArmed() && FileThere(marker));
    // The file removed from outside while the value is in the game: written again by the next pass.
    DeleteFileA(marker.c_str());
    enginetest::Pass();
    CHECK(enginetest::MarkerArmed() && FileThere(marker) && F(cfg, 0x40) == 21.0f);
    // The file can't be written when the value goes in (its name taken by a folder): not taken for written (the old code
    // did, and never tried again), tried again every pass, written once it can be -- with no new write.
    api::SetEnabled(false);
    CHECK(!FileThere(marker) && F(cfg, 0x40) == 15.0f);
    CHECK(CreateDirectoryA(marker.c_str(), nullptr));
    api::SetEnabled(true);
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 21.0f && !enginetest::MarkerArmed());
    enginetest::Pass();
    CHECK(!enginetest::MarkerArmed());
    // (a clean close and a new window meanwhile: tried at once, still not writable)
    api::NoteCleanExit();
    api::NoteGameWindow();
    CHECK(!enginetest::MarkerArmed() && !enginetest::AgeCleanClose(0));
    CHECK(RemoveDirectoryA(marker.c_str()));
    enginetest::Pass();
    CHECK(enginetest::MarkerArmed() && FileThere(marker) && F(cfg, 0x40) == 21.0f);
    CHECK(FileText(marker).find("for as long as") != std::string::npos);
    // The master switch off: the value back, the marker gone.
    api::SetEnabled(false);
    CHECK(!FileThere(marker) && !enginetest::MarkerArmed() && F(cfg, 0x40) == 15.0f);
    // A clean close, then a new window, with nothing of the mod's in the game: no marker.
    api::NoteCleanExit();
    api::NoteGameWindow();
    CHECK(!FileThere(marker) && !enginetest::MarkerArmed() && !enginetest::AgeCleanClose(0));
    // A clean close with nothing of the mod's in the game: nothing comes back 10 s later.
    api::NoteCleanExit();
    CHECK(enginetest::AgeCleanClose(10500));
    enginetest::Pass();
    CHECK(!FileThere(marker) && !enginetest::MarkerArmed());
    // Reset all: the value back, the marker gone (the master switch stays on).
    api::SetEnabled(true);
    enginetest::Pass();
    CHECK(FileThere(marker) && F(cfg, 0x40) == 21.0f);
    api::ResetAll();
    CHECK(!FileThere(marker) && F(cfg, 0x40) == 15.0f && enginetest::Config().enabled);
    // A value the game keeps resetting (given up: the game's own value is there): gone.
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 22.0, &err));
    enginetest::Pass();
    CHECK(FileThere(marker) && F(cfg, 0x40) == 22.0f);
    for (int i = 0; i < 3; ++i)
    {
        SetF(cfg, 0x40, 15.0f);
        enginetest::Pass();
    }
    bool gaveUp = false;
    CHECK(enginetest::Tracked(reinterpret_cast<uintptr_t>(cfg + 0x40), nullptr, &gaveUp) && gaveUp);
    CHECK(!FileThere(marker) && F(cfg, 0x40) == 15.0f);
    // A new value armed again; the value cleared (nothing of the mod's left in the game): gone.
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 23.0, &err));
    enginetest::Pass();
    CHECK(FileThere(marker) && F(cfg, 0x40) == 23.0f);
    CHECK(api::ClearOverride(kTeamVisual, "0CCD405F"));
    CHECK(!FileThere(marker) && F(cfg, 0x40) == 15.0f);
    // A value equal to the game's is no value of the mod's in the game: no marker.
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 15.0, &err));
    enginetest::Pass();
    CHECK(!FileThere(marker) && !enginetest::MarkerArmed() && enginetest::TrackedCount() == 1);
    api::SetEnabled(false);
    api::ClearAllOverrides();

    // Next start with a marker left behind (the game crashed): the switch is off, the values are kept.
    settings::Data d;
    d.enabled = true;
    d.scales["enemyaimtime"] = 10.0;          // any case; above the slider's 4
    d.scales["TeammateDetectionSpeed"] = 0.01; // below its 0.25
    d.scales["Bogus"] = 2.0;                   // not a scale
    d.scales["EnemyCloseDetectionRange"] = 1.0;
    d.overrides.push_back({kTeamVisual, "0CCD405F", 33.0});
    CHECK(settings::Save(d, nullptr));
    FILE* f = nullptr;
    CHECK(fopen_s(&f, marker.c_str(), "w") == 0 && f);
    if (f)
        fclose(f);
    enginetest::Reset();
    std::vector<std::string> notes;
    enginetest::LoadSettings(&notes);
    const settings::Data e = enginetest::Config();
    CHECK(!e.enabled && !api::SafeStartNote().empty() && !FileThere(marker));
    CHECK(e.overrides.size() == 1 && e.overrides[0].value == 33.0);
    CHECK(e.scales.size() == 2 && e.scales.count("EnemyAimTime") && e.scales.at("EnemyAimTime") == 4.0);
    CHECK(e.scales.count("TeammateDetectionSpeed") && e.scales.at("TeammateDetectionSpeed") == 0.25);
    CHECK(!e.scales.count("Bogus") && !e.scales.count("enemyaimtime") && !e.scales.count("EnemyCloseDetectionRange"));
    bool saidSafe = false, saidClamp = false, saidUnknown = false;
    for (const std::string& n : notes)
    {
        saidSafe = saidSafe || n.find("safe start") != std::string::npos;
        saidClamp = saidClamp || n.find("outside") != std::string::npos;
        saidUnknown = saidUnknown || n.find("Bogus") != std::string::npos;
    }
    CHECK(saidSafe && saidClamp && saidUnknown);
    api::SetEnabled(true); // the user turns it back on: the note goes
    CHECK(api::SafeStartNote().empty());
    api::SetEnabled(false);
    // No marker: the switch stays as saved.
    enginetest::Reset();
    notes.clear();
    enginetest::LoadSettings(&notes);
    CHECK(enginetest::Config().enabled && api::SafeStartNote().empty());
    DeleteFileA(settings::Path().c_str());
    DeleteFileA(marker.c_str());
}

// A write the memory refuses (its page no longer writable) where a value of the mod's is already in the game: the entry
// stays with the game's original (the marker stays; master off still puts the original back) and the new value is tried
// again; a refused write where nothing of the mod's is (a fresh entry) leaves nothing tracked and no marker.
void TestRefusedWrite()
{
    const std::string marker = GameFolder() + "bpai_session.lock";
    DeleteFileA(marker.c_str());
    enginetest::Reset();
    float* a = reinterpret_cast<float*>(Block(64));
    a[0] = 50.0f;
    uint8_t* cfg = MakeConfig(a, 1, nullptr, 0);
    Place(kTeamVisual, cfg, g_configTi);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(cfg) + 0x40;
    std::string err;
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 20.0, &err));
    api::SetEnabled(true);
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 20.0f && enginetest::MarkerArmed() && FileThere(marker));
    // Another value from the user; the page has turned read-only: refused, the 20 stays and is still the mod's.
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 25.0, &err));
    DWORD old = 0;
    CHECK(VirtualProtect(cfg, 0x60, PAGE_READONLY, &old));
    enginetest::Pass();
    uint64_t orig = 0;
    CHECK(F(cfg, 0x40) == 20.0f);
    CHECK(enginetest::Tracked(addr, &orig, nullptr) && reflect::RawToDouble(0x0A, orig) == 15.0); // (the old code dropped it)
    CHECK(enginetest::MarkerArmed() && FileThere(marker));
    std::vector<api::OverrideInfo> ov = api::GetOverrides();
    CHECK(ov.size() == 1 && !ov[0].applied && ov[0].state.find("refused") != std::string::npos &&
          ov[0].state.find("still in the game") != std::string::npos);
    enginetest::Pass(); // (tried again, refused again: still kept)
    CHECK(enginetest::Tracked(addr, &orig, nullptr) && reflect::RawToDouble(0x0A, orig) == 15.0 && FileThere(marker));
    // Writable again: the new value goes in, the original still the game's.
    CHECK(VirtualProtect(cfg, 0x60, PAGE_READWRITE, &old));
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 25.0f && enginetest::Tracked(addr, &orig, nullptr) && reflect::RawToDouble(0x0A, orig) == 15.0);
    ov = api::GetOverrides();
    CHECK(ov.size() == 1 && ov[0].applied);
    // Refused again, then the master switch off once it is writable: the game's 15 back, the marker gone.
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 30.0, &err));
    CHECK(VirtualProtect(cfg, 0x60, PAGE_READONLY, &old));
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 25.0f && enginetest::TrackedCount() == 1 && FileThere(marker));
    CHECK(VirtualProtect(cfg, 0x60, PAGE_READWRITE, &old));
    api::SetEnabled(false);
    CHECK(F(cfg, 0x40) == 15.0f && !FileThere(marker) && !enginetest::MarkerArmed() && enginetest::TrackedCount() == 0);
    // Same with Reset all.
    api::SetEnabled(true);
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 30.0f);
    CHECK(api::SetOverride(kTeamVisual, "0CCD405F", 31.0, &err));
    CHECK(VirtualProtect(cfg, 0x60, PAGE_READONLY, &old));
    enginetest::Pass();
    CHECK(F(cfg, 0x40) == 30.0f && enginetest::TrackedCount() == 1 && FileThere(marker));
    CHECK(VirtualProtect(cfg, 0x60, PAGE_READWRITE, &old));
    api::ResetAll();
    CHECK(F(cfg, 0x40) == 15.0f && !FileThere(marker) && enginetest::TrackedCount() == 0);
    // A fresh value refused (nothing of the mod's there yet): not tracked, the marker written before the try is gone.
    CHECK(VirtualProtect(a, 64, PAGE_READONLY, &old));
    CHECK(api::SetOverride(kTeamVisual, "E817ECA5[0]", 77.0, &err));
    enginetest::Pass();
    CHECK(a[0] == 50.0f && enginetest::TrackedCount() == 0 && !enginetest::MarkerArmed() && !FileThere(marker));
    ov = api::GetOverrides();
    CHECK(ov.size() == 1 && !ov[0].applied && ov[0].state == "write refused (not a writable heap page)");
    CHECK(VirtualProtect(a, 64, PAGE_READWRITE, &old));
    enginetest::Pass();
    CHECK(a[0] == 77.0f && FileThere(marker));
    api::SetEnabled(false);
    CHECK(a[0] == 50.0f && !FileThere(marker));
    api::ClearAllOverrides();
    DeleteFileA(settings::Path().c_str());
}

} // namespace

int main()
{
    g_logLevel = 2;
    CHECK(mem::InitImage());
    SetupTypes();
    TestRestoreMovedArray();
    TestGiveUp();
    TestSharedBuffer();
    TestCurveScales();
    TestBehaviour();
    TestSafeStart();
    TestRefusedWrite();
    printf("engine tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
