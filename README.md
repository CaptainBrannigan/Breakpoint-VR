# Breakpoint VR (Beta 3, 2026-12-31)

A VR mod for Ghost Recon Breakpoint on SteamVR, for both of the game's versions: DirectX 11 (`GRB.exe`) and Vulkan
(`GRB_vulkan.exe`, new in Beta 3). The game renders in stereo, and in first person you
get a body that follows the headset and controllers, shots that follow the gun, manual reloads, working optics,
night-vision goggles you look through, and vehicle controls. Every setting is in the SteamVR dashboard tab
"Breakpoint VR".

**Status:** beta 3 (2026-12-31), summarised under [Beta 3](#beta-3-2026-12-31): the Vulkan version of the game, the chest
ATAK, the game's HUD on the ATAK in both versions, and fixes. Earlier, beta 2 (2026-12-24, tag `beta-2`). Tested in game for beta 2:
weapon feel, the M4's reload mechanism and the grip boxes, the Armaros drone's aim, the launcher in the hand, analog
vehicle throttle, glass near the eye (All glass, Faded) with and without night vision, and the scope render. Built but not
yet tested in game: pistol aim, the one-control analog trigger on foot, the belt-fed reload with its new boxes, and the
whole-view binoculars (the first, eyepiece version was tested). See [Performance](#performance) for what costs
frame rate.

## Visual quality: resolution first

**Resolution is by far the biggest thing for how the game looks in the headset, far more than anti-aliasing,
sharpening or any graphics setting.** Set it before anything else.

 - **Dev Note:** With a 4090, AER with 2x history at a SteamVR resolution of 3300x3500 seems to give me the best visual to performance balance with 70-80fps (90 in Erewhon). Above 70 seems to be significantly smoother than below. I have not much tested a lower resolution, and I don't think I can notice any higher resolution, but if you have a wired connection and higher bitrate you may want to verify that yourself. DLAA completely fixes aliasing at the cost of roughly 7fps for me, but I find the AA history at 2x to be good enough (in splitscreen stereo DLAA is somewhat essential as aliasing is far worse, but there is no AER feeling and it performs better than the second render pass stereo)
 
**Since 2026-12-23 the resolution comes from SteamVR's resolution slider, not from your monitor.** Each eye is rendered
at exactly the per-eye size SteamVR recommends (its "Render resolution" slider), whatever the monitor or window size --
a 1080p monitor gets the same headset image as a 4K one. The mod has no resolution setting of its own any more (the
old "Render scale" row is hidden; see below).

- **How to set it:** SteamVR -> Settings -> Video -> Render resolution: set it to **Custom** (not Auto: Auto picks a
  value from your GPU and can change between launches) and move the slider. Either globally, or for Breakpoint only
  under "Per-application video settings" (Breakpoint shows up there once it has been run with the mod). The dashboard's
  "Resolution per eye (SteamVR's slider)" row (left column, Rendering) shows the size this session uses.
- **Restart the game after moving the slider.** The size is fixed when the game makes its swap chain at launch (live
  resizes broke the engine's sizes before). If you move it while playing, the log and the row say "restart to apply
  SteamVR's new resolution".
- **Start SteamVR before the game.** The mod reads SteamVR's size when the game makes its swap chain and waits up to
  6 s for it. If SteamVR isn't running by then, that session falls back to the old way (the window size x the hidden
  "RenderScale" ini value, 2.0 by default) and the row says "FALLBACK". Restart with SteamVR running.
- **Matching the old default look.** The old default (4K window, render scale 2.0) rendered 3840 x 4320 per eye. SteamVR's
  percentage counts *pixels* (area), not width: 200% is about 1.41x on each side. On a Quest 3, whose 100% is about
  2064 x 2208 per eye, 3840 x 4320 is about 3.64x the pixels, so **roughly 360-370%** gives the same pixel count (about
  346% matches the old width, about 383% the old height; SteamVR keeps its own aspect, so no single value matches both).
  Check the log line "resolution: SteamVR recommends WxH per eye" and adjust; your headset's and SteamVR's 100% may
  differ. The old default on a 1080p monitor was only 1920 x 2160 per eye, a little under a Quest 3's 100%.
- **The cost is the pixel count.** If you need frame rate back, lower the game's own graphics settings before you lower
  the slider.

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
- **DLSS / DLAA** (2026-12-18, untested; NVIDIA RTX only, off by default) is the other alternative: DLAA replaces the
  TAA's smoothing at full resolution, and the DLSS modes render each eye smaller and let DLSS rebuild it, for frame
  rate. It works in normal stereo and (since a later 2026-12-18 build, untested) in alternating eye. See "DLSS / DLAA"
  under Stereo and image.
    - Update: DLAA is a complete fix for AA in Breakpoint, at the cost of 10%+ fps. AER with 2-4x AA history is my recommended setup, at the cost of slight ghosting of meshes.
- **Ambient occlusion is one of the heaviest settings at high resolution.** Its cost grows with every pixel, so at
  render scale 2.0 and up it eats a large share of the GPU. Turn it down or off first. Most other graphics settings
  (textures, level of detail, vegetation, shadows) can stay fairly high with a much lighter impact.
- Sharpening and AA are fine-tuning. If the image looks soft or crawls, check the render scale first.
- **Muddy or washed-out image (2026-12-17 investigation, in the order worth testing):**
  - **Variable-rate shading** with narrow rings shades most of what you see at 2×2 or 4×4. Turn it off to compare, or
    widen the rings a lot.
  - **The game's own sharpening isn't only a sharpener.** Its shader also adds a frame-varying noise that darkens
    pixels (a grain) and ends with a saturation step. Turn it off in the game menu and use "VR sharpening" (about
    0.3-0.5, limit 0.05-0.1) instead; never stack the two.
  - **Bloom** (game menu) glows over the whole image and flattens contrast and colour.
  - **Vignette** (Game effects): every gameplay frame's tone map darkens the left, right and top of each eye. The game
    has no switch for it; the mod's toggle does.
  - The game has no film grain or lens dirt effect of its own. Its chromatic aberration exists but isn't seen in normal
    play (most likely only on damage or flashbangs).
  - Ruled out: the mod's copies (pixel for pixel), the colour format sent to SteamVR (no gamma washout), depth of field,
    motion blur and fog blur (all off).
- **Coarse terrain at render scale 2.0:** when the GPU is the limit, the ground can stay blurry until a menu opens.
  See "Low-detail terrain" under Known issues and "Max frames queued ahead".

## Performance

What costs frame rate, what buys clarity, and what is free. Measured on an RTX 4090 with a Quest 3 over Steam Link unless
noted; your numbers will differ, the order won't.

**The biggest costs: anything that renders the scene again.**
- **Stereo method.** The game draws the world once per *view*, and a view costs far more than its pixels (culling, shadows,
  sky, fog, TAA). **AER** (one eye per frame, the default) is the lightest. **Splitscreen Stereo** (both eyes every frame in one
  image) and **Stereo** (both eyes every frame, the second eye through a separate render) both draw every eye every frame:
  Stereo runs at about half AER's frame rate, Splitscreen a little better than Stereo. Both eyes every frame can still feel
  smoother at a lower frame rate than AER, so judge by feel, not only the counter.
- **Magnified optics with "Scope render".** The sharp scope picture is a second, narrow render of the world: about 4 ms of GPU
  per rendered scope frame (roughly 20 fps at 1024 px, rendered every frame). "Scope render rate: Every 2nd frame" halves that
  (about 2.4 ms on average, ~10 fps). Its size barely matters (256 to 1024 px cost about the same -- the cost is the extra view,
  not its pixels), so use 1024. It only runs while you aim through a magnified optic. With it off, magnified optics enlarge the
  eye's own picture instead: nearly free, but softer at high power.
- **Resolution (SteamVR's slider).** The cost is the pixel count. This is also the single biggest thing for clarity, so give it
  priority over every other setting below.

**Next: the game's own graphics settings at high resolution.**
- **Ambient occlusion** is the heaviest per-pixel effect: turn it down or off first.
- **Volumetric fog** costs a lot and mostly washes the image out in VR; off is better on both counts.
- Textures, level of detail, vegetation and shadows can stay fairly high for much less.

**Anti-aliasing and upscaling.**
- **DLAA** (RTX) gives the sharpest, steadiest image of the AA options; it costs a few fps more than the game's TAA (about 74
  vs 80-90 in one test).
- **DLSS** renders each eye smaller and rebuilds it: frame rate back, but distant detail gets visibly blockier. Prefer a little
  less SteamVR resolution with DLAA over DLSS when you can.
- TAA history ("4x") noticeably steadies head-turn shimmer.

**Small wins worth keeping on.**
- **Column trim, both eyes** (Rendering): skips what the headset can't show; about 8-9% faster. Trimming only the right eye
  is slower; use both.
  - ** Update: ** Column in both eyes introduces visible object culling in the right eye
- **Row trim:** the same for rows; no visible artefacts in testing.
- **Wait for GPU readbacks:** keep it off.

**Free or nearly free (no measurable cost).** Weapon feel (lag, recoil, haptics), reload mechanics, pistol aim, glass near the
eye (a shader swap on glass draws only), binoculars (one copy of the image while they're up), analog triggers, the AI Tuner, the
grip-slot boxes (drawn only while "Show grip slots" is on).

**For clarity, in order:** resolution > AER or Splitscreen at a good frame rate > DLAA (or TAA with history) > glass near the eye
(All glass, Faded: clearer optics, windscreens and glasses) > VR sharpening (about 0.3-0.5, never together with the game's own
sharpening) > vignette and bloom off.

## Installation

Copy over the provided **dxgi.dll** and **dinput8.dll** (the same file under two names) and SteamVR's 64 bit **openvr_api.dll** ([your drive letter here]:\Steam\steamapps\common\SteamVR\bin\win64) to the game directory.
dxgi.dll is the mod in the DirectX 11 version (`GRB.exe`), dinput8.dll the mod in the Vulkan version (`GRB_vulkan.exe`; Steam's
launch dialog: "Ghost Recon Breakpoint - Vulkan"). Both can stay installed: each copy only runs in its own version and otherwise
just passes the game's calls on. Both versions share one settings file.

- SteamVR has to be running: the mod connects to it and never starts it itself. If it isn't running yet, the mod waits
  for it.
- For DLSS / DLAA (optional, NVIDIA RTX only; 2026-12-18) also copy the provided **nvngx_dlss.dll** (NVIDIA's DLSS
  runtime) next to dxgi.dll. Everything else works without it; the "DLSS / DLAA" row then says why it's off.
- To remove the mod, delete those files (dxgi.dll, dinput8.dll, openvr_api.dll, nvngx_dlss.dll) from the game directory. Its own
  files there all start with `bpvr` (settings, log, bindings, and the `bpvr_ngx` folder NVIDIA's NGX writes once a DLSS
  mode was picked) and can be deleted too.
- From source, `install.ps1` does the copy (see Building).
- **Vulkan version (Beta 3):** the same DLL as **dinput8.dll** next to dxgi.dll (above). Then
  start the game's Vulkan version (Steam's launch dialog: "Ghost Recon Breakpoint - Vulkan", i.e. GRB_vulkan.exe). Each copy picks
  its role from its own file name: dxgi.dll is the mod in GRB.exe (DX11), dinput8.dll is the mod in GRB_vulkan.exe, and every
  other copy only passes the calls on.
  - If another mod already uses dinput8.dll (a plugin loader), install.ps1 keeps it as `dinput8.dll.bpvr_original`, and the mod
    passes the game's calls to it. That other mod then starts at the game's first DirectInput8Create rather than at process start,
    so a loader that must start with the process may not work. Moving `dinput8.dll.bpvr_original` out of the folder turns it off
    again.
  - The Vulkan build needs the game in borderless or windowed mode. In exclusive fullscreen (GRB.ini WindowMode 2) it keeps the
    window's own size, so there is no eye-sized buffer, and logs it.
  - See Versions for what the Vulkan build can and can't do yet.

## Setup

- **The game's ADS view option must be first person** (not over the shoulder). The ADS features were built and tested
  with first-person ADS only.
- **Window Borderless (a windowed swap chain) is needed for SteamVR's resolution.** The mod sizes a windowed swap chain
  to SteamVR's per-eye size (larger or smaller than the window); in exclusive fullscreen the buffer stays at the
  monitor's size whatever SteamVR asks. The log's first `Present:` line says `windowed` or `fullscreen`.
- **Game graphics baseline** (left column, Rendering, "Apply the game graphics baseline"): writes the author's game
  graphics settings (`configs/defaults-2026-12-18/GRB.ini`) into `Documents\My Games\Ghost Recon Breakpoint\GRB.ini`,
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
  `configs/beta-2026-12-14/bpvr_settings.ini`; the game's `GRB.ini` of the same day is in that folder too): every
  key, the four view profiles, and the weapon, optic, NVG and vehicle profiles. `bpvr_settings.ini` in the game folder
  is read over them, so a key it lacks keeps the built-in value. The default view profile is **First Person Head
  Bone**.

## Features

### Stereo and image

- **Two views (the default):** the engine's own two views side by side, both eyes every frame. Each eye renders a
  centred frustum a little wider than it needs, and its exact shape is cropped out when the frame is submitted, so
  the projection is right without stretching. Since 2026-12-18 the rows above what the eyes show aren't rendered at all
  ("Trim unseen rows (two views)", below; on by default, untested).
- **Alternating-eye rendering (AER):** (2026-12-20: AER inside two views -- the "Alternating-eye rendering" and
  "Alternating eye in vehicles" rows -- is REMOVED. AER is now "Stereo method" = "Frame-sequential (no split screen)",
  below: one eye per frame in the game's own full-screen view. What follows still describes it, and its helper rows act
  in it.) One eye per frame, with that eye's exact off-centre frustum; the pair shares
  one head pose and goes to SteamVR together (in First Person Head Bone too since 2026-12-14: before that the right eye
  was drawn one frame later in head rotation than its pose, which made AER judder on every head turn). Each frame costs
  about half, but each eye updates at half the rate and its AA is weaker. Its helpers (left column, Alternating eye
  (AER)):
  - ("Sun tiles: eye's frustum" moved to Rendering on 2026-12-18: it now serves both modes. See below.)
  - "Wait for GPU readbacks" stops rocks and plants vanishing for single frames. AER only since 2026-12-14 (in normal
    stereo it took 32-40 s of every minute and caused frame spikes), and each read waits at most "GPU readbacks: wait
    at most" (1 ms by default) before the game skips it. It is off in the defaults; turn it on if AER pop-in bothers
    you.
  - "TAA history per eye" also matters in normal stereo: the game's one TAA object serves both eyes, and without it
    each eye would blend in the other's history. Keep it on in both modes.
  - "AER pair position" (new 2026-12-17, untested; "Own frame" by default): the two eyes of a pair are drawn one game
    frame apart, but SteamVR shows them with one head pose. The right eye already uses the left frame's head rotation.
    Its position, though, is where your head was one frame later. Any head, body or walking movement in that frame is
    added to the distance between your eyes, which makes close things (the gun, door frames) look slightly doubled or
    "off". "Head held (body moves)" puts the right eye where the left frame had your head, moved only by your character's
    own movement since. Only the view moves: hands, gun and body stay where they are. The log's "alternating eye pairs"
    line says, every 10 s, how far the right eye was from where it should be, and how much of that came from walking
    and how much from the head.
  - Three switches to find which effect ghosts in AER (new 2026-12-17, untested, all off by default; each changes AER
    only; off changes nothing). In AER the game's "previous frame" is always the other eye's frame, so effects that reuse
    the last frame can smear between the eyes:
    - "AER: TAA ignores motion vectors": the anti-aliasing moves its history with your head only, never with the game's
      per-object motion. Those motion vectors are measured against the other eye's frame in AER. If grass, leaves,
      water or your arms stop ghosting with this on, they were the cause. Moving NPCs may then smear a little more.
      (2026-12-18: with it on, "AER: motion vectors per eye" below can't show anything; turn this off to try that
      row. Its note then says "hides 'motion vectors per eye' -- turn off".)
    - "AER: jitter pattern": the anti-aliasing's tiny per-frame image shift. The game's own pattern gives each AER eye
      only every second step (with some patterns, one fixed position: no anti-aliasing at all). "16 samples" or "8
      samples" give both eyes a full set. Needs "TAA history per eye" on; the note says what is in effect.
    - "AER: bent-normal history off": the ambient shadowing (bent normals) keeps one history for both eyes in AER. With
      this on it keeps none, so it can't carry the other eye's shading over. Aimed at the "interior shading" problem.
      The note says when the game isn't running that effect at all (then this switch can't matter).
  - "AER: motion vectors per eye" (new 2026-12-18, untested; Off by default in this test build): the fix aimed at the
    hands and gun looking "a bit shimmery ... like they aren't always there" in AER with "AER: TAA ignores motion
    vectors" on. The game's motion vectors (how far each pixel of a moving thing moved since the last frame; the
    anti-aliasing uses them to find it in its history) are measured against the last frame, which in AER is the other
    eye's. So each eye's history is fetched from about one eye-distance to the side. "TAA ignores motion vectors" only
    hides that: the hands and gun, which move with your head, then have no motion vectors to follow and shimmer. This
    row gives each eye its own last frame's camera instead. It is written into the game's per-pass constants on their
    way to the GPU (the previous camera only, in AER only), and each upload is changed only after it passes a set of
    checks; the rest keep the game's values. Normal stereo and the flat screen are never changed. Choices:
    - "Same eye": with the head still, or only the head moving, the vectors are about exact. While you walk or strafe,
      each object's own movement is still measured over one frame where the camera now spans two: on the gun and hands
      at a jog that is about as large as the error it removes.
    - "Same eye, characters follow the player": also adds your character's own step between the two frames for
      characters (your body, hands and probably the gun, and other characters), so walking and strafing are right for
      your own body. Other characters then get their movement relative to yours: better for squadmates moving with
      you, slightly worse for standing NPCs, small at a distance. Turning with the stick isn't compensated.
    - Needs AER, "TAA history per eye" on, and **"AER: TAA ignores motion vectors" off** (with it on no pixel uses the
      motion vectors). Turn on "AER: bent-normal history off" with it when the game runs its bent-normal AO (its
      highest AO settings): that AO moves its one shared history by the same motion vectors.
    - The note says what is in effect: "the other eye's vectors (AER only)" (Off), "needs 'TAA history per eye'", "on;
      acts in AER only", "hidden: 'TAA ignores motion vectors' is on", "on: P of N passes / 10 s" (acting), "on:
      nothing patched (see log)" (every upload failed a check: send bpvr.log).
    - With the row Off the log still says every 10 s in AER what it would do ("MV per eye ... would patch"), and in
      normal stereo it checks the method against the game's own values ("MV prediction").
  - "AER: correct world markers per eye" (new 2026-12-17; on by default, untested live; turn off if markers look wrong
    in AER): puts world markers (tags, objectives, pings) on their targets in each eye in AER. See "HUD and world
    markers".
- **Eyes lead the movement by** (left column, Rendering; 0 frames by default, new 2026-12-14, untested): if the eyes
  trail the body while you move (on a motorcycle, in free fall, running), the views are written this many frames of
  the last frame's movement ahead. Only the view moves; the hands, grips and optic stay where the game has them. The
  log's "render-time position" lines measure how far ahead the character already is when a frame is drawn, and the
  row's note shows that in frames. Compare 0 and 1 while riding straight at a steady speed. (It replaces "Eyes on the
  body's current position", which turned out to change nothing: the eyes already came from the character's position.)
- **Variable-rate shading** (left column, Rendering; NVIDIA RTX only, off by default, new 2026-12-14; tested: the driver
  takes it on the game's scene passes):
  lowers the shading rate towards the edges of each eye during the game's scene pass (its G-buffer) only: full rate
  inside "VRS: full rate within" (55% of the eye's half-size from its centre), 2x2 out to "VRS: half rate within"
  (85%), 4x4 beyond. Edges and geometry stay full resolution; textures and lighting detail get softer out there.
  Lighting, post effects and the HUD are never affected. In normal stereo the centre is the image's centre, which is
  each eye's straight-ahead there. In AER (since 2026-12-17, untested) each eye gets its own centre at its own
  straight-ahead direction, and the rings sit at the same angles as in normal stereo. Before that AER used the image's
  centre too, which in AER is about 15° outward and 13° below the eye's straight-ahead: the sharp area was cut to about
  17° toward the nose and 20° upward. That is the "foveation cut in half" seen in AER. Uses NVIDIA's NVAPI
  (`third_party/nvapi`, MIT). The note says whether the GPU supports it and how many scene passes it ran on.
  - "VRS: alpha-tested at full rate" (on by default, new 2026-12-18, untested): coarse shading decides a cut-out
    material (fern and grass leaves, fences, dither fades) once per 2x2 or 4x4 block, so leaves turned into blocky
    stair-steps that crawl when you move your head. With this on, every shader that cuts pixels out (or writes depth)
    is drawn at full rate, and the rest of the scene keeps the coarse rate. The note shows how many such shaders are
    known and the share of scene draws at full rate. It only does anything while "Variable-rate shading" is on.
- **TAA history in motion** (left column, Rendering; "The game's" by default, new 2026-12-18, untested): the game's
  TAA keeps less and less history the faster the image moves. At about 37 fps a slow head turn already moves the image
  6 to 19 pixels a frame, so the TAA keeps almost none and the raw, jittered frames show: the shimmer on head turns.
  "2x longer" and "4x longer" make it keep its history up to twice or four times the motion. The still world stays
  correct (its reprojection is right per eye); moving people, vehicles and your gun may trail a little more. Works in
  normal stereo and AER.
- **TAA jitter (two views)** (left column, Rendering; "The game's (both eyes the same)" by default, new 2026-12-18,
  untested): the TAA's tiny per-frame image shift. In normal stereo the game gives both eyes the same shift every
  frame, so the whole picture shakes together. "Eyes differ" gives the right eye another of the game's patterns, so the
  two eyes sample different spots. "Off" turns the shift off in both eyes (the TAA still runs, with less smoothing of
  edges). Normal stereo only (AER keeps "AER: jitter pattern"); needs Anti-aliasing and "TAA history per eye" on. The
  note next to the choice says what is in effect, or why it isn't acting.
- **Trim unseen rows (two views)** (left column, Rendering; on by default, new 2026-12-18, untested): in normal stereo
  each eye rendered a picture centred on straight ahead that reached as far up as the eye reaches down. A Quest 3's
  eyes see about 44° up but 55° down, so the top 16% of each eye's picture (694 of 4320 rows at render scale 2.0) was
  rendered every frame and thrown away. With this on each eye renders only the rows it shows, plus 4 spare rows, at the
  same pixel size and in the same places: the picture you see is unchanged and about 16% fewer pixels are rendered.
  The note shows the rows each eye renders ("rows 694-4320 of 4320: 16% fewer") or why it isn't acting ("AER: not
  used", "off"). What comes with it:
  - The game lays its HUD out in the shorter picture and centres it there, about 13° low. The mod moves it back up by
    that much, the same in both eyes, whether "HUD placed per eye" is on or not (menus kept in stereo and subtitles
    too), and the ADS reticle layer with it. World markers are corrected to match; that goes with this row, not with
    "AER: correct world markers per eye", which stays AER only.
  - The night vision lens circles keep their place and size, variable-rate shading keeps its sharp centre straight
    ahead, and the sun tile and AO fixes below work from the shorter picture.
  - The sides aren't trimmed: the game checks what the right eye can see against the left eye's depth picture, so a
    left picture cut at the left eye's own edge would make things in the right eye's outer band vanish.
  - Side effects: with the game's Vignette on, its darkening takes the shorter picture's centre as its own, so the top
    of each eye is a little darker (as in AER). Switching between AER and normal stereo (also "Alternating eye in
    vehicles" getting in or out) or toggling this row makes the game build a new set of render targets: one hitch.
    Effects that look past a pixel (the TAA's history, the AO) now meet the picture's edge just above the top row you
    see, as they already did at the other edges: watch for a thin band at the very top while looking up fast. Turn the
    row off to compare.
- **Trim unseen columns (two views)** (left column, Rendering, right after "Trim unseen rows"; Off / Right eye / Both
  eyes, default Right eye; new 2026-12-20, untested): the sideways twin of the row trim. Each eye's picture reached as
  far toward the nose as the other eye reaches outward, so on a Quest 3 about 19.5% of each eye's columns (the inner
  band, 749 of 3840 at render scale 2.0) were rendered and thrown away. With this on, the chosen eyes render only the
  columns they show, plus 4 spare columns, at the same pixel size and in the same places: the picture is unchanged.
  "Right eye" trims only the right eye: the game checks what the right eye sees against the left eye's depth picture,
  so the left picture keeps its full width (an earlier test with the left cut lost things in the right eye's outer
  band). "Both eyes" trims the left too: offered as a test, since that problem hasn't been seen lately. The note shows
  the columns rendered or why it isn't acting. What comes with it: the HUD, world markers, ADS reticle layer, night
  vision lens circles, frame synthesis, variable-rate shading, the sun tile fix and the AO fix follow each eye's own
  picture. Side effects: with "Right eye" the two eyes' pictures differ in size, so the game keeps a set of render
  targets for each (more video memory: watch the "video memory" log line); it needs "TAA history per eye" on (it stays
  off otherwise and the note says so). Switching it makes the game build new render targets: one hitch.
- **Sun tiles: eye's frustum** (left column, Rendering; on; moved here from Alternating eye (AER) on 2026-12-18, same
  setting): fixes a light leak and a box of small squares in the sun lighting when an eye's view isn't centred on
  straight ahead. That used to be AER only; with "Trim unseen rows" the normal stereo views are off-centre too (up and
  down), so it now works in both modes. With the trim off, normal stereo is centred and it has nothing to correct.
- **AO: eye's frustum** (left column, Rendering; on by default, new 2026-12-18, untested): the game's ambient occlusion
  works out where each pixel is as if the view were centred on straight ahead. With an off-centre view (normal stereo
  with the trim, and AER) its shading comes out slightly wrong, worst on rock and ground seen at a low angle. With this
  on the AO runs a copy of its own shader made for the view's real shape (made once per shape, outside the frame). The
  note shows how often the copy was used ("copy: N of M AO binds / 10 s") or why not. It needs the game's Ambient
  occlusion on. At its highest AO settings the game uses another AO (bent normals) that this doesn't change; the log's
  "SSBN positions" lines check whether that one needs a fix too.
- **DLSS / DLAA** (left column, Rendering; "Off (the game's TAA)" by default, new 2026-12-18, untested;
  **NVIDIA RTX GPUs only**): NVIDIA's DLSS in place of the game's anti-aliasing, per eye.
  - **"DLAA (native)"** keeps each eye's render size and only replaces the TAA's smoothing with DLSS's: aimed at a
    steadier, sharper image with less shimmer on head turns. It costs GPU time (by NVIDIA's figures roughly 2 ms per
    eye at render scale 2.0 on an RTX 4090), so the frame rate goes down a little.
  - **"DLSS Quality", "DLSS Balanced", "DLSS Performance"** render the scene smaller (NVIDIA's sizes: about 67%, 58% and
    50% of the eye's width and height) and let DLSS rebuild the full size: aimed at frame rate. They lower the game's
    internal resolution through **the game's own dynamic-resolution setting** (the one its "Temporal Injection" option
    uses on PC, held at one level while DLSS runs), and put the game's own values back whenever they stop: in menus, at
    Off or DLAA, or if DLSS stops working. When AER switches on or off (for example "AER in vehicles"), they wait until
    both eyes have run once in the new mode, so the picture is at full size for a moment. In cutscenes the game most
    likely renders at full size anyway (its camera override), and DLSS then works as DLAA does there. **Textures are a
    little softer** at the lower resolution: there is no texture detail correction (mip bias) yet. Variable-rate
    shading's rings follow the smaller picture.
  - **The game's TAA keeps running underneath** as the fallback: DLSS's picture is drawn over the TAA's output. Off, or
    anything DLSS can't handle, shows the game's own picture as before, so switching between Off and a mode in place is
    the comparison. While the row is Off nothing of NVIDIA's is started.
  - Needs: an NVIDIA RTX GPU with a current driver, **`nvngx_dlss.dll` next to dxgi.dll** in the game folder (see
    Installation), the game's anti-aliasing on (its menu, and "Anti-aliasing" under Game effects: DLSS takes over the
    TAA's work, with AA off there is nothing to take over), "TAA history per eye" on (Alternating eye (AER) group, on by
    default: it is what finds the game's TAA, in both modes) and the game's HDR off.
  - **Normal stereo (two views) and AER** (AER new 2026-12-18, later, untested). Each eye has its own DLSS, with its
    own history: in AER each eye's DLSS only ever sees that eye's frames (every other frame), never the other eye's.
    Menus, the title and loading screens keep the game's TAA (DLSS doesn't run on the flat screen). Switching AER on or
    off (by hand or "AER in vehicles") starts both eyes' DLSS history again and sets each eye up again at its new size
    (a short hitch).
  - **In AER, the two AER motion rows decide what DLSS gets.** With "AER: TAA ignores motion vectors" on, DLSS gets
    only the camera's (your head's) motion, as the game's TAA does then: the hands, gun and anything else moving will
    probably still ghost or smear. For the hands and gun, turn that row **off** and set "AER: motion vectors per eye"
    to "Same eye" (or "Same eye, characters follow the player"): DLSS then gets each object's own motion, measured
    against the same eye's last frame. With both rows off, the objects' motion is measured against the other eye's
    frame (wrong by the distance between your eyes).
  - **AER jitter:** with the game's own jitter pattern (a Halton pattern; the log showed it with "AER: jitter pattern"
    on "Halton 32", the built-in default) each AER eye only ever samples one half of every pixel sideways, so DLSS has
    less detail to rebuild from. "AER: jitter pattern" "8 samples" or "16 samples" share the samples evenly between the
    eyes. (In normal stereo, "TAA jitter (two views)" Off gives DLSS no jitter at all.)
  - The note shows what is in effect ("DLAA (two-view): N / N evaluates per eye in 10 s", "(AER)" in AER, with ", c
    0.667" when a DLSS mode renders smaller) or why not ("OFF: " and the reason, for the rest of the session; "waiting
    for stereo gameplay (menus keep the game's TAA)"; "the game's TAA lists not usable (bpvr.log)"). If something
    limits what DLSS gets, the note says so after the counts, in a shorter form ("DLAA (AER): N / N per eye; ..."):
    "camera motion only: 'AER: TAA ignores motion vectors' on", "no jitter: 'TAA jitter (two views)' is Off" or
    "half-pixel jitter per eye: 'AER: jitter pattern' 7/8" (7/8 = "8 samples" / "16 samples"). Right after switching
    AER on or off it can show "(two-view, AER)" for one 10 s window.
  - Switching modes, the start of a DLSS mode, switching AER on or off, and in the DLSS modes a cutscene's start and end
    make DLSS set up each eye again: a short hitch. Opening and closing a menu no longer does.
  - DLSS is a trademark of NVIDIA Corporation; this mod includes NVIDIA's DLSS runtime under the NVIDIA RTX SDK license
    (`third_party/dlss/LICENSE.txt`).
- **DLSS model preset** (left column, Rendering; "DLSS's default" by default, new 2026-12-18, untested): which of DLSS's
  models it uses. "DLSS's default" is K for DLAA, Quality and Balanced and M for Performance; J is like K with a little
  less ghosting but more flicker; L and M are sharper and steadier but cost more. Only acts while "DLSS / DLAA" is on;
  a change sets DLSS up again (a short hitch).
- **DLSS jitter sign** (left column, Rendering; "Negated (expected)" by default, new 2026-12-18, untested): how the
  game's tiny per-frame image shift (the TAA jitter) is handed to DLSS. Handed the wrong way round, a still image shakes
  or crawls slightly in place. "Negated (expected)" is NVIDIA's convention; if the picture isn't steady while you stand
  still, try "As the game's", "X negated only" and "Y negated only", and keep the steady one.
- **Resolution per eye (SteamVR's slider)** (2026-12-23): shows the per-eye size this session was sized at and where it
  came from (see "Visual quality: resolution first"). **Render scale** is hidden since then: its `RenderScale` ini key is
  only the fallback when SteamVR's size isn't known at launch. **IPD offset**, and **Near clip plane** (1 cm by default, close enough
  to show a hat brim or glasses in first person; 0 = the game camera's).
- **Submit with render pose:** each frame goes to SteamVR with the head pose it was rendered for ("Render pose lag"
  sets how many frames lie between the two).
- **Resubmit last image every headset frame** (left column, Rendering; on by default, new 2026-12-19, untested): on (as
  always before) the mod hands SteamVR the image it holds again on every headset frame, so SteamVR never sees a late
  frame. Off: only new images are submitted. That is only for A/B tests of a frame synthesis on the headset side that
  starts on late frames (Meta's ASW over Quest Link, Virtual Desktop's SSW); on Steam Link the headset then just shows
  the last image again. "Frame synthesis" frames (below) are submitted either way.
- **Max frames queued ahead** (left column, Rendering; "The game's own" by default since 2026-12-15): how many frames
  the game may queue ahead of the GPU. The game's own value is 1; more only adds latency. (The 12-14 default of 2 rested
  on a wrong guess and is no longer read from older ini files.) It only applies while SteamVR is connected.
- **Terrain tiles: keep unread requests** (left column, Rendering; on, 2026-12-15, untested): the fix for ground that
  stays coarse in stereo until a menu. The game reads which terrain tiles it needs back from the GPU through three
  rotating buffers; in stereo it fills them twice a frame (once per eye), so the one it reads is always still being
  drawn and it never asks for a tile. With this on, a new copy into a buffer the game hasn't read yet is held back
  (at most 3 in a row), so the read succeeds. It never stalls the GPU, and it only acts in two-view stereo. The note
  shows how many are held and read each second.
- **Game effects** (left column; on = the game's own setting, off = forced off): Anti-aliasing, SMAA (SMAA 1x per eye
  at Present; `src/dll/third_party/smaa`, MIT), VR sharpening and its limit (AMD CAS on each eye at Present, with a
  per-pixel limit against shimmer), Screen-space reflections, Lens flare, Vignette (the game's edge darkening, not in
  its menu; off binds its tone map without the vignette; the note shows the strength the colour log measured), Depth of field (the game blurs the arms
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
- ("Alternating eye in vehicles", which switched two views to AER while you sat in a vehicle -- the workaround for the
  headlight crash before the fix above -- was removed 2026-12-20 with the two-view AER.)

### Frame synthesis (2026-12-19, untested)

Built, not yet deployed or tested in game; **off by default**. Left column, group "Frame synthesis" (right after
Rendering). User:
"So motion smoothing doesn't say disabled, it says not supported. So I would first see if we can support motion
smoothing for steamvr, and if not then go ahead and create frame synthesis". SteamVR's Motion Smoothing can't be had on
Steam Link (see "No SteamVR Motion Smoothing" under Known issues), so the mod makes its own in-between frames.

- **What it smooths:** SteamVR and the headset already correct your head's rotation on every headset frame. What steps
  at the game's frame rate is what the game moves: a 120°/s stick turn at 34 fps is a 3.5° jump per image. With this on,
  every headset frame that gets no new game image gets a frame made by the mod instead: the last image moved by the game
  camera's own motion since it was drawn. That is **stick turning** (and the seat's and the head bone's turning) and
  **the camera moving: walking, running, a vehicle**. The speed comes from the last two game images; the frame is
  pushed ahead by the time since the image was first shown (at most "Push a frame ahead at most", and never more than
  one game image's time). It goes to SteamVR with the image's own head pose, so your head's rotation is corrected
  exactly as before.
- **Depth:** for walking, near things have to move more than far ones. The mod keeps a half-resolution copy of the
  depth the game's anti-aliasing (TAA) uses, taken right after its draw, and searches it for what each pixel sees from
  the moved eye. Where the moved eye sees something the image doesn't have (the background just revealed beside a pole
  you walk past), the background next to the edge is stretched over it, never the near object.
- **Held, not moved** (they move with you under stick turning and walking, so their place on screen is right): your
  own gun, hands and body (anything that moves and is nearer than "Own gun / body: moving pixels nearer than"), the
  HUD (marked by the back buffer's alpha), and the optic's window (a magnified scope's whole eyepiece; a holographic
  sight only its dot, the world seen through it moves). Seated in a vehicle or in Third Person every moving thing is
  held.
- **Not made** (the last image is shown as before): menus and the flat screen, cutscenes and conversations, a
  recentre, the first image after a gap or a jump in position, getting in or out of a vehicle, a turn faster than
  720°/s or movement faster than 20 m/s, before the depth has arrived, and while the previous one is still being drawn
  on the GPU.
- **Normal stereo (two views) and AER:** in normal stereo the PC compositor runs at about 69 Hz with every game image
  shown twice (2026-12-19, at 90 Hz), so the mod can add only one frame per image: stick turns and walking move at about
  69 Hz instead of about 34. In AER the compositor holds about 89 Hz and each pair gets 2-3 made frames, which also evens
  out its uneven 3 / 4 frames per pair. With "AER: both eyes at one moment" on, the left eye (drawn one game frame before
  the right) is moved to the right eye's moment, so in AER every headset frame is a made one, a new pair's first too.
- **Rows** (the others show only while "Frame synthesis" isn't Off):
  - "Frame synthesis": Off (the default) or "Camera (turn + walk)". (Planned later: "Camera + hands", "Camera + hands
    + objects".) Its note: "off", "on: waiting for stereo", "on: waiting for the depth textures", every 5 s "N per
    image, GPU X ms, N late (5 s)" (made frames per game image, GPU time per made frame, made frames that weren't
    finished in time), "OFF: " and why (off for the session), or "back buffer format N not supported".
  - "Push a frame ahead at most" (35 ms; 0-60): the furthest a frame is moved ahead.
  - "Own gun / body: moving pixels nearer than" (1.8 m; 0.3-2.5): pixels that move (they write the game's motion
    vectors: your skinned body, hands and gun) nearer than this are held as your own. 1.8 m keeps your feet held when
    you look straight down.
  - "HUD mask": "Back-buffer alpha" (the default) or Off.
  - "AER: both eyes at one moment" (on).
  - "Debug view": Off, "Masks" (your gun and body tinted red, the HUD green, the optic blue, filled gaps magenta,
    unfilled white, outside the rendered picture tinted yellow), "Motion" (how far each pixel moved, as colour), "Ahead
    tint" (warmer the further ahead) or "Freeze on one image" (one image moved ahead for up to 1 s, then the next:
    how far the guess drifts; your head's rotation is still followed, its position isn't). Any of them also runs on new
    images, so the overlay stays steady.
- **Needs:** the game's Anti-aliasing on (its TAA draw is where the depth comes from) and "TAA history per eye" on (it
  is what finds the TAA, as for DLSS); the game's HDR off (an 8-bit RGBA back buffer). DLSS / DLAA on or off both work.
  While it is on, "VR sharpening" keeps the back buffer's alpha (the HUD mask).
- **Off (the default) costs nothing:** nothing is captured, copied or drawn. Only two one-off measurements run once
  per connection: whether the depth can be shared between the game's and the mod's graphics devices, and the back
  buffer's alpha (20 s into stereo). Turning it on during a session remakes the hand-off textures once (at most one
  black frame). On, it uses about 400 MB more video memory at render scale 2.0 (two made frames at full size and the
  half-resolution depth per hand-off slot); its GPU time per made frame is in the log (the aim is under 1 ms).
- **Known limits (milestone 1):**
  - **The hands, gun and NPCs still step** at the game's rate. Next: the hands and gun from the newest controller poses
    (milestone 2), then other moving things from the game's motion vectors (milestone 3, normal stereo only).
  - Moving things within "Own gun / body" (an NPC beside you, plants in the wind) are held, so they shear against the
    turning world; in a vehicle or Third Person every moving NPC is held.
  - **Edges can stretch:** a band about 2 px wide at near outlines while walking, the background filled in beside an
    edge, and at the very edge of each eye's picture the strip a turn reveals (never rendered) repeats the edge's
    pixels. Things thinner than about 6 px may be missed by the depth search when you walk close past them.
  - It assumes the motion goes on: at the start and end of a turn, a sudden stop and the head bob of First Person Head
    Bone it can overshoot a little (never by more than one game image's time).
  - **Normal stereo stays at about 69 Hz** (above) until the compositor's two-frames-per-image lock is found and fixed;
    the log's "SteamVR frame timings" line is there to find it.
  - **The HUD mask is unverified** (the log's "back-buffer alpha" lines check it). If the alpha turns out the other way
    round, everything counts as HUD and nothing moves (safe, but no smoothing); if it isn't clean, parts of the HUD may
    swim with the world or parts of the world stay still.
  - The mod's GPU work has no priority over the game's. When a made frame is still being drawn at the next headset
    frame (the note's "late"), that frame shows it again, or the held image, instead of a new one.

### Stereo method: two images (REMOVED 2026-12-20)

**Removed when frame-sequential was merged to master** (user: "I would like to remove the two view AER and the two image
(experimental), and merge in the sequential frame rendering to master"). "Two images (experimental)" can no longer be
chosen: the "Stereo method" row steps over it, and an ini with `StereoMethod=1` is loaded as two views (or as
frame-sequential one eye a frame if it also had `AlternatingEye=1`), with a "settings: StereoMethod=1 (two images,
removed) -> ..." line in bpvr.log. Its second output (O2) lives on as the right eye of "Frame-sequential, both eyes per
frame" (below); the "two images:" log lines about O2 keep their names. **GPU time per view** (described in this section)
is kept and works with every method. The rest of this section is the branch's description, kept for the record.

Only on the branch `stereo-two-output` (worktree `C:\Dev\VR Mod\Breakpoint\Files-stereo-two-output`). Built
2026-12-19; not yet deployed or tested in game. **Off by default**: until you pick it, the branch renders exactly as
master. User: "Get started on the stereo branch, I'll worry about the performance comparisons" (earlier: "a generic
addition of a second render call stereo, so that we can see if the game will perform better at 4k with 2 render calls
than 1 call at 8k"). The engine side is in FUNCTION_MAP.md, "Two images".

- **What it does.** Normal stereo (two views) already renders each eye as its own engine view, each in one half of the
  back buffer (3840 x 3625 per eye at render scale 2.0 with the row trim). The 7680 x 4320 image is only the container
  they're drawn into. "Two images" moves the right eye's view out of that output into an off-screen output of the
  mod's own. That output is made with the engine's own render-to-texture recipe, the one the Loadout tab's 3D preview
  uses.
  - The right eye is then a separate engine output and a separate render. The left eye stays in the main output.
  - At Present the right eye's finished image is copied into the back buffer's right half, where two views draws it.
  - Everything after that copy works as before: SMAA, sharpening, the optic's window, the hand-off to SteamVR and the
    TV.
- **The same pixels per eye.** The right eye's output is sized to exactly the rows its half renders in two views, so
  both methods draw the same pixels per eye. What changes is one output holding two views against two outputs with one
  view each. The design's estimate for this like-for-like step is -5% to +3%; the "gpu time" lines below measure it.
  This build has neither the exact per-eye frustum nor a one-eye-wide back buffer (see Known limits).
- **How to switch:** left column, Rendering, **"Stereo method"** (right under "Engine stereo").
  - "Two views in one image" is the default: normal stereo as before.
  - "Two images (experimental)" is the new method.
  - It applies at once: stereo is set up again at the next frame, as when AER is switched. That one frame isn't shown.
  - The key is `StereoMethod` (0 / 1 / 2) in `bpvr_settings.ini`. 2 is "Frame-sequential (no split screen)" (2026-12-19,
    see its own section below); unlike the other two it needs a restart.
  - With "Alternating eye" on, AER runs as before with one view, and two images waits until AER is off.
- **The row's note** ("O2" is the mod's second output):
  - "two views in one image";
  - "two images: waiting for O2's image";
  - "two images: right eye W x H, check plausible" (or "SUSPECT", "skipped" or "not read": the one-off image check in
    the test below);
  - "two images: not with AER (one view)";
  - "two images: DXGI a vs b, not composed";
  - "two images off: why (two views used)".
- **When it can't work, two views take over for the rest of the session.** The note and the log say why. The reasons:
  - the engine function it calls doesn't match this build of the game;
  - the game's frame callback isn't running;
  - the output can't be made, or was already made 4 times this session (it is made once per level at most);
  - its image isn't found for 30 frames in a row;
  - that image can't be copied into the back buffer.

  A frame without a right eye isn't shown: the headset keeps the last pair, so the right eye never freezes.
- **What it does to the game.**
  - Its one new engine call (CreateOutput) runs at most once per level. The call is guarded and logged, and its first
    bytes are checked against this build of the game first.
  - Everything else uses the calls normal stereo already makes, once per set-up. Per frame it only writes data, as
    normal stereo does.
  - Menus, flat cutscenes, AER and a method switch park the second output: no views and size 0, so the engine skips it.
    It comes back at the next set-up.
  - While the Loadout preview (or any other engine output) renders, stereo steps down to the flat screen as before.

**GPU time per view** (left column, Diagnostics, "Log GPU time per view"; on by default on this branch, whichever stereo
method is picked). This measures the comparison:

- The mod writes a GPU timestamp before and after every command list the game executes, and around its own Present-side
  work. Each one is read back 3 frames later, so the profiler never waits on the GPU.
- Each command list is tagged with the eye it draws.
- Every 10 s, two "gpu time" lines go into bpvr.log (Log level "events"). The row's note shows "frame X ms: shared X, L
  X, R X, 8K X, gaps X".
- Turning the row off stops the timestamps. With two images the lists are still tagged, because the right eye is
  captured by those tags.
- It costs two timestamps per command list and a few reads per draw. If it can't make its queries, the log says "gpu
  time: queries could not be made (...) -- off for this device".

**The first line** reads `gpu time (10.0 s, <method>, N frames timed, N not ready, N dropped): frame X ms = shared X
(before the views X, between X, after X) + left X + right X + back-buffer composite lists X + gaps X (...) + present
side X (capture X, compose X, passes X, publish X, other X, Present X); 8K-only X, two-image copies X`. All values are
ms per frame, averaged over the frames of those 10 s that used the most common method: "two views in one image", "two
images", "AER" or "flat". In AER and flat, "left" reads "view".

- **frame:** the GPU's time from one Present to the next, idle included. It is the sum of the terms after "=".
- **left / right:** each eye's own command lists. The eye is found from the view the game's renderer was drawing, and
  exactly from the TAA pass's view. In two images, work in the right eye's output that has no eye tag counts as right
  too.
- **shared:** command lists not tied to an eye: the once-a-frame work and anything the tags miss. It is split by where
  it ran: before the eyes' lists, between them, or after them.
- **back-buffer composite lists:** the game's draws into the 7680-wide back buffer (the HUD and final composites).
- **gaps:** the immediate context's own work and GPU idle between the lists. High gaps mean the GPU waits for the CPU,
  and then fewer pixels won't make the frame faster.
- **present side:** the mod's own Present work.
  - capture and compose: two images' copies of the right eye;
  - passes: SMAA, sharpening and the optic's window;
  - publish: the copy for SteamVR;
  - other: the rest of the mod's Present work;
  - Present: the real Present, where Windows copies the back buffer into the window.
- **8K-only** = the back-buffer composites + publish + Present: the most a one-eye-wide back buffer could save.
- **two-image copies** = capture + compose: what two images adds in copies.

**The second line** counts, per frame:

- the command lists, all and per eye;
- the G-buffer binds per eye (left and right should match);
- how often the two ways of finding the eye agree ("the render-path view = the TAA run's view in N of N"). Agreement in
  nearly every list means the per-eye split can be trusted;
- for two images: the second output's lists, "draws into its image", and "capture at the switch X of Y frames";
- the game's deferred-present byte.

**Known limits** (expected in this first build):

- **The right eye most likely has no game HUD**, because the game lays its HUD out for the window's output. The
  per-eye HUD shift doesn't reach it either. The VR HUD panels are SteamVR overlays and aren't affected.
- **The mod's per-eye features aren't re-keyed** for an eye that has its own output and now renders first (the
  second output is drawn before the main one). This build does three things for the right eye:
  - its output's own TAA object is hooked, so DLSS / DLAA reach the right eye. Keep "TAA history per eye" on;
  - its anti-aliasing mode and DLSS render scale follow the main output's;
  - the profiler tags its lists.

  Untested or likely wrong in the right eye: the NVG lens cut and thermal, the HUD per eye, VRS (off by default), "AO:
  eye's frustum", sun tiles, frame synthesis (off by default) and the culling trace.
- **No exact per-eye frustum yet.** Each eye still renders the centred, slightly wider frustum two views uses, cropped
  at submit. That (milestone 4) is the change expected to pay off. It only helps if the right eye culls with its own
  depth, which is still unknown.
- **The 8K container stays.** The back buffer is still 7680 wide, with its right half now filled by the copy. So the
  8K-only costs are the same in both methods. A one-eye-wide back buffer is milestone 5.
- The eyes may differ in brightness or fog: the right view isn't the primary one in its output, and its output has the
  engine's default scene settings. In the right eye, water may lag and objects may pop in near the edges.
- Two images uses an estimated 0.3-0.5 GB more video memory, for the second output's own targets.
- Untested in vehicles, conversations, cutscenes, after level loads and in coop.

**Test** (Log level at least "events"; "Log frame timing", "Log GPU time per view" and "TAA history per eye" on). Build
with `src\dll\build.ps1` in the branch worktree and deploy it as usual.

1. "Stereo method" = "Two views in one image" (the default). Stand still for 60 s, then move for 60 s.
   - The picture is as before.
   - The log has "engine outputs: 1 window, 0 off-screen (0 of them ours)".
   - The "gpu time" lines come every 10 s, with left and right about equal and "the render-path view = the TAA run's
     view in N of N" close to all of them.
   - Note the "frame timing (5.0 s, AER off)" fps.
2. Switch to "Two images (experimental)".
   - Within a frame or two:
     - "stereo: method switched to Two images (experimental)";
     - "two images: our second output O2 ... made" (once per level);
     - "stereo ON (two images): ...";
     - "engine outputs: 1 window, 1 off-screen (1 of them ours)";
     - "TAA per eye: our second output's TAA object ... hooked".
   - Within a few frames: "two images: O2's image is ... -- the right eye's source", then "two images: right eye source
     ..., hold texture made".
   - Within about 2 s: "two images: image check: ... -- plausible".
   - In the headset you should see both eyes; the right eye's game HUD is expected to be missing.
   - In the game folder, look at `bpvr_twoimages_left.bmp` and `bpvr_twoimages_right.bmp`: the same rows of both eyes,
     at a quarter size.
3. Stand still for 60 s and move for 60 s in the same spot as step 1. Every 10 s:
   - "two images (10 s): O2 ... listed 1 (+0x958), 1 view(s) ..., graph view index (+0x7C): second 0, main 1" (the
     right eye's output is drawn first);
   - "two images (10 s): right eye composed N times (N from the capture at the switch, ...)", mostly from the capture;
   - the "gpu time" lines with "two images", right above 0, and "capture at the switch" in nearly every frame.
4. Open a menu (flat) and close it. Expect "two images: O2 ... parked (...)", then "stereo ON (two images)" again with
   no new "made" line. On the Loadout tab, stereo steps down to flat as before.
5. Turn AER on: O2 is parked and AER runs as before ("gpu time (..., AER, ...)"). Turn AER off: two images again.
6. Try a conversation, a cutscene, a vehicle, a fast travel or a level load. Stereo should stay on or come back as it
   does with two views. After a load, "O2 ... is gone ..." followed by a new "made" line is fine.
7. Switch back to "Two views in one image". Expect "parked", the old "stereo ON: main view ... + second view ..." line
   and step 1's picture.
8. Play for about 5 minutes with no fault (`bpvr_crash.log` empty).

Send bpvr.log and the two BMPs. For the comparison, the "gpu time" and "frame timing" lines of steps 1 and 3 are the
ones to compare. These mean the right eye's source needs another look:

- a "two images off for this session: ..." line;
- a "SUSPECT" image check;
- "draws into its image 0.00 a frame" (unless the game writes that image by a copy rather than a draw).

### Stereo method: frame-sequential, no split screen (experimental; this is AER now)

**Merged to master 2026-12-20** (user: "I would like to remove the two view AER and the two image (experimental), and
merge in the sequential frame rendering to master"). It replaces the old two-view AER: **AER now means this method**. An
ini with `AlternatingEye=1` (the removed "Alternating-eye rendering" row) and two views is moved to it at load (bpvr.log:
"settings: AlternatingEye=1 -> frame-sequential one eye a frame"); the first launch after updating already gets the
window-size buffer. The text below is the branch's (the "Alternating eye" toggle it names no longer exists).

Written on the branch `stereo-two-output` 2026-12-19; built with build.ps1 (`src\dll\build\dxgi.dll`, 3,369,472
bytes, 2026-12-19 20:02), not deployed, not tested in game. **Off by default**: "Two views in one image" stays the
default and behaves as master. User: "Build it so the split screen call path is completely disabled and we get two
render targets, one for each eye, at the game's native 4k resolution. There should be no element of the split screen
code from the engine tainting the pipeline". The engine side is in FUNCTION_MAP.md, "Frame-sequential (no split
screen)".

- **What it does.** Classic frame-sequential stereo, as in the MOHW and AvP mods: one eye per game frame, each a normal
  full-screen render of the game's own main view.
  - None of the engine's split-screen path is used: no second view (no CreateView / AddView), no viewport mode 4 on the
    view or its scene, no view rectangle, no second output, no SetOutputSize. The main view keeps the game's own mode
    and rectangle.
  - Each frame, the mod writes only the eye's pose and its exact projection (vertical FOV, aspect scale, off-centre,
    min aspect, near clip) and calls the game's UpdateMatrices on the main view once, as AER does.
  - At each Present the whole back buffer (that eye) is copied into that eye's own texture: two render targets, one per
    eye. When the right eye of a pair arrives, both go to SteamVR as **two separate textures**: Submit per eye with its own
    texture, bounds 0..1 and its render pose.
  - The window (TV) shows the left eye.
- **Resolution (2026-12-23).** The swap chain is ONE eye at SteamVR's recommended per-eye size (its resolution slider),
  e.g. about 2064 x 2208 on a Quest 3 at 100% -- the eye's own shape, so the pixel-density note below no longer applies
  in that form. (Fallback when SteamVR's size isn't known at launch: the window x RenderScale / 2 wide, x RenderScale
  tall, as on 2026-12-23 before this change.)
- **How to switch:** left column, Rendering, **"Stereo method"** = **"AER"** ("Frame-sequential (no split screen)" until 2026-12-23) (key
  `StereoMethod` = 2). **Restart the game after choosing it.** The method is latched at startup with the swap chain's
  size, so it only comes at the next launch. (2026-12-23: the old "restart the game (render scale x2.00 this session)"
  refusal is gone -- a session only ever runs the method it was launched in, sized for it.)
- **If the right-eye textures fail** (made on the game's device or opened on the SteamVR worker's), the method goes off
  and stereo goes flat with an error line ("frame-sequential off: ...") instead of a frozen headset image. Choosing
  another method and back retries; a restart is the sure way.
- **It is one eye a frame**, so everything that follows "Alternating eye" follows it too: the exact per-eye projection,
  TAA history per eye, DLSS per eye, the per-eye motion vectors, the HUD placed per eye, the sun tile and AO fixes, the
  GPU readback waits. (2026-12-20: the "Alternating eye" toggle is gone; the rows left in the "Alternating eye (AER)"
  group act in this method.)
- **Pixel density.** Each eye's 3840 pixels cover its horizontal tangent span and its 2160 rows the vertical span, which
  is about as large. On a Quest 3 that is about 1.85x denser horizontally than vertically: about 1920 pixels per tangent
  across but about 900 per tangent up and down -- below the panel's own (about 1000) and well below two views at render
  scale 2 (4320 rows). Expect it to look softer vertically than 8K two views for that reason alone, not because of split
  screen; keep that in mind in the comparison. The aspect scale written is then near 0.47 (never tried in the engine
  before). An eye-shaped swap chain (for example about 2160 x 2580) would keep it near 1 -- not built.
- **The main view must fill the output.** The projection follows the view's pixel rectangle; the image submitted is
  the whole back buffer. If the game ever renders the view smaller than the output (not seen so far), the log says
  "frame-sequential: the main view renders WxH, not the output's ..." and the headset image is squashed while it lasts.
- **Known limits:**
  - The game's 2D HUD is laid out in pixels for 16:9 and is shown over the eye's nearly square field, so it looks
    horizontally squeezed. Not fixed in this build.
  - Frame synthesis isn't available with this method (its row note says "not with Frame-sequential (two textures)").
  - The NVG lens circles and the optic's dot and window are corrected to stay round in angle (a 16:9 frame over a square
    field); untested.
  - Each eye renders at half the game's frame rate, as in AER.

**Test** (Log level at least "events"; "Log GPU time per view" on). The branch build is `src\dll\build\dxgi.dll`
(rebuild with `src\dll\build.ps1`; `src\dll\shaders\build_nvg_cut.cmd` only if the shaders change again: the two new
headers are already generated). Copy it into the game folder yourself; the master build there doesn't have this method.

1. Set "Stereo method" to "Frame-sequential (no split screen)", quit and relaunch the game.
2. In bpvr.log expect:
   - "settings: ... (render scale 1.00 this session (Stereo method Frame-sequential: render scale not applied, ...))";
   - no "CreateSwapChain: ... window -> ... buffer" line;
   - "hand-off slots made: 3840x2160 ... + right-eye textures";
   - "frame-sequential: eye textures made 3840x2160";
   - "stereo ON (frame-sequential, no split screen): main view ... alone on output ... (1 view, ...); one eye a frame at
     3840x2160 (native). NOT done: no second view (none created this session), no mode 4 (view mode X, scene mode Y --
     the game's), no rect (0.000 0.000 1.000 1.000 -- the game's), no render-scale buffer, no second output (O2 none)".
3. Every 10 s:
   - "frame-sequential (10 s, game)": view and scene modes never 4 ("4 = split screen: never seen"), rect 0 0 1 1,
     1 view on the main output, eyes/s about the game's fps;
   - "frame-sequential (10 s, headset)": pairs about fps / 2, few right eyes without their left, and each eye's image age;
   - "gpu time (..., frame-sequential (no split screen), ...)".
4. In the headset: correct depth (eyes not swapped), both eyes sharp, the HUD per eye, round NVG lens circles, a round
   scope window and dot, SMAA / sharpening if on. The TV steadily shows the left eye.
5. Live switch in a session started in frame-sequential: frame-sequential -> two views -> frame-sequential. Expect
   "stereo: method switched ...", two views (note "render scale x1.00 this session ..."), then "stereo ON
   (frame-sequential ...) ... an earlier one 0x... kept out of every output". In a session started at render scale 2.0,
   choosing frame-sequential stays flat with "frame-sequential not started: ... restart the game".
6. Menus, a death, a vehicle, a cutscene, in and out.
7. Compare the "gpu time" lines and the fps against two views at render scale 2.0 (the A/B; each needs its own launch,
   since the render scale is latched). How to read it:
   - Two views at render scale 2.0 render both eyes in one game frame: a 7680 x 4320 buffer, each eye 3840 x 4320.
     Frame-sequential renders one eye per game frame at 3840 x 2160, so a stereo pair takes two game frames.
   - Compare stereo pairs per second, not raw fps: two views' fps against the "pairs published" rate of the
     "frame-sequential (10 s, headset)" line (about fps / 2). The GPU time of one frame-sequential frame is one eye's.
   - Each frame-sequential eye has half the rows of a two-view eye at render scale 2.0 (see Pixel density), so it costs
     less and looks softer for that reason alone. The pixels per pair are half of two views', so a faster pair rate is
     expected from that alone. If the pair rate isn't faster, the limit is per-frame work (CPU, game thread, draw
     submission) that frame-sequential pays twice per pair, not split screen. If the GPU time per eye drops by much more
     than the pixel count explains, that points at split screen itself.
   - Each eye's image is older in frame-sequential (see "image age" per eye in the headset line); judge smoothness with
     that in mind.

### Stereo method: frame-sequential, both eyes per frame (experimental)

Merged to master 2026-12-20 with frame-sequential one eye a frame (above). Written on the branch `stereo-two-output`
2026-12-20; built with build.ps1 (`src\dll\build\dxgi.dll`, 3,380,224
bytes, 2026-12-20 10:58), not deployed, not tested in game. Off by default. User: "For frame sequential can you easily
add both eyes rendered in the same frame? That was my original intention. But frame sequential AER performs better than
two view AER by nearly 10 fps". The engine side is in FUNCTION_MAP.md, "Frame-sequential, both eyes per frame".

- **What it does.** The two earlier experiments combined:
  - **Left eye:** the game's main view, exactly as in "Frame-sequential (no split screen)". It is alone on the main
    output and keeps the game's own viewport mode and rectangle (no mode 4, no rect, no second view there). It renders
    the whole buffer.
  - **Right eye:** our own second view, alone in our own off-screen output O2. This is the "Two images" machinery: the
    engine's render-to-texture recipe, CreateOutput once per level, parked in menus, made again after a level load. O2
    has exactly the main buffer's size.
  - **Every game frame renders both eyes** from the same head pose (no alternation, no AER pairs). Each eye gets its
    exact frustum.
  - **At Present** the back buffer is the left eye and O2's final image is the right eye. The right eye is copied at the
    switch from O2's command lists to the main output's, as in two images. SMAA, sharpening and the optic's window run
    for each eye.
  - **To SteamVR** both go as two separate textures, as frame-sequential does. The window (TV) shows the left eye.
- **How to switch:** left column, Rendering, **"Stereo method"** = **"Stereo"** ("Frame-sequential, both eyes per frame" until 2026-12-23) (key
  `StereoMethod` = 3). **Restart the game after choosing it** (as frame-sequential: the buffer is latched at startup).
  - (2026-12-23) Each eye is SteamVR's recommended per-eye size (its resolution slider), as frame-sequential one eye a
    frame. O2 follows the main buffer's size (it is kept at the main output's size every frame update).
- **Not one eye a frame** (the AER rows don't apply unless it fell back, below). TAA history
  needs no per-eye juggling here: each eye has its own output and its own TAA object (O2's is hooked as in two images).
  DLSS / DLAA, the motion vectors and the HUD key the right eye by its view, as in two images.
- **Fallback:** if O2 can't be had or its image can't be used, the method falls back to frame-sequential one eye a
  frame for the session, with a log line and the row note "both eyes off (...): one eye a frame". The cases are: two
  images' failures (CreateOutput's bytes, a fault, 4 creations); no right-eye image for 30 frames in a row; an image
  that isn't the back buffer's size or format.
- **Known limits (same as two images):**
  - **The game's HUD is in the left eye only.** The game lays its HUD into the window output, so O2's image has none.
  - O2's post settings (exposure / grade) may differ slightly from the main output's. O2's AA mode and fixed render
    scale are mirrored from the main output.
  - Water may lag in the right eye.
  - The NVG lens stencil's "first drawn = left" assumption may be reversed: O2 renders before the main output. Use
    "swap eyes" if the lens circles are swapped.
  - VRS (off by default) and the AO frustum fix (it isn't made while the two eyes' exact frusta differ) are untested here.
  - Frame synthesis isn't available (two textures).

**Test** (Log level at least "events"; "Log GPU time per view" on). Copy `src\dll\build\dxgi.dll` into the game folder
yourself.

1. Set "Stereo method" to "Frame-sequential, both eyes per frame", quit and relaunch.
2. In bpvr.log expect, within a few frames of the first stereo set-up:
   - "two images: our second output O2 ... made (CreateOutput GRB.exe+60C200 ..., 3840x2160 ...)" (the main buffer's size);
   - "stereo ON (frame-sequential, both eyes per frame): LEFT eye = main view ... alone on output ... (1 view, output
     3840x2160, view mode X, scene mode Y, rect 0.000 0.000 1.000 1.000 -- the game's: no mode 4, no rect, no second view
     there); RIGHT eye = our second view ... alone on O2 ... (1 view, ..., 3840x2160, primary 0, ...); both eyes every
     frame from one pose, 3840x2160 each; AddView ok, main camera re-applied ok, first-time setup run";
   - "TAA per eye: our second output's TAA object ... hooked";
   - "two images: O2's image is ... (3840x2160 ...) -- the right eye's source", then "two images: right eye source ...
     hold texture made";
   - "frame-sequential: eye textures made 3840x2160", "hand-off slots made ... + right-eye textures";
   - "frame-sequential both eyes: image check: right eye mean ..., left eye mean ... -- plausible"; look at
     bpvr_twoimages_left.bmp / bpvr_twoimages_right.bmp next to the DLL (both eyes, slightly offset).
3. Every 10 s:
   - "frame-sequential, both eyes per frame (10 s, game)": "BOTH eyes each", main view / scene mode never 4, rect
     0 0 1 1, main output 1 view, O2 1 view at the main size, both eyes' vFOV / off-centre (mirror images
     horizontally);
   - "frame-sequential both eyes (10 s, Present)": the right eye from O2 in nearly every frame, mostly "from the capture
     at the switch", few frames without one;
   - "frame-sequential, both eyes per frame (10 s, headset)": left = right = pairs published = the game's fps;
   - "two images (10 s): O2 ... listed 1, 1 view(s) ...";
   - "gpu time (..., frame-sequential, both eyes per frame, ...)": left and right per eye, plus capture and the copies.
4. In the headset: correct depth, both eyes at the full buffer size, both eyes from one frame (no AER doubling on fast
   turns), the HUD in the left eye only, scope window per eye.
5. Compare fps against frame-sequential one eye a frame and two views (each its own launch). Report any
   "fall back" / "one eye a frame" line.

### View profiles

"View profile" (centre column, top) picks **Third Person** or **First Person Head Bone** (the default). First Person
Immersive and First Person Smoothed were removed on 2026-12-23, and an ini saved on either starts in First Person Head Bone. Each keeps its own values for the centre column, and the
column only shows the rows that profile uses. Two sections there hold one value for every profile: "First person" and
"Hand-off to the game". "Recenter + set standing height" recenters and takes your height; "Recenter + standing height
after menus" does it whenever a menu closes.

### First Person Head Bone (the default)

- **The camera rides the Head bone** ("Eyes right / forward / above the head bone" place the eyes), and the head
  follows the camera: your headset's rotation is layered on top of the animated head, and your real head movement
  goes into the body through full-body IK instead of moving the camera away from the head. The spine leans first
  ("Spine lean at most"), then the hips shift and drop with the legs bending and the feet planted ("Hips shift at
  most", "Hips drop at most").
- **Head height when you look up or down** (2026-12-17, built, untested in game):
  - **Your standing height no longer depends on where you look.** "Recenter + set standing height" and the automatic
    measurement used the headset's raw height, and that drops when you look down and rises when you look up, because
    the headset swings round your neck. A recenter while looking down set your standing height a few cm too low, and
    looking up made the automatic measurement creep up for minutes. Either way the body and the view sat 1-3 cm low
    afterwards. Both now measure the height your eyes would be at looking straight ahead. The automatic measurement
    also takes the middle value of your recent level, still looks instead of the highest one, so one look up can't
    push it up. It ignores looks more than 5 cm below your current standing height, so holding a duck behind cover
    doesn't become your new standing height (use the button to take a lower height). When it does change your height,
    it moves 0.5 cm a second at most, and each step down is logged ("auto standing height: down a step").
  - **"Head: remove one frame of position lag"** (Head bone IK, on): the body's head followed your real head movement
    one game frame late (about 35 ms at 29 fps), and the view rides that head. Now the head, the hands placed on it and
    the view all use the newest headset position. Hands that aren't re-placed from the newest controller sample (the
    off hand holding a magazine or an attachment, or both hands with "Hands from the newest controller pose" off) are
    kept on their controllers, so they don't move with your head. Turn it off to compare.
  - **"Head: slow height re-centre"** (Head bone IK, 0 = off; try 20 s): while you stand still with your head within
    3 cm of your standing height, the standing height slowly follows your head over that many seconds, so a small
    offset that stays (standing a little lower than measured, or your neck bending on a long look down) fades away.
    Quick movements (a nod, a duck, a crouch) still move the view exactly with you.
  - **Why there's no "height dead zone":** in this mode the view rides the head bone. A dead zone that ignores small
    height changes would also stop the view following small real head movements: your head would move and the view
    wouldn't, which is a common cause of motion sickness. The slow re-centre removes an offset that stays, without
    that.
  - **To test:** recenter while looking about 20° down: the log's "standing eye height set to ... (level look; raw ...,
    pitch -20)" should give about the same height as a recenter looking straight ahead. Then look up 10-15° for 10 s
    and back to level, and nod down 45° and hold for 3 s: the view and the body shouldn't stay lower or higher
    afterwards. Duck and step side to side with "Head: remove one frame of position lag" on and then off; with it on the
    view should feel more attached, and the hands and gun should still sit on the controllers. During a manual reload,
    hold the new magazine still and lean in to look at the magazine well: the magazine should stay still. Duck about
    10 cm behind cover looking level for 15 s: the view must not jump up. Send bpvr.log: for 10 s after each recenter
    it writes "head height check" lines 5 times a second.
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
- **Animation Damping** (was "Adjust animation for:"; a sub-section of Skeleton IK since 2026-12-23): per body part (root, hips, legs, torso, neck/head, face, each arm, gear/weapon, each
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
  has the whole body. Since 2026-12-16 the action watch also runs here, so jumps and vaults let go for their length.
- **Aiming is the game's own:** its reticle, its ADS and its recoil and spread. With "Head look turns the camera (yaw)" on
  the game camera is steered to your head sideways only. Up / down is the right stick's alone (2026-12-23). The turn
  stick still turns the view. "Cancel ADS camera" still applies if you have it on.
- **"Shots through the view centre"** (Third person section, on; 2026-12-23, untested): each shot goes from the muzzle to
  what is in the middle of your view (where the game's reticle sits with "HUD placed per eye" on, and the centre dot),
  with the game's spread around that point. Off: the game's own aim along its camera's ray, which isn't where you look.
  See Versions, "Third-person and drone aim through the view centre".
- The first-person features are masked in this profile, not changed: arm IK, the gun on the controller, shots from
  the gun, ADS from lining up the sights, the optic picture, Shooter Stance and No auto cover all come back with your
  own values when you switch profile.

### First Person Smoothed and First Person Immersive (REMOVED 2026-12-23)

No longer selectable. Kept here for reference. The two earlier first-person modes. Both put the eyes at the head and use the older body settings (Skeleton, Preserve
Animation For:, Head look, Body).

- **Smoothed** pins the head ("View anchor (head pinned)", with a smoothing time), so walking doesn't bob the view.
  The head loses the movement animation, by design.
- **Immersive** follows the animated head with no anchor. It's kept but not maintained.
- **Body faces** (Skeleton): 0 game, 1 camera, 2 head, 3 movement, 4 hands, 5 split (legs to movement, chest toward
  the point between the hands, the hips taking a share and the stomach blending up to the chest). Turns are timed on
  a curve ("Body turn time", "Body turn curve", "Split: chest follow time") and can't jump in a frame.
  - With "Move stick: skip the game's dead zone" on (see Controls), 3 (movement) follows the stick the game receives,
    so slow walks turn the body too (2026-12-14 evening, untested). Pushes under about 0.15 of the stick's travel
    still walk without turning it.

### Head, camera and movement

- **Game camera follows the head** (right column, Movement): the game camera only turns with the right stick, so the
  mod steers it with the virtual right stick to where your head looks (yaw and pitch), and your view turns with its
  own turn instead ("Turn speed"). Other players see where you look, and the game's look-based systems (world
  markers, prompts) follow your head. "Camera follow: full stick at" sets how hard it chases. When the game holds its
  camera (vehicles, scenes), the view follows the game camera and steering is retried every 3 s.
- **View steer** (2026-12-16, untested; Movement): one place for everything that may turn your view, "Let the game
  steer the view". The game's hold-Y focus is the first caller ("Follow the game's focus turn"): while it focuses, the
  game camera's turn goes into your view and body, and control comes back when focus ends. Each caller has a priority
  ("Focus: steer priority"); when two overlap, the higher one wins and the other waits, and the log names who has the
  view ("view steer: ..." lines).
- **Stick forward = where you look:** the left stick is turned from the game camera's facing to your head's.
- **Auto standing height:** the middle value of your eye height over your recent still looks within 15° of level,
  measured as if you looked straight ahead (since 2026-12-17; before, the top of the headset's raw height, which a look
  up pushed up for minutes). Looks more than 5 cm below the current height are ignored (a held duck isn't standing; the
  button takes a lower height), and the height changes by at most 0.5 cm a second.
- **Recentre drift:** inside a small dead zone the recentre spot follows your head over 10 s, so slow drift never
  becomes a lean or a walk.
- Both are on in First Person Head Bone. Their rows ("Measure standing height automatically", "Recentre drift
  over") are only shown in the Immersive and Smoothed profiles.
- **Custom move speeds:** forward, lateral and backward multipliers for the hip and for the Shooter Stance's ADS, each
  a share of the game's run speed. Since 2026-12-14 evening (untested) they apply as set. Before, the game took each
  one twice, so it acted like its square: with the built-in defaults, lateral 0.9 and backward 0.75 ran at about 0.81
  and 0.56, and ADS 0.85 / 0.75 / 0.6 at about 0.72 / 0.56 / 0.36. **Backward, sideways and ADS movement is now
  faster.** To keep a speed you tuned by feel, set it to the square of the old value.

### Lean and positional movement

Centre column, Skeleton IK (after the head bone IK rows; the right column's "Lean" section until 2026-12-23); every view
profile, one value for all of them.

- **Upper body lean:** the upper body leans with your head up to the lean radius ("Head moves the camera up to").
- **Positional movement:** Off, Lean to move (past the lean, the lean walks you; its start / full / curve rows show
  in this mode), or **Body Follows** (the default). In Body Follows, past the lean radius the body walks to you,
  ramping up with the distance, and stops within "Follow: stop within" of you without hunting for the exact centre.
  The recentre spot moves with it, so the world stays put.
- **Body Follows in First Person Head Bone:** your head movement leans the body through the body IK until your head is
  the lean radius out (capped at 90% of what the IK can reach), then the left stick walks the body under your head,
  using the same Follow settings, until it is within "Follow: stop within". On foot only. The Lean row shows how far
  your head is from the body.
- **Body Follows changes** (2026-12-14 evening, untested; every profile unless marked):
  - Turning your head, even right round, no longer leans the body or starts a follow: how far out you are is measured
    from where your head's pivot was at the recenter, not from the headset.
  - Only the body's movement toward you is taken out of the view; the rest moves the view with the body. A follow
    ends once the body is within "Follow: stop within" or level with your head, after 1 s with no progress, or after
    5 s.
  - **Your left stick always wins:** while you use it (past "Move stick dead zone", Controls) the follow adds nothing
    to it, and the point it walks to eases in to you over "Follow: while you move, re-centre over" (0.3 s; 0 = the
    follow waits for you to let go).
  - **Against a wall:** a follow that gets nowhere ends after 1 s, and each one after it in a row waits longer before
    it tries again: 2, 4, 8, then 15 s at most. A follow that gets there, or a recenter, starts the count again.
  - First Person Head Bone only: "Follow: turn stick turns about the head" (on) turns the view about your head
    instead of the body, so a turn while leaning doesn't swing you round, and the body then steps under you. If your
    head stays further out than the IK reaches for 0.2 s, the recentre spot is moved in to where the IK holds the head.
- **Crouch IK** ("Crouch IK (hips follow the head down)"): the hips keep their distance to the head and drop to
  follow it down, the torso tilts rigidly with no twist, and the legs bend with the feet planted.
- **Real crouch** (2026-12-15, untested; First Person Head Bone, Head bone IK section, per profile, on): crouching in
  real life crouches the game. Go 30 cm below your standing height for 0.15 s and the mod taps the game's crouch (a
  120 ms B tap, never long enough to go prone); come back above 18 cm and it taps again to stand. While the game is
  crouched, the head IK adds the game's own crouch drop back, so the view stays at your real height instead of
  dropping twice: the hips rise up to 10 cm and the head lifts up to 20 cm off the neck to cover the difference.
  - It needs a standing height ("Recenter + set standing height").
  - It never taps in menus, conversations, scenes, vehicles, cover, a sprint or a special move. Prone is left alone.
  - If you crouch or stand with B yourself, it stops overriding you until you next cross a line.
  - If the game's crouch is set to "hold" instead of "toggle", it notices (twice) and stops; set the game to toggle.
  - Rows: "crouch below", "stand above", "hold for", "hips rise at most", "head lifts at most"; "Log real crouch
    (per frame)" in Diagnostics.

### Hands and the gun

- **Gun** (right column): "Gun follows the controller", "Hold the gun by its grip", and "Two-handed grip (off-hand
  grip)": with the off hand in the weapon's grip box, the gun turns about its grip toward that hand. A pistol never turns
  (2026-12-24): the off hand only cups its grip and the pistol keeps your weapon hand's aim.
- **Arm IK: arms follow the controllers** (Hands; the Arm IK section until 2026-12-23): two-bone IK to each controller.
- **Hands at the solve** (2026-12-16, First Person Head Bone, on foot; Arm IK rows "Hands from the newest controller
  pose" and "Solve with this frame's body turn", both on): the hands are placed again from the newest controller
  sample at the moment the body is posed, on the head bone your eyes ride, and the pose is solved with the body's
  rotation of the frame being drawn. Before, the gun used a controller sample about two game frames old (~70 ms at
  28 fps), and when the body caught up with your head (it holds about 7-10° off, then turns) the drawn body and gun
  swung by up to ~4° against the view: the jump of about 1 cm near straight ahead. The live notes show how far the
  hands moved and how far the old rotation was off.
- **Wrist at the controller's base:** the wrist bone (the end of the forearm) sits on the bottom end of the
  controller (SteamVR's "base" from the controller's render model), and only the hand turns with the controller. The
  hand forward / up / outward offsets move it from there.
- **Hands hold the gun as animated:** while a gun is held, the weapon hand, and the off hand on the secondary grip,
  take the grip the game's own final pose has (learnt every frame); the off hand's palm sits on the gun's
  secondary-grip socket. The gun still follows the controller.
- **Off hand: the game's exact grip** (2026-12-29, on by default): the off hand on the gun is placed exactly as the game's own
  hand holds the secondary grip, following that grip point (foregrips, moved attachments). It is learnt only while the game's
  hand is actually on the grip, so sprinting, vaulting or using items no longer twist it. Off = the older placement (palm on the
  grip point). The note shows how often the game's hand was on the grip.
- **Interactions follow your look** (Controls, 2026-12-29, on by default): the game's "facing it" check for world interactions,
  such as a vehicle's enter prompt, uses where your head looks instead of the game camera (which only turns with the stick and
  stays level). Fixes the enter prompt not appearing next to cars, where it sometimes came up only when crouching.
- **Using items and interacting** (2026-12-16, untested; First Person Head Bone): using an item (LB, a bandage) or
  interacting (loot, pick up, open) plays the game's full animation ("Full animation when using items" / "when
  interacting", Adjust animation for:) and hands the arms and gun to the game with a short blend ("Using items: arms to
  the game", "Interacting (loot, pick up): arms to the game", "Using items: arms blend time", centre column). Never with
  a manual reload's magazine out, an attachment held, in a vehicle, or while you hold a grip slot, unless that slot's
  action is itself an item use (Item 1-9, the item cycles, LB). The action watch logs a use it hasn't seen before as a
  NEW class.
- **Grab point:** grabs test from the controller itself, the midpoint of its length (between its "base" and "tip"),
  not from where the hand is drawn; "Grab point adjust forward / up" nudge it.
- **Switching the gun hand** (new 2026-12-14, untested): in first person the gun hand is the game's own shoulder
  side. With the left shoulder the game holds the gun in the left hand with its mirrored animation, and the mod uses
  the gun's mirrored grip sockets. RB (the game's shoulder swap) switches hands, and so does closing the off hand's
  grip on the gun's pistol grip ("Grab the pistol grip to switch hands"). "Left-handed" is the hand you start with: it
  is put in place at each load and whenever you change it.
  - The fire trigger is always the gun hand's. With the gun in the left hand, "Mirror the controls with the gun hand"
    also swaps the sticks (move on the right, turn on the left), A with X, B with Y, the stick clicks and the bumpers.
  - With the gun in the left hand, the per-gun yaw and roll, the grip box's right offset and the magazine-in-hand
    hold (right offset, yaw, roll) are mirrored.
- **Hide body meshes** (centre column). "Hide the whole body (as in ADS)" hides all of it.
  - **How the head is built:** every head item -- face, eyes, lashes, hair, beard, and also caps, helmets, glasses,
    neckwear and the NVG -- is a mesh piece skinned to the character's skeleton, not a separate object on a socket.
    What tells them apart is which bones a piece is skinned to: the face's 192-bone facial rig, the Head and its own
    helper bones (crown, the chain at the back), the hat bones on the Neck outside the Head, and the NVG and headgear
    bones that arrive with the goggles.
  - **"Head"** (2026-12-15; per profile): "Hide head, keep accessories" (the default in first person), "Hide the whole
    head", or "Off (the buttons)". With the first, a head piece skinned mostly (80% or more) to the face is head skin and
    hidden; one skinned to gear bones, or mostly to hat bones with few face bones, is an accessory and kept; anything
    between -- hair, a ponytail, rigid glasses -- is **unsure**. The eyes and the mouth are always head skin; the NVG's
    own pieces always stay.
  - **"Unsure pieces"**: Show (default) or Hide.
  - **"Head piece" / "This piece"**: pick any head piece on your character (the one picked **blinks** while the
    dashboard is open, so you can see which it is) and set it to Auto, Show or Hide. The choice is saved by the piece's
    id, so it applies on every character and profile that wears it.
  - **The other switches** (Neckwear, the body pieces, "Other pieces") work as before; the head's own switches are
    hidden while "Head" is on. On a character other than the one the list was made from, body pieces are grouped by
    their bones: legs -> Pants, arms -> Arms, an upper-body garment -> Shirt, the rest -> "Other pieces".
  - The hide is undone whenever stereo is off (flat play, menus, photo mode, the loadout preview), and it never
    touches a piece the game hid itself.

### Aiming

Right column, the bottom of Gun (the Aiming section until 2026-12-23); first person.

- "Shots follow the gun", with optional "No weapon spread" and "No recoil".
- "ADS when the sights line up": lining the sights up with an eye ("Lined up within") is the ADS.
- "Cancel ADS camera": the game's ADS camera rig is not switched in, so there is no view jump on ADS.
- "Block automatic shoulder swaps" (see Cover and shoulder swaps) and "Scope glass clears within" (see Optics).

### Weapon feel (2026-12-24, untested)

Right column, "Weapon feel", below Gunstock Calibration; first person. The gun lags slightly behind your hand, more for heavier
guns, and kicks on each shot. Two hands steady it, and the controllers vibrate on shots and reload steps. A heavy gun held in one
hand sags, and the sights settle when they line up. The shots follow the gun as drawn. Per-gun "Weight" and "Recoil" scales are in
Weapon profile. Details and tests: Versions, "Weapon weight and recoil (2026-12-24)".

### Weapon profiles

Right column, "Weapon profile"; kept per weapon, keyed by its skeleton: the gun's offset and rotation in the hand,
the sight line's height above the bore, a magazine box and a secondary-grip box on the weapon's bones.

### Static secondary grip (gunstocks; 2026-12-15, untested)

For a physical gunstock: every gun with it on aims exactly the same way from the same stock pose, so you don't re-adjust
the stock per gun. Normally a two-handed gun is turned so its own grip-to-foregrip line points at your off hand, and
that line sits 11-23 degrees off the bore depending on the gun, which is why guns aim differently.

- **Calibrate once:** hold any gun two-handed on the stock, aim it where you want, and press "Calibrate from this gun"
  (Gunstock Calibration, right column -- "Static grip" until 2026-12-23; the button shows once one of its two toggles is
  on). Keep still for about 2 s within the 30 s window. That stores the bore's line in your
  weapon controller's frame.
- **Then:** turn on "Gunstock calibration (this gun)" (per gun; was "Static secondary grip (gunstock)" in the weapon
  profile), or "Gunstock calibration on every gun" (was "Static grip on every gun") (not
  pistols). The gun's bore is put on the line from your weapon hand through the calibrated point, steered by where your
  off hand is (your idea: the off hand is kept at the calibrated distance from the line). The off hand's IK goes onto
  the gun's own foregrip, even if that's away from your controller. The per-gun rotation offsets are ignored; the
  per-gun position offsets (sight height) still apply.
- **Pistols** (2026-12-24): even with "Gunstock calibration (this gun)" on for a pistol, the off hand never steers it --
  the pistol gets the one-handed answer ("Calibrated aim one-handed too", or the weapon profile's hold) whether or not
  the off hand holds it, and its grip box stays on the pistol. The calibration can't be taken from a pistol.
- "Two-handed aim from": both hands (the line, default) or the weapon hand only (a rigid stock). "Calibrated aim
  one-handed too" (on). "Line: off hand may slip" (5 cm): further than that from the calibrated distance, it falls
  back to the weapon hand only. The bore and off-hand rows are the calibration itself, editable.

### Optics

Right column, "Optic profile"; kept per optic, found automatically from its mesh piece.

- **The window:** a disc on the gun (placed from the gun's scope bone; right / forward / up and radius adjustable)
  drawn into each eye at Present. "Sight" is Off, Holographic (the reticle on the zero point, no parallax) or
  Magnified (the eye's own picture magnified about the zero point, with the scope tube's shadow off axis). By default
  there is no second render, so magnified optics lose sharpness with the power (`scopeview.cpp`, `shaders/scope_view.hlsl`).
- **Scope render: second view** (2026-12-24, off by default, untested; group "Scope render" under Optic profile, global):
  while you aim through a Magnified optic, the game renders the scope's own narrow field in a small second view and the
  window shows that picture, sharp at any power. "Scope render size" (256 / 384 / 512 / 768 / 1024 px square, default 512;
  the game makes the scope's picture once, at your first scoped aim, so a size change applies after a restart -- the yellow
  banner says so) and "Scope render rate" (every frame / every 2nd frame). First live test (2026-12-24, 1024 px): about
  4.2 ms GPU a rendered scope frame (mostly per-view work, not pixels; 256-1024 cost about the same), about 2.4 ms a frame
  on average at every 2nd frame (a skipped frame still costs ~0.6 ms). See the Versions entry "Magnified optics: low-resolution scope
  render" for what it costs and how to test it.
- **New optics start Holographic.** Iron sights are found as an optic too: set their "Sight" to Off.
- **Keep the full optic (never LOD 0)** (2026-12-16, per optic): some optics' LOD 0 model, the one with the clear glass,
  hides too much of the optic. On, the optic stays on its full model even while aiming (the mod holds its LOD 0 distance
  at the game's hip value); our own sight still draws over it.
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
- **Glass near the eye** (2026-12-24, untested; Weapons column, "Gun", under "Scope glass clears within"): instead of
  swapping the optic's model, the game's glass itself (optic lenses, sunglasses, visors) is hidden or thinned where it is
  close to your eye. See Versions, "Glass shader: hide or thin the lens glass".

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
  - "Thermal look" white / black hot was reviewed offline (2026-12-24) and the patch is correct. Expect a mostly grey image with
    warm things brighter (black hot: darker), and a vignette that stays fixed inside that pass.
  - **"Thermal: cool your own body"** (default on; new 2026-12-24, untested): in real thermal (not the faked one), your own
    arms, gun and gear stop glowing right in front of your eyes. Heat within "Thermal cool: within" (default 1.0 m) of the eye
    is turned down to "Thermal cool: keep" (default 25%; 0 = cold, 100 = the game's), fading back to full heat over the next
    25 cm. "Thermal cool: which": **Characters only** (default: your body and gear, and anyone else that close) or
    **Everything near** (walls and cover that close too). First person only.
- "Swap the lens eyes" and "Lens stencil bit" are for when a hole shows in the wrong eye or lighting breaks inside
  the holes.

### Manual reload

Right column, Reload.

- Pull the magazine out with the off hand ("Travel to clear the magwell"), then stow it in the pouch or drop / throw
  it ("Magazine drop", "Throw strength"). While it's in the magwell it moves exactly with your hand down the magwell
  line: it follows how far your hand has moved along the line since the grab, so tilting your wrist no longer slides
  it (2026-12-16). "Pull force (stretch first)" adds a lag before it moves; it's 0 by default now (new ini key
  MagPullStretchCm; it was 1.5 cm).
- Pushed back up before it comes free, it clicks in again and stays in your grip: pull again to take it out, no
  re-grip needed. A magazine pulled just free and pushed straight back now reseats too (before, between 3 and 6 cm
  out it was drawn seated but was thrown and reloaded when you let go).
- Take a new one from the magazine pouch. It snaps into your hand at the tuned hold ("Pouch magazine snaps to the
  hand": At the hold, At the grip's height, or Off (as grabbed); the hold is the "Magazine in hand" rows).
- The magazine you pull from the gun follows the magwell line until it is clear, then eases into your hand at the same
  hold as a pouch magazine as it moves about 8 cm clear of the magwell ("Gun magazine snaps to the hand", 2026-12-16;
  default At the grip's height: the hold's turn and side offsets, but wherever up the magazine you gripped it; At the
  hold: the hold's height too; Off (as grabbed) = the free grab, as before). "At the grip's height" used to add the
  hold's height on top of your grip, which doubled the offset; fixed for the pouch snap too.
- "Show the magazine on the pouch" (on): while the gun is empty, its magazine waits on the pouch where you can see it.
  Off hides it there for every gun; it shows again once your hand takes it. With "No game reload animation" on, a
  dropped or thrown magazine is back on the pouch about 0.15 s after it lands, or 2 s after you let go if it never
  lands, instead of after 4 s (2026-12-14 evening; seen in the 12-16 log: two reloads "landed 150 ms ago -- to the
  pouch").
- **The magazine's mesh piece** (the part that leaves the gun and shows on the pouch): on a gun where it isn't known
  yet, it is now read from the pieces' own bone lists, the piece skinned to the magazine's bones (2026-12-14 evening;
  seen in the 12-16 and 12-17 logs: picked "from its bone list" on a gun with no learnt piece, and "its bone list
  agrees" on the rifle). A gun with no such piece says "NOT known" in the log's "manual reload: gun …" line instead of
  picking the wrong part.
- Bring it to the magwell: it turns in from "Magazine turns in from", locks on at "Locks onto the magwell at" and
  seats within "Seats within".
- "No game reload animation": the game's reload animation is dropped at its source; the reload itself (ammo,
  replication) still runs and ends when the magazine seats. (2026-12-24: skipped for the one reload "Learn this gun's reload" is
  armed for, so that reload plays the game's animation. X never had the drop.)
- A gun with a learnt reload (below) slides its new magazine in along the game's own path in the last cm before the seat,
  instead of the straight magwell line (within the same magazine ranges, from the side the game's magazine came in from).
- "Block automatic reload on empty" (default on; works in every profile, not in a vehicle or a menu): the game no longer
  reloads by itself when the gun runs dry. It reloads when you ask: X (or a pad / grip slot reload action) or the manual
  reload. While the gun in your hands is empty the trigger is held back from the game (the game reads a trigger pull on an
  empty gun as a reload), and the game's own per-weapon-class automatic reload switch is held off (put back when the row
  is turned off).
- **Weapon mechanics** (2026-12-24, v0.1, untested; see Versions, "Weapon-specific reload mechanics"): each gun's own charging
  handle, bolt or slide, and a belt-fed's feed cover and belt, are worked by the off hand. The bolt locks back on empty, and an
  empty reload must be racked (or the AR's bolt catch pressed) before the gun fires. The AK's magazine rocks in. A belt-fed's
  cover opens and its belt goes on the tray. The gun reacts to pulls, pushes and slams. Optional WAV sounds go in
  `bpvr_sounds\`.
- **Learn this gun's reload** (2026-12-24, untested; see Versions): press it with the gun in your hands, then X. That one reload plays
  the game's own animation, and the mod saves what the gun's parts did and which sounds played (`bpvr_reload_profiles.txt`). After
  that, the gun's mechanism uses its own handle travel, bolt and feed cover angle, its magazine slides in along the game's path,
  and "Mechanism sound source: Game's (learnt)" plays the game's own reload sounds for its steps.
- **Learn reloads automatically** (on, 2026-12-25): a gun with no learnt reload learns its next one by itself (that reload plays the
  game's animation once, and its sounds are assigned to steps). A reload on an EMPTY gun is the one that counts: a partial reload's
  profile is used only until the gun's first empty reload, which replaces it and is never replaced by a partial one. Once a gun is
  learnt from empty, its reload animation never plays again, whatever starts the reload (the manual reload or X). Profiles learnt
  before this have no empty / partial mark, so each gun learns once more on its next empty reload.
- **Grip boxes turn with their part** (2026-12-25): the feed cover's box turns with the cover as it opens (its offset too).
- **Night vision in the rendered scope** (2026-12-25): with "Night vision only through the lenses" on, the rendered scope (Scope
  render) gets the whole night vision effect, not the lens circles (those are the eyes'). Thermal in the scope is unchanged.
- **Hip slots ride the thighs** (2026-12-25): each hip slot pivots about its thigh's root as the thigh swings forward or back
  (crouching, stepping), turning with it; standing it sits where it was tuned.
- **The gun's sounds** (2026-12-25): at the bottom of the Reload section, for the gun in your hands. **Sound** picks one of its
  learnt sounds (the note: how many there are, its id, when it played in the learnt reload, and which other number is the same
  sound). **Play this sound** plays it (the game's own sound, even with "Mechanism sounds" off). **Its reload step** sets what it
  is for (Not mapped, Magazine out / in, Handle back / forward, Bolt release / lock, Cover open / close, Belt grab / place), saved
  to the gun's profile at once. A step with no sound of its own borrows another learnt gun's (the same kind first).

### Grip Slots

Right column, at the top: 11 boxes on the body (2 each on the stomach, chest, front hips, rear hips and shoulders,
plus the magazine pouch). Each has a place, a size, a priority and an action; where boxes overlap, the highest
priority with something to grab wins. The upper body's slots turn with the chest and the hip slots with the hips.
"Show grip slots" draws them in the headset (off / ready / edited / hover / held); turning it off frees their
SteamVR overlays.

- **Actions** (2026-12-15, untested): a pad button held while the grip stays closed (as before), or a **game action**
  sent straight to the game's own input queue, with no keyboard and no pad remapping:
  - Weapon primary / secondary / sidearm, Swap weapon (the game's own, with its short delay), Sidearm toggle, Next /
    previous weapon, Holster.
  - Item 1-9 (the game's direct item selects; which item each picks is still to be learnt), Cycle items, Cycle
    items (d-pad left), Cycle items (d-pad right), Toggle HUD.
  - **Cycle vision (NV / thermal)** (2026-12-16): the game's own vision cycle (action 0x38). The entry that was called
    "Cycle vision" before was really the d-pad right's item cycle (0x43); a saved slot with it keeps that action under
    its new name, "Cycle items (d-pad right)".
  - "Custom game action id" with its own "Game action id" row (and "Hold while gripped"), for any of the game's 672
    actions. "Write input bindings" (Diagnostics) writes `bpvr_input_bindings.txt`, every action with its bindings,
    to name them.
  - Weapon actions only fire for your **gun hand**, so a reload that misses the pouch with the off hand never swaps
    weapons. The others work from either hand. Actions the game doesn't allow at that moment (menus, vehicles) do
    nothing, the same as its own buttons.
- **Defaults:** stomachs = primary, shoulders = secondary, front hips = sidearm, right chest = item 1, left chest =
  item 2, rear hips = none. A saved ini keeps its own slot actions: set them in the dashboard to use these.
- **Rear hips** (2026-12-15): one box behind each front hip box, on the hips, with no overlap.
- **The gun's own boxes** are in the same section: pick "Gun: magazine box (this gun)" or "Gun: grip box (this gun)"
  in the "Slot" selector to edit them. They are still kept per gun.
- **NVG grab** (2026-12-16, untested): a quick grip on the goggles ("NVG grab (quick grip on the goggles)", within
  "Quick grip within", 0.3 s) swings them down or up. "NVG grab does": "Toggle: off <-> Goggles on =" (the mod taps
  through the game's off -> thermal -> night vision cycle for you; "Goggles on =" picks night vision or thermal, and
  going on from off may flash the other mode for a moment) or "Step through the modes (d-pad right)" (one step per
  grab; the default since 2026-12-16, under the new ini key NvgGrabDoes, because the toggle never switched modes).
  "NVG grab sends" picks the game action (default), the two d-pad actions, or the pad's d-pad right. Its box sits
  at the goggles; "Also without goggles" keeps a box at the forehead. Holding longer falls through to the grip slot
  under your hand, so a shoulder slot still works. Not in menus or scenes.
- **One press, one thing:** a single grip press goes to the first of: an attachment drag, the magazine, the two-handed
  grip, an attachment action, the NVG grab, then the grip slots.

### Stowed primary (2026-12-15, untested)

Right column, Gun (the "Stowed primary" section until 2026-12-23). **"Primary on the stomach"** (on, first person): the slung primary is moved from the
back to across the stomach, where the stomach slots draw it. Its place and turn are rows ("Stowed primary right /
forward / up", cm, and "pitch / yaw / roll", degrees); the default hangs it diagonally, barrel down to the left,
stock at the right chest. With the gun in your left hand it mirrors. Only the primary moves; the secondary stays on
the back. Not in vehicles. The log checks the gun really sits on the moved bone ("stomach stow: ... node 0.000 m").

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
- **Attachment actions** (2026-12-16, untested): with "Move attachments" off, a quick off-hand grip on an attachment's
  box runs its "Action on grip" (per attachment type): by default the scope switches the sight (magnifier / alternate
  reticle) and the muzzle switches the suppressor; the underbarrel is off by default because its box overlaps the
  foregrip. Any grip-slot action can be chosen instead. The game only accepts these switches while aiming, so outside
  its ADS the mod holds LT for a moment ("Aim briefly to switch (outside ADS)"). A grip the two-handed grip takes runs
  no action unless "Quick tap inside the two-handed grip runs it" is on.
- The offsets are per gun, not per attachment: a different scope on the same gun sits at the scope's saved offset.
- The sockets come from the gun's skeleton by bone name. The trigger slot's socket isn't identified yet, and the
  muzzle device's socket is the barrel's unnamed child that carries the flash hider.
- **Crash fix (2026-12-14, untested):** a gun rebuilt in the gunsmith left the mod writing your saved offsets into
  the old, freed gun, which crashed the game at a later menu open. Every write into a gun now first checks, through
  the game's own references, that the gun still exists.

### Vehicles

- **Hand-off to the game** (centre column; one value for every view profile): how much of you goes back to the
  game's animation. "In a vehicle seat" and "Boarding / leaving" each choose Nothing, Below the shoulders (the body
  sits as the game poses it; head and arms stay yours) or Everything (head, arms and gun too). The defaults are Below
  the shoulders in a seat and Everything while boarding or leaving ("Boarding lasts").
- **Seat head** (First Person Head Bone): in a seat, with the hand-off below Everything, the view turns only with the
  vehicle and your headset, and "Seat: head position smoothing" (0.5 s) keeps the torso's sway and bob from reaching
  your eyes. Your straight-ahead in a seat is the seat's own forward, not wherever the boarding animation left the
  head (it is blended in over 0.6 s when you sit down, and taken again on a recenter).
- **Seat zero** (2026-12-16, untested; "Seat: where you face = the seat's forward"): your view is set to the
  vehicle's forward when you sit down. Before, straight ahead in the seat was wherever your headset faced at your
  last recenter, so after walking to a car the view was often 40-70° off. Now the way your head faces as you sit
  (averaged over the last half second, so a glance doesn't count) becomes the vehicle's forward, once per boarding,
  turned in over "Seat: turn the view to it over" (0 = at once). A recenter in the seat still sets it again, and
  leaving the seat keeps the view where it is. "Seat: view pitch" (default -10°, negative = down) tilts that forward,
  because the seat's own forward sat about 10° high.
- **No spin on entry** (2026-12-16): sitting in a driver seat could spin the view a full turn to the left. The seat's
  forward and your facing were turned in as two separate rotations, each taking its own way round (in one log, 177°
  and 95° to the left for a real turn of 88° to the right). They now turn in together as one shortest rotation.
- **Seat: neck animation** (2026-12-16, First Person Head Bone, default 0%): in a seat the view's turn is already the
  vehicle's forward plus your headset, but your eyes ride the head on the neck, so the driving animation's
  look-around (the neck turning into a turn) still swung them sideways. At 0% the neck is held at its rest pose on the
  chest; the root, hips and spine keep the game's animation, so your eyes move only with the torso. 100% = as before.
  The hold eases in and out over "Seat: turn the view to it over" when you sit down and get up. If your eyes sit too
  low on a bike (the rest pose doesn't keep the head up over a leaning chest), raise it.
- **Vehicle profile** (right column, bottom; kept per vehicle): "Type" (Auto, Car, Bike, Boat, Helicopter, Airplane)
  and "Controls" (Auto, Off, Steering wheel, Handlebars, Flight stick). The game uses one input set for cars, bikes
  and boats; since 2026-12-23 (untested) Auto tells them apart from the game's own vehicle class, type and driving
  controls (see Versions, "Automatic motorcycle / boat detection"), so set the type only for a vehicle Auto gets
  wrong. Your Type always wins.
  - The controls work from where you grab; there is no visible wheel yet. Either grip takes the wheel or the bars,
    and turning from there steers ("Steering wheel: full lock at", "Handlebars: full lock at").
  - The right grip is the flight stick: the hand's offset from the grab is the left stick and its twist is the right
    stick's left / right. The left hand's grip, moved up / down, is RT / LT.
  - Letting go gives the normal sticks back. A hand holding the controls is left to the game's animation, which
    keeps it on the vehicle's own wheel or stick.
  - **Analog throttle / brake** (2026-12-24, untested): in a vehicle you drive, RT / LT follow how far you pull the triggers
    (they were on / off), shaped by the profile's "Triggers: ..." rows (dead zone, response curve, start, the RT / LT caps, a
    pulse fallback). See Versions, "Analog vehicle throttle".
  - **The d-pad drone has a profile of its own** (2026-12-23, untested), switched to as it takes off; the reset
    button's note then says "drone: ...". A new one has Type and Controls on Auto (flight stick) and the other rows
    at the default. It stays in force after the drone until you board a vehicle.

### Conversations

Left column, Game effects.

- **"Conversations in third person"** (on by default): while an NPC conversation is up, the Third Person profile is
  put in force over yours so the game's dialogue camera runs. The conversation is then a scene, like a cutscene
  (below, 2026-12-14, untested): your eyes take the dialogue camera's whole transform, and while that camera is within
  "Scenes: close = camera within" of your head they stay on your Head bone. The head follow and the camera steering
  stay off for its length, and your own profile comes back half a second after it closes. It is never saved as your
  profile.
- **Head view follows the head** (2026-12-16, tested: it works): in conversations the eyes stay on your character's
  Head bone, with its idle animation. The 12-16 log shows that this body is your real character and that it doesn't
  move during the talk. The explanation given earlier (the character is attached to a node) was wrong for these
  conversations: the "node" is the character itself. The log now says "the entity's own block (self node)" there.
- **The scene double (2026-12-17, built, untested):** for a conversation the game hides and freezes your character
  and plays the talk on a stand-in it makes a moment later. The stand-in has your body and face but no headgear (the
  12-17 log: 588 bones to your 596, 17 of your own pieces, 1-2 m from where you stood; in a theater part a 518-bone
  one). Your eyes used to stay in the frozen head. **"Conversations: view from the scene double"** (Game effects, on; its row hidden since 2026-12-23):
  once the mod finds the stand-in (a background search, usually within a few seconds), your eyes go into its head and
  follow its animation, with your headset's look on top. The pieces your profile hides on your own head (face, eyes,
  hair) are hidden on it while you're inside, and shown again after.
  - Conversations in third person on: you're in its head while the dialogue camera is within "Scenes: close = camera
    within" of the stand-in's head; farther away, the dialogue camera's shot.
  - Conversations in third person off: always in its head (no cuts).
  - Until it is found (0.3-5 s into a talk, or only when a theater part starts) your eyes stay in your frozen head,
    then move into the stand-in's head at once (1-2 m; no fade).
  - The log says "scene double: FOUND" and "the eyes moved to the scene double's head". If it never finds one, nothing
    changes: your own head, as before.
  - Review fixes (2026-12-17, built and deployed, untested): the search runs only while something would use the
    stand-in: in VR, and either a conversation with third person off or a scene view with "Scenes: stay in your head
    when close" on (and your own profile first person). Flat cutscenes, or that option off, no longer search at all;
    the note under the row then says "not looking: nothing would use it now". After a search that finds nothing the
    next waits 1, 2, 4, then 8 s, and a scene scans all of memory at most 4 times (each takes about 3 s); after that
    only the memory where your character and earlier stand-ins were found is searched. A new theater part searches
    again at once. A stand-in the game makes again at the same address for the next theater part is now taken (it
    used to be ignored for the rest of the talk). With third person on, your head pieces are hidden on the stand-in
    from the first frame your eyes are in it (one frame of the inside of its head showed before).
- **The conversation blur is the game's bokeh depth of field (2026-12-17):** read from the game's shader file, the
  passes that appear only when the dialogue camera runs are BokehDOFWeight, BokehBlur1AB and BokehBlur2. They drew in
  third-person conversations, never in play, never with third person off. The pass learnt as "the backdrop" was
  TextureMulColor, a plain textured quad drawn in every conversation (also the ones without blur), so skipping it never
  helped. "1st person + scenes: depth blur" off (default) now replaces the bokeh's last pass with the sharp picture in
  conversations and cutscenes ("depth of field (scenes)" lines); its note adds "bokeh replaced" while it does.
- Summaries name each pass (up to 40) and list what's new since the last conversation. The game's named shaders (other
  than blurs) are no longer learnt as a backdrop or skipped as new, and a pass drawn in the frame or two before a
  conversation is noticed no longer counts as normal play. A learnt pass is forgotten only after it draws in 30 frames
  of play (it was one draw).
- Scene body census: "LIKELY A SCENE DOUBLE" = 8+ of your non-base pieces, or a bone count within 16 of yours and 5+
  pieces (it used to need your exact bone count, which the stand-ins never have).
- To test: talk to the same two NPCs with third person on and off. Say where your eyes are, whether any face or hair
  shows (also on the very first frame your eyes enter the stand-in with third person on), and whether the blur is
  there. Send the "scene double", "scene view", "depth of field (scenes)" and "conversation backdrop" lines. The
  "scene double: none yet" lines now say which memory each search covered; "N whole-memory passes in this
  conversation -- the hint regions only from now" and "no search now -- nothing would use the double (why)" show the
  new limits. A flat cutscene should log only the "no search now" line.
- **Camera steer pauses in every conversation** (2026-12-16 evening): with "Conversations in third person" off the
  camera steer kept pushing the right stick against the game's dialogue camera. It now pauses for the conversation in
  every profile, as it already did for scenes.
- "1st person + scenes: depth blur" (the blur field around the speakers) and "1st person + scenes: backdrop" (the
  blurred full-screen backdrop) are off by default, and now also off in conversations whatever profile is in force
  (2026-12-14; the blur was still on with "Conversations in third person").
- **The blur was still there** (fix built 2026-12-16, untested). Two likely causes and the changes:
  - The backdrop skip watched only the texture the HUD is drawn into. With the game's dialogue camera, the finished
    picture is put together in another texture, so the backdrop drew where the mod wasn't looking. The mod now follows
    the texture that is actually shown, every frame.
  - The mod learns which passes are "normal" outside conversations. It also learnt them in menus, such as the vendor's
    shop, and probably learnt the backdrop there, so it counted as normal. Now they are only learnt in real play, 3 s
    after a conversation or cutscene.
  - A known backdrop pass is now skipped on any screen-sized texture during a conversation.
  - At each conversation's end the log has a "conversation backdrop: that conversation is over" line, then one line
    per full-screen pass shader: where it drew, whether it counted as normal or as a known backdrop, and how often it
    was skipped. If the blur is still there, copy those lines.
- With "Conversations in third person" off, conversations stay in your first-person view. "1st person: conversation
  camera" (off by default) then also removes the game's dialogue shots and cuts: the view stays where the
  conversation started and the right stick still turns it.

### Cutscenes

Left column, Game effects. New 2026-12-14, untested.

- **"Cutscenes"**: what happens while the game plays a cutscene.
  - "Stereo, the game's camera" (default): the Third Person profile is put in force, as for conversations, and your
    eyes take the game camera's whole transform: its position and its full rotation, pitch and roll included. Nothing
    of the mod's own view (head bone, turn, lean, eye offsets) is added.
  - "Flat screen": the game's own picture on the flat screen, as in menus. The comfortable choice if a cutscene's
    camera moves make you queasy.
  - "Off (your view)": nothing changes during cutscenes.
- The "Scenes:" rows apply to cutscenes and to conversations in third person:
  - **"Scenes: headset look on top"** (on by default): your head's turn and movement since the scene began are added
    on top of the scene camera, so you can look around the shot. Off = the eyes are the scene camera exactly.
  - **"Scenes: First Person View Within"** (was "Scenes: stay in your head when close" + "Scenes: close = camera within",
    one row since 2026-12-23: its inline ON / OFF, then the distance; on by default; tested in cutscenes): while the scene camera is within
    "Scenes: close = camera within" (3 m) of your character's head, your eyes stay on the Head bone, as in first
    person; further away, the scene camera takes over again. "Scenes: head animation turns the view" (on) lets the
    head's animation turn the view; off, only the head's position is used and the view keeps the level facing the head
    had when it began. Only when your own view profile is a first-person one.
- A cutscene is recognised from two signals, only while no menu or conversation page is up and you have no gameplay
  control: the game's Theater system playing a scene, or the input action set the game switches to (the back menu and
  conversations use the same set, which is why menus are excluded). The Theater signal is from the game's code and
  not yet confirmed in a session; the log's "cutscene watch" lines say which signal fired ("by the theater" / "by the
  input set"). The cinematic manager the mod read first never reported anything and isn't used. The headset's own
  field of view is used: a shot filmed with a long lens looks further away than on a flat screen.
- "1st person + scenes: depth blur" and "1st person + scenes: backdrop" also apply in cutscenes, whatever
  profile is in force. The backdrop is recognised in a cutscene only after it has been seen once in an NPC
  conversation (any character, any session; kept in `bpvr_backdrop.txt`).

### Cover and shoulder swaps

- **"No auto cover"** (centre column, under "View profile"; every profile, Third Person too since 2026-12-23; on by
  default; new, untested): the game's automatic cover never
  takes hold of you in first person. It used to grab the player, break the two-handed hold on a rifle and could drop
  the first-person view. Teammates and enemies keep theirs. Off, it's the game's own (before 2026-12-23: also in Third
  Person; now the block acts in every profile).
  - **Finding cover (2026-12-14 evening, untested):** the mod now looks up the game's cover state in the game's own
    table of the body's states, so the block should be in place within about a second of a spawn or redeploy. The
    old memory search is only a last resort, and it no longer gives up after 6 tries. The row's note shows where it
    stands: "on", "on -- but IN COVER (see the log)", "waiting for the body's state tree", or a search in progress.
  - The log's "cover watch" lines record each time cover is entered or left, and whether the block was in place.
    The game's "near cover" state is only logged, not blocked.
- **"Block automatic shoulder swaps"** (right column, Gun; on by default): the left / right shoulder swaps that
  cover triggers are blocked in first person. RB's own swap still works.

### HUD and world markers

- **HUD per eye** (left column, HUD): the in-game HUD and conversations are IPD-offset per eye so the HUD sits
  straight ahead at "HUD distance", with "HUD size (centred)" and the right / down offsets. The HUD's texture is
  looked for again when a menu closes, the HUD is shown, or 5 s pass with nothing offset.
- **World markers** (tags, objectives) are placed by the game with its own camera, which the mod steers to your head,
  so they sit on their targets in the view. In First Person Head Bone the camera used to be steered to the chest, so
  a head turn alone left the markers behind; it is now steered to where you look there too.
- **The HUD with "Trim unseen rows (two views)"** (2026-12-18, untested; see Stereo and image): the game centres its
  HUD in each eye's shorter picture, about 13° low, so the mod moves the shared HUD back up, the same in both eyes,
  and corrects the world markers to match. The "HUD placed per eye" note then reads "two views, row trim: N HUD draws
  moved …% of the height".
- **The HUD in AER** (2026-12-17, untested). Normal stereo can't move its HUD per eye (both eyes share one HUD
  picture), so there the HUD and the markers look infinitely far away, and the markers sit on their targets. AER now
  matches that:
  - **AER HUD depth** (its row "AER: HUD depth" removed 2026-12-23: always "Infinity (as normal stereo)"): each eye's HUD sits on that
    eye's own straight-ahead, so the HUD looks as far away as in normal stereo. "HUD distance" is the old AER
    behaviour: the HUD converges at "HUD distance". With "Infinity" the HUD's outer edge also no longer gets cut off in
    the other eye.
  - **The aiming reticle and other HUD layers** the game lays over the picture in one piece (the ADS reticle layer) now
    move with the rest of the HUD in AER. Before, they stayed at the eye picture's centre, about 15° to the side and 13°
    low, so they looked doubled. The game's own picture laid into the same texture is recognised and never moved.
  - **"AER: correct world markers per eye"** (left column, the AER sub-section under "Stereo method"; on by default, untested live; turn off
    if markers look wrong in AER): the game works out
    each marker's screen position with the current eye's off-centre view, and the HUD shift then moved it a second
    time, so markers sat off their targets (to the side and high), differently in each eye. Now each marker's
    position is corrected right after the game computes it, so in each eye it lands on its target. Needs "HUD placed
    per eye" on (the row's note says when it is acting). With "AER: HUD depth" on "HUD distance", markers converge at
    the HUD distance like the rest of the HUD.
  - **"HUD size (centred)" in AER** is scaled up to cover the same angle as in normal stereo, up to the whole screen.
    Above about 0.82 (on a Quest 3) it can't match any more: the row's note then says "AER: HUD size capped at 1.00
    (wanted …)".
  - In AER the HUD's texture is also looked for again when AER is switched on or off with the HUD up, and both eyes'
    frames are checked, in case each eye's HUD goes to its own texture.
  - **Test with one eye closed:** in AER, ping something about 20 m ahead (aim and press A) and look straight at it.
    Close your left eye, then your right eye: in each eye the marker should sit on the pinged spot, not beside it or
    above it. Then with both eyes open it should look like one marker on the spot, at the same depth as the compass.
    Turn "AER: correct world markers per eye" off and repeat: the marker should jump off the spot in each eye (that is
    the old behaviour). Do the same while aiming down sights: the game's reticle should look single and centred in
    front of you.

### VR HUD (untested)

Left column, "InGame Hud Screens" under HUD (the right column's "VR HUD" until 2026-12-23). New 2026-12-16, not yet tried in the headset. **On by default**, with all its
panels on (prompts, ammo, the compass watch and the wrist screen); turning "VR HUD" off removes every panel. The mod
draws its own small panels as SteamVR overlays attached to the controllers. **The game's own HUD is not changed, and
world markers are never touched**: if you want, turn the duplicates off in the game's own HUD / Interface options.
The panels show only in stereo, in game (no menu page, no back menu) and in the first-person profiles; Third Person
keeps the game's HUD.

- **Prompts on the button's hand** (on): a button prompt appears above the controller whose button does it,
  labelled with that controller's button: "X Pick up" or "X Interact" (loot) above the X hand, "RS Hold: Carry" above
  the right hand. With the gun in your left hand and mirrored controls, the label follows the mirror (the game's X then
  shows as "A" on the right hand). LT / RT prompts go on the off hand / gun hand (the triggers). Up to 3 prompts per
  hand. Rows: "Prompt height", "Prompt back", "Prompt tilt toward you", "Prompt width", "Control legends (turret /
  seat)".
  - **Third build (2026-12-16): "every button prompt should appear".** The first build only knew five prompts (pick up,
    loot, use while carrying, carry), so focus (hold Y), entering a vehicle (X) and climbing (A) never showed. The
    prompts now come from the game's own data:
    - **the game's own prompt list** (the one its HUD prompt widget draws): focus, and the other prompts your character's
      state offers;
    - **world interactions** (loot, pick up, carry, enter a vehicle, and any interaction the game marks as prompted, even
      ones the mod has never seen). New interactions need about 2 seconds after a context change (a menu, a vehicle)
      before they can show; the known ones show at once;
    - **"Control legends (turret / seat)"** (on): the game's standing control list for a turret or a seat, shown after
      the momentary prompts. Turn it off to see only the momentary prompts.
  - **The button** is the one the game binds the action to, read from its controls, so it follows a rebind in the
    game's menu. (2026-12-16 evening: the first build read the game's button numbers in the wrong order, so the log
    said "MISMATCH" and every prompt outside the fixed list was hidden after that. The order is now checked against
    your input bindings dump: A X Y B, LT LB RT RB. The check only writes to the log now and never hides a prompt.)
    An action with no button in the current controls takes the fixed list's button, or the button of another action
    with the same input name (so "Sync shot" shows on PING's button); otherwise it isn't shown and the log says why.
  - **The text** (2026-12-16 evening) is the game's own wording where it gives one ("DRIVE" at a vehicle, "CLIMB" at a
    ledge, "CLEARED HOT"). Otherwise it is the game's text for that prompt, which is now also read from the game's
    compressed text store (the first build found no text at all). The next fallbacks are a short fixed verb ("Look
    behind", "Handbrake", "Switch seat", "Reload" ...) and then the game's input name ("Vaultpara"). The log's first
    lines from the text store show whether the decoding and the language are right. English and other Latin-script
    languages only.
  - **Hold prompts** have a ring round the button and "Hold:" in front, with the game's hold progress filling the ring
    in amber where the game gives it (focus). A prompt the game shows greyed out is drawn dimmed.
  - **Vehicles:** on foot, X shows the game's own word near a vehicle ("Hold: DRIVE"), or "Enter" when the game gives
    none. Seated, "Exit" shows only if the game asks for exit only when you can get out; if it asks every frame (the
    log says which after 2 seconds in the seat), nothing shows while seated unless the game lists it itself.
  - **Climb / vault (A)** is in the game's own prompt list (action 0xD, "CLIMB"), and now shows on A.
- **Ammo on the magazine** ("Out of the gun"; needs Manual reload): pull a magazine out of the gun and its rounds show
  on its top. A fresh magazine from the pouch shows, in light blue, the count it will load (only once the gun's
  capacity is known). Bolt and pump guns add "+1" for a round in the chamber. Nothing shows while the magazine is
  seated, on the pouch or flying, or on guns fed from the reserve. Rows: "Count above the magazine top", "Count width",
  "Count follows" (Controller: attached to the off-hand controller, no lag but it can lead the drawn magazine in fast
  moves; World: placed on the magazine as it is drawn, each game frame, including its slide into the magwell) and
  "Show reserve" (off: the rounds left to load, beside it). The count fades out quickly (60 ms) once the magazine
  leaves your hand.
- **Compass watch** (on): a watch face on the off-hand wrist with N, an arrow to a world marker and the distance. Two
  short lines go with it: above the distance, how the target was chosen ("Priority", "Priority: nearest", "Nearest",
  or "Picked" in amber for a marker you swiped to); under it, the marker's category ("Beacon"; Other with the game's
  kind number, "Other 0x2C"), plus its place in the swipe order when picked ("Ping 2/5"). It shows when you look at it
  (facing your eyes within 40 degrees, hidden past 55; "Show only when looked at"). "Compass target":
  - **Priority (ping, beacon, objective)** (default, 2026-12-16 evening): your aim ping while there is one, else your
    map beacon, else the tracked mission objective, else the nearest marker (the note then says "Priority: nearest").
    A marker within 2 m is skipped, and the arrow doesn't flip between two markers of the same kind.
  - **Nearest**: the nearest marker at least 2 m away.
  - **Nearest, held** (was Picked): the nearest marker, kept until it goes.

  **Swiping through the markers** (2026-12-17, untested): with the watch showing, a quick grip with your **gun hand**
  on the watch (within "Page swap: quick grip within", 0.35 s, shared with the wrist screen) goes to the next marker.
  Holding 0.6 s or longer and letting go goes back one.
  - The steps go round Auto, then each marker. Auto is what "Compass target" picks (Priority by default). The markers
    are those in the categories you turned on: pings first, then your beacon, the tracked objective, then the other
    categories, nearest first within each. The order stays put while you swipe and is taken afresh when you start
    again after 15 s.
  - From Auto, the first step starts at the marker the arrow already shows: a quick grip goes to the marker after it,
    a hold to the one before (review fix 2026-12-17: the first swipe used to pick the marker Auto was already showing,
    so only the "Priority" line changed). With a single marker, a swipe can only switch it between Auto and Picked.
  - A marker you swipe to stays the target until it is gone, you turn its category off or you change "Compass
    target"; then the watch goes back to Auto (the log says why). It also stays through menus and the map.
  - The watch shows which: "Ping 2/5" with "Picked" in amber, or the target with its mode ("Priority") on Auto. That
    line sits just above the distance on its own dark backing, drawn over the arrow, so the arrow never hides it
    (it used to sit where the arrow's stem crossed it whenever the target was ahead).
  - "Next / Previous compass target" in the dashboard do the same, in every mode.
  - The ring round the watch turns amber with your gun hand in the box, green while you hold, and blue once a hold
    is long enough. With "Show grip slots" on, a thin grey ring shows the box is live (the slot view can't draw these
    boxes: SteamVR's overlay limit). The wrist screen's border does the same now.
  - The box is live only while the watch shows and your off hand is free (no grip held, not on the handguard). With
    "Show only when looked at" off it is live whenever the watch shows.
  - "Compass swipe: priority" 8 wins over the grip slots (3-6) and the NVG grab (7). Against the wrist screen's page
    swap (also 8), the box nearer your hand wins. When a box loses a grip, its log line names what really took the
    press (review fix 2026-12-17: with the hand in both boxes it could name a slot while the other box had it).
  - Rows: "Compass swipe: quick grip on the watch" (on), "box past the edges" (2 cm), "box depth" (8 cm),
    "priority".

  The note under the row names the target. The markers are the game's own HUD markers that have a compass icon,
  sorted into **categories**: Objective (the mission you track), Beacon (your map beacon), Ping (aim + A), Missions
  (the other mission points and areas), People (teammates, players, NPCs), Places (the world map's 1000+ locations),
  Services (the hub's stations) and Other (everything not named yet: enemies, loot, vehicles ...). The grid of
  category buttons under "Markers: only on the game's compass" picks which ones the compass and the wrist screen's
  Markers page use (lit = used; Objective, Beacon and Ping by default). "Markers: only on the game's compass" (off)
  also limits them to what the game's own compass shows now, so its HUD options decide (it shows nothing while the
  game's compass is hidden). A mission's search area at the same spot as its point is left out. North is taken as the
  game world's +Y (to be checked). With no marker to point at, the watch still shows N and says "no target", so north
  can be checked anywhere. The 256 nearest markers can be picked, and a picked one stays picked however far away it is,
  even when other markers come and go. Rows: "Watch right / up / back", "Watch turn" (90 = the back of the hand),
  "Watch tilt", "Watch dial roll" (180 = upright when you turn the wrist to read it), "Watch width".
- **Item markers counted as Ping (2026-12-17):** the compass's first target after loading on 12-17 was a loot pickup,
  and its second "Ping" was a weapon on the ground. Both carry the same kind of marker as an aim ping, so they count
  as Ping and win Priority. Ordinary loot has no such compass marker, which is why the compass hasn't pointed at loot
  since. The log now names each ping-shaped marker's data id, owner and lifetime ("markers: Ping-shaped marker ...
  appeared / gone after"), so a session with both can tell them apart: place an aim ping near a loot item that has a
  marker and press "Write marker list" while both exist.
- **Compass categories (2026-12-16 evening):** the old "Waypoint" target followed what the game calls the marker you
  look at, not your route, so it pointed wherever you last looked. It is now "Priority", and your saved "Compass
  target" is not carried over: the default is Priority again. The categories come from your 7 marker dumps in Erewhon;
  enemies, loot and vehicles still land in "Other" until a dump outside the hub names them.
- **Compass fix (2026-12-16, second build):** the first build's compass never pointed at a marker. The open world
  lists thousands of markers, the world map's places included, and the first build gave up on any list over 1024, so
  every scan failed and only N worked. The scan now reads the whole list, spread over a few frames (about a quarter
  of a millisecond a frame). Your saved "Compass target" is not carried over: the new default is Waypoint (since
  replaced by Priority, above).
- **Wrist screen** (2026-12-16, untested; on): a small screen on the inside of the off-hand wrist (the palm side; the
  compass watch is on the back), shown when you turn it toward your eyes like the watch ("Wrist screen only when looked
  at"). It is hidden while the off hand's grip is held, so a palm-up hold on the handguard doesn't bring it up while
  you aim. It has pages, with the page name and a dot per page at the top:
  - **Weapon:** the gun in your hands: rounds ("28+1 / 30, 120 left": magazine, +1 in the chamber, capacity, reserve),
    the sight (main / alternate, and the game's sight number), the fire mode and muzzle states, and the vision (Off /
    Thermal / Night vision). The fire mode and muzzle show the game's own numbers ("2 / 3 (raw)", 3 = none) until a test
    names them. The other two weapon slots show greyed, with their rounds as last seen. The slot names Primary /
    Sidearm / Secondary are a best guess: tell me if they are swapped.
  - **Status:** stance (standing / crouched / prone; First Person Head Bone only), speed (idle / walk / run / sprint),
    hip or ADS, which way your headset faces ("275 W"), and your grid position in metres. In a vehicle: the vehicle
    type and whether you're boarding, seated or leaving, and the vision.
  - **Markers:** the nearest markers the compass knows in the categories you turned on (up to 6): the marker's category
    ("Beacon", "Objective area"; Other with the game's kind number, "Other 0x2C"), its compass direction and distance
    ("NE 045, 340 m"), and an arrow showing where it is from where you face. The compass target is amber with a bar at
    its left.
  - **Slots:** a cheat sheet of your grip slots: each action and where it is ("Stomach L+R: Weapon primary"), the
    magazine pouch, the NVG grab, the attachment actions, this screen's page swap and the compass swipe (it holds 12
    cells; with a full slot list the last ones are left out).

  **Changing pages:** with the screen showing, a quick grip with your **gun hand** on the screen (within "Page swap:
  quick grip within", 0.35 s) goes to the next page. Holding 0.6 s or longer and letting go goes to the previous page
  ("Page swap: a 0.6 s hold does": Previous page / Nothing). The border turns amber when your gun hand is on the
  screen, green while you hold it, and blue once a hold is long enough. The dashboard has "Wrist screen: next / previous
  page" buttons and "Wrist screen page". "Page: Weapon / Status / Markers / Slots" choose which pages are in the cycle
  (Markers runs the compass's marker scan even with the watch off). The page swap wins over the grip slots (3-6) and
  the NVG grab (7) with "Page swap: priority" 8. Rows: "Wrist screen right / up / back", "Wrist screen turn" (-90 = the
  palm side), "tilt", "roll" (90 = the text's top toward your fingers), "Wrist screen width" (8 cm), and the page swap
  box's "box past the edges" and "box depth". The placement defaults are a first guess: turn on "VR HUD test content"
  to see the screen's frame and tune it. Items, the health bar and mission objectives can't be read yet; see "Write HUD
  store" and "Write inventory" under Diagnostics.
- **"Mirror offsets on the left hand"** (on): every offset is the right hand's; on the left hand, right, turn and roll
  are mirrored.
- **The "VR HUD" note** says how many panels are made and why they are hidden.
- **Overlay limit:** SteamVR has 128 overlays for the whole system. The VR HUD uses up to 6 and "Show grip slots" up to
  114, so with both on, whichever is made last can fail. Turning grip slots on after the VR HUD makes the slot boxes
  fail (the log says the VR HUD panels use overlays too). With grip slots on first, a VR HUD panel fails and the VR HUD
  note says so: turn Show grip slots off, then VR HUD off and on.
- **Diagnostics** (left column, all off or buttons): "VR HUD test content" (every panel with test content and an axis
  cross, no game data), "Write VR HUD report (log)", "Prompt watch (log)", "Ammo watch (log)", "Write marker list
  (bpvr_markers.txt)" and "Write HUD option rows (bpvr_hud_options.txt)" (press it, turn one of the game's HUD options
  off, press again: the log names that option's row, for a later "hide the game's element" setting).
- **The game's own HUD options** (2026-12-16 evening, built, untested; read only, nothing is hidden yet): the game keeps
  one row per HUD element, 168 in all. Each row says whether the element is Always, Dynamic or Off now, and what each
  of the five Interface presets sets it to. The 19:49-19:51 dumps showed that "Full" is preset 0 and your "all off" is
  the Custom preset (4).
  - "Write HUD option rows" now also writes one decoded line per row and logs the change in those words, for example
    "row 100 Off->Always (custom word 0000->0001)".
  - "HUD option watch (log)" (Diagnostics, off by default) checks the rows 4 times a second, menus included, and logs
    each change. To name the rows: turn it on, open the game's Interface settings in Custom with everything Off, and go
    down the list. Set each element to Always, wait about 1 s, then go to the next. Then set the first element to
    Dynamic. Send the element names in list order (a photo of the list is enough). If every change arrives at once when
    the menu closes, the game applies them only on exit: then do one element per visit. Also switch once through each
    preset, closing the menu each time, to name presets 1-3.
  "Write marker list" adds a numbered section to bpvr_markers.txt in the game folder. It has the marker count and
  capacity, how many markers each check removed, and one line for each marker with a world or compass icon, with its
  category. The marker the game camera looks at is flagged LOOKED-AT. A summary per category follows. To name the
  categories still in "Other", press it near an enemy camp before and after tagging an enemy, next to a loot box, next
  to a vehicle, and after tracking and untracking a mission.
  "Write prompt sources (bpvr_prompt_sources.txt)" (2026-12-16) adds a numbered section with what the prompts are built
  from: the game's prompt descriptors with their text, every bound action with its pad button, the game's prompt list
  and control legend, and the actions the game is asking about now. "Prompt watch (log)" now also logs each prompt
  shown / hidden with where it came from, and the game's prompt list as it changes. A useful session: Prompt watch on,
  press "Write input bindings" and "Write prompt sources" once on foot, then walk up to a vaultable wall and a
  climbable ledge, a focus point (hold Y), a vehicle (enter as driver and as passenger), loot a body, pick up a weapon,
  open a crate and a door, carry a body and drop it, and mount a turret if there is one. Report the game's own
  on-screen text for each. (2026-12-16 evening) Each section now starts with "shown now": every prompt the VR HUD
  shows at that moment, with its button, its text and where each came from, even with Prompt watch off. Each prompt
  list entry also has the button it gets, and a "game text" block says how many texts came from the plain tables and
  how many from the compressed store. Useful next: one dump seated as a driver and one as a passenger.
  "Write HUD store (bpvr_hud_store.txt)" and "Write inventory (bpvr_inventory.txt)" (2026-12-16) are for the wrist
  screen's next pages (items, health, objectives). Each adds a numbered section and logs what changed since the last
  press. A useful session: press "Write HUD store" at full health, fall 6-8 m and press it, bandage and press it,
  cycle your items and press it, track another quest and press it, open and close the map and press it. Then press
  "Write inventory", use a bandage, press it, cycle the d-pad items left and right, and press it again. Send both
  files.
- The game is only read. The one game call reads the gun's magazine capacity (with its weapon data). It runs on the
  game's own frame callback, outside the mod's locks, at most every half second; if it ever faults, it is turned off
  for the rest of the session. With the wrist screen's Weapon page on it also runs once per weapon change, for the
  capacity shown there. The Status page's stance uses the same stance read as Real crouch.

## The dashboard

Every setting is in the SteamVR dashboard tab "Breakpoint VR"; there are no ini-only settings. Changes apply at once
(the stereo method and the graphics baseline at the next launch; the resolution is SteamVR's slider, also at the next launch) and are saved to `bpvr_settings.ini` in the game folder.
All of them live in `settings.h` / `settings.cpp`.

(Layout as reorganised on 2026-12-23 -- see Versions, "Dashboard reorganised".)

- **Left column, technical:** Rendering (with the **AER** sub-section right under "Stereo method", shown only while
  "Stereo method" is AER), Frame synthesis (its other rows show only while it is on), Game effects, HUD, InGame Hud
  Screens, Night vision, NVG profile, Diagnostics, Bug fixes, Gates, Log.
- **Centre column, the view profile:** the profile, "No auto cover" (every profile, Third Person too), recenter, then the
  profile's own rows: the eye offsets and view rows; **Skeleton IK** (Shooter Stance and the body-turn rows; in First
  Person Head Bone the **Animation Damping** sub-section and the head bone IK rows; then the lean / positional movement
  rows, every profile); Preserve Animation For:, Head look, Body (shoulder offsets), **Hands** (the old Arm IK rows
  first). In Third Person: the Third person section. Then, for every profile: Hand-off to the game, Hide body meshes,
  Skeleton tools.
- **Right column, weapons and in-game:** Grip Slots (the NVG grab rows only with "Slot" = "NVG grab box"), **Gun** (with
  the stowed primary rows and, at its bottom, the aiming rows), Weapon profile, **Gunstock Calibration**, Attachments,
  Optic profile, Reload, Controls, Movement, Vehicle profile.

Profiles are kept per thing and picked automatically: view profiles (`P<n>.` keys in the ini), weapons (`W<id>.`),
optics (`O<id>.`), NVG models (`N<id>.`) and vehicles (`V<id>.`). Each profile section has a "Reset … to the default"
button.

## Controls

SteamVR actions drive a virtual XInput pad that the game reads as its controller.

- **Triggers:** the hand that holds the weapon is RT, the other is LT; with the gun in the left hand the rest of the
  layout can mirror too (see "Switching the gun hand").
- **Grips** grab: the gun's secondary grip, the magazine and the pouch, the grip slots, a vehicle's controls.
- **Sticks:** left = move, right = turn ("Turn smoothing", "Stick full deflection"). **Stick clicks:** LS / RS.
- **Move stick dead zone** (right column, Controls; 2026-12-14 evening, untested): the game ignores small left-stick
  pushes (its own dead zone), so small steps and slow walks didn't start. On foot, a push past "Move stick dead zone"
  (0.08, measured on the stick's length, not per axis) reaches the game starting at "Move stick: skip the game's dead
  zone" (0.24) and is full at "Stick full deflection". The skip at 0 gives the old linear stick.
  - 0.24 is an estimate of the game's dead zone. To measure it: set the skip to 0, turn on "Log movement starts /
    stops (per frame)" (Diagnostics), push the stick very slowly and read the stick length in the "speed level 0 -> N"
    line.
  - Raise "Move stick dead zone" if a stick drifts. Body Follows uses it too, to tell that you're using the stick.
  - Not in vehicles (they keep their own dead zone), menus, the map or conversations, and not on the turn stick. With
    Lean to move, leaning alone walks you exactly as before; only your own stick is remapped, and the lean is added
    on top.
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

- **Resolution and AA:** see "Visual quality" above. At low resolution (SteamVR's slider) the TAA blurs and shimmers, most of all on
  head rotation. The near-object motion the TAA uses probably comes from the game camera rather than the eyes;
  feeding it each eye's rotation is not done.
- **Untested:** much of what is listed under [beta](#beta-2026-12-14) (see its marks), and everything under
  [after beta](#after-beta-2026-12-14-evening).
- **Low-detail terrain in stereo** (2026-12-14; cause found and fix built 2026-12-15, untested): the ground could stay
  coarse and blurry until a menu. The 12-15 log showed why: in stereo the game's terrain tile request readback failed
  on every frame ("100% still drawing"), because the copies into its three readback buffers run once per eye, so it
  never asked for a tile; a flat menu let it catch up. "Terrain tiles: keep unread requests" (Rendering) is the fix.
  The log's "terrain tiles" lines (with "Log frame timing" on) show held copies and successful reads; "Refresh terrain
  tiles" (Diagnostics) only helps once the reads work.
- **World markers lag fast head turns:** the game camera can only turn as fast as the game's right-stick look allows.
- **Crash opening the back menu (2026-12-14, fixed, untested):** after changing the gun in the gunsmith, the movable
  attachments (and the magazine in the hand) kept writing into the old, freed gun; the game crashed at a later menu
  open. Each write now checks first that the gun still exists. The same review fixed two smaller cases of the
  mod writing into memory that might be gone: the shoulder side after a respawn, and the thermal flags after a level load.
- **Interior shading is buggy in AER:** some shaders don't work well with alternating-eye rendering, most visibly in
  interiors. Being looked into (2026-12-17): the log now lists which of the game's "previous frame" effects run, and
  the three AER switches under "Alternating-eye rendering" let you test them one at a time (see the test recipe under
  Versions, "AER image and temporal effects"). Two known AER limits stay: the game's ambient occlusion
  (AmbientOcclusion=1) is built for a centred view and shades a little differently per eye in AER (switching AO off in
  the game's menu is the test; 2026-12-18, untested: "AO: eye's frustum" under Rendering is meant to fix it, except
  at the game's highest AO settings), and anything moving (NPCs, foliage in wind) is drawn at two different moments
  for the two eyes.
- **The HUD isn't shifted per eye** (2026-12-14 log): the per-eye shift finds no HUD draws to move, in AER or in normal
  stereo. In normal stereo only the small IPD part is missing; in AER the off-centre frustum's part is too, so the HUD
  sits wrong there. Its size in AER is now matched to normal stereo. (2026-12-17: in normal stereo the HUD can't be
  shifted at all, both eyes share it; AER now matches normal stereo's depth by default, moves the reticle layer too,
  and corrects world markers per eye. See "HUD and world markers". 2026-12-18: with "Trim unseen rows" the shared HUD
  is moved up as a whole, the same in both eyes.)
- **Frame spikes:** in normal stereo most came from "Wait for GPU readbacks" (fixed: AER only now, and capped). The
  worst one left (0.9 s) came at a cutscene camera cut, with video memory briefly at 98% of a budget Windows had
  lowered to 20 GB. Menus and deaths (fixed 2026-12-14, untested): every switch to the flat screen rendered one frame
  over the whole 7680x4320 output, and the game built a ~4.9 GB set of render targets for it; and every return to
  stereo saved the whole settings file twice on the game thread (~160 ms).
- **The camera can trail the body while moving** (on a motorcycle, in free fall): the cause isn't confirmed yet. See
  "Eyes lead the movement by" and the log's "render-time position" lines.
- **No SteamVR Motion Smoothing** (corrected 2026-12-19): the Quest 3 is connected through **Valve's Steam Link**
  (SteamVR's `vrlink` driver, in driver direct mode; SteamVR's own logs say "Using existing HMD
  vrlink.VRLINKHMDQUEST3"), not Meta's Quest Link. The "oculus" in the log's "SteamVR: headset driver" line is only the
  tracking-system name vrlink reports; since 2026-12-19 the line also gives the registered type ("vrlink/..."). SteamVR
  shows Motion Smoothing as "Not Supported" because that is the vrlink driver's own answer: no SteamVR setting,
  per-app override or settings key, and nothing the mod can call, turns it on. Between game images SteamVR and the
  headset only correct your head's rotation; what the game moves (stick turning, walking, the hands and gun, NPCs)
  steps at the game's frame rate. "Frame synthesis" (2026-12-19, untested, off by default; see "Frame synthesis"
  under Features) is the mod's own answer for stick turning and walking. The mod re-submits the last image on every
  headset frame, so SteamVR never counts a late frame ("Resubmit last image every headset frame", on). Measured on
  2026-12-19 at 90 Hz: in normal stereo the PC compositor presented about 66-71 frames a second, each game image
  exactly twice; in AER about 89, each pair 3 or 4 times in turn. (Earlier, at 120 Hz: normal stereo 80-100 of 120,
  AER about 118, re-showing an old frame up to 3 times a second.)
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
- **Head mesh classes** come from bone counts, and the thresholds rest on little data so far. Hair on a new character
  usually comes out "unsure" (shown by default), and a bandana or mask over the mouth is skinned like a beard, so it
  may be hidden as head skin. "This piece" fixes either for good; the "mesh hide" log listing shows each piece's
  bones and class.
- **The Erewhon shop menu** (page 0x18) is shown flat and its UI is not IPD-offset per eye.
- **Weapon profile key:** the gun's skeleton is read once per gun entity, so swapping an attachment on the same gun
  doesn't re-check the key.
- **First Person Immersive** isn't maintained for now; First Person Smoothed pins the head, so the head loses the
  movement animation (by design).
- **HUD elements** can't be placed one by one yet.
- **Co-op is untested:** whether the shots from the gun are authoritative for other players is unknown.
- **SteamVR's resolution slider and the graphics baseline** apply after a game restart. The baseline looks for GRB.ini under
  `%USERPROFILE%\Documents`, so a redirected Documents folder isn't found.

**Planned:** the game's own turn in place for exact body turning; weapon selection from the grip slots without
keyboard input; screen prompts (loot, grab body) on the off-hand grip; no thermal glow on your own body; identifying
the goggles without the blink; climbing and vehicle entry as special moves; HUD elements placed one by one; reload
sound, charging handle and bolt lock; frame synthesis for the hands and gun (milestone 2) and other moving things
(milestone 3).

## Files and diagnostics

Everything the mod writes goes into the game folder and starts with `bpvr`.

- `bpvr.log`: the log ("Log level": 0 errors, 1 events, 2 all). It's written by its own thread, up to 0.15 s behind;
  errors and crashes are written at once. The previous session's log is kept as `bpvr_prev.log`.
- `bpvr_crash.log`: any fault's module and offset, registers, the first 0x40 bytes at rbx / rcx and the `GRB.exe` stack
  (a vectored exception handler). At start-up the previous session's entries are added to
  `bpvr_crash_history.log`, newest last, so repeats can be compared.
- `bpvr_settings.ini`: your settings and profiles. `bpvr_reticles.txt`: the reticles learnt and discovered.
- `bpvr_actions.json`, `bpvr_bindings_*.json`: the SteamVR action manifest and default bindings, written at connect.
- `bpvr_ngx\` (2026-12-18): NVIDIA NGX's own data folder (its logs and temporary files), made the first time a DLSS /
  DLAA mode is picked.
- `bpvr_vehicles.txt` (2026-12-23, untested): the automatic vehicle type's diagnostic, appended by itself once per new
  vehicle (12 a session): the vehicle's components, its class and vehicle data, and the game's input contexts. See
  Versions, "Automatic motorcycle / boat detection".

Diagnostics, all in the dashboard:

- **Left column, Diagnostics:** "Log frame timing" (every 5 s while stereo runs: the game's frame rate and spread, how
  long Present blocks, the mod's own milliseconds per frame, and how many headset frames each new image stayed up),
  "Record animation inputs (10 s)" (logs every animation graph input that changes), "Trace the culling inputs"
  (`bpvr_culltrace.txt`; shares its hooks with the NVG lens cut), "Trace a button" (holds d-pad right or RB back for
  0.5 s and logs what it changes), "Watch weapon selection writes", and "Save thermal shaders (bpvr_thermal)" (saves
  every pixel shader that reads the thermal flag, for the player-heat work; off by default, written in the background).
  - Off by default since the 2026-12-15 review, each of them only logs: "Write HUD draw dumps (bpvr_hud_draws.txt)"
    (the world-marker frame dumps, now written in the background), "Watch flag flips + fire trace (log)", and "Log
    body / ADS / shot / gun traces".
  - "Log movement starts / stops (per frame)" (off; 2026-12-14 evening): on foot, one line per frame for 2 s after
    each move-stick push or release (longer during a slow push), and one line whenever the game's speed level turns
    on or off, with the stick's length. That line measures the game's dead zone for the move stick skip (see
    Controls). It's verbose: turn it off afterwards.
  - "Refresh terrain tiles" (button; 2026-12-14 evening): asks the game for its own terrain tile refresh. The terrain
    goes coarse for a moment and then refills; the note and the log say when the game took it.
  - 2026-12-15 batch 2:
    - "Hidden head: extra flag test" (off / also hide from every pass / also clear one game flag / the other): the
      head is hidden with a flag that keeps its shadow and some secondary passes, which is probably the eyes seen
      from outside the head. Each setting tries another way on the hidden head pieces only, so you can see which
      one removes them; everything it changes is put back exactly.
    - "Headgear trace (log)": traces the player's components around a headgear change in the back menu, to find the
      game's own apply call for a headgear swap action. Change headgear in the menu once with it on, then turn it off.
    - "Write input bindings (bpvr_input_bindings.txt)" and "Log real crouch (per frame)".
  - "Scene body census (log)" (off; 2026-12-16, v2 that evening; see Conversations): a play baseline when it goes on
    and every 30 s outside scenes, then during conversations and cutscenes the bodies within 100 m, your gear in one
    line, what is new or moved, posed skeletons like yours, and your own body's hide flags; 2 s after the scene, what
    is gone. Each census takes a memory scan of about 3 s in the background. Use it for one conversation, then turn it
    off.
  - VR HUD (2026-12-16; see "VR HUD"): "VR HUD test content", "Write VR HUD report (log)", "Prompt watch (log)",
    "Ammo watch (log)", "Write marker list (bpvr_markers.txt)", "Write prompt sources (bpvr_prompt_sources.txt)",
    "Write HUD option rows (bpvr_hud_options.txt)", "HUD option watch (log)" (2026-12-16 evening; see "The game's own
    HUD options"), "Write HUD store (bpvr_hud_store.txt)" and "Write inventory (bpvr_inventory.txt)".
    With "Log frame timing" on, the log also gets a "vrhud: 5 s" line while panels are up.
  - Phone watch and hand item browser (2026-12-19, untested): "Phone watch (log)", "Phone watch: arm now", "Phone test
    T1" to "T4", "Hand item", "Hand item: show method", "Hand item: bring it in front of me" and "Write hand item list
    (bpvr_hand_items.txt)". See "Phone watch and hand item browser" below.
  - "Log GPU time per view" (2026-12-19, branch `stereo-two-output` only; on): every 10 s two "gpu time" lines with the
    frame's GPU time split into shared work, each eye's, the 8K-only work and the mod's Present-side copies. See "Stereo
    method: two images" under Features.
- **Left column, HUD:** "Write UI list (bpvr_ui.txt)", "Find UI players (memory scan)".
- **Centre column, Skeleton tools:** "Bone motion log (test)", "Write mesh list (bpvr_meshes.txt)", "Skeleton viewer
  (left hand)", "Write bone list (bpvr_bones.txt)".
- **Right column:** "Reload trace (test)" (Reload); "Optic (press: list the gun's parts)" (Weapon profile).
- **In the log:** "game camera check" (camera vs head vs gun), "TAA (5 s)" (TAA runs and history resets per eye),
  "mesh hide" (each body piece's id, slot and state), "action watch" (each game action that starts and ends, to name
  special moves), "video memory", "third person head", "no auto cover", "reticle reader", "controller tip", "camera
  steer" (what the game camera is steered to, and any pause), "cutscene watch" / "theater:" (the cutscene signals),
  "scene view", "attachments:" (sockets found, each drag and its saved offset), "chest damping", "body follows" and
  "body follows (head bone)" (each follow's start and end, and why it ended; repeats against a wall are only
  counted), "cover watch" (cover entered / left, near cover), "move stick" (the dead zone skip in force), "movement
  trace", "frame latency" (the game's own frame queue and ours), "terrain tiles" (with "Log frame timing" on: every 5 s in
  stereo and for 15 s after it stops: the terrain texture's tile requests, how many are missed and how full its tile slots are),
  "seat forward", "vehicle class" (2026-12-23: what the game says each vehicle is, at each boarding), "GPU readbacks in
  60 s (AER)", "SteamVR: headset driver …" (at start: the driver's tracking-system
  name, since 2026-12-19 also its registered type ("vrlink/..." is Steam Link), the model, refresh rate and whether
  SteamVR supports motion smoothing for it), "SteamVR compositor (30 s)" (frames presented, re-shown and reprojected),
  "SteamVR frame timings (30 s, ...)" (2026-12-19: SteamVR's own per-frame timings summed: the app loop, Submit, when
  the poses come, the compositor's GPU and idle time, the transfer to the headset, mis-presented, dropped and re-shown
  frames, and whether the last image is resubmitted), "frame synthesis" (2026-12-19: the depth sharing test, the
  back-buffer alpha check once per connection, and with "Frame synthesis" on its textures, first depth capture, first
  made frame and every 5 s its counts, skips, GPU time and pixel shares; with Log level 2 also "depth captures (10
  s)" and the "worker:" line's made frames and passes without a submit), "render-time position (3 s)" (how far the
  character has moved on by the time a frame is drawn, for "Eyes lead the movement by"), "allocation watch (1 s)" (any
  second in which over 200 MB of textures or buffers are created: the biggest kinds and who made them), "tv clear", "game frame" (where the game systems run
  from), "stereo start: recentre / kept", and with a DLSS / DLAA mode picked "DLSS" (its start or why it's off, each
  eye's set-up, every switch between normal stereo and AER, and every 10 s the evaluates per eye and per mode, how the
  game's TAA command lists could be used, each eye's resets and jitter, and in AER which motion DLSS got), "DLSS render
  scale" (the DLSS modes' render size: asked for and got) and "NGX:" (NVIDIA's own lines). For "AER: motion vectors
  per eye" (2026-12-18, whatever the row is set to): "MV per eye" and "velocity G-buffer" in AER, "MV prediction" in
  normal stereo, and "runtime shaders reading the previous camera".
- **Mesh list** ("Write mesh list"): each piece's flags, bones per kind (face, core, gear and its NVG layer, other head
  and its hat bones, body), class and the rule that decided it; the bone indices of head pieces; and the skeleton's
  Neck subtree.
- Retired diagnostics that are no longer built are in `tools/diagnostics`.

### Phone watch and hand item browser (diagnostic, 2026-12-19)

Untested in game. User: "Build the phone watch, ideally I'd like to be able to move through the array of hidden meshes
and identify them one by one".

The intel INVESTIGATE animation shows a phone in the character's hand. The mesh list found about 41 items hanging on the
character's hand prop bones while the hands are empty: 25 on Prop_RightHand, 16 on Prop_LeftHand and 1 on another prop
bone. The game's known hide bits don't hide them, so something else does. These tools find which item is the phone and
how the game shows it. That is the first step towards a phone on the forearm as the wrist screen.

- They call no game function and write nothing into `GRB.exe`.
- Each write goes to the game's heap memory and is checked every frame. It is put back on any change of selection or
  method, at the end of a test, and when the row goes off.
- All rows are in the left column, Diagnostics, and off by default. With them off nothing else changes.

**Rows:**

- **"Phone watch (log)"** (saved; turn it off after the session). Its note says what it is doing:
  - "on: draw a weapon once": the character's attachment handle isn't known yet.
  - "on: arms on INVESTIGATE (or the button)".
  - "scanning the links ...", then "armed: learning noise, stand still (s)", then "armed: press X (N objects watched)".
  - "window +s: N changes, N new links".
  - "candidate #n (score s, hand item k); T1-T4 act on it".
- **"Phone watch: arm now"** (button, shown while the watch is on): arms without the prompt, for a control run with
  another action. It only arms after a weapon has been drawn once.
- **"Phone test T1: show (3 s)"** to **"T4: spare prop bone (3 s)"** (buttons, shown while the watch is on or an item is
  selected). Each runs for 3 s on the watch's candidate, or on the selected hand item when there is no candidate, and
  never on the weapon in your hands. It puts back what it wrote and logs the result, and the row's note shows it.
  - **T1** writes the flag the watch saw the game flip on the candidate. Until a watch has learnt one it does nothing and
    says "nothing learnt yet".
  - **T2** drives the item's bone onto your off hand's forearm, 70% of the way to the wrist, at the last animation stage
    (the way the gun follows the controller). It measures the item against that point.
  - **T3** moves the item's attachment offset by 10 cm and measures whether the item moves with it.
  - **T4** moves the attachment to a spare prop bone next to its own (the one with the fewest items on it) and drives
    that bone onto the forearm.
- **"Hand item"** (0 = none; not saved): steps through the hand items one at a time and wraps at the count.
  - If nothing has been listed yet (the watch lists them too), picking 1 starts a memory scan of a few seconds (the
    note says "scanning the memory ...").
  - The order is Prop_RightHand, Prop_LeftHand, the other prop bones, then the other attachments (the holstered sidearm,
    headgear, the hip, spine and neck helpers). The weapon in your hands is left out.
  - The note reads "#n of N: bone, hash, mesh id, components, flags, in range / not in range", plus ", shown by us" or
    ", GONE". Each selection logs one "hand item n of N" line.
- **"Hand item: show method"** (shown with an item selected; not saved). It is written every frame on the selected item
  only. After 1 s the log says how often the game wrote over it. Choices:
  - "None (identify only)".
  - "Render node in-range bit": sets bit 31 of each of its meshes' render node `+0x84`.
  - "Mesh hide bits": clears the game's hide bits 0x02 and 0x04 on its meshes.
  - "Entity flag +0xB0 bit 19": flips that bit.
  - "Learnt from the phone watch": the flag T1 writes.
- **"Hand item: bring it in front of me"** (shown with an item selected; not saved): the item's bone is driven to 35 cm in
  front of your head and 5 cm lower, and put back at the end of each frame.
  - It stays on as you step through the items.
  - Every item on that bone comes along, but only shown items can be seen.
  - Only prop bones (bones without children) are driven.
  - It needs the mod's pose edits running (First Person Head Bone, in VR). Otherwise the log says "point 6 isn't
    reached".
- **"Write hand item list (bpvr_hand_items.txt)"** (button; works with the other rows off, once a weapon has been drawn).
  For every item the file lists:
  - its attachment, bone and entity fields;
  - each mesh's flags, render node and resource;
  - the methods tried this session, with the frames written and how often the game wrote over them;
  - a "visible? ____" blank for what you saw.

**Files:**

- `bpvr_phone_watch.txt`: for each arm, the baseline memory dumps, the MID and AFTER diffs and every line. The previous
  session's file is kept as `bpvr_phone_watch_prev.txt`.
- `bpvr_hand_items.txt`.
- `bpvr.log` gets at most 8000 phone watch lines a session; the rest go only into the file.

**The session** (Log level at least "events"):

1. Turn on "Phone watch (log)" and load in. Draw a weapon once, then lower or holster it.
   - Wait until the "Hand item" note shows "N item(s) found" (a scan of a few seconds).
   - Leave "Hand item" at 0 while the watch runs: the browser's writes would show up as changes.
2. Walk up to intel until INVESTIGATE shows, and stand still for about 3 s while it is up.
   - The note goes "scanning the links ...", then "armed: learning noise, stand still", then "armed: press X".
   - Press X only once it says "armed: press X". Pressing earlier cuts the noise learning short.
   - If it doesn't arm, press "Phone watch: arm now" and wait for "armed: press X".
3. Press X (interact) and let the animation finish, then stand still for about 3 s. The note shows the window, then
   "candidate #n ... hand item k".
4. Note which hand holds the phone, whether its screen shows anything, and whether the gun was put away.
5. Press T1, T2, T3 and T4 one at a time (3 s each), watching both hands and forearms. Note what each one does.
6. If another intel item is close, repeat steps 2-3 once. That shows whether the game reuses the same item or makes a new
   one.
7. Optional control: press "Phone watch: arm now", wait for "armed: press X", then use a syringe or binoculars.
8. The browser:
   - Turn on "Hand item: bring it in front of me".
   - Set "Hand item" to the candidate's number (the watch note's "hand item k"), then step through all the items.
   - For each item, try show methods 1 to 4.
   - Note the number of every item you see, what it is (phone, map, binoculars, syringe, ...) and the method that showed
     it.
9. Press "Write hand item list", then quit normally.
10. Send `bpvr.log`, `bpvr_phone_watch.txt` and `bpvr_hand_items.txt`, with the item numbers, what each item is and which
    method showed it.

**The lines** (all start with "phone watch:" or "hand item"):

- "armed (prompt INVESTIGATE (0x...) | button); ... N links (R Prop_RightHand, L Prop_LeftHand, O other)", then one
  "prop #n ..." line per item and "noise learnt: ...".
- "WINDOW open (...)": the investigate's action class and input ids.
- During the window:
  - "+ms #n <object> +0x.. old -> new [classes ...]": each change;
  - "slot call": a call on a hand item's component, with its caller;
  - "NEW link" and "NEW player piece";
  - "action ... -> prop #n": the action object points at that item;
  - "pos #n": the item's distance from each hand.
- When the window closes:
  - "WINDOW closed ...; candidate #n (score ...)";
  - "AFTER #n: linked ..., field ... back to ...";
  - then "learnt field: ...", "nothing learnt" or "no candidate". "No candidate" means the phone is probably made for each
    action, so the fallback is the wrist screen anchored to the forearm bone.
- The tests:
  - "T1: written N frames, game rewrote it N times";
  - "T2: driven N frames; node X m from target";
  - "T3: ... moved X m";
  - "T4: link re-pointed ...".
- The browser:
  - "hand item n of N (prop #p): ...";
  - "hand item n: <method>: ...; wrote N time(s) in N frames, the game rewrote it N time(s) in the first 1 s";
  - "hand item n: in front of you: driven N frames in 1 s; node X m from the target".

## Building

```powershell
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\build.ps1"     # -> src\dll\build\dxgi.dll
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\install.ps1"   # dxgi.dll + openvr_api.dll (+ nvngx_dlss.dll) -> game folder
& "C:\Dev\VR Mod\Breakpoint\Files\src\dll\install.ps1" -Uninstall
```

- Built with the Visual Studio 2022 C++ tools. `install.ps1 -Game <folder>` takes another game folder.
- `src/dll`: the proxy DLL. `src/vr`: shared maths and the standalone hands-layer prototype. `src/tests`: offline
  tests (`build_tests.ps1`, `build_skeleton_test.ps1`, `build_manifest_check.ps1`).
- `third_party`: MinHook and OpenVR. `src/dll/third_party/smaa`: SMAA (MIT). The shaders in `src/dll/shaders` are
  compiled to headers with `fxc`.
- `third_party/dlss` (2026-12-18): NVIDIA's DLSS SDK v310.9.16 (github.com/NVIDIA/DLSS; NVIDIA RTX SDKs license,
  `LICENSE.txt` there): the headers and the static `nvsdk_ngx_s.lib`, linked with `advapi32.lib`. The 59 MB runtime
  `lib/Windows_x86_64/rel/nvngx_dlss.dll` is git-ignored: put the SDK's copy there. `build.ps1` copies it next to the
  built dxgi.dll and `install.ps1` into the game folder when it is there; without it the build still works and DLSS /
  DLAA reports "NGX didn't start". `shaders/build_dlss.cmd` compiles `shaders/dlss.hlsl` (the motion-vector pass and
  the copy into the TAA's output).
- Frame synthesis (2026-12-19): `shaders/build_fs.cmd` compiles `shaders/fs.hlsl` (the depth capture, its unpack, the
  synthesis and the one-off alpha count) into the committed `shaders/fs_*_cs.h`; the DLL has no shader compiler.
- `configs`: settings snapshots per version. `tools`: Ghidra scripts, shader extraction, bone hashes.
- `FUNCTION_MAP.md`: the reverse-engineering notes, with every game address used.

## How it works

Nothing in the mod patches game code (Denuvo). The only hooks are on system DLLs: Present in `dxgi.dll`, the XInput
DLLs the game loads, the window-size function the engine imports from `user32.dll`, and Direct3D 11 device and
context methods (draws, shader and target binds, shader and view creation, Map, compute dispatch). Game objects are
changed only by data writes, by game functions called directly, by per-object vtable copies (a data pointer swapped
to our copy of the table), and by guard pages with an exception handler. The DLL imports only `d3d11.dll`,
`USER32.dll`, `GDI32.dll`, `KERNEL32.dll` and (since DLSS, 2026-12-18, for NVIDIA's NGX library) `ADVAPI32.dll`;
`openvr_api.dll` is loaded at run time, and NVIDIA's `nvngx_dlss.dll` by NGX only once a DLSS / DLAA mode is picked.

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
   both eyes, each with its bounds and the head pose the frame was rendered with. With "Frame synthesis" on
   (2026-12-19, untested), a headset frame without a new image gets a frame the worker makes from the held image and
   its depth (copied with it at Present, captured after the game's TAA draw), submitted with the same bounds and pose.
9. **In the frame.** The HUD offset per eye, the optic windows, the NVG lens cut, SMAA and sharpening are done in the
   Direct3D hooks and at Present. DLSS / DLAA (2026-12-18) keeps what the game's TAA draw uses, then runs on the
   immediate context around the command list that carries it (NVIDIA's NGX takes no other).

## Versions

### Beta 3 (2026-12-31)
Everything since the Beta 2 update (2026-12-25). "Tested" = played by the author in the headset; the rest is built and untested.
- **The Vulkan version of the game** (`GRB_vulkan.exe`, as dinput8.dll; Installation). Same VR features as DX11 -- head and body,
  hands, guns, reloads, vehicles, grip slots, VR HUD -- plus, ported to Vulkan: HUD per eye, glass near the eye, night vision
  through the lenses with the goggles cut out of the lenses, the scope render, the AO / sun-tile / motion-vector / TAA-history
  fixes for AER, and the game's HUD pages on the ATAK. Not in Vulkan: DLSS / DLAA, VRS, SMAA, VR sharpening, vignette, thermal fill
  and own-body cooling, frame synthesis, the GPU timer. Tested: stereo, eye order, glass, AO, light leaks, scope render, night
  vision, HUD per eye, the game's HUD on the ATAK. In the author's testing Vulkan ran faster than DX11 with the same features.
- **Scope render, cheaper:** while a magnified scope is being rendered, the game's own render targets (DX11) and large GPU memory
  blocks (Vulkan) are recycled instead of being made and destroyed every frame. Roughly halved the scope's cost in Vulkan in testing.
- **Chest ATAK** ("ATAK (off-hand wrist, or the chest)"): the wrist screen and the phone can sit on your chest as a flip-down ATAK.
  Grip it with either hand and swing it down or up ("Chest ATAK: hinge by hand"); optionally it opens when you look down. **It
  flips down by itself while the RB menu or the loot popup is up** and back up when they close ("Chest ATAK: flip down for
  pop-ups"). Tested. The wrist screen's rows are now named "ATAK".
- **Interaction radius** for the ATAK and the compass watch: how far from the screen a grip still counts.
- **Charging handles:** grab anywhere in the handle's grip box, not only right behind it.
- **Movement:** the input lag / inertia that stopped small, precise moves (worst when crouched) removed. Tested. Shooter Stance lets
  the game take over while prone, so crawling works. Tested.
- **Poses: one sample per game frame:** the headset and controllers are read once per game frame, so the head, hands and gun are
  all placed from the same moment (on by default).
- **Off hand: the game's exact grip:** the off hand holds the secondary grip exactly as the game's own hand does (foregrips, moved
  attachments). Untested.
- **Interactions follow your look:** the game's "are you facing it" check (a vehicle's enter prompt) uses your head instead of the
  game camera -- for the enter prompt that didn't come up next to cars. Untested.
- **Fixes:**
  - the HUD per eye and the NVG lens cut coming back after night vision is toggled (DX11);
  - the settings overlay's picture freezing while clicks still worked (Vulkan; tested);
  - the game-HUD screen not coming back after "Screens: the game's own HUD" was turned off and on (tested);
  - the HUD overlays and the settings overlay rebuild themselves if Windows drops their graphics device (not yet seen happen
    since).
- **New defaults:** the author's settings, profiles and graphics of 2026-12-31 (configs/defaults-2026-12-31; Cloth simulation 2 in
  the graphics baseline). The release also carries the author's learnt reloads (bpvr_reload_profiles.txt: those guns need no
  learning).

### Vulkan build: the mod in GRB_vulkan.exe -- branch feature/vulkan (2026-12-30; the first notes -- Beta 3 above is current)
User: "Go ahead and build a Vulkan branch with our VR mechanics so we can see if it performs better" ... "Do it all overnight".
Built overnight on its own branch. It was tested in a stand-in Vulkan program on the RTX 4090, but **not yet in the game**.
- **Why Vulkan:** Breakpoint's Vulkan build is the game's own low-overhead renderer (the engine records GPU commands itself on many
  threads). DirectX 12 doesn't exist in this game, and translating its DX11 to DX12 was measured slower (branch `feature/dx12`).
- **What runs in GRB_vulkan.exe:**
  - **Stereo:** AER (one eye a frame), each eye at SteamVR's per-eye size. The Vulkan swapchain is made eye-sized and scaled into the
    game window, the Vulkan form of the DX11 build's larger back buffer.
  - **Head tracking:** the camera, First Person Head Bone, body IK, the gun on the controller, shots, the controllers as the game's
    gamepad, the VR HUD's own pages, reload, vehicles, grip slots. All of these are engine-side, so they work the same in both
    builds: every game address the mod uses (233) was translated to the Vulkan build and checked.
  - **Hand-off:** each finished eye is copied into the same shared textures the SteamVR worker already uses, with one extra GPU copy
    at present (about 0.03 ms of CPU a frame in testing).
- **What is off in the Vulkan build for now:** everything that hooks DirectX 11 directly. Their dashboard rows are hidden there:
  - HUD per eye (the game's 2D HUD doubles; hide or shrink it);
  - NVG lens cut, thermal look / own body, glass near the eye;
  - VRS, DLSS / DLAA, SMAA, VR sharpening;
  - the scope view and scope render (magnified optics show no picture);
  - the sun-tile, AO-frustum and per-eye motion-vector fixes (expect some light leaks, misplaced AO and shimmer on the hands and gun
    in AER);
  - the game-HUD wrist screens (the mod's own wrist pages work), frame synthesis, the GPU timer;
  - Stereo method "Stereo" runs as AER; Splitscreen Stereo is untested there.
- **Test (Steam: launch the Vulkan version), and read bpvr.log:**
  1. Look for "host: GRB_vulkan.exe (Vulkan)", then "11 of 11 vulkan-1.dll export hooks installed", then "the game's import slots:
     11 of 11 hold the vulkan-1.dll export".
  2. Look for "Vulkan surface: 3840x2160 window -> WxH buffer", then "present scaling STRETCH", then the 5 s "Vulkan present" lines
     with "SUBOPTIMAL -> SUCCESS". Repeated "the game destroys its swapchain" lines mean a recreation loop: send the log.
  3. With SteamVR: "hand-off slots imported into the game's VkDevice", then "the first frame handed to SteamVR".
  4. In the headset, check that the image fuses, that the eyes aren't swapped (close one eye), and that the horizon is level and
     steady.
  5. **Performance:** compare the 5 s "frame timing (5.0 s, AER on, Vulkan)" lines with a DX11 run using the same features. In
     the DX11 build turn off HUD per eye, sun tiles, AER motion per eye, AO frustum, TAA motion history, scope render, glass, own-body
     thermal, NVG lens cut, GPU time and the game-HUD screens. The DX11 build's Present-side work alone averaged about 2.1 ms a
     frame.
- **Known risks** (checked from the code, not live):
  - the eye order in AER (`kRenderPoseLagFrames`);
  - the Vulkan build's projection convention;
  - whether the per-eye TAA history finds its object the same way;
  - the game's HDR must stay off (the hand-off is SDR).
- Design, probes and reviews: `analysis/vulkan/` (entry_interception, handoff, render_size, module_gating, address_translation,
  verify/).

### Learn this gun's reload, and the game's own reload sounds (2026-12-24, untested)
User: "Can you view the data of reload animations, to see if they have some sort of system for playing sounds themselves, or even
seeing what gun bones are modified and how so we can create a default profile for each without making them generic? We could even
use the magazine transforms as our 'automatic slide into magwell'". Built with build.ps1, 0 warnings; not deployed, not tested.
- **What was found** (offline; FUNCTION_MAP "Learn this gun's reload"): the game's reload animations play their sounds themselves.
  Each clip carries timed events; an audio event holds a Wwise sound id. The gun's moving parts are its own bones (charging handle,
  bolt carrier / slide, feed cover, belt links, magazine), so a gun's real handle travel, cover angle and magazine path can be
  measured from its own reload.
- **Learning a gun** (Weapons column, Reload, with "Weapon mechanics" on): hold the gun, press **"Learn this gun's reload"** (its
  note: "armed: press X to reload once with the game's animation"), then press **X**. That one reload plays the game's own
  animation, even with "No game reload animation" on. The mod watches it: every frame of the gun's handle, bolt carrier, feed cover,
  belt and magazine, and every sound the animation plays. When the reload ends (at most 6 s) the result is saved for that gun in
  `bpvr_reload_profiles.txt` next to the DLL. That file is plain text, one block per gun, and is loaded when the game starts. Press
  the button again to disarm; it also disarms after 2 minutes. Learning a gun again replaces its block; delete a block to forget it.
  (Pulling the magazine instead of pressing X also works, but the animation then plays over your hand's reload and the magazine
  path is not learnt.)
- **What a learnt gun does differently:**
  - **Sounds:** new row **"Mechanism sound source"**: **Game's (learnt)** (default) / WAV files / Off. With Game's, each mechanism
    step (magazine out, magazine in, handle back / forward, bolt release, cover open / shut, belt) plays the game's own sound that
    the learnt reload played at that moment. A step with no learnt sound still plays its WAV. "Mechanism sounds" is still the on /
    off for both; its saved setting is kept. The game's sounds are not positioned at the gun and "Mechanism sound volume" does not
    change them (that row is for the WAVs).
  - **Handle / slide travel, the bolt's locked-back place and the feed cover's open angle** are the gun's own instead of the
    built-in AR 7 / AK 9 / belt 8 / pistol 3.5 cm and the "Feed cover opens to" angle. "Handle / bolt travel" still scales the
    travel. The "Weapon mechanics" note says "(learnt)".
  - **The magazine slides in along the game's own path.** Inside your "Magazine range" / "Magazine lock range" (the same pull-in
    as the straight line: no wider), and only when your hand comes from the side the game's magazine came in from, the magazine in
    your hand is drawn on the path the game's animation used, with its turn. An AK's rock-in comes from its own animation then,
    instead of the "AK magazine rock-in" estimate. A gun with no learnt path keeps the straight magwell line.
  - (2026-12-24 review fixes) The recording starts once the mod's own handle / bolt positions are off the gun (the first few
    hundredths of a second are skipped; the log says "recording kept from"), so an empty AR's locked bolt is the game's. A reload
    cut off by third person, a menu or a cutscene is not saved ("interrupted"); press the button again.
- **The one new game call** (you allowed it): the game's own 2D sound play, made only from the game's frame callback. Before the
  first call the mod checks that function matches the analysed game build. If it doesn't match, or a call ever fails, the game's
  sounds are turned off for the session (logged) and the WAVs play instead.
- **Test** (bpvr.log lines start with "reload learn"):
  1. Weapon mechanics on, first person, an M4. Press "Learn this gun's reload", then X. Does the game's own reload animation play?
     The log says "ARMED", "LET THROUGH to be learnt", "RECORDING", then "LEARNT -> bpvr_reload_profiles.txt" with a summary, then
     one line per sound. Copy the "the animation event queue (comp+0x130)" line too: it says where the sounds were seen.
  2. Open `bpvr_reload_profiles.txt`: is there a block for the gun with a handle travel near 7 cm, a magazine path and some
     sounds? `bpvr_reload_learn_last.txt` has every frame of the recording.
  3. Pull the magazine and seat a new one (manual reload): do you hear the game's magazine sounds? The log says "game sound 0x...
     posted through GRB.exe+10E3B00 ... returned ...". Rack the handle: the game's handle sound?
  4. Slide the new magazine in slowly from below: does it follow a smooth path into the magwell?
  5. Learn an AK. Does the magazine rock in by itself on the way in? Learn a pistol, then a belt-fed. Are their slide travel and
     feed cover angle right?
  6. Set "Mechanism sound source" to WAV files, then Off: the WAVs, then nothing.
  - Then copy bpvr.log, bpvr_reload_profiles.txt and bpvr_reload_learn_last.txt.

### Thermal: cool your own body (2026-12-24, untested)
User: "Thermal: the player's own heat glow ... go ahead".
- **What was found** (offline, all the material shaders the game made in a thermal session): the game's thermal heat is not a
  per-object value anywhere in memory. Every material shader that draws the scene's surfaces writes its heat with one instruction
  ("thermal on? heat : colour"), and the heat comes from the material itself, so your body and anyone else's are the same
  shader with the same heat. What is different is the distance: your arms, gun and gear are the only things within about a metre
  of your eye.
- **What it does:** while the game's real thermal is on (not "Lens Only Thermal(Faked)"), in first person, each such draw is
  made with a patched copy of its shader that turns the heat down per pixel near the eye: to "keep" within "within", back to the
  game's heat over the next 25 cm. The colour path (thermal off) is untouched. Copies are made in the background the first time
  a shader is drawn in thermal (a frame or two show the game's heat meanwhile); the game's shader is put back right after each
  draw. It also works with the goggles' lens holes on. No game calls and no game memory written: D3D only.
- Checked offline: the mod's patch code was run over the 600 collected thermal shaders: 468 surface (G-buffer) shaders patched, every
  one byte-identical to the prototype patch that D3D11 accepted and fxc disassembled.
- **New dashboard rows** (left column, "Night vision", under "Thermal look"; new keys; the last three only while it is on):
  - "Thermal: cool your own body" (default **on**). Its note: draws cooled in the last 5 s, or what it waits for.
  - "Thermal cool: within" (default 1.0 m, 0.2 to 3.0).
  - "Thermal cool: keep" (default 25%: the share of heat kept; 0 = cold, 100 = the game's).
  - "Thermal cool: which": **Characters only** (default; drawn with a character's vertex shader) / **Everything near**.
- Also: the white hot / black hot "Thermal look" patch was reviewed offline and is correct -- expect a mostly grey image with warm
  things brighter, and a fixed vignette inside that pass.
- **Test** (bpvr.log lines start with "thermal own"):
  1. Thermal on, first person, defaults. Look at your hands and gun: are they dark / dim now, and other soldiers still bright?
     The log says "thermal own: ON", then once per shader "COOLED near the eye", then a 5 s line with draws cooled.
  2. "keep" 0% and 100%: cold vs the game's glow (100% should look exactly like the setting off).
  3. "within" 0.5 m and 2.0 m: does the cool zone end where expected? Walk up to another soldier: within "within" they cool too.
  4. If the gun still glows with "Characters only", try **Everything near**: the 5 s line's "character VS / world" counts say how
     the gun is drawn. Press your face to a warm wall with Everything near: it should cool.
  5. Goggles lowered, lens holes on: still cooled? Third person: unchanged (the game's heat)?
  6. Any glow left on your own gear (a visor, see-through parts)? Those may be forward-drawn shaders, which this leaves alone --
     copy the log.
  - Then copy bpvr.log.

### Glass shader: Faded fixed, night vision fixed (2026-12-24; live: works)
Live test: "All glass" + Hidden worked ("All glass did hide any visible glass"); Faded changed nothing; after night vision the glass
was never changed again.
- **Faded now covers the glass it skipped.** The lens glass blends as a *tint*: the game draws its colour and multiplies the scene
  behind it by a second colour (dual-source blending). Faded had left every tint-type glass alone. Now it fades those toward clear
  -- the colour scaled down and the tint pulled toward "no tint" -- and the same for glass that only darkens what's behind it
  (multiplicative). "strength" 0% = gone, 100% = the game's.
- **Night vision:** while goggles are on your head (up or down), the mod's lens-cut code handles the character and gear draws, and
  glass was never applied on that path. It is now -- the glass swap runs around the game's draw inside it.
- Test: "All glass", Faded, strength 0 / 50 / 100% on the optic lens, damaged car glass from inside and glasses. Then lower and
  raise the goggles (and switch vision on / off) and check that Hidden / Faded keep working. Log: the first-change lines now say
  "FADED near the eye (dual source ...)" / "(toward clear ...)"; the 5 s line's "multiplicative" count should drop to near 0.

### Glass shader: hide or thin the lens glass (2026-12-24, untested)
User: "Also try to see if you can narrow down the glass shader for things like the optics, sunglasses, etc. If we can either
hide that pass or make it more transparent we don't have to worry about hiding the optic mesh to see through its".
Built on branch `feature/optic-glass` (built with build.ps1, not deployed, not tested in game).
- **What was found:** the game has no shader named "glass" or "lens"; every material shader is stripped of its name. Glass is
  recognised by its shape instead: a material pixel shader that writes only one colour target (or two: a colour plus a tint /
  transmittance target) and reads the pixel position, whose 4th component is the pixel's distance from the eye. The forge files
  hold 654 such shaders (468 of them lit by the scene's lights). Each one the game makes is noted when it is created.
- **What it does:** while it is on, a glass draw is made with a patched copy of its shader: within "within" metres of the eye
  being drawn (per pixel, so it works in Splitscreen Stereo, AER and Stereo alike) the glass is either **Hidden** (those pixels
  dropped) or **Faded** (its colour and opacity scaled to "strength", a tint target pulled toward clear; a 10 cm soft edge
  beyond the distance). Faded only touches glass whose blending fades evenly toward the scene behind it (premultiplied,
  additive, or ordinary see-through alpha -- for the last only the opacity is scaled, so 50% really is half); glass blended
  any other way (multiplying the scene, dual-source tint) is left as the game's rather than risk a dark lens -- the log's
  first-change line says which. The game's own shader is put back right after the draw. Copies are made in the background the first time
  a glass shader is drawn (a draw or two show the game's glass meanwhile). No game calls and no game memory written: D3D only.
- **New dashboard rows** (Weapons column, "Gun", right under "Scope glass clears within"; new keys, all off by default):
  - "Glass near the eye": The game's (default) / Hidden / Faded. Its note shows how many glass draws it changed in the last 5 s.
  - "Glass near the eye: within" (default 0.50 m): how close to your eye. An eyepiece is 5-25 cm away, a car windscreen ~70 cm.
  - "Glass near the eye: strength" (Faded only; default 0%): 0 = gone, 100 = the game's.
  - "Glass near the eye: which": **Player gear** (default: glass drawn with a character's vertex shader -- your optic and
    eyewear, other people's visors) / **All glass** (windows, canopies, windscreens too).
  - "Glass near the eye: lit glass only" (default on): only glass lit by the scene's lights, so the game's own glowing reticles
    and other unlit translucents are spared.
  - First person only. "Scope glass clears within" and "Keep the full optic" are unchanged: the LOD 0 way stays as the fallback.
- **Tests** (bpvr.log lines start with "glass"; every 5 s while on: draws seen / changed / left and why; once per shader the
  first change, with the draw's blend state):
  1. **Hip fire, opaque lens:** "Keep the full optic" on, "Glass near the eye" Hidden. Does the lens that looks solid at the hip
     vanish? If yes, the glass rows can replace the LOD trick. If not, that lens is an ordinary solid material (likely) and the
     LOD 0 way stays for it -- tell me which optic.
  2. **Aiming with the LOD 0 glass:** "Keep the full optic" off. Hidden: is the remaining tint / reflection gone? Faded at 50%:
     half as strong?
  3. **Sunglasses / goggles worn:** do the lenses vanish (Hidden) or thin (Faded)? (The characters' near clip may already cut
     them.)
  4. **"which" = Player gear:** windows, helicopter canopy and car windscreens unchanged? If test 1 / 2 show no change at all
     with Player gear, try **All glass** -- the held gun may not use a character shader; the 5 s line's "character VS / world"
     counts say which kind the glass draws were.
  5. **"lit glass only" off:** is the game's own holo / red-dot reticle affected? Any TAA ghosting where glass was removed?
  6. If a tint still lingers with Hidden, copy the "glass:" lines of that moment (blend states) for the second-target follow-up.
  - Then copy bpvr.log.
### Magnified optics: low-resolution scope render (2026-12-24; live: works, ~4.2 ms GPU a rendered frame at 1024 px)
User: "We need a better solution for long range magnified optics. What are some options, and would adding a render call at a low
resolution keep the performance hit down while giving us enough resolution to magnify long distances?" Branch
`feature/scope-render`. Built with build.ps1 (0 warnings), not deployed, untested in game. Off by default.

**The short answer.** Yes, a low resolution is enough: the optic window covers only about 450 headset pixels across, so a
512 px square render of the scope's own field is about 1:1 with your display at ANY magnification. Today's window shows the
eye's own pixels magnified: about 450 / power source pixels across (111 at 4x, 37 at 12x). But a low resolution does not make
the scope cheap. A second view costs mostly fixed per-view work that doesn't shrink with pixels: sun shadow cascades, culling
and command recording, sky / fog, GI, exposure, TAA. A 512 px view is about 2% of one eye's pixels. The estimate (to be
measured by this build) is about 1.5-4 ms GPU and 1-3 ms render-thread CPU per scope frame. The options, in short (details in
FUNCTION_MAP "Scope render"):
1. **Screen-space zoom (today):** ~0.1 ms, blurry at 4x and above (the TAA softness is magnified too).
2. **A second narrow view into an off-screen output (this build):** sharp at any power, the right LOD for the distance by the
   engine's own rules; costs the per-view fixed work above. Limits: texture / mesh streaming follows the eye's view (far
   textures may stay soft), its own exposure and TAA history, no HUD, water may lag.
3. **The same every 2nd frame (this build's "Scope render rate"):** about half the average cost; the picture is reprojected to
   the current sight line in between, so turning stays smooth (moving things update at half rate inside the scope).
4. **The scope view at reduced detail:** the small size already culls small far objects harder; a shorter draw / shadow range
   could be added later as data writes into our own output's settings (not in this build).
5. **Supersampling only the optic region ("inverse VRS"):** not possible -- variable-rate shading can only coarsen. Rendering
   the whole eye larger to get more pixels inside the window costs far more than a second view. Not recommended.
6. **DLSS / DLAA on the scope view:** saves only the pixel cost, which is already tiny. Maybe later as DLAA for nicer edges.

**What changed**
- **New rows** (right column, group "Scope render", right after the Optic profile rows; global, not per optic):
  - "Scope render: second view" (`ScopeRender`, off). Its note says what it is doing (off / waits for a magnified optic /
    held (skipped) / aiming, with the size, rate and the field of view rendered).
  - "Scope render size (px square)" (`ScopeRenderSize`: 256, 384, **512**, 768, 1024). Its note shows the measured GPU time
    per scope frame (needs "Log GPU time per view" on, the default).
  - "Scope render rate" (`ScopeRenderRate`: **Every frame**, Every 2nd frame).
- **How it runs:** the first time a Magnified optic is in your hands (first person, any stereo method), the mod makes its own
  off-screen output ("O3") and a view in it, with the same engine calls the Stereo method already uses for its second
  output. While you aim -- ADS from alignment, the game's own ADS, or your eye on the scope's axis behind the eyepiece -- the
  view renders the optic's true field (the window's size as you see it divided by the magnification, plus a margin) from the
  objective toward the zero point, with your head's "up" (the world stays upright when you cant the rifle; the reticle turns
  with it). After you stop aiming it is skipped for 3 s (a quick re-aim costs nothing extra), then parked (out of the
  engine's frame entirely: a scoped rifle at the hip costs nothing); likewise 1 s after no magnified optic is in your hands,
  in menus / third person, on a level load and with the setting off. Each aim after a park adds the view back (one engine
  AddView), so the first frame or two of that aim show the eye's pixels.
- **The picture:** captured at the moment the scope's render finishes (the same capture point the Stereo method uses), and
  drawn in the optic's window with the same window, scope tube shadow and reticle as before. Between renders (every 2nd frame)
  and when a capture is a frame off, the picture is turned to the current sight line. The first rendered frame of each aim
  isn't shown (its TAA history is from the last aim): the eye's pixels show for ~2 frames.
- **Fallbacks:** if the output can't be made (4 tries a session), the view faults, or no picture is found, the window keeps the
  eye's pixels exactly as before and the note says why. Holographic sights are unchanged.
- **Not touched:** O2 (the Stereo method's second output) keeps its own code and state; both can exist at once. VRS leaves the
  scope view at full rate. No new game function is called and nothing is written into GRB.exe.

**Test** (one session; "Log GPU time per view" on):
1. Turn "Scope render: second view" on. Equip a rifle with a magnified optic whose profile is "Magnified". The note should read
   "parked: waits for aiming" at the hip ("held (skipped)" for 3 s after an aim) and "aiming: 512x512, Every frame, field N
   deg" when you aim.
2. Aim at something far (a sign, a vehicle 200-400 m out) at 4x and higher; compare with the setting off. The picture should be
   sharp, upright, and the reticle on the same spot as before (zero unchanged). Cant the rifle: the world stays level, the
   reticle turns.
3. Note the fps with it off / on (aiming), at 512 and at 1024, and with "Every 2nd frame". Report the "scope render gpu" lines.
4. Turn quickly while aiming with "Every 2nd frame": the picture should stay steady (not judder).
5. Swap weapons, open a menu, die and respawn, fast travel / load a level while it's on: nothing should break; the log should
   show O3 parked / made again (at most 4 creations).
6. With the Stereo method (both eyes per frame) too, if you use it: both outputs at once.

**What to look for in bpvr.log** (lines start `scope render`):
- `our scope output O3 ... made (CreateOutput GRB.exe+60C200 ...)` and `our scope view ... live on O3` once per level.
- `O3's image is [O3+0x8B8]+0x.. = ... (512x512 DXGI 28 ...)` -- the picture was found; `capture textures made`.
- `aiming (...): episode N, 512x512, ...` per aim; `first optic window from the scope image (...)` once.
- Every 10 s while live: `scope render (10 s, game)` (what the engine has of O3, frames aimed / rendered),
  `scope render (10 s, Present)` (captures at the switch, adopted, windows drawn from the scope image vs the eye's pixels; a
  growing "rendered frames without a capture" or "fallback copies" means the capture isn't working) and
  `scope render gpu (...)` (**the GPU cost per scope frame**, and the frame time / gaps to compare with the setting off).
- `engine outputs: 1 window, 1 off-screen (1 of them ours)` -- O3 must be counted as ours, else stereo would step down.

**Unverified / open (live):** whether the skip byte really stops the scope view in an off-screen output (the "rendered" vs
"frames it ran in" counts tell); the CPU cost on the render thread (the fps comparison tells); whether the scope view disturbs the
eye's LOD fades (pop-in at the edges while scoped); far textures soft through the scope (streaming follows the eye); water; the
mod's AO / sun-tile / NVG passes meeting the scope view; with DLSS proper the scope view also renders at the engine's reduced
internal resolution.

### Beta 2 (2026-12-24)
Everything since Beta 1 (2026-12-17); the dated entries below have the details and tests. Added 2026-12-24 (tag `beta-2` moved
here):
- **Weapon feel:** guns lag slightly behind your hand by their weight, kick on every shot, steady with two hands, sag one-handed
  when heavy, and vibrate the controllers on shots and reload steps. Every effect is its own row.
- **Weapon mechanics on reload:** empty guns lock their bolt back; an empty reload needs the charging handle racked or the bolt
  catch pressed; belt-fed guns need the feed cover opened, the belt placed and the cover closed. Hard magazine slams and the
  bolt slamming home jolt the gun.
- **Grip boxes for everything:** the reload mechanisms (handle, bolt catch, feed cover, belt, feed tray) and every attachment
  have their own box in Grip Slots, placeable and sizable per gun; body and gun boxes show separately; the box view no longer
  runs out of SteamVR overlays.
- **Pistols** keep the weapon hand's aim when the other hand cups the grip; the hands only switch when the gun hand lets go.
- **Drones:** the Armaros (and the d-pad drone) aim where you look; a centre dot shows the true aim.
- **Usable items:** the launcher goes into your hand after the draw, with its own position and rotation per item;
  bandages and syringes play out fully.
- **Binoculars** (d-pad down): the view zooms, following the game's zoom steps; optionally raise both hands to your eyes.
- **Analog triggers everywhere:** one analog control per trigger (reset custom SteamVR bindings); partial throttle and brake in
  vehicles, with per-vehicle dead zone, curve and caps.
- **Glass near the eye:** glass close to your eyes -- optics, windscreens (damaged ones too), glasses and visors -- hidden or
  faded. Optics now always keep their full model (the old LOD 0 trick and its two rows are gone).
- **Scope render** (off by default): magnified optics from a sharp second render; the costliest option -- see Performance.
- **New defaults:** the author's settings of 2026-12-24 (configs/defaults-2026-12-24).
Before that (2026-12-23):
- **Stereo methods:** Splitscreen Stereo (two views), **AER** (one eye a frame, now the default) and **Stereo** (both eyes a
  frame through a second off-screen output). The old two-view AER and "Two images" are gone. The method is fixed at launch;
  a change on the dashboard shows the restart banner.
- **Resolution from SteamVR:** each eye renders at exactly SteamVR's requested size, on any monitor -- set it with SteamVR's
  resolution slider (per application for Breakpoint; ~360% on a Quest 3 matches the old 4K + render scale 2.0). Render scale is
  only a fallback now; game supersampling was tried and dropped.
- **Restart banner:** a yellow banner across the top of the settings overlay whenever something needs a game restart
  (stereo method, SteamVR resolution changed, graphics baseline applied).
- **Performance:** column trim (Both eyes, ~8-9%), row trim, the cover-only shoulder-swap guard (was ~900 exceptions a frame),
  DLSS / DLAA in every method.
- **Audio:** the game's listener at your eyes; tight camera follow.
- **Body and hands:** legs turn the short way; off hand draws weapons from grip slots; pick-up head tilt follows your look;
  bandages / syringes hand the arms to the game; seat view pitch tilts the head bone (NVGs follow).
- **Vehicles:** "View follows vehicle tilt" (per vehicle; default 0 = level horizon).
- **Weapons:** block automatic reload on empty (no code patch); reticles upright in optics.
- **NVG:** monocular profiles correct in AER.
- **Third Person:** camera pitch from the right stick only. View profiles trimmed to First Person Head Bone and Third Person.
- **Dashboard:** reorganised (Skeleton IK, Animation Damping, Game Authoritative Skeleton, Gunstock Calibration, InGame Hud
  Screens ...).
- **New defaults:** the author's settings and graphics of 2026-12-23 (configs/defaults-2026-12-23).
- **AI Tuner 0.4.0** (separate optional version.dll): Behaviour tab, profiles, squad clusters.
### Weapon weight and recoil (2026-12-24, untested)
User: "We need to add a weightiness and recoil to guns. We can base the weight on the weapon's handling stat ... simulated sway isn't
one I want to fight against, but that sense of lagging behind movement is a good place to start. If you know of other ways to give a
sense of weight to a weapon held in hand please add them as testing alternatives." Branch feature/weapon-weight; built with
build.ps1 (0 warnings) and copied beside the game as dxgi.dll.feature-weapon-weight (the game's dxgi.dll is unchanged); not tested.
- **New dashboard group "Weapon feel"** (Weapons column, below Gunstock Calibration; first person only, on foot, a gun in the
  hands). Its rows show only while "Weapon feel (weight and recoil)" is on (on by default). The note on that row says the gun's
  weight and where it came from, the kick per shot, and whether two hands hold the gun.
- **What moves:** the gun and the hands holding it, never your view. The shots follow the moved gun ("Shots follow the gun"
  already reads the gun as drawn), so the sights always show where the shot goes; it is not a visual-only effect. The gunstock
  calibration and the grab tests still read your real controllers. With "ADS when the sights line up", ADS is held for 0.4 s after
  each kick, so recoil doesn't drop you out of it.
- **Weight per gun (0 light .. 1 heavy):** from the game's own aim-down-sights time stat, which is the core of "Handling" (0.15 s
  gives 0, 0.45 s gives 1). The mod saw that stat only when the game read it, at the game's ADS (until 2026-12-24: see the next
  bullet). Until then, or with
  "Weight from" = Gun length, the weight comes from the gun's length (0.45 m gives 0, 1.20 m gives 1). A pistol is at most 0.1.
  "Weight (this gun)" in Weapon profile multiplies it.
- **(2026-12-24) The game's own stats, read at once** (user: "This was my original intention, I would prefer to use the game's
  stats"). With "ADS when the sights line up" the game almost never read the ADS time itself, so every gun used its length. The
  mod now reads each gun's ADS time and recoil (vertical, right, left, multiplier) from the game's stat table, the same table the
  game's own stat getter reads, every 0.25 s and on a weapon change. It reads the player's stat table first (the current gun,
  attachments included), then the gun's own stat table, then the gun's base firearm data. Nothing is called or written. So the
  weight comes from the ADS time for every gun, and "Recoil from: Game's recoil stats" has the values before the first shot.
  The length is used only when no ADS time is found. The note says where the weight came from, e.g. "ADS time 0.32 s (stat
  table)". When the game reads a stat itself, its value is used, and the log compares it with the read ("weapon feel: scan ...
  vs the game's read ..."). Each gun's reads are logged once ("weapon feel stat read: ...").
- **The testing alternatives (each its own row; defaults are moderate):**
  1. **Lag behind the hand** (1.0 x): the gun follows your weapon controller through a critically damped spring. It runs at
     12 Hz for a light gun and 4 Hz for a heavy one, and the setting scales that time. It never overshoots, so there is no sway.
     Only your real hand movement lags; stick turns, walking and recentring don't. It is clamped by "Lag: at most" (5 cm) and
     "Lag: turned at most" (6 deg). "Lag: turning" (1.0 x) sets the rotation's share; 0 lags position only.
  2. **Two hands steady it:** with the support hand on the gun, "Two hands: lag" (0.35 x) and "Two hands: recoil" (0.6 x) apply.
     "Gunstock calibration: lag" (0.5 x) applies while the gunstock calibration places the gun.
  3. **Recoil kick** (0.5 x): each shot lifts the muzzle about the wrist, pushes the gun back along the barrel and adds a small
     random yaw and roll. It peaks after about 40 ms and is about 95% back within "Recoil: back within" (0.25 s). Full auto builds
     up a little and can't climb past 12 deg. "Recoil from":
     - **Game's recoil stats:** the gun's own vertical and horizontal recoil as the game reads them per shot (degrees). The class is
       used until the first shot is seen.
     - **Weapon class:** pistol 1.6 deg, SMG 0.8, rifle 1.0, long gun 1.5.
     - **Game's measured kick:** what "No recoil" removes from the game's aim each frame, its rise only, within the gun's kick
       time after each shot (the game's own recovery is left to the mod's springs). This needs No recoil on. The log lines
       "weapon feel: game kick delta" show the game's signed per-frame kick for checking.
     "Recoil: push back" (1.0 x) scales the 1.0-2.5 cm push per class; "Recoil kick" scales the push too. "Recoil (this gun)" in Weapon profile scales both.
  4. **Vibration** (0.6): a buzz on the gun hand at each shot, stronger for harder-kicking guns, and half as strong on the support
     hand while it holds the gun. With "Vibration on reloads", the manual reload's steps buzz too: taking a magazine, pulling it
     out, clicking it back in, and seating it. "Vibration through" picks SteamVR Input (new vibration actions in the bindings) or
     Legacy pulse; if nothing buzzes, try the other one.
  5. **One-handed droop** (4 deg): a heavy gun (weight over 0.6, not a pistol) held in one hand slowly sags (about 2 s) up to this
     angle. It comes back up within 0.3 s once the support hand takes it.
  6. **ADS settle** (0.4 deg): a small dip that settles back (about 0.3 s) when the sights line up.
- **No game call and no game writes were added.** The stats come from the game's own reads through the stat hook the mod already
  has for the move speeds.
- **Test:**
  1. Draw a rifle and sweep it quickly. The gun should trail your hand slightly and catch up without swinging past. Stand still and
     it should sit exactly on your hand. Turn with the stick and walk: no lag.
  2. Grip the support grip: the lag should shrink.
  3. Fire single shots: the muzzle should kick up, the gun should push back, and it should come back. Then fire full auto,
     preferably at a wall to see where the shots land. With ADS from alignment, ADS should hold through the shots.
  4. Check that the shots vibrate. If nothing buzzes, set "Vibration through" to Legacy pulse. Do a manual reload and feel the
     steps.
  5. Try a pistol, a rifle, a sniper and an LMG. Use ADS once with each so its aim time is seen. Compare the weight in the note
     with the game's Handling bars.
  6. Hold an LMG with one hand for a few seconds: it should sag, then lift when you grip it.
  7. Send bpvr.log. It has "weapon feel stat census" lines (every stat the game asked, with its value), "weapon feel: RP" (the
     gun's recoil block), "weapon feel (5 s)" lines (shots, kicks, lag and kick sizes, vibrations sent) and "weapon feel: vibration".
- **If SteamVR shows custom bindings for Breakpoint VR,** the new vibration actions may be unbound there. Bind "Vibration - left /
  right hand" to each hand's haptics, or use Legacy pulse.
### Weapon-specific reload mechanics (2026-12-24, untested)
User: "I would also like to add a more nuanced weapon reload system. These should be based on the animations of the guns
themselves. Like an lmg has a bolt that needs locked to the rear, the feed tray cover that needs to be lifted, then the ammo belt
needs to be placed on the feed tray ... An m4 on empty has a bolt lock to the rear ... either the bolt release needs pressed or the
charging handle pulled back and released. An AK has a hinged magazine with a charging handle on the side". v0.1, branch
feature/reload-mechanics. Syntax-checked only (`cl /Zs`), not built with build.ps1 in this step, not deployed, not tested.
(2026-12-24 fixes: reserve-fed empty test, parked bone writes on a gun switch, pending steps cleared by a game reload / death /
timeout, handle and cover boxes no longer take chest-slot grabs; built with build.ps1, 0 warnings; not deployed, not tested.)
- **What it does.** The gun's own mechanism parts now move: its charging handle, bolt carrier (or a pistol's slide), a belt-fed's
  feed cover and ammo belt. They are the gun skeleton's own bones (wb-ChargingHandle, wb-BoltCarrier, wb-CoverBoard,
  wb-Chain0..4), moved the same way the manual reload moves the magazine. It works on top of the manual reload: the magazine flow
  is unchanged.
- **Which mechanism a gun has** is worked out from its bone names when it comes into your hands. The log says what was found:
  `reload mechanics: weapon XXXXXXXX (N bones): AR-15 (auto) -- handle ...`.
  - **AR-15:** the handle on the centre line at the rear, the bolt carrier under it.
  - **AK:** the handle on the right, no separate bolt.
  - **Belt-fed:** a feed cover and belt bones.
  - **Pistol:** a slide and no handle.
  - **Side cocking:** the handle on the left and forward (HK / SCAR-like).
  - To override it, use "Mechanism (this gun)": 0 auto, 1 none, 2 AR, 3 AK, 4 belt, 5 pistol, 6 side. It is saved per weapon.
    The row's note shows what auto found.
- **AR-15 (M4):**
  - The bolt locks back when the gun runs empty. Firing the last round plays bolt_lock.
  - After an empty reload, the new magazine fires only once a round is chambered. Either pull the charging handle back (at least
    "Pull to chamber" of its travel, 80%) and let go, or press the bolt catch with the off hand's grip. The bolt catch box is on
    the left of the lower receiver, above the rear of the magwell.
  - Until then the trigger is held back from the game.
- **AK:**
  - Rack the side charging handle after an empty reload. There is no bolt hold-open.
  - The magazine rocks in: brought to the magwell tilted forward, it hooks on its front lug and turns with your hand. It seats
    only once rocked home (within 5 degrees). "AK magazine rock-in" sets the largest tilt; 0 = straight in like the AR.
- **Belt-fed (LMG):**
  - The feed cover lifts by its rear. Grip it and raise your hand: the cover turns about its front hinge, and the rear sight and
    the optic ride it.
  - Let go past half of "Feed cover opens to" (75 degrees) and it stays open. Let go below that and it falls shut.
  - After a new box is seated, the belt hangs out of the box. Grip the belt's end, bring it to the feed tray, and let go there
    with the cover open. Then close the cover: push it down, or let go below half-open.
  - Firing waits for the belt on the tray and the cover shut, and for the charging handle after an empty reload.
- **Pistol:** the slide locks back on empty. Pull the slide (grip its rear) or press the slide stop.
- **The gun reacts to your hands** ("Gun reacts to the hands", 1.0x; 0 = off). This is a small spring on the gun's position
  (12 Hz, damped):
  - Pulling the charging handle off its track drags the gun toward your hand, turning it about the grip by up to a few degrees,
    plus a small pull back as the handle comes back.
  - Pushing the feed cover past shut dips the muzzle.
  - A hard magazine slam (faster than 0.8 m/s into the magwell) kicks the gun up: about 2 degrees and 0.8 cm per 1 m/s over.
  - The bolt going home nudges the gun forward and down.
  - **Merged with Weapon feel (2026-12-24, untested):** while "Weapon feel (weight and recoil)" is on, these jolts and drags go
    through the feel's solve with the recoil: the same spring, but a heavy gun moves less (0.75x for the heaviest, 1.25x for the
    lightest) and "Two hands: recoil" steadies it while the support hand holds the gun. Each mechanical step also buzzes with
    "Vibration on reloads": handle back / bolt locked (off hand), handle forward / bolt released (off hand, and the gun hand feels
    the slam), cover open, cover closed (both), belt taken / placed. With Weapon feel off, the reload's own spring works as before.
- **Mechanism and attachment boxes in Grip Slots (2026-12-24, untested):** Grip Slots' "Slot" list now ends with the gun's
  mechanism boxes -- "Gun: charging handle / slide", "Gun: bolt catch / slide stop", "Gun: feed cover", "Gun: belt" (the hanging
  belt's end, to grab it) and "Gun: feed tray" (where you let the belt go, cover open) -- and the five attachment boxes
  ("Attachment: scope", side rail, underbarrel / foregrip, muzzle device, stock). Each has Box right / forward / up (moved from
  where the mod puts it, in the gun's frame) and width / depth / height, saved per gun. With "Show grip slots" on, the gun's
  mechanism boxes are drawn (dim when they take no press right now, bright when they do, highlighted while picked). Attachment
  boxes are drawn with "Move attachments" on, or for an attachment that has an action. Picking an attachment here also picks it in
  Attachments. The old single "Mechanism grab box" size is gone (each box has its own; same 6 cm default, tray 7.8 cm).
- **Fix (2026-12-24):** an empty reload's chambering step was cleared by the game's own refill, which comes about a second after
  the magazine is dropped -- before you seat the new one -- so the M4 needed no rack. A refill during the manual reload no longer
  counts as "the game reloaded by itself".
- **Sounds** ("Mechanism sounds", on; "Mechanism sound volume", 80%). The game's own reload sounds are numeric Wwise events
  inside its data, and posting one would be a new call into the game, so the mod plays its own WAV files instead:
  - Put them in `bpvr_sounds\` next to dxgi.dll.
  - The names are `<event>.wav`, or `<kind>_<event>.wav` for one kind only (kind = ar, ak, lmg, pistol or side).
  - Events: handle_back, handle_forward, bolt_release, bolt_lock, mag_out, mag_in, cover_open, cover_close, belt_grab,
    belt_place.
  - PCM or float, mono or stereo, played on the default Windows output device through XAudio2 (part of Windows).
  - A missing file plays nothing. The row's note says "(no sounds)" when the folder has none.
  - No sound files are shipped.
- **Grabs.** Off hand only, and only while it isn't holding a magazine. A grip press inside a mechanism box ("Mechanism grab box",
  6 cm) takes it before the magazine and the support grip. When the press is also inside the magazine box or the support grip box,
  whichever box's centre is nearer wins (the bolt catch skips the magazine box's test).
  - (2026-12-24 fix) When nothing is waiting to be done (no round to chamber, no belt or open cover), the charging handle and the
    feed cover take a grip only when your hand is clearly on them: inside half the box, and not inside a body slot's box, the
    support grip box or an attachment box. Reaching for a chest slot next to the handle now takes the slot. A locked-back bolt on
    an empty gun counts as nothing waiting.
- **Reserve-fed guns** (2026-12-24 fix): "empty" and "a round to chamber" now also read the gun's own rounds-in-the-gun record,
  the same one the HUD and "Block automatic reload on empty" use. A gun whose magazine count stays 0 while it has rounds is no
  longer shown with its bolt locked back while firing, and racking it after a reload works.
- **Nothing waits forever** (2026-12-24 fix). A waiting step (chambering, the belt, the feed cover) is cleared, with a
  `reload mechanics: ... the pending steps cleared` line, when:
  - the game reloads by itself and the round count goes up (also with rounds left; before, only from a fully empty gun),
  - you die, respawn or load,
  - you switch weapons,
  - or it has waited 60 seconds with the magazine in and no hand on the part (`safety timeout`). If you see that line, a grab box
    is probably in the wrong place on that gun: say which gun.
- **Switching guns** (2026-12-24 fix): a gun put away with its handle or bolt moved by the mod gets the parts put back as soon as
  it is in your hands again (`gun owner ... in the hands again -- N mechanism bone write(s) left on it put back`).
- **New rows** (right column, Reload; the rows under the toggle show only while it is on):

  | Row | Default |
  |---|---|
  | Weapon mechanics | on |
  | Mechanism (this gun) | 0 auto |
  | Empty reload needs the bolt | on |
  | Bolt locks back on empty | on |
  | Mechanism grab box | 6 cm |
  | Handle / bolt travel | 1.0x (AR 7, AK 9, belt 8, side 7, pistol 3.5 cm) |
  | Pull to chamber | 80% |
  | Feed cover opens to | 75 degrees |
  | AK magazine rock-in | 15 degrees |
  | Gun reacts to the hands | 1.0x |
  | Mechanism sounds | on |
  | Mechanism sound volume | 80% |
  | Gun bone motion log (test) | on |

  Needs "Manual reload" and a first-person profile.
- **Diagnostics** (bpvr.log):
  - `reload mechanics: ...` lines, at most 400: detection, grabs, racks, the bolt catch, the cover, the belt, the trigger
    held / released, seats with their speed.
  - Every 10 s while a part is moved: `our bone write held to the frame callback in N of M frames`.
  - `mech bone watch: ...`, at most 150 lines: which mechanism bones the game's own animations move (fire, reload) and by how
    much.
  - `mechanism sounds: ...`: the files found and each sound played.
- **Test (one session):**
  1. Take an M4. Look for the `reload mechanics: weapon ... AR-15 (auto)` line.
  2. Fire it dry. The bolt should show locked back (`the bolt locks back (the last round fired)`).
  3. Pull the magazine and seat a new one. The trigger stays held (`the trigger is held back`).
  4. Pull the charging handle back fully and let go: `racked ... a round chambered`, and the gun fires. Repeat with the bolt
     catch box instead.
  5. While pulling the handle, move your hand sideways: the gun should turn toward it a little.
  6. Slam a magazine in hard: the gun kicks up (`into the magwell at X m/s: a slam`).
  7. Take an AK: rock a magazine in from tilted forward. Empty reload, then rack.
  8. Take an LMG:
     - Open the cover, check that the optic rides it, and check which way it opens. If it opens downward, say so: the sign
       is a guess.
     - Do an empty box reload, place the hanging belt in the tray, close the cover, rack.
  9. Take a pistol: fire it dry (the slide locks back), reload, rack the slide.
  10. Optional: turn "No game reload animation" off and press X once on a rifle and once on the LMG. The `mech bone watch`
      lines then say which parts the game's own clip moves.
  11. Send bpvr.log. If a part doesn't move, the survival line says whether the game overwrote it. If a part moves the wrong
      way or a box is in the wrong place, give the weapon key and what you saw.
### Pistol aim ignores the second hand (2026-12-24, untested)
User: "Also pistol aim shouldn't be affected by a second hand grip". Built clean; the DLL sits beside the game as
dxgi.dll.feature-pistol-grip (rename it to dxgi.dll to try it; the game's dxgi.dll was not replaced); not tested.
- **What changed:** with a pistol in the hands, gripping it with the off hand no longer changes where it points. The off
  hand still takes the two-handed grip and its arm still goes onto the pistol's support point (wb-HandLeft: the hand cups
  the grip), but the pistol's pose comes from the weapon hand alone -- exactly as one-handed. This was always the intent
  (MOHW's pistol rule), but the old test only spared guns whose support point is under 12 cm from the grip, and the
  game's pistols measure 12.9-14.2 cm, so the off hand turned pistols like rifles.
- **Pistol detection:** the gun's own skeleton -- its support point (wb-HandLeft) under 10 cm ahead of its grip
  (wb-HandRight) along the barrel, or under 12 cm from it. The same "ahead" test "Gunstock calibration on every gun"
  already used to skip pistols. Decided again for every new gun (no flicker: it stays a pistol until 12 cm ahead / 14 cm).
  The weapon slot (Primary / Sidearm / Secondary, a likely but unverified map) is logged beside it as a check only.
- **Gunstock Calibration and pistols:** with "Gunstock calibration (this gun)" on for a pistol, the off hand no longer
  switches it to the two-handed line or the weapon-hand-only mode; the pistol keeps its one-handed answer ("Calibrated
  aim one-handed too", or the weapon profile's hold). Its grip box stays on the pistol (not moved out to the calibrated
  handguard point). The calibration button refuses a pistol ("a pistol can't calibrate -- draw a long gun").
- **Hand switch only when the gun hand lets go** (user: "only allow a primary grip to switch if the current primary grip
  is not held, otherwise for pistols we secondary grip without changing the aim"): "Grab the pistol grip to switch hands"
  now takes the gun only while the weapon hand's own grip button is released. With the weapon hand still holding its grip,
  the off hand's grab on a pistol's grip cups it (the two-handed grip, aim unchanged), and on a long gun's pistol grip it
  does nothing (logged: `hand switch: not taken -- the gun hand is holding its grip`). On a pistol the two boxes (support
  point and pistol grip) can overlap: inside both, with the gun hand let go, the nearer centre decides switch or cup.
- **Not changed:** long guns (two-handed turn, Gunstock Calibration), magazines, attachments. Third Person and the drone never ran the
  two-handed grip. Shots, the aim ray and the optics follow the gun, so they follow this too.
- **Settings:** none added. "Two-handed grip (off-hand grip)"'s note now reads "wb-HandLeft; pistols: aim kept".
- **Log lines (bpvr.log):**
  - `pistol grip: weapon XXXXXXXX is a PISTOL ... / a long gun ... -- wb-HandLeft A cm ahead of wb-HandRight, S cm from it
    ...; weapon slot N (Sidearm ...)`: once per weapon, 0.5 s after it is drawn (again only if its class flips; 60 lines).
    `the SLOT DISAGREES with the bones` means the slot map or the thresholds need a look.
  - `two-handed grip: ON (... ) -- a PISTOL: the off hand only cups it, the aim stays the weapon hand's (PISTOL GRIP)`.
  - On letting go of a pistol: `pistol grip: weapon X held two-handed T s, N frames posed by the weapon hand alone ...; the
    old two-handed turn would have turned it avg a / max b deg; Gunstock Calibration on in K of them` (100 lines).
- **Test:**
  1. Draw the pistol. Check the log's `pistol grip: weapon ... is a PISTOL` line (and that your rifle's says "a long gun").
  2. Aim the pistol at a fixed point (a laser or the reticle helps), then grip it with the off hand and move the off hand
     around (forward, down, sideways): the pistol must not move or turn at all; the off hand should sit on the pistol.
  3. Release: the `held two-handed` line should show a non-zero "would have turned it" (that is the turn you no longer get).
  4. Do the same with a rifle: it should still turn toward the off hand as before.
  5. With Gunstock Calibration on for the pistol (optional): the same as 2; pressing "Calibrate" with the pistol drawn shows
     "a pistol can't calibrate".
### Armaros drone aim (2026-12-24; the Armaros tested working by the user)
User: "Fix the Armaros drone aim issue. Part of the issue if not the entire issue is that head look moves view and ui in the drone
view, but not the aim. The aim was follow the right stick input but because I couldn't see where the reticle was actually resting
I couldn't test for drift". Not built by this step, not deployed, not tested. No game code, no new game calls, no image writes:
memory reads and the existing virtual right stick only.
- **Why:** in a drone (the Pathfinder Armaros, LB+RB, and the d-pad drone) the game aims along its own drone camera's forward, and
  the right stick turns that camera. The eyes were that camera with your headset's look on top, so turning your head moved the view,
  the HUD and the centre dot, but never the aim.
- **New row "Drone: head look"** (Game effects, next to "Drone / remote camera"; one value for every profile):
  - **Off: view = drone camera.** No head look in the drone; the aim is always the middle of the view.
  - **Head look steers the drone (default).** Where you look, the drone camera turns to (the virtual right stick, like the on-foot
    camera follow). Your own right stick (and the d-pad drone's flight-stick twist) still turns the view, so the aim follows both.
    If the drone camera won't turn on an axis (a pitch limit, or the game holding it), that axis goes free-look for 3 s and your
    own stick drives it, then steering is tried again. For the first 1.5 s of a drone the view simply follows the camera while the
    game blends it in.
  - **Free look + true-aim marker.** The old behaviour (your look on top of the drone camera), with the markers below.
  - Cutscenes and conversations still use "Scenes: headset look on top"; this row only decides the drone / remote camera.
- **The centre dot is now the TRUE aim in a drone:** it sits on the drone camera's forward (placed in the room, 10 m out), not on the
  middle of your view. In "Off" it is head-locked as before (there the two are the same). Needs "Centre dot" and VR HUD on.
- **The game HUD follows the aim in a drone** (with "HUD placed per eye", AER): the HUD's centre (and the game's drone reticle, if it
  is a HUD element) is moved onto the drone camera's forward; world markers are corrected back onto their targets. More than ~75 deg
  away (behind you) the HUD is moved out of view. Roll is not corrected. Only in AER ("Stereo" two views keeps the HUD on the view:
  its world markers couldn't be corrected there; use the centre dot). The HUD placed at each frame's display is drawn in the NEXT
  frame, so the shift uses that next frame's own aim in the head pose it renders with (for the right eye in AER, the pair's held
  pose) -- not the frame being shown, which would put the HUD one frame and one head sample behind while you turn your head.
- After the drone ends, the steer stops at once (it no longer drives your own camera during the half second the scene view is held),
  and the steer's learnt axis directions are kept for the session, so each new drone doesn't re-learn an inverted axis.
- **Your gun's shots are never turned to the view centre in a drone** (Third Person's "shots through the view centre" is skipped
  while the drone / remote camera is on); any that pass are counted in the log.
- The eyes are never put on your own head in a drone ("Scenes: First Person View" could do that when the drone was within its
  distance).
- **Log:** `drone aim: mode N (...), remote by ...; the drone camera's forward (the game's aim) is X deg from the view centre (+R right,
  +U up of it); camera at ..., heading, pitch, turning Y / P deg/s; your right stick x / y; the aim interface's look ..., the player
  look copy ...; shots through the wrapper in remote views so far N; steer: error, stick out, held, directions, holds, flips` every
  3 s in a drone (600 a session). `drone steer: ON / off / the drone camera didn't move with the ... stick ... / turned the wrong way
  ... flipped / jumped ...` (300). `hud per eye: the drone / remote camera -- the HUD's centre follows the drone camera's forward` on
  changes. The 5 s `scene view:` line says the drone mode.

Test (both the Armaros, LB+RB as Pathfinder, and the d-pad drone; default settings):
1. Launch the drone. Expect `remote camera: ENTER -- by ...` (note which, the input set and cm mode), `scene view: ... (drone /
   remote camera)`, `drone steer: ON`. If there is no ENTER the drone isn't detected at all: say so and send the `camera owner
   watch` lines.
2. "Head look steers the drone": look around with the right stick still. The drone camera should turn after your head within a
   moment, and the dot (and the game's reticle) should stay near the middle of your view. Fire / mark: it should land on the dot.
   Turn with the right stick: the view and the aim turn together. Look for `drone steer: ... didn't move` / `flipped` lines, and the
   `drone aim:` angle staying small (a few degrees) once you hold still. Look far up / down: a pitch limit shows as "didn't move with
   the vertical stick" -- the view then goes free-look on that axis and the dot leaves the centre.
3. "Free look + true-aim marker": hold the stick still and turn your head. The dot should stay fixed on one spot in the world (the
   drone's aim) while the `drone aim:` angle grows; shots / marks should land on the dot, not the middle of the view. Turn with the
   stick: the dot moves with the world. If shots land on the view centre instead, or the dot doesn't move with the stick, report it
   (the game would then aim by something other than its camera).
4. "Off": the view is locked to the drone camera; the dot is in the middle.
5. In each, check that the game's own drone reticle sits on the dot. If the reticle stays in the middle of the view in "Free look"
   it is drawn in the scene, not the HUD (it can't be moved; the dot is the truth then).
6. D-pad drone: also try the flight stick's twist (it should turn the view, not fight the steer). Its zoom (D-pad left) does nothing
   visible in VR (the eyes keep the headset's field of view) -- please confirm.
7. Send the `drone aim:`, `drone steer:`, `remote camera:`, `scene view:` and `hud per eye:` lines.
### Binoculars: the whole view magnified (2026-12-24)
User: "Did you see any sort of binocular type item?" ... "Look into it" ... "Build it now" ... "leave the binoculars in the useable
item branch". The game's binoculars (d-pad down) switch it to its "Binoculars" controls and narrow its camera's field (40 deg against
50 on foot; its zoom steps narrow it more). Its camera already follows your head there, so marking targets works, but the headset
kept its normal view, so nothing looked zoomed.
- **New group "Binoculars"** (Weapons column, above Optic profile; first person):
  - "Binocular view (d-pad down)" (on): while the game's binoculars are up, each eye's whole picture is magnified about where it
    looks straight ahead. Its note says the magnification and the game's field. (A first version drew round eyepieces with a dark
    surround; removed on request.)
  - "Magnification" (4x): at the zoom the binoculars open with; the game's own zoom in / out steps multiply it from there (live: the
    game's field went from 40 down to about 19 deg, about 2x more).
  - "Raise both hands to the eyes" (off): both controllers held up at your face for a quarter second opens the binoculars (the game's
    own binoculars action, as the d-pad sends); lowering a hand closes binoculars opened this way. D-pad-opened ones are left alone.
- The picture is your eyes' own pixels magnified (the magnified optic's way, no second render), so it softens at high zoom; the HUD
  is magnified with it.
- **(2026-12-25) "Zoom method"**, user: "The hud of the binoculars is cut off on the sides" -> "try keeping the hud unzoomed first":
  - "In the render (HUD stays whole)" (the default): the game renders the narrower field itself, so the zoom is sharp, the markers
    sit on their targets, and the HUD is drawn afterwards at its normal size. No extra cost.
  - "Magnify the picture": the first version above.
  - Test: binoculars up on the default. The HUD should be whole and normal-sized while the scene zooms; the game's zoom steps still
    work. If anything shifts (the HUD's per-eye placement, VRS, shadows at the edges), switch to "Magnify the picture" and compare.
- Test: press d-pad down. Expect `binoculars: UP` and `binoculars: first draw`; the view zooms to the Magnification row's value.
  Look around and mark a target; use the game's zoom steps (`binoculars: zoom -> ...`); turn on the gesture and raise both
  controllers to your eyes (`binoculars: gesture -- ...`), then lower one.
### Usable items: held in the hand with an offset (2026-12-24, untested)
User: "Useable items attach themselves to the end of our wrist without an offset ... the rocket launcher will play it's animation,
I think the camera moves or something because I can't actually see the launcher nor move it, then after some period of time it
attaches to my wrist and my skeleton is back to normal ... I would like to have it attach to my hand after it's pulled out and be
able to offset it so it is easier to aim ... Anything not requiring a secondary press should work by just playing out the animation
and then returning to normal on end." Branch feature/usable-items; syntax-checked only (`cl /Zs`), not built with build.ps1, not
deployed, not tested.

Why it happened: the launcher's use waits for your trigger, so it ran longer than the 20 s limit after which an item use stops
counting -- that is when your arms came back to the controllers, with the launcher on the wrist as the animation holds it. Until
then the arms were the game's ("Using items: arms to the game"), so you couldn't move it.

What changed:
- **Press-to-use items go into your hand.** The draw animation still plays with the game's arms. Once the item is out and waiting
  for the trigger (the game's own "item aim" flag is set and the item has sat in its "in the hand" state for the ready time),
  your arms come back to the controllers and the item rides your weapon hand, with its own offset. Firing (RT) is unchanged: the
  shot still follows the tube. Putting it away (LB again, or after firing) hands the arms back to the game for the put-away
  animation, then everything is back to normal.
- **One-shot items** (bandages, syringes) and throwables are unchanged: full animation, then back to normal. Their 20 s limit now
  counts only the time an item is not in your hand.
- **The item aim camera is cancelled** while an item aims (the game's camera keeps the behavior it had when the item started), like
  "Cancel ADS camera" for guns.
- **RT is never held back by "Block automatic reload on empty"** while an item aims or is in your hand.
- **Item profiles**, per item (like the optic profiles): the item is known by its model (mesh id; else by its action class). The
  last item used stays selected on the dashboard after its use, so you can edit its rows between uses.
- Everything is first person only, and on foot.

Settings (Weapons column, new, all saved; defaults in default_settings.h):
| Group | Row | Default | What |
|---|---|---|---|
| Usable items | Press-to-use items (launcher) in your hand (`ItemInHand`) | on | the feature; its note says what is in your hand now |
| Usable items | In the hand after it is drawn for (`ItemReadySeconds`) | 0.4 s | the wait in the "in the hand" state before it is yours |
| Usable items | Cancel item aim camera (`CancelItemCamera`) | on | the hip camera kept while an item aims |
| Item profile | Reset this item to the default (`ItemReset`) | button | note: the item's key and whether it has its own profile |
| Item profile | This item (`ItemKind`) | Auto (item-aim flag) | Auto / In the hand (press to use) / Full animation (one-shot) |
| Item profile | Item offset right / forward / up (`ItemOffsetX/Y/Z`) | 0 cm | moves it in its own axes, from where the game's animation holds it |
| Item profile | Item pitch / roll / yaw (`ItemRotX/Y/Z`) | 0 deg | turns it about its own axes |

In the ini, an item's own values are `I<item key>.<key>=...` lines (as `O<optic>.` for optics).

Test (one session, First Person Head Bone, on foot):
1. Equip the launcher from the item wheel and press LB. The draw animation should play with the game's arms; about 0.4 s after it
   is out the arms come back to your controllers and the launcher is in your weapon hand. Move it around; fire with RT. Report the
   `item watch:` lines (the state sequence, +0x3F9, the prop bone), `item drive: ON ...` and any `item aim camera:` lines, and
   whether the view jumped when you drew it.
2. Hold it over 20 s: it must stay in your hand (before, the arms came back at 20 s).
3. Cancel it with LB: the put-away animation plays with the game's arms, then normal.
4. Open the dashboard while it is selected (after a use) and try "Item offset forward" / "Item pitch" until it sits well on your
   shoulder line; use it again to check. If the launcher is NOT taken into the hand, set "This item" to "In the hand (press to
   use)" and report the `not taken into the hand: ...` line.
5. Bandage, syringe, a grenade: each should play its full animation and end normally, with a `CLASSIFIED ... ONE-SHOT` /
   `THROWABLE` line. If a bandage goes into your hand by mistake, set its "This item" to "Full animation (one-shot)" (it is
   remembered per item) and report its `item watch:` lines.
6. With an empty primary, fire the launcher: RT must work.
7. If the view still jumps while drawing, turn "Cancel item aim camera" off and compare; report the `aim behavior:` /
   `item aim camera:` lines.

Log lines (bpvr.log): `item watch: GRB.exe+X (action p) state a -> b ...` (every state change, with the prop, its bone, its mesh id
and the weapon component's +0x3C0 / +0x3C4 / +0x3F9), `item watch: IN THE HAND -- ...`, `item watch: back to the game -- <reason>`,
`item watch: ... not taken into the hand: <reason>`, `item watch: CLASSIFIED ... -> PRESS-TO-USE | ONE-SHOT | THROWABLE` (one per
use), `item profile: item K (...)`, `item drive: ON | off | not driven -- <reason>`, `item aim camera: the game picks ... -> HELD |
passed on`, `using items: arms back to the controllers (the item is in the hand (USABLE ITEMS); ...)`. All capped (800 item watch
lines, 200 item drive lines, 60 item camera lines a session).

### One analog trigger, everywhere (2026-12-24, untested)
User (after analog throttle worked in vehicles): "do we really need to have 2 separate trigger controls? The game should just be
expecting a regular analog trigger so shooting and driving should be accounted for it, the only thing we need to do is swap which
does what on primary grip".
- RT / LT are now each trigger's real pull everywhere, like a gamepad's: the game decides how far a pull fires or aims. RT is still
  the gun hand's trigger and LT the other's (with the gun in the left hand they swap, as before).
- The mod's own trigger checks (ADS, firing watches, the reload) count a trigger as pulled past 30 of 255 (12%), the same
  threshold a gamepad uses -- before, they needed 100 (39%).
- In vehicles the profile's shaping (dead zone, curve, caps, pulse) still applies; its row is now "Triggers: shape for this
  vehicle" (off = the raw pull).
- **One SteamVR action per trigger** (user: "I still had two separate controls on the trigger, a click and an analog"): the click
  actions ("Trigger - right / left hand", boolean) are removed; each trigger is bound once, to its pull: "Trigger - right / left hand
  (analog)". A custom SteamVR binding saved before this keeps the old actions and has no trigger: reset it to the Breakpoint VR
  default (the log and the vehicle profile's trigger row say "NOT bound").
- Test: on foot, a light trigger pull should now fire (as a gamepad's would) and a light LT pull aim. Driving is unchanged. In
  SteamVR's binding screen each trigger shows one entry.

### Analog vehicle throttle (2026-12-24; live: works)
User: "are our triggers being utilized as a variable input when driving, or is it 0 or 100 input? If it's just being used as a
button press please fix that, but if the game ignores the variable amount I'd like you to trace into the vehicle driving system
and find a way for us to customize how much throttle a trigger press gives". Built (build.ps1, 0 warnings) on branch
feature/vehicle-throttle, copied beside the game as `dxgi.dll.feature-vehicle-throttle` (not deployed as dxgi.dll), not tested.
- **The answer: they were on / off.** The mod sent each trigger's click as 0 or 255, in vehicles too. Now, in a vehicle you
  drive (car, bike, boat, helicopter, plane, the d-pad drone; not a passenger seat), RT / LT carry the trigger's real pull. On
  foot nothing changes: the triggers stay on / off there (fire, aim, the reload all test them that way).
- **The game's side** (static trace, FUNCTION_MAP "Analog vehicle throttle"): throttle (RT) and brake / reverse (LT) are read as
  analog values and passed unthresholded into the vehicle's input module, and the physics' pedals (Havok's analog driver input)
  take the position as it is. So a half pull should be half throttle. Whether the game's own trigger binding keeps it analog is
  the one link only a live drive can show: the **throttle probe** logs it (below).
- **New SteamVR actions:** "Trigger pull - right / left hand" (analog), bound by default to the same trigger as the click. **If
  you saved your own SteamVR binding for Breakpoint VR, they are not in it**: the vehicle's trigger then stays on / off and the
  "Triggers: analog" row's note says "pull NOT bound". Fix: SteamVR binding UI, pick the Breakpoint VR default again (or bind
  "Trigger pull" to the trigger's pull yourself).
- **Vehicle profile rows** (per vehicle; the drone has its own):
  - "Triggers: analog throttle / brake" (on). Off = the old on / off triggers.
  - "Triggers: dead zone" (0.05): pulls below this give nothing. A pull of 0.97 or more counts as full (some controllers never
    report 1.0), so a full pull always reaches the cap (and the pulse's solid on).
  - "Triggers: response curve" (1.0): 1 = linear; above 1 gives finer light throttle (2 = a half pull gives a quarter);
    below 1 comes in quicker.
  - "Triggers: start at" (0): past the dead zone the output starts here, if the game ignores small values (like the move stick's
    "skip the game's dead zone").
  - "Throttle (RT) at a full pull" (1.0) and "Brake / reverse (LT) at a full pull" (1.0): caps; 0.6 = a full pull gives 60%.
  - "Triggers: pulse (game reads on / off)" (off) and "Triggers: pulse period" (100 ms): the fallback if a half pull drives like
    a full one. The trigger is switched fully on and off, on for the shaped value's share of each period (a half pull = on half
    the time). Each on / off lasts at least 35 ms so the game sees it; full pull = solidly on.
  - The flight stick's collective (left hand up / down) is unchanged, but the pulse applies to it too.
- Only the virtual pad changes: no game code called, nothing written in the game.

Tests:
1. Start the game. Expect `trigger pull (left hand): analog (the TriggerPull action is bound)` and the same for the right hand,
   and the "Triggers: analog throttle / brake" row's note "trigger pull: analog, both hands". "NOT bound" = see the binding fix
   above.
2. Drive a car. Pull RT slowly from nothing to full and back, then LT. Expect `vehicle triggers: analog (car) -- dead zone ...`
   once, then `vehicle triggers: pull LT 0.00 RT 0.50 -> pad LT 0 RT 125 ...` lines as the pull moves (0.50 past the 0.05 dead
   zone, over 0.05..0.97 = 49% = 125 / 255), and **throttle probe** lines: `throttle probe (car, set 5): sent RT 125 LT 0 (pull
   0.50 / 0.00) | 0x26 RT ctx 0x4 ... value 0.490 children [...] | 0x25 LT ... | module ... +0xE4 throttle 0.490 +0xE8 brake
   0.000 ...`
   (the game may take its own dead zone off, so near, not equal). Send the log: what matters is whether "value" and "+0xE4
   throttle" follow the pull (analog) or jump between 0 and 1 (on / off).
3. Feel: hold RT at about half on a straight road. The car should accelerate more gently and settle at a lower top speed than at
   a full pull. Do the same on a bike, a boat, a helicopter (RT / LT = collective) and a plane, and tell me which ones ignore it.
4. Tune one vehicle: "Throttle (RT) at a full pull" 0.6 -- a full pull should give about 60% throttle; "Triggers: response curve"
   2.0 -- the first half of the pull should creep. Another vehicle keeps its own values.
5. Only if test 2 or 3 shows on / off: turn on "Triggers: pulse", hold RT at half: the throttle should feel like about half (the
   log's lines then say `(pulse duty 0% / 49%)`, LT / RT). Try 60-150 ms for the period.
6. On foot nothing should change: fire, aim (LT), the manual reload, the auto-reload block. A passenger seat's triggers are on /
   off as before (shooting from the seat).

### Phone rides the forearm, twist only (2026-12-23, untested)
User: "have it ignore one of the axis ... The only axis it should follow is what I would guess is the roll, so raising or lowering
my hand so the palm faces towards or away as well as cranking my wrist up or down doesn't make the mesh move away from my forearm".
Built (build.ps1: 0 warnings), not deployed, not tested.
- **New toggle "Phone follows the forearm (twist only)"** (InGame Hud Screens, next to the Phone rows; on by default). The phone
  AND the screen it holds (the wrist / game HUD screen, and its page-swap grab box) now sit on your off arm's forearm, at the
  wrist, instead of on the controller. They turn only when you roll your forearm (palm up / palm down); bending the wrist up /
  down or side to side no longer moves or tilts them. The row's note says what holds them right now.
- When the mod has no forearm of its own to use (Third Person, arm IK off, the off controller untracked, the game's own arms during
  an item use), they fall back to the controller's full pose, exactly as before. Turn the toggle off to compare with the old
  behaviour.
- **Recalibrate once** with it on: the screen's offset (the wrist screen position / turn / tilt / roll) and the phone's rows
  (Phone right / behind / up / turn / tilt / roll) now apply to the forearm frame. That frame equals the controller when your wrist
  is straight relative to the in-game forearm, so if your natural grip has the wrist bent, the screen sits a little differently.
- The compass watch is unchanged (still on the controller).
### Phone shown by the game's own call, phone + screen always on (2026-12-23, untested)
User: "allow the call" (the mod may call the game's own "set hidden" to show the intel phone) and "Leave the phone visible, and
the screen, after we verify the phone is showing". Not built with build.ps1 in this step, not deployed, not tested.
- **New "Phone: show method" = "Game's own show (SetHidden)"** (InGame Hud Screens), the default for new installs. The mod now
  shows the phone exactly as the game's investigate does: the game's own SetHidden(phone, shown) -- and, when the phone is also
  hidden through its parent, the game's matching "parent hidden" setter first. Called only on the game thread, only when the
  phone's state changes, and only after checking it is still the same phone; on a different game build the two functions don't
  match the analysed bytes and are never called (also added to the build check). Every call is logged.
- **New toggle "Phone + screen always on"** (on): the phone is shown whenever you are in game, in first person and on foot --
  not only while you look at the wrist screen -- and it stays shown. The wrist screen is meant to stay up with it (see below).
  Off: the old rule (the phone with the screen).
- **The game keeps priority:** when the game takes the phone itself (the investigate: it moves the phone to another hand, or
  shows it during an action), the mod stops moving it and does NOT hide it -- the game shows and hides it itself. When the game
  is done (1.5 s with no sign of it), the mod decides again: shown again by its call, or hidden by it. On a level change or a new
  player it is forgotten without any call.
- **(2026-12-23, review fixes)** Any other action -- doors, looting, healing, takedowns, ladders, vehicles -- now simply hides
  the mod's phone with its own call (before, it was left visible in the animated hand for the whole action). Menus, third
  person, vehicles, scenes and conversations always hide it, even while the game uses the phone. Switching "Phone: show method"
  away from "Game's own show" or turning the phone screen off while the game holds the phone still hides it once the game is
  done. The game calls are now made from the game's frame callback after the mod's frame work, outside all of the mod's locks,
  and a call that has to wait is retried at the next frame. If the game hides the phone by itself, the mod shows it again only
  when no action ran in the last 1.5 s, on foot and with no drone camera, at most every 2 s and 8 times per phone.
- **Your existing settings file keeps your old method.** To use the new one set **"Phone: show method"** to "Game's own show
  (SetHidden)" on the dashboard -- in bpvr_settings.ini that is `PhoneScreenShowMethod=5`. "Phone + screen always on" is a new
  key (`PhoneScreenAlwaysOn=1`), so it is on for you already.
- **Wrist screen staying up:** the mod sets a flag while it shows the phone with "always on"; the wrist screen's "look to show"
  rule follows that flag once the VR HUD side reads it (a separate change).

What to look for in bpvr.log (lines start `phone screen:`):
- `the game's SetHidden GRB.exe+11BB510 / 11BB590 match the analysed build: calls allowed` (once).
- `SetHidden(phone <p>, 0) -- game's own show (the phone shown); entity +0xB0 ... -> ... (bit 7 hidden clear, ...)` -- the show.
- `the game took the phone (its link moved ...)`, then `the game gave the phone back -- its link on ... : shown again or hidden by
  our call as the step decides` around an investigate.
- `SetHidden(phone <p>, 1) -- game's own hide (...)` in menus / third person / vehicles and at the start of other actions
  (`action GRB.exe+... running -- our show withdrawn`).
- `the game hid the phone by itself (...) -- shown again` / `-- NOT shown again: ...` (each cause once).

Your steps:
1. Set "Phone: show method" = "Game's own show (SetHidden)" and keep "Phone holds the screen" + "Phone + screen always on" on.
2. In game, on foot, first person: does the phone appear in the off hand where the wrist screen is? (Calibrate with the "Phone
   right / behind / up / turn / tilt / roll" rows if it is off.)
3. Do an intel **investigate**: the game should play its own phone animation; after it, the phone should come back to the wrist.
4. Open a menu, switch to third person, get in a vehicle: the phone should hide each time and come back after.
5. Open a door, loot a body, heal: the phone should hide during the action (not stay in the animated hand) and come back
   about 1.5 s after.
6. Send bpvr.log.
### Investigate phone trace, RB wheel detection (2026-12-23, untested)
User: "RB Menu is still not appearing on the wrist screen and the phone is not appearing either, try tracing the code for
investigate to find the animation and mesh being made visible". Not built with build.ps1 yet (a syntax-only compile of the
changed files is clean), not deployed, not tested. No new setting.
- **The RB wheel is now read from the game itself.** The wheel is one game state that turns on its own controls (the game's
  input contexts 0x32 for the item wheel, 0x33 / 0x34 for team orders) while it is open, and nothing else uses them. The mod
  reads that every frame (reads only), so:
  - **the right stick goes whole to the game exactly while the wheel is open** -- in first or third person, with or without the
    game HUD screen -- and the head-look steer is back the moment it closes;
  - the **"RB menu pops up on the screen"** pop-up and the **RB menu page** follow the wheel opening and closing.
- **Why it never showed:** the wheel's picture isn't one of the game's HUD elements -- it is a menu movie in the game's other UI
  list, which the wrist screen never looked at, so nothing could learn it (and the RB-press timing was too tight: the wheel opens
  ~0.35 s into the hold). The wrist screen now also watches that list: the movie that starts playing as the wheel opens is learnt
  as its picture (once per wheel per session -- items and team orders separately), then drawn on the screen like the HUD
  elements. The RB menu page shows "Picture: items #P/.., orders ?" ("?" = not opened yet).
- **The phone: what the game does.** The code was traced: during "investigate" the phone is shown by an **animation event**
  inside a small "hold prop" part of the action -- the event's handler moves the phone to the right hand and calls the game's own
  "set hidden = no" directly, and the end of the animation calls "set hidden = yes". The game never checks a value the mod could
  write, so **no new "Phone: show method" was possible** under the mod's rules (no new calls into game code). What would work:
  the mod calling that same "set hidden" function itself (a new game call -- **your OK needed** before it is built), or a
  render-side field still to be found.
- **Phone watch (log)** now proves it live: during an investigate it logs every hide / show call on the phone with where in the
  game it came from, and marks the ones made by that animation event.

In bpvr.log:
- `game hud: RB wheel OPEN -- item wheel (game input context 0x32 pushed; RB held 0.3x s; game HUD captured)`, `... CLOSED
  (... open x.xx s)`, `... team orders (... 0x33 pushed, swapped ...)`.
- `game hud: learnt the RB wheel (item wheel) = #P/<i> (<n> candidate(s), first taken: ...)`, then `game hud: draw run (vertex
  buffer ..., <n> draws) = HUD element #P/<i> (RB menu)`; at later opens `game hud: RB wheel (item wheel): its element #P/<i> is
  live ...`.
- `phone watch: +<ms> slot call #<prop> ... vt+0x210 arg 1 ... stack GRB.exe+... -- FROM THE HOLD-PROP EVENT CALLBACK
  GRB.exe+22E48E0: the event callback ran (bit-16 publish ...)`, then on the same prop `... vt+0x210 arg 0 ... -- THE REAL SHOW:
  SetHidden(e, 0) ...` (and `THE REAL HIDE` at the end). With no tagged line: `-- LIKELY THE SHOW ...` (its link moved).

Your steps:
1. **Item wheel:** with the wrist screen on the game's own HUD ("Screens: the game's own HUD"), hold RB until the wheel opens and
   keep it open ~2 s, then let go. Do it twice. Expect `RB wheel OPEN -- item wheel` and, the first time, `learnt the RB wheel`.
   The second time the wheel should pop up on the wrist screen; while it is open the right stick should move the wheel's
   selection (not turn the camera or pitch), and the camera follow your head again as soon as it closes.
2. **Team orders:** hold RB, press Y to switch to team orders, keep it ~2 s. Twice. Same checks (`team orders`).
3. **Without the capture:** switch to Third Person (or turn the game HUD screen off) and open the wheel: the right stick should
   still drive the wheel while it is open.
4. **Phone:** turn on **"Phone watch (log)"** (Diagnostics), go to an intel item and **investigate** (the watch arms on the
   prompt), wait until the phone is put away. Send bpvr.log -- the `FROM THE HOLD-PROP EVENT CALLBACK` lines settle how the game
   shows the phone. Then tell me whether the mod may call the game's own "set hidden" for the phone screen.
5. Send bpvr.log (and say if the wheel's picture looked wrong or showed a dark full-screen box).
### Automatic motorcycle / boat detection (2026-12-23, untested)
User: "we also need to find a way to automatically identify motorcycles still". Not built with build.ps1 yet (a syntax-only
compile of the changed files is clean), not deployed, not tested. No new setting.
- **Type = Auto now tells bikes and boats from cars.** The game gives cars, bikes and boats the same input set, so Auto called
  them all "car" (steering wheel) -- your motorcycle 1AAEB7D0579 showed car until you switched it. Now, when you get on, the
  mod reads what the game itself says the vehicle is (reads only: no game calls, nothing written):
  - its **vehicle class**: the game has one class only for motorbikes (the only one with the "wobbly ride" ejection part), one
    for cars and trucks, and one for vehicles that aren't on land;
  - its **vehicle type** number: 2 motorbike, 3 helicopter, 4 boat, 8 airplane, the others car-type;
  - the **driving controls** the game turns on: its own set for cars, one for motorbikes and one for boats (Steam Input shows
    "Vehicle" for all three).
- The rules: the motorbike class = bike (with no class found: type 2 or the motorbike controls); type 4 or the boat controls =
  boat; anything else read = car. The class is read the moment you get on, so the handlebars are ready from the first frame of
  the boarding.
- If nothing can be read: the same vehicle's result from an earlier boarding this session, then the **boarding time** (the game
  switches to the vehicle input set ~0.8 s after you're attached on a bike, ~1.85 s in a car: 0.3 to 1.3 s = bike), then car as
  before.
- **Your Type always wins.** Leave it on Auto, and set it only for a vehicle Auto gets wrong (and send the log).
- The Type row's note says where Auto got it: "bike (auto: game), seated", "(auto: boarding time)", "(auto: remembered)".
- **`bpvr_vehicles.txt`** (diagnostic, game folder, appended): once per new vehicle (12 a session) its components, the class's
  and the vehicle data's fields, and the game's input contexts when you get on, when the vehicle input set comes and 2 s later.

In bpvr.log:
- When you get on: `vehicle class: <key> seat <p>: agent GRB.exe+<vt> (motorbike / car-type / non-land class) [component i of
  n, depth d], vehicle data <D> (GRB.exe+<vt>) type <t> (<name>)`, or `... no vehicle agent among <n> components -- auto type
  falls back to the boarding time`.
- When the vehicle input set comes: `vehicle: input set <s> <x.xx> s after the attach (boarding-time rule: bike / car); game
  input contexts {..} (driver context <c>); auto type <t> (from game class / game type / game context / boarding time / ...);
  the profile's Type Auto | Bike (manual) -- agrees | DISAGREES`. "the game's signals DISAGREE" is added if the class, the type
  and the controls don't say the same thing.

Test (one session; board each **twice**, in the driver seat unless said):
1. **Two motorcycles:** the "Trail TX" (3D0293486A) and one other (best 1AAEB7D0579, whose Type is still Auto; or 3F9C5A5888,
   3F9C5A588C, 41C1BBD84D). Expect `agent GRB.exe+49C2D08 (motorbike class)`, `type 2 (motorbike)`, driver context 5, `auto type
   bike (from game class)` and the handlebars from the moment you get on (the note "bike (auto: game)" on Auto). Your bikes set to
   Bike by hand keep it and should log "Bike (manual) -- agrees".
2. **Two cars** (e.g. 167DF62B03F and 197592CC9EF); get into one of them **once from the passenger side**. Expect `agent
   GRB.exe+49C50A0 (car-type class)`, a type of 1, 5, 6 or 7, driver context 4, "car (auto: game)", the steering wheel.
3. **One boat** (the first ever logged). Expect type 4 (boat), driver context 8 (class probably GRB.exe+49C4058), "boat (auto:
   game)".
4. Optional: a helicopter (type 3, context 6), a truck or military vehicle, a quad or buggy, a **bike's passenger seat** (should
   stay "passenger"; the log says what the vehicle itself is), and a bike lying on its side.
5. Send **bpvr.log** and **bpvr_vehicles.txt**. If Auto gets one wrong, set that vehicle's Type by hand as before.

### Drone vehicle profile (2026-12-23, untested)
User: "give it it's own profile" (the flyable d-pad drone). Not deployed, not tested.
- **The drone has its own Vehicle profile.** Only boarding a seat switched the vehicle profile, so the drone flew with
  whichever vehicle's profile was last in force. Now the drone (the game's drone input set, not from a seat) switches to its
  own as it starts. The reset button's note says "drone: the default (Type, Controls Auto)" or "drone: its own profile"; the
  Type row's note "drone (auto), flying".
- A new drone profile has Type and Controls on Auto (drone, flight stick); its other rows follow the default until you change
  one, then it keeps its own values like a vehicle. "Reset this vehicle to the default" puts it back.
- After the drone the profile stays in force until you board a vehicle, which switches as before, so it can still be tuned
  after landing. A vehicle whose key isn't found switches nothing (as before), so it would keep the drone's.
- In `bpvr_settings.ini`: `VFFFF000000000008.<setting>` lines (a key no real vehicle can have) under `; vehicle
  FFFF000000000008 (the drone)`.

Tests:
1. Fly the d-pad drone. Expect `vehicle: the drone's own profile (input set 8, no seat)` and `vehicle profile: the drone, key
   FFFF000000000008 (the default, Type and Controls Auto)`. In the Vehicle profile section the reset note should say "drone:
   ...". The flight stick (right grip) should work as before.
2. Change "Flight stick: full at" while flying or after landing: the note turns "drone: its own profile". Board a vehicle:
   `vehicle profile: vehicle <key> (...)` with its own values. Fly the drone again: your drone value is back.
3. With the drone's profile shown, press "Reset this vehicle to the default": `dashboard: the drone, key FFFF000000000008 back
   to the default profile`, and the note says the default again.

### Loot popup relabelled, delayed census, phone watch v2 writes as it goes (2026-12-23, untested)
User: "Pressed phone watch v2 and then investigated, still no phone showing. Also the rb menu doesn't appear on the page, and right
stick isn't consumed while it's open. But right stick is consumed when an item popup appears on the wrist screen, and stays
consumed until it goes away." Then: "I do like [the loot popup] appearing as the current page until it's done so we should keep
that, and the rb wheel can do the same". Built clean (0 warnings, dxgi.dll 3,620,864 bytes); not deployed, not tested.
- **The "RB menu" element was the loot popup.** The census presses for the RB wheel were made from the SteamVR dashboard, which
  takes the input away from the game -- the wheel had closed before the census looked, and the one new element it saw (#0/5)
  is the **loot / item pickup popup**. It is now called that: it still **pops up over the current page** while the game draws
  it (new toggle **"Loot popup pops up on the screen"**, on; off = it belongs to the Prompts page), it is hidden in the view as
  before, and it **no longer releases the right stick**.
- **The RB menu is learnt from your RB presses** (this session only): an element that starts drawing within 0.3 s of pressing RB
  (RB alone, not LB+RB) and stops within 0.3 s of letting go, twice, is the RB menu -- bpvr.log `game hud: learnt the RB menu =
  #g/e`. From then it pops up on the screen ("RB menu pops up on the screen", the old "RB menu on the screen" row, on) and the
  right stick goes to the game while it is open. Until then the RB menu page says "RB menu: not identified yet". The game HUD
  note shows "RB menu not identified yet" or the learnt element.
- **"Phoenix HUD census in 5 s"** (Diagnostics, new button): the census starts 5 s after the press, so you can close the dashboard
  and hold RB with the wheel open. bpvr.log: `census armed: starts in 5 s`, then the pad state when it starts.
- **Phone watch v2** now writes `bpvr_phone_watch2.txt` as it goes (every change as it happens), and writes its summary + LEARNT
  lines when: you press the button again, the investigate action that was running when the game took the phone has ended
  (+3 s), 20 s after the game took the phone, the phone is back on its resting bone (+3 s), the player / level changes, or the
  game exits.
- **Show method 4 (entity hidden bit):** the game code was read again: the game passes an entity's hidden state to the renderer
  only from inside the call that sets it -- there is no "changed" flag the mod could set for the game to pass it on later. So
  writing the bit alone can't show the phone; the watch v2's learnt fields remain the way.

Your steps:
1. **Census in 5 s:** press "Phoenix HUD census in 5 s", close the dashboard, hold RB with the **item wheel** open until bpvr.log /
   the note says the census is written (a few seconds). Then again with the **teammate orders wheel** open. (Opening the wheel a
   couple of times on its own may also make bpvr.log say `game hud: learnt the RB menu = ...` -- report it if it does, and
   whether the RB menu then shows on the screen and the right stick works in it.)
2. **Phone watch v2:** press the button, do the intel **investigate**, then quit the game or press the button again (it may
   also finish by itself). Send bpvr.log + `bpvr_phone_watch2.txt`.
3. Try **"Phone: show method"** = "Entity hidden bit +0xB0 bit 7 cleared" again (expected: still nothing -- see above), and
   "Learnt from watch v2" once step 2 has learnt fields.
4. Pick up some loot: the popup should show over the current page and the right stick should keep turning you.
### RB menu page, phone visibility watch (2026-12-23, untested)
User: "The selection wheel did not appear as a selectable panel in the settings, but everything else worked perfectly. ...
Compass was always black ... Where are we on finding the phone mesh? I tried walking through every prop but none appeared".
Built clean (0 warnings, dxgi.dll 3,610,624 bytes); not deployed, not tested in the headset.
- **RB menu as a page** (InGame Hud Screens, new toggle **"RB menu"**, on): the RB menu (items / team orders) is now a page of
  the game HUD cycle (the last one, after Markers). On that page the screen shows the RB menu while the game draws it, and a
  small "RB menu closed" note otherwise. "RB menu on the screen" still pops it up on any page while it's open.
- **Empty pages skipped:** a page whose game HUD elements aren't drawn (your Compass: the game draws no compass element) is
  skipped by the page swap and never shown as a black screen -- the next page with something on it shows instead (your chosen
  page is kept and comes back when the game draws it). bpvr.log says once per page which elements feed it (`game hud: page
  "..." is fed by N element(s): #H/11, ...`) and once when a page is skipped.
- **Why the phone never showed (static read of the game code):** every pooled hand prop -- the phone included -- has the
  entity's own **hidden bit** set (entity +0xB0 bit 7); the visible weapons (in your hands, holstered, on your back) have it
  clear. The game shows / hides an entity with one function (SetHidden) that writes that bit **and publishes it to the render
  side**; the earlier "phone watch" saw exactly that call at +1.8 s (shown) and +9.9 s (hidden) of an investigate. The bit the
  first build wrote (the render node's "in range" bit) was already set on the phone, and the mesh's own hide bits were never set,
  so neither did anything. Writing the hidden bit alone may not be enough (the render side only takes it when the game publishes
  the entity again), so the new watch finds what changes on the render side.
- **"Phone: show method"** (InGame Hud Screens, new row, saved): Render node bit (first build) / Mesh flags +0x58 0x02/0x04
  cleared / Both / **Learnt from watch v2** / **Entity hidden bit +0xB0 bit 7 cleared**. All writes are put back when the phone
  hides. The hand item browser's "Hand item: show method" got the same two new methods (5 = entity hidden bit, 6 = learnt v2).
- **Phone watch v2** (Diagnostics button **"Phone watch v2: diff the phone during intel"**): while armed the phone screen leaves
  the phone alone; every frame the phone's entity, link, render proxy, components, render node and what they point to are read,
  every changed whole-number field is logged with its time (positions / matrices counted apart), with the phone's bone, the
  running actions and your X presses on the same clock. It stops by itself 3 s after the phone is back on its resting bone
  (or press the button again; 3 min at most), writes `bpvr_phone_watch2.txt` and logs `phone watch v2: field X a -> b when
  shown (+t s), back at +t s` and the LEARNT fields.

Your steps:
1. RB menu: turn the **"RB menu"** page on, step to it with the quick grip: closed = the "RB menu closed" note; hold RB / open
   team orders = the menu on the screen. Turn "RB menu on the screen" off and check the page still shows it.
2. With the Compass page on: it should be skipped (no black screen). Report the `game hud: page ... is fed by` lines.
3. Phone: first just try **"Phone: show method"** = "Entity hidden bit +0xB0 bit 7 cleared" with "Phone: always shown
   (calibrate)" on -- does the phone appear at the wrist (maybe only after an investigate, or a weapon swap)?
4. **Phone watch v2:** stand next to an intel item, press the button (note: "armed ..."), do the intel **investigate** (the
   phone comes out), let it finish and wait 3 s (note: "done ... N field(s) learnt"). Exit the game or keep going.
5. Set **"Phone: show method"** = "Learnt from watch v2" (and "Phone: always shown" on): does the phone appear at the wrist?
   Then try "Entity hidden bit" again. Report which method shows it, and send bpvr.log + `bpvr_phone_watch2.txt`.
### HUD per eye: clipping masks moved with the HUD (2026-12-23, untested)
User: "Fix it" (the census's finding). Some HUD pieces -- the objective tracker's rows above all -- are clipped by soft masks
the game places in screen pixels. "HUD placed per eye" (and the row / column trim's HUD move, and AER) moves the HUD's draws, but
the masks stayed where the HUD used to be, ~400 / 340 px off in AER, so parts of the tracker could be cut away. Now each moved,
masked HUD draw gets a copy of the game's mask constants moved the same way (the game's own constants put back right after;
nothing else touched). bpvr.log says "hud per eye: N soft-masked draws remapped (10 s)" while it acts. Built clean (0
warnings); not deployed, not tested in the headset. **Test:** AER, "HUD placed per eye" on, an objective tracker with several
rows up: every row, icon and line of text should show whole, nothing clipped or missing at its edges; then the same in
Splitscreen Stereo with row / column trim.
### Crisp HUD panels from the game's own HUD elements (2026-12-23, untested)
User: "The screen shows our hud but because you're ripping it out of the actual hud, it leaves bad aliasing and visible boxes.
We need to find the actual hud object and use those panels to populate our wrist screen, not what we're currently doing." Built
on your Phoenix HUD census. Built clean (0 warnings, dxgi.dll 3,569,152 bytes); not deployed, not tested in the headset. Same
rows as before in **InGame Hud Screens** (wrist screen and "Screens: the game's own HUD" on).
- **What the census showed:** each piece of the game's HUD is its own little Flash-like movie with its own vertex buffer and its
  own run of draws. Found on your screen: the **objective tracker** (top left), the **health bar**, a **vertical gauge**
  (stamina?) and the **stance block** (bottom left), the **weapon / ammo line** and the **d-pad quick items** (bottom right),
  and the **RB menu** (items and team orders: the same element, rows above the d-pad, drawn only while it's open). Damage, the
  pickup prompt and aiming added nothing new. The full table is in FUNCTION_MAP.md ("The census, read").
- **How the screen is made now:** each element of the page you're looking at is drawn a second time, on its own, straight into
  the wrist screen's picture (1024 x 576) -- the game's own shapes, textures and shaders, scaled up so the element fills the
  screen, at the screen's own resolution. No crop of a screen-sized copy any more, so no boxes around things and no blur from
  shrinking. Text stays sharp at any size (its edge softness is rescaled), clipping masks are moved with it, and edges get 4x
  anti-aliasing (**"Game HUD screen: 4x anti-aliasing"**, new row, on). The screen keeps its dark plate; the game blends its
  HUD onto it exactly as onto the scene.
- **Pages** (same toggles, renamed): **Weapon + items** (ammo line, d-pad items), **Status** (health, stamina, stance),
  **Objectives (top left)**, Compass, Top right, Prompts (empty unless the game has such elements), **Whole HUD** (everything
  above together, smaller), and the mod's Markers page. Each element is put on a page by where it sits on the HUD.
- **RB menu on the screen** (renamed from "RB wheel"): shown whenever the game draws its RB menu -- no longer guessed from your
  RB button -- looked at or not.
- **Hide those parts in the view:** the elements of the pages that are on (and the RB menu) are simply not drawn in your eyes
  any more (no copying the scene back, so nothing can freeze or flicker). "Whole HUD" only shows, it never hides.
- **Hide them from their first frame** (on, 2026-12-25): when a hidden part changes (the ammo count, a new status line), the game
  draws it from a fresh buffer; it used to appear in your eyes for a few frames before the mod recognised it. Now each new draw is
  checked against the game's own draw lists as it happens and left out at once. Turn it off to compare; the log's
  `first-draw matching` line counts what it caught.
- The picture goes from the game's graphics card side to the VR HUD's without a CPU read-back (a shared texture), up to every
  frame while the screen shows.

Tests:
1. In game, first person, look at the wrist screen on each page (quick grip on it). Weapon + items: ammo line and the d-pad
   cross, sharp. Status: health bar, gauge, stance. Objectives: the tracker with its rows. Any element missing, cut off at an
   edge, or on the wrong page? Is the text sharp? Any boxes or dark rectangles around things?
2. Report the note of "Screens: the game's own HUD" ("N live elements, K draw runs known; page xS 4x AA; H hidden in the view").
3. Log lines: `game hud: N live HUD elements ...` (the element table: slot, box, page), `game hud: draw run (vertex buffer ...)
   = HUD element #g/i (page)` (each element learnt; any "REMAPPED" / "forgotten" / "matches N HUD elements"), `game hud: the
   Phoenix pixel constants cb6 / cb9`, `game hud: panel 1024x576 made (4 samples ...)`, and the `game hud (10 s)` lines
   (draws replayed, passes, hidden, "constants patched: text, masks, no copy" -- "no copy" should stay near 0).
4. With "Hide those parts in the view" on: the tracker, status and weapon blocks gone from your eyes, the compass / world
   markers / crosshair still there. Turn a page off: its elements come back into the view.
5. Hold RB (items) and the team orders: the RB menu appears on the screen within a frame or two and is gone from your view;
   let go: the screen goes back to its page. Log: an element table line with `-> RB menu`.
6. Toggle "Game HUD screen: 4x anti-aliasing" off and on: compare edges. Try Splitscreen Stereo once (the screen should still
   update; `second-view runs skipped` counts there).
7. Performance: the `game hud (10 s)` replay count is roughly the shown page's draws per frame (objectives ~76); compare frame
   times with the screen shown / hidden.

### Phoenix HUD census (2026-12-23, diagnostic)
User: "We need to find the actual hud object and use those panels to populate our wrist screen". Before the wrist screen gets
crisp per-element HUD panels, this checks what the game's code says about its HUD: each HUD element is its own Phoenix "movie"
with its own list of draw commands, and each command becomes one draw on the graphics card. Logging only: it reads, changes
nothing, and makes no calls into the game. Built clean (0 warnings, dxgi.dll 3,564,544 bytes); not deployed, not tested.
- **Button:** Diagnostics, "Phoenix HUD census" (the note says when the last one was written). One press records three frames.
- **What it writes:**
  - `bpvr_phoenix_draws.txt`: every HUD draw of the three frames (into the UI texture, or with one of the game's `Phoenix_`
    UI shaders), grouped by frame and by the thread that recorded it, with everything bound for it: buffers, the UI shader
    constants (position matrix, soft masks, distance-field values), where its corners land in pixels, its textures, blend /
    stencil / scissor state, and the buffer uploads behind it.
  - `bpvr_phoenix_cores.txt`: every element the game's HUD manager holds: whether it's animating (LIVE), its size and place,
    its top widget, its draw command lists (the first 64 commands each, with where each one lands) and the text it points to.
  - `bpvr.log`: one `phoenix census:` line per element, saying which run of draws its commands match ("N/M commands match").
- **Your steps** (each press appends a numbered census to both files):
  1. In the game's Interface settings, set the HUD elements to **Always** (so each element is drawn every frame).
  2. In game, weapon out: press.
  3. After taking damage: press.
  4. At a pickup prompt: press.
  5. Aiming down sights: press.
  6. With the RB item wheel open: press.
  7. With the teammate orders wheel open: press.
  8. Send `bpvr.log`, `bpvr_phoenix_draws.txt` and `bpvr_phoenix_cores.txt`.
- A press costs a short hitch (the buffer copies and the file writing); the files can be several MB.

### Third-person and drone aim through the view centre (2026-12-23, untested)
User: "The drone aim is offset down and to the right so I can't tell where the aim actually is. It may be the same issue that
third person head aim has. So I guess in that mode and other drone modes we should revert to third person and fix the third
person aim so it fires at center." Built clean (0 warnings, dxgi.dll 3,498,496 bytes); not deployed, not tested in the headset.
- **The cause** (read in the game's code, analysis/aim_unproject.txt): the game aims its screen-centre things by turning the
  screen point (0, 0) back into a world ray through the active render view. In Third Person that is the shot's spread step
  (`GRB.exe+364D380`, used whenever the game's spread isn't 0, which it is again in Third Person since 2026-12-23). That view is
  our eye, and each eye's picture is the headset's own off-centre frustum. On a Quest 3 the middle of the picture is about
  13° below where you look and about 15° outward (left in the left eye, right in the right eye). The game's reticle, though,
  is moved by "HUD placed per eye" onto where you look. So shots (and, it seems, the drone's aim) went down and outward of the
  reticle, to the middle of whichever eye's picture the frame had ("per eye reticles"). Shots with no spread went along the
  game camera's own ray, which in Third Person isn't your view either (your head's look is on top of it, its pitch is the
  stick's).
- **"Shots through the view centre"** (Third person section, on): the aim's ray and target point follow the middle of your view
  (the eyes' centre and their forward). Each shot goes from the muzzle (the game's: cover still blocks) to the point on that ray
  at the distance the game's own target finding gives. The game's spread is kept but centred there: read and zeroed for each
  shot (so the game's spread step doesn't run) and put back as a random offset around the view centre, the same size as before.
  Known limit: one offset per shot, so a shotgun's pellets fly together (as in first person with "No spread").
- **"Drone: game aim at the view centre"** (Game effects, under "Drone / remote camera", on): while the drone / remote camera
  has the stereo view, each eye renders a frustum centred on where it looks (as wide as the widest eye tangent; the part your
  eye can't see is cropped before SteamVR gets it). The game's screen centre is then exactly where you look, whatever it aims
  with that way, and the reticle needs no shift. Costs about 20% sharpness while the drone is up (the same pixels cover a
  wider view). In Splitscreen Stereo the row / column trims are off then too. The HUD looks about 20% larger in the drone in
  AER (its size is matched for the off-centre frustum).
- **"Centre dot (third person / drone)"** (Game effects, on): a small green dot in a dark ring, 10 m straight ahead of the
  headset (a SteamVR overlay in the headset's own frame), in Third Person and while the drone has the view, in game. That is
  where the shots and the drone's aim go. Needs VR HUD on (it is one of its overlays).
- The drone's own aim code wasn't found. If it aims along its camera instead of the screen centre, the dot will be off by
  your head's turn since the drone began: the `scene view:` line now says how far the view centre is from the camera's forward.

Tests:
1. Third Person, AER: draw a rifle, aim at a wall 10-20 m away and fire single shots with your head turned / pitched away from
   the stick's aim. The hits should land on the centre dot (and on the game's reticle), not down and to the side. Then hold
   the trigger: the spread should open around the dot. Shoot close (3 m) and far (100 m+), from cover. Report the
   `view centre aim (5 s, Third Person)` lines and the row's note.
2. Third Person: turn "Shots through the view centre" off and fire again for comparison (hits go back to the game's aim).
3. Drone: as Pathfinder press LB+RB. Expect `drone aim: the eye frusta CENTRED ...`; the view a little softer. Is the drone's aim
   (its reticle / where the strike or marking lands) now on the centre dot, also with your head turned? Then the d-pad drone.
   On exit `drone aim: the eye frusta exact again` and full sharpness. Report the `scene view:` lines ("the view centre X deg
   from the camera's forward") with where the aim landed.
4. Turn "Drone: game aim at the view centre" off and repeat 3 (expect the old offset), and try Splitscreen Stereo once with it on.
5. "Centre dot" off: the dot goes. VR HUD off: no dot (said in its row's note).

Log lines: `view centre aim (5 s, Third Person): N shots through the view centre (...), the last X deg from the game's own
direction, its spread S -> D deg around the view centre; ... the view centre Y deg from the game camera's forward`; `drone aim:
the eye frusta CENTRED / exact again`; `scene view: ... the view centre X deg from the camera's forward (eye frusta centred)`.

### Auto pickups without animation, drone camera (2026-12-23, untested)
User: "trace the pickup animation for auto pickups (ammunition, syringes, etc) and cancel the animation"; "find the Armoros
interface camera change when lb+rb is pressed as pathfinder class. It's a class special ability that moves the camera to a
drone in the sky"; "give me a toggle to ignore forward/backwards lean, allowing only lateral leaning (having the body not
centered forward and backwards gets annoying)". Built clean (0 warnings, dxgi.dll 3,489,792 bytes); not deployed, not tested.
- **Auto pickups: no animation** (Game Authoritative Skeleton, on; first person only). Pickups are the game's generic
  interaction actions; their own code skips the animation and gives the item at once when a value in the action is 0xF0. An
  interaction that starts with no X / interact input in the last 0.6 s (a walked-over pickup) gets that value before it
  forks, so the item goes straight to the inventory. Picking up with X animates as before. Auto pickups also no longer count
  for "Full animation when interacting" or "Interacting: arms to the game".
- **Drone / remote camera** (Game effects; Off / **Stereo (game camera)** / Flat screen). When the game hands its camera to
  something that isn't you (the Pathfinder drone on LB+RB, the d-pad drone) -- read from the game's camera owner stack, or the
  camera over 8 m from your head -- held 0.2 s: Stereo uses the cutscene path (the Third Person profile for now, the eyes take
  the game camera, your headset look on top per "Scenes: headset look on top", the right stick is the game's so it flies the
  drone); Flat screen shows the game's picture flat, as menus do. On exit your turn from before the drone comes back and the
  camera's jump back is ignored for 1 s. Not in vehicle seats, cutscenes, conversations or menus. The row's note says what
  it sees now.
- **Lean: sideways only** (Skeleton IK, under "Upper body lean"; off; one value for every profile). On: leaning forward /
  back doesn't lean the body -- the spine, hips (Head Bone IK's spine lean and hip shift) and the lean-to-move forward input
  ignore it, the view itself still moves with your head. Sideways leaning works as before. Body Follows still walks the body
  under you once your head is past the lean bound.

Tests:
1. Walk over ammo boxes and syringes without pressing anything: no pickup animation, the item still arrives (count in the
   inventory / HUD). Then pick one up with X for comparison (animation as before). Report the `auto pickup:` lines.
2. As Pathfinder press LB+RB, stay in the drone 10 s (look around, fly with the right stick), exit. Then the d-pad drone the
   same way. Then a car: get in, drive a little, get out (must NOT show `remote camera: ENTER`). Report the `camera owner
   watch:` and `remote camera:` lines, and how the view felt (stereo, steering, any snap on exit).
3. Lean: turn on "Lean: sideways only", lean forward / back and sideways in First Person Head Bone (the body should stay
   centred front-to-back while the view moves with you; sideways leans as before).

Log lines:
- `auto pickup: interaction GRB.exe+X [...] AUTO ... +0x10C s, +0x134 ... -- NO ANIMATION: +0x134 0x.. -> 0xF0 at state s` (the
  cancel), `... too late: state 2` (the watch saw it after its fork: the cancel can't work from here -- report it), `... manual`
  (X pickups), and `+0x10C a -> b` lines over each one's life. The `interaction` animation-input window follows each.
- `camera owner watch: the player's own camera owner learnt ...` once a session (says whether it is the player entity itself),
  `camera owner watch: depth n, top handle ... (the player / NOT the player) ...` on changes and once a second in a drone,
  `camera owner watch: aim flags: +i a->b`, `remote camera: ENTER / EXIT -- by the camera owner stack / distance`,
  `scene view: ... (drone / remote camera)`, `remote camera: your turn back to ...`.
- `lean: sideways only ON / off (upper body lean | head bone IK)`.

### Phone screen + game HUD screens (2026-12-23, untested)
User: "solve for that camera as the screen holder" (the phone from the intel INVESTIGATE) "and replace the current screens
(except markers) with the ingame hud screens, including the rb wheel screens for useables and teammate orders". Built clean
(0 warnings, dxgi.dll 3,481,088 bytes); not deployed, not tested in the headset. All rows are in **InGame Hud Screens**, under
the wrist screen's rows, and need the wrist screen on. (**The game HUD capture below -- zones, crops, RB-button wheel, scene
copy-back -- was replaced the same day by "Crisp HUD panels from the game's own HUD elements" above; the phone part stands.**)
- **Screens: the game's own HUD** (on). The wrist screen now shows the game's own HUD instead of the mod's Weapon / Status /
  Slots pages. Every HUD draw the game makes into its UI texture is drawn a second time into a texture of the mod's (D3D11
  only, no game memory). One zone of it is shown per page: **Weapon** (bottom right), **Status** (bottom left), **Top left**,
  **Compass** (top), **Top right**, **Prompts** (bottom centre), **Whole HUD**, and the mod's own **Markers** page stays as the
  last page. Each zone is cropped to what the game draws inside it (held 3 s). The page toggles pick the cycle; the quick
  grip on the screen and Next / Previous step through it as before. The screen is 16:9, "Game HUD screen width" wide (12 cm),
  at the wrist screen's place. Off: the mod's pages, as before.
- **RB wheel on the screen** (on). Holding RB (without LB) for 0.2 s shows the centre of the HUD (the usable items' and the
  team orders' wheels) on the screen, looked at or not.
- **Hide those parts in the view** (on). The zones of the pages that are on are taken out of the eyes' picture (the scene laid
  in before the HUD is put back over them); the centre too while the RB wheel is open. World markers outside those zones
  stay. Needs "HUD placed per eye" (it finds the UI texture and the scene's lay-in).
- **Phone holds the screen** (on). The intel phone (mesh id 18196D0A60A, found by a gentle background scan a few seconds after
  the wrist screen first shows in a level) is shown and placed so its screen is where the wrist / game HUD screen is, whenever that screen shows.
  It is given back to the game while any action other than moving, crouching, reloading or swapping weapons runs (looting,
  item use, the INVESTIGATE itself), and when the game moves it to another hand. "Phone: always shown (calibrate)" keeps it up
  in game; the "Phone right / behind / up / turn / tilt / roll" rows move the phone against the screen (the screen's own
  axes: right, into the screen, up) until its glass lines up with the panel.
- Notes: "Screens: the game's own HUD" shows the capture (size, HUD draws a second, zones drawn in, hidden, RB WHEEL); "Phone
  holds the screen" shows where the phone is (searching, not found, hidden and why, shown on bone N, cm off).

Tests:
1. In game, first person, look at the wrist screen. Report the dashboard notes of "Screens: the game's own HUD" and "Phone
   holds the screen". Each page (quick grip on the screen): does it show the right corner of the game HUD, readable, without
   a frame of scene behind it? Which pages are empty or cut off?
2. Log lines `game hud: regions (...)`: every lit blob with its rect in pixels and in the HUD frame, and each zone's crop
   ("fitted" or "default"). Send them -- this is the element -> rect table to name and extend the zones.
3. With "Hide those parts in the view" on: are the shown corners gone from your eyes while the compass / markers stay? Any
   frozen or flickering patch of scene in a corner (turn the head quickly)? `game hud (10 s)` should show saves and put-backs
   about equal and "too old" near 0. Try AER and Splitscreen Stereo.
4. Hold RB: the wheel should appear on the screen within 0.2 s, readable, and be gone from the middle of your view; pick an
   item with the stick. Also the team orders wheel. Log: `game hud: RB wheel OPEN` and the 0.5 s line with "% lit" (does it
   jump against the closed line?). LB + RB (Pathfinder drone) must NOT open it.
5. Phone: look at the wrist screen once, wait a few seconds (the scan starts then -- 2026-12-23 review fix); log
   `phone screen: the phone is prop #N`. Turn "Phone: always shown (calibrate)"
   on and look at your off wrist: is the phone there, and which way does it face? Calibrate with the Phone rows until its
   glass is under the panel; report the values. Then turn calibrate off: the phone should come and go with the screen.
6. Phone hand-back: with the phone shown, loot a body, use a bandage, then do an intel INVESTIGATE. The phone must leave the
   wrist (`phone screen: hidden (the game uses it)` / `its link moved`), the investigate must show the game's own phone in your
   hand normally, and the wrist phone should come back after. Report anything left floating.
7. Turn "Screens: the game's own HUD" off: the mod's pages come back. Performance: compare frame times with it on / off.
### Third-person pitch, view profiles trimmed, reticles, AER NVG eye (2026-12-23, untested)
Built clean (0 warnings); not deployed, not tested in the headset.
- **Third Person: pitch from the controller only.** The game camera is still steered to where you look, but only
  sideways (yaw). Looking up or down no longer pitches the game camera (or its reticle). Your right stick's up / down goes
  straight to the game. On the dashboard, "following: X / Y deg off" still shows the pitch difference, which is now expected.
- **View profiles: only Third Person and First Person Head Bone.** First Person Immersive and First Person Smoothed are
  gone from the "View profile" choice. A saved ini on one of them starts in First Person Head Bone (log: `settings:
  ViewProfile=1 (First Person Immersive, removed) -> 3`). Their saved `P1.` / `P2.` values stay in the ini unused. The rows
  only those two profiles showed are now never shown: "Eyes forward of the head", "Eyes above the head", "Standing eye
  height", "View anchor (head pinned)" and its smoothing, "Body faces", "Split: chest holds
  with a hand within" / "free again past", "Pose source", the "Preserve Animation For:" and "Head look" sections, and
  "Body right / up / forward" and "Torso turn from the stomach". Their code paths are kept but never run.
- **Game reticles in our optics were upside down.** The game stores its reticle textures bottom-up and flips them on its
  own quad. Our optic window sampled them top-down. A magnifier reticle's dump shows its drop dots above the centre ticks.
  Now flipped back (shaders/scope_view.hlsl). Our own dot and crosshair are symmetric and unchanged.
- **AER: the eye with its NVG lens off got night vision.** With one eye a frame, the lens split was skipped for the eye
  whose lens is off, so the game's own night-vision lighting covered that whole eye. That eye now gets the normal lighting
  over the whole eye, which is what two views already did. Also, the lens circles in AER used to take their eye from the
  HUD shift and fell back to the left eye's lens whenever "HUD placed per eye" was off or the in-game HUD was down. They now
  use the frame's eye whatever the HUD is doing.

Tests:
1. Third Person: look up and down with your head. The game camera (and its reticle) should not pitch. Look left and
   right: it still follows. Push the right stick up / down: the camera pitches. Aim (LT) and shoot at something above
   you using the stick.
2. View profile: step through "View profile". Only Third Person and First Person Head Bone should come up. Report if a
   blank name ever shows.
3. Reticles: use an optic with "Reticle" on "Game's (learnt)", ideally a magnifier with drop dots or a chevron. The drops
   should be below the centre and the chevron should point up. Check in AER, Splitscreen Stereo and Stereo.
4. AER NVG: on a monocular NVG profile (one lens off), lower the goggles. The off eye should see the normal picture and
   the on eye NV through its lens. Swap which lens is off. Repeat with the in-game HUD hidden. Log: `nv through the lenses:
   AER -- the left / right eye's lens is off: its lighting pass drawn normal over the whole eye`.

### Vehicle view damping, seat pitch head, action head frame, item-use animation (2026-12-23, untested)
Built clean (0 warnings); not deployed, not tested in the headset. All First Person Head Bone.
- **"View follows vehicle tilt"** (Vehicle profile, per vehicle, 0-1, default 1 = as before). How much of the vehicle's
  pitch and roll (terrain, banking) reaches the view. 0 = the horizon stays level and only the vehicle's turning (yaw)
  turns the view. The hands and the head follow the view. Only with "In a vehicle seat" below Everything (with Everything
  the view rides the game's animated head and this row does nothing).
- **Seat: view pitch now pitches the head bone too**, so NVGs and the helmet follow the view. Before, only the view
  was pitched and the head stayed on the seat's forward. The head eases in and out with the seat's turn time.
- **Full animation: the head's look-down follows where you look** (Animation Damping, new toggle "Full animation: head
  tilt follows your look", on). During the full-animation moments (special moves, using items, interacting), the game
  tilts the head toward the item relative to the body's forward. Looking left of the item turned that look-down into a
  sideways tilt. Now the animated tilt is turned to your headset's facing, so it pitches the view down. The animation's
  turn and your own head tilt are unchanged.
- **Bandage / syringe use now hands the arms to the game.** The logs showed the LB item uses run action classes
  `4A274C8` (every LB use in the 10:40 session) and `484FDD0`. Neither was in the "use" list, so neither "Full animation
  when using items" nor "Using items: arms to the game" ever turned on. Both are in the list now.

Tests:
1. Vehicle tilt: drive over rough ground with "View follows vehicle tilt" at 1, then 0, then 0.5. At 0 the horizon
   should stay level while the car pitches and rolls, the view should still turn with the car, and the hands should
   stay on the wheel. No snap on getting in or out. Log: `vehicle tilt follow`.
2. Seat pitch head: wear NVGs in a seat and lower them. The tubes should sit where they do on foot (not 10 deg high).
   Change "Seat: view pitch" and the NVGs should move with the view.
3. Action head: stand to one side of a ground item, look about 40 deg away from it, and pick it up. Do the same with a
   container. The view should dip forward, not roll. Turn the toggle off to compare. Log: `action head frame`.
4. Items: use a bandage and a syringe (LB). Expect `action watch: + class GRB.exe+4A274C8 [use]` (or 484FDD0), `using
   items: arms to the game ON (item use ...)` and `adjust animation: special move ON: fuller (using an item ...)`. The
   game's arms should do the whole animation and the gun should go to the game. Report any other `NEW class ... [unknown]`
   line that appears on LB, and which item it was.

### Dashboard reorganised (2026-12-23)
User's list (the dashboard tab only: every ini key is unchanged, so a saved `bpvr_settings.ini` loads the same values,
except the four removed rows below). Built clean; not yet looked at in the headset.
- **Stereo method names:** "Two views in one image" is now **Splitscreen Stereo**, "Frame-sequential (no split screen)"
  (one eye a frame) is **AER**, "Frame-sequential, both eyes per frame" is **Stereo**. Same `StereoMethod` values (0, 2,
  3). The method's row notes and some log lines use the new names.
- **AER sub-section** (left column, right under "Stereo method", indented): only while the dashboard's "Stereo method"
  is AER (so it can be set before the restart that applies it) or AER is in force. Rows: Wait for GPU readbacks, GPU
  readbacks: wait at most, AER pair position, AER: TAA ignores motion vectors, AER: motion vectors per eye, AER: jitter
  pattern, AER: bent-normal history off, AER: correct world markers per eye, DLSS in AER: stretch object motion (moved
  in from Rendering). **"TAA history per eye"** also serves Splitscreen Stereo (its TAA jitter and column trim), so it
  stays visible in Rendering, above "TAA history in motion". Frame synthesis's "AER: both eyes at one moment" shows only
  with AER too.
- **"AER: HUD depth" removed:** always the standard depth ("Infinity (as normal stereo)", the default it had).
- **Game effects** moved above HUD. Removed: "1st person + scenes: depth blur", "1st person + scenes: backdrop", "1st
  person: conversation camera" (all off, their defaults, now fixed) and the "Forget the learnt backdrop passes" button.
  Hidden (still saved, on by default): "Conversations in third person" and "Conversations: view from the scene double".
  "Scenes: stay in your head when close" + "Scenes: close = camera within" are one row, **"Scenes: First Person View
  Within"**: an inline ON / OFF, then the distance (dimmed while off).
- **InGame Hud Screens** (was "VR HUD", right column) is now in the left column right under HUD; its on / off row is
  labelled "InGame Hud Screens".
- **Centre column:** "No auto cover" (was the "First person" section) sits under "View profile" and now shows and acts
  in Third Person too. "Skeleton" is **Skeleton IK**; it ends with the **Animation Damping** sub-section (was "Adjust
  animation for:"; First Person Head Bone), then the head bone IK rows without a heading of their own (the first is
  labelled "Head Bone IK: real head movement moves the body"), then the lean / positional movement rows (moved from the
  right column; still one value for every profile and shown in every profile, as before). The Arm IK rows are the
  first rows of **Hands** (the first labelled "Arm IK: arms follow the controllers").
- **Right column:** Grip Slots, **Gun** (its rows, then the stowed primary rows -- the "Stowed primary" heading is gone
  -- then the aiming rows -- the "Aiming" heading is gone), Weapon profile, **Gunstock Calibration** (was "Static grip"
  plus the weapon profile's "Static secondary grip (gunstock)" row, now "Gunstock calibration (this gun)", still per
  weapon), Attachments, Optic profile, Reload, Controls, Movement, Vehicle profile.
- **Gunstock Calibration** shows only its two toggles ("this gun", "on every gun") while both are off; the calibration
  button and the tuning rows appear with either on (before: also whenever a calibration existed).
- **NVG grab rows** (Grip Slots) show only with **"Slot" = "NVG grab box"** (a new last entry in the slot selector;
  its box is drawn as the edited one then, with "Show grip slots" on).

### Resolution from SteamVR's request (2026-12-23, untested)
User: "We need the render scale to account for the current monitor resolution, as not everyone has 4k monitors" ... "It
would be easiest to understand if we leave render scale at 1 and simply use steamvr's resolution slider to dictate per eye
size".
- **Each eye is exactly SteamVR's recommended per-eye size** (its resolution slider), whatever the monitor: two views =
  a back buffer of 2 x eyeW by eyeH, frame-sequential (both methods) = eyeW by eyeH. A side over 16384 px scales both
  down (aspect kept). Sized when the game makes its swap chain (the mod asks SteamVR for the connection early and waits
  up to 6 s), fixed for the session: **restart after moving the slider** (the row and log say so if it moved).
- **Render scale is hidden.** No mod multiplier: SteamVR's slider is the only control. The `RenderScale` ini key is kept
  as the fallback only (SteamVR not ready at launch: the window x RenderScale, as before; the row says "FALLBACK").
- **New row:** left column, Rendering, "Resolution per eye (SteamVR's slider)": shows the session's per-eye size.
- The buffer now has SteamVR's eye shape, not the monitor's 16:9: the desktop window shows it stretched (the headset
  isn't affected), and "Flat at window size" uses the window's exact pixel size per axis.
- The frame-sequential "restart the game (render scale x2.00 this session)" refusal is gone (a session only runs the
  method it was launched in).

**Test** (Log level at least "events"):
1. SteamVR running, two views, SteamVR's resolution on Custom 100%: launch. Expect "VR wanted early: ...", "resolution:
   SteamVR recommends WxH per eye (after N ms); x1 -> back buffer (2W)xH ..." and "CreateSwapChain...: ... window ->
   (2W)xH buffer". The "Resolution per eye" row shows WxH. Stereo, menus (flat screen in the headset not cut off or
   squashed), the HUD per eye, row and column trim, a scope, NVG -- all as before.
2. **1080p window test:** set the game to a 1920x1080 window (or a 1080p monitor), same SteamVR setting: the same
   back buffer size and headset sharpness as on 4K. Then a **1440p window** (2560x1440): the same again. The flat menu
   screen in the headset stays 16:9.
3. SteamVR slider to about 365% (Quest 3: about 3940 x 4210 per eye, near the old 4K + render scale 2.0): restart,
   compare sharpness and fps with the old build at render scale 2.0.
4. Move the slider while playing: within about 2 s the log says "SteamVR now recommends ... restart the game to apply
   it" and the row says "restart to apply SteamVR's new resolution"; nothing changes live. Restart: the new size.
5. Start the game with SteamVR NOT running: after 6 s "resolution: SteamVR's size not known at swap-chain creation ...
   window x RenderScale used" and the row says FALLBACK. Start SteamVR: the row says "FALLBACK this session; SteamVR asks
   ...: restart".
6. Frame-sequential (and both eyes per frame): launch in it; expect "back buffer WxH (per eye WxH, frame-sequential...)",
   stereo ON without any "restart the game" note; O2's size in the both-eyes set-up line = the main output's.
7. Check the game's startup: the window may hang for up to 6 s at launch while SteamVR connects (only when SteamVR is
   slow or not running).

### Stereo method at launch, frame-sequential from render scale (2026-12-23)
- **Stereo method is fixed at launch** (like render scale): a dashboard change shows "restart the game to switch" and applies at
  the next start. (A live switch in the character menu was followed by a driver crash; every method needs its own swap-chain size.)
- **Frame-sequential sizes each eye from Render scale** in two-view's eye shape: width x scale / 2, height x scale -- the same
  pixels per eye as two views at the same scale (3840x4320 at 2.0 on a 4K window). The "two-view eye size" toggle is gone.
- **Game supersampling** was tried again and dropped: at render scale 1.0 + supersampling 2.0 the picture looked worse than
  render scale 2.0 at the same cost. A value above 1.00 left in GRB.ini is reset at launch.

### Frame-sequential merged, two-view AER and two images removed (2026-12-20)
User: "I would like to remove the two view AER and the two image (experimental), and merge in the sequential frame
rendering to master". Built (`src\dll\build\dxgi.dll`, 3,406,336 bytes, 0 warnings), not deployed, untested.
- **"Stereo method"** (left column, Rendering) on master: "Two views in one image" (the default, unchanged, row and
  column trim as before), "Frame-sequential (no split screen)" (one eye a frame in the game's own full-screen view, each
  eye its own texture: **this is AER now**) and "Frame-sequential, both eyes per frame" (the right eye in the mod's own
  off-screen output). Both frame-sequential methods need a restart (the window-size buffer is latched at launch). New rows
  with them: "Frame-sequential: two-view eye size", "DLSS in AER: stretch object motion" and "Log GPU time per view"
  (Diagnostics; the "gpu time" lines). See the three "Stereo method" sections under Features.
- **Removed:** "Two images (experimental)" (stepped over in the row; `StereoMethod=1` loads as two views), the two-view
  AER ("Alternating-eye rendering", `AlternatingEye`) and "Alternating eye in vehicles" (`AerInVehicles`). The other rows
  of the "Alternating eye (AER)" group stay and act in frame-sequential one eye a frame.
- **Your settings:** an ini with `AlternatingEye=1` and two views is moved to frame-sequential one eye a frame at load
  (bpvr.log "settings: AlternatingEye=1 -> frame-sequential one eye a frame"), so AER users keep AER -- at the window's
  size per eye unless "Frame-sequential: two-view eye size" is on. `AlternatingEye=0` users stay on two views.
- **Vehicles:** two views no longer switch to AER in a vehicle. The helicopter crash that switch once avoided is covered
  by "Stereo Headlight Null Skip"; report any vehicle crash in two views.
- **Test:**
  1. An ini with `AlternatingEye=1`, `StereoMethod=0`: launch; expect the migration line, "stereo ON (frame-sequential, no
     split screen)" and the "frame-sequential (10 s, game / headset)" lines; the dashboard row reads "Frame-sequential
     (no split screen)".
  2. Two views (`StereoMethod=0`, no AlternatingEye): unchanged picture; "Trim unseen rows" and "Trim unseen columns"
     (right eye / both eyes) as before, their notes and the "row trim" / "column trim" lines unchanged; NVG lens circles
     in place with column trim on.
  3. Step the "Stereo method" row with < and >: it goes 0 -> 2 -> 3 -> 0, never to an empty name.
  4. Frame-sequential both eyes: the both-eyes test in its section (O2 made, image check plausible, both eyes per frame).
  5. Live switches in a frame-sequential launch: frame-sequential -> two views -> both eyes -> one eye a frame; each
     sets stereo up again with no crash.
  6. Menus, a vehicle (two views and frame-sequential), a cutscene, a level load.

### Block automatic reload on empty (2026-12-20, untested)
- New row "Block automatic reload on empty" (Reload group, `BlockAutoReload`, default on). The game's reload decision
  (GRB.exe+34FDD10, the function the Nexus "no automatic reload" patch edits) starts an unasked reload only on an empty gun,
  in two ways; both are stopped without touching game code: the trigger is held back from the game while the gun in the
  hands is empty, and the game's automatic reload bytes in its gameplay options object are held at 0.
- Log: `auto reload on empty: the gun is empty ... the trigger is held back`, `auto reload on empty: blocked (no reload
  asked for): the trigger pulled on the empty gun`, `auto reload on empty: reload allowed -- X pressed`, `the gun has rounds
  again`, and once per session `the game's automatic reload bytes ... read a b c` (plus `set to 0: blocked` when they were set).
- Limits: the counts read are the main gun's (slot 0): with an underbarrel launcher selected and the rifle empty, its
  trigger is held back too. An empty gun gives the game no trigger pull, so no dry-fire sound if the game has one.

### Shoulder-swap block: cover only (2026-12-20, untested)
- "Block automatic shoulder swaps" no longer guards the controller-state memory all the time (that cost ~900 exceptions a
  frame on the game thread). The guard is armed only in cover and for 4 s after leaving it -- every automatic swap is the
  cover system's. Outside cover, an automatic swap that gets through is set back once through the game's own toggle.
- Log: `shoulder side guard: armed (cover) / off (not in cover: no cost)`; `shoulder side: ... set back`. With "Log frame
  timing" on, the `guard faults` lines should only appear in and just after cover.

### Audio direction, body turn (2026-12-20, untested)
- **Audio listener at the eyes (test)** (Movement, off by default): the game's audio listener normally sits at the game
  camera -- outside ADS its third-person shoulder spot -- facing the camera's smoothed yaw, so nearby voices can sound slightly
  off to one side. On, it is placed at your eyes and turns with your head (one frame late). Log: `audio listener (10 s)` --
  the listener's distance from the eyes (should be ~0) and its yaw against yours.
- **Game camera follows the head: tight** (Movement, on by default): the game camera is steered to within 0.3 deg of your head
  instead of 1.5 deg.
- **Capsule faces the eyes (test)** (Movement, off): turns the player capsule to your head's yaw every frame. The trace says
  the capsule doesn't feed the audio listener; this is here to rule it out. Log: `capsule faces eyes (2 s)` (kept / turned back).
- The legs no longer spin the long way round when they flip between facing your movement and facing behind it: near-half
  turns go the way that passes the chest.

### Column trim (2026-12-20, untested)

Built, not yet deployed or tested in game. User: "Trim the right eye's unused columns inside two-view ... build this".
See "Trim unseen columns (two views)" under Stereo and image.

- **"Trim unseen columns (two views)"** (Rendering, Off / Right eye / Both eyes, default Right eye): each trimmed eye
  renders only the columns it shows (Quest 3: about 19.5% fewer pixels for that eye), with a projection made for exactly
  those columns, so every pixel you see is the same as before. "Right eye" leaves the left eye whole (the right eye is
  culled against the left eye's depth picture); "Both eyes" is a test of trimming the left too.
- **What follows each eye's own picture:** the HUD (placed back on each eye's straight-ahead, with the layout's width),
  world markers, the ADS reticle layer, the night vision lens circles (now placed per eye on the GPU), frame synthesis
  (warps and samples only the columns rendered), variable-rate shading (its sharp centre on each eye's straight ahead),
  the sun tile fix (matched against both eyes' pictures) and the AO fix (a copy per eye, chosen when the AO runs, by the
  eye whose camera data it reads).
- **Known side effects:** with "Right eye" the eyes' pictures differ in size: the game keeps render targets for each
  size (more video memory) and needs "TAA history per eye" on (the trim stays off otherwise). Toggling the row makes
  the game build new render targets: one hitch.
- **Test** (normal stereo, render scale 2.0; "Log frame timing" on):
  1. Frame rate: 30 s in one spot looking the same way with "Right eye", then "Off", then "Both eyes". Compare the fps
     in the "frame timing" lines and the "video memory" lines (ignore the hitch at each switch).
  2. With each setting, the same places: the compass, ammo and subtitles; a pinged marker on its spot with each eye
     closed in turn; the ADS reticle; the picture in your optic; the night vision lens circles. Report anything that
     moves sideways in one eye only, or is wider or narrower in one eye (the HUD correction assumes how the game lays
     its HUD out for the narrower eye; the "hud per eye: column trim" lines say what it did).
  3. The right eye's outer edge with "Both eyes": look for things popping in and out at the far right of the right eye
     while turning (the culling problem). With "Right eye" there should be none.
  4. The inner edges (toward your nose): look left and right fast: no line, band or flicker there.
  5. Frame synthesis on (if you use it): no smear or band at the inner edges while turning.
  6. AO and sun tiles: as in the row trim's test, toggling "AO: eye's frustum" / "Sun tiles: eye's frustum".
  7. Send bpvr.log. Useful lines: "column trim", "render size", "hud per eye: column trim", "AO (SSBC) eye's frustum,
     column trim", "sun tiles (column trim", "variable-rate shading: surface", "video memory".

### Phone watch and hand item browser (2026-12-19, diagnostic, untested)

Built, not yet deployed or tested in game. User: "Build the phone watch, ideally I'd like to be able to move through the
array of hidden meshes and identify them one by one". See "Phone watch and hand item browser" under Files and
diagnostics for the rows and the session steps.

- **Phone watch:** arms on the INVESTIGATE prompt or a button. It learns which values change on their own for 2 s,
  then logs what changes on the character's hand items around the X press. It names the most likely phone (the
  candidate) and the flag the game flipped to show it.
- **Hand item browser:** steps through the hand items one at a time. It can show the selected item four ways and bring it
  in front of your eyes. "Write hand item list" writes every item to a file.
- **T1-T4:** 3-second tests on the candidate, or on the selected item: show it, drive it onto the off forearm, move its
  attachment offset, and move it to a spare prop bone.
- With every row off nothing else changes: a few setting reads a frame. "PhoneWatch" is a new saved key (off). The
  "Hand item" rows are never saved, so a bone drive can't come back at the next launch.
- The logging vtable copies' stub, shared with "Reload trace (test)", now also passes on each call's second argument (the
  show / hide flag). The reload trace itself works as before.
- Files: new `phonewatch.cpp` / `phonewatch.h`. Changed: `game.cpp` (the point-6 drive and its put-back at the frame
  callback, the watch's step, the stub), `hudsrc.cpp` (prompts read while the watch is on), `settings.h` / `.cpp`,
  `default_settings.h` (`PhoneWatch=0` added by hand) and `build.ps1`.
- Built with build.ps1: dxgi.dll 3,301,888 bytes.

### Frame synthesis, milestone 1 (2026-12-19, untested)

Built, not yet deployed or tested in game. User: "So motion smoothing doesn't say disabled, it says not supported. So I
would first see if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis".
See "Frame synthesis" under Features and "No SteamVR Motion Smoothing" under Known issues.

**What was found (SteamVR's logs and bpvr.log, 2026-12-19):**

- **The headset is on Valve's Steam Link** (SteamVR driver `vrlink`, driver direct mode), not Meta's Quest Link: the
  "oculus" in the mod's log (and in this README until now) is only the tracking-system name vrlink reports.
- **"Not Supported" is the vrlink driver's own answer.** In driver direct mode SteamVR only passes the motion
  smoothing flags on to the driver, and vrlink's settings have no motion smoothing key, so no SteamVR setting and no
  call of the mod's can turn it on. Quest Link or Virtual Desktop would swap in the headset maker's own synthesis
  (Meta's ASW, VD's SSW), not SteamVR's, and both start on late frames and aim at half the refresh rate (45 fps at
  90 Hz), more than the game reaches in normal stereo.
- **The mod hides every late frame:** its worker re-submits the image it holds on every headset frame, so SteamVR
  counts no late and no reprojected frames.
- **Normal stereo at 33-36 fps:** every image stays up exactly 2 compositor frames and the PC compositor runs at about
  66-71 Hz, not 90. **AER at 51-54 fps:** about 89 Hz, each pair 3 or 4 frames in turn; that uneven cadence, and the
  left eye being a game frame older, is why AER looks choppier.

**Built:**

- **Milestone 0, measurement** (whatever "Frame synthesis" is set to): the "SteamVR: headset driver" line gains the
  registered device type; a new "SteamVR frame timings (30 s, ...)" line (SteamVR's own per-frame timings, to find what
  holds normal stereo at about 69 Hz); the new row "Resubmit last image every headset frame" (Rendering, on); once per
  connection, 20 s into stereo, a count of the back buffer's alpha in each eye (is it a clean HUD mask?); once per
  connection, whether a shared R32_FLOAT texture opens on the mod's worker device (the depth's format; a bit-cast
  R8G8B8A8 fallback otherwise).
- **Milestone 1, camera warp:** "Frame synthesis" = "Camera (turn + walk)" and its rows ("Push a frame ahead at most",
  "Own gun / body: moving pixels nearer than", "HUD mask", "AER: both eyes at one moment", "Debug view"), with the GPU
  time of every made frame in the log. All new keys, off by default; the built-in defaults file has them added.
- **Review fixes before any test:** the depth search for walking was rewritten (the first version kept near outlines
  at the background's parallax and never found revealed background; checked in an offline model against ray-traced
  scenes); a depth capture now counts only for the frame it was recorded in; seated in a vehicle or in Third Person
  every moving pixel is held; "Own gun / body" defaults to 1.8 m (was 1.3), so your feet stay held looking down.
- With "Frame synthesis" Off nothing else changes. While it is on, "VR sharpening" keeps the back buffer's alpha (the
  HUD mask); off, sharpening writes alpha 1 as before.
- Files: new `fs.cpp` / `fs.h`, `shaders/fs.hlsl`, `shaders/build_fs.cmd` and its five `shaders/fs_*_cs.h`; changed
  `vr_runtime.cpp` / `.h`, `stereo.cpp`, `hudeye.cpp`, `aerconst.cpp`, `sharpen.cpp`, `shaders/sharpen.hlsl` /
  `sharpen_ps.h`, `settings.h` / `.cpp`, `default_settings.h`, `build.ps1`. Built with build.ps1, no warnings or
  errors; the DLL still imports only `d3d11.dll`, `USER32.dll`, `GDI32.dll`, `KERNEL32.dll` and `ADVAPI32.dll`.

**Test** (Log level at least "events", "Log frame timing" on, the game's Anti-aliasing on, "TAA history per eye" on,
HDR off):

1. **Milestone 0** ("Frame synthesis" Off, the default; "VR sharpening" off, since with synthesis off it overwrites the
   alpha): about 2 minutes in normal stereo and 2 in AER, with stick turning, walking and the in-eye HUD visible. Then
   send bpvr.log. The lines:
   - "SteamVR: headset driver "oculus" (registered type "vrlink/...")": confirms Steam Link.
   - "SteamVR frame timings (30 s, two-view, ...)" and "(30 s, AER, ...)": Submit, "WaitGetPoses called" / "new poses
     ready" after the vsync, the compositor's GPU and idle CPU time, transfer latency, dropped and "frames shown more
     than once": which of them holds normal stereo at about 69 Hz.
   - "frame synthesis: shared R32_FLOAT test texture made on the game device" and "frame synthesis: shared R32_FLOAT
     test: opened on the worker device yes (...), keyed mutex ok -- the depth textures will be R32_FLOAT" (or "R8G8B8A8
     (bit-cast)": that works too).
   - "frame synthesis: back-buffer alpha (left eye, ...)" and "(right eye, ...)": a clean HUD mask is alpha 0 outside
     the HUD box, non-zero inside it, and few "other" values; the 4x4 "non-zero by area" grid shows where the alpha
     sits.
   - Optional: "Resubmit last image every headset frame" off for a minute: the "worker:" line (Log level 2) counts
     "passes without a submit", and SteamVR's re-shown / dropped figures should go up. It is only for a later ASW / SSW
     A/B; turn it back on.
2. **Milestone 1** ("Frame synthesis" = "Camera (turn + walk)"). Within about 5 s of stereo the note should read "N per
   image, GPU X ms, N late (5 s)": about 1 per image in normal stereo, 2-3 in AER. "on: waiting for the depth textures"
   that stays, or "OFF: ...": send bpvr.log.
   - Stick-turn at full speed in the open, then with a wall within arm's reach.
   - Sprint past poles, fences and trees.
   - Turn with the gun held still: the gun and the HUD must not swim.
   - Turn while aiming through a magnified scope, then a holographic sight.
   - All of it in normal stereo and in AER, and once more with "Frame synthesis" Off to compare.
   - "Debug view" "Masks": your gun and body red, the HUD green, the optic blue; report anything else coloured (NPCs
     red, the HUD not green). "Freeze on one image": how far the picture drifts in 1 s of stick turning and of walking.
   - Report smearing, doubling, stretched edges, and wobble at the start and end of a turn.
3. **Send bpvr.log.** The lines:
   - "frame synthesis (5 s, Camera (turn + walk), two-view / AER)": new images and made frames (per image, most);
     "ahead" ms and how many clamped; the skips by reason (flat, scene, recenter, gap, vehicle change, too fast, no
     inputs, GPU busy); "GPU X ms avg / Y max" (aim: under 1 ms) and "late" (aim: about 0); the game's turn in °/s and
     the camera's speed in m/s; the pixel shares (rig, HUD, scope, holes, out of frame).
   - The one-off lines: "frame synthesis: aux slots made", "aux slots opened on the worker device", "capture texture
     ... made on the game device", "outputs made on the worker device ... (shared)", "first depth capture at the TAA
     draw", "first synthesized frame", and any "OFF for the session" or "back buffer format ... isn't supported".
   - "SteamVR frame timings" (dropped frames no higher than with it Off) and "frame timing" (the game's fps within
     about 3% of Off).
   - With Log level 2: "frame synthesis: depth captures (10 s)" (per eye, and why any were skipped) and the "worker:"
     line (made frames, passes without a submit).

**Goal:** a 120°/s stick turn and sprinting move at the compositor rate (about 69 Hz in normal stereo, about 89 Hz in
AER), with no gun or HUD swim, under 1 ms of GPU per made frame and no extra dropped frames. The hands, gun and NPCs
still step until milestones 2 and 3.

### Built-in defaults and graphics baseline (2026-12-18)

- **Built-in defaults** regenerated from `configs/defaults-2026-12-18/bpvr_settings.ini` (the author's settings that
  evening; user: "make my current settings the defaults in the dll"). Among the changes: "DLSS / DLAA" = DLAA (an
  NVIDIA RTX GPU without `nvngx_dlss.dll`, or another GPU, keeps the game's TAA and the row says why), "TAA jitter (two
  views)" Off, "AER: motion vectors per eye" = Same eye, characters follow the player, "AER: jitter pattern" Halton 32,
  VRS off, plus the magazine-hold, body-slot and hand-offset tuning.
- **Game graphics baseline** ("Apply the game graphics baseline") now writes `configs/defaults-2026-12-18/GRB.ini`:
  texture 4, ambient occlusion 2, level of detail 5, terrain 5, grass 5, shadows 5, volumetric fog 5, subsurface
  scattering 2, long-range shadows 2, bloom off (the rest as before).
- **AER fix:** leaving AER for a menu no longer leaves the game's own TAA reprojecting through the last AER eye's camera.

### AER: motion vectors per eye (2026-12-18, untested)

Built, not yet deployed or tested in game ("the hands and gun are a bit shimmery ... like they aren't always there" in
AER with "AER: TAA ignores motion vectors" on; "Fix them next"). See "AER: motion vectors per eye" under Stereo and
image, Alternating-eye rendering (AER).

**First session (bpvr.log 16:05-16:15) and fix (2026-12-18, later):**

- **Not tested yet:** the row was Off and "AER: TAA ignores motion vectors" on, so the AER picture was as before (and
  DLSS didn't run in AER then: with DLAA picked, AER showed the game's TAA; it does since "DLSS in AER" under DLSS and
  DLAA). You stood still in AER, so walking wasn't covered either.
- **What the log showed:** the game's side is exactly as designed (its previous camera was the other eye's last frame
  in every upload), but the row would have changed nothing: "would patch 0 (0.0 %)", every same-eye frame "stale". The
  mod took the wrong frame as the eye's last one: each eye gets one extra upload a frame from another pass, its camera
  at least 0.5 m away, and that became "the last frame". The normal-stereo check ("MV prediction") failed for the same
  reason. The shader check flagged two compute shaders whose cb2 may be another buffer.
- **Changed:** the eye's last frame is now its last main frame (the newest older one with the eye's own pass kind, never
  one from the same frame update), and 8 frames are kept per eye. "stale" now says which test fired (age or distance)
  and how many were the odd upload; a new "MV frames" line every 10 s gives the last frame's age and distance and
  describes the odd uploads. The shader check counts a shader only when its own reflection names cb2 cb_g_Pass;
  stripped shaders reading those rows are a second figure.
- **Next test:** the steps below, with "TAA jitter (two views)" really on "The game's" for step 1 (it was Off) and real
  walking and strafing in step 2. Expected: "would patch" about 98% (the rest are the odd uploads, stale by distance),
  "MV prediction" a close to N, "MV frames" S about 31 ms old in AER and centimetres away, "runtime shaders" "PS/CS
  0 + 0". If "would patch" is near 98%, go on to step 3 (the row on, "AER: TAA ignores motion vectors" OFF) and report
  the hands and gun.

- **"AER: motion vectors per eye"** (Alternating eye (AER); Off by default in this test build): "Same eye" measures
  each eye's motion vectors against its own last frame instead of the other eye's, so the per-eye TAA history can
  follow the hands, gun and characters again. "Same eye, characters follow the player" also adds your own step for
  characters (your body, hands and probably the gun while walking or strafing). Only the previous camera in the game's
  per-pass constants is rewritten, on its way to the GPU, in AER only, each upload behind its own checks. Normal stereo
  and the flat screen are untouched, bit for bit. Nothing in the game's code is changed.
- **It needs "AER: TAA ignores motion vectors" off** (with that on the vectors aren't used at all) and "TAA history per
  eye" on. Turn on "AER: bent-normal history off" with it when the game runs its highest AO settings.
- **With the row Off nothing changes**, but the log says every 10 s in AER what it would do, and in normal stereo it
  checks the method against the game's own values.
- **Known limit:** each object's own movement is still measured over one frame while the camera now spans two (the
  game keeps one previous position per object, from the other eye's frame). With the head still, or only the head
  moving, that is about exact; on the gun and hands at a jog it is about as large as the error removed, more when
  sprinting. "Same eye, characters follow the player" adds your own step for characters; turning with the stick isn't
  covered.
- **New log lines:** "MV per eye (10 s, AER, ...)", "MV per eye (AER): eye L's source kind learnt" (eye R's, or
  CHANGED; in normal stereo view 0 / view 1), "MV prediction (10 s, two-view)", "velocity G-buffer: RT5 ...",
  "velocity G-buffer: at the TAA draw (AER), t14 ...", "velocity G-buffer cb2 (10 s)" and "runtime shaders reading
  the previous camera". The "pass constants" sample now says, bit for bit, which frame the game's previous camera came
  from ("@64 ... = @32 of the last frame (seq-1, the other eye) bit-exact in a, of the one before (seq-2, the same
  eye) in b").
- **Test** (Log level 2 "all": the "MV per eye" and "velocity G-buffer cb2" lines drop to that level after their first
  30 (5 minutes); the game's Anti-aliasing on; "TAA history per eye" on):
  1. Normal stereo, "TAA jitter (two views)" on "The game's (both eyes the same)": one minute walking and turning.
     That fills the "MV prediction" lines (the method checked against the game's own values).
  2. AER, **"AER: TAA ignores motion vectors" OFF**, "AER: bent-normal history off" ON if the game's AO is at its
     highest setting. The row Off for a minute: head still, head turning, walking (the "would patch" figures).
  3. The row "Same eye", then "Same eye, characters follow the player", then Off again, in the same places each time:
     head still, head turning, the gun held close to your face, next to an NPC, then strafing and jogging. Report how
     the hands, gun and NPCs look in each (shimmer, "not always there", trails, doubling), and against "AER: TAA
     ignores motion vectors" on.
  4. The row's note while it is on: "on: P of N passes / 10 s" means it is acting; "on: nothing patched (see log)"
     means every upload failed a check.
  5. Send bpvr.log. The useful lines:
     - "MV per eye" (every 10 s in AER): "the other eye's last frame (@64 bit-exact)" and "same-eye frame found" should
       be nearly all of "main-view pass constants", the "kind / frustum / angle / model rejects" near 0, and "patched"
       (or "would patch") near 100%. With the head still "shift removed at 0.5 m ahead" should be tens of pixels or
       more (the eye-to-eye error taken out); "player moved" is your own step a frame. Also "source kind learnt: eye L
       yes, eye R yes" and the "@844.w" / "@860.w" values.
     - "MV prediction" (normal stereo): "@64.xyz = last @32.xyz bit-exact" nearly all of the uploads, "probe error at
       0.5 m" under 0.01 px.
     - "velocity G-buffer": RT5's format (expected 34), "t14 IS the G-buffer's RT5", and the 10 s cb2 line: nearly all
       of the G-buffer's pass constants main-view ones (at the bind, or uploaded while the G-buffer was bound), "never
       uploaded through the hooks" 0.
     - "runtime shaders reading the previous camera": "PS/CS 0 + 0 with cb2 not named" (only vertex shaders expected; a
       shader counts as a reader only when its own reflection names cb2 cb_g_Pass, and a stripped pixel / compute shader
       reading those rows is the second figure: unknown, not a pass).
     - "MV frames" (2026-12-18, every 10 s): S's age (about 31 ms in AER) and distance (centimetres), and the odd
       upload each frame update has (one frame beside the main one, its @32 offset and pass kind).
     - "pass constants" (the 8-frame samples), "TAA settings".

### DLSS and DLAA (2026-12-18, untested)

Built, not yet deployed or tested in game ("have another task implementing DLSS, turned off by default" / "also try
implementing DLAA separate, to see which has a better effect"). See "DLSS / DLAA", "DLSS model preset" and "DLSS
jitter sign" under Stereo and image.

**DLSS in AER (2026-12-18, later; built, not yet tested in game):** "AER ignores motion vectors and same eyes seem to
have the same effect on TAA, but no effect on the hands and gun ghosting ... Can we get dlaa working in AER?"

- **What the second session's log showed (bpvr.log 22:21-22:54, the build before this one):** in normal stereo DLAA,
  Quality, Balanced and Performance ran on both eyes every frame with no failures, and **Performance now runs at its
  real size** (1920x1813 an eye, no frames refused). "TAA jitter (two views)" was Off for most of the session again,
  also while you tried the "DLSS jitter sign" choices, so the sign is still untested (with no jitter they all look the
  same). In AER (22:26-22:35) DLAA didn't run at all ("AER: not yet"): the AER picture, and the hand and gun ghosting
  you saw there, was the game's TAA. One AER frame still went through DLSS at the first switch (eye 0's DLSS, set up
  again at AER's size for it).
- **Changed:** DLSS / DLAA now runs in AER. Each eye has its own DLSS and its own history, and each AER frame goes to
  its own eye's DLSS only, never the other eye's (a frame whose eye can't be told for sure keeps the game's TAA). Which
  mode a frame belongs to is taken from the frame itself, so the switch slip above can't happen. Switching AER on or
  off starts both eyes' history again. Menus, the title and loading screens no longer go through DLSS (the left eye's
  DLSS is no longer set up again at every menu open and close). The DLSS modes lower the render size in AER too; at
  each switch they wait until both eyes have run once at the new size. The note and the 10 s log line now say which
  mode DLSS ran in, and what limits it (camera-only motion, no jitter, half-pixel jitter per eye).
- **What to expect:** with "AER: TAA ignores motion vectors" on, DLSS gets only the camera's motion, so the hands and
  gun will probably still ghost: turn it off and use "AER: motion vectors per eye" "Same eye" for them (your current
  built-in defaults already do: that row off, "Same eye, characters follow the player"). With "AER: jitter pattern" on
  the game's Halton patterns (the default "Halton 32" too) each eye samples only one half of every pixel sideways, and
  the note says "half-pixel jitter per eye"; "8 samples" or "16 samples" fix that.
- **Test** (AER; "Log frame timing" on; Log level at least "events"; the game's Anti-aliasing on, HDR off; "TAA history
  per eye" on; DLAA picked):
  1. Within about 10 s of AER starting the note should read "DLAA (AER): N / N evaluates per eye in 10 s", or the
     shorter "DLAA (AER): N / N per eye; ..." with a warning; N about 5 times the frame rate for each eye (each eye
     every other frame). "waiting for stereo gameplay" during AER gameplay means it isn't running: send bpvr.log.
  2. Hands and gun: "AER: TAA ignores motion vectors" off, "AER: motion vectors per eye" "Same eye": fast controller
     swings, gun sweeps, the gun held close to your face, DLAA against Off. Then "Same eye, characters follow the
     player" while walking and strafing, then "AER: TAA ignores motion vectors" on. Report trails, smears, doubling or
     "not always there" in each.
  3. Jitter: "AER: jitter pattern" "Halton 32" against "16 samples" and "8 samples": stand still looking at a fence or
     wires (it must not shake or crawl), then turn your head slowly past grass and trees. Report which is steadiest and
     sharpest, and whether the note's "half-pixel jitter" warning goes away with 8 / 16 samples.
  4. Switch AER off and on a few times (and, with "AER in vehicles" on, get in and out of a vehicle): a short hitch
     each time is expected; the picture must not show the other eye's image or smear for more than a moment.
  5. Open and close a menu in AER and in normal stereo: no hitch from DLSS any more.
  6. Optional: DLSS Quality and Performance in AER against DLAA and Off: frame rate and sharpness (the note adds ", c
     0.667" / ", c 0.500" once both eyes run smaller).
  7. Send bpvr.log. The useful lines: "DLSS (10 s)" ("in AER"; each eye's evaluates and "TAA lists" counts, expected all
     "before"; each eye's resets and why; each eye's "jitter x .. , y .. px" with any "kept on one side of 0" or "NOT
     MOVING"; "runs not used: flat frames ..., AER eye not recognised ..."; "evaluates two-view N, AER N; two-view <->
     AER switches N"; "AER motion: ..."), "DLSS: two-view -> AER" / "AER -> two-view", "DLSS: eye N's first AER TAA
     run", "feature made", "DLSS render scale" and "frame timing".

**First test (bpvr.log 16:05-16:15) and fix (2026-12-18, later):**

- **Worked:** DLAA, DLSS Quality and Balanced ran on both eyes every frame, with no failures (every eye's TAA list was
  the "before" kind). The game's resolution went down and came back each time. Cost at 3840x3625 an eye: Off about
  40 fps, DLAA about 33 fps (about 5.7 ms more), Quality about 41.5 fps, Balanced about 44 fps. The colour grade is the
  same in every mode.
- **Wrong:** "DLSS Performance" never ran as Performance. Its render height came out one row under NVIDIA's minimum
  (1812 of 1813), every frame was refused, and after a second it fell back to DLAA at full size under the Performance
  name. Fixed: the scale now fits the width and the height of both eyes to NVIDIA's sizes (at 3840x3625: Quality
  2560x2417, Balanced 2227x2103, Performance 1920x1813), and if frames are still refused the retry aims a pixel higher.
- **Not what it seemed:** "TAA jitter (two views)" was Off the whole session (left from the morning's test), so DLAA
  and DLSS got no jitter: Quality and Balanced had nothing to rebuild detail from, and "DLSS jitter sign" wasn't tested.
  DLSS didn't run in AER yet ("AER: not yet"), so the AER picture was the game's TAA. With DLSS on, "TAA history in
  motion" changes nothing you can see (DLSS's picture is drawn over the TAA's), and every Off stretch had 4x history:
  whether the game's TAA still needs 4x is open.
- **Not changed:** switching from Off to a mode stalls the game about 1.5 s, back to Off about 0.5 s; opening or
  closing the back menu remakes the left eye's DLSS (a short hitch).
- **Next test** (normal stereo; "Log frame timing" on; Log level at least "events"; **"TAA jitter (two views)" on "The
  game's (both eyes the same)"** unless a step says otherwise):
  1. DLSS Performance: the note should read "DLSS Performance: N / N evaluates per eye in 10 s, c 0.500". In the log:
     "DLSS render scale: DLSS Performance -- v 0.5002: eye 0 3840x3625 -> 1920x1813 ...", the 10 s lines with "render
     1920x1813 -> 3840x3625" and "render size outside DLSS's range 0", and no "runs refused" or "stopped" line.
  2. With the jitter on, steps 2 and 3 below for DLAA, Quality, Balanced and Performance against Off: is a still image
     steady (else try the jitter signs), which shimmers least on head turns, which is sharpest?
  3. Step 4 below, mostly the hands and gun: fast controller swings and gun sweeps in DLAA and Quality.
  4. The game's TAA alone (DLSS Off, VRS off), 20 s each with the dashboard closed, noting the times: "TAA history in
     motion" The game's against 4x longer with the jitter Off; then the jitter The game's against Off with 4x longer.
  5. Send bpvr.log.

- **"DLSS / DLAA"** (Rendering, Off): NVIDIA's DLSS on each eye in place of the game's TAA result. "DLAA (native)" at
  the eye's own size, or "DLSS Quality" / "Balanced" / "Performance" at a smaller internal resolution (the game's own
  dynamic resolution, held by the mod while a DLSS mode runs and given back when it stops). The game's TAA keeps
  running underneath, so Off and any failure show the game's picture as before. NVIDIA RTX only; normal stereo and the
  flat screen, not AER yet (since "DLSS in AER" above: normal stereo and AER, and no longer the flat screen); no texture
  mip bias yet (textures a little softer in the DLSS modes).
- **"DLSS model preset"** (Rendering, "DLSS's default") and **"DLSS jitter sign"** (Rendering, "Negated (expected)").
- With the row Off (the default) nothing changes: nothing of NVIDIA's is started and the hooks only check the setting.
- **nvngx_dlss.dll** (NVIDIA's DLSS runtime) goes next to dxgi.dll; `install.ps1` copies it. The DLL now also imports
  `ADVAPI32.dll` (NVIDIA's NGX library needs it).
- DLSS is a trademark of NVIDIA Corporation; this mod includes NVIDIA's DLSS runtime under the NVIDIA RTX SDK license.
- **Test** (normal stereo; "Log frame timing" on; Log level at least "events"; the game's Anti-aliasing on, HDR off):
  1. Pick "DLAA (native)". Within about 10 s the note should read "DLAA (two-view): N / N evaluates per eye in 10 s"
     ("DLAA: ..." in the first build). If it says
     "OFF: ..." or "the game's TAA lists not usable (bpvr.log)", send bpvr.log straight away: the rest can't be tested.
  2. Still image: stand still and look at distant detail (a fence, wires, a roof edge) for 10 s. It must not shake,
     crawl or shimmer in place. If it does, set "DLSS jitter sign" to "As the game's", "X negated only" and "Y negated
     only" in turn and report which one is steady.
  3. Shimmer: turn your head slowly past trees, grass, fences and wires with Off, then DLAA, then each DLSS mode.
     Report which shimmers least and which looks sharpest.
  4. Ghosting: watch a walking NPC, a passing vehicle and your own gun while you move it, in each mode against Off.
     Report trails or smears behind them.
  5. Frame rate: 30 s in one spot looking the same way per mode (Off, DLAA, DLSS Quality, Balanced, Performance).
     Compare the fps in the "frame timing" lines; ignore the hitch at each switch.
  6. In a DLSS mode, open and close a menu and watch a cutscene; then set Off. The picture must come back at its full
     sharpness (the game's own render size again).
  7. Optional, with DLAA: "DLSS model preset" K, then L and M: sharpness against cost.
  8. Send bpvr.log. The useful lines start with "DLSS" (its start or why it's off, "eye N's first TAA run", how each
     eye's TAA command list was used, "feature made", and every 10 s the "DLSS (10 s)" line with each eye's case
     counts "TAA lists: immediate a, evaluated after b, before c, not usable d": the first thing to look at), "DLSS
     render scale" (asked v, got c; "writing", "stopped", "put back"), "NGX:", "frame timing" and "TAA settings".

### Row trim, AO and sun tiles for an off-centre eye (2026-12-18, untested)

Built, not yet deployed or tested in game. See "Trim unseen rows (two views)", "Sun tiles: eye's frustum" and "AO: eye's
frustum" under Stereo and image.

- **"Trim unseen rows (two views)"** (Rendering, on): in normal stereo each eye now renders only the rows it shows. On
  a Quest 3 that is about 16% fewer pixels at the same sharpness: every row you see is the same pixel of the same
  picture as before. The HUD, world markers, ADS reticle layer and night vision lens circles are put back where they
  were (the game would otherwise centre its HUD about 13° low in the shorter picture), and variable-rate shading keeps
  its sharp centre straight ahead.
- **"Sun tiles: eye's frustum"** moved from Alternating eye (AER) to Rendering (same setting) and works in both modes:
  the trimmed views are off-centre up and down, as AER's are.
- **"AO: eye's frustum"** (Rendering, on): the game's ambient occlusion runs a copy of its shader made for the view's
  real shape, in normal stereo with the trim and in AER. Without it the AO shades as if the view were centred: a
  slight lighting error, worst on rock and ground at a low angle. Not the game's highest AO settings, which use another
  AO (the log checks that one).
- **Why the sides aren't trimmed:** the game checks what the right eye can see against the left eye's depth picture.
  A left picture cut at the left eye's own edge would no longer cover the right eye's outer band, and things there
  would vanish (seen in the 2026-11-25 tests of exact per-eye pictures).
- **Known side effects:** with the game's Vignette on, the top of each eye is a little darker (its darkening takes the
  shorter picture's centre as its own, as in AER; Vignette off avoids it). Switching between AER and normal stereo
  (also "Alternating eye in vehicles" getting in or out) or toggling the trim makes the game build a new set of render
  targets: one hitch each time.
- **Test** (normal stereo; "Log frame timing" on; Log level 2 for the sun tiles line):
  1. Frame rate: stand 30 s in one spot looking the same way with "Trim unseen rows" on, then 30 s with it off.
     Compare the fps in the "frame timing" lines (ignore the hitch at the switch).
  2. Same places, trim on and off: the compass, ammo and subtitles; a pinged marker on its spot with each eye closed in
     turn; the game's reticle when aiming down sights (straight ahead, single); the picture in your optic; the night
     vision lens circles. Report anything that moves (about 13° up or down would be the trim) or changes size, and any
     full-screen fade or damage tint that stops short of the bottom of the view.
  3. Top edge: look up and down fast, and turn: no line, band or flicker along the top edge of the view.
  4. AO: the game's Ambient occlusion on (not its highest setting). With the trim on, toggle "AO: eye's frustum" while
     looking at rock faces and ground at a low angle. With it on the shading should look as it does with the trim off.
  5. Sun tiles: in sunlight, look for a light leak or a box of small squares with the trim on; toggle "Sun tiles: eye's
     frustum".
  6. Send bpvr.log. The useful lines start with "row trim", "render size" (each eye's picture about 16% shorter than
     before: 3840x3626 instead of 3840x4320 at render scale 2.0 on a Quest 3), "variable-rate shading: surface for"
     (with VRS on: "two views, trimmed"), "sun tiles", "AO (SSBC) eye's frustum" (and "SSBN positions" if the game
     runs its highest AO), "hud per eye" and "AER markers".

### Stereo clarity: VRS foliage, TAA history, jitter (2026-12-18, untested)

Built and deployed, untested in game. Aimed at the shimmer and blocky leaves in normal stereo at render scale 2.0 (about
37 fps). See "Variable-rate shading", "TAA history in motion" and "TAA jitter (two views)" under Stereo and image.

- **"VRS: alpha-tested at full rate"** (Rendering, on): leaves, fences and other cut-out materials are drawn at full
  rate while variable-rate shading is on. Before, they became 2x2 / 4x4 blocks in the outer view that crawled with
  every head movement. This was the mod's own fault.
- **"TAA history in motion"** (Rendering, "The game's"): "2x longer" / "4x longer" make the TAA keep its history at
  higher image motion (head turns).
- **"TAA jitter (two views)"** (Rendering, "The game's"): "Eyes differ" gives each eye its own jitter pattern, "Off"
  turns the jitter off.
- **Choice rows show their note** (the rows with `<` name `>`): the dimmed note now sits between the choice and `>`.
  Before, these rows never drew it, so notes such as "AER: jitter pattern"'s "needs TAA history per eye on" were
  never seen.
- **New log lines:** the "variable-rate shading (10 s)" line now ends with the full-rate count; "TAA history in motion:
  ... made" (one per TAA shader: patched or skipped, and why); "TAA history in motion (10 s)"; "TAA jitter (two views,
  10 s)"; "TAA jitter check (10 s, ...)" (does each eye's rendered jitter match what the TAA takes out; the two eyes'
  jitter the same or not); "TAA settings (...)" (the TAA's sizes, rejection and min-live values, the dynamic
  resolution ratio).
- **Test** (normal stereo, Log level at least "events"):
  1. VRS on. Stand in ferns or tall grass and turn your head slowly. Toggle "VRS: alpha-tested at full rate": the
     blocky leaf edges at the sides should be gone with it on. Note the frame rate with it on and off.
  2. VRS off. Set "TAA history in motion" to The game's, 2x longer, 4x longer in turn, turning your head at the same
     slow speed past trees and fences. Report the shimmer, and any trails behind NPCs, vehicles or your gun.
  3. "TAA jitter (two views)": The game's, Eyes differ, Off, standing still and looking at distant detail. Report
     which looks steadiest and sharpest.
  4. Send bpvr.log. The useful lines start with "variable-rate shading (10 s)", "TAA history in motion", "TAA jitter
     (two views", "TAA jitter check" and "TAA settings".

### Clarity: vignette toggle and colour log (2026-12-17, untested)

- **"Vignette"** (left column, Game effects; on = the game's): the game tone-maps every gameplay frame with its vignette
  variant (HDRLighting_VIG), which darkens the left, right and top of each eye. Off binds the plain variant
  (HDRLighting) in its place. Both take exactly the same inputs; only the vignette lines differ. That also covers the
  colour-graded (LUT) and HDR-display variants, and the night vision lens split.
- **Colour log** (always on, read only): every 5 s bpvr.log gets the live values of the game's tone map and its sharpening
  pass when they change (at least once a minute):
  - "colour log: tone map": vignette strength, colour LUT blend, the colour controls after the tone curve (offset,
    saturation, contrast, gamma), vibrance;
  - "colour log: game sharpening": which sharpening shader runs, the saturation it applies, and its noise terms.
  
  The values are copied on the GPU as the game draws and read back a few frames later without waiting. Nothing the game
  reads is changed.
- **Test:**
  1. Play 30 s with the game's sharpening on, then 30 s with it off. Try Vignette off and on.
  2. Report whether the edges brighten with Vignette off, and send bpvr.log.
  3. The useful lines start with "vignette:" and "colour log:".

### beta 1 (2026-12-17)

Everything since the beta, in short. The dated entries below have the details.

- **Hands and the gun:** the gun no longer jumps about 1 cm as your aim crosses straight ahead (the pose was solved with
  the last frame's body turn), and the hands use the newest controller sample. Static secondary grip for gunstocks.
  The stowed primary on the stomach. Attachment grips can run actions (the scope switches the sight, the muzzle the
  suppressor). "Keep the full optic (never LOD 0)" per optic.
- **Grip slots:** any game action (weapon select, items, HUD, any action id), two rear hip slots, new defaults, one
  press does one thing. The NVG grab toggles night vision or steps the game's vision modes ("NVG grab does").
- **Manual reload:** the pulled magazine moves exactly with your hand, eases into the pouch hold once it clears the
  magwell (at the height you gripped it), a push back clicks it in while you keep the grip, and a magazine pulled just
  free reseats. The reload code was cleaned up (about 530 lines removed, behaviour unchanged).
- **Head and body:** your view and body no longer sink or rise when you look down or up (the standing height is
  measured as if looking level, and the auto estimate can't ratchet or take a held duck); one frame of head position
  lag removed ("Head: remove one frame of position lag"). Real crouch crouches the game. No auto cover. Body Follows
  and move stick dead zone improvements; custom move speeds apply as set.
- **Vehicles:** your view lines up with the seat's forward when you sit down, about 10 degrees lower than before, with
  no spin on entry. "Seat: neck animation" (0% = held) stops the driving look-around swinging your eyes.
- **VR HUD (new):** the game's prompts on the hand whose button does them, with the game's own words; the rounds on top
  of a pulled magazine; a compass watch with marker categories, a Priority target (ping, beacon, tracked objective) and
  a grip box on the watch to swipe through markers; a wrist screen with pages.
- **Conversations and cutscenes:** your view rides the scene's stand-in (the copy of your character the game animates)
  instead of your frozen body; the conversation blur (the game's bokeh depth of field) is replaced; a view steer system
  that lets the game's focus turn your view.
- **AER:** the sharp centre of variable-rate shading now sits on each eye's own axis (it cut the sharp area in half);
  the HUD sits at infinity like normal stereo, world markers are corrected per eye (on by default, untested), the ADS
  reticle layer is shifted too; "AER pair position"; three test switches for the ghosting and a census of the effects
  that use the previous frame.
- **Rendering and stability:** the coarse terrain at high render scale fixed ("Terrain tiles: keep unread requests"); a
  top-to-bottom review fixed hitches and crash risks; a SteamVR session lock so other modules' SteamVR overlays can't
  overlap our start or shutdown.

### AER HUD and world markers (2026-12-17)

Built, untested in game. See "The HUD in AER" under HUD and world markers.

- **"AER: HUD depth"** (HUD; "Infinity (as normal stereo)" by default): the AER HUD at the same depth as in normal
  stereo. "HUD distance" keeps the old AER behaviour.
- **The ADS reticle layer** (and other one-piece HUD layers) moves with the HUD in AER.
- **"AER: correct world markers per eye"** (Alternating eye (AER); on by default, untested live; turn off if markers
  look wrong in AER): world markers on their targets in each eye in AER. It is on because every step of the game's
  marker maths was checked in the decompiles; the one-eye-closed test below is the live check.
- **HUD size note:** in AER the "HUD size (centred)" row says when the size is capped.
- **New log lines:** "AER markers: widget … hooked", "AER markers (10 s): … moved …", "hud per eye: scene lay-in into the
  UI target: …", "hud per eye: AER: a non-indexed draw into the UI target shifted as a HUD layer: …", "hud per eye:
  AER eye check (5 s): …", "hud per eye: AER: only the left / right eye's HUD was shifted …", "hud scale: AER: HUD size
  capped …". The "hud per eye" 5 s line now has the left / right counts and the non-indexed layers shifted.
- **Review fixes (same day):** the game's own picture laid into the HUD texture can no longer be taken for the reticle
  layer and moved with the HUD (it is recognised first, and its texture is never registered as a reticle layer).
  "AER eye check" now compares the HUD's eye guess with the eye of the frame actually being drawn (and, for context,
  with the latest frame update's); the HUD's eye source will only be switched once the first number reads 100%. The
  "AER: jitter pattern" test switch stops writing as soon as stereo stops (menu, flat cutscene, Stereo off), so the flat
  game keeps its own anti-aliasing pattern.

**Test recipe** (about 5 minutes; Log level at least "events"):

1. AER on, HUD up. Is the compass, the ammo and the rest of the HUD at the same depth as in normal stereo (it should
   look far away, not at arm's length)? Switch "AER: HUD depth" to "HUD distance" and back to compare.
2. **Markers, one eye closed:** ping a spot about 20 m ahead and look straight at it. Close one eye, then the other:
   the marker should sit on the spot in each eye. Turn "AER: correct world markers per eye" off: it should now be off
   the spot (to the side and high), differently in each eye. Turn it back on. Also try a marker 30-40° to the side.
3. **Reticle:** aim down sights in AER: is the game's reticle single and in front of you (not doubled, not low)?
4. Switch AER off and on once with the HUD up, then play a minute.
5. Send bpvr.log. The useful lines: "AER markers", "hud per eye" (lay-in, non-indexed, eye check, only the … eye),
   "hud scale".

### AER image and temporal effects (2026-12-17)

Built, untested in game. See "Alternating-eye rendering (AER)" and "Variable-rate shading" under Stereo and image.

- **The "foveation cut" in AER was the mod's own variable-rate shading:** it was centred on the image, not on each
  eye's straight-ahead. Each eye now gets its own centre. Normal stereo is unchanged, bit for bit.
- **"AER pair position"** (Alternating eye (AER); "Own frame" by default): "Head held (body moves)" keeps the right
  eye where the left frame had your head (plus your character's own movement), so the eyes keep their real distance
  while you move your head. The log's "alternating eye pairs" lines measure it either way.
- **Three AER test switches** (all off by default): "AER: TAA ignores motion vectors", "AER: jitter pattern", "AER:
  bent-normal history off".
- **New log lines:** "temporal passes" (every 30 s: which of the game's history effects run, how often a frame), "TAA
  jitter" (the anti-aliasing's pattern and which steps each AER eye gets), "pass constants", "frame constants" and "TAA
  constants" (8-frame samples at stereo start, at each AER switch and every 60 s), "AER constants (10 s)", "AER jitter
  pattern (10 s)", "alternating eye pairs (10 s)", and the variable-rate shading surface lines now say which centre each
  surface uses.

**Test recipe** (about 10 minutes; Log level at least "events"):

1. **Foveation:** AER on, "Variable-rate shading" on. Is the sharp area now centred in each eye and as wide as in
   normal stereo? If a cut is still there, switch VRS off: if it stays, and normal stereo shows it too, it is the
   stream's own foveation (SteamVR's Steam Link "Preferred Foveated Sharpness" or Legacy quality).
2. **Pair position:** AER on, First Person Head Bone. Stand next to a wall or a door frame, turn and nod your head, then
   hold the gun close and move your head. Compare "AER pair position" Own frame and Head held (body moves). Which looks
   right?
3. **Ghosting, three places:** with AER on, go to tall grass, then inside a lit building with furniture close by, then
   to water. In each, turn your head slowly and quickly. Then flip ONE switch at a time (each back off before the next):
   "AER: TAA ignores motion vectors", "AER: jitter pattern" set to "16 samples", "AER: bent-normal history off". Report
   which one removes the ghosting (and where), or that none does.
4. Optional: the same three places for a minute in normal stereo (AER off), so the log has both modes to compare.
5. Send bpvr.log. The useful lines: "temporal passes", "TAA jitter", "pass constants", "frame constants", "TAA
   constants", "AER constants", "alternating eye pairs", "variable-rate shading".

### Head height when looking up or down (2026-12-17)

Built, untested in game. See "Head height when you look up or down" under First Person Head Bone.

- The standing height (the button, every recenter, the automatic measurement) is measured as if you looked straight
  ahead, so looking down or up no longer leaves the body and the view a few cm low. The automatic measurement takes the
  middle of your recent level, still looks instead of the highest. Review fix: it ignores looks more than 5 cm below
  the current height and moves at most 0.5 cm a second, so a held duck can't become your standing height and jump the
  view up.
- "Head: remove one frame of position lag" (on): the head, the hands on it and the view follow the newest headset
  position instead of the one from a game frame earlier. Review fix: hands not re-placed from the newest controller
  sample (the off hand with a magazine, or both with "Hands from the newest controller pose" off) no longer move with
  the head.
- "Head: slow height re-centre" (off; try 20 s): a small height offset that stays fades out; quick movement stays 1:1.
  There is deliberately no height dead zone (it would hold the view still while your head moves).
- New log lines: "head height check" (5 a second for 10 s after each recenter), "head position lag (10 s)", "head height
  re-centre", "hand rebase (10 s)", "auto standing height: down a step".

### Scene double and the conversation blur (2026-12-17)

Built, untested in game. See "Conversations" above. Review fixes built and deployed the same day.

- **Scene double:** conversations are played on a stand-in of your character; your eyes now go into its head ("Conversations:
  view from the scene double", on), with your head pieces hidden on it.
- **Review fixes:** the stand-in search runs only while it would be used, waits longer after each empty search, and scans
  all of memory at most 4 times a scene; a stand-in remade at the same address is taken; with third person on, its head
  is hidden from the first frame. Compass swipe: the first swipe from Auto goes to the marker after the one shown; the
  watch's "Priority" / "Picked" line can no longer be hidden by the arrow; the grip-box log names the real winner.
- **Conversation blur:** it is the game's bokeh depth of field; its last pass is replaced by the sharp picture while "1st
  person + scenes: depth blur" is off. The backdrop learner no longer takes the game's named shaders, and summaries name
  every pass.

### Gun timing, magwell snap, optic LOD, seat pitch (2026-12-16)
- Hands at the solve: the gun's ~1 cm jump near straight ahead fixed (the solve used the last frame's body rotation;
  the log's "solve rotation" line showed the old way up to 4.3° off, the new read 0.0°), and the hands use the newest
  controller sample (about two game frames less lag).
- Gun magazine snaps to the hand once out of the magwell (default at the grip's height).
- Optic profile: Keep the full optic (never LOD 0).
- Seat: view pitch, default -10°.
- NVG grab defaults to Cycle (new key NvgGrabDoes).
- Evening: the pulled magazine moves exactly with your hand (stretch 0, new key MagPullStretchCm), eases into the hold
  as it clears the magwell, and the doubled height of "At the grip's height" is fixed (pouch too); a click-back keeps
  the grip, and a magazine pulled just free reseats. Seat entry no longer spins. New "Seat: neck animation" (0% = the
  neck held, so the driving look-around no longer swings your eyes). NVG grab choices renamed.
- Review fixes: the census follows scan hits with page checks and slows its baselines to one per 5 min past its log
  cap; the prompt text bank cache keeps up to 128 banks, replacing one at a time.
- Choppy gun motion at 25-30 fps remains: SteamVR on the Oculus driver only corrects head rotation between game frames.
  This session's frame-rate drop came from the game's own graphics settings (raised above the mod's baseline) and the
  frames-queued setting, not from the mod. (Corrected 2026-12-19: the driver is Valve's Steam Link, `vrlink`; "oculus"
  is only its tracking-system name. See "No SteamVR Motion Smoothing" under Known issues.)

### Conversations (2026-12-16)

Built, untested in game. See "Conversations" above.

- **Conversation blur:** the backdrop skip now follows the picture that is actually shown, learns the normal passes only
  in real play, and skips a known backdrop on any screen-sized texture. One summary per conversation in the log.
- **Second body:** "Scene body census (log)" (Diagnostics) lists the bodies near you during conversations and cutscenes,
  to find the one that moves away.
- **Log labels:** the conversation head view's source now reads "the entity's own block (self node)" instead of
  "attachment node". The depth range blur scan skips its own stack and logs every 30 s window at log level 2.
- **Evening (built, untested):** scene body census v2 (a play baseline, the first census 0.3 s in, bodies within 100 m
  first, gear in one line, new / moved entities, posed skeletons of any kind, what is gone after the scene); the camera
  steer pauses in every conversation; the backdrop skip takes only colour textures as the shown picture (a
  single-channel 3840x4320 texture had been taken at 19:44); the game's HUD option rows are decoded (Always / Dynamic /
  Off, presets) and "HUD option watch (log)" names them.

### VR HUD foundation (2026-12-16 overnight)

Built and deployed 2026-12-16 03:50; untested in game. See "VR HUD" above.

- Controller-attached SteamVR panels drawn by the mod: interaction prompts above the hand whose button does them, the
  rounds on top of a pulled magazine, and a compass watch on the off-hand wrist pointing to a chosen world marker.
  World markers and the game's own HUD are untouched. On by default.
- Two adversarial reviews (panel thread and game side) found nothing critical or high. Their findings are fixed:
  the capacity call moved out of the mod's frame lock onto the game's own frame callback and is throttled to every
  0.5 s; the World count follows the magazine as it is drawn; the watch shows N without a target; the compass keeps
  256 candidates and never drops a picked target; failed marker scans back off; the VR HUD report runs after the
  frame is submitted; glyphs and the arrow are opaque; the ammo count fades out in 60 ms; failed overlay hand-overs
  are retried at most once a second instead of every loop; "Write marker list" caps its deep scan at 100 markers.

### Batch 3 (2026-12-16 overnight)

Built and deployed 2026-12-16 02:11; untested in game. An adversarial review found no critical problems; its four
medium findings and the low ones that mattered are fixed in this build.

- **Full animation for item use and interact:** using an item (LB) and interacting (loot, pick up) get the full
  animation in First Person Head Bone ("Full animation when using items" / "when interacting"), and hand the arms and
  gun to the game with a short blend ("Using items: arms to the game", "Interacting (loot, pick up): arms to the
  game", "Using items: arms blend time"). Never with a manual reload's magazine out, an attachment held, in a vehicle,
  or while a grip slot is held, unless that slot's action is an item use (Item 1-9, the item cycles, LB). No bandage
  or heal has been seen in a log yet; the action watch logs it as a NEW class the first time.
- **View steer:** one place for everything that may turn your view ("Let the game steer the view", Movement). The
  game's hold-Y focus is the first caller ("Follow the game's focus turn", "Focus: steer priority"): while it focuses,
  the game camera's turn goes into your view, and the right stick goes back to the game as itself. When two callers
  overlap, the higher priority wins and the other waits; the log names who has the view.
- **Seat zero** (First Person Head Bone): boarding makes wherever you face the seat's forward, so the view lines up
  with the vehicle instead of being 40-70 deg off ("Seat: where you face = the seat's forward", "Seat: turn the view to
  it over", 0 = at once).
- **Conversations:** the first-person head view now follows the head bone where it is, not where it was when the
  conversation started (the player is attached to a node during scenes; the mod now places the bones with it).
- **Attachment grip actions:** with "Move attachments" off, gripping an attachment's box runs its action: the scope
  switches the sight (magnifier / alternate), the muzzle switches the suppressor ("Action on grip", per attachment
  type; any grip-slot action can be chosen too). Outside the game's ADS, the mod holds LT for a moment so the game
  accepts it ("Aim briefly to switch"). A grip that the two-handed grip takes never runs an action unless "Quick tap
  inside the two-handed grip runs it" is on.
- **NVG grab:** a quick grip on the goggles toggles night vision on / off ("NVG grab", Grip Slots; or "Cycle", which
  steps the game's own off -> thermal -> night vision cycle). Holding longer falls through to the grip slot under
  your hand.
- **Grip slots:** "Cycle vision (NV / thermal)" is a new slot action (the game's vision cycle, 0x38). The old "Cycle
  vision" entry was the d-pad-right item cycle and is renamed "Cycle items (d-pad right)". One grip press now does
  one thing: an attachment drag, the magazine, the two-handed grip, an attachment action, the NVG grab and the grip
  slots take it in that order.
- **Third Person:** the action watch now runs there too, so jumps and vaults turn the head look off for their length.

### Batch 2 (2026-12-15 evening)

Built and deployed 2026-12-15 21:57; untested in game.

- **Real crouch** crouches the game, with no double crouch (Lean and positional movement).
- **Terrain:** the cause of the coarse ground in stereo found and fixed ("Terrain tiles: keep unread requests");
  "Max frames queued ahead" back to the game's own.
- **Grip slots:** game actions (weapon select, items, HUD, any action id), weapon actions on the gun hand only, two
  rear hip slots, new defaults.
- **Stowed primary on the stomach.**
- **Static secondary grip** for gunstocks.
- **Diagnostics:** the hidden head flag test (the eyes), the headgear trace, input bindings, real crouch log.

### Review fixes (2026-12-15)

A top-to-bottom review of the mod (52 findings, 51 confirmed by a second check) and a head mesh rework. Built, not
tested in game.

- **Hitches:** the world-marker HUD dumps (80-95 ms each, at the first ADS, LT, A presses and conversations) and the
  thermal shader saving (about 76 ms per shader) are off by default and written in the background when on. A reload
  watch no longer scans all game memory after weapon switches. The log is written by its own thread. Hooks are
  enabled in batches at start-up.
- **Crash risks of the same kind as the 12-14 crash** (saved game addresses used after the game rebuilt them): the aim
  interface for no recoil, the reticle textures, the fire actions, the scope glass chain, the magazine drop and the
  reload actions are each checked before use.
- **First Person Head Bone:** the head's neutral comes from the skeleton's reference pose, so the eyes are right from
  the first frame after a load or respawn, and a recenter no longer shifts them. The eye offset may need a small
  retune (the new neutral is 0-8 degrees from the old one).
- **Third Person with head look off, and flat play:** vehicle detection, the conversation camera, VR aim, no recoil
  and the optics keep running.
- **Head mesh:** the "Head" choice, "Unsure pieces", and the per-piece "Head piece" / "This piece" (see Hands and the
  gun). Eyes, '4', hair and facial hair are hidden by default in first person; "Eyes/NVG" is renamed "Eyes" (it was
  always the eyeballs).
- **Night vision:** the lens holes no longer drift to the wrong eye after many menu trips; NV and thermal shaders the
  game re-makes are still recognised; after Lens Only Thermal the scene outside the lenses is not thermal.
- **Stereo:** no recentre at every stereo start (only a new body, the first start, SteamVR reconnects, or with
  "Recenter after menus" on); the second view is checked each frame; VRS only on stereo frames; resizing the window
  works after using an optic; the dashboard tab uploads only changed images.
- **Crash log:** faults in the mod's own code are now logged ("THE MOD'S OWN CODE").
- **Conversations:** a backdrop pass is learnt only after two conversations, and "Forget the learnt backdrop passes"
  (Game effects) clears them.

### After beta (2026-12-14 evening)

Built the evening of 2026-12-14 from a play session's reports. None of it is tested in game yet.

- **Body Follows:** head turns no longer lean the body or start a follow; only movement toward you is taken out of
  the view; your left stick is never cancelled ("Follow: while you move, re-centre over"); a follow stuck at a wall
  backs off (2, 4, 8, then 15 s); in First Person Head Bone the turn stick turns about your head ("Follow: turn stick
  turns about the head") and the head is kept within the IK's reach.
- **Move stick:** "Move stick: skip the game's dead zone" (0.24) and "Move stick dead zone" (0.08) in Controls, so
  small pushes move you. Not in vehicles or menus; Lean to move alone walks as before; Body faces 3 follows what the
  game receives.
- **Custom move speeds** apply as set (they acted like their square): backward, sideways and ADS movement is faster.
- **No auto cover:** the cover state comes from the game's own table, with the old search only as a last resort that
  never gives up; the row's note shows its status; "cover watch" log lines (near cover logged, not blocked).
- **Manual reload:** a dropped or thrown magazine is back on the pouch about 0.15 s after it lands instead of 4 s; the
  magazine's mesh piece is read from the bone lists on guns where it wasn't known.
- **Rendering:** "Max frames queued ahead" ("2 frames"), for the low-detail terrain at high render scale.
- **Diagnostics:** "Log movement starts / stops (per frame)", "Refresh terrain tiles", and the "body follows",
  "frame latency" and "terrain tiles" log lines.

### beta (2026-12-14)

Everything since alpha 3, built 2026-12-13 and 2026-12-14. Not yet tested in game unless marked.

- **Built-in defaults** regenerated from `configs/beta-2026-12-14/bpvr_settings.ini` (the author's settings that day).
- **Movable attachments** (tested): grab boxes on the gun's attachment sockets; drag them to move and turn them,
  with an inline lock and reset per axis; saved per gun.
- **Dashboard:** inline LOCK / RESET buttons on value rows; Grip Slots at the top of the right column, with the gun's
  magazine and grip boxes in its selector (still per gun); "Show the magazine on the pouch".
- **AER:** the right eye of each pair reuses the pair's view rotation in First Person Head Bone too (tested: AER is
  smooth again); the HUD's size matched to normal stereo; "Wait for GPU readbacks" only in AER and capped per read
  (tested: normal stereo much more consistent without it).
- **Render scale** up to 8.0× (the GPU's 16384 px limit).
- **Cutscenes:** the Theater scene signal; the head view's 90° error fixed and its distance switch (tested).
- **World markers:** the camera steering no longer pauses for 30 s after a cutscene (tested).
- **Diagnostics:** "Log frame timing"; the SteamVR motion smoothing and compositor lines.
- **New after the beta commit** (untested): gun-hand switching through the game's shoulder side with mirrored
  controls; variable-rate shading (NVIDIA).
- **Menus and deaths** (2026-12-14, untested): the switch to the flat screen no longer renders one frame over the
  whole output (the game built ~4.9 GB of render targets for it at every menu and death); the window (TV) is black
  around the menu instead of keeping the picture from the moment the menu opened; the headset shows each frame with
  its own layout, so the switch no longer flashes the top of the left eye, or the frame from before the menu; the
  headset's screen copies only the part it shows, once per frame; settings are saved and the gun bone list written
  off the game thread (each return to stereo stalled ~160 ms), the settings file is replaced in one step (a crash
  mid-save no longer cuts it short), and "Set standing height" is no longer overridden by the automatic estimate in
  the same moment (once 103.5 cm). Two old ADS investigation logs that wrote files on the game thread are retired.
- **Camera lag** (2026-12-14, untested): in a seat the view's rotation is no longer one frame behind the vehicle;
  "Eyes lead the movement by" and the "render-time position" log replace "Eyes on the body's current position".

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
- **Cutscenes** (2026-12-14): recognised from the game's input action set (and later the Theater scenes); in stereo
  with the game camera's whole transform, or on the flat screen ("Cutscenes", Game effects).
- **Body pieces on any character** (2026-12-14, experimental): a piece whose id isn't one of the listed ones is no
  longer placed by its position among the pieces (that hid the legs on new characters). It is grouped by the bones it
  is skinned to and follows the Head, Shirt, Arms or Pants switch. Later the same day: the bones come from the piece's
  own bone list, and a piece that fits no group goes to "Other pieces", so every piece can be hidden.
- **Later on 2026-12-14:** cutscenes keep your eyes in the head while the scene camera is close (tested); the back
  menu and conversations no longer count as cutscenes; in First Person Head Bone the game camera follows your look
  (tested: world markers stay put on head turns), a seat's straight-ahead is the seat's own forward, Body Follows
  walks the body under your head, and a hand by the torso holds the chest still. Grips, grip slots, the two-hand grip
  and the magazine grab no longer lag behind the controller while moving.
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
