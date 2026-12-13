# Breakpoint VR DLL (alpha 3, 2026-12-13)

A `dxgi.dll` proxy for `GRB.exe` (DX11). Nothing in it patches game code (Denuvo): the only hooks are on system DLLs
(Present in `dxgi.dll`, the game's own `xinput1_3.dll`). Game objects are changed only by data writes, by game
functions called directly, and by per-object vtable copies (a data pointer swapped to our copy of the table). Imports
are only `d3d11.dll`, `USER32.dll`, `GDI32.dll` and `KERNEL32.dll`; `openvr_api.dll` is loaded at run time.

```powershell
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\build.ps1"     # -> src\dll\build\dxgi.dll
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\install.ps1"   # copies dxgi.dll + openvr_api.dll into the game folder
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\install.ps1" -Uninstall
```

The log is `bpvr.log` in the game folder. The SteamVR action manifest and the default bindings (`bpvr_*.json`) are
written there too, at connect.

## Visual quality: resolution first

**Render scale is by far the biggest thing for how the game looks in the headset — far more than anti-aliasing,
sharpening or any graphics setting.** Raise it before anything else (left column, Rendering, "Render scale", up to
2.0×; it applies after a game restart and needs window mode 1, see Setup). The defaults use 1.85×.

- **Anti-aliasing can't make up for resolution.** The game's TAA blends each frame with the previous ones. At low
  resolution that only trades jagged edges for blur and a smeared, shimmering image; at high resolution there is
  little left for it to fix and it stays sharp.
- **TAA shimmers when you turn your head.** Turning moves the whole image several pixels a frame, so the TAA throws
  away more of its history and fine detail (grass, wires, fences) flickers; moving sideways barely shifts distant
  things, so it holds there. More pixels per degree is what reduces this.
- **Two views vs alternating eye.** With both eyes rendered every frame the TAA is strong (slightly too soft); with
  alternating eye each eye only gets every other frame, so its AA is weaker. "VR sharpening" (Technical, Game effects)
  takes the softness off, and "VR sharpening limit" keeps it from making grass shimmer.
- Sharpening and AA are fine-tuning. If the image looks soft or crawls, check the render scale first.

## Setup
- **The game's ADS view option must be first person** (not over the shoulder). The ADS features were built and tested
  with first-person ADS only.
- **Defaults** are the author's tested settings, built in (`default_settings.h`, generated from
  `configs/alpha3-2026-12-13/bpvr_settings.ini`): every key, the four view profiles, the weapon, optic and NVG
  profiles. `bpvr_settings.ini` in the game folder is read over them, so a key it lacks keeps the built-in value.
  The default view profile is **First Person Head Bone**.
- **Game graphics baseline** (left column, Rendering, "Apply the game graphics baseline"): writes the author's game
  graphics settings (`configs/defaults-2026-12-10/GRB.ini`) into `Documents\My Games\Ghost Recon Breakpoint\GRB.ini`,
  then restart the game. Graphics only: the whole `[Quality And Performance]` section plus Temporal Injection and Fog
  Blur, and window mode 1 (see below); resolution, VSync, frame limits, FOV, HDR and the monitor are left alone. The
  first press keeps the old file as `GRB.ini.bpvr_backup`. The game seems to save its own settings over GRB.ini on
  exit, so the next launch writes the baseline once more before the game reads the file.
- **Window Borderless(a windowed swap chain) is needed for render scale.** The mod renders larger than the window by
  enlarging a windowed swap chain; in exclusive fullscreen the buffer stays at the real size and render scale does
  nothing. The log's first `Present:` line says `windowed` or `fullscreen`.
- **HDR off (untested):** the mod hands the back buffer to SteamVR in the format the game uses (8-bit RGBA without HDR);
  an HDR buffer would most likely show wrong colours in the headset.
- **No frame limit** is best: a game FPS limit caps the headset's frame rate too.
- **The game's look sensitivity high and look acceleration off** help the world markers keep up (see Head and camera).

## Features
- **Stereo:** the engine's own two views side by side with an exact per-eye frustum, or alternating-eye rendering (one
  eye per frame, the pair submitted together); render scale; TAA history per eye (in alternating eye too); sun tile
  fix; game-effect switches (AA, sharpening, reflections, lens flare, depth of field, GI, volumetric fog, screen-space
  shadows, the conversation blur "depth range blur"); **SMAA** (SMAA 1x per eye at Present, for use with the game's AA
  off; `src/dll/third_party/smaa`, MIT); **VR sharpening** (AMD CAS on each eye at Present, with a per-pixel limit
  against shimmer).
- **HUD per eye:** the in-game HUD and conversations are IPD-offset per eye, with HUD scale and distance. The HUD's
  texture is looked for again when a menu closes, the HUD is shown, or 5 s pass with nothing offset (the game moves it
  to another texture, seen in alternating eye).
- **World markers** (tags, objectives) are placed by the game with its own camera, which the mod steers to your head
  (below), so they sit on their targets in the view.
- **View profiles** (centre column, top): Third Person, First Person Immersive, First Person Smoothed, and **First
  Person Head Bone** (the default; Immersive is kept but not maintained). Each keeps its own values for the whole Body
  column. One button recenters and sets the standing height; an option does it on leaving a menu.
- **First Person Head Bone** (the default view profile):
  - **The camera rides the Head bone** (with an eye offset), and the head follows the camera: your headset's
    rotation is layered on top of the animated head, and your real head movement goes into the body through full-body
    IK (the spine leans first, then the hips shift and drop with the legs bending, the feet planted) instead of
    moving the camera away from the head.
  - **Head direction** ("Body follows hands and movement"): the view comes only from your turn (right stick) and the
    headset, so the body turning never turns your view. The chest faces the point between your hands (within "Split:
    chest turns at most" of where you look, held while the hands are down), the legs face the way you move (walking
    backward past "Legs face movement within"), and while standing the feet turn to the chest once it's twisted past
    its limit. The left stick moves you where you look; the game camera is steered to the chest, so other players see
    where you aim. In vehicles the game keeps its whole animation (arms only).
  - **Adjust animation for:** per body part (root, hips, legs, torso, neck/head, face, each arm, gear/weapon, each
    hand's fingers), how much of the game's animation gets through: rotation about X / Y / Z and position X / Y / Z,
    each 0 (held at the reference pose) to 1 (as animated); "Rotation Smoothing" / "Position Smoothing" (a time in
    seconds) filter fast jitter; "Full Animation Amount" sets how far the part goes back to full animation during
    special moves (jump / vault, going prone), blended over "Blend Time To Full Animation".
  - **Motion sickness:** the animation that reaches your eyes is what makes this mode uncomfortable. **Reduce, or set
    to 0, the rotation of the head (neck/head), torso, hips and root first, and to a lesser extent their position.**
    The defaults already hold most of it. **Be careful raising the smoothing:** smoothed motion keeps moving after you
    stop — the view drifts on for a moment when movement input stops — which is worse for motion sickness than the
    jitter it removes. Keep it short (0.05–0.2 s) and only on the parts that shake.
- **Head and camera:**
  - **Game camera follows the head** (Movement): the game camera only turns with the right stick, so the mod steers it
    with the virtual right stick to where your head looks (yaw and pitch), and your view turns with its own turn
    instead ("Turn speed"). Other players see where you look, and the game's look-based systems (world markers,
    prompts) follow your head. "Camera follow: full stick at" sets how hard it chases. When the game holds its camera
    (vehicles, scenes), the view follows the game camera and steering is retried every 3 s.
  - **Stick forward = where you look:** the left stick is turned from the game camera's facing to your head's.
  - **Auto standing height:** measured from the top of the headset's height while you look about level.
  - **Recentre drift:** inside a small dead zone the recentre spot follows your head over "Recentre drift over"
    (10 s), so slow drift never becomes a lean or a walk.
- **Body:**
  - first-person head on the animated skeleton, positional head, arm IK to the controllers, body offsets in the body's
    facing frame, the **Shooter Stance** (with a gun in the hands the body faces the aim with the ADS pose);
  - **Body faces** (Skeleton): 0 game, 1 camera, 2 head, 3 movement (legs face the way you move, up to "Legs face
    movement within" 90° of the head, then backward instead of turning round), 4 hands, 5 split (legs to movement,
    chest toward the point between the hands — from the hips, pushed forward when the hands are low — the hips taking
    a share and the stomach blending up to the chest). Turns are timed on a curve ("Body turn time" / "Body turn
    curve", "Split: chest follow time"), the chest at most "Split: chest turns at most" (80°) to either side, and none
    can jump in a frame;
  - **Crouch IK** (Lean): the hips keep their distance to the head and drop to follow it down, the torso tilts rigidly
    (no twist), the legs bend with the feet planted; the camera isn't lowered twice.
- **Lean and positional movement** (right column, Lean; every view profile): the upper body leans with your head up to
  the lean radius. "Positional movement": Off, Lean to move (past the lean starts the lean walks you), or **Body
  Follows** (the default: past the lean radius the body walks to you, ramping up with the distance, and stops within
  "Follow: stop within" of you, never hunting for the exact centre; the recentre spot moves with it so the world stays
  put).
- **Hands:**
  - **Hands hold the gun as animated** (Arm IK): while a gun is held the weapon hand, and the off hand on the
    secondary grip, take the grip the game's own final pose has (learnt every frame); the off hand's palm sits on the
    gun's secondary-grip socket. The gun still follows the controller.
  - **Wrist at the controller's base:** the wrist bone (the end of the forearm) sits on the bottom end of the
    controller (SteamVR's "base" from the controller's render model), and only the hand turns with the controller. The
    hand forward / up / outward offsets move it from there (0 by default).
  - **Grab point:** grabs test from the controller itself, the midpoint of its length (between its "base" and "tip"),
    not from where the hand is drawn; "Grab point adjust forward / up" nudge it.
- **Aiming:** shots follow the gun, optional no spread / no recoil, ADS from lining the sights up with an eye, the
  game's ADS camera cancelled.
- **Weapon profiles** (right column): per weapon (keyed by its skeleton) the gun offset and rotation, the sight
  height, a magazine box and a secondary-grip box on the weapon's bones.
- **Optics** (right column, "Optic profile"; per optic, auto-detected by its mesh piece; a newly found optic starts
  Off — iron sights are detected too): a window on the gun (from wb-Scope, adjustable) drawn into each eye at Present,
  holographic (a red dot on the zero point, no parallax) or magnified (the eye's own picture magnified about the zero
  point, with a crosshair and the scope tube's shadow off axis). Zeroed on the shot line at 100 m by default, with
  elevation / windage. No second render: magnified optics lose sharpness with the power (`scopeview.cpp`,
  `shaders/scope_view.hlsl`). "Scope glass clears within" makes the optic's glass see-through at the hip.
- **Night vision goggles** (Technical, Night vision / NVG profile): real holes cut through the goggles at the lenses
  (a stencil cut on the goggles' own draws, so the housing stays lit and shadowed by the game), and **night vision
  only through the lenses** with normal vision around them. Per NVG model: each lens on / off (mono NVGs), radius and
  offset; a profile links to the NVG on you whenever it's edited. A new NVG model's parts are learnt with a brief
  blink the first time it's lowered (d-pad right). "Thermal in both eyes" fixes heat vision showing in one eye;
  "Lens Only Thermal (Faked)" keeps normal vision and draws the thermal palette inside the lenses (it follows
  brightness, not heat).
- **Manual reload:** the magazine out with the off hand, into the pouch or dropped / thrown, a new one from the pouch
  and seated.
- **Grip Slots** (right column): 9 boxes (2 each on the stomach, chest, hips and shoulders, plus the magazine pouch),
  each with a priority, an "in use" multiplier and a SteamVR action to send while a hand holds a grip in it. The upper
  body's slots turn with the chest, the hip slots with the hips; they and the gun's two boxes are placed against the
  same moment as the camera, so they don't slide while moving. A visualizer shows them in the headset (off / ready /
  edited / hover / held).
- **Custom move speeds:** forward, lateral and backward multipliers for the hip and for the Shooter Stance's ADS.
- **Controls:** SteamVR actions to a virtual XInput pad (see Controls below); default bindings for most controllers.
- **Dashboard:** every setting is in the SteamVR dashboard tab "Breakpoint VR"; there are no ini-only settings. Right
  column order: Gun, Weapon profile, Optic profile, Reload, Controls, Movement, Lean, Grip Slots, Aiming.
- **Diagnostics in the log:** "game camera check" (camera vs head vs gun, every 2 s), "TAA (5 s)" (TAA runs and
  history resets per eye), "mesh hide" (each body piece's id, slot and state), "controller tip", world-marker frame
  dumps after an A press (`bpvr_hud_draws.txt`).

## Known issues
- **Render scale and AA:** see "Visual quality" above — at low render scale the TAA blurs and shimmers, most of all on
  head rotation. The near-object motion the TAA uses probably comes from the game camera rather than the eyes;
  feeding it each eye's rotation is not done.
- **World markers lag fast head turns:** the game camera can only turn as fast as the game's right-stick look allows.
- **The optic body vanishes with the eye right at the eyepiece** (as in the game's own ADS). The see-through glass is
  the optic's full-detail model (LOD 0); "Scope glass clears within" writes the optic mesh's LOD 0 distance so it
  clears at the hip too. The body's near-eye cut is separate (probably its material or GPU culling) and is parked;
  the test code is in `tools/diagnostics/optic_tests.cpp`.
- **Body mesh hiding** matches the author's character's piece ids; other characters' face, hair or headwear fall back
  to the piece's position and can hide the wrong part (the "mesh hide" log line lists them).
- **The Erewhon shop menu** (page 0x18) is shown flat and its UI is not IPD-offset per eye.
- **Weapon profile key:** the gun's skeleton is read once per gun entity, so swapping an attachment on the same gun
  doesn't re-check the key.
- **First Person Immersive** isn't maintained for now; First Person Smoothed pins the head, so the head loses the
  movement animation (by design).
- **First Person Head Bone:** standing still, the body's turn toward the chest / right stick is only in our pose;
  other players see your real facing once you move (the game's own turn in place isn't used yet). Special moves are
  recognised by the game's action classes found so far (jump / vault, going prone); climbing and vehicle entry aren't
  identified yet.
- **NVG parts** are learnt with a brief hide per session and model (the goggles can't yet be identified from their
  mesh data directly).
- **Conversations:** the forced background blur still shows.
- **HUD elements** can't be placed one by one yet.
- **Co-op is untested:** whether the shots from the gun are authoritative for other players is unknown.
- **Render scale and the graphics baseline** apply after a game restart. The baseline looks for GRB.ini under
  `%USERPROFILE%\Documents`, so a redirected Documents folder isn't found.

# Installation:
Copy over the provided **dxgi.dll** and SteamVR's 64 bit **openvr_api.dll** ([your drive letter here]:\Steam\steamapps\common\SteamVR\bin\win64) to the game directory.

# Versions

## alpha 3 (2026-12-13)
- **First Person Head Bone** becomes the default view profile: camera on the Head bone, the headset driving the head
  and the body through full-body IK, head direction (view from your turn + headset, chest to the hands, legs to the
  movement), per-part animation strengths, smoothing and full animation in special moves (from the game's action
  manager).
- Hands: the wrist at the controller's base, the grab point at the controller's middle; the grip slots and the
  weapon's boxes drawn where they're tested; shots follow the gun in this mode (the pose is read once a frame).
- NVG lens holes, night vision through the lenses, per-NVG profiles; thermal in both eyes, faked lens-only thermal.
- Built-in defaults regenerated from `configs/alpha3-2026-12-13/bpvr_settings.ini`.

## v0.85 (2026-12-07)
- View profiles, body slots, weapon profiles, HUD per eye fixes, built-in defaults, the game graphics baseline.

## v0.8 (2026-12-06)
- Custom move speeds (posture stat hook), the Shooter Stance (graph mask 7: the shooter pose facing the camera, the
  capsule following it), the custom ADS state (now part of the Shooter Stance), body offsets in the body's facing
  frame (fixed the chest pushed forward with the weapon stowed).

## v0.75 (2026-12-03)

- **Defaults** are the tested settings: `settings.h` = `configs/v0.75-2026-12-03/bpvr_settings.ini`; the game's
  own settings at the same time are in that folder's `GRB.ini` (see its README).
- **The game's ADS view option must be first person** (not over the shoulder). The ADS features below were built and
  tested with first-person ADS only and may break otherwise.
- **Hold root in shooter stance** (Body column): the root bone holds its pre-stance value while hip firing or aiming
  down sights and 1.5 s after, so the shooter stance no longer moves the body back / down / right (the hands stay on
  the controllers through the arm IK).
- **Cancel ADS camera** (Weapons column): the game's ADS camera rig is not switched in (no view jump on ADS).
- **Depth of field** (Technical column, default off): the game's gameplay DoF (blurred arms / gun at the hip), which
  the game's menu has no switch for; postfx.cpp.
- Also since v0.55: manual reload with the off hand (magazine out, pouch, seat, drop / throw), two-handed grip, upper
  body lean, root modes, animation preserve groups, sun tile fix at any render scale.
- Removed: "ADS animation inputs dropped", the ADS camera modes 1 / 2, "Body stays in ADS".

## Settings: the SteamVR dashboard tab "Breakpoint VR"
- Every setting lives in `settings.h` / `settings.cpp`. Changes apply at once and are saved to `bpvr_settings.ini`
  in the game folder.
- **Left column, technical:**
  - engine stereo on/off, render scale, off-centre projection (0 off, 1 up/down only, 2 full). Modes 1 and 2 need the
    game's ambient occlusion off: its AO assumes a centred view. Mode 2 also occlusion-culls the right eye's outer
    edge. Then alternating-eye rendering (one eye per frame, the other view skipped; pairs share one head pose and
    go to SteamVR together), widen the game camera (a test, off: it didn't change the terrain band), TAA history
    per eye (taa.cpp: the game's one TAA object gets a separate history, previous camera and ping-pong for each
    eye), submit with pose, pose lag;
  - stereo start/stop delays, the loading threshold;
  - diagnostics: the second view's first-time setup, the second view as primary, "Find player skeleton".
- **Centre column, body and IK:** first person, head bone (−1 = auto), eye offsets, positional head, Recenter,
  left-handed.
- **Right column, weapons and in-game:** the thumbrest, grip and both-thumbrest Start gestures, stick deflection.
- Any adjustable setting goes in that table. There are no ini-only settings.
- **Crash log:** `bpvr_crash.log` (vectored exception handler) records any fault's module + offset, registers and
  `GRB.exe` stack.
- **Other outputs:** stereo steps down to the flat screen while any other engine output renders, such as the Loadout
  tab's 3D character preview (the pause-menu crash).

## Changes after the first test (2026-11-24)
- **SteamVR connects at the first Present.** Menus and loading show on a 3 m screen 2.5 m in front of you, with
  black behind it, so the VR controllers work in the menus. Stereo still starts only with the player camera.
- **Exact per-eye frustum.** Set through the projection builder's own fields:
  - vFOV `+0x44`;
  - aspect scale `+0x38`;
  - off-centre `+0x48`/`+0x4C`;
  - minimum aspect `+0xACC` cleared.

  Each half is submitted whole. The first build lost to `+0xACC`: the engine widened the vertical FOV to 144°, which
  caused the low resolution, the fishbowl look and the missing depth.
- **XInput.** Pad 0 is reported connected from the start. `XInputGetStateEx` (ordinal 100) is hooked too, in
  `xinput1_3`, `xinput1_4` and `xinput9_1_0`. The log counts which one the game reads.

## Changes after the third test (2026-11-24)
- **Skeleton search, second version.** The player's poses are global: their bones are world positions and their
  origin is 0. The first search compared origins, so it found nothing.
  - It now scores every pose-shaped object near the player's components by where its bones are. The player's body
    has at least 3/4 of its bones in a cylinder around the player, at least 1 m tall, and at least 30 bones.
  - It runs on the background thread. The old one ran on the game thread and froze it for about 0.4 s each time,
    which the loading detection read as a loading screen.
  - **Head point (auto):** the bones near the body's axis, in its top 0.45 m. It takes the highest bone that has many
    neighbours within 0.10 m (skull and face, not an antenna or a weapon tip). The head point is the centroid of the
    bones within 0.12 m of that bone. "Head bone" ≥ 0 uses that one bone instead.
  - A one-frame jump of more than 0.3 m is held off for up to 3 frames. A missing skeleton keeps the last offset for
    0.5 s.
  - Offline check: `src\tests\build_skeleton_test.ps1`.
- **Menu pages.** Any full-screen UI flow puts a page on the state-flow manager's page holder. The shop, bivouac and
  NPC dialogs now get the same flat transition as the back menu. The log names each page id. Dashboard: "Flat while
  a menu page is up".
- **The state-flow manager comes from its global** `GRB.exe+5B54A38` (manager + 0x30). The memory scan is only a
  fallback now.

## Changes after the fourth test (2026-11-24)
- **The eyes follow the animated head.** The pose the search found was a local one: each bone is relative to its
  parent, so only root-level helper bones came out at the right place. The search now finds that pose's animation
  instance. Every frame the DLL asks the engine for the instance's global pose (GetGlobalPose `GRB.exe+AE2EB0`) and
  takes the head cluster there.
  - The log tells whether the global pose's bones read as world positions or need the entity's transform.
  - Every 5 s it logs the head's height above the player's position, so crouch and prone show up.
- **Conversations stay in stereo** (page 0x17). The vendor's shop page (0x18) still goes flat.
- **The headset screen ignores the frame's alpha.** 3D content composited into menus, and the world behind a
  conversation, has alpha 0 in the back buffer. SteamVR showed those areas as holes onto the black background.

## Changes after the fifth test (2026-11-25)
- **The skeleton is found structurally, not by proximity.** The proximity scan had latched onto data that only looked
  like a pose, which put the eyes at a hand. The new chain:
  - the player entity's components, up to two pointers deep;
  - an animation owner, whose `+0x228` is the pose pool of one skeleton;
  - that owner's animation instance;
  - GetGlobalPose every frame.

  Only the player's own skeletons qualify. Among them, the body test separates the body from the weapon or a prop.
- **Head choice, third version.**
  - The body's axis is the player's position itself, so the arms and the weapon (further out) can't win.
  - It takes the highest bone within 0.25 m of that axis that has a neighbour within 0.12 m.
  - The head point is the centroid of the bones around it.
- **The proximity memory scans are gone.** If nothing is reachable from the components, the eyes stay on the game
  camera and the log says so.

## After the sixth test (2026-11-25)
- **TAA works in stereo.** The right eye renders 2 px shorter, so the renderer's size-keyed pool can't hand each eye
  the other eye's history. Without that, the near character showed a translucent sideways copy. This is on by
  default: "Keep the eyes' TAA apart" (left column, Rendering). The headset crop allows for the 2 rows.
  "Temporal injection" AA looks worse.
- **Skeleton search.** The structural owner search found nothing live, so:
  - the owner check is looser, and the log shows near misses;
  - a fallback starts from the local pose sitting exactly at the player and accepts its animation instance only if
    the instance points back at that pose, carries the same bone count and already has a global pose.

## Eleventh build (2026-11-25)
- **"Game supersampling"** (Rendering, 1.00–2.00, applies after a restart): the game's own supersampling beyond its
  50–100% slider. It's written into `GRB.ini` at DLL load, before the game reads it. Back to 1.00 undoes the
  override. The log shows the value the game ended up with.
- **"Volumetric fog"** and **"Screen-space shadows"** fully off (Game effects). Live, screen-space shadows came out
  wrong in the right eye (dark patches).
- **GI flicker** happens with no motion at all, in the bivouac. So it's the two eyes feeding one GI state, not the
  view; the hold-and-refresh stays.
- The log counts frames in which the engine skips an eye's view (the right-eye blackouts).

## Tenth build (2026-11-25)
- **Global illumination held, with refreshes.** GI off cured the flicker, but off only stops GI updating, and a menu
  resets it (the world went dark). So while GI is off in the dashboard:
  - it keeps the game's value whenever the view is flat;
  - it runs for 1.5 s each time stereo starts;
  - it runs for 1.5 s again after the player moves 25 m.
- **Render scale is latched at game start.** Live changes broke the engine's sizes (wrong eye offset, slow), so a
  dashboard change now applies at the next launch.
- **TAA test.**
  - Every 10 s the log says whether the left view's previous-frame pose, as found at our callback, is the eye we
    wrote last frame or this frame's game camera.
  - "TAA: DLL keeps previous frame" writes our own record of last frame's matrices in.

## Ninth build (2026-11-25)
- **Sharpening is the game menu's own again.** The eighth build forced it off along with AA, and the menu kept
  flipping back to off.
- **"Global illumination" on/off added** (hidden setting; off writes 0).
- The log lists the quality presets of global illumination, clouds and water, to read their scales off.
- **Lens flare was already off in the game,** so it isn't the flicker.

## Eighth build (2026-11-25): game effects
- **Left column, "Game effects", plain on/off.** On = the game's own setting; off = forced off every frame, with the
  game's value put back when the toggle goes back on.
  - **Anti-aliasing:** off forces the AA flag, Temporal Injection, sharpening and the TAA jitter of both eyes off.
  - **Sharpening:** the game's sharpening pass. GRB.ini had `UseSharpening=1`; it draws bright edge halos and makes
    fine detail crawl.
  - **Screen-space reflections:** off clears SSR's enable byte, which none of the menu's qualities do.
  - **Lens flare:** not in the menu; off by default. In VR its source can sit in the cropped margin outside your
    view.
- **"TAA camera jitter"** (Rendering): 0 = the game's, 1 = off in the right eye, 2 = off in both. Live, TAA left its
  jitter in both eyes (the shake); without jitter TAA still blends frames.
- The log line "game effects as the game has them" reads the values back once, to check the offsets against
  GRB.ini.

## Seventh build (2026-11-25)
- **The skeleton was not found in the sixth test.** The near misses were the engine's static empty-container
  placeholder, and the 5 cm fallback missed a moving player. So that run's IK test had nothing to raise, and first
  person was off.
- **Fallback, widened.** It takes local poses within 0.5 m, with 30–600 bones and the root bone at the pose's origin.
  It logs every pointer to them, with what an animation instance would hold around each.
- **Path discovery.** Each pointer location is matched against every object the player's components reach, up to two
  pointers deep. The log line `PATH: local pose … = [[component N (vtable) +X] +Y]` gives the real chain to hard-code.
- **Shake test.** Dashboard: "Right eye TAA jitter": 0 = game, 1 = same as left, 2 = off. Both views' primary flag,
  TAA jitter flags and scene flags are logged every 10 s.

## TAA and IK tests (2026-11-25)
- **TAA.** Each eye's previous-frame matrices, jitter and feature-resource table turned out to be its own. The
  remaining suspect is a texture pool swapping the two same-sized eyes' history textures.
  - The log reports, every 5 s, how many feature slots both eyes share and how many swapped between frames.
  - Dashboard (left column, Diagnostics): "TAA test: right eye 2 px shorter", applied at stereo start.
- **IK groundwork.** Dashboard (centre column, IK tests): "Raise the skeleton 0.3 m".
  - 1 raises every bone of the global pose; 2 raises the local pose's root.
  - The question it answers: does the rendered body, and the gun, follow a pose the DLL writes?
  - The log also says how often the global pose actually changes from one frame to the next.

The "What it does" list below is from the first build: its steps 3–5 are superseded by these changes.

## What it does
1. **Startup.** It hooks XInput and Present, then checks the first bytes of each engine function it calls against the
   analysed build. If they don't match, VR stays off.
2. **Gate.** "Player camera active" means all of these:
   - camera mode 3 at `[GRB.exe+5A65B68]+0x5C`;
   - a local player at `[[GRB.exe+5B5F4E8]+0x298]`;
   - the main view on the main output.

   The gate has to hold for 1 s before VR starts, and fail for 1.5 s before it stops.
3. **Until then, nothing VR runs.** The game is on the desktop, and SteamVR shows its own home or theatre, or Desktop
   view.
4. **When the gate opens:**
   - SteamVR is connected, as a scene app. This happens only while `vrserver.exe` is running, so it never launches
     SteamVR itself.
   - The controllers become the virtual pad.
   - Stereo starts.
5. **When it closes** (menus, photo mode, loading), the view goes back to one full screen and SteamVR is disconnected.

## Controls (SteamVR actions → virtual XInput pad 1, as in the MOHW mod)
- **Triggers:** right trigger = RT, left trigger = LT (`kLeftHanded` swaps them).
- **Face buttons:** A/B/X/Y map 1:1.
- **Stick clicks:** LS / RS.
- **Sticks:** left = move, right = turn.
- **D-pad:** double press X = left, Y = up, B = right, A = down.
- **Start:** long press Y.
- **LB / RB:** thumbrest double tap, left = LB and right = RB. LB also stays held while the left stick is in use, for
  lean.
- **Grip double tap** = LB / RB, but only on controllers without a thumbrest.
- **Back, LB and RB** are also actions with no default binding: they can be bound in SteamVR's binding UI.

The default bindings cover Touch, Index, Pico, Vive Focus 3, Reverb G2, Cosmos, WMR, Vive wands and Steam Frame.

## Stereo
- **Frame callback.** A shadow vtable on the static object `GRB.exe+597FB20` (slot `+0x10`) runs every frame sync. It
  runs after the engine has written the camera into the main view, and before the frame is handed to the renderer.
- **Two views.** The engine's own factory creates a second view, which is added to the main output. The two views sit
  side by side (viewport mode 4) and share the camera entity.
- **Eye pose.** Each eye gets:
  - the game camera's position and yaw;
  - the headset's rotation and position, relative to the recentre point;
  - the eye offset from SteamVR.
- **FOV.** The vertical FOV is wide enough for both eyes' tangents. The SteamVR worker then crops each eye's exact
  tangents out of its half with texture bounds, so the projection is right without stretching.
- **Submission.**
  - Present copies the back buffer into one of three shared keyed-mutex slots, without ever waiting.
  - The worker thread has its own D3D11 device. It calls WaitGetPoses, updates the input, and submits the newest slot
    to both eyes, each with its bounds and the head pose the frame was rendered with.
- **Fallback.** If the frame callback never fires, the views are driven from Present instead. That's not frame-synced,
  so expect jitter.

## Known limits of the first build (2026-11-24; superseded by "Known issues" above)
- **First person is untested live.** The eyes go to the player's head once the background search finds the skeleton
  (see the third-test changes). Until then, and whenever it isn't found, they stay on the game's third-person camera.
- **Head look is render-only.** The game's aim, crosshair logic and objectives still follow the game camera. Turning by
  input, 1:1 with the headset, comes later.
- **The right eye is slightly desaturated** (it isn't a "primary" view), and a light flare may come and go. Both are
  open, from the CE tests.
- **The hands layer in `src\vr` isn't wired in yet.** There are no holsters or weapon grip; the grips only make the
  double-tap bumpers.
- **Settings are constants in `settings.h`**, grouped by their future dashboard column:
  - left: technical;
  - centre: body and IK;
  - right: weapons and in-game.
