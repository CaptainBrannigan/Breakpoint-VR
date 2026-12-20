#pragma once
// GRB AI Tuner -- the Behaviour tab (2026-12-20): plain-language rows over the AI data, grouped as the user asked:
//   "Build it as a separate tab, and ensure that the settings are very human readable. The actual settings themselves
//    are a bit difficult to parse what they are targeting. It would be good to make these as profiles that can be swapped
//    between, so snipers can still go to the default assault behavior. For teammates, if we can create squad clusters,
//    so we can tune individual behavior. Like designate 2 teammates as assaulters and make them stick together as they
//    assault, that sort of thing." (user, 2026-12-20)
//
// This file is data only: the rows (what each changes, in game terms, and where), the shipped profiles and the text
// helpers. The engine (engine.cpp) finds the rows' records and fields in the game and writes them, the same way as the
// single values and the group sliders: heap data writes only, every original kept and put back.
//
// Composition (proposal E1): final = the game's value x umbrella x individual. An umbrella row has no fields of its own;
// it multiplies every row under it. Every field belongs to exactly one row (the first row in the table that reaches it).
// Op::Div rows act on a time ("x2 = twice as fast" = half the seconds). Distance rows write metres (the game's value =
// nothing written). Switch rows write a fixed value while on. The formation shape writes the slot positions as the new
// base that the spacing rows then multiply.

#include "settings.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace bpai::behaviour {

enum class RowType
{
    Umbrella, // a factor over the rows under it (no fields of its own)
    Factor,   // a multiplier on the game's values (1 = the game's)
    Distance, // metres written as they are (the game's value = nothing written)
    Switch,   // 0 = as the game, 1 = the row's fixed value written
    Choice,   // one of a few named settings (formation shape, clusters)
};

enum class Op
{
    Mul,  // value x factor
    Div,  // value / factor (a time: x2 = twice as fast)
    MulX, // a curve's x axis x factor (clamped)
};

// What the leaves of one target are.
enum class Leaves
{
    Paths,  // the field paths in `paths` ('|'-separated; "[*]" = every element of that array)
    CurveY, // every y of the curve records reached (points, tangents, minY / maxY)
    CurveX, // every x of the curve records reached (points, tangents), clamped at Row::clampX
};

// One set of records and the fields written on them.
struct Target
{
    uint32_t classHash;   // the records' class
    const char* section;  // "Teammates" / "Enemies" (the catalogue's section), nullptr = any
    const char* names;    // nullptr = every record of the class (in that section); else '|'-separated names, "Prefix*"
    uint32_t via[2][4];   // handle hops: the records' handle fields via[0] -> records, then their via[1] -> records (0 = none)
    Leaves leaves;
    const char* paths;    // Leaves::Paths
    double k;             // Distance rows: metres written = value x k; Switch rows: the raw value written
};

struct Row
{
    const char* key;      // bpai_settings.ini key inside a profile, e.g. "EnemySightRange"
    const char* label;    // what it changes, in game terms
    const char* heading;  // the group heading it is shown under
    const char* parent;   // the umbrella's key, or nullptr
    RowType type;
    Op op;
    double minValue, maxValue, step, defaultValue; // Distance: defaultValue = the game's metres
    bool experimental;
    const char* description; // one line: the effect in the game
    const char* details;     // the records and fields (only in the details / tooltip and the log)
    // The value text: printf with four doubles (new 1, game 1, new 2, game 2) computed from base1 / base2 and the row's
    // effective factor (umbrella x own value; Op::Div divides; MulX clamps at clampX). Empty: none.
    const char* effect;
    double base1, base2, clampX;
    std::vector<Target> targets;
    std::vector<const char*> choices; // Choice rows: the names of the settings (value = index)
};

const std::vector<Row>& Rows();
const Row* FindRow(const std::string& key);
int RowIndex(const std::string& key);

// The headings in the order the tab shows them.
const std::vector<const char*>& Headings();

// ---- profiles ----
// {name, row key -> value}; a missing key = the row's default.
using Profile = settings::Profile;
// The shipped presets (always there; a profile saved under the same name is the user's edited copy of it).
const std::vector<Profile>& Presets();
bool IsPresetName(const std::string& name);
const char* kGameDefault(); // "Game default"

// A profile's value for a row (the row's default when the profile doesn't have it), kept inside the row's range.
double ValueOf(const Profile& p, const Row& row);
double Clamp(const Row& row, double v);
// Every row's value (a full set, as a profile is saved).
std::map<std::string, double> FullSet(const Profile& p);

// ---- text ----
// The row's effective factor (Factor rows: umbrella x own value; else the own value).
double EffectiveFactor(const Profile& p, const Row& row);
// "x1.50" / "40 m" / "ON" / the choice's name.
std::string ValueText(const Row& row, double value);
// The effect line for the row at the given profile, e.g. "x1.5 = sees you at 68 m instead of 45 m (idle, ahead)".
std::string EffectText(const Profile& p, const Row& row);

// ---- formation shapes and squad clusters ----
// FormationShape choices: 0 Game, 1 Wedge, 2 Line abreast, 3 File, 4 Tight, 5 Squad clusters.
// The three slot positions (metres; x = right, y = forward of you) for the profile's shape; false for "Game".
// Slot i is the i-th teammate to join your squad (static analysis 2026-12-20: the game fixes a follower's formation
// index at the moment it joins the leader's follow group, +2A10620).
bool ShapeSlots(const Profile& p, float slots[3][2]);
// The records whose slots the shape writes (the follow / stealth / combat formations; not Hold, Regroup or cleared hot).
const char* ShapeFormations(); // '|'-separated names

} // namespace bpai::behaviour
