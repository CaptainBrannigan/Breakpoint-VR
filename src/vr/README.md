# VR hands layer (prototype, 2026-11-17)

Weapon grip, aim, holsters and the button layout for the Breakpoint VR mod. Plain C++17 with no game code in it:
the game side implements `IGameAdapter` (`game_adapter.h`). Tested standalone against a fake game:

```powershell
& "C:\Dev\VR Mod\Breakpoint\Files\src\tests\build_tests.ps1"      # add -v for the log lines
```

The tests cover one-hand and two-hand aim, a pistol's dual grip, the barrel fallback, sliding onto the grip,
left-handed play (including the mirrored calibration), holster assignment, holster grabs, the layout flip and the
SteamVR pose conversion. 53 checks pass. Nothing has run in the game yet.

## Files

| File | What |
|---|---|
| `bp_math.h` | Vectors, quaternions, poses; `PoseFromOpenVR` (SteamVR space → rig space) |
| `game_adapter.h` | `IGameAdapter`, controller state, equip slots, item kinds |
| `weapon_grip.h/.cpp` | Socket search and cache, `GripSolver` (grip, secondary grip, aim) |
| `holsters.h/.cpp` | Holster zones, body frame, auto-assignment of equip slots |
| `control_layout.h/.cpp` | Role-based button layout and the handedness flip |
| `hands_controller.h/.cpp` | Per-frame logic that ties them together |

**Rig space:** right-handed metres with Anvil's axes: +X right, +Y forward, +Z up. Weapon-local and hand-local frames
use the same axes, with +Y along the barrel.

## How it works

### Primary grip
- The weapon hand's grip pose times `handCalibration` gives the pistol-grip frame. The left hand uses the mirror of
  the calibration.
- The weapon is placed so that its primary socket sits in that frame. A left-handed grip moves the hand frame, never
  the gun, so the gun is never mirrored.
- The primary socket is the first of these that exists:
  - character bone `Prop_RightHand`, `Ik_RightHand`, or `RightHandEffector`, each measured in the weapon's frame;
  - otherwise the weapon's origin.

### Secondary grip
- The off hand's grip press attaches it when it's within `secondaryGrabRadius` (10 cm) of the secondary socket.
- The secondary socket is the first of these that exists:
  - character bone `Ik_LeftHand`, `LeftHandEffector`, or `Prop_LeftHand`;
  - weapon socket `Underbarrel`.
- A weapon with none of these uses the barrel line instead: 5–75 cm along it, within 7 cm of it.
- The hand can also slide onto the grip while holding the grip button.
- It detaches when:
  - the grip button is released;
  - tracking is lost;
  - the hand drifts more than 30 cm.

### Two-hand aim
- The weapon swings about the primary grip so that the line from the primary socket to the secondary socket points
  at the off hand. The smallest rotation is used, so the primary hand keeps the roll.
- The off hand's rotation is ignored: only its position counts.
- The blend in and out takes 80 ms.

### Close sockets
- If the two sockets are less than `minTwoHandSpan` (12 cm) apart, as on pistols, both hands can hold the weapon. The
  off hand's IK target is valid, but the aim uses the primary hand only.

### Aim output
- The aim ray starts at the `Muzzle` weapon socket and runs along its +Y.
- Without a muzzle socket, it starts at `fallbackMuzzleOffset` in the weapon's frame.
- The solver also outputs the weapon pose and the IK targets for both hands.

### Holsters
- Zones are offsets from the head in a body frame that turns with the head only past 40°. Left-handed mirrors the
  whole layout.
- Each zone holds one equip slot. A slot is one of the game's own input actions, for example `selectSidearm`.
- **Auto-assignment.** Whenever the set of available slots changes, each slot goes to the first free zone that
  accepts its kind:
  - long guns over the shoulders;
  - sidearm on the dominant hip;
  - throwables on the chest (`Holster_Chest` is a real character bone) and belt;
  - explosives and gadgets on the belt and thighs.
- Zones the user pins keep their slot.
- A grip press in a zone presses that slot's action. For a weapon, the hand that drew it becomes the primary hand.
  With `holdToKeep`, it only stays there while the grip is held.

### Grip press precedence
1. The off hand on the secondary grip.
2. A holster zone.
3. Sliding onto the secondary grip.

So a gun held over the chest pouch never pulls a grenade out of it.

### Button layout
- Bindings name a role (weapon hand or off hand), not a controller.
- `LayoutFlip` chooses which controller plays the weapon hand:
  - `Off`: always the right controller;
  - `FollowHandedness`: the `leftHanded` setting;
  - `FollowGrip`: whichever hand holds the weapon now.
- A flip waits until no button is held, so a press never changes hands mid-hold.
- `flipSticks` moves the move and look sticks with the buttons.
- The grip buttons are not in the layout: they belong to holsters and the secondary grip.

## Still to do on the game side
- **`GetActiveWeapon`:** the held weapon's entity or item id and name. Not traced yet.
- **`QuerySocket`:**
  - Character bones must be read relative to the weapon in the game's own animated pose, before the VR layer moves
    any bone. It's the same method as MOHW's socket log.
  - It's unconfirmed whether Breakpoint weapons expose `Muzzle` / `Underbarrel` as sockets. Those names exist in
    GRB.exe as weapon-part and attachment names.
  - The muzzle socket's axes may need converting to +Y forward.
- **`ListEquipSlots`:** for now `DefaultEquipSlots()` assumes every slot is filled. Reading the inventory, so empty
  slots drop out, is what makes the holster assignment fully automatic.
- **`PressAction`:** the game's input actions by name. The action ids behind `selectPrimaryWeapon` etc. aren't mapped
  yet; the input manager is at `GRB.exe+5A67238`.
- **Moving every `GripSettings` / `HandsSettings` / zone field into the SteamVR dashboard tab.** No ini-only settings.
- **Left-hand bone mirror for the arm IK** (planned).
- **Tuning the default zone offsets and the hand calibration in the headset.**
