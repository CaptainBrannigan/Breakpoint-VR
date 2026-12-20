#pragma once
// GRB AI Tuner -- the engine's API for the menus (the in-game overlay and the SteamVR dashboard tab).
//
// Every function is thread-safe (one engine lock; the worker holds it only for its short apply pass). Nothing here
// calls into GRB.exe: records are found by reading the game's id tables as data, and the only writes are to the AI
// data objects on the heap, and only while the master switch is on. Every value the mod changes is remembered with its
// original and put back when the master switch goes off, on ResetAll and on Stop -- only where the record's field path
// still leads to the same address and the field still holds the mod's value. At process exit nothing is done: the values
// live only in the game's memory and go with it.
//
// Terms
//  - record: one AI data object of the game (DB record), e.g. DBAIFollowConfig_Teammate, by its 64-bit object id.
//  - field path: "HASH", "HASH[i]" (array element / vector component) or "HASH[i].HASH" (a field of an embedded
//    struct); HASH = the 8-hex-digit CRC32 property hash. PathLabel() turns it into names where they are known.
//  - override: {record id, field path, value} set by the user; applied about once a second while the master switch is
//    on (re-applied if the game or Ubisoft's live tuning writes the field again).
//  - scale: a group multiplier on clearly identified fields (e.g. enemy aim time) or on the y values of curves (the
//    detection speeds: the visual detection configs' fill-time curves); 1 = the game's values. A record or curve used
//    by both teammates and enemies ("shared") is skipped by scales.
//  - safe start: bpai_session.lock in the game folder exists for as long as any value of the mod's is in the game (from
//    the first write); it goes only when nothing of the mod's is left in the game (master switch off, ResetAll, Stop,
//    values cleared) and on a clean close of the game window (NoteCleanExit; back at once when the game makes a new
//    window: NoteGameWindow). Still there at the next start = the last session ended while values were in the game
//    without that clean close (a crash?): the engine starts with the master switch off, the values kept (SafeStartNote()
//    says so).

#include <cstdint>
#include <string>
#include <vector>

namespace bpai::api {

const char* Version();

// ---- lifecycle (automatic: the DLL starts the engine on its own thread at load) ----
void Start();
void Stop(); // puts every original back and stops the worker

// ---- status ----
enum class State
{
    Starting,       // checking the host and the game build
    WrongHost,      // not GRB.exe: inactive
    Duplicate,      // another copy of the mod already runs in this process: this one is inactive
    WrongBuild,     // not the analysed GRB.exe build: inactive, nothing is ever written
    WaitingForGame, // the game's data isn't loaded yet
    Ready,
};
State GetState();
std::string StatusText();  // one line for a menu header
uint64_t ChangeCounter();  // increases whenever something a menu shows has changed (redraw when it differs)

// ---- master switch (off by default) ----
bool Enabled();
void SetEnabled(bool on); // off: every changed value goes back at once
// Non-empty when this start has the master switch off for safety (the last session ended while AI Tuner values were in
// the game, without a clean close of the game window); cleared when the switch is turned on again.
std::string SafeStartNote();
// The game window closed normally (WM_DESTROY of the window the in-game menu subclassed, from that window's thread):
// bpai_session.lock is removed, so a normal quit is no crash at the next start. The values stay in the game; the marker
// is written again when the game makes a new window (NoteGameWindow), or, when the menu never takes one, if the engine
// still runs with values in the game 10 s later.
void NoteCleanExit();
// The in-game menu took a game window (input::Subclass, on the menu's thread). After a clean-close note with values
// still in the game, the game lives on in a new window: bpai_session.lock is written again at once. Otherwise nothing.
void NoteGameWindow();

// ---- catalogue ----
int SectionCount();               // "Teammates", "Enemies", "Drones and vehicles", "Animals", "Other"
const char* SectionName(int index);
struct RecordInfo
{
    int index = -1;
    uint64_t id = 0;
    uint32_t classHash = 0;
    std::string className;   // CRC32 name or hash
    const char* name = "";   // record name, e.g. "DBAIFollowConfig_Teammate"
    const char* section = "";
    const char* group = "";  // e.g. "Follow", "Orders", "Visual detection"
    bool found = false;      // located in the game's memory and validated
    uintptr_t address = 0;
    bool idChecked = false;  // the game's own object -> id mapping confirmed the id
    int teammateUsers = 0;   // config roots referencing it (live when usersLive, else from the shipped data)
    int otherUsers = 0;
    bool usersLive = false;
    bool shared = false;     // used by teammates AND other NPCs: a change affects both
    int overrides = 0;       // user overrides on this record
    int changed = 0;         // values the mod has written on it right now
};
int RecordCount();
bool GetRecord(int index, RecordInfo* out);
int FindRecord(uint64_t id); // index or -1

// ---- fields of one record ----
struct FieldInfo
{
    std::string path;        // field path (see above)
    std::string label;       // the path with names where known, e.g. "SuspiciousThreshold[3]"
    int depth = 0;           // nesting for indentation (array elements / struct members)
    uint8_t kind = 0;        // reflection kind (see reflect.h)
    const char* kindName = "";
    bool isValue = false;    // a number / bool row (else a header, reference or unsupported row)
    bool editable = false;   // can take an override
    uint32_t count = 0;      // arrays: element count
    uint32_t offset = 0;     // from the record's start (0xFFFFFFFF: outside it, through a pointer)
    double value = 0.0;      // current value (value rows)
    std::string text;        // current value as text, or a description for other rows
    bool hasOverride = false;
    double overrideValue = 0.0;
    bool changed = false;    // the mod has written this field right now (not when the game keeps resetting it)
    double original = 0.0;   // the game's value when changed
    std::string note;        // e.g. "set through a setter (read-only)", "the game keeps resetting it: ..."
};
bool GetFields(uint64_t id, std::vector<FieldInfo>* out, std::string* error);
bool ReadField(uint64_t id, const std::string& path, double* value, std::string* error);

// ---- per-field overrides (saved to bpai_settings.ini) ----
bool SetOverride(uint64_t id, const std::string& path, double value, std::string* error);
bool ClearOverride(uint64_t id, const std::string& path);
void ClearAllOverrides();
struct OverrideInfo
{
    uint64_t id = 0;
    std::string path, label, recordName;
    double value = 0.0;
    bool applied = false;    // written to the game right now
    std::string state;       // "applied", "master switch off", "record not loaded", "field not found",
                             // "the game keeps resetting it (not applied)", ...
};
std::vector<OverrideInfo> GetOverrides();

// ---- group scales (saved to bpai_settings.ini) ----
struct ScaleInfo
{
    const char* key = "";    // ini key, e.g. "EnemyAimTime"
    const char* label = "";
    const char* section = "";
    const char* help = "";
    double value = 1.0, minValue = 0.0, maxValue = 0.0, step = 0.05;
    int targets = 0;         // records (or curves) it changes (found, not shared)
    int skippedShared = 0;   // matching records / curves skipped because teammates and enemies share them
    std::string note;
};
int ScaleCount();
bool GetScale(int index, ScaleInfo* out);
bool SetScale(const char* key, double value); // clamped to the scale's range; 1 = the game's values

// Every override and scale back to the game's values (the master switch stays as it is).
void ResetAll();

// ---- dump: bpai_configs.txt next to the game exe (every catalogued record, every field, current / original) ----
void RequestDump();          // done on the engine's thread (a few hundred ms); DumpNote() tells when it's written
std::string DumpNote();
bool WriteDump(std::string* path, std::string* note); // the same, on the calling thread (not from the render thread)

// ---- menu settings (saved to bpai_settings.ini) ----
std::string Hotkey();                        // e.g. "Ctrl+F10"
bool SetHotkey(const std::string& text);     // false if not understood
void HotkeyKey(unsigned* vk, unsigned* mods); // mods: 1 Ctrl, 2 Shift, 4 Alt
int LogLevel();                              // 0 errors, 1 events, 2 detail
void SetLogLevel(int level);
bool VrTab();
void SetVrTab(bool on);
double MenuScale();                          // in-game menu size, settings::kMenuScaleMin..kMenuScaleMax
void SetMenuScale(double scale);             // clamped
bool MenuGamepad();                          // in-game menu: controller navigation
void SetMenuGamepad(bool on);
bool BlockGameInput();                       // in-game menu: the game gets no mouse / keyboard while it is open
void SetBlockGameInput(bool on);

// ---- the Behaviour tab (2026-12-20): plain-language rows in named profiles (behaviour.h) ----
struct BehaviourRow
{
    std::string key, label, heading, parent; // parent: the umbrella row's key ("" = none)
    int type = 0;                            // 0 umbrella, 1 factor, 2 distance (metres), 3 switch, 4 choice
    bool experimental = false;
    bool isDiv = false;                      // a factor on a time (x2 = twice as fast)
    double value = 1.0, minValue = 0.0, maxValue = 1.0, step = 0.05, defaultValue = 1.0;
    std::string valueText;                   // "x1.50", "40 m", "ON", a choice's name
    std::string effectText;                  // e.g. "x1.50 = sees you at 68 m instead of 45 m (idle, straight ahead)"
    std::string description, details;       // the effect in a line; the records / fields it writes
    std::vector<std::string> choices;
    bool known = false;                      // counts below are from the game's data in memory
    int records = 0, values = 0, active = 0, skippedShared = 0;
};
int BehaviourRowCount();
bool GetBehaviourRow(int index, BehaviourRow* out);
// Sets a row in the profile in effect. A shipped profile becomes the user's edited copy under its name ("Game default"
// is never edited: a copy named "My profile" is made and switched to). note: what was done, for the menu.
bool SetBehaviourValue(const std::string& key, double value, std::string* note);
std::vector<std::string> ProfileNames(); // the shipped profiles first, then the user's own
std::string ActiveProfile();
bool SetActiveProfile(const std::string& name);
std::string CycleProfile(int dir);       // the next (+1) / previous (-1) profile; returns its name
bool ProfileIsPreset(const std::string& name);
bool ProfileEdited(const std::string& name); // a shipped profile the user changed
bool CopyProfile(const std::string& from, std::string* newName); // the copy becomes the profile in effect
bool RenameProfile(const std::string& from, const std::string& to, std::string* error); // the user's own profiles only
// A shipped profile: back to its shipped values. One of the user's own: deleted ("Game default" in effect if it was).
bool ResetProfile(const std::string& name, std::string* note);
std::string ProfileHotkey();                 // "Ctrl+F12", or "None"
bool SetProfileHotkey(const std::string& text);

// ---- names ----
std::string NameOfHash(uint32_t hash); // CRC32 name or "HHHHHHHH"
std::string PathLabel(const std::string& path);

} // namespace bpai::api
