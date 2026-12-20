// GRB AI Tuner -- the Behaviour tab's rows, profiles and texts (2026-12-20). See behaviour.h; the field meanings and
// their confidence come from PROPOSAL-2026-12-20.md (offline decode of the shipped DB container) and the static analysis
// of 2026-12-20 (NOTES.md section 12). Rows whose effect is our reading rather than the game's own field names say
// "(experimental)".

#include "behaviour.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace bpai::behaviour {

namespace {

// ---- class and property hashes (CRC32 names where known; see ai_names.h) ----
constexpr uint32_t kVisualDetection = 0xC35EBF27, kDetector = 0x565E1210, kSoundDetection = 0xAD245000, kSphere = 0xBD284554,
                   kAiming = 0xA88736F5, kChase = 0xA5653BBF, kWeaponUsage = 0xF7C92FE4, kCurve = 0x0165AE97,
                   kGrenade = 0x5BCB9CCE, kAssault = 0xFF09C412, kFormation = 0x427EB427, kFollowSettings = 0x5ED84185,
                   kCoverSearch = 0xA3851E73, kLeader = 0xB75A59BC, kFollowConfig = 0xBD3987FB, kTargetConfig = 0x24747461,
                   kRevival = 0x4A7250C8, kOrderSetting = 0x5DEE4E08;

Target T(uint32_t cls, const char* section, const char* names, const char* paths, double k = 1.0)
{
    Target t{};
    t.classHash = cls;
    t.section = section;
    t.names = names;
    t.leaves = Leaves::Paths;
    t.paths = paths;
    t.k = k;
    return t;
}

Target Curves(uint32_t cls, const char* section, const char* names, std::initializer_list<uint32_t> hop1,
              std::initializer_list<uint32_t> hop2, Leaves leaves)
{
    Target t{};
    t.classHash = cls;
    t.section = section;
    t.names = names;
    int i = 0;
    for (uint32_t h : hop1)
        if (i < 4)
            t.via[0][i++] = h;
    i = 0;
    for (uint32_t h : hop2)
        if (i < 4)
            t.via[1][i++] = h;
    t.leaves = leaves;
    t.paths = "";
    t.k = 1.0;
    return t;
}

Row R(const char* key, const char* label, const char* heading, const char* parent, RowType type, Op op, double lo, double hi,
      double step, double def, bool experimental, const char* description, const char* details, const char* effect, double b1,
      double b2, std::vector<Target> targets, double clampX = 0.0)
{
    Row r;
    r.key = key;
    r.label = label;
    r.heading = heading;
    r.parent = parent;
    r.type = type;
    r.op = op;
    r.minValue = lo;
    r.maxValue = hi;
    r.step = step;
    r.defaultValue = def;
    r.experimental = experimental;
    r.description = description;
    r.details = details;
    r.effect = effect;
    r.base1 = b1;
    r.base2 = b2;
    r.clampX = clampX;
    r.targets = std::move(targets);
    return r;
}

Row Umbrella(const char* key, const char* label, const char* heading, const char* description)
{
    return R(key, label, heading, nullptr, RowType::Umbrella, Op::Mul, 0.2, 5.0, 0.05, 1.0, false, description,
             "No fields of its own: it multiplies the value of every row under it (game value x this x the row).", "", 0, 0, {});
}

Row Switch(const char* key, const char* label, const char* heading, bool experimental, const char* description, const char* details,
           std::vector<Target> targets)
{
    return R(key, label, heading, nullptr, RowType::Switch, Op::Mul, 0.0, 1.0, 1.0, 0.0, experimental, description, details, "", 0, 0,
             std::move(targets));
}

Row Choice(const char* key, const char* label, const char* heading, double def, const char* description, const char* details,
           std::vector<const char*> choices)
{
    Row r = R(key, label, heading, nullptr, RowType::Choice, Op::Mul, 0.0, static_cast<double>(choices.size() - 1), 1.0, def, false,
              description, details, "", 0, 0, {});
    r.choices = std::move(choices);
    return r;
}

const char* const kHEnemyPerception = "Enemies - Perception";
const char* const kHEnemyAim = "Enemies - Reaction & aim";
const char* const kHEnemyAggression = "Enemies - Aggression";
const char* const kHTeamPositioning = "Teammates - Positioning";
const char* const kHClusters = "Teammates - Squad clusters (formation slots)";
const char* const kHTeamFirepower = "Teammates - Firepower";
const char* const kHTeamRevive = "Teammates - Revive";
const char* const kHClearedHot = "Cleared hot (the Assault order)";

const char* const kFillSlotsNote = "the fill-time curves (MinTimeToFill / MaxTimeToFill and the out-of-screen pair FB51F03E / D22F0D26)";
const char* const kShapeFormations = "TM8_FollowFormation_Idle_Outdoor|TM8_FollowFormation_Idle_Indoor|TM8_FollowFormation_Default|"
                                     "TM8_FollowFormation_Stealth_Outdoor|TM8_FollowFormation_Stealth_Indoor|"
                                     "TM8_FollowFormation_Fight_Outdoor|TM8_FollowFormation_Fight_Indoor";
const char* const kPlaces[] = {"Ahead of you (point)", "On your left", "On your right", "Behind you (overwatch)", "At your shoulder"};

std::vector<Row> Build()
{
    std::vector<Row> v;
    const RowType F = RowType::Factor, D = RowType::Distance;
    // ======== Enemies - Perception ========
    v.push_back(Umbrella("EnemyPerception", "Enemy perception (all senses)", kHEnemyPerception,
                         "One slider for every enemy sense below: x2 = they see, hear and notice you twice as well, x0.5 = half "
                         "as well."));
    v.push_back(R("EnemySightRange", "Enemy sight range", kHEnemyPerception, "EnemyPerception", F, Op::Mul, 0.2, 5, 0.05, 1, false,
                  "How far away enemy soldiers can see you, at every alert stage and on watch posts (the shape of their view "
                  "cone is kept).",
                  "Enemy DBSoldierDetectorConfig_* slots 27ABB862 / 6659F264 -> DBSensorShapeCustom_* -> 101FFA55 -> "
                  "XCurve_SensorShapeCustom_* (x = degrees off their facing, y = metres): every y (points, tangents, min / max).",
                  "sees you at %.0f m instead of %.0f m (idle, straight ahead); %.0f m instead of %.0f m in a fight", 45, 90,
                  {Curves(kDetector, "Enemies", nullptr, {0x27ABB862, 0x6659F264}, {0x101FFA55}, Leaves::CurveY)}));
    v.push_back(R("EnemyDetectionSpeed", "Enemy detection speed", kHEnemyPerception, "EnemyPerception", F, Op::Div, 0.25, 4, 0.05, 1,
                  false, "How fast the enemies' detection gauge fills once they can see you.",
                  "Enemy DBSoldierVisualDetectionConfig_* -> the fill-time curves (MinTimeToFill / MaxTimeToFill and the "
                  "out-of-screen pair): every y divided. (The Main page's Enemy detection speed slider is the same values: this "
                  "row wins where both are set.)",
                  "the gauge fills in %.2f s instead of %.2f s up close, %.1f s instead of %.1f s at 60 m", 0.45, 2.5,
                  {Curves(kVisualDetection, "Enemies", nullptr, {0x689BCFFE, 0x28D4B788, 0xFB51F03E, 0xD22F0D26}, {}, Leaves::CurveY)}));
    v.push_back(R("EnemyHearingRange", "Enemy hearing range", kHEnemyPerception, "EnemyPerception", F, Op::Mul, 0.2, 5, 0.05, 1, true,
                  "How far away enemies hear gunshots (our reading of three unnamed radii: loud / suppressed / quiet).",
                  "Enemy DBSoldierSoundDetectionConfig_*: 0ECB7703 / 4BC060BA / 2E793430 (+0xAC / +0xB0 / +0xB4; 150 / 75 / 25 "
                  "in the game's data). Unnamed fields: the effect is our guess.",
                  "a loud shot carries %.0f m instead of %.0f m; a suppressed one %.0f m instead of %.0f m", 150, 75,
                  {T(kSoundDetection, "Enemies", nullptr, "0ECB7703|4BC060BA|2E793430")}));
    v.push_back(R("EnemyCloseAwareness", "Enemy close-range awareness", kHEnemyPerception, "EnemyPerception", F, Op::Mul, 0.25, 4, 0.05,
                  1, true, "The distance within which an enemy notices you at once, even out of sight.",
                  "Enemy DBSoldierVisualDetectionConfig_* CloseRange (+0xE8, 10 m) and the 6thRange spheres 8CC2FC8B (1.5 m; "
                  "shared with the teammates' detector, so skipped).",
                  "notices you at once within %.1f m instead of %.0f m", 10, 0,
                  {T(kVisualDetection, "Enemies", nullptr, "3446C27D"),
                   T(kSphere, nullptr, "EnemySensorShape_Idle_6thRange|EnemySensorShape_Fight_6thRange", "8CC2FC8B")}));
    v.push_back(R("EnemyFieldOfView", "Enemy field of view (view cone width)", kHEnemyPerception, nullptr, F, Op::MulX, 0.5, 2,
                  0.05, 1, false,
                  "How far to the side enemies can see (not under the perception umbrella: a wide cone at x5 would be eyes in "
                  "the back of the head). Capped at 180 degrees to each side.",
                  "The same XCurve_SensorShapeCustom_* curves as the sight range: every x (points, tangents), at most 180.",
                  "sees up to %.0f deg to each side instead of %.0f deg (idle); %.0f deg instead of %.0f deg in a fight", 89, 95,
                  {Curves(kDetector, "Enemies", nullptr, {0x27ABB862, 0x6659F264}, {0x101FFA55}, Leaves::CurveX)}, 180.0));
    // ======== Enemies - Reaction & aim ========
    v.push_back(Umbrella("EnemyReaction", "Enemy reaction & aim (all)", kHEnemyAim,
                         "One slider for the rows below: x2 = enemies aim and react twice as fast and engage from twice as far."));
    v.push_back(R("EnemyAimSpeed", "Enemy aim speed", kHEnemyAim, "EnemyReaction", F, Op::Div, 0.2, 5, 0.05, 1, true,
                  "How long enemies take to settle their aim before they fire (or their accuracy ramp: not verified yet).",
                  "Enemy DBSoldierAimingModifierConfig_*: InitialTimeMin / InitialTimeMax (+0x18 / +0x1C) and the second pair "
                  "2C5C3B41 / 10510418 (+0x20 / +0x24), divided. (The Main page's Enemy aim time slider multiplies the first "
                  "pair: this row wins where both are set.)",
                  "aims for up to %.2f s instead of %.0f s (rifleman); %.1f s instead of %.0f s on watch posts", 1, 8,
                  {T(kAiming, "Enemies", nullptr, "23A37A00|1FAE4559|2C5C3B41|10510418")}));
    v.push_back(R("EnemyReactionSpeed", "Enemy reaction speed", kHEnemyAim, "EnemyReaction", F, Op::Div, 0.2, 5, 0.05, 1, true,
                  "How long enemies wait before they start chasing you.",
                  "Enemy DBAIChaseConfig_*: MinLatencyDuration / MaxLatencyDuration (+0x34 / +0x38; 0.1 / 1.2 s), divided.",
                  "reacts after %.2f s instead of %.2f s at most", 1.2, 0,
                  {T(kChase, "Enemies", nullptr, "0FB423C9|5C123B2D")}));
    v.push_back(R("EnemyEngagementRange", "Enemy engagement range", kHEnemyAim, "EnemyReaction", F, Op::Mul, 0.25, 4, 0.05, 1, false,
                  "How far away enemies open fire with their weapons.",
                  "Enemy DBWeaponUsageData (WeaponUsageData_*, ~130 records): FiringRangeMax (+0x48) and CE6561E5 (+0x44).",
                  "a rifleman fires from up to %.0f m instead of %.0f m", 90, 0,
                  {T(kWeaponUsage, "Enemies", nullptr, "80CEB699|CE6561E5")}));
    v.push_back(R("EnemyAccuracy", "Enemy accuracy (less spread)", kHEnemyAim, "EnemyReaction", F, Op::Div, 0.25, 4, 0.05, 1, true,
                  "How tightly enemy shots group (our reading of the spread-over-distance curves).",
                  "XCurve TGT_SpreadDist_Fight / TGT_SpreadDist_Idle: every y divided.",
                  "spread at range %.1f instead of %.0f (fight)", 15, 0,
                  {T(kCurve, nullptr, "TGT_SpreadDist_Fight|TGT_SpreadDist_Idle", "")}));
    v.back().targets.back().leaves = Leaves::CurveY;
    // ======== Enemies - Aggression ========
    v.push_back(Umbrella("EnemyAggression", "Enemy aggression (all)", kHEnemyAggression,
                         "One slider for the rows below: x2 = grenades twice as soon, twice as eager to rush and chase you."));
    v.push_back(R("EnemyGrenades", "Enemy grenade use", kHEnemyAggression, "EnemyAggression", F, Op::Div, 0.2, 5, 0.05, 1, false,
                  "How soon in a fight enemies start throwing grenades.",
                  "Enemy DBSoldierGrenadeConfig_*: MinCombatDuration (+0x1C; 25 s), divided.",
                  "first grenade after %.0f s of combat instead of %.0f s", 25, 0,
                  {T(kGrenade, "Enemies", nullptr, "EE1FB6A2")}));
    v.push_back(R("EnemyAssaultEagerness", "Enemy eagerness to rush you", kHEnemyAggression, "EnemyAggression", F, Op::Mul, 0.2, 5, 0.05,
                  1, true, "How readily enemies push onto your position.",
                  "Enemy DBAIAssaultConfig_*: ArchetypeScore (+0x28) and AssaultCloseRange (+0x24).",
                  "rifleman assault score %.2f instead of %.1f", 0.4, 0,
                  {T(kAssault, "Enemies", nullptr, "CACB19D6|F0E6E30F")}));
    v.push_back(R("EnemyChaseDistance", "Enemy chase distance", kHEnemyAggression, "EnemyAggression", F, Op::Mul, 0.2, 5, 0.05, 1, true,
                  "How far enemies follow you when you break contact (our reading).",
                  "Enemy DBAIChaseConfig_*: 86E780B5 / D71E3BE8 (20 / 150).", "chases up to %.0f m instead of %.0f m", 150, 0,
                  {T(kChase, "Enemies", nullptr, "86E780B5|D71E3BE8")}));
    v.push_back(Switch("EnemyNoAssault", "Enemies never rush you", kHEnemyAggression, false,
                       "ON: no enemy pushes onto your position (CanAssault / CanAutoAssault off).",
                       "Enemy DBAIAssaultConfig_*: CanAssault (+0x40), CanAutoAssault (+0x41) = false.",
                       {T(kAssault, "Enemies", nullptr, "8646C355|C37F8FF3", 0.0)}));
    v.push_back(Switch("EnemyNoChase", "Enemies never chase you", kHEnemyAggression, false, "ON: enemies don't follow you when you break contact.",
                       "Enemy DBAIChaseConfig_*: CanChase = false.", {T(kChase, "Enemies", nullptr, "4C11D09C", 0.0)}));
    v.push_back(Switch("EnemyNoGrenades", "Enemies never throw grenades", kHEnemyAggression, false, "ON: no enemy grenades.",
                       "Enemy DBSoldierGrenadeConfig_*: CanUseGrenade = false.", {T(kGrenade, "Enemies", nullptr, "884F3F2E", 0.0)}));
    // ======== Teammates - Positioning ========
    v.push_back(Umbrella("SquadSpread", "Squad spread (all spacing)", kHTeamPositioning,
                         "One slider for every distance below: x0.5 = the squad keeps half as far from you and each other."));
    v.push_back(R("FollowSpacing", "Spacing while following (out of combat)", kHTeamPositioning, "SquadSpread", F, Op::Mul, 0.2, 5, 0.05,
                  1, false,
                  "How far from you teammates walk when there is no fight: their formation slots and the room they get around "
                  "them. Takes effect at the next order or state change (the game copies the slots then).",
                  "TM8_FollowFormation_Idle_* / Default / Stealth_* / Regroup / InLine / Vanish*: slot offsets 3B9AE62E[i] "
                  "(vec2, metres) and the position radius A403BFE9; the stealth formations' ToLeader score curve 8D4259DA: x.",
                  "first slot %.1f m from you instead of %.1f m (idle)", 5.4, 0,
                  {T(kFormation, "Teammates",
                     "TM8_FollowFormation_Idle_Outdoor|TM8_FollowFormation_Idle_Indoor|TM8_FollowFormation_Default|"
                     "TM8_FollowFormation_Stealth_Outdoor|TM8_FollowFormation_Stealth_Indoor|TM8_FollowFormation_Regroup|"
                     "TM8_FollowFormation_InLine|TM8_FollowFormation_Vanish*",
                     "3B9AE62E[*][0]|3B9AE62E[*][1]|A403BFE9"),
                   Curves(kFormation, "Teammates", "TM8_FollowFormation_Stealth_Outdoor|TM8_FollowFormation_Stealth_Indoor", {0x8D4259DA}, {},
                          Leaves::CurveX)},
                  1000.0));
    v.push_back(R("CombatSpacing", "Spacing in combat", kHTeamPositioning, "SquadSpread", F, Op::Mul, 0.2, 5, 0.05, 1, false,
                  "How far from you and from each other teammates spread in a fight, and the distance to you they like best.",
                  "TM8_FollowFormation_Fight_Outdoor / Fight_Indoor / Hold_Fight: slot offsets 3B9AE62E[i] and the position "
                  "radius A403BFE9 (50 m outdoors); their ToLeader score curve 8D4259DA (TM8_Overlord_Fight_ScoreDistanceToLeader_*): x.",
                  "outdoors %.0f m apart instead of %.0f m; best distance to you %.0f m instead of %.0f m", 30, 10,
                  {T(kFormation, "Teammates", "TM8_FollowFormation_Fight_Outdoor|TM8_FollowFormation_Fight_Indoor|TM8_FollowFormation_Hold_Fight",
                     "3B9AE62E[*][0]|3B9AE62E[*][1]|A403BFE9"),
                   Curves(kFormation, "Teammates", "TM8_FollowFormation_Fight_Outdoor|TM8_FollowFormation_Fight_Indoor", {0x8D4259DA}, {},
                          Leaves::CurveX)},
                  1000.0));
    v.push_back(R("HurryBackDistance", "Distance before teammates hurry back", kHTeamPositioning, "SquadSpread", F, Op::Mul, 0.2, 5, 0.05,
                  1, false,
                  "How far from their place teammates get before they run, then sprint, back to it (cleared hot has its own row).",
                  "TM8_DBFollowSettings_* (not _Assault): the four distance bands DEAFFA31[0..3] (owned sub-objects) min "
                  "E435F207 / max B6514DD1, metres.",
                  "in a fight they sprint back beyond %.0f m instead of %.0f m", 80, 0,
                  {T(kFollowSettings, "Teammates", "TM8_DBFollowSettings_*|!TM8_DBFollowSettings_Assault",
                     "DEAFFA31[*].E435F207|DEAFFA31[*].B6514DD1")}));
    v.push_back(R("CoverSearchRadius", "How far teammates look for cover", kHTeamPositioning, "SquadSpread", F, Op::Mul, 0.2, 5, 0.05, 1,
                  false, "The radius in which teammates pick a cover spot.",
                  "DBCoverSearch_*_Teammate: 6A713068 (90 m); the cover searches inside every DBLeaderOrderSettings_* "
                  "(EB8BCAEE.6A713068 / 10460B80.6A713068, owned sub-objects).",
                  "picks cover within %.0f m instead of %.0f m", 90, 0,
                  {T(kCoverSearch, "Teammates", "DBCoverSearch_*", "6A713068"),
                   T(kLeader, "Teammates", nullptr, "EB8BCAEE.6A713068|10460B80.6A713068")}));
    v.push_back(R("ReturnDistance", "Distance at which teammates are brought back to you", kHTeamPositioning, "SquadSpread", F, Op::Mul,
                  0.2, 5, 0.05, 1, false,
                  "When a teammate gets farther than this from you while following, the game moves it back near you.",
                  "DBLeaderOrderSettings_Prudent_* / Regroup* / Retreat*: 4040BA46 (+0xE4) and 1B80E43D (+0xE8; the static "
                  "analysis 2026-12-20 found +0xE8 read by the teleport-to-leader check GRB+27AE170); DBAIFollowConfig_Teammate "
                  "TeleportDistance (15). Hold and GoTo keep theirs (meant to be far).",
                  "brought back beyond %.0f m instead of %.0f m (following)", 200, 0,
                  {T(kLeader, "Teammates",
                     "DBLeaderOrderSettings_Prudent_*|DBLeaderOrderSettings_Regroup*|DBLeaderOrderSettings_Retreat*",
                     "4040BA46|1B80E43D"),
                   T(kFollowConfig, nullptr, "DBAIFollowConfig_Teammate", "0CCD405F")}));
    v.push_back(Choice("FormationShape", "Formation shape", kHTeamPositioning, 0,
                       "Where the three teammates walk around you. The spacing sliders above multiply it. Squad clusters: set "
                       "below. Takes effect at the next order or state change.",
                       "Writes the slot offsets 3B9AE62E[0..2] (vec2, existing elements only) of TM8_FollowFormation_Idle_*, "
                       "Default, Stealth_*, Fight_*. Cleared hot has no slots (its formation has 0): not affected.",
                       {"As the game", "Wedge", "Line abreast", "File (one behind the other)", "Tight (within 3 m)", "Squad clusters (below)"}));
    // ======== Teammates - Squad clusters ========
    v.push_back(Choice("Cluster1", "1st teammate to join your squad", kHClusters, 0,
                       "Which cluster this teammate belongs to (the game gives each teammate the formation slot of the order it "
                       "joined your squad in; it can't be picked by name).",
                       "Slot 0 of the formations (follower index fixed when it joins, GRB+2A10620).", {"Cluster A", "Cluster B", "Cluster C"}));
    v.push_back(Choice("Cluster2", "2nd teammate to join your squad", kHClusters, 0, "Which cluster this teammate belongs to.",
                       "Slot 1 of the formations.", {"Cluster A", "Cluster B", "Cluster C"}));
    v.push_back(Choice("Cluster3", "3rd teammate to join your squad", kHClusters, 1, "Which cluster this teammate belongs to.",
                       "Slot 2 of the formations.", {"Cluster A", "Cluster B", "Cluster C"}));
    const char* places[] = {kPlaces[0], kPlaces[1], kPlaces[2], kPlaces[3], kPlaces[4]};
    std::vector<const char*> placeList(places, places + 5);
    v.push_back(Choice("ClusterAPlace", "Cluster A: where", kHClusters, 0, "Where cluster A stays relative to you.", "", placeList));
    v.push_back(R("ClusterADistance", "Cluster A: distance from you", kHClusters, nullptr, D, Op::Mul, 2, 40, 0.5, 8, false,
                  "How far from you cluster A stays.", "", "", 0, 0, {}));
    v.push_back(Choice("ClusterBPlace", "Cluster B: where", kHClusters, 3, "Where cluster B stays relative to you.", "", placeList));
    v.push_back(R("ClusterBDistance", "Cluster B: distance from you", kHClusters, nullptr, D, Op::Mul, 2, 40, 0.5, 10, false,
                  "How far from you cluster B stays.", "", "", 0, 0, {}));
    v.push_back(Choice("ClusterCPlace", "Cluster C: where", kHClusters, 2, "Where cluster C stays relative to you.", "", placeList));
    v.push_back(R("ClusterCDistance", "Cluster C: distance from you", kHClusters, nullptr, D, Op::Mul, 2, 40, 0.5, 8, false,
                  "How far from you cluster C stays.", "", "", 0, 0, {}));
    v.push_back(R("ClusterGap", "Gap between teammates of one cluster", kHClusters, nullptr, D, Op::Mul, 0.5, 10, 0.5, 2, false,
                  "How close the members of a cluster stay to each other (side by side; on a flank, one behind the other).", "", "",
                  0, 0, {}));
    // ======== Teammates - Firepower ========
    v.push_back(Umbrella("TeammateFirepower", "Teammate firepower (all)", kHTeamFirepower,
                         "One slider for the rows below: x2 = teammates engage from twice as far, spot and throw grenades twice as fast."));
    v.push_back(R("TeammateEngagementRange", "Teammate engagement range", kHTeamFirepower, "TeammateFirepower", F, Op::Mul, 0.25, 4, 0.05,
                  1, false, "How far away teammates pick targets and open fire.",
                  "DBTeammateTargetConfig MaxTargetingRange (100 m); WeaponUsageData_NPCTeamMate*: FiringRangeMax (200) and "
                  "CE6561E5 (100).",
                  "picks targets out to %.0f m instead of %.0f m", 100, 0,
                  {T(kTargetConfig, "Teammates", nullptr, "8B8E8A9C"),
                   T(kWeaponUsage, "Teammates", "WeaponUsageData_NPCTeamMate*", "80CEB699|CE6561E5")}));
    v.push_back(R("TeammateSpottingSpeed", "Teammate spotting speed", kHTeamFirepower, "TeammateFirepower", F, Op::Div, 0.25, 4, 0.05, 1,
                  false,
                  "How fast teammates' detection gauge fills. Already 0.1 s in the game: faster changes little, slower is visible.",
                  "DBSoldierVisualDetectionConfig_Teammate -> Teammate_DetectionSpeed (all fill-time slots): y divided. (The Main "
                  "page's Teammate detection speed slider: this row wins where both are set.)",
                  "spots a target in %.2f s instead of %.1f s", 0.1, 0,
                  {Curves(kVisualDetection, "Teammates", nullptr, {0x689BCFFE, 0x28D4B788, 0xFB51F03E, 0xD22F0D26}, {}, Leaves::CurveY)}));
    v.push_back(R("TeammateGrenades", "Teammate grenade use", kHTeamFirepower, "TeammateFirepower", F, Op::Div, 0.2, 5, 0.05, 1, false,
                  "How soon in a fight teammates start throwing grenades.",
                  "DBSoldierGrenadeConfig_Teammates / _Thatcher: MinCombatDuration (5 s), divided.",
                  "first grenade after %.1f s of combat instead of %.0f s", 5, 0,
                  {T(kGrenade, "Teammates", "DBSoldierGrenadeConfig_Teammates|DBSoldierGrenadeConfig_Thatcher", "EE1FB6A2")}));
    v.push_back(R("ShootWhileFollowing", "Engage more while following", kHTeamFirepower, "TeammateFirepower", F, Op::Mul, 0.25, 4, 0.05, 1,
                  true,
                  "How strongly teammates engage in a fight when you gave no order (cleared hot uses 1.3-1.5).",
                  "DBLeaderOrderSettings_Prudent_Fight (both records): 73C00586 / AFAD18A0 / BCF9155B (1 / 1 / 1). Unnamed: our "
                  "reading.",
                  "engagement weights %.2f instead of %.0f (cleared hot: 1.3-1.5)", 1, 0,
                  {T(kLeader, "Teammates", "DBLeaderOrderSettings_Prudent_Fight", "73C00586|AFAD18A0|BCF9155B")}));
    // ======== Teammates - Revive ========
    v.push_back(R("ReviveDistance", "How far teammates come to revive you", kHTeamRevive, nullptr, F, Op::Mul, 0.25, 4, 0.05, 1, false,
                  "The distance within which a teammate comes to revive you.",
                  "DBSoldierRevivalConfig_Teammate: ReviveDistance (+0x18; 20 m).", "within %.0f m instead of %.0f m", 20, 0,
                  {T(kRevival, nullptr, "DBSoldierRevivalConfig_Teammate", "89898599")}));
    v.push_back(R("ReviveDelay", "Revive delay", kHTeamRevive, nullptr, F, Op::Mul, 0.1, 4, 0.05, 1, false,
                  "How long a teammate waits before it starts reviving you.", "XCurve Teammates_Revive_Delay: y (3 s).",
                  "waits %.1f s instead of %.0f s", 3, 0, {T(kCurve, nullptr, "Teammates_Revive_Delay", "")}));
    v.back().targets.back().leaves = Leaves::CurveY;
    v.push_back(Switch("TeammatesNoRevive", "Teammates don't revive you", kHTeamRevive, false, "ON: teammates never revive you.",
                       "DBSoldierRevivalConfig_Teammate: CanRevive (+0x1C) = false.",
                       {T(kRevival, nullptr, "DBSoldierRevivalConfig_Teammate", "9BA5A978", 0.0)}));
    // ======== Cleared hot ========
    v.push_back(R("ClearedHotReturn", "Cleared hot: bring teammates back when farther than", kHClearedHot, nullptr, D, Op::Mul, 15, 500, 5,
                  500, false,
                  "Under cleared hot the game lets teammates roam up to 500 m before it brings them back to you. Lower = they "
                  "can't wander off (a teammate beyond it is moved back near you).",
                  "DBLeaderOrderSettings_Assault_Fight / _Assault_NoFight: 4040BA46 (+0xE4) = the distance, 1B80E43D (+0xE8; read "
                  "by the teleport-to-leader check, static analysis 2026-12-20) = 1.5 x the distance (game 500 / 600).",
                  "", 0, 0,
                  {T(kLeader, "Teammates", "DBLeaderOrderSettings_Assault_Fight|DBLeaderOrderSettings_Assault_NoFight", "4040BA46", 1.0),
                   T(kLeader, "Teammates", "DBLeaderOrderSettings_Assault_Fight|DBLeaderOrderSettings_Assault_NoFight", "1B80E43D", 1.5)}));
    v.push_back(R("ClearedHotHurryBack", "Cleared hot: sprint back when farther than", kHClearedHot, nullptr, D, Op::Mul, 10, 500, 5, 500,
                  false,
                  "Under cleared hot the game's run / sprint distances are 500 m, so teammates never hurry back to you. Lower = "
                  "they run back beyond about 3/4 of it and sprint beyond it.",
                  "TM8_DBFollowSettings_Assault: bands DEAFFA31[2] = 0.75 x .. 1 x, DEAFFA31[3] = 1.2 x .. 1.6 x the distance "
                  "(min E435F207 / max B6514DD1; game 500..500 both).",
                  "", 0, 0,
                  {T(kFollowSettings, "Teammates", "TM8_DBFollowSettings_Assault", "DEAFFA31[2].E435F207", 0.75),
                   T(kFollowSettings, "Teammates", "TM8_DBFollowSettings_Assault", "DEAFFA31[2].B6514DD1", 1.0),
                   T(kFollowSettings, "Teammates", "TM8_DBFollowSettings_Assault", "DEAFFA31[3].E435F207", 1.2),
                   T(kFollowSettings, "Teammates", "TM8_DBFollowSettings_Assault", "DEAFFA31[3].B6514DD1", 1.6)}));
    v.push_back(R("ClearedHotRadius", "Cleared hot: room around the positions they pick", kHClearedHot, nullptr, D, Op::Mul, 5, 40, 1, 40,
                  false, "How far from the spot it chose (around the targets) a teammate may stand under cleared hot.",
                  "TM8_FollowFormation_Assault: position radius A403BFE9 (+0x74; 40 m).", "", 0, 0,
                  {T(kFormation, "Teammates", "TM8_FollowFormation_Assault", "A403BFE9", 1.0)}));
    v.push_back(R("ClearedHotEndDistance", "Cleared hot ends when they are this far from you", kHClearedHot, nullptr, D, Op::Mul, 20, 120, 5,
                  120, true,
                  "The cleared hot order ends (teammates go back to following you) when they get this far from you (our "
                  "reading of the order's distance condition).",
                  "DB_OrderSetting_Assault: end conditions 736A03A4[i] (owned sub-objects), m_fDistance (120 m) of the distance "
                  "condition.",
                  "", 0, 0, {T(kOrderSetting, "Teammates", "DB_OrderSetting_Assault", "736A03A4[*].17676886", 1.0)}));
    v.push_back(Switch("ClearedHotCoverNearYou", "Cleared hot: take cover around you", kHClearedHot, true,
                       "ON: under cleared hot teammates look for cover around you instead of around themselves / the targets (what "
                       "they do when following).",
                       "DBLeaderOrderSettings_Assault_*: cover search EB8BCAEE.AF07CCE0 (enum) 2 -> 1 (Prudent's value).",
                       {T(kLeader, "Teammates", "DBLeaderOrderSettings_Assault_Fight|DBLeaderOrderSettings_Assault_NoFight",
                          "EB8BCAEE.AF07CCE0", 1.0)}));
    v.push_back(Switch("ClearedHotCalm", "Cleared hot: keep the following alert level", kHClearedHot, true,
                       "ON: cleared hot no longer forces the all-out alert state (uses Prudent_Aggressive's level instead).",
                       "DBLeaderOrderSettings_Assault_*: E3CB79F7 (ESoldierAlertState) 6 -> 2.",
                       {T(kLeader, "Teammates", "DBLeaderOrderSettings_Assault_Fight|DBLeaderOrderSettings_Assault_NoFight", "E3CB79F7", 2.0)}));
    return v;
}

std::string Fmt(const char* fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof(b), fmt, a);
    va_end(a);
    return b;
}

} // namespace

const std::vector<Row>& Rows()
{
    static const std::vector<Row> rows = Build();
    return rows;
}

int RowIndex(const std::string& key)
{
    const std::vector<Row>& rows = Rows();
    for (size_t i = 0; i < rows.size(); ++i)
        if (_stricmp(rows[i].key, key.c_str()) == 0)
            return static_cast<int>(i);
    return -1;
}

const Row* FindRow(const std::string& key)
{
    const int i = RowIndex(key);
    return i >= 0 ? &Rows()[static_cast<size_t>(i)] : nullptr;
}

const std::vector<const char*>& Headings()
{
    static const std::vector<const char*> h = {kHEnemyPerception, kHEnemyAim,       kHEnemyAggression, kHTeamPositioning,
                                               kHClusters,        kHTeamFirepower,  kHTeamRevive,      kHClearedHot};
    return h;
}

const char* kGameDefault() { return "Game default"; }

const std::vector<Profile>& Presets()
{
    static const std::vector<Profile> p = {
        {kGameDefault(), {}},
        // "the cleared-hot leash ~40/60 m, tighter catch-up and position radius, cover around the player"
        {"Close support",
         {{"ClearedHotReturn", 40}, {"ClearedHotHurryBack", 30}, {"ClearedHotRadius", 15}, {"ClearedHotCoverNearYou", 1},
          {"CombatSpacing", 0.6}, {"HurryBackDistance", 0.75}}},
        // the game's own cleared hot (snipers roam to their positions), longer engagement range
        {"Overwatch / snipers", {{"TeammateEngagementRange", 2}, {"CombatSpacing", 1.25}}},
        {"Hardcore enemies", {{"EnemyPerception", 1.5}, {"EnemyReaction", 1.5}, {"EnemyAggression", 1.25}}},
    };
    return p;
}

bool IsPresetName(const std::string& name)
{
    for (const Profile& p : Presets())
        if (_stricmp(p.name.c_str(), name.c_str()) == 0)
            return true;
    return false;
}

double Clamp(const Row& row, double v)
{
    if (!std::isfinite(v))
        return row.defaultValue;
    v = std::max(row.minValue, std::min(row.maxValue, v));
    if (row.type == RowType::Choice || row.type == RowType::Switch)
        v = std::floor(v + 0.5);
    return v;
}

double ValueOf(const Profile& p, const Row& row)
{
    auto it = p.values.find(row.key);
    return it == p.values.end() ? row.defaultValue : Clamp(row, it->second);
}

std::map<std::string, double> FullSet(const Profile& p)
{
    std::map<std::string, double> m;
    for (const Row& r : Rows())
        m[r.key] = ValueOf(p, r);
    return m;
}

double EffectiveFactor(const Profile& p, const Row& row)
{
    double f = ValueOf(p, row);
    if (row.type == RowType::Factor && row.parent)
        if (const Row* u = FindRow(row.parent))
            f *= ValueOf(p, *u);
    return f;
}

std::string ValueText(const Row& row, double v)
{
    switch (row.type)
    {
    case RowType::Umbrella:
    case RowType::Factor: return Fmt("x%.2f", v);
    case RowType::Distance:
        if (row.targets.empty())
            return Fmt(v == std::floor(v) ? "%.0f m" : "%.1f m", v);
        return std::fabs(v - row.defaultValue) < 1e-6 ? std::string("game") : Fmt("%.0f m", v);
    case RowType::Switch: return v != 0.0 ? "ON" : "as the game";
    case RowType::Choice:
    {
        const int i = static_cast<int>(v);
        return i >= 0 && i < static_cast<int>(row.choices.size()) ? row.choices[static_cast<size_t>(i)] : "?";
    }
    }
    return "?";
}

std::string EffectText(const Profile& p, const Row& row)
{
    if (row.type == RowType::Umbrella)
    {
        const double v = ValueOf(p, row);
        return std::fabs(v - 1.0) < 1e-9 ? "x1 = every row below as set" : Fmt("x%.2f on every row below", v);
    }
    if (strcmp(row.key, "FormationShape") == 0 || strcmp(row.heading, kHClusters) == 0)
    {
        // The slot positions the shape gives (metres; x = right, y = forward of you)
        float s[3][2];
        if (!ShapeSlots(p, s))
            return strcmp(row.heading, kHClusters) == 0 ? "used when Formation shape is \"Squad clusters\"" : "the game's slots";
        const Row* shape = FindRow("FormationShape");
        if (strcmp(row.heading, kHClusters) == 0 && shape && static_cast<int>(ValueOf(p, *shape)) != 5)
            return "used when Formation shape is \"Squad clusters\"";
        auto pos = [](float x, float y) {
            const double d = std::sqrt(static_cast<double>(x) * x + static_cast<double>(y) * y);
            return Fmt("%.0f m %s%s", d, y > 0.5f ? "ahead" : y < -0.5f ? "behind" : "", std::fabs(x) > 0.5f ? (x > 0 ? " right" : " left") : "");
        };
        return "1st: " + pos(s[0][0], s[0][1]) + ",  2nd: " + pos(s[1][0], s[1][1]) + ",  3rd: " + pos(s[2][0], s[2][1]) +
               " (before the spacing sliders)";
    }
    if (row.type != RowType::Factor || !row.effect || !*row.effect)
        return "";
    const double f = EffectiveFactor(p, row);
    auto apply = [&](double base) {
        double v = row.op == Op::Div ? base / f : base * f;
        if (row.op == Op::MulX && row.clampX > 0.0)
            v = std::min(v, row.clampX);
        return v;
    };
    const std::string own = Fmt("x%.2f", f);
    std::string text = Fmt(row.effect, apply(row.base1), row.base1, apply(row.base2), row.base2);
    if (std::fabs(f - 1.0) < 1e-9)
        return "x1 = the game's values";
    const double u = row.parent ? EffectiveFactor(p, row) / std::max(1e-9, ValueOf(p, row)) : 1.0;
    return own + (std::fabs(u - 1.0) > 1e-9 ? Fmt(" (with the umbrella's x%.2f)", u) : std::string()) + " = " + text;
}

const char* ShapeFormations() { return kShapeFormations; }

bool ShapeSlots(const Profile& p, float slots[3][2])
{
    const Row* shapeRow = FindRow("FormationShape");
    const int shape = shapeRow ? static_cast<int>(ValueOf(p, *shapeRow)) : 0;
    static const float kShapes[5][3][2] = {
        {{0, 0}, {0, 0}, {0, 0}},
        {{-4, -3}, {4, -3}, {0, -6}},       // wedge
        {{-4, 0}, {4, 0}, {8, 0}},          // line abreast
        {{0, -3}, {0, -6}, {0, -9}},        // file
        {{-2, -1.5f}, {2, -1.5f}, {0, -3}}, // tight
    };
    if (shape <= 0)
        return false;
    if (shape < 5)
    {
        memcpy(slots, kShapes[shape], sizeof(kShapes[shape]));
        return true;
    }
    // Squad clusters: each cluster at its place and distance; its members side by side (one behind the other on a flank),
    // the cluster's gap apart.
    static const float kDir[5][2] = {{0, 1}, {-1, 0}, {1, 0}, {0, -1}, {0.6f, -0.8f}};
    const char* placeKey[3] = {"ClusterAPlace", "ClusterBPlace", "ClusterCPlace"};
    const char* distKey[3] = {"ClusterADistance", "ClusterBDistance", "ClusterCDistance"};
    const Row* gapRow = FindRow("ClusterGap");
    const double gap = gapRow ? ValueOf(p, *gapRow) : 2.0;
    int member[3] = {0, 0, 0};
    for (int s = 0; s < 3; ++s)
    {
        const Row* r = FindRow(Fmt("Cluster%d", s + 1));
        member[s] = r ? std::max(0, std::min(2, static_cast<int>(ValueOf(p, *r)))) : 0;
    }
    for (int s = 0; s < 3; ++s)
    {
        const int c = member[s];
        int count = 0, rank = 0;
        for (int o = 0; o < 3; ++o)
            if (member[o] == c)
            {
                if (o < s)
                    ++rank;
                ++count;
            }
        const Row* pr = FindRow(placeKey[c]);
        const Row* dr = FindRow(distKey[c]);
        const int place = pr ? std::max(0, std::min(4, static_cast<int>(ValueOf(p, *pr)))) : 0;
        const double dist = dr ? ValueOf(p, *dr) : 8.0;
        const float dx = kDir[place][0], dy = kDir[place][1];
        const float px = dy, py = -dx; // (perpendicular: side by side ahead / behind, stacked on a flank)
        const float offset = static_cast<float>((rank - (count - 1) * 0.5) * gap);
        slots[s][0] = static_cast<float>(dx * dist) + px * offset;
        slots[s][1] = static_cast<float>(dy * dist) + py * offset;
    }
    return true;
}

} // namespace bpai::behaviour
