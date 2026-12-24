#pragma once
// VR HUD DATA SOURCES (2026-12-16; vrhud.h): the game-thread half of the VR HUD -- reads the game (READ ONLY: game.h
// Read / ReadBytes, SEH-safe; the only game calls are the capacity getter GRB.exe+214A890 and the weapon data getter
// GRB.exe+2147170 -- rate-limited, SEH-guarded, made by GameCalls OUTSIDE every lock of ours (not stereo's g_stateMutex, not
// g_ikMutex), never from the Present thread, off for the session after the first fault), builds a vrhud::Snapshot (OpenVR
// axes) and publishes it. No IVROverlay calls, no GDI. The ammo counters are never written.
//
// THE SOURCES (hudsrc.cpp):
//  - PROMPTS (third pass 2026-12-16, user: "Every button prompt should appear"): four sources, merged in this order, up to 3 a
//    hand -- the HUD data store's property 0x41 (the player-state prompts the game's own widget draws: focus, traversal), the
//    "asked" bitmap [GRB.exe+5A67238]+0x688 filtered by the hint table's context 0x28 and a per-context-set baseline (world
//    interactions: loot, pick up, carry, vehicle), the fixed id table (kPromptIds) and property 0x40 (the control legend:
//    turret / seat). The button from the game's own binding (PadForAction, checked against the known ids at runtime; the table
//    otherwise), the verb from the game's loc tables (read only), the physical hand by vrinput::PadButtonHand. Read lock-free and
//    validated; no game call.
//  - AMMO: the weapon item's obfuscated counters decoded as GRB.exe+1A52020 does (slot 0: magazine item+0x1E8, chamber
//    item+0x198), each read twice and kept only when both agree and lie in 0..999; the reserve from the weapon component's
//    slot record that matches the item; the capacity (a new magazine: min(capacity - chamber, reserve)); "+1" for bolt /
//    pump guns (weapon data +0x250) with a round in the chamber.
//  - COMPASS: the HUD marker manager [GRB.exe+5B5D700] scanned lock-free every 100 ms (every validation of the research's
//    corrections), the mode's Auto, or a marker picked by the watch's swipe / Next / Previous (2026-12-17: a cycle of [Auto,
//    marker 1..n] in every mode), the target re-validated through the list each frame, placed in SteamVR tracking space with
//    stereo::WorldToTracking (north = world +Y).
//  - WRIST SCREEN (2026-12-16, WristFrame): the Weapon / Status / Markers pages' data (vrhud.h Snapshot weapon / status /
//    markers), each while its page is on -- AmmoFrame's state, game.cpp's atomics (game::WristGameNow), vehicle.h, the compass
//    scan's candidates and the player's weapon component's slot records. No new game call.
//  - DIAGNOSTICS: Prompt watch, Ammo watch (logs), Write marker list (bpvr_markers.txt), Write HUD option rows
//    (bpvr_hud_options.txt: a numbered dump of the HUD manager's 168 option rows, raw and decoded -- Always / Dynamic / Off, the
//    presets -- logged as a decoded diff against the previous dump), (2026-12-16 evening) HUD option watch (log: every 250 ms,
//    menus included, each row's decoded change and the preset's -- read only, to name the rows),
//    Write prompt sources (bpvr_prompt_sources.txt: the hint table, the bindings, the game's text, the lists 0x41 / 0x40),
//    (2026-12-16, wrist screen discovery) Write HUD store (bpvr_hud_store.txt: per property id the holder, V's vtable and bytes)
//    and Write inventory (bpvr_inventory.txt: the item list, categories decoded from the getters' code bytes, strings).

#include <cstdint>

namespace bpvr::hudsrc {

// FireGateFrame (game thread, under g_ikMutex): the gun's weapon item and its weapon component this frame -- stored only
// (atomics + a tick); the reads happen in Frame. 0 = no gun.
void NoteGun(uintptr_t item, uintptr_t comp);
// BLOCK AUTOMATIC RELOAD ON EMPTY (2026-12-20; game.cpp AutoReloadHoldTrigger, any thread -- the XInput poll): the gun NoteGun
// named in the last 150 ms read now (reads only): slot 0's magazine (item +0x1E8) and chamber (+0x198) counts, and the weapon
// component's record of rounds in the gun (+0x42, -1 when it doesn't read). False = no fresh gun or the counts didn't read.
bool HeldGunRounds(int* mag0, int* ch0, int* loaded);
// PISTOL GRIP (2026-12-24; game.cpp PistolGripLog, game thread): the slot of the gun NoteGun named in the last 150 ms -- 0 / 1 / 2
// (Primary / Sidearm / Secondary, LIKELY, unverified), -1 none or stale. Reads only; a logged cross-check, it decides nothing.
int HeldGunSlot();
// ManualReloadFrame (game thread, under g_ikMutex; pure math, a leaf mutex): the magazine for the VR HUD's count. valid; mode
// 0 none, 1 the old magazine pulled out, 2 a new one from the pouch; rel7 = the magazine frame in the off-hand controller's
// frame (x, y, z m + quaternion x, y, z, w; rig axes), magML7 = the magazine frame in the character frame (the same layout).
// The magazine frame: the gun's axes (x right, y toward the muzzle, z up) at the magazine's top (its seat point).
void NoteMagazine(bool valid, int mode, const float rel7[7], const float magML7[7]);
// IkFrame (game thread), after BodySlotsFrame: the World-attach variant of the magazine frame (frameRot = the frame's rotation,
// as BodySlotsFrame takes it) -- into tracking space (stereo::WorldToTrackingRel), never under the leaf lock.
void MagazineWorld(const float frameRot[4]);
// HudScaleFrame (game thread, outside g_ikMutex, under stereo's g_stateMutex; or a FrameUpdate the Present fallback drives):
// the prompt, ammo and marker reads; builds the snapshot and calls vrhud::Publish. It makes NO game call: it only records the
// ammo's call request (atomics), and takes GameCalls' last results. inGame = the in-game HUD up (hudShown, no menu page, no
// back menu).
void Frame(bool stereo, bool inGame);
// stereo.cpp HookSlot10, right after FrameUpdate returned (the game's own frame callback: the game thread, g_stateMutex and
// g_ikMutex free, never the Present path): the capacity / weapon data calls Frame asked for (if any; idle = one atomic
// exchange), their pre-checks, SEH and the session kill switch; the results published (atomics) for the next Frame.
void GameCalls();
// "Write VR HUD report" (vrhud.cpp's Report, any thread): the next Frame logs the game side ("hudsrc report: ...").
void RequestReport();
// COMPASS SWIPE (2026-12-17) -- game.cpp BodySlotsFrame, any thread (an atomic; the game thread's next Frame takes it, on the
// dashboard's Next / Previous path): the gun hand let go of the watch's box: +1 next (a quick grip), -1 previous (a 0.6 s hold).
void SwipeCompass(int delta);

} // namespace bpvr::hudsrc
