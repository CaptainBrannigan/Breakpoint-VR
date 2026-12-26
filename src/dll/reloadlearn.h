#pragma once
// RELOAD LEARN (2026-12-24, v0.1; game.cpp RELOAD LEARN / ReloadLearnFrame; FUNCTION_MAP "Learn this gun's reload"; user: "I would
// like to do this [the game's own sound events] ... Can you view the data of reload animations, to see if they have some sort of
// system for playing sounds themselves, or even seeing what gun bones are modified and how so we can create a default profile for
// each without making them generic? We could even use the magazine transforms as our 'automatic slide into magwell'").
// This file holds three things game.cpp's recorder uses:
//  1. THE LEARNT PROFILES: bpvr_reload_profiles.txt next to the DLL, one block per weapon key (the weapon profiles' W<key>),
//     human-readable, loaded once at the first use, rewritten whole (on a worker thread) after each learn.
//  2. THE ANIMATION EVENT QUEUE READER (reads only; analysis\reloadanim_findings.txt): the game's clips post their sounds through
//     Kino clip event tracks; crossed events are queued on the animation component (vtable GRB.exe+4646620) at comp+0x130 (event
//     pointers at +0x00, count u16 at +0x0A), dispatched and cleared by the component's slot +0x278 (GRB.exe+ACF050). An Audio
//     event (vtable GRB.exe+46CAE48) holds its data at +0x08, the Wwise event id = u32 [data+0x30], a delay (s) at +0x18. Read
//     only while a recording runs; where in the frame the queue still holds them is unverified, so it is read at every stage of
//     ours (the player's / gun's animation stages, the frame callback) and each site's count is logged.
//  3. THE GAME'S OWN 2D SOUND (the ONE new game call, approved by the user 2026-12-24): GRB.exe+10E3B00(desc), a 2D play on the
//     sound manager's global emitter; desc = a zeroed 0x20-byte block in mod memory with only the u32 at +0x10 = the Wwise event
//     id. Made only on the GAME thread from stereo.cpp's frame callback (GameCalls, after FrameUpdate, no lock of ours held, never
//     the Present path), inside SEH, after its first 32 bytes are checked against the analysed build (Scylla\GRB_dump.exe); a
//     mismatch or a fault turns the game's sounds off for the session (logged) and the mechanism sounds fall back to the WAVs.
//     Other threads only queue ids (QueueGameSound).

#include <cstdint>

namespace bpvr::reloadlearn {

constexpr int kPathSamples = 16; // the magazine's last cm before the seat, sampled at insertion fraction i / 15
constexpr int kMaxSounds = 24;
// The mechanical moments a learnt sound is mapped to: the RELOAD MECHANICS sound names (mechsound.h's events).
constexpr int kMoments = 10;
inline const char* const kMomentNames[kMoments] = {"mag_out",      "mag_in",     "handle_back", "handle_forward", "bolt_release",
                                                   "bolt_lock",    "cover_open", "cover_close", "belt_grab",      "belt_place"};
int MomentIndex(const char* name); // -1 = not a moment

struct Sound
{
    int moment = -1;  // kMomentNames index, -1 = not mapped (kept by its time)
    uint32_t id = 0;  // Wwise event id
    float t = 0.0f;   // s from the reload's start (crossed + the event's delay)
};

// One gun's learnt reload. Distances in cm in the gun's frame (x right, y forward along the barrel, z up); times in s from the
// reload's start, -1 = not seen.
struct Profile
{
    unsigned key = 0;
    char when[24] = "";
    char kind[24] = "";
    // (2026-12-25, AUTOMATIC LEARNING) learnt from a reload on an EMPTY gun (no rounds at its start): the authoritative one -- the
    // gun is never learnt again on its own, and its reload animation is never let through. A partial reload's profile stands only
    // until the gun's first empty reload.
    bool emptyReload = false;
    float lengthS = 0.0f;
    float handleTravelCm = 0.0f, handleBackS = -1.0f, handleForwardS = -1.0f;
    bool pullIsCarrier = false; // the handle didn't move: the carrier (a pistol's slide) was the part racked
    float carrierTravelCm = 0.0f, carrierLockCm = 0.0f, boltReleaseS = -1.0f;
    float coverMaxDeg = 0.0f, coverOpenS = -1.0f, coverCloseS = -1.0f;
    float magOutS = -1.0f, magSeatS = -1.0f;
    float beltGrabS = -1.0f, beltPlaceS = -1.0f;
    // THE MAGAZINE'S PATH into the seat (0 = none learnt): pathN samples at insertion fraction i / (pathN - 1) (0 = pathFromCm
    // from the seat, 1 = seated). Each: position (m, the gun's axes, from the seated magazine), rotation (x y z w; the gun-frame
    // turn applied on the seated rotation -- the AK rock-in shows here).
    int pathN = 0;
    float pathFromCm = 0.0f;
    float path[kPathSamples][7] = {};
    int soundN = 0;
    Sound sounds[kMaxSounds];
};

// THE PROFILES.
void EnsureLoaded();                        // bpvr_reload_profiles.txt read once (any thread; cheap after)
bool Get(unsigned key, Profile* out);       // the learnt profile of this weapon key
unsigned Generation();                      // bumped by every Put (game.cpp's per-gun cache)
void Put(const Profile& p);                 // stored and the file rewritten (a worker thread)
uint32_t SoundFor(const Profile& p, const char* moment); // the learnt Wwise id for that moment, 0 none
// (2026-12-25) Another learnt gun's sound for the moment -- one of the same kind first ("AK", "belt-fed", ...), else any; 0 none.
// For a step this gun's own learning didn't hear (an AK reloaded with rounds left never racks its handle).
uint32_t SoundForAny(const char* moment, const char* kind, unsigned exceptKey, unsigned* fromKey);
void WriteTextAsync(const char* fileName, const char* text); // a file next to the DLL, written by a worker thread

// THE EVENT QUEUE (while recording).
double Seconds(); // QPC seconds (the recorder's clock)
bool Recording(); // one relaxed atomic load
void BeginEvents();
void EndEvents(); // stops the reads and logs each site's counts
enum Site
{
    kSitePlayerStage = 0, // HookedPoint: the player's animation component, after one of its stages
    kSiteGunStage = 1,    // HookedPoint: the gun's animation component (the player's vtable copy)
    kSitePlayerFrame = 2, // IkFrame (the frame callback): the player's component
    kSiteGunFrame = 3,    // IkFrame: the gun entity's component
    kSites = 4,
};
// The component's queue read now (comp = an animation component of class GRB.exe+4646620); stage = the edit point (-1 none).
void SampleQueue(uintptr_t comp, int site, int stage);
struct EventRec
{
    double t = 0.0;       // Seconds() when first seen
    uintptr_t ev = 0;     // the event object (the clip's)
    int cls = 0;          // 1 Audio (A, GRB.exe+46CAE48), 2 sound B (46CAF10), 3 sound C (46CAFD8)
    uint32_t id = 0;      // Audio: [data+0x30]; else 0
    float delay = 0.0f;   // [event+0x18] s
    bool condition = false; // [event+0x10] set
    int site = 0;
    int stage = -1;
};
int TakeEvents(EventRec* out, int max); // the recorded events (after EndEvents)

// THE GAME'S OWN SOUND.
bool GameSoundsUsable();                       // the call's bytes match the analysed build and it hasn't faulted
bool QueueGameSound(uint32_t id, const char* why); // false = not usable (play the WAV instead)
void GameCalls();                              // stereo.cpp's frame callback only (the game thread, no lock of ours held)

} // namespace bpvr::reloadlearn
