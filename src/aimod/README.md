# GRB AI Tuner

A mod for Ghost Recon Breakpoint (PC, DirectX 11) that lets you change how the AI behaves. It covers your AI
teammates (how fast they spot enemies, how far they engage, how they follow and catch up, orders, cover, revive and
more) and the enemies (how fast they detect you, how long they take to aim, assault, cover, chase and more).

It is a separate mod from Breakpoint VR. It works with or without the VR mod, on a flat screen or in VR:

- **On a flat screen:** press **Ctrl+F10** in the game to open the menu over the game.
- **In VR** (with Breakpoint VR running SteamVR): open the SteamVR dashboard. The menu is its own **AI Tuner** tab
  there.

> **Status of this build (0.4.0, 2026-12-20):** the engine and both menus are complete, and 0.4.0 adds the **Behaviour**
> tab (plain-language rows, profiles, squad clusters; see "The Behaviour tab" below). Record discovery has been
> checked in the game (all 2,256 records of 0.3.0 found; the 240 records 0.4.0 adds are not checked yet); no value's effect has been tried in the game yet. Please report
> what you see (see "Reporting a problem" at the end).

> **Read "If the game crashes" below before you experiment.** Odd values can crash the game, and your settings come
> back at every start. After a crash while the mod's values are in the game, the next start has the master switch
> off (your values are kept; the few exceptions are listed there), and you can always start with everything off.

## How it works, in short

Breakpoint keeps its AI behaviour in data records that it loads from the game files, for example
`DBAIFollowConfig_Teammate` or `DBSoldierAimingModifierConfig_Rifleman`. Ubisoft tunes these same records live from
their servers. The AI Tuner finds them in the game's memory and changes the values you ask for while the game runs.

- **No game file is changed.** Nothing in the game folder is modified apart from the mod's own files. Steam's
  "Verify integrity" isn't needed to remove it.
- **Nothing changes until you turn it on.** The master switch is off by default. While it is off, the mod only reads.
- **Every change can be undone.** The mod remembers the game's original value of everything it changes. Turning the
  master switch off or Reset all puts every original back at once. Quitting the game ends every change by itself: the
  values only ever live in the game's memory.
- **Your settings stay.** The master switch and your values are saved and applied again at the next start (about 3
  seconds after the game has loaded its data).

## Install

1. Find your game folder. On Steam: right-click Ghost Recon Breakpoint > Manage > Browse local files. It contains
   `GRB.exe`.
2. Copy `version.dll` into that folder, next to `GRB.exe`.
3. Start the game as usual. The game must run in **DirectX 11** for the in-game menu (the SteamVR tab works either way
   when the VR mod runs).

The mod writes `bpai.log` in the game folder. Its first lines say whether it started and how many AI records it found.

**If you already have a `version.dll` in the game folder** (another mod, for example a plugin loader), don't
overwrite it. Rename this mod's file to `bpai.dll` or `bpai.asi` and load it with that loader instead.

## Uninstall

Delete `version.dll` from the game folder. You can also delete the mod's other files there: `bpai_settings.ini`,
`bpai.log`, `bpai_prev.log`, `bpai_configs.txt` and `bpai_session.lock` (if it is there). Nothing else needs undoing,
because the mod never changes game files.

## Opening the menu

- **Flat screen:** **Ctrl+F10** opens and closes the menu (you can change the key on the Options page). Wait a few
  seconds after the game's window first appears; the menu is ready once the game shows its first frames. **Esc** or the
  **X** in the corner also closes it. While the menu is open, the game gets no mouse or keyboard input, so your camera
  doesn't turn and your weapon doesn't fire. Opening the game's own pause menu first is a good habit.
- **VR:** open the SteamVR dashboard and pick the **AI Tuner** tab. Point and click with the controller; the thumbstick
  scrolls the list under the pointer. While the tab is there, the flat menu stays hidden (the tab is the menu). If the
  tab is off (Options, set from the flat menu) or couldn't be made, the hotkey opens the flat menu instead: it is drawn
  into the game image, so it is readable when Breakpoint VR shows the game on its flat screen (for example in the
  game's own menus). The tab can't switch itself off, so the menu is never lost in VR.
- **Quitting SteamVR while the game runs:** fine with a current Breakpoint VR. It shares a SteamVR lock with the tab:
  before it starts or shuts down SteamVR, the VR mod waits for the tab to finish what it is sending to SteamVR, and the
  tab goes away with SteamVR's session. The VR mod waits at most 2 seconds, then goes ahead anyway (its log then says
  "SteamVR session lock: not taken within 2 s"). The tab's SteamVR calls normally take a tiny fraction of that, so
  this only matters if SteamVR itself hangs; if you ever see that line, tell us. With an older Breakpoint VR build that
  doesn't have this lock (the Options page and `bpai.log` say so), quit the game first: a tab call in flight at the
  very moment that VR mod shuts SteamVR down can't be ruled out completely.

### Moving around the menu

| With | How |
|---|---|
| Mouse | Click buttons, drag sliders and scroll bars, wheel scrolls the list under the pointer. |
| Keyboard | Up / Down or Tab move, Left / Right change the selected item (hold Ctrl for bigger steps), Enter selects, Delete puts an item back to the game's value, Page Up / Down scroll, Ctrl+Tab or 1-7 switch pages, Esc closes. |
| Controller (turn on in Options) | D-pad or left stick move and change, A selects, B closes, X puts back, LB / RB switch pages, the triggers change in big steps, the right stick scrolls. The game still sees the controller while the menu is open. |

The bottom line of the menu always explains the item under the pointer (or the selected one).

## The pages

### Main

- **AI changes: ON / OFF** (top right, and "Apply my AI changes"): the master switch. Off means the game's own AI and
  nothing written. On means your sliders and single values are applied. Turning it off puts everything back at once.
- **Group sliders:** quick multipliers, 1 = the game's value. Drag the slider, or use - / +. The button at the right end
  puts it back to 1.

| Slider | Changes | Range |
|---|---|---|
| Teammate detection speed | The seconds your teammates' detection gauge takes to fill: the y values of the game's `Teammate_DetectionSpeed` curve (0.1 s in the game's data), which every fill-time slot of the teammates' visual detection uses. 2 = half the time, 0.5 = twice the time. | 0.25 - 4 |
| Teammate targeting range | `MaxTargetingRange` of the teammates' target config: how far away they pick targets. | 0.25 - 4 |
| Teammate catch-up distance (experimental) | `TeleportDistance` of `DBAIFollowConfig_Teammate` (15 in the game's data). Our guess: how far a teammate may fall behind before the game moves it to you. | 0.25 - 4 |
| Enemy detection speed | The seconds the enemies' detection gauge takes to fill: the y values of the `MinTimeToFill` / `MaxTimeToFill` curves (and their out-of-screen pair) of every enemy soldier's visual detection, for example `MinimumTimeToFill_Idle_GXPU` (0.45 s up close to 2.5 s far away). 2 = half the time, 0.5 = twice the time. Curves the soldiers share with drones or civilians change for them too. | 0.25 - 4 |
| Enemy close detection range (experimental) | `CloseRange` of the enemy soldiers' visual detection. Our guess: the distance within which they spot you at once. | 0.25 - 4 |
| Enemy aim time (experimental) | `InitialTimeMin` / `InitialTimeMax` of the enemies' aiming modifier. Not known yet whether this is a delay before they fire or an accuracy ramp. Riflemen have `InitialTimeMin` 0 in the game's data, so for them only the upper end stretches. | 0.1 - 4 |

None of the sliders has been tried in the game yet. **(experimental)** marks the ones whose effect is our guess; the
others act on values the game's own data names (`MinTimeToFill`, `MaxTargetingRange`...). Please report what you
notice. A slider skips any record or curve that teammates and enemies share, so a teammate slider never changes
enemies (and the other way round). The detection gauge thresholds (`SuspiciousThreshold`, `AlertedThreshold`) are not
a slider any more: they look like gates on the gauge rather than speeds (101 for every enemy stage in the game's data).
You can still set them as single values on the record pages.

- **Write AI configs:** writes every AI record and every value to `bpai_configs.txt` in the game folder. Use it to see
  what a record holds, or to report what you found.
- **Reset all:** every slider back to 1, every single value cleared and the Behaviour profile "Game default" in effect (your
  saved profiles are kept), so the game's own values come back. Click it
  twice: the first click asks you to confirm. The master switch stays as it is.
- **Safe start:** when the mod turned the master switch off because the last session ended while its values were in
  the game without the game closing normally (a crash), the Main page says so at the top (see "If the game crashes").

### Behaviour (new in 0.4.0)

The tab for tuning the AI in plain terms. Every row says what it changes in the game ("Enemy sight range", "Spacing in
combat", "Cleared hot: bring teammates back when farther than"). Under the name, a line shows the effect at the current
value, in game units: for example "x1.50 = sees you at 68 m instead of 45 m (idle, straight ahead)". Point at a row (or
select it with the keyboard / controller) and the bottom line explains it, followed by "Details:" with the game data it
writes. The data names appear only there and in `bpai.log`.

**How the values work**

- **Sliders:** 1 = the game's value, x2 = twice, x0.5 = half. For times the row says which way it goes: "Enemy
  detection speed x2" = the gauge fills in half the time.
- **Umbrella rows:** the first row of a group, for example "Enemy perception (all senses)", multiplies every indented
  row under it. The game's value x umbrella x row. So perception x1.5 with sight range x2 = sight x3.
- **Distances** (the cleared hot rows) are in metres. At the game's value (the button at the right end) nothing is
  written.
- **Switches** (for example "Enemies never rush you"): OFF = as the game.
- **Precedence:** a single value set on the All fields page wins over a row. A row wins over the Main page's older group
  sliders where both touch the same values.
- **(experimental)** marks rows whose effect is our reading of unnamed data rather than the game's own field names.

**The rows**

| Group | Rows |
|---|---|
| Enemies - Perception | **Enemy perception (all senses)** (umbrella). Under it: sight range (the view-cone distances at every alert stage and on watch posts), detection speed, hearing range (experimental), close-range awareness (experimental). Separate, not under the umbrella: field of view (how wide the view cone is, capped at 180 degrees each side). |
| Enemies - Reaction & aim | **Enemy reaction & aim (all)** (umbrella). Under it: aim speed (experimental), reaction speed (experimental), engagement range, accuracy (experimental). |
| Enemies - Aggression | **Enemy aggression (all)** (umbrella). Under it: grenade use, eagerness to rush you (experimental), chase distance (experimental). Switches: enemies never rush you / never chase you / never throw grenades. |
| Teammates - Positioning | **Squad spread (all spacing)** (umbrella). Under it: spacing while following, spacing in combat, distance before teammates hurry back, how far they look for cover, distance at which they are brought back to you. **Formation shape:** As the game, Wedge, Line abreast, File, Tight, Squad clusters. |
| Teammates - Squad clusters | See "Squad clusters" below. |
| Teammates - Firepower | **Teammate firepower (all)** (umbrella). Under it: engagement range, spotting speed, grenade use, engage more while following (experimental). |
| Teammates - Revive | How far they come to revive you, revive delay, a switch "Teammates don't revive you". |
| Cleared hot | Bring teammates back when farther than (game 500 m), sprint back when farther than (game 500 m), room around the positions they pick (game 40 m), the order ends at this distance from you (experimental, game 120 m), take cover around you (experimental), keep the following alert level (experimental). |

**Cleared hot "takes off and leaves you behind".** That is how the game builds the Assault order:

- teammates may get 500 m away before the game brings them back (120-200 m when they follow you);
- the distance at which they run or sprint back is 500 m too, so they never hurry back;
- they pick positions around the targets, with 40 m of room, and look for cover around themselves.

The Cleared hot rows pull that in. The "Close support" profile sets them to 40 m / 30 m / 15 m plus cover around you.
Re-issue the order after a change. Some values are copied when an order starts.

#### Profiles

A profile is a complete set of this tab's values, and you can switch between them at any time. The fields the new
profile doesn't change go back to the game's values in the same second.

| Shipped profile | What it does |
|---|---|
| Game default | Nothing changed. It can't be edited: changing a row while it is in effect makes a new profile, "My profile". |
| Close support | Cleared hot pulled in: teammates are brought back beyond 40-60 m, hurry back beyond about 30 m, stay within 15 m of the positions they pick, take cover around you. Combat spacing x0.6, hurry back sooner when following (x0.75). |
| Overwatch / snipers | The game's own cleared hot (teammates go to their positions), engagement range x2 (they pick targets out to 200 m), combat spacing x1.25. |
| Hardcore enemies | Enemy perception x1.5, reaction & aim x1.5, aggression x1.25. |

- **Profile in effect** (top of the tab): < > switches profiles.
- **Copy this profile** makes a copy and puts it in effect, so you can change it freely.
- **Rename** (in-game menu only: type the name, Enter) works on your own profiles; shipped profiles keep their names.
- **Reset to preset** puts an edited shipped profile back to its shipped values (click twice).
- **Delete this profile** removes one of your own (click twice).
- **Key: switch to the next profile** (default **Ctrl+F12**; None = off; "Set by key press" in the in-game menu): in the
  game, with the menu closed, the key switches to the next profile and shows its name at the top of the screen for 2.5
  s. With the menu open the name shows in its bottom line. The game sees the key too.

The profiles are saved in `bpai_settings.ini` as `[Profile: <name>]` sections. Each line is a row's key, value and name,
grouped by the tab's headings. The profile in effect is under `[Behaviour]`.

#### Squad clusters

You can put the three teammates into clusters A, B and C and place each cluster around you: for example "1st and 2nd
teammate = cluster A, ahead of you at 8 m, 2 m apart; 3rd = cluster B, behind you at 10 m (overwatch)". To use it, set
**Formation shape** to "Squad clusters". The line under the Formation shape row shows where each teammate will stand.

What the game allows (static analysis of the game code, 2026-12-20; details in NOTES.md section 12):

- **Teammates are picked by the order they joined your squad, not by name.** The game gives each teammate the formation
  slot of the order it joined in, and keeps it until it leaves and rejoins. The mod can't read the teammates' names, so
  the rows say "1st / 2nd / 3rd teammate to join your squad".
- **The positions are the formation slots.** The mod writes the slot positions of the follow, stealth and combat
  formations. That is plain data, put back like everything else. The game copies the slots into each teammate when an
  order or state changes (a new order, combat starting or ending), so give an order after changing them.
- **Cleared hot uses no slots.** Its formation has none, so the clusters don't apply under it; the Cleared hot rows do.
- **Each cluster can't have its own behaviour profile** (for example assaulters more aggressive than the overwatch
  teammate). The game runs one order and one set of order, follow and formation settings for all teammates; there is no
  per-teammate copy to point elsewhere. A per-teammate position written into each teammate's own memory may be possible
  later, but it needs more reverse engineering and is not in this build.

### Teammates and Enemies

At the top are that side's group sliders. Below is a list of the AI records, grouped by what they do (Follow, Orders,
Detection, Cover, Aiming and so on). Click a group to open it, then click a record to open it. You see the record's
values that have a known name, each with its own controls:

- **-- / - / + / ++** change the value in small or big steps. Switches show **ON / OFF** instead.
- **Reset** puts that one value back to the game's.
- The value shows what the game has now. "(game 15)" is the game's own value when you changed it. "15 -> 20" means
  your value waits for the master switch.

Each value you change becomes a **single value**: it is saved and listed on the Changes page. An open record says how
many config roots use it (teammate / other). A record marked **SHARED** is used by teammates and other soldiers. A
value set there changes both, and the group sliders skip shared records. On the Teammates page, **not used by
teammates** marks a record that only other NPCs use. The escorted allies' autofollow configs (civilians, VIPs) are
under Other, not under Teammates. Records of other missions or modes aren't in memory until the game loads them. "Show
records not loaded right now" lists them anyway.

The **... curves** groups (for example Enemies > Visual detection curves, Teammates > Detection curves) hold the curves
the AI records use, such as the detection gauge's fill times. A curve's points (`pos`: x, y) and their tangent handles
are listed on the All fields page.

### All fields

This page reaches every value of every catalogued record (the AI records, their config roots and the curves they use),
including the many values that have no known name yet (shown as an 8-digit code). A curve's points are its
`17E626E4[n]` rows: `pos[0]` is x, `pos[1]` is y.

> **Careful:** a value with no known name, a count, or a mode (an "enum") can crash the game if it is set to something
> the game doesn't expect. Change one thing at a time, and read "If the game crashes" first.

1. **Left:** pick the section with < >, open a group, and click a record.
2. **Middle:** every field of that record. Lists and groups of fields are indented. Grey rows can't be changed: they
   are links to other records or values the game sets itself.
3. **Right:** the editor. It shows the value in the game now, the game's own value and yours. Set a **New value** by
   typing it (flat menu: click the box, type, press Enter), with the step buttons, with x0.5 / x0.9 / x1.1 / x2, or with
   "game", 0 or 1. Then press **Set**. **Clear my value** puts the game's value back. A typed text that isn't a number
   is shown in red and **Set** does nothing until you type or pick a new value. While you type, the menu hotkey types
   its character instead of closing the menu.

### Changes

Every single value you have set, with its state: applied, waiting for the master switch, or a problem such as "record
not loaded". **Edit** opens it on the All fields page, **Clear** removes it, and **Clear all single values** removes all
of them (click twice). The group sliders that aren't at 1 are listed below.

If the game writes a value again (a data reload, Ubisoft's live tuning), the mod writes yours back. If the game does
that 3 times within 30 seconds, the mod stops: the value shows **the game keeps resetting it (not applied)**, the
game's value stays, and the mod tries again only when you set a different value.

### Options

| Option | What it does | In bpai_settings.ini |
|---|---|---|
| Open / close the menu | The hotkey. < > picks a common one; "Set by key press" takes the next key you press (with Ctrl / Shift / Alt). Default Ctrl+F10. | `Hotkey=Ctrl+F10` |
| Menu size | Size of the in-game menu (100% = 1200 x 760 at 1080p). It never grows past the game window. | `MenuScale=1` |
| Controller navigation | Use a controller in the in-game menu too. | `MenuGamepad=0` |
| Keep mouse and keyboard away from the game | While the menu is open, the game gets no mouse or keyboard. Turn it off only if another mod has trouble with it. | `BlockGameInput=1` |
| AI Tuner tab in the SteamVR dashboard | Adds the tab while SteamVR runs in the game. Off: the flat menu (hotkey) is the menu in VR too. Only the flat menu can change it (the tab can't switch itself off). | `VrTab=1` |
| bpai.log detail | Errors only, Normal, or Everything. Normal is enough to report a problem. | `LogLevel=1` |

The Options page also shows whether the in-game menu, the input and the SteamVR tab are working.

## Settings file

`bpai_settings.ini` sits in the game folder. The mod rewrites it whenever you change something in its menu, so you
don't need to edit it. You can edit it by hand while the game is closed. Example:

```
[General]
Enabled=1
Hotkey=Ctrl+F10
LogLevel=1
VrTab=1
MenuScale=1
MenuGamepad=0
BlockGameInput=1

[Scales]
EnemyAimTime=1.5
TeammateDetectionSpeed=2

[Overrides]
0x000001BC67BF6D98:0CCD405F=25 ; DBAIFollowConfig_Teammate.TeleportDistance

[Behaviour]
Profile=Close support
ProfileHotkey=Ctrl+F12

[Profile: Close support]
; -- Teammates - Positioning --
CombatSpacing=0.6 ; Spacing in combat
; -- Cleared hot (the Assault order) --
ClearedHotReturn=40 ; Cleared hot: bring teammates back when farther than
```

A `[Profile: <name>]` section is one Behaviour profile (shipped profiles appear only once you edit them). Its lines are
the rows' keys; the comment after `;` is the row's name. A key no row of this version knows is kept and ignored; values
outside a row's range are kept inside it (`bpai.log` says so).

An `[Overrides]` line is a single value: `<record id>:<field code>=<value>`. The All fields page shows both codes, and
so does `bpai_configs.txt` (at the end of each line, in `[...]`).

`[Scales]` lines are read in any upper / lower case and kept inside the slider's range (for example `EnemyAimTime=10`
becomes 4). A name that isn't a slider of this version is ignored. `bpai.log` lists every line it changed.

## If the game crashes

Your master switch and values are saved, and they come back at the next start. So a value that crashes the game could
crash it again at every start. The mod guards against that, and you can always get out of it:

- **Safe start (automatic).** For as long as any of the mod's values is in the game, the mod keeps a file
  `bpai_session.lock` in the game folder, however long you play. The file goes away only when you quit the game
  normally (its window closes), when you turn the master switch off, or when none of the mod's values is left in the
  game (Reset all, values cleared). So after **a crash while the mod's values are in the game**, however long after
  they went in (for example a value that only matters when a certain AI spawns), the file is still there at the next
  start: the mod then starts with the **master switch off**, keeps your values, and says so at the top of the Main
  page and in `bpai.log`. Turn the switch on again when you are ready, after clearing the value you suspect. Ending
  the game from Task Manager counts as a crash too. The few cases it can't tell apart are listed below the steps.
- **Start with everything off yourself:** with the game closed, set `Enabled=0` in `bpai_settings.ini`. Or open the menu
  in the game's main menu, before you load into the world, and turn the master switch off there.
- **Remove one bad value:** delete its line in the `[Overrides]` section of `bpai_settings.ini` (each line ends with
  the record and field name), or use Clear on the Changes page with the master switch off.
- **Start over:** delete `bpai_settings.ini` (all settings back to the defaults: switch off, no values).
- **Remove the mod:** delete `version.dll`. Putting it back brings your saved settings back too, so use one of the
  above first.

What the safe start can't tell apart (it only knows whether the game's window closed normally):

- **A crash that closes the game window first counts as a normal quit.** That is a crash in the last moments of a
  normal quit, after the window has closed, or a crash where the game's own crash handling closes the window before
  the game ends. The next start then has the switch on.
- **A quit that takes more than 10 seconds after its window has closed counts as a crash.** The next start just has
  the switch off, with your values kept.
- **If the game makes a new window while you play** (some display setting changes may do that), the file is written
  again as soon as the mod's menu finds the new window (or 10 seconds after the old window closed, if the menu can't
  use the new one). A crash in the moment between the old window closing and that counts as a normal quit.
- **Not checked in the game yet: whether Breakpoint closes its window properly when you quit.** If it doesn't, every
  start after a session where the mod's values were in the game is a safe start: the switch is off and the Main page
  says so, even though the game didn't crash. That is the mod being careful, not a crash. You can tell from `bpai.log`:
  after a normal quit its last lines should include "safe start: the game window closed normally".

If a crash still repeats, use the steps above.

## Safety notes

- **Memory only.** The mod changes the AI's values in the game's memory while it runs. Nothing on disk is changed
  apart from the mod's own files.
- **Off by default.** Nothing is changed until you turn the master switch on. Turning it off or Reset all puts every
  original value back; quitting the game ends every change (they live only in its memory).
- **Experiments can crash the game.** Values with no known name, counts and modes (enums) accept any number in the All
  fields page, and the game may not cope with some of them. See "If the game crashes".
- **Put back only where it is still the mod's.** A value is written back only where the record's field still leads to
  the same memory and still holds the mod's value. Anything the game has moved or changed since is left to the game.
- **Single player, PvE.** In co-op the host's game runs the AI, so your changes only matter when you play solo or host.
  AI teammates are a solo feature.
- **Never in Ghost War (PvP).** Don't play PvP with any mod.
- **Game updates.** The mod checks that the game is the version it was made for. After a game update it stays off,
  writes "build check failed" in `bpai.log`, changes nothing, and the menu says so.
- **Odd behaviour?** Turn the master switch off (everything goes back at once), or remove `version.dll`.
- Some values are read by the AI only when a soldier spawns. If a change doesn't seem to do anything, move to another
  area (or fast travel) so new AI spawn, then compare.
- **What the menu hooks.** To draw over the game and to keep your mouse and keyboard from it, the mod hooks Windows'
  own DirectX and DirectInput (the same kind of hooks overlays such as Steam's and the VR mod use). It never changes
  the game's program.

### A file-based alternative

Some AI changes can also be made by editing or replacing the game's data files (as some Nexus mods do). That works
without a mod running, but it **changes game files**: it needs a backup, a game update or "Verify integrity" undoes it,
and a mistake can break the game until the files are restored. The AI Tuner never does that. Everything it changes is
in memory and can be turned off at any moment.

## Files the mod creates (all in the game folder)

| File | What it is |
|---|---|
| `bpai.log` | What the mod did this session: records found or missing, the menus starting, each value changed (old -> new), each value put back. |
| `bpai_prev.log` | The previous session's log. |
| `bpai_settings.ini` | Your settings. |
| `bpai_configs.txt` | The dump: every AI record and value, written when you press Write AI configs. |
| `bpai_session.lock` | Only while the mod's values are in the game; gone after a normal quit, master switch off or Reset all (see "If the game crashes"). |

## Testing the Behaviour tab (short plan)

Play solo, near an outpost, with the master switch ON. After each change, fast travel or move to a new area so fresh AI
spawn, and re-issue teammate orders.

1. **Start.** `bpai.log` should say `records: N of 2496 found` and `behaviour profile: "Game default"`. Open the
   Behaviour tab: each row's right side shows "N value(s) in M record(s)". A row that says "not in memory right now"
   (its records aren't loaded) tells us something; please note which.
2. **Cleared hot (the main fix).** Pick "Close support". The log shows `behaviour (profile "Close support"): Cleared hot:
   bring teammates back when farther than = 40 m: ...` and `set DBLeaderOrderSettings_Assault_Fight.4040BA46 500 -> 40
   (behaviour ClearedHotReturn)`.
   - Order cleared hot near enemies and stand still.
   - Do teammates stay within about 40-60 m and come back sooner than with "Game default"?
   - Watch for `changed by the game` / `game keeps resetting it` on those lines.
3. **Squad clusters.** Set Formation shape to "Squad clusters" (defaults: 1st + 2nd ahead at 8 m, 3rd behind at 10 m).
   Give a Regroup order, then walk.
   - Do two teammates walk side by side ahead of you and one behind?
   - Try "File" and "Tight" too, to confirm the slots apply at all.
4. **Enemies.** Set Enemy sight range x0.5. An idle guard straight ahead at 30 m should not start a detection gauge; at
   15 m it should. Then sight range back to 1 and Enemy perception x2: the line under sight range reads "x2.00 (with the
   umbrella's x2.00) = sees you at 90 m instead of 45 m ...".
5. **Profile key.** Press Ctrl+F12 with the menu closed: the profile's name shows at the top for 2.5 s, and the log
   says `behaviour profile: "A" -> "B"`.
6. **Back to the game.** Pick "Game default": the log shows `restored ...` lines and `... back to the game's values`.
   Master switch off: `restore (master switch off): N of N put back`.

## Reporting a problem

Send `bpai.log` (and `bpai_prev.log` if the game crashed), and say what you did. If the in-game menu doesn't open, the
Options page and the lines starting with "menu:" in `bpai.log` tell why. For example, the game may not be running in
DirectX 11, or the AI Tuner tab is in the SteamVR dashboard, in which case use the tab.
