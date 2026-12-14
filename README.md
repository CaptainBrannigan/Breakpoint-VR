# Breakpoint VR (beta, 2026-12-14)

A VR mod for Ghost Recon Breakpoint (`GRB.exe`, DX11) on SteamVR. The game renders in stereo, and in first person you
get a body that follows the headset and controllers, shots that follow the gun, manual reloads, working optics,
night-vision goggles you look through, and vehicle controls. Every setting is in the SteamVR dashboard tab
"Breakpoint VR".

**Status:** beta (2026-12-14). It builds on alpha 3 (tag `alpha-3`) with the work listed under
[Since alpha 3](#since-alpha-3). Tested in game for the beta: the cutscene head view, world markers after cutscenes,
the GPU readback change in normal stereo, AER pairs in First Person Head Bone and the movable attachments (before the
lock / rotation rework). The rest of that list is mostly untested.

> **New character? Turn off "Cutscenes: stay in your head when close"** (left column, Technical › Game effects)
> **before the character customization at the very start of the game, and turn it back on once you've finished.**
> The customization screen counts as a scene with the camera close to your character, so the view would sit inside
> your character's head instead of showing you the character.

## Visual quality: resolution first

**Render scale is by far the biggest thing for how the game looks in the headset, far more than anti-aliasing,
sharpening or any graphics setting.** Set it before anything else: left column, Rendering, "Render scale (windowed)",
1.0× up to 8.0×. Only the GPU's limit of 16384 px per side stops it: about 4.2× for a 3840-wide window, and a
value past that is lowered to the largest that fits. It applies after a game restart and needs a windowed swap chain
(see Setup). The built-in default is 2.0×. If you need frame rate back, lower the game's own graphics settings before
you lower the render scale.

- **Anti-aliasing can't make up for resolution.** The game's TAA blends each frame with the previous ones. At low
  resolution that only trades jagged edges for blur and a smeared, shimmering image; at high resolution there is
  little left for it to fix and it stays sharp.
- **TAA shimmers when you turn your head.** Turning moves the whole image several pixels a frame, so the TAA throws
  away more of its history and fine detail (grass, wires, fences) flickers; moving sideways barely shifts distant
  things, so it holds there. More pixels per degree is what reduces this.
- **Two views vs alternating eye.** With both eyes rendered every frame the TAA is strong (slightly too soft); with
  alternating eye each eye only gets every other frame, so its AA is weaker. "VR sharpening" (left column, Game
  effects) takes the softness off, and "VR sharpening limit" keeps it from making grass shimmer.
- **SMAA** ("SMAA (use with AA off)") is there as an alternative to the game's TAA. In testing it was hard to see an
  improvement, so TAA stays the default.
- Sharpening and AA are fine-tuning. If the image looks soft or crawls, check the render scale first.

## Installation

Copy over the provided **dxgi.dll** and SteamVR's 64 bit **openvr_api.dll** ([your drive letter here]:\Steam\steamapps\common\SteamVR\bin\win64) to the game directory.

- SteamVR has to be running: the mod connects to it and never starts it itself. If it isn't running yet, the mod waits
  for it.
- To remove the mod, delete those two files from the game directory. Its own files there all start with `bpvr`
  (settings, log, bindings) and can be deleted too.
- From source, `install.ps1` does the copy (see Building).

## Setup

- **The game's ADS view option must be first person** (not over the shoulder). The ADS features were built and tested
  with first-person ADS only.
- **Window Borderless (a windowed swap chain) is needed for render scale.** The mod renders larger than the window by
  enlarging a windowed swap chain; in exclusive fullscreen the buffer stays at the real size and render scale does
  nothing. The log's first `Present:` line says `windowed` or `fullscreen`.
- **Game graphics baseline** (left column, Rendering, "Apply the game graphics baseline"): writes the author's game
  graphics settings (`configs/defaults-2026-12-10/GRB.ini`) into `Documents\My Games\Ghost Recon Breakpoint\GRB.ini`,
  then restart the game. Graphics only: the whole `[Quality And Performance]` section plus Temporal Injection and Fog
  Blur, and window mode 1 (above); resolution, VSync, frame limits, FOV, HDR and the monitor are left alone. The
  first press keeps the old file as `GRB.ini.bpvr_backup`. The game seems to save its own settings over GRB.ini on
  exit, so the next launch writes the baseline once more before the game reads the file.
- **HDR off (untested):** the mod hands the back buffer to SteamVR in the format the game uses (8-bit RGBA without
  HDR); an HDR buffer would most likely show wrong colours in the headset.
- **No frame limit** is best: a game FPS limit caps the headset's frame rate too.
- **The game's look sensitivity high and look acceleration off** help the world markers keep up (see Head, camera and
  movement).
- **Recenter first:** stand straight, look ahead and press "Recenter + set standing height" (centre column, top). The
  standing height is also measured automatically while you play.
- **Defaults** are the author's tested settings, built in (`default_settings.h`, generated from
  `configs/alpha3-2026-12-13/bpvr_settings.ini`): every key, the four view profiles, and the weapon, optic, NVG and
  vehicle profiles. `bpvr_settings.ini` in the game folder is read over them, so a key it lacks keeps the built-in
  value. Settings added since alpha 3 use the values in `settings.h`. The default view profile is **First Person
  Head Bone**.

## Features

### Stereo and image

- **Two views (the default):** the engine's own two views side by side, both eyes every frame. Each eye renders a
  centred frustum a little wider than it needs, and its exact shape is cropped out when the frame is submitted, so
  the projection is right without stretching.
- **Alternating-eye rendering (AER):** one eye per frame, with that eye's exact off-centre frustum; the pair shares
  one head pose and goes to SteamVR together (in First Person Head Bone too since 2026-12-14: before that the right eye
  was drawn one frame later in head rotation than its pose, which made AER judder on every head turn). Each frame costs
  about half, but each eye updates at half the rate and its AA is weaker. Its helpers (left column, Alternating eye (AER)): "TAA history per eye", "Sun tiles: eye's
  frustum" (fixes a light leak and a box of small squares in the sun lighting) and "Wait for GPU readbacks" (stops
  rocks and plants vanishing for single frames).
- **Render scale** 1.0× to 8.0× (see above), **IPD offset**, and **Near clip plane** (1 cm by default, close enough
  to show a hat brim or glasses in first person; 0 = the game camera's).
- **Submit with render pose:** each frame goes to SteamVR with the head pose it was rendered for ("Render pose lag"
  sets how many frames lie between the two).
- **Game effects** (left column; on = the game's own setting, off = forced off): Anti-aliasing, SMAA (SMAA 1x per eye
  at Present; `src/dll/third_party/smaa`, MIT), VR sharpening and its limit (AMD CAS on each eye at Present, with a
  per-pixel limit against shimmer), Screen-space reflections, Lens flare, Depth of field (the game blurs the arms
  and gun at the hip, and its menu has no switch for it), Global illumination, Volumetric fog, Screen-space shadows
  (wrong in the right eye: dark patches), and the conversation switches (see Conversations).
- **Menus and loading** show on a flat screen 3 m wide, 2.5 m in front of you, so the controllers work in the menus.
  Stereo starts with the player camera and returns after a menu closes (left column, Gates: the delays, "Flat while a
  menu page is up", "Flat screens at window size" for faster menus). Stereo also steps down to the flat screen while
  any other engine output renders, such as the Loadout tab's 3D character preview.
- **Bug fixes** (left column):
  - "Stereo Headlight Null Skip": with two views the game crashed near projected lights (car headlights and
    searchlights), because it reads a null pointer there for the second view. An exception handler
    gives it a placeholder and the pass carries on.
  - "Thermal vision in both eyes": the game switches heat vision on for its main view only, so it showed in the left
    eye alone.
- "Alternating eye in vehicles" switches to AER while you sit in a vehicle. It's off by default: it was the
  workaround for the headlight crash before the fix above.

### View profiles

"View profile" (centre column, top) picks one of four: **Third Person**, **First Person Immersive**, **First Person
Smoothed** and **First Person Head Bone** (the default). Each keeps its own values for the centre column, and the
column only shows the rows that profile uses. Two sections there hold one value for every profile: "First person" and
"Hand-off to the game". "Recenter + set standing height" recenters and takes your height; "Recenter + standing height
after menus" does it whenever a menu closes.

### First Person Head Bone (the default)

- **The camera rides the Head bone** ("Eyes right / forward / above the head bone" place the eyes), and the head
  follows the camera: your headset's rotation is layered on top of the animated head, and your real head movement
  goes into the body through full-body IK instead of moving the camera away from the head. The spine leans first
  ("Spine lean at most"), then the hips shift and drop with the legs bending and the feet planted ("Hips shift at
  most", "Hips drop at most").
- **Head direction** ("Body follows hands and movement"): the view comes only from your turn (right stick) and the
  headset, so the body turning never turns your view.
  - The chest faces the point between your hands, at most "Split: chest turns at most" (80°) from where you look.
    When your hands hang low, the point is pushed up and forward along the controllers, so the chest doesn't flip
    when they're beside your hips.
  - The legs face the way you move, and walk backward instead of turning round past "Legs face movement within"
    (90°). While you stand, the feet turn to the chest once it has twisted past its limit.
  - A hand within "Split: chest holds with a hand within" (18 cm) of the torso holds the chest still, so reaching for a
    magazine doesn't turn it; it is free again past "Split: chest free again past" (30 cm). The hand holding the gun
    doesn't count.
  - The left stick moves you where you look. The game camera is steered to where you look (yaw and pitch), so world
    markers stay on their targets and other players see where you look.
- **Adjust animation for:** per body part (root, hips, legs, torso, neck/head, face, each arm, gear/weapon, each
  hand's fingers), how much of the game's animation gets through: rotation about X / Y / Z and position X / Y / Z,
  each from 0 (held at the reference pose) to 1 (as animated), in steps of 0.01. "Rotation Smoothing" and "Position
  Smoothing" (a time in seconds) filter fast jitter.
- **Special moves:** with "Full animation in special moves" on, each part goes back toward full animation while a
  special move plays (its "Full Animation Amount"), blended over "Blend Time To Full Animation". The moves recognised
  so far are jumping / vaulting and going prone.
- **Motion sickness:** the animation that reaches your eyes is what makes this mode uncomfortable. **Reduce, or set
  to 0, the rotation of the head (neck/head), torso, hips and root first, and to a lesser extent their position.**
  The defaults already hold most of it. **Be careful raising the smoothing:** smoothed motion keeps moving after you
  stop, so the view drifts on for a moment when movement input stops, which is worse for motion sickness than the
  jitter it removes. Keep it short (0.05–0.2 s) and only on the parts that shake.
- **Shooter Stance:** with a gun in your hands the body faces the aim in the game's ADS pose, and lining the sights
  up gives the ADS move speeds.
- **In a vehicle** the game keeps the body's animation and your view stays steady in the seat (see Vehicles).

### Third Person

Remade since alpha 3 on top of the first-person work, and untested in game so far.

- The game's third-person camera in stereo, with all of the game's own animation except the head and neck.
- **"Head and neck follow the headset":** the character's head and neck turn to where you look, measured from the
  chest: at most "Head turns at most (from the chest)" (80°) and "Head looks up / down at most" (50°), the neck taking
  "Neck's share of the turn" (0.35), eased over "Head turn smoothing" (0.12 s). When you look far behind you the head
  goes back to the animation. It also lets go in special moves, when the character isn't upright, and when a vehicle
  has the whole body.
- **Aiming is the game's own:** its reticle, its ADS and its shots through the camera. The game camera is steered to
  your head, so the reticle goes where you look, and the turn stick still turns the view. "Cancel ADS camera" still
  applies if you have it on.
- The first-person features are masked in this profile, not changed: arm IK, the gun on the controller, shots from
  the gun, ADS from lining up the sights, the optic picture, Shooter Stance and No auto cover all come back with your
  own values when you switch profile.

### First Person Smoothed and First Person Immersive

The two earlier first-person modes. Both put the eyes at the head and use the older body settings (Skeleton, Preserve
Animation For:, Head look, Body).

- **Smoothed** pins the head ("View anchor (head pinned)", with a smoothing time), so walking doesn't bob the view.
  The head loses the movement animation, by design.
- **Immersive** follows the animated head with no anchor. It's kept but not maintained.
- **Body faces** (Skeleton): 0 game, 1 camera, 2 head, 3 movement, 4 hands, 5 split (legs to movement, chest toward
  the point between the hands, the hips taking a share and the stomach blending up to the chest). Turns are timed on
  a curve ("Body turn time", "Body turn curve", "Split: chest follow time") and can't jump in a frame.

### Head, camera and movement

- **Game camera follows the head** (right column, Movement): the game camera only turns with the right stick, so the
  mod steers it with the virtual right stick to where your head looks (yaw and pitch), and your view turns with its
  own turn instead ("Turn speed"). Other players see where you look, and the game's look-based systems (world
  markers, prompts) follow your head. "Camera follow: full stick at" sets how hard it chases. When the game holds its
  camera (vehicles, scenes), the view follows the game camera and steering is retried every 3 s.
- **Stick forward = where you look:** the left stick is turned from the game camera's facing to your head's.
- **Auto standing height:** taken from the top of the headset's height while you look about level.
- **Recentre drift:** inside a small dead zone the recentre spot follows your head over 10 s, so slow drift never
  becomes a lean or a walk.
- Both are on in First Person Head Bone. Their rows ("Measure standing height automatically", "Recentre drift
  over") are only shown in the Immersive and Smoothed profiles.
- **Custom move speeds:** forward, lateral and backward multipliers for the hip and for the Shooter Stance's ADS.

### Lean and positional movement

Right column, Lean; every view profile.

- **Upper body lean:** the upper body leans with your head up to the lean radius ("Head moves the camera up to").
- **Positional movement:** Off, Lean to move (past the lean, the lean walks you; its start / full / curve rows show
  in this mode), or **Body Follows** (the default). In Body Follows, past the lean radius the body walks to you,
  ramping up with the distance, and stops within "Follow: stop within" of you without hunting for the exact centre.
  The recentre spot moves with it, so the world stays put.
- **Body Follows in First Person Head Bone:** your head movement leans the body through the body IK until your head is
  the lean radius out (capped at 90% of what the IK can reach), then the left stick walks the body under your head,
  using the same Follow settings, until it is within "Follow: stop within". On foot only. The Lean row shows how far
  your head is from the body.
- **Crouch IK** ("Crouch IK (hips follow the head down)"): the hips keep their distance to the head and drop to
  follow it down, the torso tilts rigidly with no twist, and the legs bend with the feet planted.

### Hands and the gun

- **Gun** (right column): "Gun follows the controller", "Hold the gun by its grip", and "Two-handed grip (off-hand
  grip)": with the off hand in the weapon's grip box, the gun turns about its grip toward that hand.
- **Arms follow the controllers** (Arm IK): two-bone IK to each controller.
- **Wrist at the controller's base:** the wrist bone (the end of the forearm) sits on the bottom end of the
  controller (SteamVR's "base" from the controller's render model), and only the hand turns with the controller. The
  hand forward / up / outward offsets move it from there.
- **Hands hold the gun as animated:** while a gun is held, the weapon hand, and the off hand on the secondary grip,
  take the grip the game's own final pose has (learnt every frame); the off hand's palm sits on the gun's
  secondary-grip socket. The gun still follows the controller.
- **Grab point:** grabs test from the controller itself, the midpoint of its length (between its "base" and "tip"),
  not from where the hand is drawn; "Grab point adjust forward / up" nudge it.
- **Left-handed** swaps the hands.
- **Hide body meshes** (centre column): a switch per piece of the character (glasses, head, eyes, headwear, hair,
  plate carrier, arms, hands and so on). By default the head, eyelashes, eyebrows and mouth are hidden in first
  person, and glasses, headwear and hair are kept. "Hide the whole body (as in ADS)" hides all of it. On a character
  other than the one the list was made from, each piece is grouped by the list of bones it is skinned to (its own list,
  read from the piece): mostly head bones -> Head, legs -> Pants, arms -> Arms, an upper-body garment -> Shirt. A piece
  that fits none of these (a hat with hair, a jacket over the legs) goes to the new "Other pieces" switch, so every
  piece can now be hidden. The numbered switches 25-32 are gone.

### Aiming

Right column, Aiming; first person.

- "Shots follow the gun", with optional "No weapon spread" and "No recoil".
- "ADS when the sights line up": lining the sights up with an eye ("Lined up within") is the ADS.
- "Cancel ADS camera": the game's ADS camera rig is not switched in, so there is no view jump on ADS.
- "Block automatic shoulder swaps" (see Cover and shoulder swaps) and "Scope glass clears within" (see Optics).

### Weapon profiles

Right column, "Weapon profile"; kept per weapon, keyed by its skeleton: the gun's offset and rotation in the hand,
the sight line's height above the bore, a magazine box and a secondary-grip box on the weapon's bones.

### Optics

Right column, "Optic profile"; kept per optic, found automatically from its mesh piece.

- **The window:** a disc on the gun (placed from the gun's scope bone; right / forward / up and radius adjustable)
  drawn into each eye at Present. "Sight" is Off, Holographic (the reticle on the zero point, no parallax) or
  Magnified (the eye's own picture magnified about the zero point, with the scope tube's shadow off axis). There is
  no second render, so magnified optics lose sharpness with the power (`scopeview.cpp`, `shaders/scope_view.hlsl`).
- **New optics start Holographic.** Iron sights are found as an optic too: set their "Sight" to Off.
- **Zero:** on the shot line at 100 m by default, with "Elevation" and "Windage".
- **Optic Alternate:** an optic with a second mode in the game (a flip-aside magnifier, or a second reticle; d-pad
  right while aiming) has a second set of the same settings, the "Alternate: …" rows. The mod reads the scope
  attachment's own mode and switches sets by itself, so a holo sight with a magnifier can be Holographic in one mode
  and Magnified in the other.
- **The game's reticles:** "Reticle" picks what's drawn in the window: "Game's (learnt)" (the game's own reticle for
  this optic and mode), "Ours (dot / crosshair)", or any reticle discovered so far, by number. "Game reticle size"
  and "Game reticle brightness" set how it's drawn. The mod learns which reticle belongs to an optic and mode the
  first time the game itself draws it: aim once in each mode with "Cancel ADS camera" off. It keeps that in
  `bpvr_reticles.txt`, and from then on the reticle is on hand as soon as the game loads it. An optic whose gun
  carries only one reticle needs no learning. Until a reticle is known, ours is drawn.
- "Scope glass clears within" makes the optic's glass see-through at the hip.

### Night vision and thermal

Left column, Night vision and NVG profile. In the game, d-pad right lowers the goggles and steps through their modes.

- **Lens holes in the goggles:** real holes cut through the goggles at the lenses (a stencil cut on the goggles' own
  draws, so the housing stays lit and shadowed by the game).
- **Night vision only through the lenses:** the game's night-vision lighting is drawn only inside the lens circles,
  with normal vision around them.
- **NVG profile**, per NVG model: each lens on / off (for mono NVGs), its radius and its place across / up. A profile
  links to the NVG you're wearing whenever you edit it, and the NVG is recognised by its own pieces whatever other
  gear you add later.
- **Learning a model's parts:** the first time a model is lowered in a session, the goggles blink for a few frames
  while the mod learns which draws are theirs ("Learn the NVG's parts on the d-pad"; "Learn the NVG's parts now" does
  it on demand).
- **Thermal** is a whole-scene render in the game, so the lens split can't confine it:
  - "Thermal look" swaps the game's colour palette for **white hot** or **black hot** (both are built into the
    game's own thermal pass; new, untested).
  - "Lens Only Thermal(Faked)" keeps normal vision and draws the thermal palette inside the lenses only. It follows
    brightness, not heat.
- "Swap the lens eyes" and "Lens stencil bit" are for when a hole shows in the wrong eye or lighting breaks inside
  the holes.

### Manual reload

Right column, Reload.

- Pull the magazine out with the off hand ("Travel to clear the magwell", "Pull force (stretch first)"), then stow it
  in the pouch or drop / throw it ("Magazine drop", "Throw strength").
- Take a new one from the magazine pouch. It snaps into your hand at the tuned hold ("Pouch magazine snaps to the
  hand": At the hold, At the grip's height, or Off (as grabbed); the hold is the "Magazine in hand" rows).
- "Show the magazine on the pouch" (on): while the gun is empty, its magazine waits on the pouch where you can see it.
  Off hides it there for every gun; it shows again once your hand takes it.
- Bring it to the magwell: it turns in from "Magazine turns in from", locks on at "Locks onto the magwell at" and
  seats within "Seats within".
- "No game reload animation": the game's reload animation is dropped at its source; the reload itself (ammo,
  replication) still runs and ends when the magazine seats.

### Grip Slots

Right column, at the top: 9 boxes on the body (2 each on the stomach, chest, hips and shoulders, plus the magazine
pouch). Each has a place, a size, a priority and a pad button that is held while a hand keeps its grip closed in the
box; where boxes overlap, the highest priority with something to grab wins. The shoulders hold Y (weapon swap) by
default. The upper body's slots turn with the chest and the hip slots with the hips. "Show grip slots" draws them in
the headset (off / ready / edited / hover / held).

- **The gun's own boxes** are in the same section: pick "Gun: magazine box (this gun)" or "Gun: grip box (this gun)"
  in the "Slot" selector to edit them. They are still kept per gun.

### Movable attachments (2026-12-14)

Right column, Attachments, under Grip Slots.

- **"Move attachments"** (on / off): while on, each attachment socket your gun has gets a grab box (shown even with
  "Show grip slots" off): Scope, Side rail (laser / light), Underbarrel / foregrip, Muzzle device and Stock. Pistols
  have few or none.
- **Moving one:** close the off hand's grip inside a box and move the hand; the socket, and everything on it, follows
  your hand's movement and turn. Let go and that becomes this gun's attachment point, saved per gun. Moving the
  underbarrel / foregrip also moves where your support hand holds.
- **Per axis:** "Attachment" picks one; its rows are "Moved right / forward / up" (cm) and "Turned pitch / yaw / roll"
  (degrees, about the socket). Each row has an inline **LOCK**, which keeps the drag from changing that axis (the step
  buttons still adjust it), and an inline **RESET** to 0. The steps are 0.1 and 1. A locked position on right and up
  is the old "on rails". The turns start locked, so a drag only moves the attachment until you unlock them. The locks
  are per attachment type, not per gun.
- **"Reset this attachment (this gun)"** puts the selected one back where the gun has it.
- The offsets are per gun, not per attachment: a different scope on the same gun sits at the scope's saved offset.
- The sockets come from the gun's skeleton by bone name. The trigger slot's socket isn't identified yet, and the
  muzzle device's socket is the barrel's unnamed child that carries the flash hider.

### Vehicles

- **Hand-off to the game** (centre column; one value for every view profile): how much of you goes back to the
  game's animation. "In a vehicle seat" and "Boarding / leaving" each choose Nothing, Below the shoulders (the body
  sits as the game poses it; head and arms stay yours) or Everything (head, arms and gun too). The defaults are Below
  the shoulders in a seat and Everything while boarding or leaving ("Boarding lasts").
- **Seat head** (First Person Head Bone): in a seat, with the hand-off below Everything, the view turns only with the
  vehicle and your headset, and "Seat: head position smoothing" (0.5 s) keeps the torso's sway and bob from reaching
  your eyes. Your straight-ahead in a seat is the seat's own forward, not wherever the boarding animation left the
  head (it is blended in over 0.6 s when you sit down, and taken again on a recenter).
- **Vehicle profile** (right column, bottom; kept per vehicle): "Type" (Auto, Car, Bike, Boat, Helicopter, Airplane)
  and "Controls" (Auto, Off, Steering wheel, Handlebars, Flight stick). The game uses one input set for cars, bikes
  and boats, so set the type once for each of those vehicles.
  - The controls work from where you grab; there is no visible wheel yet. Either grip takes the wheel or the bars,
    and turning from there steers ("Steering wheel: full lock at", "Handlebars: full lock at").
  - The right grip is the flight stick: the hand's offset from the grab is the left stick and its twist is the right
    stick's left / right. The left hand's grip, moved up / down, is RT / LT.
  - Letting go gives the normal sticks back. A hand holding the controls is left to the game's animation, which
    keeps it on the vehicle's own wheel or stick.

### Conversations

Left column, Game effects.

- **"Conversations in third person"** (on by default; new, untested): while an NPC conversation is up, the Third
  Person profile is put in force over yours, so the game's dialogue camera, depth blur and backdrop all run as the
  game means them. The head follow and the camera steering stay off for its length, and your own profile comes back
  half a second after it closes. It is never saved as your profile.
- With that off, conversations stay in your first-person view, and three switches (off by default) remove what
  doesn't work there: "1st person + cutscenes: depth blur" (the blur field around the speakers), "1st person:
  conversation camera" (the game's dialogue shots and cuts; the view stays where the conversation started and the
  right stick still turns it) and "1st person + cutscenes: backdrop" (the blurred full-screen backdrop).

### Cutscenes

Left column, Game effects. New 2026-12-14, untested.

- **"Cutscenes"**: what happens while the game plays a cutscene.
  - "Stereo, the game's camera" (default): the Third Person profile is put in force, as for conversations, and your
    eyes take the game camera's whole transform: its position and its full rotation, pitch and roll included. Nothing
    of the mod's own view (head bone, turn, lean, eye offsets) is added.
  - "Flat screen": the game's own picture on the flat screen, as in menus. The comfortable choice if a cutscene's
    camera moves make you queasy.
  - "Off (your view)": nothing changes during cutscenes.
- **"Cutscenes: headset look on top"** (on by default): your head's turn and movement since the cutscene began are
  added on top of the scene camera, so you can look around the shot. Off = the eyes are the scene camera exactly.
- **"Cutscenes: stay in your head when close"** (on by default): while the scene camera is within "Cutscenes: close =
  camera within" (3 m) of your character's head, your eyes stay on the Head bone, as in first person; further away,
  the scene camera takes over again. "Cutscenes: head animation turns the view" (on) lets the head's animation turn
  the view; off, only the head's position is used and the view keeps the level facing the head had when it began. Only
  when your own view profile is a first-person one.
- A cutscene is recognised from its input action set, only while no menu or conversation page is up (the back menu
  and conversations use the same set). The game's cinematic manager never reported a running cinematic, so it isn't
  relied on. The log's "cutscene watch" lines show both. The headset's own field of view is used: a shot filmed with a
  long lens looks further away than on a flat screen.
- "1st person + cutscenes: depth blur" and "1st person + cutscenes: backdrop" also apply in cutscenes, whatever
  profile is in force. The backdrop is recognised in a cutscene only after it has been seen once in an NPC
  conversation (any character, any session; kept in `bpvr_backdrop.txt`).

### Cover and shoulder swaps

- **"No auto cover"** (centre column, First person; on by default; new, untested): the game's automatic cover never
  takes hold of you in first person. It used to grab the player, break the two-handed hold on a rifle and could drop
  the first-person view. Teammates and enemies keep theirs. Off, or in Third Person, it's the game's own.
- **"Block automatic shoulder swaps"** (right column, Aiming; on by default): the left / right shoulder swaps that
  cover triggers are blocked in first person. RB's own swap still works.

### HUD and world markers

- **HUD per eye** (left column, HUD): the in-game HUD and conversations are IPD-offset per eye so the HUD sits
  straight ahead at "HUD distance", with "HUD size (centred)" and the right / down offsets. The HUD's texture is
  looked for again when a menu closes, the HUD is shown, or 5 s pass with nothing offset.
- **World markers** (tags, objectives) are placed by the game with its own camera, which the mod steers to your head,
  so they sit on their targets in the view. In First Person Head Bone the camera used to be steered to the chest, so
  a head turn alone left the markers behind; it is now steered to where you look there too.

## The dashboard

Every setting is in the SteamVR dashboard tab "Breakpoint VR"; there are no ini-only settings. Changes apply at once
(render scale and the graphics baseline at the next launch) and are saved to `bpvr_settings.ini` in the game folder.
All of them live in `settings.h` / `settings.cpp`.

- **Left column, technical:** Rendering, HUD, Night vision, NVG profile, Diagnostics, Bug fixes, Alternating eye
  (AER), Game effects, Gates, Log.
- **Centre column, the view profile:** the profile, recenter, then the profile's own rows. In First Person Head Bone:
  the eye offsets, Head bone IK, Adjust animation for:, Shooter Stance and the body-turn rows, the shoulder offsets,
  Arm IK, Hands. In Third Person: the Third person section. Then, for every profile: First person (not in Third
  Person), Hand-off to the game, Hide body meshes, Skeleton tools.
- **Right column, weapons and in-game:** Gun, Weapon profile, Optic profile, Reload, Controls, Movement, Lean, Grip
  Slots, Aiming, Vehicle profile.

Profiles are kept per thing and picked automatically: view profiles (`P<n>.` keys in the ini), weapons (`W<id>.`),
optics (`O<id>.`), NVG models (`N<id>.`) and vehicles (`V<id>.`). Each profile section has a "Reset … to the default"
button.

## Controls

SteamVR actions drive a virtual XInput pad that the game reads as its controller.

- **Triggers:** the hand that holds the weapon is RT, the other is LT ("Left-handed" swaps the hands).
- **Grips** grab: the gun's secondary grip, the magazine and the pouch, the grip slots, a vehicle's controls.
- **Sticks:** left = move, right = turn ("Turn smoothing", "Stick full deflection"). **Stick clicks:** LS / RS.
- **Face buttons:** A / B / X / Y map 1:1.
- **D-pad:** double press Y = up, A = down, X = left, B = right.
- **Start:** hold both thumbrests together ("Both thumbrests = Start", "Both thumbrests hold", 0.6 s). It's sent as a
  short tap, because the game treats a held Start as text chat.
- **LB / RB:** thumbrest double tap, left = LB and right = RB ("Thumbrest double tap = LB / RB"). LB also stays held
  while the left stick is in use, for lean. On controllers with neither a thumbrest nor bumpers, a grip double tap
  does it ("Grip double tap = LB / RB").
- **Start, Back, LB and RB** are also plain actions, and there is a "Recenter view" action: bind them in SteamVR's
  binding UI where a controller has no default for them.

Default bindings are written for Touch, Index, Pico, Vive Focus 3, Reverb G2, Cosmos, WMR, Vive wands and Steam
Frame. WMR and the Vive wands put the face buttons and d-pad on the trackpads and Start / Back on the menu buttons;
the Steam Frame controllers use their own d-pad, bumpers and menu / view buttons.

## Known issues

- **Render scale and AA:** see "Visual quality" above. At low render scale the TAA blurs and shimmers, most of all on
  head rotation. The near-object motion the TAA uses probably comes from the game camera rather than the eyes;
  feeding it each eye's rotation is not done.
- **Untested:** most of what is listed under [Since alpha 3](#since-alpha-3).
- **World markers lag fast head turns:** the game camera can only turn as fast as the game's right-stick look allows.
- **Interior shading is buggy in AER:** some shaders don't work well with alternating-eye rendering, most visibly in
  interiors. Not looked into yet.
- **The HUD isn't shifted per eye** (2026-12-14 log): the per-eye shift finds no HUD draws to move, in AER or in normal
  stereo. In normal stereo only the small IPD part is missing; in AER the off-centre frustum's part is too, so the HUD
  sits wrong there. Its size in AER is now matched to normal stereo.
- **Frame spikes:** in the 2026-12-14 log the worst one (0.9 s) came at a cutscene camera cut, with video memory
  briefly at 98% of a budget Windows had lowered to 20 GB.
- **Standing still, the body's turn is only in our pose** (First Person Head Bone): other players see your real
  facing once you move. The game's own turn in place isn't used yet.
- **Special moves** are recognised by the game's action classes found so far (jump / vault, going prone); climbing
  and vehicle entry aren't identified yet.
- **Thermal lights up your own body, goggles and helmet.** The heat comes from each material's own shader, and
  removing it for the player isn't solved.
- **NVG parts** are learnt with a brief blink per session and model: the goggles can't yet be identified from their
  mesh data directly.
- **Game reticles** have to be learnt once per optic and mode, by aiming with the game's own ADS camera.
- **The optic body vanishes with the eye right at the eyepiece** (as in the game's own ADS). The see-through glass is
  the optic's full-detail model (LOD 0); "Scope glass clears within" writes the optic mesh's LOD 0 distance so it
  clears at the hip too. The body's near-eye cut is separate (probably its material or GPU culling) and is parked;
  the test code is in `tools/diagnostics/optic_tests.cpp`.
- **Vehicle controls are a first version:** nothing is drawn for the wheel, bars or stick, and the dirt bike didn't
  steer with the handlebars in the last test.
- **Out of video memory:** one session ended with Windows reporting it during a cutscene video, about 70 minutes in,
  and the game crashed. No leak was found in the mod's own resources; the log now records video memory use every
  10 s ("video memory:") to catch it.
- **Body mesh hiding** matches the author's character's piece ids; other characters' face, hair or headwear fall back
  to the piece's position and can hide the wrong part (the "mesh hide" log line lists them).
- **The Erewhon shop menu** (page 0x18) is shown flat and its UI is not IPD-offset per eye.
- **Weapon profile key:** the gun's skeleton is read once per gun entity, so swapping an attachment on the same gun
  doesn't re-check the key.
- **First Person Immersive** isn't maintained for now; First Person Smoothed pins the head, so the head loses the
  movement animation (by design).
- **HUD elements** can't be placed one by one yet.
- **Co-op is untested:** whether the shots from the gun are authoritative for other players is unknown.
- **Render scale and the graphics baseline** apply after a game restart. The baseline looks for GRB.ini under
  `%USERPROFILE%\Documents`, so a redirected Documents folder isn't found.

**Planned:** the game's own turn in place for exact body turning; weapon selection from the grip slots without
keyboard input; screen prompts (loot, grab body) on the off-hand grip; no thermal glow on your own body; identifying
the goggles without the blink; climbing and vehicle entry as special moves; HUD elements placed one by one; reload
sound, charging handle and bolt lock.

## Files and diagnostics

Everything the mod writes goes into the game folder and starts with `bpvr`.

- `bpvr.log`: the log ("Log level": 0 errors, 1 events, 2 all).
- `bpvr_crash.log`: any fault's module and offset, registers and `GRB.exe` stack (a vectored exception handler).
- `bpvr_settings.ini`: your settings and profiles. `bpvr_reticles.txt`: the reticles learnt and discovered.
- `bpvr_actions.json`, `bpvr_bindings_*.json`: the SteamVR action manifest and default bindings, written at connect.

Diagnostics, all in the dashboard:

- **Left column, Diagnostics:** "Record animation inputs (10 s)" (logs every animation graph input that changes),
  "Trace the culling inputs" (`bpvr_culltrace.txt`; shares its hooks with the NVG lens cut), "Trace a button" (holds
  d-pad right or RB back for 0.5 s and logs what it changes), "Watch weapon selection writes", and "Save thermal
  shaders (bpvr_thermal)" (saves every pixel shader that reads the thermal flag, for the player-heat work; on for
  now).
- **Left column, HUD:** "Write UI list (bpvr_ui.txt)", "Find UI players (memory scan)".
- **Centre column, Skeleton tools:** "Bone motion log (test)", "Write mesh list (bpvr_meshes.txt)", "Skeleton viewer
  (left hand)", "Write bone list (bpvr_bones.txt)".
- **Right column:** "Reload trace (test)" (Reload); "Optic (press: list the gun's parts)" (Weapon profile).
- **In the log:** "game camera check" (camera vs head vs gun), "TAA (5 s)" (TAA runs and history resets per eye),
  "mesh hide" (each body piece's id, slot and state), "action watch" (each game action that starts and ends, to name
  special moves), "video memory", "third person head", "no auto cover", "reticle reader", "controller tip", and
  world-marker frame dumps after an A press (`bpvr_hud_draws.txt`).
- Retired diagnostics that are no longer built are in `tools/diagnostics`.

## Building

```powershell
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\build.ps1"     # -> src\dll\build\dxgi.dll
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\install.ps1"   # copies dxgi.dll + openvr_api.dll into the game folder
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\install.ps1" -Uninstall
```

- Built with the Visual Studio 2022 C++ tools. `install.ps1 -Game <folder>` takes another game folder.
- `src/dll`: the proxy DLL. `src/vr`: shared maths and the standalone hands-layer prototype. `src/tests`: offline
  tests (`build_tests.ps1`, `build_skeleton_test.ps1`, `build_manifest_check.ps1`).
- `third_party`: MinHook and OpenVR. `src/dll/third_party/smaa`: SMAA (MIT). The shaders in `src/dll/shaders` are
  compiled to headers with `fxc`.
- `configs`: settings snapshots per version. `tools`: Ghidra scripts, shader extraction, bone hashes.
- `FUNCTION_MAP.md`: the reverse-engineering notes, with every game address used.

## How it works

Nothing in the mod patches game code (Denuvo). The only hooks are on system DLLs: Present in `dxgi.dll`, the XInput
DLLs the game loads, the window-size function the engine imports from `user32.dll`, and Direct3D 11 device and
context methods (draws, shader and target binds, shader and view creation, Map, compute dispatch). Game objects are
changed only by data writes, by game functions called directly, by per-object vtable copies (a data pointer swapped
to our copy of the table), and by guard pages with an exception handler. The DLL imports only `d3d11.dll`,
`USER32.dll`, `GDI32.dll` and `KERNEL32.dll`; `openvr_api.dll` is loaded at run time.

1. **Startup.** It hooks XInput and Present, then checks the first bytes of each engine function it calls against the
   analysed build. If they don't match, stereo stays off (input still works).
2. **SteamVR** is connected at the first Present, as a scene app, once `vrserver.exe` is running. Until the player
   camera is up, the game shows on the flat screen.
3. **Gate.** "Player camera active" means camera mode 3 at `[GRB.exe+5A65B68]+0x5C`, a local player at
   `[[GRB.exe+5B5F4E8]+0x298]`, and the main view on the main output. It has to hold for "Stereo starts after" before
   stereo starts and fail for "Stereo stops after" before it stops (0.5 s each).
4. **Frame callback.** A shadow vtable on the static object `GRB.exe+597FB20` (slot `+0x10`) runs every frame sync:
   after the engine has written the camera into the main view, and before the frame is handed to the renderer. If it
   never fires, the views are driven from Present instead, which isn't frame-synced.
5. **Two views.** The engine's own factory creates a second view, which is added to the main output. The two sit side
   by side (viewport mode 4) and share the camera entity. In alternating eye one of them is skipped each frame.
6. **Eye pose.** Each eye gets the view base (the Head bone in first person, the game camera in Third Person), the
   headset's rotation and position relative to the recentre point, and the eye offset from SteamVR.
7. **Body.** The player's skeleton is found from the player entity's components, and the mod writes its pose after
   the animation has run: full-body IK from the headset, arm IK to the controllers, the gun on the controller.
8. **Submission.** Present copies the back buffer into one of three shared keyed-mutex slots, without ever waiting. A
   worker thread with its own D3D11 device calls WaitGetPoses, updates the input, and submits the newest slot to
   both eyes, each with its bounds and the head pose the frame was rendered with.
9. **In the frame.** The HUD offset per eye, the optic windows, the NVG lens cut, SMAA and sharpening are done in the
   Direct3D hooks and at Present.

## Versions

### Since alpha 3

Built 2026-12-13 and 2026-12-14. Not yet tested in game unless marked.

- **Third Person remade:** the game's animation except the head and neck, which follow the headset; the game's own
  reticle aim, steered by where you look.
- **Conversations:** first-person switches for the dialogue blur, camera and backdrop (tested: the blur is gone and
  the cuts no longer move the view), and "Conversations in third person", now the default.
- **Optics:** Optic Alternate, switched by the scope's own mode (tested); the game's reticles in our optics, with a
  choice per optic; new optics start Holographic.
- **Thermal:** "Thermal look" with white hot and black hot.
- **Vehicles:** the view held steady in a seat ("Seat: head position smoothing").
- **No auto cover** in first person.
- **Reload:** the pouch magazine snaps into the hand.
- **Chest facing:** the target between the hands moves up and forward when the hands hang low.
- **Cutscenes** (2026-12-14): recognised from the game's cinematic manager and input action set; in stereo with the
  game camera's whole transform, or on the flat screen ("Cutscenes", Game effects).
- **Body pieces on any character** (2026-12-14, experimental): a piece whose id isn't one of the listed ones is no
  longer placed by its position among the pieces (that hid the legs on new characters). It is grouped by the bones it
  is skinned to and follows the Head, Shirt, Arms or Pants switch. Later the same day: the bones come from the piece's
  own bone list, and a piece that fits no group goes to "Other pieces", so every piece can be hidden.
- **Later on 2026-12-14** (untested): cutscenes keep your eyes in the head while the scene camera is close; the
  back menu and conversations no longer count as cutscenes; in First Person Head Bone the game camera follows your
  look (world markers stay put on head turns), a seat's straight-ahead is the seat's own forward, Body Follows walks
  the body under your head, and a hand by the torso holds the chest still. Grips, grip slots, the two-hand grip and
  the magazine grab no longer lag behind the controller while moving.
- **Settings:** "Hand-off to the game" and "No auto cover" moved to the centre column with one value for every
  profile; the NVG learning rows moved under Night vision; "Adjust animation for:" steps are 0.01.
- **Diagnostics:** removed the glass hunt, heat hunt and heat test, NVG draw finder, args buffer log, NVG piece hide,
  shoulder side watch and the reticle hunts; added the video memory log, "Watch weapon selection writes" and "Save
  thermal shaders".

### alpha 3 (2026-12-13)
- **First Person Head Bone** becomes the default view profile: camera on the Head bone, the headset driving the head
  and the body through full-body IK, head direction (view from your turn + headset, chest to the hands, legs to the
  movement), per-part animation strengths, smoothing and full animation in special moves (from the game's action
  manager).
- Hands: the wrist at the controller's base, the grab point at the controller's middle; the grip slots and the
  weapon's boxes drawn where they're tested; shots follow the gun in this mode (the pose is read once a frame).
- NVG lens holes, night vision through the lenses, per-NVG profiles; thermal in both eyes, faked lens-only thermal.
- Built-in defaults regenerated from `configs/alpha3-2026-12-13/bpvr_settings.ini`.

### v0.85 (2026-12-07)
- View profiles, body slots, weapon profiles, HUD per eye fixes, built-in defaults, the game graphics baseline.

### v0.8 (2026-12-06)
- Custom move speeds (posture stat hook), the Shooter Stance (graph mask 7: the shooter pose facing the camera, the
  capsule following it), the custom ADS state (now part of the Shooter Stance), body offsets in the body's facing
  frame (fixed the chest pushed forward with the weapon stowed).

### v0.75 (2026-12-03)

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

## History

Build notes from the first weeks (2026-11-24 to 2026-11-27), kept as they were written. Later changes supersede parts
of them; the sections above describe the mod as it is now.

### Changes after the first test (2026-11-24)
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

### Changes after the third test (2026-11-24)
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

### Changes after the fourth test (2026-11-24)
- **The eyes follow the animated head.** The pose the search found was a local one: each bone is relative to its
  parent, so only root-level helper bones came out at the right place. The search now finds that pose's animation
  instance. Every frame the DLL asks the engine for the instance's global pose (GetGlobalPose `GRB.exe+AE2EB0`) and
  takes the head cluster there.
  - The log tells whether the global pose's bones read as world positions or need the entity's transform.
  - Every 5 s it logs the head's height above the player's position, so crouch and prone show up.
- **Conversations stay in stereo** (page 0x17). The vendor's shop page (0x18) still goes flat.
- **The headset screen ignores the frame's alpha.** 3D content composited into menus, and the world behind a
  conversation, has alpha 0 in the back buffer. SteamVR showed those areas as holes onto the black background.

### Changes after the fifth test (2026-11-25)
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

### After the sixth test (2026-11-25)
- **TAA works in stereo.** The right eye renders 2 px shorter, so the renderer's size-keyed pool can't hand each eye
  the other eye's history. Without that, the near character showed a translucent sideways copy. This is on by
  default: "Keep the eyes' TAA apart" (left column, Rendering). The headset crop allows for the 2 rows.
  "Temporal injection" AA looks worse.
- **Skeleton search.** The structural owner search found nothing live, so:
  - the owner check is looser, and the log shows near misses;
  - a fallback starts from the local pose sitting exactly at the player and accepts its animation instance only if
    the instance points back at that pose, carries the same bone count and already has a global pose.

### Eleventh build (2026-11-25)
- **"Game supersampling"** (Rendering, 1.00–2.00, applies after a restart): the game's own supersampling beyond its
  50–100% slider. It's written into `GRB.ini` at DLL load, before the game reads it. Back to 1.00 undoes the
  override. The log shows the value the game ended up with.
- **"Volumetric fog"** and **"Screen-space shadows"** fully off (Game effects). Live, screen-space shadows came out
  wrong in the right eye (dark patches).
- **GI flicker** happens with no motion at all, in the bivouac. So it's the two eyes feeding one GI state, not the
  view; the hold-and-refresh stays.
- The log counts frames in which the engine skips an eye's view (the right-eye blackouts).

### Tenth build (2026-11-25)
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

### Ninth build (2026-11-25)
- **Sharpening is the game menu's own again.** The eighth build forced it off along with AA, and the menu kept
  flipping back to off.
- **"Global illumination" on/off added** (hidden setting; off writes 0).
- The log lists the quality presets of global illumination, clouds and water, to read their scales off.
- **Lens flare was already off in the game,** so it isn't the flicker.

### Eighth build (2026-11-25): game effects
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

### Seventh build (2026-11-25)
- **The skeleton was not found in the sixth test.** The near misses were the engine's static empty-container
  placeholder, and the 5 cm fallback missed a moving player. So that run's IK test had nothing to raise, and first
  person was off.
- **Fallback, widened.** It takes local poses within 0.5 m, with 30–600 bones and the root bone at the pose's origin.
  It logs every pointer to them, with what an animation instance would hold around each.
- **Path discovery.** Each pointer location is matched against every object the player's components reach, up to two
  pointers deep. The log line `PATH: local pose … = [[component N (vtable) +X] +Y]` gives the real chain to hard-code.
- **Shake test.** Dashboard: "Right eye TAA jitter": 0 = game, 1 = same as left, 2 = off. Both views' primary flag,
  TAA jitter flags and scene flags are logged every 10 s.

### TAA and IK tests (2026-11-25)
- **TAA.** Each eye's previous-frame matrices, jitter and feature-resource table turned out to be its own. The
  remaining suspect is a texture pool swapping the two same-sized eyes' history textures.
  - The log reports, every 5 s, how many feature slots both eyes share and how many swapped between frames.
  - Dashboard (left column, Diagnostics): "TAA test: right eye 2 px shorter", applied at stereo start.
- **IK groundwork.** Dashboard (centre column, IK tests): "Raise the skeleton 0.3 m".
  - 1 raises every bone of the global pose; 2 raises the local pose's root.
  - The question it answers: does the rendered body, and the gun, follow a pose the DLL writes?
  - The log also says how often the global pose actually changes from one frame to the next.

### What the first build did (2026-11-24; its steps 3-5 are superseded by the changes above)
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

### Known limits of the first build (2026-11-24; superseded by "Known issues" above)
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
