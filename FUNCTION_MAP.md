# Ghost Recon Breakpoint — function and address map

Static analysis of the Scylla dump `Scylla\GRB_dump.exe` in Ghidra project `Ghidra\Breakpoint.gpr`.
Every entry gives the **module offset** (`GRB.exe+X`, what Cheat Engine shows) and the **dump address**
(what Ghidra shows). Dump image base is `0x7ff6174c0000`, so dump address = `0x7ff6174c0000 + X`.

Live image base observed 2026-11-05: `0x7FF798780000` (ASLR; stays the same until reboot).
Live address = live base + X.

Status words: **confirmed** = read in decompiled code; **inferred** = deduced from behaviour or layout, not
verified live. Nothing here has been verified with a debugger yet.

---

## Binary layout

| Section | Role |
|---|---|
| `.rsrc` (`+0x1000`..`+0x4525FFF`) | Real code (names are scrambled by the protector) |
| `.xcode` | Read-only data: vtables, strings, constants |
| `.arch` | Read/write data: globals (live values captured in the dump) |
| `.idata` (389 MB, RWX) | Protector bulk |
| `.TGT1`, `.pdata` | Unwind tables (the `DATA` refs at `0x7ff637xxxxxx`) |

Protection: Denuvo / VMProtect. **No inline hooks on game code.** Prefer per-object shadow vtables,
heap/global data writes, and system-DLL hooks (dxgi). **Attaching Cheat Engine's debugger
("Find out what writes") force-closes the game** — use read-only scans and vtable identification instead.

---

## Engine conventions (Anvil)

- Z-up, Y-forward. World positions are **doubles**; most other math is float4.
- Class names are stripped (TypeInfo name field points to an empty string).
- TypeInfo: `+0x30` size, `+0x48` parent, `+0x50` type id, `+0x54/+0x56` IsA range, `+0x58` factory (in-place ctor).
- Component vtable: slot 5 (`+0x28`) GetClassInfo; slots 7/8 (`+0x38/+0x40`) QueryInterface(hash) → `this+offset`.
- Module objects: vtable slot 2 (`+0x10`) IsA(hash).
- Handles: `entity = (*(int*)(h+0xc) < 0) ? *h : 0`. Null handle sentinel: `GRB.exe+5968418` (`0x7ff61ce28418`).
- Delegate (std::function-like, 0x28 bytes): `{ object, method, adjust, manager (GRB.exe+C1B460), invoker }`.
  Invoker `GRB.exe+C3A1B0` (`FUN_7ff6180fa1b0`) calls `method(object + adjust, a, b)`.
  A ref-counted delegate handle is `{ delegate*, int refcount }` (0x10 bytes).

---

## HUD access  ← use this to read/drive the HUD

### HUD camera-info object (static global)

`GRB.exe+55BAD88` (`0x7ff61ca7ad88`), vtable `GRB.exe+4649C50`. Static address, no pointer chain.

| Field | Address | Meaning |
|---|---|---|
| `+0x08` | `GRB.exe+55BAD90` | Map/compass scale = `+0x14 / ([+0x30]+0x40 × +0x0C)` (published as HUD id `0x20`) |
| `+0x0C` | `GRB.exe+55BAD94` | Zoom/view angle (90.0), eased toward `+0x20` at rate `+0x24`; also copied to `[GRB.exe+5B5D628]+0x54` |
| `+0x10` | `GRB.exe+55BAD98` | **Compass heading**, radians −π…π (published as HUD id `0x21`) |
| `+0x14` | | 122.0 (scale numerator) |
| `+0x20` / `+0x24` | | Target zoom (90.0) / ease rate (300.0) |
| `+0x30` | | Pointer used for the scale |

- Updated every frame by **`GRB.exe+2598E80`** (`FUN_7ff619a58e80`), called from `GRB.exe+2B8C540`. It
  takes the forward row of the camera snapshot (`GRB.exe+5B5D8C0`), converts it to a heading with
  `GRB.exe+1C9190` (`FUN_7ff617689190`, direction → heading), and publishes it to the HUD data store.
  Read-only copy: writing the heading only moves the compass.
- HUD consumers reach this object through the pointer at **`GRB.exe+5B660F8`**: `GRB.exe+343E410`,
  `GRB.exe+343E570`, `GRB.exe+345AD90`, `GRB.exe+345FC50` (compass / map markers; they add `+0x10` and
  divide by `+0x0C`). `GRB.exe+25AA810` passes the object to further HUD calls.

### HUD / game data store (blackboard)

- Manager global **`GRB.exe+5B5D628`** (`0x7ff61d01d628`). `+0x78` = state (`9` skips the HUD camera update),
  `+0x54` = zoom copy. **Data store = `[[GRB.exe+5B5D628]+0x88]`** (lock-protected; `GRB.exe+3939C0`
  also returns it).
- Typed setters, all `(store, id, value*)`: `GRB.exe+20F74D0` (float), `GRB.exe+20F7350` (bool),
  `GRB.exe+20F7B50` (int), `GRB.exe+20F71D0`, `GRB.exe+2995910`.
- Known ids: `0x20` map scale, `0x21` compass heading, `0x90` tactical-map mode, `0x91` map axis value
  (action `0x194`), `0x92`, `0xc5`, `0xdc`, `0xdd`.
- Entries look like 8 bytes per id: the camera entity sits at table offset `0x138` (= id `0x27`).
  **Inferred**, not verified.
- **Store values are typed, named variable objects** (seen live in the `0x7FF4E…` mapped region). Float variable:
  vtable `GRB.exe+48E8FA8` (base `GRB.exe+48E8D88`, ctor `GRB.exe+2B9A8D0`), 0x20 bytes: `+0x08` int id,
  `+0x10` name string, `+0x18` float value. Set = slot 3 `GRB.exe+2BEEF70`, Get = slot 10 `GRB.exe+2BA1620`,
  Clone = slot 0 `GRB.exe+2B9AFE0`. The compass-heading variable was found this way (a heap scan for floats
  that change exactly with the compass); holding its value does not steer the camera — it is a copy.

---

## Camera

### Camera copies (static globals, read-only)

| What | Address | Writer |
|---|---|---|
| **Gameplay camera snapshot**, 64 bytes: position (float4) `+5B5D8A0`, right `+5B5D8B0`, forward `+5B5D8C0`, up `+5B5D8D0` | `GRB.exe+5B5D8A0` | `GRB.exe+25F28B0` (`FUN_7ff619ab28b0`) copies the camera entity's world matrix every frame. Getter `GRB.exe+256CEC0` |
| Render camera copy: right `+5A4FA80`, up `+5A4FA90`, −forward `+5A4FAA0` | `GRB.exe+5A4FA80` | `GRB.exe+6E2F50` (render code) |
| Integer world X/Y (streaming grid) | `GRB.exe+5A4F2F0` | — |
| Camera X − 128 / X + 128 (streaming window) | `GRB.exe+59925D0` / `GRB.exe+59925D8` | — |
| More camera X position copies | `GRB.exe+59A2760`, `GRB.exe+5B5D8E0` | — |
| **Player look copy**: forward float4 `GRB.exe+5B5FB00`, position float4 `GRB.exe+5B5FC40` (also copied to `GRB.exe+59A2768`), `GRB.exe+5B5F778` = aim slot `+0x140` result | `GRB.exe+5B5FB00` | `GRB.exe+28A1250` (`FUN_7ff619d61250`) copies from the local player's aim interface: slot `+0x48` (interface `+0x210`) and slot `+0x10` (interface `+0x2d0`). Forward matches the camera forward exactly |
| Copy object with no direct code refs: forward `GRB.exe+5A304E0`; right vector × 0.773 at `+5A304F0` / `+5A30500` | `GRB.exe+5A304E0` | reached through a pointer only |

**Camera entity pointer path** (the snapshot writer's own path; likely the camera entity):
base `GRB.exe+5B5D628`, offsets applied in order `0x88, 0x0, 0x138, 0x0, 0x8, 0x0` → entity pointer.
Entity `+0x20` = position (3 doubles), `+0x40` = rotation rows.

### Camera manager and camera API

| Function / global | Offset | Notes |
|---|---|---|
| Camera manager global | `GRB.exe+5A65B68` | Object vtable `GRB.exe+4691B58`, ctor `GRB.exe+1094940` (sets the global), dtor `GRB.exe+1099030`. Matrix rows at `+0x1c0`..`+0x20f`; the row at `+0x1f0` holds the live camera forward (seen in a Cheat Engine copy search). `+0x5c` current mode, `+0x60` target mode. **Live: gameplay = mode 3, Photo Mode = mode 8** (the earlier static guess "1 = gameplay, 2 = Photo Mode" was wrong). Mode 3 final camera pose: `+0x180` quaternion (4 floats), `+0x190` position (4 doubles), `+0x1B0` vertical FOV (times `[+0x70]+0x48` when `[+0x70]+0x52`), near `+0x210`, far `+0x214`. Mode 2 applies camera manager `+0x90` (+ offset `+0xB0`) to every window view; blend `+0x110` |
| GetCameraDirection | `GRB.exe+10C5700` | Switches on mode |
| GetCameraPosition | `GRB.exe+10C3A60` | |
| GetActiveCamera | `GRB.exe+10C27F0` | Returns a **render view**. Mode 1 (gameplay): **`[[GRB.exe+5A61578]+0x68]`** (via `GRB.exe+2219C0`); mode 2 (Photo Mode): camera manager `+0xE8`; modes 3–5: `+0x178` (the main output's first view); otherwise the default view at `GRB.exe+5A65B78`. Camera manager `+0x68` = main output. Component lookup by type: `GRB.exe+118FDE0` (entity vfunc `+0x178`, components array at entity `+0x90`, count `+0x9A`). No live instance of the base camera component vtable `GRB.exe+4690490` exists, so the gameplay camera uses a subclass |
| On-screen test | `GRB.exe+10CD2F0` | |
| Gameplay camera system global | `GRB.exe+5A61578` | Direction `GRB.exe+10709A0`, position `GRB.exe+1070320` |
| Camera component TypeInfo | `GRB.exe+52FC160` | Component `+0xd0` position (4 doubles), `+0xf0` quaternion (4 floats). Only engine code references it |
| **Camera component class** | vtable `GRB.exe+4690490` | ctor `GRB.exe+10487E0`, dtor `GRB.exe+1053660`, GetClassInfo (slot 5) `GRB.exe+106E5C0`. 90 slots. Find live instances by scanning for the vtable value |
| Camera view record (copy) | heap, owner vtable `GRB.exe+4B3CCF8` at −0x1EA0 | Position float3 twice, forward, orientation quaternion (bit-identical to the aim quaternion), then horizontal FOV 1.31612 rad (75.4°) and 0.79118. Owner is in a third-party library (consumer). Another copy pair belongs to engine component `GRB.exe+46A1368` (ctor `GRB.exe+115A4C0`) |
| `Ai::UpdateCamera` | `GRB.exe+10F94C0` | Called on the camera manager |
| Frame graph builder | `GRB.exe+13F0C00` | Task delegate at node `+0x1c8` |
| Camera pose setter | `GRB.exe+107EBF0` | Plus rotation setters `GRB.exe+107A030`, `GRB.exe+107B7A0` |
| Bone-driven camera behaviour | `GRB.exe+1087E80` → `GRB.exe+10889B0` | Called from an animation node (`GRB.exe+7EDA20`). **Not** the orbit camera |
| Camera feature flags | `GRB.exe+10E3C80` / `GRB.exe+10E8620` | Clear/set bits at `[GRB.exe+5A65BC0]+0x910` |
| **Per-frame camera → view apply** | `GRB.exe+10F4560` | Takes the view from GetActiveCamera, skips it if `[[view+0xA30]+0x30]+0x1B2` is set, then mode 3: SetPose from camera manager `+0x180`/`+0x190`, copies the same pose to view `+0x130`..`+0x17F`, writes vFOV `+0x44`, near/far through `GRB.exe+61E660` / `GRB.exe+4D6960`. Mode 8 (Photo Mode) goes to `GRB.exe+10CAC30`; mode 1 to `GRB.exe+1086590` |
| **Frame sync** | `GRB.exe+13F53B0` (from `GRB.exe+13BE3F0` / `GRB.exe+13BE6C0`) | Flips the double-buffer index `GRB.exe+5A6821E`, runs the deferred deletes, calls `[GRB.exe+5A68220]` vfuncs `+0x08`/`+0x10`, many subsystem updates, then **the camera → view apply**, then two static objects' virtual calls (below), and finally `GRB.exe+61A0C0(output manager)` |
| **Per-frame callback candidates (after the view pose is set)** | static objects `GRB.exe+597FB20` (ctor `GRB.exe+73A160`, vtable `GRB.exe+45EF528`) and `GRB.exe+5A50120` (vtable `GRB.exe+45EF570`) | Live: both slot `+0x10` → `GRB.exe+82460` = `xor al,al; ret` (a shared "return false" stub), so slots `+0x18`/`+0x20` never run. Replace the object's vptr, never the stub itself. Their vptr lives in RW `.arch` data. Slot `+0x10` is called every frame from the frame sync, after the camera → view apply and before `GRB.exe+61A0C0`; slots `+0x18`/`+0x20` follow only when both `+0x10` calls return true. A shadow vtable here = Denuvo-safe game-thread callback for the eye offset. Constructed lazily on the first frame |

### Photo Mode

| Item | Offset |
|---|---|
| **State-flow manager (menus)** | setup `GRB.exe+20FAC10` | Holds every StateFlow state inline. Each state: vtable, `+0x08` = manager, **`+0x50` = active** (shared Enter `GRB.exe+212D880` sets it, Exit `GRB.exe+21358E0` clears it). **StateFlowBackMenu** (vtable `GRB.exe+481E2F8`) at manager `+0x1C68`, StateFlowMercenaryBackMenu (`GRB.exe+481BDE0`) at `+0x6B70`, StateFlowPhotoMode (`GRB.exe+481F948`) at `+0x2450`. No global found for the manager: the DLL finds it by scanning for the back-menu vtable. Some back-menu tabs crash with the second view in place (`GRB.exe+2597C2`, a render-feature pass, `GRB.exe+5F5180` → `+55D920` → `+6E8360`, reading an empty per-feature resource through the scene renderer `+0x41E8`); the first-time scene-renderer setup didn't prevent it. **Global (2026-11-24): `[GRB.exe+5B54A38]` = manager + 0x30** (written by the constructor at `GRB.exe+20FACB4`, cleared by `GRB.exe+21022F0`; 375 readers), so no scan is needed. **State query** `GRB.exe+1F1C930(id)`: `[[global+8]] + id*8` → entry → `[entry]+8` = active byte. **Menu pages:** `[manager+0x208]` is a page holder (vtable `GRB.exe+4821D48`, made in manager slot 24 `GRB.exe+21646E0`; slot `+0x10` Push(id, data) → `GRB.exe+211B2F0`, slot `+0x18` Pop(id)); one page at a time at holder `+0x08`, id at page `+0x1C` (ctor `GRB.exe+21001C0`). Page ids by state (from all 103 push/pop sites, `tools/ghidra/PagePushSites.java` → `analysis/page_push_sites.txt`): 0x0F BackMenu / MercenaryBackMenu, 0x13 InBivouac, 0x17 Dialog (its sub-machine `GRB.exe+21B9A60` swaps it for 0x18), 0x32 PhotoMode, 0x01 MainMenu, 0x4C GameOver, 0xF0 PVPBackMenu, 0x09/0x0A/0x0B join session, 0x24-0x3C PvP flows; InGame / MercenaryInGame push none. UI code outside the states pushes computed ids: `GRB.exe+EECDF0`, `+F967F0`, `+1045120`, `+14357D0`, `+2595A40`, `+2596090` (shop candidate) |
| Live result (2026-11-05) | Camera manager mode 8. Same output and same single view as gameplay, `+0xE8` stays 0, so GetActiveCamera falls back to the default view = the main view. Photo Mode moves the main view's camera; it does not add or swap views |
| StateFlowPhotoMode vtable | `GRB.exe+481F948` |
| Enter / Exit / Update | `GRB.exe+2132A70` / `GRB.exe+2136940` / `GRB.exe+21B1F70` |
| Free-cam input (actions `0x1f8`–`0x1fb`) | `GRB.exe+2187010` |
| Camera SetTransform (quat at cam `+0x10`) / Move / Rotate | `GRB.exe+10F20B0` / `GRB.exe+10F6BE0` / `GRB.exe+10E31D0` |
| Controller global / settings | `GRB.exe+5B5DDF8` / `GRB.exe+5B5DE28` |

---

## Present and rendering

| Item | Offset | Notes |
|---|---|---|
| Swap chain wrapper ctor | `GRB.exe+75E920` | wrapper `+0x8` IDXGISwapChain, `+0x98` sync interval, `+0xa0` fps cap |
| Present wrapper | `GRB.exe+7694C0` | |
| **View container** (earlier mislabeled "render device") vtable / ctor | `GRB.exe+45806B8` / `GRB.exe+2ACE60` | size 0x960, dtor `GRB.exe+2B0700`. **Views array at `+0x18`, count (u16) `+0x22`**; output size floats `+0x10`/`+0x14`. Slot 4 `GRB.exe+2B4A10` and slot 5 `GRB.exe+2B4A50` pass `this` as the view set into the per-view loop (slot 5 sets the size first and runs the per-view end-of-frame `GRB.exe+618680` afterwards). Earlier slot names Present/BeginFrame/EndFrame for slots 1–3 (`GRB.exe+2B5DF0`/`+2B9B20`/`+2B9A60`) are unverified guesses |
| Per-view render loop | `GRB.exe+71CE30` | `(renderer, container)`: for each view, sets view `+0x7C` = index, skips views with zero size (`+0xCC`/`+0xD0`) or `+0x92` set; calls renderer vfuncs `+0x48`, `+0x28`, then **`+0x30(scene = view+0xA40, …)`** to draw the view, then **renderer `+0x18` after each view**. The renderer is the heap object at `[GRB.exe+5A4FE08]`, so a shadow vtable on it gives a render-thread callback before/after every view |
| **Render view object** | e.g. the main view `[[GRB.exe+5A61578]+0x68]` | No vtable. Camera pose `+0xE0`..`+0x12F` (position doubles + right/forward/up rows), matrix blocks `+0x4B0`, `+0x5A0`, `+0x790`, previous-frame copies `+0x8B0`..`+0x9EF` (saved by `GRB.exe+618680`), target `+0xA30`, scene `+0xA40`, near/far `+0x30`/`+0x34`, vertical FOV `+0x44`, frame counters `+0xADC`..`+0xAE4` (so ≥ 0xAE8 bytes). Viewport update `GRB.exe+626900` |
| Output base class | vtable `GRB.exe+45E28B8`, ctor `GRB.exe+5FF5C0`, dtor `GRB.exe+600D10` | Output rect `+0x08`..`+0x14`, views array `+0x18` (Anvil array: ptr, u32 capacity in the low 14 bits at `+0x20`, u16 count `+0x22`), scene object `+0x30` (flag bit 1 of `+0x6C` = owned). The dtor destroys its views |
| **Split-screen confirmed live (2026-11-05)** | scene mode `[[output+0x30]+0x1B4]` = 4, view `+0x10` = 4, rect width `+0xAC` = 0.5 | The engine drew the scene and the HUD only into the left half (pixel rect became 1920x2160) and left the right half frozen. The values held for 8 s |
| **Two engine views confirmed live (2026-11-05)** | `tools/ce/second_view_test.lua` | Factory view + AddView + SetCamera(main handle) + UpdateMatrices on the main output, side by side: **both halves fully rendered, each with its own HUD fitted to its half**, and it survived graphics-settings changes. Artifacts: jitter in both halves, shimmering, TAA ghosts around the character (gone with AA off), shadows popping on walls, some flicker; SSR and background fog blur suspected. The right view's pose came from a 10 ms CE timer, not frame-synced, which alone can cause jitter |
| **View pose parent** | view `+0x28` | The UpdateMatrices helper `GRB.exe+623820` copies the `+0x28` view's `+0xE0` pose block into this view each update. **Confirmed live:** with the second view's `+0x28` = main view and the CE timer stopped, both halves stay in sync and the TAA ghosting is gone. Remaining: a random light flare in/out (suspect shared auto-exposure or lens-flare state between the two views), right half slightly desaturated |
| Pose rows (live) | view `+0x100` right, `+0x110` forward, `+0x120` up | e.g. right (0.990, 0.141, 0.000), forward (−0.138, 0.972, 0.193), up (0.027, −0.191, 0.981): Z-up, right × forward = up |
| Main output view array | capacity 4 (live) | Room for a second view without reallocating |
| Per-view prepare task | `GRB.exe+785620` | Registered by `GRB.exe+78A470` from the view ctor, so every view gets it: calls `GRB.exe+4CB1F0(view+0xA40 scene renderer, 0)` each frame (environment from the camera entity). The main output's one-time call passes 1 |
| Scene renderer per-frame setup | `GRB.exe+4D7070(sceneRenderer, view)` | Scene renderer `+0x41D0` = its view. Copies the view's pose and matrices in, reads the environment from the camera entity, and sets flags at scene renderer `+0x250`: bit 0 = entity/scene condition, **bit 1 = view `+0x90` (primary)**, bit 2 = output slot 24 (`+0x7E8` == 0). Output-scene overrides: near `+0x348`/`+0x34C`, far `+0x349`/`+0x350`, **vFOV `+0x34A`/`+0x354` (writes view `+0x44`)**, then UpdateMatrices |
| Primary-flag consumer | `GRB.exe+4AD1C0` | Copies scene renderer `+0x250` bit 1; for primary views it clears bit 29 of the per-frame feature dword (`+0x84` of its work struct) and the bit feeds an exposure-style calculation (`+0x1480` × …, output scene `+0x328`/`+0x32C`/`+0x334`). Likely source of the right-half desaturation, since the second view isn't primary |
| Per-view feature resources | scene renderer `+0x41E8` | 29 features × 13 resource slots (stride 0x478). `GRB.exe+60FFC0(view, mask)` → `GRB.exe+4C3630` frees the resources of every masked feature; the renderer's own helper views use masks such as `0xFF3FFFF7`. Each view therefore owns its feature resources (history buffers etc.) |
| **Live render settings + hidden switches (2026-11-25)** | `[GRB.exe+5991C00] + 0xFD8` (getter `GRB.exe+5122D0`) | The 7th 0x2A0-byte record after the quality presets (`+0x18 + n*0x2A0`, `GRB.exe+5125A0`). Each named setting object (0x18: vtable, wide name, flag byte; made by `GRB.exe+5FD910`) applies a preset value: slot `+0x28` reads it from a preset record, slot `+0x30` writes the live record and calls its observer `(live+0x138)->vfunc +0x50(hash)`. **Screen-space reflections: enable byte `+0x1AC`** (hash `0xF5756E4C`, quality `+0x158` / `+0x15C` / `+0x18C`; apply `GRB.exe+51BDF0`) — the menu's lowest quality still has it on. **Lens flare: byte `+0x1AD`** (hash `0xDF1CC853`; apply `GRB.exe+61FBB0`), not in the menu. **Display settings** `GRB.exe+5A30808` (+8 = the block the ini loader `GRB.exe+615060` fills): DisplayWidth/Height `+0x8C`, Temporal Injection byte `+0xAC`, SharpenLevel float `+0xB4`, **UseSharpening byte `+0xBF`** (GRB.ini had it on), EnableAntiAliasing byte `+0xC0`. GRB.ini: `Documents\My Games\Ghost Recon Breakpoint\GRB.ini`. **Read back live (2026-11-25) and matching GRB.ini:** AA 0, TI 0, sharpening 1 (level 1.00), SSR 1, **lens flare 0 (already off: not the flicker)**. Forcing SSR's byte off works live. Hidden sub-blocks, each with its own observer: **global illumination** u32 `+0x110` (observer `+0x100`, hash `0xB2F1C35E`, apply `GRB.exe+61FB90`), **clouds** 8 values `+0xE0`..`+0xFC` (observer `+0xD8`, apply `GRB.exe+51B950`), **water** `+0x280`/`+0x284`/`+0x288`/byte `+0x28C` (observer `+0x278`, apply `GRB.exe+51C1B0`). Scene renderer flags `+0x250` differ between the eyes: left (primary) `C1A603E2`, right `37C903B0`. **Volumetric fog:** u32 `+0x19C` through the setter `GRB.exe+51A340(observer +0x138, value)` (rounds, clamps with a minimum, hash `0x210DD8EB`), more fog values `+0x150`, `+0x160`..`+0x168`. **Screen-space shadows:** byte `+0x1A6` (hash `0xB7FE1E0E`, apply `GRB.exe+61FBD0`); live they come out wrong in the right eye. **Supersampling** (GRB.ini, menu "resolution scale" 50-100%): display settings float `+0xB0` (ini loader store `GRB.exe+6157F3` into block `+0xA8`); the loader's other `+0xB0` store (`GRB.exe+61558B`, block-relative) is an earlier Display Settings float, probably FOV. GRB.ini quality values are indices (Anisotropy=4 = 16x). **GI flicker happens with no motion (bivouac)**: two eyes feeding one GI state |
| Graphics settings | loader `GRB.exe+5FD910`, getter `GRB.exe+610DC0` | Named settings include `AmbientOcclusion`, `ScreenSpaceReflections`, `ScreenSpaceShadows`, `MotionBlur`, `Bloom`, `VolumetricFog`, **`LensFlare`**, `LongRangeShadows`, … The getter also supplies the main output's resolution (`+0x8C`/`+0x90`) |
| Exposure / flare shaders | `UpdateExposure` compute shader registered in `GRB.exe+7911C0`; `LensFlare_*`, `LightFlare`, `LightFlareWithLUT` in `GRB.exe+79CE70` (shader table indices `0x1E9`/`0x1EA` for the light flares) | Auto exposure exists; the "light flare in / flare out" seen with two views is probably this, or the lens flare |
| **TAA with two views (2026-11-25, static)** | | Ruled out as the cause of the sideways character copies: (1) previous-frame matrices: the end-of-frame copy `GRB.exe+618680` (from container slot 5 `GRB.exe+2B4A50`) saves each view's OWN pose `+0xE0`→`+0x8B0`, `+0x4B0`→`+0x9A0`, `+0x790`→`+0x900`, `+0x5A0`→`+0x950`; (2) jitter: index from the global frame counter `[[GRB.exe+59B8318]+0xF0]+0x2C` (the output manager), same for both views, added to the projection being built inside UpdateMatrices (`GRB.exe+623F00` → helper `GRB.exe+623820` → `GRB.exe+605280`), not to the view's `+0x48`; (3) feature resources: the scene renderer ctor `GRB.exe+4A6420` allocates its own table at `[sceneRenderer+0x41E8]` (29 features × 13 slots of 0x58, resource pointer at slot `+0x00`, back-pointer at table `+0x8250`; dtor `GRB.exe+4A8600`). **Live (2026-11-25): making the right eye 2 rows shorter FIXED the ghosting**, while the per-view feature tables logged 0 shared / 0 swapped slots: the swap is in the renderer's size-keyed render-target pool. The DLL keeps the right eye 2 px shorter by default (and crops it accordingly). TAA does not remove the grass shimmer; the "Temporal injection" AA option looks worse. **Live (2026-11-25, later):** the left view's previous-frame pose at our callback is last frame's eye in every frame checked (182/182): reprojection data is right. TAA in stereo still leaves its jitter in the whole image (shake; jitter off removes it) and gives no visible AA. Jitter in pixels: `GRB.exe+611D50(view, out)` (same table and flags as `+605280`; the only other caller of the table `GRB.exe+713990`). Per-view shader constants `GRB.exe+6F0450(block, ...)`: block `+0x538` = the view (scene renderer?), jitter px at `+0x1230`, (c, 1/c) at `+0x1240` (c = `[GRB.exe+52668E8]`), size `+0x598` / `+0x59C` and derived UV terms `+0x1250..`; the DLL logs these per eye to check whether the size is the eye's (2880) or the window's (5760) |
| TAA jitter | view `+0x97` enable, `+0x95` pattern (1–8) | `GRB.exe+605280` adds the sub-pixel jitter to the projection's off-centre terms (`+0x40`/`+0x48`, or `+0x60`/`+0x68`), the same terms a per-eye asymmetric frustum needs. `GRB.exe+3407F20` clears `+0x97` around an UpdateMatrices to get an unjittered matrix |
| View ctor defaults | `GRB.exe+5FEA50` | mode `+0x10` = 2, handle `+0x18` = null handle `GRB.exe+5968418`, near `+0x30` 0.1, far `+0x34` 1200, `+0x38`/`+0x3C` 1.0, vFOV `+0x44` 0.8, rect 0,0,1,1. Allocates its **own scene renderer** `+0xA40` (0x4630 bytes, ctor `GRB.exe+4A6420`, draw-list sizes 0x6000/0x400/…), `+0xA28` (0x48E0, ctor `GRB.exe+77FB10`) and `+0xA38` (0xC0, ctor `GRB.exe+5C5D90`), so a second view culls and draws on its own |
| View type info | `GRB.exe+611C10()` returns `[GRB.exe+5151CC8]` | Pass it to the factory `GRB.exe+214140(0, 0, typeInfo)` to create a view |
| **Per-frame view matrix task** | `GRB.exe+786210` | Runs UpdateMatrices on every gathered view whose `+0xAF8` bit 0 is clear (UpdateMatrices clears that bit; SetCamera sets it). The first view with `+0x90` = 1 is treated as the primary view (camera entity, streaming) |
| View SetAspect | `GRB.exe+61F720(view, value)` | Writes `+0x3C`, calls UpdateMatrices, sets `+0xAF9` bit 0 |
| Scene renderer enable (main output only) | `GRB.exe+4CB1F0(sceneRenderer, 1)` | The main output creation calls it on its view's `+0xA40` after AddView; the render-to-texture recipe does not |
| View object size / ctor / dtor | `0xB00` / `GRB.exe+5FEA50` / `GRB.exe+602510` | Also made through the generic factory `GRB.exe+214140(0, 0, GRB.exe+611C10())` (type info: size `+0x30`, ctor `+0x58`). Owned sub-objects `+0xA28`, `+0xA38`, `+0xA40` (scene renderer). `+0x18` = ref-counted camera-entity handle (`[+0x18]+0x10` = entity), `+0x90` = primary-view flag |
| View normalized viewport | view `+0xA4` x, `+0xA8` y, `+0xAC` w, `+0xB0` h (floats, 0..1) | **Split-screen support.** Pixel → view lookup `GRB.exe+6121C0(output, px, py)`; output SetRect `GRB.exe+61F750` recomputes each view's pixel size (`+0xCC`/`+0xD0`) from its rect. (2026-12-18) The two-view row trim writes y > 0 (mode 4 leaves the rect alone; pixel rect rounded by `GRB.exe+6109C0`): see "Row trim for two-view" |
| **View viewport mode** | view `+0x10` (int) | ComputeViewport `GRB.exe+605CC0(rect, outputRect, mode)` rewrites the normalized rect from the mode: 0 = fill the output, 1/3 and 2 = fit to fixed aspect ratios (letterbox), **4 = leave the rect alone (custom)**. Run every frame by the view viewport update `GRB.exe+626900`. The UpdateMatrices helper `GRB.exe+623820` forces view `+0x10` to the output scene's mode `[[output+0x30]+0x1B4]`, then builds the **pixel rect `+0xC4` x, `+0xC8` y, `+0xCC` w, `+0xD0` h** from the normalized rect. Live (2026-11-05): writing the rect alone was undone within a frame. View `+0x28` looks like a pose-source view (its `+0xE0` pose is copied in when set) — unverified |
| View UpdateMatrices | `GRB.exe+623F00(view)` | Builds the matrices from pose `+0xE0`, near/far `+0x30`/`+0x34`, vFOV `+0x44`, viewport `+0xA4`; lock at `+0xA98`. Call after writing a pose |
| **Projection builder** | `GRB.exe+60BAE0(view, w, h, ...)` | aspect = pixel w/h x view `+0x38` (x 4:3 in mode 3). **View `+0xACC` = minimum aspect (default 16:9)**: a narrower viewport gets its vertical FOV widened to keep the 16:9 horizontal FOV (the first DLL test rendered 144 degrees for 114 asked). **View `+0x48` / `+0x4C` = off-centre x / y terms** written straight into the matrix: `(r+l)/(r-l)`, `(t+b)/(t-b)` with up-positive tangents, the form the builder uses for its own sub-window frusta (constants -2 and 0.5 confirmed in the dump). Nonzero offsets take the symmetric builder `GRB.exe+609E20` plus the offsets. The DLL uses these for exact per-eye frusta |
| **Engine window size, per frame** | `GRB.exe+2BAD80` (window output) | Reads the window rectangle through `GRB.exe+76C5F0` (import slot `GRB.exe+4526E58`, returns to `GRB.exe+76C611`) for the HWND at output `+0x7E8`; if it differs from the output size it resizes the swap chain to the display setting (`[GRB.exe+610DC0]+0x8C/+0x90`, via `GRB.exe+7718C0`), then sets the output to the window size with `GRB.exe+61F750`. So the output always follows the window. The DLL reports a scaled rectangle to that one call to render larger than the window |
| **Bone transforms** | `GRB.exe+A9FF70(pose, bone, float pos[4], float rot[4])` (world), `GRB.exe+A9FC40` (entity space) | Registered with the animation graph as `GetGlobalBoneTransform` (`GRB.exe+AE1640`), `GetEntitySpaceBoneTransform` (`GRB.exe+AE0C10`), `GetLocalBoneTransform` (`GRB.exe+AE29C0`), registry `[GRB.exe+50B6BD8]`, registration `GRB.exe+AF0AD0`. **Pose object:** world origin 3 doubles `+0x00`, rotation quaternion `+0x20`, flags `+0x9C` (bit 26 = bones already global), bones `+0x248` (count u16 `+0x252`), 0x20 bytes each: entity-space position float4 + quaternion. Animation instance → pose: `GRB.exe+AE2020` (instance `+0x08` / `+0x10` = poses). IK slot names table `GRB.exe+50BE710` (`IkConstraints`: Ik_Hips, Ik_Spine0, Ik_Spine2, **Ik_Head = slot 3**, ...). **Flags bit 26 = global pose: `A9FF70` returns the raw bone position (world), no origin added; otherwise origin + rotate(quaternion x,y,z,w at `+0x20`, bone).** Results are floats (world metres). **Live (2026-11-24): every pose in the local player's components had origin 0** (global poses): 1656 bones at `[[comp 57 (vtable GRB.exe+48DAEE0) +0xD28]+0x190]` = `[[comp 59 (GRB.exe+4967E20) +0x958]+0x190]`; 256 bones through comps 22-24 (vtable `GRB.exe+45E2BD0`) `+0xA88..+0xAA0`; another 256 bones through comps 51/52 (`GRB.exe+480E2C8` / `+4941768`) `+0x1C0..`; 25 bones at comp 5 (`GRB.exe+486B238`) `+0xB0`. A 62-bone local pose whose origin moved 0.85-1.47 m from the standing player is most likely the held weapon. The DLL now scores each candidate by its bones' world positions (a body cylinder around the player) on a background thread. **Second run:** no pose in the components 1.6 s after the load; the memory scan found a LOCAL pose (205 bones, origin exactly at the player) whose bones are **parent-relative** (heights -1.07..1.64 m; only root-level helpers such as bone 53 at 1.64 m come out right, so the eyes didn't follow the head). Local → global conversion `GRB.exe+AB9800(local, global, lod)` walks the skeleton at `[local+0x240]` (bone count u16 `+0x62`, 16-byte bone records from `+0x70` holding LOD bits and descendant counts; exact field layout not traced). **Animation instance:** `[inst+0x08]` = local pose, `[inst+0x10]` = global pose (made on demand by `GRB.exe+ACD620`), u16 `[inst+0x510]` = bone count, byte `+0x512` flags, `[inst+0]` = owner (`+0xB8` LOD bits, `+0x10`). **GetGlobalPose `GRB.exe+AE2EB0(inst)`** returns the global pose, converting only when the local pose is dirty (flags bit 27); GetLocalPose `GRB.exe+AE2020` is the reverse. The DLL finds the instance by scanning for pointers to the local pose and calls GetGlobalPose every frame. **Third run:** the origin-proximity memory scan latched onto 1403-entry blocks that weren't poses (bone values ~1e23): eyes at a hand, then off into space. **Structural chain (2026-11-25):** animation owner = `[inst+0]`; **`[owner+0x228]` = pose pool** (`GRB.exe+A81C20(pool, lodMask, alt, makeLocal)` hands out / recycles every pose of one skeleton): pool `+0x08` = skeleton (bone count u16 `+0x62`), `+0x10` = reference pose (alt: `[[pool+8]+0x38]`), `+0x18` = 16-byte entries (u16 flags, bit 15 = alt; u16 mask; pose pointer `+0x08`), count u16 `+0x22`; poses are 0x290 bytes (ctor `GRB.exe+A7D8E0(mem, skeleton, 0)`), initialised from the reference pose by `GRB.exe+A924A0`. GetGlobalPose's creation path `GRB.exe+ACD620` uses `[owner+0x1F0]` (or `[[owner+0x1E8]+0x38]`) as the reference. The DLL now goes player entity → components (≤ 2 pointers) → owner → instance (pointer scan for `[L]` = owner with `[L+8]` a local pose of that skeleton and u16 `[L+0x510]` = its bone count) → GetGlobalPose, and only uses the body test to choose among the player's own skeletons |
| View SetPose | `GRB.exe+61FBF0(view, pose)` | Copies 0x50 bytes into `+0xE0`..`+0x12F` (position 4 doubles, then 3 float4 rows) |
| View SetCamera | `GRB.exe+61FE80(view, &handle)` | Stores the entity handle at `+0x18`, takes near/far from the camera entity, sets dirty bit `+0xAF8` |
| **AddView(output, view)** | `GRB.exe+603FD0` | Sets view `+0xA30` = output, UpdateMatrices, pushes onto output `+0x18` (generic array push `GRB.exe+2097B0`), viewport update `GRB.exe+626900`, re-applies the camera handle; primary views bump output `+0x58` |
| Output manager | `[GRB.exe+59B8318]` | **CreateOutput** `GRB.exe+60C200(mgr, isWindow, w, h, fmt)` makes a `GRB.exe+45806B8` output through factory vtable `GRB.exe+45819A0`. Window outputs: array at mgr `+0x61` (count u16 `+0x6B`); off-screen outputs: mgr `+0x6D` (count u16 `+0x77`). View gather `GRB.exe+613130` collects the views of **every off-screen output** plus window outputs whose slot 8 (`+0x958`) is set, so an off-screen output with a view renders every frame |
| **Main output creation** | `GRB.exe+351CC60` | Creates the main output into **`GRB.exe+59B8340`** (size from display settings, overrides `GRB.exe+5A6ACE8`/`+5A6ACEC`), creates the view, sets an identity pose, AddView, then **SetMainOutput** `GRB.exe+10A2190(camman, output)`: camera manager `+0x68` = output, `+0x178` = its view at pixel 0,0, default view `GRB.exe+5A65B78`. Later calls re-apply the camera entity (`GRB.exe+13FCB10`) to the view at pixel 0,0 |
| Render-to-texture camera recipe | `GRB.exe+513790` (owner update `GRB.exe+521D00`) | CreateOutput(off-screen, w, h) → new scene object (0x8B0, ctor `GRB.exe+5C6690`) attached with `GRB.exe+61EB10(output, scene)` → new view → view `+0xA30` = output → UpdateMatrices → SetCamera(entity) → AddView once the output has no views. A complete engine-native "render another camera" path. Owner class not identified yet |
| Output unregister (from the dtor) | `GRB.exe+10EC060(camman, output)` | Clears the default / `+0x178` view if they belonged to the output |
| Renderer global | `GRB.exe+5A4FE08` | |
| ID3D11Device global | `GRB.exe+597F7E8` | |
| Deferred-present flag | `GRB.exe+59B8312` | |

Caller of device slot 4 not found yet.

---

## Player and entities

| Item | Offset | Notes |
|---|---|---|
| Player manager global | `GRB.exe+5B5F4E8` | vtable `GRB.exe+48A4E30`, ctor `GRB.exe+7CA1A0`. `+0x288` all players, `+0x298` local player handle, `+0x2b8` World (game clock `+0xf38`) |
| GetLocalPlayer | `GRB.exe+282F9A0` | |
| IsLocalPlayer(entity) | `GRB.exe+2849600` | Compares with player manager `+0x298` |
| GetWorldTransform(entity, out) | `GRB.exe+28FD20` | Float 4x4; row `+0x30` = translation |
| GetComponentByHash | `GRB.exe+118B840` | |
| GetComponentByType(entity, TypeInfo) | `GRB.exe+118FDE0` | |

Entity layout: `+0x10` parent, `+0x20` position (doubles), `+0x40` rotation rows, `+0x70` lock,
`+0x90` components (count `+0x9a`), `+0xa8` type descriptor.

### Character component

| Item | Offset | Notes |
|---|---|---|
| Base character vtable / ctor | `GRB.exe+49BBC00` / `GRB.exe+326B400` | Character interface at component `+0xb0`, hash `0x34d62165` (vtable `GRB.exe+49BC100`) |
| Intermediate classes | `GRB.exe+49BCBF0` (ctor `GRB.exe+326B930`) → `GRB.exe+49BDAF8` | `+49BCBF0` holds an entity-forward shot delegate at component `+0x5c0` |
| **Player character** vtable / ctor | `GRB.exe+49D4668` / `GRB.exe+32CA4C0` | Interface vtable `GRB.exe+49D4B60`; the only class implementing interface slot `+0x3b0` |
| Character QueryInterface | `GRB.exe+328E9D0` | |
| Module init | `GRB.exe+327FCF0` | Fetches ~37 modules with `GRB.exe+2955AF0(container, index)` + IsA into component `+0x3c0`..`+0x5f0` |

Modules: `0x5d` → component `+0x4c8` **fire subsystem** (IsA `0xac18d050`); `0xa5` → component `+0x5a0`
**input consumer / locomotion** (IsA `0x58bb0dfc`, vtables `GRB.exe+49C9ED8` / `GRB.exe+49CA630`);
`0xa4` → component `+0x4f0` (vtable `GRB.exe+49C97C0`).

---

## Input

| Item | Offset | Notes |
|---|---|---|
| Input manager global | `GRB.exe+5A67238` | Mouse input arrives through DirectInput 8 (`dinput8.dll`); a mouse-related value was seen live at `dinput8.dll+44300` (probably an integer counter, unverified) |
| IsActive(mgr, action) | `GRB.exe+124CA10` | |
| Value(mgr, action) | `GRB.exe+1244B30` | |
| **On-foot input handler** | `GRB.exe+353D2E0` | vtable `GRB.exe+4A2AB18`; player interface via handle at handler `+0x30`, QI `0x34d62165` |
| Input modifier | `GRB.exe+2B5DA60` | Can block fire, force aim, add forced movement |
| Interface `+0x5c8` | `GRB.exe+32C93C0` | Copies the input struct to component `+0x5a0` module `+0x90`, then calls its `+0xa0` |

Input struct (built by the on-foot handler):

| Offset | Contents |
|---|---|
| `+0x00` | Movement vector (action `0x1c`; overridden by auto-run `0x22d`) |
| `+0x10` | Action `0x1d` vector (look — **inferred**) |
| `+0x20` | Action `0x22` vector |
| `+0x54` | Fire analog (action `0x26`) |
| `+0x58` | Aim/ADS analog (action `0x25`; toggle-aim `0x22c`) |
| `+0x5c` | Action `0x21` state |
| `+0x60`..`+0x63` | Buttons `0x31`, `0x27` (fire), `0x28`, `0x29` |
| `+0x64` | Button `0x1f` |

Other handlers: tactical map / binoculars `GRB.exe+3538F30` (actions `0x193`, `0x194`, `0x254`);
grenade throw `GRB.exe+34CD890` (action `0x4f`).

---

## Firing — trigger to bullet

| Step | Offset | Notes |
|---|---|---|
| Player input entry (interface `+0x3b0`) | `GRB.exe+3333630` | Forwards the fire flag to interface `+0x3a8` |
| Fire press/release | `GRB.exe+32C9450` | Starts/stops the fire subsystem |
| Fire subsystem vtable / ctor | `GRB.exe+49CD6A0` / `GRB.exe+32CEEA0` | |
| Fire subsystem press / release | `GRB.exe+3320030` / `GRB.exe+3320A60` | Trigger-held at `+0xb9`; IsTriggerHeld slot `+0x88` = `GRB.exe+32FDFF0`; character interface `+0x3e8` getter `GRB.exe+32C7F30` |
| Fire subsystem update (slot `+0x90`) | `GRB.exe+3327000` | Ticks each weapon in `+0xa0` (count `+0xaa`) while held |
| **Weapon trigger tick** | `GRB.exe+2186EB0` | Ammo/CanFire checks, `weapon+0xf4`++, dispatch, then firing slot `+0x1a0`. Release `GRB.exe+218CB60` |
| **Shot dispatcher** | `GRB.exe+27E37C0` | Manager global `GRB.exe+5B5F6C8`. Local player → queued, drained by `GRB.exe+27FBB20`; others → immediate |
| **Shot processor** | `GRB.exe+215B7F0` | Builds shot info, calls the weapon's provider (handle at `weapon+0x238`), then firing slot `+0x1b8`, `weapon+0xf4`-- |
| Shoot (firing slot `+0x1b8`) | `GRB.exe+3698C80` | → firing state-machine event `GRB.exe+367DFD0` |
| Shoot action | `GRB.exe+3686230` | Fire-rate + ammo; repeats per pellet (shot info `+0x24`) |
| Per bullet | `GRB.exe+36859A0` | Calls `GRB.exe+3630EA0` on firing `+0x3d8`, then the emitter |
| Projectile emitter | `GRB.exe+2A17340` | Pre-check `GRB.exe+2A173F0`; network serialize `GRB.exe+2894AD0`; spawn via emitter vfunc `+0x110` |

Firing component: vtable `GRB.exe+4A3D528`, ctor `GRB.exe+36249B0`, QI `GRB.exe+364B390`
(`0xc8b69c2d` → `+0xa8` firing interface, vtable `GRB.exe+4A3D968`; `0xbfc1686e` → `+0x20`).
Firing interface slots: `+0x190` fail reason `GRB.exe+3698230`; **`+0x1a0` = barrel spin-up / trigger state,
not the shot** (`GRB.exe+3697F60`, spin update `GRB.exe+368A250`); `+0x1a8` release `GRB.exe+3698100`;
`+0x1b8` Shoot `GRB.exe+3698C80`; `+0x1c0` CanFire `GRB.exe+3697E20`; `+0x1d0` muzzle-FX visibility
`GRB.exe+36982E0` (→ `GRB.exe+366DCA0`, also `GRB.exe+366F180`). Per-frame update `GRB.exe+3691240`
(spread at `+0x700`); laser/attachment alignment `GRB.exe+3676B90`.

Weapon item fields: `+0x98` provider mode, `+0xc0` owner handle, `+0xf4` pending shots, `+0x12c` blocked,
`+0x12e` trigger held, `+0x190` firing component handle, `+0x238` current provider handle,
`+0x240` / `+0x270` / `+0x2a0` providers for modes 0 / 1 / 2.

### Shot providers (origin + direction)

| Item | Offset | Notes |
|---|---|---|
| Install custom provider (mode 3) | `GRB.exe+21977A0` | `(weapon, &handle)` |
| Reset to default (mode 0) | `GRB.exe+2197830` | |
| Select mode 1/2 / copy from weapon | `GRB.exe+2195710` / `GRB.exe+211A610` | |
| **Player shot provider** | **`GRB.exe+35472C0`** (`FUN_7ff61aa072c0`) | Normal: origin = muzzle `GRB.exe+2146B70(weapon)`, dir = normalize(aim target − origin), aim target = aim interface `+0x3a8`. Alternate branch: aim interface `+0x10` / `+0x48` |
| Player handler (owns the delegate) | vtable `GRB.exe+4A2D570`, ctor `GRB.exe+34F52E0` | delegate at handler `+0x40` (**method pointer at `+0x48`**), handle `+0x38`, aim-component handle `+0x18`, current weapon `+0x20`, controller `+0x8` (IsA `0xb8682fdb`) |
| Installs it on the weapon | `GRB.exe+3529B20` | Handler slot 10; registers `GRB.exe+3542880` to reinstall on weapon change |
| Player inventory / current weapon / weapon type | `GRB.exe+214A000` / `GRB.exe+2153240` / `GRB.exe+21529D0` | |
| Muzzle position (AI) | `GRB.exe+214BB50` | |
| AI providers | `GRB.exe+32B3060`, `GRB.exe+32AA140`, `GRB.exe+3288EC0` | In AI shooting module (ctor `GRB.exe+326E7E0`, vtable `GRB.exe+49C9910`); aim at target + random spread |
| Fire subsystem provider | `GRB.exe+3331C10` | Forwards to delegate handle at subsystem `+0x68`; installed on all weapons by `GRB.exe+32FAFE0` (handle created at `+0x70` by `GRB.exe+3303E00`) |
| Entity-forward provider | `GRB.exe+32B1710` | Shoots along the entity transform |

Open: which provider wins for the player (handler vs fire subsystem) is not confirmed.

Shot info struct:

| Offset | Contents |
|---|---|
| `+0x00` | Origin, float4 world position |
| `+0x10` | Direction, normalized float4 |
| `+0x24` | Pellet count |
| `+0x28` | Source type (int) |
| `+0x2c`..`+0x2f` | Flags |
| `+0x40` | Weapon data id |
| `+0x48` | Float (damage scale?) |
| `+0x54` / `+0x58` | Launcher parameters (weapon type `0x10`) |
| `+0x60` | Target bone position |
| `+0x70` | Target handle |
| `+0x80`..`+0x82` | Flags |
| `+0xb0` | Target handle (AI) |

Hit reaction: component ctor `GRB.exe+3625400` (vtable `GRB.exe+4A444E8`) uses animation parameters
"Impact_Bone_ID", "Impact Quaternion", "Muzzle Position", "Muzzle Quaternion".

---

## Aim

Soldier aim component: vtable `GRB.exe+4A4EB78` (derived `GRB.exe+4A523D8`, `GRB.exe+4A52750`),
ctor `GRB.exe+36A0280` (derived `GRB.exe+369B680`, `GRB.exe+369B730`), QI `GRB.exe+36C62C0`
(`0xdf715532` → `+0x20`, `0x92dd4705` → `+0x18`). **Aim interface at component `+0x20`**, vtable
`GRB.exe+4A4EEF0` / `GRB.exe+4A52AC8` (304 slots; the two differ only at `+0x3f0`). Reached from an entity
through the handle at `+0x310` of the component returned by `GRB.exe+118FDE0`.

Interface slots (offsets relative to the interface):

| Slot | Function | Meaning |
|---|---|---|
| `+0x10` | `GRB.exe+1460EA0` | Position: returns `+0x2d0` (doubles) |
| `+0x18` | `GRB.exe+1AF1480` | **Aim ray origin**: returns `+0x330` (doubles) |
| `+0x40` | `GRB.exe+36ED310` | **Aim direction** = forward of slot `+0x70` |
| `+0x48` | `GRB.exe+36ED360` | **Look direction**: float4 at `+0x210`; equals the camera forward (copied to `GRB.exe+5B5FB00`) |
| `+0x70` | `GRB.exe+36ECAC0` | **Aim rotation** = body quat `+0x730` × yaw/pitch/roll; cached at `+0x180` while dirty flag `+0x170` is clear |
| `+0xb0` | `GRB.exe+36F0F80` | Aim frame update → `GRB.exe+36AA590` writes component `+0x200`..`+0x24F` (interface `+0x1E0`..`+0x22F`, includes the look direction `+0x210`). Frame = blend (`GRB.exe+36AADB0`) of two frames built by `GRB.exe+36C5D50` from slot `+0x70` + positions; blend weight from module 12 (IsA `0xfdbb684e`) `+0x1fc` via `GRB.exe+36C4E20` |
| `+0x240` | `GRB.exe+36EB880` | GetAimAngle(axis, mask) — sums both layers via `GRB.exe+36C37A0` |
| `+0x250` / `+0x268` | `GRB.exe+36EB8E0` / `GRB.exe+36EA7D0` | Get / add position at `+0x230` (doubles) |
| `+0x260` | `GRB.exe+36EA790` | AddAimAngle(delta, axis, source, layer); sets `+0x170` |
| `+0x280` / `+0x298` | `GRB.exe+36F07E0` / `GRB.exe+36EB410` | Set / reset yaw limits |
| `+0x2b0` / `+0x2d8` | `GRB.exe+36F0510` / `GRB.exe+36EB220` | Aim at target entity / clear (AI) |
| `+0x3a8` | `GRB.exe+36EC0E0` | **Aim target point** (crosshair hit) = aim-target module `+0x30` |

Fields: `+0x4b0` angles `float[2 layers][11 sources][3 axes]` (axis 0 yaw, 1 pitch, 2 roll; source 0 main aim,
source 8 scope sway); yaw limits `+0xa4/+0xa8` (±π), pitch limits `+0xb8/+0xbc` (±π/2); body quaternion
`+0x730` (copied by `GRB.exe+36E9800` from the active behavior's `+0x88`/`+0x90` transforms); **active aim
behavior `+0x608`** (vfunc `+0x60` update, `+0x70` evaluate, `+0x88`/`+0x90` transforms; class
`GRB.exe+4A501E0` is a blend of two child behaviors at `+0x100`/`+0x108`, update `GRB.exe+36E85C0`, evaluate
`GRB.exe+36E8840` → `GRB.exe+36E4A60`); module container `+0x610`. The aim angles are relative to body facing.

**Live (2026-11-05), third-person free orbit:** `+0x180` (aim quaternion) carries the full yaw and pitch and
`+0x210` is exactly its forward vector, while the whole angle array stays 0 and the body quaternion `+0x730`
does not move. So in free look the aim quaternion is written directly (most likely from the camera), not
composed from the angles.

| Function | Offset | Notes |
|---|---|---|
| Aim component main update | `GRB.exe+36E6D70` | Runs swappable aim behaviours (vtables `GRB.exe+4A503B8`, `GRB.exe+4A501E0`) |
| Recoil | `GRB.exe+36E0620` | Curve-driven; adds into source 0 of both layers |
| Scope sway | `GRB.exe+3538D00` | AddAimAngle on source 8 |
| Aim assist / target stickiness | `GRB.exe+36E7600` | |
| Aim-target module update | `GRB.exe+36AB3C0` | Raycasts origin + dir × weapon range, writes hit (or end point) to module `+0x30`. Module vtable `GRB.exe+4A50C48`, embedded at `+0xb10` in the object built by `GRB.exe+36A1030` |
| Crosshair object picker | `GRB.exe+371E9B0` | Camera ray → interactable entity |
| Raycast query | `GRB.exe+C3B4C0` | `(query, world, &origin, &dir)` |

---

## Heap objects seen live (addresses change per run; layouts don't)

- **Camera culling frustum** (found 2026-11-05 at `1803949CDF6`…; owner class unknown, no vtable within
  0x2F0 bytes above it): camera position float3 at frustum `-0x20`, then six float4 planes
  `(outward unit normal, d)`: near (normal = −forward), left, right, top, bottom, far (normal = forward,
  ~30 km). Measured 75.4° horizontal × 47.2° vertical FOV (16:9). Floats `48, 20, 48, 4, 6` and ints `2, 2`
  sit 0x58–0x78 before the planes. Matters for stereo: culling must cover both eyes.
- **Active gameplay camera object** `[[GRB.exe+5A61578]+0x68]` is a plain camera-parameters struct with **no
  vtable** (`+0x00` = 0): `+0x18` pointer into a mapped region, **near plane `+0x30` = 0.1, far plane `+0x34` =
  30000**, `+0x38`/`+0x3C` = 1.0, `+0x40` = −5000, **vertical FOV `+0x44` = 0.8203 rad (47.0°)**. The function that
  sets the camera system global (`GRB.exe+7FBC880`) is in the protector section (virtualized). Aim activation
  `GRB.exe+36CC3C0` clears the aim angle array, resets camera system `+0x4C`, and forces camera manager target
  mode 3. Further layout (not a component-bearing entity; `+0x9A` = 0):
  position doubles at `+0xE0/+0xE8/+0xF0`, rotation rows right `+0x100`, forward `+0x110`, up `+0x120`; an exact
  second copy at `+0x130`..`+0x17F`; another copy at `+0x500`..`+0x54F` (−forward at `+0x540`); position × 10 floats
  at `+0x5E0`. No angle field in `0`..`0x600` — this is finished pose.
  Hold test (Lua timer rewriting the block): holding `+0x0E0`..`+0x12F` did not stop the camera, but the held
  pose flashed on some rendered objects in some frames, so **the renderer reads this block** (candidate for
  per-eye pose injection, written at the right point in the frame). Holding `+0x130`..`+0x17F` had no visible
  effect (likely a previous-frame copy). Neither block is where input is integrated. A diff of the camera system
  object and its 20 vtable-bearing children found no angle-like field either.
- To locate the player's aim interface live: 8-byte scan for its vtable (`GRB.exe+4A4EEF0` or
  `GRB.exe+4A52AC8` as an absolute value); the player's instance has interface `+0x214` = live forward.y.
  **Confirmed 2026-11-05:** the player uses the derived class with interface vtable `GRB.exe+4A52AC8`
  (component vtable `GRB.exe+4A52750`, ctor `GRB.exe+369B730`); 5 instances of it existed, the other 4 with the
  default look `(0,1,0)`. 160 instances used `GRB.exe+4A4EEF0` (AI). On the player's instance, interface
  `+0x210` equals the camera forward exactly, and angle slot layer 0 / source 0 (`+0x4B0`/`+0x4B4`) read 0.
  A Cheat Engine Lua `AOBScan` for the vtable bytes finds the instance without the debugger.

## Decided VR direction (2026-11-05)

- **Stereo:** call the game's own render twice per frame (AvP-style engine two-view) as the primary method;
  alternating-eye rendering (AER, MOHW-style) as the fallback.
- **First person.** Hide the character's head but keep the headgear mesh, and facial hair if possible.
- **Turning through input injection** (MOHW-style), but it must be 1:1 with the HMD so the game's real look
  direction follows the head. (On AvP, render-only head look did not trigger look-based objectives.)
- **Full-body IK** later, when the pieces exist.
- **Use the engine's own code as much as possible** (its render paths, camera, aim and input), within the
  Denuvo constraint: no inline hooks on game code; system-DLL hooks, data writes, delegate pointers and
  per-object shadow vtables only.

### Stereo routes found in the engine (2026-11-05, static only)

Live check: one output (`GRB.exe+59B8340`, 3840x2160) holding one view, the main view.

1. **Split-screen in the main output.** Create a second view, give the two views the rects (0,0,0.5,1) and
   (0.5,0,0.5,1), AddView it to the main output, SetCamera it to the same camera entity, offset its pose per
   eye and call UpdateMatrices. The engine draws both views into one target, at 1920x2160 per eye for a
   3840x2160 output. Risk: screen-space passes (TAA history, SSR, AO) may assume one view per target.
2. **Off-screen output for the second eye** (the render-to-texture recipe): its own target and history
   buffers, rendered every frame by the view gather. More memory, but the eyes don't share buffers.
3. **AER fallback:** same view object, alternate the pose per frame.

The main view's pose is written each frame by the camera → view apply `GRB.exe+10F4560`, inside the frame
sync `GRB.exe+13F53B0`. The static objects `GRB.exe+597FB20` / `GRB.exe+5A50120` are called right after it
(slot `+0x10`), so a shadow vtable there can apply eye poses (SetPose + UpdateMatrices) on the same thread
before the frame is handed to the renderer. Untested.

**DLL (2026-11-24):** `src/dll/` (dxgi.dll proxy) implements route 1 with the frame callback, SteamVR submission and the virtual pad; runs live (see `src/dll/README.md`). Live findings: 1.5x render buffer works windowed (engine window-size hook); **TAA with real eye separation shows translucent copies of the character offset sideways** (not with identical views in the CE test, so likely temporal history or reprojection shared between the two views; AA off for now); choosing Ghost War (online PvP) crashed the game with the mod installed; SteamVR raw tangents: "bottom" is the upward one. **Third test (2026-11-24):** back menus flat with no crash (state-flow back-menu flag + 1.5 s delay); black squares cover render-to-texture UI (the menu's 3D character, the brightness/gamma calibration symbols) **also in the main menu before any stereo**, so the 1.5x render buffer is the suspect (A/B with Render scale 1.00 pending); a bright/dark light flicker when moving (exposure or lens flare, see the rows above; the "Second view: primary" A/B is pending); grass shimmer with AA off; the in-game shop's UI stays in stereo (now covered by the menu-page signal, id to be confirmed); the first skeleton search ran on the game thread (~0.4 s hitches that tripped the loading detection). **Fourth test:** Render scale 1.00 did NOT remove the black boxes; they sit over 3D content composited into the UI, and a conversation shown flat was black but for its UI: the back buffer's alpha is 0 there and the SteamVR screen overlay blended by it (now `VROverlayFlags_IgnoreTextureAlpha`). Shop = page 0x18 after the vendor conversation's 0x17; conversations now stay in stereo. The game has no lens-flare or auto-exposure option. The eyes reached head height but didn't follow the head (parent-relative local pose, see the bone row).

**Status (2026-11-05):** route 1 works live with two full engine views (`tools/ce/second_view_test.lua`).
Next-session tests, all from that script's option block:
1. `PRIMARY = true`: does the right-half desaturation go away, and does the light flare change?
   (Primary views take a different exposure path in `GRB.exe+4AD1C0`.)
2. With the default options, turn the game's Lens Flare setting off. If the flare stops, it's the
   lens flare; if not, suspect auto exposure (`UpdateExposure`).
3. Single view (`stopEye()`) at the same spot: does the flare happen without the second view at all?
Then implement: DLL with a shadow vtable on `GRB.exe+597FB20` (slot `+0x10`) writing both eye poses
(SetPose + UpdateMatrices) after the camera → view apply, with the second view created by the engine
calls in the script.

## VR override points (Denuvo-safe ideas, untested)

- **Bullets:** overwrite the method pointer at player handler `+0x48` with a wrapper that calls
  `GRB.exe+35472C0`, then writes controller position/forward into shot info `+0x00` / `+0x10`.
- **Crosshair and weapon aim:** shadow vtable on the aim interface object; override slots `+0x18`, `+0x40`,
  `+0x70`, `+0x3a8` with the controller pose.
- **Camera pose readout:** `GRB.exe+5B5D8A0` (no pointer chain).
- **HUD:** compass heading `GRB.exe+55BAD98`; data store setters `GRB.exe+20F74D0` etc.

## Weapons, hands and equip actions (strings, 2026-11-17)

Used by the VR hands layer in `src/vr/` (see its README). String addresses, not code; the code behind them is untraced.

| What | Names (address of the first) |
|---|---|
| Equip input actions | `selectPrimaryWeapon` (`GRB.exe+456F9D0`), `selectSecondaryWeapon`, `selectSidearm`, `selectFragGrenades`, `selectFlashBangs`, `selectDiversionGrenades`, `selectC4`, `selectMines`, `selectFlareGun` (`GRB.exe+456FB18`); also `cycleItems`, `cycleVisionMode`, `switchMuzzle`, `switchScope`, `switchTrigger`, `switchUnderbarrel` |
| Character hand bones | `Prop_RightHand` (`GRB.exe+4931720`) / `Prop_LeftHand`, `Ik_RightHand` / `Ik_LeftHand`, `RightHand` / `LeftHand`, `RightHandEffector` / `LeftHandEffector`, finger tips and effectors, `Ik_RightWrist`, `Ik_Head` |
| Holster bone | `Holster_Chest` (`GRB.exe+4691980`) |
| **Full-body IK (anim graph)** | Slot names at `GRB.exe+50BE710` (strings `GRB.exe+458B500`): Ik_Hips 0, Ik_Spine0 1, Ik_Spine2 2, **Ik_Head 3**, Ik_LeftHip..Ik_LeftToe 4-7, Ik_LeftShoulder 8, Ik_LeftElbow 9, Ik_LeftWrist 10, **Ik_LeftHand 11**, Ik_LeftHandMiddle 12, Ik_RightHip..Ik_RightToe 13-16, Ik_RightShoulder 17, Ik_RightElbow 18, Ik_RightWrist 19, **Ik_RightHand 20**, Ik_RightHandMiddle 21. Channels `_Rot`, `_Pos`, `_ReachRot`, `_ReachPos`, `_Pull`, `_Resist`, `_EntitySpace`. `GRB.exe+30D310` registers an "IkConstraints" input block with `Ik_<slot><channel>` members for each slot the rig maps (per-rig int table, one per slot, -1 = unmapped, from `GRB.exe+36FC60(graph)`: lazily built at graph `+0x68`, table at `+0x08` (relative when bit 60 of `+0x10` is set and bit 59 clear)). Node binds `GRB.exe+342780` / `GRB.exe+342810` reserve 0x18 bytes per constraint in the instance's node memory (`param_2[9]` running offset, node `+0x58`). Driving Ik_RightHand_Pos/_Rot is the engine-native hand → controller path; the per-rig table also names the head bone exactly |
| Weapon parts / sockets | `Muzzle` (`GRB.exe+45D92EC`), `Muzzle Position`, `Muzzle Quaternion`, `Barrel`, `Magazine`, `Sight`, `Stock`, `Underbarrel`, `Preset_Weapon_L` |

## First-person leads (head / headgear / facial hair)

- Strings: `::CHR_Heads`, `::CHR_Playable_Head`, `::CHR_Civilian_Head`, `::CHR_Enemy_Head`, `::CHR_Named_Head`,
  `::ANM_Facial`, `Ik_Head`, `MotionCloth_Blend_Head`, `DS_HeadBobbingBlend`, `AnimUpdateBonesAfterCameraFacial`.
- Clothing categories next to the weapon-part names (`GRB.exe+45D9268` area): `GLOVES`, `HEADWEARS`, `SHOES`,
  `PANTS`, `VESTS` — headwear is its own item slot, so it should be a separate visual part from the head.
- Hair renders through its own shaders (`HairStrand*`, `HairScalp*`), so scalp hair and strand hair (likely facial
  hair) are separate draw paths from the head mesh.

## Open items

- Code that applies look-stick input (action `0x1d`) to the aim / camera. Not via aim slot `+0x260`; no
  gameplay code writes the main angle slots except recoil; the camera module never reads input or the aim
  interface. Next: heap scan for the camera's own yaw, identify the owning object by its vtable.
- Real orbit-camera yaw/pitch state (heap).
- Which shot provider is active for the player.
- Movement past the input struct (locomotion module at character `+0x5a0`; update `GRB.exe+327BB80`).

## Tools

Headless wrapper: `tools\ghidra\run.ps1 <Script.java> <args>` (Ghidra GUI must be closed; lists use `:`).
Scripts in `tools\ghidra\`: DecompileList, DecompileRange, VtableDump, CallTree, CallerList, CrossCalls,
GlobalRefs, NearestRefs, FieldAccess, ScalarSearch, IndirectCalls, VcallsNearGlobal, QiClasses, IsAClasses,
InputQueries, MemDump, ExportAllStrings, RawStringXrefs, PresentCandidates, EntityUsageProfile, HashNames,
NameStubs, OrphanSite, CoverageStats, SetAnalysisOptions. Outputs in `analysis\`.

## Off-centre culling trace (2026-11-25, static, in progress)

- Culling frustum per scene renderer: the scene setup `GRB.exe+4D7070` builds planes at `sr+0x1300` with
  `GRB.exe+5EAFD0(out, matrix)` from the matrix at `sr+0xBC0`. That function extracts the planes from a row-vector
  view-projection matrix (the Gribb-Hartmann method: column 3 plus or minus columns 0/1/2). `GRB.exe+4CD120` copies `sr+0x1300..` to `sr+0x1890..`
  and sets `sr+0x1820` = 1, and MainVisibilitySetup (`GRB.exe+78B950` → `GRB.exe+4DAEA0`) culls with it when
  `sr+0x250` bit 0 is set.
- `GRB.exe+606B50` (called just before) is the **shadow-cascade setup**, not the main frustum: its arguments are
  (camera entity, view, `sr+0xCC0`, `sr+0xFC0`, `sr+0x12C0`, `sr+0x260`), with per-cascade blocks of 0xC0.
- Projection builder `GRB.exe+60BAE0`: with view `+0x48`/`+0x4C` nonzero, **every** projection it builds carries
  the offsets. The plain path is symmetric `GRB.exe+609E20` with the offsets written at matrix `+0x40`/`+0x44`; the
  other paths use `GRB.exe+60A430(..., offX, offY)`. So the view's own matrices are off-centre.
- UpdateMatrices (`GRB.exe+623F00`) passes these view outputs to the helper `GRB.exe+623820`: `+0x4B0`, `+0x550`,
  `+0x5A0`, `+0x5F0`, `+0x670`, `+0x6C0`, `+0x740`, `+0x790`, `+0x7E0`, `+0x830`, `+0x400`, `+0x410`, `+0x460`,
  `+0x500`, `+0xB4`, `+0xAD0`. The helper ends by building its own frustum planes (`GRB.exe+5EAFD0`).
- A field scan of `GRB.exe+400000..+700000` found **no direct writer of `sr+0xBC0`**, so the copy is indirect.
- **UpdateMatrices helper outputs, mapped from the call's stack arguments** (helper parameter → view offset):
  - pose `+0xE0`;
  - **`+0x460` = projection**: the builder's main output, jittered afterwards when `+0x97` is set;
  - `+0x550` = its inverse;
  - `+0x790` = a copy of `+0x460` taken before the jitter;
  - `+0x740` = the builder's second projection (the forward-Z one when output scene `+0x1C5` is set, otherwise a copy
    of `+0x460`), multiplied by the view matrix afterwards;
  - `+0x4B0` = a copy of `+0x740` taken before that multiply;
  - `+0x410` = view-projection;
  - `+0x500` = camera-relative view;
  - `+0x5A0` / `+0x5F0` = inverse forms;
  - `+0xAD0` = aspect out;
  - **`[view+0xA38]` = the view's frustum planes**, built from `+0x740`.

  The view-projection blocks are 0x50 bytes: **row 3 as 4 doubles at `+0x00`, then rows 0–2 as float4 at `+0x20`**.
  The engine converts row 3 to float when it builds planes.
- **Plane block layout** (`GRB.exe+5EAFD0`): `+0x10` left (c3+c0), `+0x20` right (c3−c0), `+0x30` top (c3−c1),
  `+0x40` bottom (c3+c1), then near `+0x00` and far `+0x50`. Every normal is negated (outward) and normalised.
- **The scene setup `GRB.exe+4D7070`** builds `sr+0x1300` from `sr+0xBC0` **before** its own UpdateMatrices, which it
  calls unconditionally. Afterwards it copies `[view+0xA38]` (0xC0 bytes) to `sr+0xD0`, and the view's pose,
  projection `+0x460` and view-projection `+0x410` into the scene renderer's head (`sr+0x10`..). So `sr+0xBC0` is
  never the frame's fresh view frustum.
- **Live (2026-11-25), a diagnostic build** that logged each frustum's edges as tangents in the eye's axes, in both
  projection modes:
  - **The view's own frustum `[view+0xA38]` and `+0x740` are exact per eye**: −1.376 / 0.839 / −1.428 / 0.966 for the
    left eye in off-centre mode, matching the eye. This also confirmed the plane-to-tangent maths. The scene setup
    copies this frustum to `sr+0xD0`.
  - **`sr+0xBC0` → `sr+0x1300` (and its copy `+0x1890`, flag `+0x1820` = 1) is NOT a camera frustum.** The matrix is
    affine: its w column is (0, 0, 0, 1), so its side planes come in parallel pairs and make a box. It is the same in
    both views, the same in both projection modes, and its row 3 is roughly (−37, −2, 0.7, 1), drifting slowly. It
    is some world-space volume, and `sr+0x250` bit 0 (whether MainVisibilitySetup uses it) changes from moment to
    moment. A fix that rewrote it (kCullFix) never matched the view's matrices, wrote nothing, and was removed.
  - So the edge culling seen in off-centre mode is **not** the per-view frustum cull. Remaining suspects:
    - a consumer that rebuilds a **symmetric** frustum from vFOV `+0x44` / aspect `+0xAD0` or from P00/P11. This is
      known for the shadow-cascade fit `GRB.exe+606B50` (`tan(vFOV/2) × [view+0xAD0]`). Such a frustum spans ±1.108
      × ±1.197 around the view axis instead of −1.376..0.839 × −1.428..0.966, so it would cut each eye's outer and
      bottom bands;
    - culling done once from the **primary** (left) view and shared: off-centre, the left view no longer covers the
      right eye's outer band (0.839..1.376).
  - **Live, corrected by the user:** the culling is at the **right eye's outer edge only**, which fits the second
    suspect. (The dark border on every side that lags head turns is SteamVR reprojecting slow frames: the game runs at
    ~26 fps against a 120 Hz headset, per the frame-callback and worker counts.)
- **CPU quadtree culling (static, 2026-11-25):**
  - Tasks are registered by `GRB.exe+78A470`. QTVisualsCulling `GRB.exe+4CEC30` jumps to `GRB.exe+49FAC0(…, ctx =
    [arg+8]+0x1500, viewBit)`, and TrivialAccept `GRB.exe+4CEC50` jumps to `GRB.exe+49F040`.
  - Node test `GRB.exe+49D530`: the node's box (doubles: min `+0x10`, max `+0x30`, plane cache u16 `+0x54`) goes
    through `GRB.exe+5D3B30` → `GRB.exe+5D3B60(min, max, planes = ctx+0x70, 6, cache)`.
  - The scene renderer's main volume `sr+0x1500` is filled by `GRB.exe+4CBCC0`: planes `+0x1570` copied from
    `sr+0xD0` (the view's own exact frustum), camera position `+0x1540`, LOD factor `+0x1528` = tan(vFOV/2) × …
    The extra volume `sr+0x1820` is filled by `GRB.exe+4CD120` from `sr+0x1300`.
  - So CPU frustum culling is exact per eye.
- **GPU culling shaders.** They are exports of `shadercontainer_engine_win64_f.dll` (`sg_<name>_cs` = pointer to the
  DXBC, `g_<name>_cs_size`), registered by `GRB.exe+79CE70`. `tools/shaders/dump_shaders.ps1` extracts them and
  disassembles them with fxc (output in `analysis/shaders/`).
  - Shaders: ClusterCulling, ClusteredInstanceCulling, IndexedInstanceCulling, and NoOcclusion variants of each;
    GPUGrassClipmapCulling.
  - Constants, `cb_g_MiscCulling` (cb8): ViewerPosition, ViewerDirection, **FrustumPlanes[16] + FrustumPlaneCount**,
    MinTriangleArea, **CullingFlags (bit 2 = Hi-Z occlusion test on)**, OcclusionCullingZOffset.
  - Constants, `cb_g_HZB` (cb7): **m_ViewProjection**, m_Viewport, m_MinMipLevel, cascade scale and offset (4 each),
    m_HalfPixel, m_ZScaleBias. Texture `g_HZBTexture` (t4).
  - **The Hi-Z test projects the box's 8 corners with m_ViewProjection and CLAMPS the NDC box to ±0.999.** A box
    outside the Hi-Z buffer's own view is therefore compared with the edge texels, and culled if those are nearer.
    That is harmless when the Hi-Z buffer belongs to the same view (the frustum test removed the box first). If the
    right view is tested against the **left (primary) view's Hi-Z**, everything in the right eye's outer band falls
    off the left buffer's right edge: the culling seen live. In centred mode the left view spans ±1.376 and covers
    it.
  - The Hi-Z shaders (HZB, HZBDepthOnly, HZBDepthOut, DownScale, HZBCompute, HZBComputeShadow) are in the same
    container. Primary views clear bit 29 of the per-frame feature dword (`GRB.exe+4AD1C0`), a candidate for "build
    its own Hi-Z".
  - **Live (2026-11-25): making the second view primary changed nothing.**
  - **DLL:** `kProjectionMode` works per axis (0 centred; 1 exact up/down only; 2 exact on both axes). Up/down the
    two eyes are identical, so mode 1 keeps the vertical saving without the Hi-Z gap. Ways to get exact left/right
    back:
    - the right view's Hi-Z test off (CullingFlags bit 2, CPU writer not found yet);
    - the right view getting its own Hi-Z;
    - the left view also covering the right eye's outer band.
  - **Live, the three modes (2026-11-25):**
    - mode 0: no artifacts;
    - mode 1: a slight lighting artifact, the same in both eyes;
    - mode 2: artifacts mostly in the right eye, barely in the left, and rock textures look **flipped** between the
      eyes (the pattern runs up-left in one eye, up-right in the other).

    Reading: the engine has passes that assume a **centred** projection (mode 1, the same error in both eyes) and
    passes where the right view uses **the left view's** projection data (mode 2: the eyes' horizontal shifts are
    opposite, so the error mirrors, and it lands on the right eye). The Hi-Z test is one of the latter. Suspect for
    both: the NVIDIA HBAO+ ambient occlusion (`GFSDK_SSAO_D3D11.win64.dll` in the game folder), which takes one
    projection matrix. Untested.
  - **Also live:** a horizontal band of darker, more detailed ground shading (the user thinks it is shading, not a
    colour change). Its top is about halfway up in mode 0 and about 2/3 up in modes 1–2; its bottom is about 25% up
    from the bottom of each eye. **It is ambient occlusion: the band goes away with AO off in the game's menu.**
    **AO off also removes mode 2's lighting artifact.**
  - **The game's AO is its own SSBC (screen-space bent cones)**, compute shaders `SSBC_ComputeAO` /
    `SSBC_DeinterleaveAO_*` in the shader container. HBAO+ is not referenced by GRB.exe's strings.
    - `cb_g_SSBC`: ViewMatrix, **ProjAspectRatio (float2), ProjFoVScale (float2)**, TextureSizeRcp, HorizonBias,
      Intensity, **CloseRangeScale / CloseRangeFadeStart / CloseRangeFadeRange**, CameraFar.
    - It rebuilds view positions from a field-of-view scale and aspect only, with **no off-centre term**, so it is
      wrong under any shifted frustum. A vertical shift gives the same error in both eyes (mode 1); the bent-cone
      directions plausibly explain the mirrored "flipped texture" look on rock in mode 2.
    - The close-range fade is the likely source of the band's lower edge near the player.
    - It also reads the per-frame `cb_g_Frame` (main camera position, sun-shadow cascades, GI volumes) and the
      per-pass `cb_g_Pass` (eye position, reverse-projection matrices, view / projection / previous view-projection).
  - **Conclusion:** off-centre modes 1 and 2 need the game's AO off. Mode 2 still has the Hi-Z culling of the right
    eye's outer band.
  - **The band, more (live):**
    - the AO darkening shows on the ground only at medium/high AO; at the top three AO settings it affects foliage
      and static meshes only;
    - **terrain displacement follows the same band with AO off**: displaced, more detailed ground from about 25% up
      to the band's top, flatter ground below it. So the band is the terrain displacement range, and AO only darkened
      its bumps.
    - ~~Likely the game's displacement fade near the camera / player~~. **Live: the band follows the game camera**
      (it moved when the camera orbited up and down with the head still), so the terrain detail and displacement are
      prepared from the game camera's frustum (47° tall, 16:9), not from our eyes. The in-game FOV slider is a
      third-person modifier on that camera.
- **Game camera FOV path:**
  - camera manager `[GRB.exe+5A65B68]`: vertical FOV `+0x1B0` (the ctor `GRB.exe+1094940` sets 1.57);
  - the camera → view apply `GRB.exe+10F4560`, gameplay mode 3, writes the main view `+0x44` = `cm+0x1B0` ×
    `[cm+0x70]+0x48` (when `cm+0x150` and `[cm+0x70]+0x52` are set). `[cm+0x70]+0x4C` feeds `[cm+0x10]+0x24`/`+0x44`;
  - the pose comes from `cm+0x180` (quaternion) and `+0x190` (position doubles), near/far from `+0x210`/`+0x214`.
  - **DLL `kWideGameCamera`** (on by default) keeps the applied FOV ≥ the headset's vertical FOV + 15° (125° on
    Quest 3, capped at 150°). It writes `cm+0x1B0`, and falls back to the multiplier if 30 applied frames come out
    short; checked against the main view's `+0x44` before the eyes overwrite it. The game's values are restored when
    stereo stops.
  - **Live (2026-11-25):**
    - the game rewrites `cm+0x1B0` (50°) before every apply, so the field write never lands;
    - the multiplier works: applied 125°;
    - **the band did not change**, so it isn't driven by the main view's FOV. The setting is now off by default (ini
      key renamed WidenGameCamera so old saves don't keep it on).
  - **The orbit test can't separate frustum from distance:** our eyes sit at the third-person camera (the skeleton
    isn't found yet), so raising the camera moved our eye as well. The likely reading is now a distance band around
    the camera: the displacement / AO near fade (SSBC CloseRangeFade*) and far fade. A head-pitch-only test settles
    it.
- **AO in mode 2, live (screenshot):** a rock face seen at about 60° or more looks different per eye. One eye shows
  displacement-like shading at an angle, the other a flatter shading at another angle. Head-on it matches. AO off
  removes it. This fits SSBC rebuilding view positions without the off-centre term: the eyes' opposite horizontal
  shifts shear the reconstruction in opposite directions, worst at grazing angles.

## TAA object and per-eye history (2026-11-25, static; DLL built, not yet run)

- **TAA is one post-process effect object**:
  - class vtable `GRB.exe+4A57D78` (10 slots), size 0x560;
  - made in `GRB.exe+36F5640`, the post-process owner's ctor (owner vtable `GRB.exe+4A57B40`, 0x228 bytes, made
    by `GRB.exe+370C450`, reached only through a pointer table), and kept at owner `+0x20`;
  - embedded helper objects at `+0x2E0` (vtable `GRB.exe+4A57D70`, data `+0x310`) and `+0x470` (vtable
    `GRB.exe+45E1108`, data `+0x4A0`).
- **Slots:**
  - 2 = enabled check `GRB.exe+3713280`;
  - 3 = run `GRB.exe+36FB850`, which calls the TAA proper `GRB.exe+3708F10` for modes 1–2 (FXAA path
    `GRB.exe+371A290` otherwise), then saves the view's pose (`view+0xE0`) as the previous camera at `+0x1F0`;
  - 6 / 7 = input / output setters (`+0x90 + i*8` / `+0x110 + i*8`);
  - 8 = per-view setup `GRB.exe+3716630`: mode `+0x190` from the AA setting (`[GRB.exe+5ad0dc0()]+0xC4`), and sets
    view `+0x97` / `+0x95` (jitter on / pattern from `[ctx+0x110 getter]+0x994`);
  - 9 = history check `GRB.exe+37193B0`: (re)makes four textures "TemporalAAColorAccumulation0/1" and
    "TemporalAAColorAccumulationAlpha0/1" at `+0x270` / `+0x280` / `+0x290` / `+0x2A0` whenever the target size
    differs, and sets the reset flag `+0x19C`.
- **Per-frame state is one block, `+0x190`..`+0x2E0`:** mode, `+0x194`/`+0x198`, reset flag `+0x19C`, size terms
  `+0x1A0`..`+0x1EF`, previous camera `+0x1F0`..`+0x26F`, history handles `+0x270`..`+0x2AF`, ping-pong index
  `+0x2D0` (flipped by every run; the run reads `+0x278`/`+0x298` + (idx^1)*0x10 and writes idx).
- **The render context** passed to slots 3 / 8 / 9 has getters: `+0x100` = the view, `+0x110` = AA settings
  (`+0x980..+0x9AC`), `+0xA8` / `+0xB0` = target width / height.
- **Why stereo TAA failed (reading):** one object serves both views. Each eye reprojected with the other eye's
  previous camera and read the other eye's history (the sideways ghost). Making the right eye 2 rows shorter made
  slot 9 remake the history and set the reset flag on every view, so there was never any history: no AA, jitter
  visible, matching what was seen live.
- **The TAA shader** (`TemporalAA_*_ps`, shader container): `cb_g_TemporalAA_Constants` (cb5) = ReprojectionMatrix,
  IsolationVars, FullResSize(Inv), LowResSize(Inv), **SubPixelJitter**, RejectionAvoidanceMax, NoiseOffsetScale,
  MinLiveColor near/far, MaxViewDepthParams, Hdr*, NoMotionVector.
  - It works in target pixels (`SV_Position × FullResSizeInv`).
  - Far pixels: it rebuilds NDC from UV and depth, and applies ReprojectionMatrix.
  - Near pixels: it uses the motion texture (t14).
  - (Corrected 2026-12-18, see "Stereo clarity" at the end: the plain-matrix path is only the sky; every other pixel takes
    the t14 velocity when it is non-zero, else the camera reprojection at the closest-depth texel.)
  - History t18 / t23 is sampled at UV + motion, then colour-box clipped.
- **DLL `taa.cpp` (kTaaPerEyeHistory, on):**
  - at stereo start, a background scan of committed RW private memory finds the TAA object(s), checked by the
    vtable and both embedded vtables;
  - it points each one at a shadow vtable (a data pointer only);
  - slots 3 / 8 / 9 first swap in the calling view's own copy of `+0x190..+0x2E0`;
  - a new view starts with empty handles and the reset flag, so slot 9 makes its own textures; a copy unused for
    more than 0.5 s comes back with the reset flag;
  - it logs objects found, runs, swaps and views served every 10 s.
- **Removed:** the obsolete test setting kTaaOwnPrevious.
- **Live (2026-11-25): per-eye TAA history WORKS.** AA works, and the 2-row-shorter right eye (now off by default)
  and the jitter workaround are no longer needed. Left over: an artifact while the **head** turns, growing with
  turn speed, but not when walking through the world.
- **The TAA reprojection is built from the view, not from the TAA object** (`GRB.exe+370E4B0`, called by the TAA
  run with the render pass):
  - pass `+0x38` = the view;
  - previous pose `view+0x8B0` (through `GRB.exe+6BF420`) → matrix;
  - previous projection `view+0x900` with the jitter applied by `GRB.exe+605280`;
  - × the current inverse `view+0x5F0`;
  - size from `[pass+8]+0x598/+0x59C`.

  The object's `+0x1F0` (the pose saved by the run) is not used here. `GRB.exe+4B1130` converts a 0x50 pose block to
  a double 4×4 (rows 0–2 the float rows, row 3 the doubles).
- **Head-turn-only suspect:** something built against the game camera rather than the eye. The likeliest is the
  per-object motion vectors (used for near pixels and the character), whose previous view-projection would describe
  a camera that doesn't turn with the head. Untested.

## Alternating-eye rendering, first draft (2026-11-25; DLL built, not yet run)

- `kAlternatingEye` (dashboard "Alternating-eye rendering", off by default). Both engine views stay, and each frame
  one gets the render loop's **skip flag `view+0x92`** (`GRB.exe+71CE30`). Each eye keeps its own scene renderer and
  its per-eye TAA state (taa.cpp swaps by view).
- **Pairs:** SteamVR on Steam Link uses eye 0's submitted pose for both eyes (MOHW, live).
  - The left frame samples the head (rotation including the game's yaw, positional offset, the stamp pose).
  - The right frame reuses it; the anchor position stays current.
  - The stamp carries `eye` (0/1) and `pairId`.
  - `vr::PublishEyes` (Present thread) copies each frame's fresh half of the back buffer into a pair texture, and
    publishes the pair as a normal side-by-side frame when the right eye of the same pair arrives. It logs "pairs
    published / right eyes without their left" every 10 s.
- **Previous-frame data:** on a right frame the main view gets the left eye's last state back (both pose blocks,
  FOV, aspect scale, off-centre terms), since the camera apply overwrote it. The engine's end-of-frame copy
  (`GRB.exe+618680`) therefore keeps the pose the left eye actually rendered. The right view isn't touched on left
  frames.
- **Assumptions to check live:**
  - which half of the back buffer is fresh at a Present follows the stamp lag (kRenderPoseLagFrames, default 1); a
    wrong lag would publish stale halves;
  - skipping the primary (main) view every other frame may starve per-frame shared passes;
  - each eye's TAA now sees only every other jitter index.
- The skip flags are cleared when the mode is switched off and at teardown (the main view must never stay skipped).
- **Live (2026-11-25), first run:** AER "works fantastically" by the user's account, with occasional graphic
  glitches all around while walking; a ghosted shader after switching AER on went away on a stereo restart.
  - **Callbacks: ~99/s in AER against ~40/s in normal stereo**, so each eye updates at ~49 Hz; 490–500 pairs per
    10 s, 0 broken.
  - **But the TAA ran only ~49 times/s with 0 swaps:** in AER only ONE eye's frames run TAA, and the other eye has
    no TAA (the user: the shimmer looks exactly like before the fix). Which eye and why is open; the new diagnostics
    count the TAA's slot 2 ("enabled") per eye.
- **TAA head-turn shimmer, the user's answers:** it is the shimmery jitter (not sideways copies), worst on distant
  foliage (the depth-reprojected path), and NOT from stick turns. Reading: the render thread's TAA reprojects with
  the live view (`+0x5F0` current inverse, `+0x8B0` previous pose, `+0x900` previous projection), which may already
  hold the next frame's eye.
  - **DLL `kTaaRenderedPoses`** (dashboard "TAA: rendered poses", on): the callback records each view's `+0xE0` /
    `+0x5F0` / `+0x790` after UpdateMatrices.
  - Around each TAA run (slot 3), the scene renderer's copy of the rendered pose (`sr+0x50` rows, `sr+0x80`
    position floats) is compared with the live current and previous pose.
  - On a mismatch the matching records are written in for the run and put back afterwards if unchanged.
  - Logged per eye every 10 s ("TAA left/right eye in 10 s"): slot 2 enabled / not, runs, live = rendered counts,
    fixes. "Widen the game camera" left the dashboard (the column was full; the code stays, off).
- **Live (2026-11-25), per-eye TAA counts:**
  - **Normal stereo:** both eyes run TAA every frame (slot 2 is called twice per run). The live current and previous
    poses matched the rendered frame (scene renderer copy) in 100% of runs, so **the head-turn shimmer is not a
    stale-pose race**; the "rendered poses" fix never engaged and was removed. The user still sees the shimmer, a
    little less with the AO / settings changes, on distant foliage under head motion only. Likely ordinary TAA
    history clipping under constant small motion on alpha-tested foliage. Possible knobs: the TAA settings struct
    the run reads (`FUN_7ff617aa82f0` lookup: `+0x30`/`+0x34`/`+0x38`/`+0x3C`/`+0x86` → MinLiveColor near/far and
    distances in the constants at TAA object `+0x4A0`), or more resolution.
  - **AER: on right frames (main view skipped) the TAA isn't called at all for the right view** (slot 2: 0 calls).
    The right eye gets no TAA, which likely weakens fusion (the user: less sense of depth in AER). AER also shows
    meshes vanishing for a frame now and then; suspect per-frame work tied to the main / primary view (Hi-Z, the
    post-process chain).
- **Volumetric fog "follows the head"** (user, 2026-11-25). The per-FRAME constants `cb_g_Frame` (shared by all
  views) hold the fog volume mapping (VolumeInvTransZ / VolumeTexScale / VolumeTexBias), m_MainCameraPosition, the
  sun-shadow cascades and the GI volumes. A fog volume built for one camera and mapped onto our screen would follow
  the head. The terrain / AO band also follows the head and was unaffected by the main view's FOV. Lead: per-frame
  data built from the camera manager's own FOV (`cm+0x1B0`, 50°, which the game rewrites before every apply), not
  from the views.
- **AER second draft (2026-11-25, built, not yet run): MOHW-style single view.**
  - The main view renders EVERY frame, alternately as the left and the right eye (frustum + pose), always in its
    own left half. The second view is always skipped (`+0x92` = 1). TAA, Hi-Z and the post chain therefore always
    run for the view that renders.
  - `AerPreviousFrame`: after UpdateMatrices, the main view's previous blocks (`+0x8B0`/`+0x9A0`/`+0x900`/`+0x950`)
    get the same eye's last render (two frames back), and this frame's `+0xE0`/`+0x4B0`/`+0x790`/`+0x5A0` are kept
    for that eye's next render.
  - `taa::SetAlternating(main, eye)`: the TAA key for the main view's right-eye frames is `main ^ 1`, so each eye has
    its own history.
  - The stamp's `sourceHalf` = 0, and `PublishEyes` copies the left half into the eye's half of the pair texture;
    `rightHeight` = 1.
  - The user's other notes: the dark band can't be reproduced at medium AO (dropped); the third-person FOV slider at
    100 changed nothing for the fog or band (set back to 0); TAA tuning is wanted before more resolution.
- **AER second draft, live (2026-11-25):** ~78 fps with TAA in both eyes (390 runs per eye per 10 s); no more
  see-through-map disappearances. But:
  - meshes **flickered constantly**;
  - mode 0 showed TAA **ghosting**;
  - mode 2 showed none, looked slightly sharper, and had no visible edge culling in AER (normal stereo still has it).
  - Reading: overriding the main view's previous blocks for the whole frame broke the game's occlusion, which
    reprojects the last frame's depth (the other eye's) with them; hence the flicker. The TAA ghosting / rejection
    means it was blending the other eye's data, whose projection is close in mode 0 and far off in mode 2.
- **AER third draft (built, not yet run):**
  - the previous blocks stay the game's for the whole frame;
  - the TAA run alone gets the eye's own previous render (`+0x8B0` pose, `+0x900` projection), plus this frame's
    `+0x5F0` if the view already holds the next frame, all put back afterwards;
  - a frame's eye is read from the scene renderer's copy of the rendered position (`sr+0x80`) against per-eye
    records from the callback (`taa::NoteAerFrame`), so it doesn't depend on timing;
  - logged: "TAA alternating eye in 10 s" (eye agreement, next-frame overlap, patches).
  - Expected leftover: the motion vectors are still relative to the other eye's last frame, so near objects may
    ghost in mode 0 (mode 2 rejects them instead).
- **AER third draft, live (2026-11-25): TAA solved for mode 2.** Zero shimmer, zero ghosting, meshes rendered
  cleanly. Modes 0 and 1 are heavily ghosted (the whole scene looks blurred). **Mesh pop-in unchanged**, so the
  previous blocks were not its cause.
  - Pop-in suspects with one view alternating eyes: (a) the GPU occlusion test, whose Hi-Z always comes from the
    other eye; (b) per-view visibility / fade-in state, which in mode 2 flips at each eye's outer frustum edge every
    frame; (c) LOD hysteresis.
  - The culling constants' CPU writer (`cb_g_MiscCulling`: FrustumPlaneCount `+0x120`, MinTriangleArea `+0x124`,
    CullingFlags `+0x128` with bit 2 = Hi-Z test, OcclusionCullingZOffset `+0x12C`) is not identified yet: about 40
    functions in `GRB.exe+340000..+940000` write those offsets (`analysis/cull_consts.txt`).
- **Repository (2026-11-25):** source, tools, third_party and this file moved to `C:\Dev\VR Mod\Breakpoint\Files`
  (git, staged, not committed). The Ghidra project and backups, Scylla, and `analysis\` stay in
  `C:\Dev\VR Mod\Breakpoint`. Scripts write to `analysis\` by absolute path; usage comments point at `Files\`.

## GPU occlusion switch and draw walker (2026-11-25, branch gpu-occlusion-and-draw-walker; built, not yet run)

- **AER pop-in, refined (user):** cave-wall rocks, cliffs, ferns and vines on and around the terrain pop, even up
  close, the same in every projection mode. The motorcycle and car don't, and neither does grass. That points at
  the GPU-culled static prop batches and their Hi-Z test: in AER the previous frame's depth is always the other
  eye's. (A per-eye engine-state swap was tried on branch `aer-per-eye-engine-state`: worse, see its notes.)
- **The culling shader table:**
  - `GRB.exe+79CE70` fills a 0x10B8-byte pointer array at `[shaderManager+0x44]` (accessor `GRB.exe+7911B0` =
    `array + idx*8`; the manager comes through `GRB.exe+708AF0` from `GRB.exe+770E40`).
  - Compute shader objects: 0x38 bytes, vtable `GRB.exe+4580680`, `+0x08` the ID3D11ComputeShader (device `+0x58`
    vfunc `+0x90`), `+0x10` the bytecode pointer (the container is unloaded afterwards), `+0x18` the bytecode size.
    Init: `GRB.exe+2AD1D0`.
  - Each occlusion slot and its no-occlusion twin (index → bytecode size):

    | Occlusion version | No-occlusion version |
    | --- | --- |
    | ClusterCulling 0x25 → 12688 | ClusterCullingNoOcclusion 0x26 → 9744 |
    | ClusterCullingNoTriangleCulling 0x28 → 8236 | ClusterCullingNoOcclusionNoTriangleCulling 0x27 → 5252 |
    | ClusteredInstanceCulling 0x2B → 9548 | ClusteredInstanceCullingNoOcclusion 0x2D → 6220 |
    | ClusteredInstanceCullingNoClusters 0x2C → 8568 | ClusteredInstanceCullingNoOcclusionNoClusters 0x2E → 5276 |
    | IndexedInstanceCulling 0xE8 → 6644 | IndexedInstanceCullingNoOcclusion 0xE9 → 3776 |

- **`cull.cpp` (kGpuOcclusion, dashboard "GPU occlusion culling", on = the game's):**
  - when it's turned off, a background scan finds the table: compute-shader objects by vtable and the
    ClusteredInstanceCulling size, then the slot pointing at one, checked by all ten sizes;
  - while stereo runs, each occlusion slot then points at its twin (data only), and the game's pointers go back
    when stereo stops or the setting is on again;
  - logged as "GPU occlusion switch". Open: whether the engine reads the table at dispatch time or caches it.
- **`drawwalk.cpp` (dashboard "Draw walker", right column):**
  - MinHook on the D3D11 context methods (DrawIndexed, Draw, DrawIndexedInstanced, DrawInstanced, DrawAuto, both
    Indirect draws, Dispatch, DispatchIndirect, ExecuteCommandList), found on the dummy device;
  - every call on the game's immediate context is a numbered unit, from 0 each frame (Present closes the frame);
  - modes: 0 off, 1 hide N, 2 hide N and after, 3 hide before N, with N = hundreds × 100 + ones;
  - the log describes unit N when the selection changes, and the frame's totals by type every 10 s (plus
    deferred-context draws, if d3d11 shares that code).
- **Live (2026-11-25), first walk (AER on, mode 2):**
  - the switch found the shader table (16.8 s scan) and swapped the five slots; it was re-applied at each stereo
    start and on toggling. **With occlusion off the bushes and rocks still flicker in AER**, so either occlusion
    isn't the cause or the engine doesn't read the table when it culls (check: does two-view mode 2's right-eye edge
    culling go away?);
  - all 10 walker hooks installed; d3d11 gives deferred contexts their own code, so they were not counted;
  - **a frame is ~227 units:** 67 command-list replays, 78 dispatches (most 1×1×1 or 1×32×1), ~13–17 DrawIndexed,
    ~51–63 Draw, 2 DrawIndexedInstanced, 1 DrawIndexedInstancedIndirect, 5 DrawInstancedIndirect. The scene is
    recorded on worker threads' deferred contexts and replayed;
  - **unit 35 (a replay) holds some of the flickering bushes; unit 41 some of the rocks.**
- **Walker level 2 (built, not yet installed):** the deferred contexts' draws and FinishCommandList are hooked too;
  each recorded list is tied to its recording context and its draw breakdown. When unit N is a replay, its context
  becomes the target, and "Inside N's list" (0 off, 1 hide M, 2 M and after; M = hundreds × 100 + ones) hides draws
  by number within each list that context records. The log names the context, how many lists it records a frame,
  and draw M.
- **Live (2026-11-25), inside-list walk: jittered.** Unit 35's list was recorded by a different worker context
  almost every frame (#8, #5, #3, #7, #9, #4, #2, #6). The game distributes its lists over **10 deferred contexts** in a
  varying order, so "draw M of the recording context's lists" hit a random list each frame. About 375k deferred draws
  per second (roughly 4,000 per frame at ~90 fps).
- **The draws inside the lists are mostly `DrawIndexedInstancedIndirect`** reading one shared args buffer at per-batch
  offsets (+0, +100, +120, +160 … +10200, all multiples of 20), plus some `DrawIndexedInstanced` (e.g. 6 indices × 128
  instances, 2520 × 40, 924 × 15), `DrawIndexed`, `Draw` and `Dispatch` (16×16, 9×1, 4×4). GPU-driven batches: args
  offset / 20 is a per-batch slot, the same every frame whichever thread records it.
- **Slot walker (replaces inside-list):** "Indirect slot mode" (0 off, 1 hide B, 2 B and after, 3 before B), and B
  = hundreds × 100 + ones. It hides `DrawIndexedInstancedIndirect` (slot = offset / 20) and `DrawInstancedIndirect`
  (slot = offset / 16) on every context, independently of the unit walker. It logs how many draws used slot B last
  frame, their args buffers, and the highest slot seen.
- **AER pop-in, re-read (user, 2026-11-26):** the meshes vanish straight ahead, and from BOTH eyes. In AER each eye
  gets a new image every other frame, so a mesh missing in both eyes was missing for at least a whole pair (two
  frames); per-eye-frame causes (occlusion from the other eye's depth, our TAA / pair steps) don't fit. AER-only
  differences that could last that long:
  (1) the frame rate (~99 fps against ~40 in two-view stereo; frame-paced engine work: streaming, LOD fades,
      spread-out world updates, GPU batch rebuilds);
  (2) the main view swinging an IPD sideways every frame (anything that estimates camera motion sees ~6 m/s of
      shake);
  (3) the second view skipped every frame.
- **Isolation tests (dashboard right column, "AER tests"):**
  - "Same eye twice" (kAerTestSameEye): the left eye's frustum and position on both frames of a pair; no swing,
    everything else AER;
  - "Second view renders" (kAerTestSecondView): the second view isn't skipped and renders the right eye every frame
    as in two-view stereo, while the main view still alternates;
  - with the game's own fps cap at ~40 in AER (no build needed): the frame-rate test.
- **Live results (2026-11-26):**
  - **Frame cap** (the game's own FpsLimit): no pop-in at 70 fps or below; at 80 none at first, then some; at 90 it is
    everywhere; at 120 less than at 90. The log agrees with the caps (70 = 350 pairs per 10 s, 80 = 399).
  - **"Same eye twice": no difference.** The sideways swing (2) is not the cause.
  - **"Second view renders": fixes it, even uncapped. Confounded:** rendering the second view costs about what
    two-view stereo does. At the 70 cap the log went from 350 pairs per 10 s to 339, 263 and 286 (about 53 to 60 fps;
    frame callbacks 605 and 528 per 10 s). The test puts the game under the ~70 fps threshold whatever the cap, so it
    does not separate (1) from (3).
  - **Reading:** the frame rate is the one variable that predicts the pop-in. Two-view stereo never runs above about
    40 to 50 fps, so "regular stereo doesn't have it" is confounded the same way.
    90 being worse than 120 hints at a fixed-time delay beating against the frame period: something finishes some
    milliseconds after it is asked for, and is used 1 frame later at one rate and 2 frames later at another. Not tested.
  - **Waterfall:** at the 70 cap a waterfall's shader didn't load, sometimes in one eye only (in AER each eye is a
    different frame, so it was missing on some frames). Turning "Second view renders" on fixed it, and it stayed fixed
    after turning it off. Something the second view asked for (streaming, a shader compile) loaded and stayed.
  - **Next tests that separate the causes:**
    (a) stereo off (flat on the headset screen), uncapped or at 90, in the same spot: if the game pops by itself above
        ~80 fps, it is the engine at high frame rates and the cap is the fix;
    (b) AER uncapped with the second view posed every frame but still skipped: does the skipped view's stale camera
        feed something shared (streaming, LOD, batch slots)?
    (c) the driver's low-latency mode (fewer frames queued), uncapped: does the CPU-GPU queue depth matter?
- **Best visuals so far (user, 2026-11-26):** AER + projection mode 2 + per-eye TAA history + the 70 fps cap, with the
  game settings and mod overrides saved in `configs/best-visuals-2026-11-26/` (README there). The game had reverted
  GRB.ini twice by then; the `BOOT` marker next to GRB.ini is a suspect (README).
- **Test (b) built (2026-11-26): "Second view posed (skipped)"** (kAerTestPoseSecondView, AER tests group). In AER the
  second view gets the right eye's frustum and pose every frame (the same writes as two-view stereo, then the shared
  UpdateMatrices) but keeps its skip flag. Same frame rate as plain AER, so unlike "Second view renders" it isn't
  confounded. "Second view renders" implies it.
- **Test (c) built (2026-11-26): "Queue one frame (low latency)"** (kAerTestFrameLatency1, AER tests group). It sets
  DXGI maximum frame latency 1 on the game's device (`IDXGIDevice1::SetMaximumFrameLatency`, hooks.cpp; the default is
  3), the D3D11 side of the driver's low-latency mode. The PC has neither the NVIDIA Control Panel nor the NVIDIA App.
  It is applied on change and checked every ~600 frames; turning it off restores the game's value. Each change is logged.
- **Live results, tests (a) to (c) (2026-11-26, log 10:53 to 11:01):**
  - (c) frame latency: **a no-op.** The game already runs with DXGI maximum frame latency 1: it read 1 when the
    toggle went on, so nothing was set, and "off" logged "1 -> 1". The CPU never queues more than one frame. The
    toggle is removed.
  - (b) "Second view posed (skipped)": no difference, uncapped or at 90. The skipped view's stale camera isn't it.
    The windows were short (about 4 s at 10:57:13 and 1 s at 11:00:26), but the pop-in is "everywhere" at 90+.
  - (a) stereo off: no pop-in, **but flat ran at about 66 fps** (10:59:11 to 10:59:21: 660 frame callbacks). Flat
    renders the full 5760x3240 buffer; one AER frame is half of it (AER ran at ~93 to 108 fps in the same session).
    So (a) is under the ~70 fps threshold too. It needs repeating with flat above ~90 fps (the game's resolution scale
    lowered for the test).
  - Every "fix" so far (cap at 70 or below, second view rendering, flat) also put the game under ~70 fps. Every test at
    the same high frame rate (same eye, posed second view, GPU occlusion off, frame latency) changed nothing.
  - Also in that log: AA off 10:57:49 to 10:58:03, TAA per-eye history off 10:59:40 to 10:59:59, and volumetric fog
    off 10:57:47 to 11:00:11, all in AER at ~100 fps. Pop-in not reported for those windows.
- **Shadow square (user, 2026-11-26):** with AO off, a square in the upper part of the RIGHT eye had no shadows; with
  AO on, light leak. Suspects: something fitted to a centred frustum (shadow cascades, a froxel / tile grid), or
  data built on the left-eye frame and reused on the right-eye frame (a pass updated every other frame). Not yet
  narrowed down.
- **AA off / TAA per-eye history off at ~100 fps (10:57 and 10:59 windows above): no change** (user). The TAA hooks
  are not the cause.
- **Resolution / AO tests (2026-11-26, log 11:15 to 11:21; RenderScale 1.0 and GameSupersampling 1.0, so a 3840x2160
  buffer).** The log has no record of the game's AO and resolution-scale settings. Segments are matched to the user's
  descriptions by order; fps = frame callbacks less the menu time (menus run at ~59 fps):
  - two-view stereo, game resolution scale 50%: **~90 to 97 fps, no pop-in** (11:18:38 to 11:18:54);
  - AER at 50%, AO off: **~150 to 160 fps, no pop-in** (11:19:03 to 11:19:35);
  - AER at 100%, AO off: **~127 to 130 fps** (601 to 650 pairs per 10 s), **a little** pop-in (11:19:49 to 11:20:31);
  - AER at 100%, AO very high: **~90 fps (11:17:19, 449 pairs per 10 s) or ~118 fps (11:20:49, 6 s)**, pop-in as
    bad as before.
  - **Reading: frame rate alone is ruled out.** AER at ~150 fps and two-view at ~90 fps were both clean. Pop-in
    needs AER plus GPU load and/or AO. AO very high against AO off changed the pop-in far more than its ~5 to 25% fps
    cost: AO matters beyond load. The frame-cap results fit GPU headroom: the 70 cap left ~30%, 80 was borderline,
    90 left none.
  - **AO very high, 100%, AER uncapped is now a reliable repro.** Next: (1) cap just under the uncapped rate (GPU
    headroom at a high fps): GPU saturation or AO itself? (2) record the TV mirror (both eyes of each pair) during the
    repro and step through it: are the meshes missing in the rendered images, or only in the headset (presentation)?
- **User corrections (2026-11-26):** the TV mirror showed the same pop-in during play, so **the meshes are missing in
  the rendered frames**, not in the trip to the headset. The cap-just-under test was already done: at the 70 cap
  (headroom) none, 80 some, 90 lots, all with AO on. So headroom removes it even with AO on.
- **Frame stats (drawwalk.cpp, always on, a line every 10 s), built:**
  - draws executed per frame (each replay's recorded draws plus the immediate draws, dispatches apart):
    min / median / max;
  - one-frame dips against the same eye's neighbours (N-2, N+2) of 3% and 15% or more, and the worst one;
  - command-list replays per frame, and replays not matched to a recording;
  - how long the real Present blocked (hooks.cpp; the game runs at frame latency 1, so waiting there = GPU-bound),
    median / 90% / max, frames over 1 ms and over 4 ms.
  Reading: dips during the pop-in mean whole batches were dropped on the CPU. No dips means every draw was submitted
  and the GPU drew nothing for some: instance counts from GPU culling, or instance data overwritten.
- **Frame stats live (2026-11-26 20:46 session; AER, AO very high, render scale 1.00, 3840x2160 output):**

  | Run | Window | fps | Draws a frame (min / median / max) | One-frame dips per 10 s (>= 3%) | Worst |
  |---|---|---|---|---|---|
  | AER uncapped (repro) | 20:49:07 to 20:50:04 | ~120 (1184 to 1222 frames per 10 s) | ~5000 / ~5500 / ~6200 | **24 to 45** (none >= 15%) | 93 to 96% |
  | AER capped 70 | 20:50:31 to 20:51:17 | 70 (700 per 10 s) | ~5150 / ~5450 / ~5900 | **0** | 97 to 98% |

  - Replays are a steady 69 a frame in both, all matched to a recording, so the dips are draws missing INSIDE the
    lists: **the CPU recorded fewer batches on single frames** (about 150 to 400 of ~5500). The capped run's
    same-eye neighbours are 29 ms apart against 17 ms uncapped, so natural change would give it more dips, not fewer.
  - GPU occlusion (cull.cpp) works on instance counts inside a submitted draw, never on the draw count, which fits
    the shader-swap test changing nothing.
  - **Present never waited in game:** 0.1 ms median uncapped (only the main menu, ~180 fps, waited ~3.7 ms). The game
    syncs with the GPU elsewhere, or was CPU-bound at 120. Present time dropped as the GPU measure.
  - **VRAM budget (user's question):** unlikely. VRAM use is the same at the 70 cap (clean) as uncapped (pops), and
    two-view stereo (clean) uses at least as much. A streaming budget evicts meshes for many frames, not one.
- **Dip forensics, built (drawwalk.cpp):**
  - each frame keeps its indirect draws' batch keys (args buffer 0-6 in the order first seen, slot = the slot
    walker's B) and each replay's draw count in order;
  - the first 4 dips of each 10 s get a `frame stats: DIP:` line: the dip's eye, the same-eye and other-eye
    neighbours' draws, the batches both same-eye neighbours drew and the dip didn't (as slot runs `buffer:first-last
    (draws)`, `p` = DrawInstancedIndirect), batches neither neighbour drew, the replays that came up short (position,
    recording context, draws against the neighbours), the GPU's lag and the frame time;
  - a `frame stats (GPU):` line every 10 s: frame time median / 90% / max; how many frames the GPU was still behind
    when the CPU closed each frame (an event query at each frame's end), for all frames and for the dip frames; this
    process's VRAM and shared memory against Windows' budget (IDXGIAdapter3::QueryVideoMemoryInfo);
  - dips are counted on left- and right-eye frames (hooks.cpp passes the frame's stamp eye).
  - Next: with the slot runs, hide one with the slot walker (mode 1) at the pop-in spot. If it is a popping rock or
    fern, the CPU drops those batches. The dips' eye and the GPU lag at the dips then say what the drop follows.
- **Dip forensics live (2026-11-26 21:10 session, AO very high, render scale 1.00):**

  | Window | What ran | fps | Dips per 10 s | GPU 1 frame behind |
  |---|---|---|---|---|
  | 21:12:03 to 21:12:53 | AER, 70 cap, mode 2 | 70 | 0 to 6 | 0 frames |
  | 21:13:43 | AER uncapped, mode 2 | ~107 | 59 | 45 of 1073 |
  | 21:13:53 to 21:14:03 | second view rendering (AER test) | ~68 | 0 to 8 | 184 to 217 of ~680 |
  | 21:14:23 to 21:14:43 | AER uncapped, mode 2 then 1 | ~112 to 127 | 43 to 47 | 0 to 7 |
  | 21:14:53 to 21:15:03 | AER uncapped, modes 1 and 0 | ~121 | 67, 48 | 0 to 1 |

  - **VRAM is ruled out:** 5.5 to 7.6 GB used of a 22.8 GB budget throughout, shared memory 0.2 GB.
  - **The GPU isn't behind at the dips:** every dip frame had "0 frames behind". Uncapped AER the GPU finishes
    each frame before the CPU closes the next one, so GPU saturation isn't the direct trigger.
  - **Dips are on both eyes about equally** (for example 19 left / 24 right, 31 / 36).
  - **The missing batches are the tail of one replay.** Its indirect slots run 0..count-1 in order, and the dip
    frame's copy stops early: `#16 (context #7) 959 vs 1598 / 1336` drew slots 0 to 958 (the missing run is
    `0:959-1335 (377)`); `#15 (context #3) 1363 vs 1580 / 1399` gives `0:1356-1391`; `#16 (context #3) 544 vs
    684 / 692` gives `0:544-679`. Replays #15 to #20 come up short most often (#19 / #20 lose about 100 draws in
    most dips). Separately, #43 / #44 (or #44 / #45, about 140 draws each, not indirect) come up completely
    empty in many dips, together.
  - **Reading:** the CPU recorded a short list, a prefix of the usual batches. That looks like a recording job
    reading a batch count that wasn't complete yet (culling still appending), or a time budget. Both are CPU timing,
    which fits "higher fps = more dips" with the GPU keeping up.
  - The second-view test's no-pop-in ran at ~68 fps, i.e. like the 70 cap. Its ghosting (parts of the screen
    following the view) is likely the shared TAA history; not pursued.
  - Modes 0 and 1: about as many dips (48, 67) as mode 2; the user saw less pop-in in mode 0, and both blur
    foliage heavily.
- **Shadow square (user, 2026-11-26), parked:** a square without shadows (AO off) or with light leak (AO on),
  upper right in both eyes. It moves partly with the head, goes away when looking far left, and seems tied to
  particular meshes in view. Mode 2 only (not in 0 / 1); still there with volumetric fog off (user's impression).
- **Built: each recording's targets and timing (drawwalk.cpp).** OMSetRenderTargets(AndUnorderedAccessViews) are
  hooked on the deferred contexts to note each recording's first targets: RT count, RT 0 size and format, and depth
  size and format. Each recording's first call and FinishCommandList are timed in ms from the frame's start (the
  previous Present).
  - DIP lines give the short replays' targets and recording times against the neighbours'.
  - A `LIST MAP` every 2 minutes gives one line per replay: context, draws, slot range, targets, recording times,
    replay time.
  - Reading: a short list recorded earlier than its neighbours means it started before its batch list was
    complete (a race). The same timing means the batch list itself was cut (a budget or culling).
- **List map live (2026-11-26 21:32 session, AER uncapped ~118 fps, mode 2, AO very high).** One AER eye frame,
  69 replays, recorded on 10 worker contexts. Formats: f40 D32_FLOAT, f20 D32_FLOAT_S8X24, f29 R8G8B8A8_SRGB,
  f55 D16.

  | Replays | Targets | What it likely is |
  |---|---|---|
  | #0 to #7 | none, empty | start-of-frame lists, one per worker context |
  | #8 | depth 256x128 f40, ~340 indirect | low-res occluder depth (occlusion culling) |
  | #10, #11 | depth 128x128 f55, 512x512 f40 | small depth passes |
  | #13, #14 | depth 1920x2160 | depth prepass |
  | **#15 to #21** | **6 targets 1920x2160 f29 + depth** | **G-buffer**: #15 to #18 and #21 indirect (slots 0..count-1), #19 / #20 direct (~350 to 460) |
  | #22 to #27 | depth 1920x2160 | more depth-only (alpha-tested?) |
  | #33 to #35 | depth 64x64 first, 12 to 14 target sets | shadow passes |
  | #43 to #46 | depth 256x256 (when not empty) | small shadow / local light |
  | #58 to #65 | none, empty, at ~6.6 ms | next frame's start-of-frame lists, before this Present |
  | #66 | depth 256x128 f40, ~400 indirect | **next frame's occluder depth**, before this Present |

  - Recording runs ~1.3 to 3.5 ms after the previous Present; each list is replayed right after it finishes (the
    render thread waits for it).
- **Dip timing (same session):** 22 to 51 dips per 10 s uncapped, mostly on RIGHT-eye frames this run (2 left /
  42 right, 9 / 42). The short lists are the **G-buffer passes #15 to #20** (and the depth prepass #13), with shadow
  passes never short: **the main view's culling result is short**. #19 (direct draws) loses ~100 in nearly every dip.
  - **The short lists were recorded at the usual time** (cut and neighbours alike start at 1.3 to 3.4 ms), so
    recording didn't start early. The batch list was already short when recording began.
  - A 20 s stretch with **0 dips** (21:35:13 to 21:35:23) at unchanged draw counts (~5600), likely the user aiming
    down sights: ADS "drastically reduced the pop-in" (user). The cap-80 report fits too ("none at first, only some
    once I moved"). **The drop may follow motion.**
  - Detailed dips come in bursts, mostly 4, 8, 16 frames apart (~33 ms at ~120 fps): a 4-frame or 30 Hz rhythm?
  - Reading: the main view's CPU culling drops objects on single frames, more when moving. A stale-by-one-frame
    GPU result (occlusion depth / visibility readback) reprojected with the wrong camera would do that. The error
    grows with motion and, in AER, with the eye swing, and how stale it is depends on GPU timing (AO, resolution,
    the cap). The next frame's occluder depth (#66) is rendered just before Present.
  - AO and resolution may also just make the pop-in more visible (AO darkens the contact the vanishing mesh leaves).
- **Built: readbacks, camera and rhythm (drawwalk.cpp, stereo.cpp CameraForStats):**
  - Map(READ / READ_WRITE) on the immediate context: per resource, count, DXGI_ERROR_WAS_STILL_DRAWING (busy),
    DO_NOT_WAIT, and time spent inside (a blocking Map waits for the GPU). GetData on the game's queries by type,
    with not-ready (S_FALSE) counts. Map (slot 14) and GetData (slot 29) are hooked on the immediate context's code.
  - Per frame: the game camera's distance from the head anchor (third-person offset; ADS brings it in), its
    vertical FOV (camera manager +0x1B0), and how far the view turned since the last frame.
  - Log lines: `DIP (cont.)` (readbacks in N-2..N+2, camera at the dip); `frame stats (camera)` (dips / frames per
    camera-distance and turn bin); `frame stats (readbacks)` (resources, queries, dips after a busy readback);
    `frame stats (rhythm)` (frames between dips).
- **Readbacks / camera live (2026-11-26 21:50 session, AER uncapped ~118 fps, hip then ADS at the end):**
  - **Motion is NOT the trigger.** Dips are ~3 to 5% of frames in every turn bin: for example 19/401 still, 7/147
    slow, 24/602 turning. The user also saw less pop-in while moving the head in ADS than while still.
  - The game camera sits at the head in this mode (distance 0.00 m always). Its FOV shows aiming: 50.0 deg hip,
    26.4 deg ADS.
  - **ADS: 0 dips for 50 s** (21:53:06 to 21:53:56), with replays 70 instead of 69 and ~200 more draws, at all turn
    rates. But the user still SAW pop-in in ADS. So either part of the pop-in is under the 3% threshold, or it
    happens on the GPU (draws all submitted). The earlier 0-dip stretch (21:35:13) also had 70 replays.
  - **Readbacks:** 15 Map(READ) a frame on the immediate context, with 2 to 3 ms spent inside them on most frames.
    These are blocking readbacks of small buffers (32 and 512 bytes, ~6 of each tracked, more untracked): this is
    where the game waits for the GPU, not Present.
  - **Two 50000-byte buffers are mapped DO_NOT_WAIT**, ~79 times a second each, and ~22 to 27% come back
    DXGI_ERROR_WAS_STILL_DRAWING. The busy ones fall on alternate frames (pattern busy / ok / busy / ok / busy over
    N-2..N+2), i.e. one eye's frames. Most dips are on right-eye frames in these runs.
  - Occlusion queries (type 1): ~945 GetData a second, never "not ready". No other query types.
  - Busy reads are common on the dipping eye's frames whether or not they dip. So the correlation (20 of 24 dip
    frames busy) doesn't prove cause.
  - Reading: two do-not-wait readbacks alternating by frame look like double-buffered GPU results, and in AER the
    frame parity IS the eye. When this frame's result isn't ready, the CPU keeps the last one it got: the OTHER
    eye's, a different frustum in mode 2. Objects only that frustum would cull drop for a frame. How often the
    result isn't ready depends on GPU time against the frame interval, which fits AO, resolution and the cap.
- **Built: "Wait for GPU readbacks" (AER tests, `AerTestWaitReadbacks`, Technical column).** It strips
  D3D11_MAP_FLAG_DO_NOT_WAIT from the game's Map(READ) on the immediate context, so a readback waits for the GPU
  instead of coming back busy.
  - New log lines: `frame stats (readbacks vs dips)` (busy in the frame itself / the frame before, for all frames
    and for dips; forced maps and their wait); dips of 1% or more; dips by FOV (aiming / hip).
  - DIP lines show which do-not-wait buffers were mapped / busy in each of N-2..N+2 (bits).
  - Test: the uncapped repro, ~1 minute with the toggle off, then ~1 minute on. If the dips (and the visible
    pop-in) go with it on, a skipped GPU result is the cause, and making it wait (or pairing results by eye) is
    the fix. Watch the fps cost.
- **SOLVED: the AER pop-in (2026-11-26 22:05, user: "That fixed it completely", no visible fps change).**

  | 10 s windows | Busy do-not-wait reads | Dips >= 3% | Dips >= 1% | Frame time (median) |
  |---|---|---|---|---|
  | Off, 22:04:30 to 22:05:20 | 380 to 680 of ~1130 frames | 26 to 42 | 129 to 212 | 8.6 to 8.8 ms |
  | On, 22:05:40 to 22:06:00 | 0 | 0 (after the first ~10 s) | 4 to 12 | 8.4 to 8.5 ms |

  - The full set of do-not-wait readbacks: a ring of three 50000-byte buffers (the ones that come back busy), plus
    16-byte and 524288-byte buffers. About 4 forced maps a frame, ~100 ms waited per 10 s (~1%).
  - The first 10 s after switching it on still had 36 dips with 0 busy reads; then none. The dashboard was likely
    still open, or the culling state needed time to settle. Next launch it's on from the start: check the first
    `frame stats` lines.
  - Mechanism, as far as the D3D calls show: the game's CPU culling for the main view uses GPU results read back
    without waiting. When one isn't ready it keeps an older one. In AER the frames alternate eyes, so that is
    likely the other eye's result, with a different frustum in mode 2. Whatever only this eye sees is left out of
    the G-buffer lists for that frame. The busy rate depends on GPU time against the frame interval, hence AO,
    resolution and the cap. Two-view and flat at 60 to 70 fps rarely see a busy read.
  - **Now a setting: "Wait for GPU readbacks" (Rendering, `WaitForGpuReadbacks`, default ON),** applied whenever
    it's on. The AER test entry `AerTestWaitReadbacks` is gone.
- **Cleanup after the fix (2026-11-26, user: "remove them and any other old diagnostics").**
  - **Removed settings and their code:**
    - the AER tests (same eye twice, second view renders, second view posed);
    - the draw walker (unit and slot modes) and all frame stats;
    - the GPU occlusion switch (cull.cpp);
    - the TAA jitter workaround (kTaaJitter; AA off still takes the jitter out);
    - the 2-row-shorter right eye (kSeparateTaaHistory);
    - the wide game camera (kWideGameCamera, code only);
    - the TAA previous-frame check;
    - the skeleton search button (the search still runs by itself every 10 s);
    - the IK render test setting (`game::PoseRenderTest` stays in game.cpp, uncalled, for the IK work).
  - **Now fixed in code, as they were tested:**
    - the second view always gets the scene renderer's first-time setup (the pause-menu crash fix);
    - the second view is always marked primary (the user's tuned and fixed config had it on).
  - **`drawwalk.cpp` and `cull.cpp` moved to `tools/diagnostics/`** (not built, README there). The readback fix now
    lives alone in `src/dll/readback.cpp`: MinHook on Map (slot 14), dropping DO_NOT_WAIT from read Maps while
    "Wait for GPU readbacks" is on.
  - **Dashboard:** a new "Alternating eye (AER)" group holds Alternating-eye rendering, Wait for GPU readbacks and
    TAA history per eye. Every setting has a short note saying why it exists. The centre column is "Body". The
    left column fits without scrolling (966 of 1062 px).
  - **Log level** (log.h, dashboard "Log level", default 1):
    - 0 errors (written with "ERROR: "), 1 events, 2 everything;
    - the macros test the level before formatting;
    - level 2 holds the every-10-s lines (TAA per eye, eyes, frame callback count, XInput reads, worker, AER pairs,
      head height, skipped views, first-person bone changes), the skeleton-search internals, and the per-press input
      lines (double taps, pad buttons);
    - failures are BPVR_ERROR.
- **Projection modes 0 / 1 (user asked whether to keep them):**
  - In AER they blur foliage heavily (live 2026-11-26), so AER only uses mode 2.
  - Mode 0 renders a centred frustum wide enough for both eyes and crops it (extra pixels).
  - Mode 1 exists for two-view stereo: there, mode 2 lost the right eye's outer band, because that view is
    occlusion-tested against the left view's Hi-Z. AER has one view rendering each eye, so mode 2 is fine there.
  - What's left: a two-view fallback, and an A/B check for mode-2 shader bugs (the shadow square and the light
    leak are absent in 0 / 1).
  - Proposal: replace the setting with exact (2) in AER and mode 1 in two-view, and drop mode 0.
- **Render scale vs game supersampling (2026-11-26, user: "is there a reason to keep render scale?" — yes):**
  - Render scale sizes the back buffer, i.e. the image SteamVR gets: each eye is half of it (1920x2160 at 1.00 with
    the 3840x2160 window).
  - Game supersampling only renders the scene larger and shrinks it back to that size before the mod sees it.
  - So detail beyond 1920x2160 per eye can only reach the headset through render scale. Supersampling cleans the
    pixels inside it.
  - The eye tangents (-1.376..0.839 x -1.428..0.966) are a wide-FOV headset, which likely asks for more than
    1920x2160.
  - Live (22:34:17): after the game's settings menu ran, supersampling was 1.00 again and the mod wrote 2.00 back at
    stereo start. Whether a mid-game write resizes the targets is unverified (the 2025-11-25 note: GRB.ini's value
    held until the menu re-applied 100%).
- **Built (2026-11-26):**
  - **`rendersize.cpp`:** OMSetRenderTargets hooked on both kinds of context code. The first R8G8B8A8_SRGB target
    of any pass with 3+ colour targets (the G-buffer) gives the real scene size. A size that holds for 30 frames
    is logged at event level, with the back buffer and supersampling (game / dashboard).
  - **SteamVR's recommended per-eye size** is logged at connect, to pick render scale = recommended width / (window
    width / 2).
  - **Game supersampling up to 4.00** in the dashboard. It's capped at D3D11's 16384-pixel texture limit
    (`settings::SupersamplingLimit`), both in the GRB.ini patch at launch (DisplayWidth/Height x render scale) and
    at stereo start (back buffer).
  - The cap is conservative: it assumes the factor is per axis on the whole two-eye output. That gives 4.26 at
    3840x2160, 2.84 at render scale 1.5 and 2.13 at 2.0. Once the render size line shows how the factor applies, the
    cap can go up.
- **Render size live (2026-11-26 22:55, render scale 1.00, supersampling 2.25):**
  - Stereo: the G-buffer is **4320x4860 per eye**, i.e. 1920x2160 x 2.25. **The factor is per axis** (5.06x the
    pixels).
  - Flat (menus): 8640x4860, the whole window x 2.25. So the conservative cap (the full output width x factor
    under 16384) is the right one: 4.26 at a 3840-wide back buffer.
  - **SteamVR recommends 2064x2208 per eye** (this headset, at its current resolution setting) against our
    1920x2160. Render scale ~1.05 to 1.08 matches it; more only helps if SteamVR's own resolution is raised.
- **Game supersampling REMOVED (2026-11-26, user).** Render scale 2.00 (each eye 3840x4320, rendered and sent as
  is) looked far clearer than supersampling, which is shrunk back to the back buffer's half before SteamVR sees it.
  - Gone: the dashboard setting, the stereo-start enforcer and the texture-limit cap.
  - `PatchGameIni` now only puts a GRB.ini Supersampling above 1.00 back to 1.00 (only the mod ever wrote one).
  - `game::CurrentSupersampling` stays for the render size line, which now shows the render scale.
  - User report at render scale 2.00: "amazing clarity in the centre", but a blurred ring towards the edges of each
    display, like foveation. The mod renders the whole eye evenly, so the blur is added after the image leaves the
    game: SteamVR resamples each 3840x4320 eye to its 2064x2208 target and warps it for the lens, and Steam Link
    streams it.
  - Check: raise SteamVR's resolution for the game. The "SteamVR connected: it recommends" line shows the new
    target. If the ring sharpens, it was the resampling.
- **Edge blur at high render scale: the stream, not SteamVR's resampling (user, 2026-11-26).** Raising SteamVR's
  resolution didn't change the ring's size; the user saw the same in a native VR game. It's a fixed region on the
  display, consistent with foveated encoding in the stream (Steam Link to the headset). An acceptable tradeoff to the
  user. Whether render scale 2.0 is partly wasted is untested (compare 1.9: same clarity and ring?).
- **QUEUED (user: "worthwhile eventually"): variable-rate shading for the periphery.** NVIDIA VRS through NVAPI works
  on D3D11 (Turing and later). Shading each eye's edges at a coarser rate would win back GPU time where the stream
  loses detail anyway. Needs the G-buffer / lighting passes found (rendersize.cpp's G-buffer test is a start) and
  the VRS state set around them on the game's contexts.
- **Mode-2 light leak and "box" artifact: the tile classification (2026-11-27, static; leading suspect).**
  - User: AO is NOT the cause of either. The box is many small squares forming a rough figure 8, canted 20 to 30
    degrees right: a group of screen tiles.
  - `DeferredLightingTilingGenRectList_cs` (cs_5_0, 8x8 threads, one thread per tile; `cb_g_TileClassificationConsts`
    at cb7, 1280 bytes):
    - It reads the tile's depth min / max (`g_DepthMinMax`, t1), then builds the tile's view-space box: direction =
      (tile + 0.5) x `tileIDToTileFrustum.zw` + `tileIDToTileFrustum.xy`, times depth, Y negated.
    - It tests the box against `cascadeInnerPlanes[4]` / `cascadeOuterPlanes[4]` (view-space, 6 planes each,
      `shadowCascadesCount`) and the local-cubemap / outdoor GI-volume inner and outer planes.
    - It appends the tile to `g_ShadowOneCascade` / `g_ShadowFar` / `g_ShadowFull` and `g_AmbientNear` / `Far` /
      `Full` (u1-u6), with indirect args in u0.
    - Each list is then drawn with its own shader version (`ShadowMaskOneCascade/Far/Full_ps`,
      `DeferredSunLightTiledAmbientNear/Far/Full_ps`) through `DeferredLightingTilingDrawRectList_vs`.
  - **Reading:** if `tileIDToTileFrustum` doesn't match the eye that's actually rendered, the boxes are wrong
    and tiles near a cascade or GI-volume boundary land in the wrong list. A tile classed "far" loses the near
    shadows (the box); an ambient "far" tile loses near ambient (a brighter patch, the light leak). The blob's shape
    follows where that boundary meets the scene.
  - Two ways it could be wrong:
    - **(H1)** the CPU builds the offset for a centred frustum (no off-centre term, like SSBC). That would also hit
      mode 1 vertically, which the user didn't see.
    - **(H2)** it's built from the previous frame's view (the other eye in AER). Mode 1 is immune because both
      eyes share one projection; in mode 2 the eyes are mirror images (offset 2 x 0.268 in tangent units).
  - **Next:** two-view stereo (AER off) in mode 2 tells them apart, or read the constants live:
    - map the 1280-byte constant buffer on its WRITE_DISCARD Map / Unmap;
    - validate it by `tileCountAndSize` (int4) matching `tileCountAndSizeFloat`;
    - log it against the eye's tangents.
  - **Fix:** correct `tileIDToTileFrustum` in place before Unmap, from the eye actually rendered (no game code
    touched). Expected for the eye's tangents [hl, hr] x [vb, vt] (up-positive): x offset = hl, y offset = -vt, scales
    = span x tile size / viewport size. To be confirmed against a mode-0 capture.
- **Two-view mode 2 still shows the box (user, 2026-11-27)**, so the tile frustum is NOT the other eye's from the
  previous AER frame (H2 out). Leading: (H1) a centred frustum. The user agrees it's the sun lighting, from where it
  shows.
- **Built (2026-11-27), not yet run:**
  - **`suntiles.cpp`:** catches `cb_g_TileClassificationConsts` (1280-byte constant buffer) on its WRITE_DISCARD
    Map / Unmap (readback.cpp's Map detour calls `AfterMap`; Unmap and UpdateSubresource hooked on both context
    codes; Map on the deferred code if it differs). It's recognised by `tileCountAndSize` == `tileCountAndSizeFloat`.
  - Every 10 s it logs `sun tiles:`: write count, tiles and tile size, the game's offset / scale, the main view's
    frustum, the centred and the eye's expected offsets, and matched-eye / centred / neither counts.
  - **"Sun tiles: eye's frustum" (`SunTileFix`, Rendering, default off):** in AER, it replaces the offset with the
    eye's (`hl`, `-vt`), only when the game's equals the centred one.
  - `stereo::ViewFrustum` gives the frustum each view renders this frame. TAA showed the render side works on the
    latest callback's eye.
  - **AER pair position (user: "a little cross-eyed, especially moving in AER"):** a pair shares the head rotation,
    but the head anchor was read again for the right eye's frame. At 5 m/s that's ~4 cm per 8 ms frame against a
    63 mm IPD, so movement changed the eye baseline. **"Hold position for a pair" (`AerHoldPairPosition`, AER
    group, default off)** gives the right frame the left frame's anchor. Tradeoff: the static world gets the true
    baseline, and the player's own body lags the right eye by one frame.
  - **"IPD offset" (`IpdOffsetMm`, Body, -15..+15 mm):** added to the headset's IPD, half to each eye.
- **Sun tile fix CONFIRMED (live 2026-11-27, 11:08):**
  - In AER mode 2 the game writes `tileIDToTileFrustum` offset **-1.1077 / -1.1969 for both eyes, exactly the
    centred values**, while the eyes' own are -1.3764 / -0.9657 (left) and -0.8391 / -0.9657 (right). Scales
    0.00923 / 0.00887 = span x 16 px / 3840 / 4320, as expected.
  - The vertical offset is centred too, so mode 1 had a vertical error.
  - The constants arrive through **UpdateSubresource** (~1 per frame). Flat: 480x270 tiles of 16 px at 7680x4320.
  - With the fix on, every write was corrected; user: "that sun tile fix fixes the light leak". **`SunTileFix` now
    defaults ON** (AER group). Its log line is detail level.
- **Shader scan (2026-11-27, all 2423 shaders, `analysis/shaders_all`):** cbuffer members that rebuild view
  positions from a field of view or a scale and offset, instead of a matrix:
  - `tileIDToTileFrustum`: 5 shaders, all `cb_g_TileClassificationConsts`, incl. the water variants (fixed);
  - `ProjFoVScale` / `ProjAspectRatio`: SSBC AO, 2 shaders (centred, scale only, no offset field: open);
  - `m_ViewScale`: screen-space shadows (`cb_g_SSShadowMask`, 10 shaders; has its own ReverseProjParams; the user
    keeps SS shadows off, and they were wrong in the right eye);
  - only scales and aspect, harmless with an off-centre frustum: `m_DistanceToProjectionWindow` (SSS blur width),
    `m_InvScreenSizeAndAspectRatio` (god rays), `m_AspectRatioAndStrength` (motion blur), `m_AspectRatio`
    (histogram / exposure).
  - Everything else reconstructs through `cb_g_Pass` matrices (`clipXYZToViewPos`, `clipXYZToWorldPos`,
    `m_ProjMatrix`, ...), which carry the real off-centre projection.
- **Flat resolution (2026-11-27, built, not yet run).** User: opening a menu drops the frame rate a lot at render
  scale 2.0, because the flat game renders the whole 7680x4320 back buffer (live render size).
  - `game::FlatResolution`, called from `stereo::OnPresent`: while stereo is off, display float +0xB0 = the game's
    value / render scale (0.5 at 2.0), back when stereo runs. Transitions only, logged.
  - `PatchGameIni` also puts a GRB.ini value equal to 1 / render scale back to 1.00 (in case the game saved it).
  - Unverified: whether the engine applies a mid-game write. The render size line shows it.
- **Tree culling in AER (user, 2026-11-27, Erewhon, minor):** trees that should be culled by distance come and go,
  as if the player were in range one moment and out the next. Not in two-view. Parked.
- **Player class / skeleton (2026-11-27):**
  - The player ENTITY is reliable: player manager `[GRB.exe+5B5F4E8]` `+0x298` (GetLocalPlayer `GRB.exe+282F9A0`).
  - **The game's own classes have no RTTI.** GRB_dump.exe has 1041 `.?AV` names, all third-party: Havok
    (`hkaSkeleton`, `hknpCharacterProxy`, `hknpFirstPersonCharacter`), phoenix UI, pwl. So components can't be
    named through RTTI.
  - Plain strings include `IAnimationComponent` (4x), `LiteRagdollComponent` and `RigidBodyComponent`: the engine's
    own type registry. Next: from the `IAnimationComponent` string's references, find the type id the registry gives
    it, then find the player's component of that type (instead of the 2-pointer guess, which found 0 animation
    owners).
- **Animation component, exact path (2026-11-27, static):**
  - The world update graph setup `GRB.exe+11C13E0` (`FUN_7ff6186813e0`) registers job nodes named
    `IAnimationComponent::UpdateTime` / `AnimUpdateBones` / `AnimUpdateBonesAfterCamera` / `DispatchAnimEvents`.
    The `AnimUpdateBones` node (`param_1 + 0x8CC`) runs `GRB.exe+10568A0`, a thunk calling **vtable `+0x280` =
    AnimUpdateBones** on each item.
  - `GRB.exe+10FA520(this, entity, ...)` gets the item with **`GRB.exe+1192620(entity)`, the animation-component
    getter** (374 callers): `table = [entity+0xA8]`; `index = u16 [table+0x10]` (`0xFFFF` = none); component =
    `[[entity+0x90] + index x 8]`.
  - The general one is **`GRB.exe+1191020(entity, typeInfo)`**: a binary search of `[entity+0x90]` (count u16
    `+0x9A`), checked by `component->vfunc+0x28()` (GetClassInfo) == typeInfo.
  - **Animation component class:** vtable `GRB.exe+4646620` (slot 5 = `GRB.exe+ADFC60`, returning the type-info
    pointer at `GRB.exe+528F978`). Type info `GRB.exe+5294440`: size 0x520, parent `GRB.exe+5294540`, type id
    0x19C2, IsA range 0x1E30..0x1E31, factory `GRB.exe+AC5B50` (ctor `GRB.exe+AC87A0`).
  - Its AnimUpdateBones (`+0x280` -> `GRB.exe+ACF070` -> `GRB.exe+AFD1C0`) works through **`[component+0xF0]`**:
    needs `+0x1E8` != 0, reads LOD bits `+0xB8`, flags `+0xC4E` / `+0xC55`, and `+0x1F8`. These are the animation
    owner's fields (see the bone row). It also calls `[component+0xE0]`'s vfuncs `+0x278` / `+0x58` and writes
    through `[component+0x108]`.
  - The 2-level component scan always reached `[component+0xF0]`, but `ReadOwner` rejects it: no pose pool at
    `+0x228`.
- **Built (2026-11-27): the skeleton search takes the exact path first.** It logs once at event level: `skeleton:
  animation component N = ..., owner [+0xF0] ...` with the owner's fields. That owner goes to `FindInstances`, with
  the bone count taken from the local pose (30+). It also logs whether an instance (`[L]` = owner) was found. The
  candidate line is now event level.
- **Player controller for head look and 6DoF (user, next after the skeleton).** Known pieces:
  - on-foot input handler `GRB.exe+353D2E0` builds the input struct (`+0x00` movement, `+0x10` look, inferred);
  - interface `+0x5C8` hands it to the locomotion module (character `+0x5A0`, module `+0x90`);
  - aim component look direction `+0x210` = the camera forward;
  - camera manager pose `+0x180` / `+0x190`; aim angle array and camera system `+0x4C` (`GRB.exe+36CC3C0`).
  - Decided direction (2026-11-05): turning by input injection, 1:1 with the HMD, so the game's own look
    direction follows the head.
- **Flat resolution via +0xB0 does NOT work (live 2026-11-27 11:42).** The game's value read 0.50 in menus, but
  the render size stayed 7680x4320: the engine reads +0xB0 only when it builds its targets. Removed.
  - The engine has a dynamic-resolution upscale shader (`AAFILTER_STRETCH_DYNAMIC_RESOLUTION`, registered by
    `GRB.exe+7911C0` into the AA-filter shader table `[shaderManager+0xA0]+0x20`). Its ratio wasn't traced.
- **Built: "Flat screens at window size" (`FlatAtWindowSize`, Gates, default on).** While stereo is off, the
  main view's rectangle (`+0xA4`) = the top-left 1 / render scale of the output (0.5 x 0.5 at 2.0 = 3840x2160,
  still 16:9). The view rectangle sizes its render, as stereo's half-width eyes show. The headset's flat screen
  shows only that region (`vr::SetScreenRegion` -> `SetOverlayTextureBounds`).
  - The rectangle is rewritten each Present only if the game changed it.
  - Unknown: whether the menu UI follows the view rectangle (the HUD did in two-view). The desktop window shows the
    quarter in its corner.
- **Exact-path skeleton, live (11:45):** animation component index 52, vtable `GRB.exe+4646620` as expected.
  `[component+0xF0]` = an object with its own vtable `GRB.exe+4645E28`, `+0xB8` 0x6D, and `+0x1E8` / `+0x1F0` /
  `+0x1F8` set. `+0x228` = 0x7FF47168E6A0 is not a pose pool. **No `[L]` = that object points to a local pose**: the
  instance isn't laid out as `[inst+0]` = owner for it. Next: the GetGlobalPose (`GRB.exe+AE2EB0`) and
  `GRB.exe+ACD620` callers, to see where they take the instance from (the owner's `+0x1E8` / `+0x1F0` / `+0x1F8`,
  or `[component+0xE0]`).
- **Player skeleton path SOLVED statically (2026-11-27):**
  - **`GRB.exe+AF9CF0(inst)`** (called by AnimUpdateBones) shows the instance layout: `[0]` = owner, `[+0x08]` =
    local pose, `[+0x10]` = global pose (made on demand), u16 `+0x510` = bone count, byte `+0x512` flags (bit 0 =
    use `[[owner+0x1E8]+0x38]` instead of `[owner+0x1F0]` as the reference pose, bit 2 = owns the local pose, bit 3
    = done this frame), `+0x304` / `+0x30E`. Owner fields: `+0xB8` LOD (bits 3-5) and flags (bit 11), `+0xBB`,
    `+0xC54`, `+0xBD8`.
  - **For the player the instance is temporary:** AnimUpdateBones builds it on its stack each frame as `{owner =
    [component+0xF0], local pose = [owner+0x1F8], global = 0, bone count = GRB.exe+AD3E70(component)}`. That's
    why no stored `[L]` = owner exists. **The persistent pieces: the owner `[component+0xF0]` and its local pose
    `[owner+0x1F8]`.**
  - `GetGlobalPose` `GRB.exe+AE2EB0(inst)`: if the local pose lacks flag bit 26 and `inst[2]` == 0, it takes a pose
    from the owner's pool (`GRB.exe+ACD620` -> `GRB.exe+A81C20([owner+0x228], count, flags & 1, 0)`, seeded from
    the reference pose by `GRB.exe+AACE30`). It converts with `GRB.exe+AB9800` and returns `inst[2]`. Release:
    `GRB.exe+AF0F30(inst)` hands the poses back (`GRB.exe+AAC430(pool, pose, count)`). So `[owner+0x228]` IS the
    pool; `ReadOwner`'s idea of its layout was wrong.
  - **Pose conversion `GRB.exe+AB9800(src, dst, lod)`:**
    - skeleton = `[src+0x240]`, bone count u16 `+0x62`, 16-byte bone records at `[skeleton+0x70]`: u16 `+0x00` =
      **parent index**, u16 `+0x12` (record word 9) = descendant count (skipped above the LOD), byte `+0x1A` bits
      4-6 = the bone's LOD;
    - bones: `[pose+0x248]`, 0x20 each (position float4, rotation quaternion);
    - per bone it uses (src[i] - src[parent]) rotated by the conjugate of the parent's rotation, and parents come
      before children.
  - **Plan (no game calls, no pool):** each frame read `[[component+0xF0]+0x1F8]`, then:
    - if its flag bit 26 is set, the bones are already global;
    - otherwise walk the parents to model space (pos = parent pos + rotate(parent rot, local pos), rot = parent
      rot x local rot), then world = pose origin + rotate(pose rotation, model) (as `GRB.exe+A9FF70`);
    - feed the existing head-cluster logic.
- **Bone names (2026-11-27, static):**
  - The rig's IK table is built lazily by `GRB.exe+36FC60(graph)` into `[graph+0x68] & ~1` (object vtable
    `GRB.exe+458EF20`) through `GRB.exe+36EE00(table, [graph+0x108], graph+0x80)`. It holds **22 u32 bone IDs**
    (`table+0x08`, filled by the global animation interface `(*[GRB.exe+5981DD0])->vfunc+0x98(*rig, ids)`), each
    turned into a **u16 bone index** (`table+0x18`) by `GRB.exe+3674A0([graph+0x80]+0x18, id, &index)`, an
    id -> index map.
  - So bones are keyed by 32-bit IDs, very likely name hashes. The string table has HumanIK-style rig names
    (`LeftArm`, `LeftForeArmRoll`, `LeftHand`, `LeftHandMiddle2`, `LeftLeg`, `LeftFoot`, `HeadEffector`,
    `HipsEffector`, finger tips / effectors ...), so `HashNames`-style matching (CRC32 / FNV-1a, as is and
    lowercase) should name most bones.
  - Bone record (16 bytes, `[skeleton+0x70]`): word 0 = parent, word 1 = descendant count, byte at +0x0A bits 4-6
    = LOD; words 2-4 / 6-7 unread (an ID may live there).
  - Plan: a one-time dump of the player's skeleton (records raw, the IK table's 22 IDs and indices, any per-bone
    ID array), named offline against `strings_all.tsv`. Only unnamed helpers / sockets would need a visual pass.
- **Built (2026-11-27): exact-path head tracking + bone dump (game.cpp `ExactHeadPoint`, tried before the old
  search's skeleton).**
  - Each frame: entity -> animation component -> `[+0xF0]` owner -> `[+0x1F8]` local pose, bones read.
  - Tested once per owner and bone count, in two readings:
    - stored (BoneWorld);
    - through the parents (the skeleton records' word 0 -> model space, then origin + rotation).
  - The existing body test picks the reading and `ChooseHead` the head cluster; after that, `CentroidRaw` each
    frame. Only memory reads, no game calls.
  - Event-level line: `first person (exact path): ... -> following it as stored / through the parents / neither is
    body-shaped`.
  - **One-time `bone dump:` lines:** skeleton header (32 qwords), every bone record (index, 8 raw words), the first
    0x40 bytes behind each pointer in the skeleton header, and the rig graph found near the component / owner (an
    object whose `[+0x68] & ~1` has vtable `GRB.exe+458EF20`). From the graph: the IK table (22 slots: id -> graph
    index) and the graph's bone-ID list (`[graph+0x80]`). Naming offline: CRC32 / FNV-1a of `strings_all.tsv`
    against the IDs.
- **Flat at window size, live (12:10): the rectangle alone did nothing.** The render stayed 7680x4320, the menu UI
  drew full size, and the cropped screen cut it. View mode 0 fills the output whatever the rectangle. **Now flat also
  sets view `+0x10` = 4 and scene `[[output+0x30]+0x1B4]` = 4**, as stereo does (and as the 2026-11-05 split-screen
  test showed scene and HUD both following the rectangle). The game's own modes are restored if the setting goes off
  while flat.
- **Exact skeleton path, live (12:11): `[owner+0x1F8]` failed the pose-shape check** (nothing logged). Now, once
  per owner, the mod logs its raw header (origin, rotation, flags, bones, count, skeleton) and, if it isn't
  pose-shaped, the first 0x260 bytes of it and of the owner. The rig-graph dump (IK table, bone-ID list) runs
  regardless.
- **Exact skeleton path, live (12:31): `[owner+0x1F8]` IS the pose, but a different header layout.** Origin
  -3836.80 3052.26 458.89 (the world position), unit rotation, flags 0x07000000 (bit 26 set), skeleton `+0x240` ==
  `[owner+0x1E8]`, bones `+0x248`. But `+0x250` is another pointer and `+0x258` = 0x1260, so the count at `+0x252`
  read 59988. The rig graph was not found near the component or the owner ("no rig graph with an IK table").
  - **Fix (12:34 build): `ReadExactPose`** takes the count from the skeleton (u16 `[skeleton+0x62]`), as the
    engine's conversion `GRB.exe+AB9800` does. It checks the rotation is unit length and the count is 8..2000.
  - Three readings, tested once per owner with the body test, first body-shaped one kept:
    0. the bones as world positions (bit 26 forced on);
    1. origin + rotation * bone (bit 26 cleared);
    2. through the parents (skeleton records), then origin + rotation.
  - Event line: `first person (exact path): local pose ..., N bones, ... as world / origin + rotation / through
    the parents (inside, height range) -> following it ...`. `DumpBones` (skeleton header and records) runs once
    after that test.
- **Exact path, live (12:39): the parent walk is the right reading; the units are metres.** All 588 bones were
  in the body under each reading. The height ranges:
  - as world: 0, none inside;
  - origin + rotation: -0.96..0.96 m;
  - through the parents: 0.00..1.92 m.
  - The old test picked "origin + rotation" (the plain body test only wants a 1 m range). That put the eyes at the
    floor: bone 0 (hips) sits 0.96 m above the origin, and every other bone is a small offset from it. So
    `[owner+0x1F8]` is the parent-relative pose, as the static path said.
  - **Fix (12:46 build):** the readings are tried in the order parents, world, origin. A reading counts only if its
    lowest bone is within 0.3 m of the player's position (the feet). If none counts, it is tried again every 2 s,
    quietly. The head cluster gets an event line (`head point = centroid of N bones around bone B`).
  - **Skeleton records (from the dump):** word 0 = parent, word 1 = descendant count; the last 4 bytes of each
    16-byte record look like a u32 per-bone ID. Bone 0 is the root (583 descendants); bone 1's subtree is bones
    1..72; bone 73's (parent 0, 510 descendants) is 73..583.
- **IPD offset moved to the Rendering section** (Technical column); same ini key, `IpdOffsetMm`.
- **Exact path, live (12:56–13:07), parent walk in use: the body is right, the animation isn't.**
  - Auto picked a 22-bone cluster around bone 162 (1.68 m). It stays over the root: no running lean, no idle head
    motion. Bone 357 follows the head's motion but sits at the floor, like a lever.
  - Leaving Erewhon, the head point went to -459 m relative to the player (after a 4861 m jump) and stayed there.
  - **Skeleton tree (from the records):**
    - 0 root at the hips; 1 pelvis; 2 / 28 legs;
    - 73 / 74 / 75 spine (75 = chest);
    - 76 left arm, 372 right arm (clavicle, upper arm, forearm, hand, five finger chains each);
    - 159 neck -> 160 head -> 169 face root (184 bones);
    - 161 (under the head) and 357 (under the neck) are leaves of type 0x0102 (word 4);
    - 495.. a 42-bone chain (gear?).
    - Word 4 high byte: 01 centre, 02 left, 03 right, 04 face, 05 helpers. Word 5 bits 4–6 = LOD level (spine,
      neck, head = 1; face 2–4; 357 = 5).
  - **AB9800 read in full: model space -> parent-relative** (local = conj(parent) × model, standard q·v·q*). It
    skips a bone's whole subtree if the bone's LOD is above the owner's (`[owner+0xB8]` bits 3–5), and it sets
    bit 26 on its output. **So bit 26 = parent-relative** (the code's `PoseHeader::Global` name is backwards for
    this). `GRB.exe+AE2EB0` ("GetGlobalPose") really returns the local pose, converting it if needed.
  - Update code: the graph is evaluated with `{owner, [owner+0x1F8]}`. FUN_7ff617f8d620 copies a new pose from
    `[owner+0x1F0]` (or from the skeleton's reference `[skel+0x38]`).
  - **Build 14:07:**
    - **Anchor:** a pose origin more than 2 m from the player puts the skeleton at the player's position (event
      line).
    - **Guard:** a head point more than 3 m from the player is rejected, so the game camera is used instead.
    - **TEMPORARY `pose diag N:` lines,** once a second for 60 s per owner, for `[owner+0x1F0]` and `+0x1F8`:
      flags, owner LOD, origin - player, and bones 0 / 73 / 75 / 159 / 160 / 161 / 162 / 357 (position relative
      to the player plus the stored values).
- **Pose diagnostic, live (16:43): `[owner+0x1F8]` IS the animated pose, in CHARACTER space.**
  - This session's header: origin 0 / identity from the start (the anchor took over).
  - `[owner+0x1F0]` = the static reference pose: identical every sample, root identity; spine 73 rotation
    (0.493 0.507 0.507 -0.493); head 160 at 1.68 m.
  - `+0x1F8` animates: root, spine, neck and head rotations change every sample.
  - Running (samples 46–49): the root drops 0.94 -> 0.83–0.87 m; chest 75 moves +0.13 m along model +Y; head 160
    moves +0.33 m along +Y and drops to 1.44–1.49 m. Idle: head 160 at +0.07..0.09 Y, 1.63–1.65 m.
  - The root's rotation stays ~90 deg about Z (0, 0, 0.71, 0.71) +- a few degrees while the character turns: the
    world facing is NOT in the pose. Model forward = +Y.
  - Bone 357 stores (-1.507, 0.423, 0) under the neck: a floor-level helper (the lever). Ignore it.
  - **So the head "not following" was the missing rotation:** placed with the identity, the lean and idle motion
    went one fixed world direction whatever the facing.
- **Entity world transform:** `GetWorldTransform GRB.exe+28FD20(entity, float4x4 out)`. With no parent
  (`[entity+0x10] == 0`): rows 0–2 = 3 float4 at `entity+0x40 / +0x50 / +0x60`, row 3 = doubles `+0x20 / +0x28 /
  +0x30 / +0x38` as floats. The copy runs under a spin counter at `+0x70`. Otherwise it walks the parent
  (`GRB.exe+28FE40`).
- **Build 16:48:**
  - Bones are placed at the entity's position with the entity's rotation (rows convention, world = x*row0 + y*row1
    + z*row2). The pose header's origin and rotation are ignored; the anchor and the pose diagnostic were removed.
  - **Running check:** 8 samples over 2.5 m/s compare the run direction with the model's +Y / +X through the rows
    and through the columns. It switches to the columns only if they're clearly better, and logs `facing check
    over 8 running samples ...`.
  - The 3 m head-point guard stays.
- **Live (16:52): the rotation was never applied.** `[entity+0x10]` is set on the player, and the 16:48 build gave
  up then ("a parent?"), falling back to the identity. The camera followed the body and crouch height but not the
  lean or sway.
  - **`GRB.exe+28FE40` read:** not a parent hierarchy. `[entity+0x10]` points to a pointer to the entity's
    TRANSFORM BLOCK, same layout (rotation rows `+0x40/+0x50/+0x60`, position doubles `+0x20`, spin counter
    `+0x70`). `GRB.exe+298370` brings it up to date first.
  - **Build 16:57:** the rotation is read from `[[entity+0x10]]+0x40` (or the entity itself without the link). A
    one-time `character transform:` line logs the block, its rows, and its position against the entity's own
    `+0x20`. The running check uses the same block.
- **Recenter on the flat screen (build 16:57):** only the stereo path consumed the Recenter press. Now, flat, a
  press re-places the screen 2.5 m ahead of the headset (`vr_runtime.cpp ShowScreen`), and the stereo view recentres
  when it next starts (`g_recenterNextStereo`).
- **Live (16:59): rotation applied, eyes inside the head, still not following the animation.**
  - The transform block was the entity itself this run (`[entity+0x10]` 0), rows -0.932 0.361 0 / -0.361 -0.932 0
    / 0 0 1.
  - The facing check confirmed the rows: run direction against row 1 = 1.00, against the columns 0.90.
  - The head-point source never changed (exact path the whole run). The view = head point + headset offset
    (`stereo.cpp HeadAnchor`, `UpdateEyesLocked`), and `[owner+0x1F8]` is re-read every frame. So the graph output
    pose evidently lacks motion the visible body has: later layers (aim, IK, procedural) in another pose?
  - **Build 17:04: TEMPORARY `pose survey` lines.**
    - Once: every pose of this skeleton the owner points to (`owner+0..0xFF8`) plus the pool entries.
    - Then, from the first time the player passes 2 m/s, every 0.1 s for 20 s: speed, our eye point, and each pose's
      bone 160 in model space (`*` = ours, with flags).
- **Skeleton tools (build 18:10, user: "I need to be able to test this manually").** The temporary pose survey is
  removed. Dashboard, Body column, "Skeleton tools":
  - **Pose source** (-1..63): -1 = the graph output `[owner+0x1F8]`. 0.. = the pose sources found once per owner:
    pointers to a pose of the skeleton (`[p+0x240]` = skeleton) in the owner (+0..0xFF8), in the animation
    component (+0..0xFF8), and every pool entry (`[owner+0x228]`, 16-byte entries at +0x18, pose at +8, count u16
    +0x22). They're listed in the log (`skeleton tools: N pose sources ...`) and re-read every frame.
    - A bit-26 pose is walked through the parents; otherwise it is model space.
    - The live note names the source, its flags, and "walked" / "model space" / "empty now".
    - With an empty source the eyes go to the game camera (no fallback search).
  - **Head bone** (moved into this group): live note = parent, kind, LOD (or the auto cluster).
  - **Skeleton viewer (left hand)** (`skelview.cpp`): a 0.36 m overlay above the left controller (HMD lower left
    without one), about 12 fps.
    - Shows side and front views (lines to the parents, coloured centre / left / right / face / helper), and a
      0.4 m side zoom on the traced point, smoothed over 1.5 s, labelling the centre bones.
    - Plus a 4 s trace of the traced point's height and forward offset, ±6 cm.
    - Red cross = eyes; green = bone 160; yellow = the chosen bone.
    - Data: `game::GetSkeletonView`, published each frame by `SkeletonTools` while the viewer is on.
  - **Write bone list** -> `bpvr_bones.txt` next to the DLL. It holds the pose sources, then every bone: index,
    parent, descendants, kind, type, LOD, id (record bytes 12–15), reference-pose position (`[owner+0x1F0]`),
    current position, and the tree.
- **Skeleton tools, live (19:50) and fixes (build 19:55).**
  - 10 pose sources were found: 0 `owner+0x1F0` (reference), 1 `owner+0x1F8` (graph output), 2–6 `owner+0x200 ..
    +0x220`, 7–9 pool 0–2.
  - The viewer stopped drawing the skeleton after First person was turned off (19:51:11): only `HeadAnchor`
    (first person) fed the tools. The Write bone list press at 19:51:39 was never consumed for the same reason.
    Now `stereo.cpp` feeds them with First person off while the viewer is on or a bone list is pending.
  - The dashboard tab stopped redrawing (clicks still worked) with the viewer on. Both used SetOverlayRaw; the
    viewer sent 1200x800 ~12/s.
    - The viewer now has its own D3D11 device and two shared R8G8B8A8 textures used in turn, handed over with
      SetOverlayTexture, 3 times a second (user). The trace still records every game frame.
    - (`small` is a macro from rpcndr.h via d3d11.h: don't name variables that.)
- **Head rotation from animation (build 20:16).** The user, with the skeleton tools: the eyes on bone 198 (a face
  bone) followed the head's position exactly. The missing piece was the rotation: bone 160 is the skull's pivot, so a
  nod or forward lean barely moves it. Settings (First person group): **Head rotation from animation** (toggle, off
  by default) and **Animation rotation strength** (0–1).
  - `game.cpp UpdateHeadTurn`:
    - Rotation bone = the chosen Head bone, else the auto cluster's top bone (162, a fixed-offset child of 160).
    - Its model-space rotation (from the walk) is compared with a NEUTRAL, learned while standing still upright
      (< 0.3 m/s, bone above 1.4 m, ~2 s blend), taken at once the first time, and re-taken on Recenter
      (`ResetHeadNeutral`).
    - World delta = B * (q * conj(neutral)) * conj(B), B = the character's rotation.
    - `HeadAnimationRotation()` hands it to stereo (fresh within 0.25 s).
  - `stereo.cpp`:
    - The first-person anchor now runs BEFORE the AER pair takes its rotation, so both eyes of a pair get the same
      turn.
    - `headRot = slerp(identity, delta, strength) * headRot`, and the Eyes forward / above offset turns with it
      (the eyes swing about the pivot).
    - The SteamVR stamp pose stays the headset's.
  - The viewer shows "bone N turned X deg from its neutral (in the view / not in the view)".
- **Head rotation, live (20:2x) and build 20:31.**
  - User: at strength 1.0, on any face bone, the head mesh drifted slightly out of alignment with the view while
    moving. Run with AER on and "Hold position for a pair" on.
  - In that mode the right eye's frame reused the left frame's anchor and (always, until now) its head turn, while
    the game draws the head mesh with each frame's own animation. So that eye's view was one frame of head motion
    off the mesh.
  - **Now the turn is held per pair only when the anchor is** (kAerHoldPairPosition). Off, both are each frame's
    own. The turn is applied after the pair takes the headset's rotation.
  - Strength step 0.01.
  - Other candidates if it persists:
    1. A one-frame read lag: the pose may be read before this frame's animation update.
    2. Body yaw vs camera yaw: the delta is measured in the character's frame, but the view's yaw is the game
       camera's. When the body faces away from the camera (strafing, free running), the mesh turns relative to the
       view. That needs the character to face the camera (player-controller work).
- **Next (user, 2026-11-27): arm IK, head look, hiding the head mesh, keeping the hat / sunglasses.** AER's
  right-eye mesh offset was confirmed and accepted.
  - Bones 160–169 are the head candidates (160 = the skull pivot).
  - **Near clip (build 21:05):** setting "Near clip plane" (First person, 0–0.3 m, 0 = the game's). The eyes' near
    plane (view `+0x30`, the game camera's, from camera manager `+0x210`, rewritten every frame by the apply
    `GRB.exe+10F4560`) is replaced for both eye views before UpdateMatrices. The hat brim / glasses sit inside the
    game's near plane. The log line `near clip: the game's is X m` gives the value.
  - **Hiding the head:** decide after the near-clip test. Backface culling may already hide the face from inside.
    Otherwise: the head part's own visibility (character visual parts), or skipping its draws.
  - **Head look plan:** in free look the aim quaternion (aim component `+0x180`, look direction `+0x210`) follows
    the camera (table above). So drive the gameplay camera's own orbit yaw / pitch from the headset (still to find
    in camera mode 3), and the aim and movement direction follow.
  - **Arm IK plan:** the game's IK inputs `Ik_<slot>_<channel>` (`GRB.exe+30D310`, slots incl. Left/Right Hand,
    channels _Pos / _Rot / _Pull / _EntitySpace; the IK GROUNDWORK notes in game.h). Hand targets come from the
    controllers.
- **BONE NAMES SOLVED (2026-11-27): the record id (bytes 12–15) = CRC32 of the bone name.**
  - `tools/bones/bonehash.ps1`: every string in `strings_all.tsv`, CRC32 / FNV variants, gave 17 names.
  - `bonehash2.ps1`: generated HumanIK names gave 42 more. Result in `tools/bones/player_bone_names.txt`.
  - The player rig:
    - 0 Reference, 1 Hips; 2–5 LeftUpLeg / Leg / Foot / ToeBase; 28–31 the right leg;
    - 73 / 74 / 75 Spine / Spine1 / Spine2; 159 Neck; **160 Head**; **161 Prop_Head** (hat socket);
    - 76–79 LeftShoulder / Arm / ForeArm / Hand (fingers 80–102), **104 Prop_LeftHand**;
    - 372–375 the right arm (fingers 376–398), **400 Prop_RightHand** (the weapon socket, child of RightHand);
    - Holster_Hips 54, Holster_Back 465, Holster_Chest 466.
  - Face / helper names aren't in GRB.exe. `game.cpp BoneByName` / `BoneName` (kBoneNames) use them; the bone list
    and the Head bone note show names.
- **Head follows the headset (build 21:17)** = the pose-write test for arm IK.
  - Settings, Body column "Head look": Head follows the headset (toggle), Head turn limit (deg, default 80).
  - `game.cpp HeadLock`: the Head bone's LOCAL rotation in `[owner+0x1F8]` is written at the frame callback.
    Model target = conj(B) * V * neutral: V = the view rotation from stereo (`SetHeadLookTarget`, headset + game
    yaw); neutral = the head's learned standing orientation, frozen while our write sticks. Capped at the limit.
  - It runs with First person off too (to watch from the game camera). The animation turn layering is skipped
    while it's on.
  - Log every 5 s: `head follows the headset: ... our last write still held in X of Y frames`. X ≈ 0: the
    animation rewrites the pose every frame (the read is clean). Whether the rendered head turns says whether a
    write at this point reaches the skinning.
- **Arm IK plan (after that test):** controller poses from `WaitGetPoses` (same sample as the headset), carried
  into the world like the eyes. Two-bone IK on Arm / ForeArm / Hand. The weapon rides Prop_RightHand, so moving the
  hand moves the gun; aim alignment from the weapon's own Muzzle bone. Secondary grip: the off hand to the weapon's
  foregrip, aim = primary -> secondary (AvP / MOHW).
- **Head lock at the frame callback, live (09:08): no effect.** Our write held in 0 of ~240 frames (the graph
  rewrites the pose every frame), and the rendered head never turned. So the body is skinned from the pose between
  the graph's evaluation and our callback.
- **POSE EDITS AFTER THE GRAPH (build 09:22), head lock + arm IK.**
  - **Hook:** the animation update `GRB.exe+AFD1C0` evaluates the graph with `[[comp+0xE0]]+0x58 (graph, ctx)`,
    then hands `[owner+0x1F8]` on (`GRB.exe+AE91E0`, callback `comp+0x320`, `GRB.exe+AF9CF0`, pool release
    `GRB.exe+AF0F30`). The player's graph object gets its OWN vtable copy (160 slots + RTTI slot) with slot 0x58 ->
    `HookedEval`: a data pointer swap, no code patched. It calls the original, then `ApplyPoseEdits` edits the pose in
    place, on the evaluating thread, under `g_ikMutex`. Log: `pose edits: player's graph ... hooked`; every 5 s
    `pose edits: hook ran N times, edited M`.
  - **The hook hands back the animation's own head and hands** (before our edits) for the head neutral and the
    calibration.
  - **Head lock:** the Head bone's model rotation = rel * D^s * neutral.
    - rel = conj(B) * V, capped at the Head turn limit.
    - D = animated * conj(neutral).
    - s = Animation rotation strength if "Head rotation from animation" is on, else 0 (user: in head-follow mode the
      strength = how much of the animation stays on the bone).
    - The view then gets the same turn in its own frame (headRot * D^s), so the head mesh stays with the view.
  - **Arm IK:** two-bone (Arm / ForeArm / Hand by name), the elbow in the animation's bend plane, reach clamped.
    - Controllers come from the same `WaitGetPoses` sample (`vr::LatestHands`) and are placed off the head point
      (`stereo.cpp`).
    - Before calibration: the wrist at the controller origin, the hand's animated rotation kept.
    - **Calibrate hands** (button): the controller -> hand offset (position + rotation) from the animation's own
      hands at the press; not saved across launches.
    - The gun rides Prop_RightHand (a child of RightHand).
    - Viewer: magenta crosses = the hand targets.
  - Settings: Head look group (Head follows the headset, Head turn limit); Arm IK group (Arms follow the
    controllers, Calibrate hands).
  - Near-clip log rate-limited (it repeated many times a second while stepping the setting).
- **Live (09:31): the HEAD LOCK WORKS through the graph hook; the hands didn't move.** The hook ran ~250/5 s, both
  controllers were tracked, and calibration took (offsets ~0.1–0.3 m). Suspect: the game's own hand IK / weapon-hold
  stage after the graph rewrites the arms (the head has no such stage).
- **Build 09:37:**
  - Left / Right hand bone settings (Arm IK group, -1 = LeftHand / RightHand by name). The chain is that bone, its
    parent and its grandparent; the live note names them. Changing it drops that side's calibration.
  - Per side every 5 s: `arm IK left/right (...): solved N, failed M, reach X of the arm; our forearm still in the
    pose at the frame callback in A of B checks`. A << B = something after the graph overwrites the arm.
- **Arm IK, live (09:44): our ForeArm was gone by the frame callback in every frame (0 of ~245); the upper arm held**
  (the elbow moved, the hand stayed). Something after graph +0x58 re-solves the lower arm (the game's weapon-hold
  IK?).
  - The animation component vtable `GRB.exe+4646620` holds the update stages:
    - +0x270 -> `GRB.exe+AFBC30(comp, 0)`, the main update: graph +0x28 / +0x50 / +0x1F0 / +0x90; `GRB.exe+AB2230`
      writes into `[owner+0x1F8]`;
    - +0x278 -> `GRB.exe+A64020(comp+0x130, 0)`;
    - +0x280 -> `GRB.exe+AFD1C0`, the bones update.
  - `GRB.exe+AE91E0` (after +0x58) is a root / bone-scale adjust, not IK.
- **Build 10:03: four EDIT POINTS**, each a vtable-copy slot.
  - Points: graph +0x58 (captures the animation's own head and hands), graph +0x50, component +0x270, component
    +0x280. The arm IK and head lock are re-applied after each; the last wins. Per-point call counts are in the
    5 s `pose edits:` line.
  - `InstallVtableHook` sets the original-function pointers before swapping the object's table.
  - **Head (user: the strength didn't cancel the head's animation):** with the head lock, Animation rotation
    strength always sets how much animation stays on the head.
    - Its turn D^s, and its position: model pos = smoothed(0.4 s) + s * (animated - smoothed), written as the Head's
      local translation.
    - The view gets the same turn whenever the head lock is on.

### Head position feedback, weapon socket (2026-11-28, 12:05 build)

- **Live 11:55-11:57 (10:03 build):** all four edit points ran every frame (~240 per 5 s each). Our ForeArm survived to
  the frame callback in 0 of ~245 frames for most of the run, but in every frame for ~20 s (11:56:00-11:56:15), so the
  later re-solve is conditional (most likely the weapon-hold IK). The hands still didn't follow.
- **Head position write removed.** With strength 0 the Head bone (160) logged 0.16-0.80 m above the player while Neck
  (159) was 1.54 m, and the user saw the body lean forward out from under the head. Most likely the graph doesn't
  rewrite Head's local translation each frame, so our write fed back into the next frame's clean head. Only the head
  rotation is written now (D^s). The hand targets hang off the head point, so the drift also threw them off (reach 2-3x
  the arm).
- **Weapon socket (`kWeaponToController`, "Gun follows the controller"):** Prop_RightHand (400, child of RightHand) gets
  the local that puts it at the weapon-hand controller at every edit point.
  - Rotation: from Calibrate hands (`g_weaponOffsetRot` = conj(controller) * prop), else the animated one.
  - The original local is saved on the first write and restored when the toggle goes off.
  - The 5 s log gives: the gun socket held at the frame callback (A of B), and the average distance of each hand and
    the gun socket from their targets.
  - The idea (user's): the game's own hand IK solves the arms to the gun.

### The arm overwrite: the second graph pass (2026-11-28, 15:59 build)

- **Live 15:38-15:47 (12:05 build):**
  - Gun follows the controller: our Prop_RightHand local held at the frame callback in every frame, 0.02-0.03 m
    from the controller after Calibrate hands, but the gun didn't move. So the gun isn't placed from
    `[owner+0x1F8]`'s Prop_RightHand as we leave it.
  - Hand bone sweep:
    - chain 375 < 374 < 373: our ForeArm survived 0 of ~250;
    - chain 374 < 373 < 372: our RightArm survived about half;
    - chain 367 < 366 < 365: survived 240 of 240.
  - User: 375 gives "perfect hand to shoulder ik, just without the hand moving". The hand stays on the gun, which
    points to an IK onto the gun, not a clip.
  - Bones 528-530 look backpack-related (user).
- **The later stages** (`analysis/comp_slot168.txt`, `after_cam_seq.txt`, `fc20_vt.txt`, `second_instance.txt`):
  - **Animation component slot +0x168 = `GRB.exe+AFB730`: a second graph pass.**
    - Graph `[comp+0xE0]` slot +0x60 runs with {owner, `[owner+0x200]`}.
    - If it returns true, `GRB.exe+AB9800([owner+0x200], [owner+0x1F8], lod)` converts that model-space pose back
      over the local pose.
    - Then graph +0x68 runs, and the callback at comp +0x348 when +0x328 / +0x330 are set.
    - The pass starts from the local pose as we left it after +0x280, so the head survives. Its IK most likely puts
      the hands back on the gun.
  - **Per-entity after-camera runner `GRB.exe+10FA520(list, entity, owner)`**, called from `GRB.exe+10FA6A0`:
    1. `GRB.exe+AFCFF0(owner)` resets the pose from `[owner+0x1F0]` (`GRB.exe+AACC00`).
    2. Component +0x280 (through `GRB.exe+10568A0`, which also serves the tasks
       "IAnimationComponent::AnimUpdateBones" / "AnimUpdateBonesAfterCamera").
    3. A second component of the same type, +0x280.
    4. `GRB.exe+AFD000` on the clip-sampler component (a direct call).
    5. `GRB.exe+AFDE60(owner)` ("UpdateEndAnimateAfterCamera": a uniform bone scale `GRB.exe+AB0ED0`).
    6. `GRB.exe+10FA6A0` then calls component +0x168 on every collected component.
  - **Clip-sampler component:** vtable `GRB.exe+4646950`, type getter `GRB.exe+ADFC20`, `[c+0x148]` = the owner.
    - Slot +0x280 is a thunk to `GRB.exe+AFD000`.
    - The clip player at `+0x300` runs through `GRB.exe+A89F50` → `GRB.exe+A8EC90`, which samples clip tracks into
      the pose (`GRB.exe+A61BD0`).
    - Optional blend from `[inst+0x50]` (`GRB.exe+A8AA60`), and a transition blend from the saved pose `+0x790`
      (`GRB.exe+A87160`).
  - The animation component's type getter is `GRB.exe+ADFC60`. Entity component lookup by type:
    `GRB.exe+1191020` (binary search over `[entity+0x90]`, count `+0x9A`, by type `+0x54`).
- **Build 15:59: eight edit points**, shown in the 5 s log with each frame's order:
  - graph +0x58 (capture), +0x50, +0x60, +0x68;
  - component +0x270, +0x280, +0x168;
  - clip component +0x280.
- **After component +0x168 and the clip component:** the edited subtrees (head, arms, prop) are also written into
  `[owner+0x200]` as model space, provided it has the same count and no bit 26.

### The gun's own transform, rotation-only calibration, head neutral (2026-11-28, 17:50 build)

- Live 17:35 (15:59 build): with the later points the arm IK holds (forearm in the pose at the callback in every frame,
  hands 0.01-0.04 m from the controllers). RightHand by name = 375 already. Prop_RightHand = 400 (parent 375, no
  descendants): held at the controller, the gun didn't move, so the gun is not skinned / hung from that bone in
  `[owner+0x1F8]`. Order of the points per frame: 1 2 (main update), 0 3 (bones update), 4 5 6 (second pass).
- **Calibration:** rotation only (conj(controller) * the animated hand); the hand goes exactly to the controller. The
  old position offset (0.4-0.6 m) depended on the head position at the press.
- **Head at strength 0 still animated:** the head lock's neutral kept easing toward the animated head while standing
  still (2 s), letting the idle animation through. The head lock now takes it once (and on Recenter).
- **The gun (weapon data from the firing work):**
  - Current weapon item: `GRB.exe+2153240(entity)` = component `[[entity+0x90] + 8 * u16 [[entity+0xA8]+0x46]]`
    (`GRB.exe+20A70D0`), then, if `[comp+0x3C0] == 0`, the handle at `comp+0x1B0` (`GRB.exe+2143060`, `GRB.exe+1214300`).
  - Weapon entity: the handle at item `+0xD0` (`GRB.exe+2149BD0`). Handle: p = [at]; object = [p] when int [p+0xC] < 0.
  - Muzzle: item `+0x190` firing component handle, QI `0xc8b69c2d`, method `+0x58` (`GRB.exe+2146B70`) / `+0x48`
    (`GRB.exe+214BB50`, falls back to the weapon entity's matrix +0x30).
  - World matrix `GRB.exe+28FD20(e)`: `[e+0x10] == 0` -> doubles `e+0x20`, 3x4 rotation `e+0x40`, lock `+0x70`;
    else `GRB.exe+28FE40` -> `GRB.exe+298370(link)` refreshes node `[link]` -- for a type-2 (bone) link only; type-1 children are pushed eagerly by `GRB.exe+2949F0` (`GRB.exe+2923B0` = parent handle resolves; corrected 2026-12-14).
  - **Attachment link** `[e+0x10]`: `+0x08` type (1 entity: handle `+0x10`; 2 bone: parent handle `+0x18`, `+0x20` /
    short `+0x24` (must be != -1, most likely the bone index) to the attach system `[GRB.exe+597F398]` method `+0x48`,
    `GRB.exe+290020`); `+0x38` compose mode 0..5 and `+0x50` local offset (`GRB.exe+2949F0`, via `GRB.exe+1C4600`).
  - The 17:50 build logs and dumps the link and its parent (the engine route: re-point the attachment), and with "Gun
    follows the controller" writes the node directly = Prop_RightHand as edited * the gun's offset from the animated
    Prop_RightHand (measured once per gun), after component +0x168 and at the frame callback; logs whether the write
    survives to the next callback.

### Gun = a bone of our pose; hand offsets; eyes ride the locked head (2026-11-28, 18:11 build)

- Live 17:57 (17:50 build): the gun's attachment = **type 2, parent = the owner, bone 509** (link `+0x20` =
  `0x48674E6D` = bone 509's skeleton record hash, `+0x24` = 509), compose mode 0, local identity. Writing the gun's node
  directly never held (0 of ~130): the engine rebuilds it from the bone every frame. Bone 509 = leaf of the gear rig
  off the spine (509 < 508 < 507 < 498 < 497 < 496 < 495 < 75; backpack 528-530 off 527 < 498), so at that moment the
  gun was most likely slung; the link was only logged when the gun entity changed.
- 18:11 build: the link (type, parent, bone) is read every frame and logged on every change (drawn / slung). With "Gun
  follows the controller" the link's bone gets the model transform Prop_RightHand (as edited) * (its animated offset
  from Prop_RightHand this frame), only while that offset is under 0.35 m (in the hand) and the bone isn't already in
  RightHand's subtree; mirrored into `[owner+0x200]`. Guard: if the bone still holds our last write at point 0 (not
  re-animated) the last good offset is kept. Log: frames edited / left alone / stale, our bone at the callback, and the
  gun node's distance from that bone (~0 = the engine places the gun from this bone of this pose).
- The hands use SteamVR's raw device pose (`mDeviceToAbsoluteTracking`, the tracking origin: near the controller's
  tip). New per-hand offsets (cm, controller frame): forward, up, outward.
- Head lock + pitch: the eye offset now turns with the headset's full rotation about the head bone's pivot (it was
  horizontal forward along the game's facing + world up), so the eyes stay with the head mesh's eyes.

### Gun bone 460 works; the feedback; animation off (2026-11-28, 20:53 build)

- Live 20:44-20:48 (18:11 build): drawn, the gun hangs from **bone 460** (link `+0x20` = `0x08B4DDD5`), a weapon bone
  off the chest: 75 -> 458 -> 459 -> 460 (desc 4: 461-464, gun parts). **The gun's node sat 0.000 m from bone 460 of
  `[owner+0x1F8]` every frame: the engine places the gun from that bone of our pose.** With Gun follows the
  controller the gun followed the controller.
  - 460 is mostly not re-animated (held our write at point 0 in ~75-100% of frames), so our write persists into the
    next frame's graph. The game's hand IK (second pass) reaches for that bone, and (user) the whole skeleton went
    wild while moving: a feedback loop between our gun bone, the game's IK / aim layers and our arm IK.
  - The right arm: reach 1.1-1.7 of the arm (target out of reach), 0.2-0.3 m off at the callback (right hand offset
    +10 forward / -10 up in that test); "levers above me" when brought in: the elbow bend plane comes from the
    animated (raised, rifle-hold) elbow.
- 20:53 build: **Animation off (reference pose)** (Skeleton tools): every bone but the root = `[owner+0x1F0]` at every
  edit point, under our edits (the root keeps its animated local: the model's 90 degree facing). The gun bone's offset
  from the hand is not re-measured in it. The log says at how many edit points the reference went in.
- The locked head's turned eye offset now only applies with positional head off (with it on, the headset's position
  already carries the real neck's swing).

### Body parts, body offsets, hand rotation, mesh list (2026-11-28, 21:18 build)

- Live (20:53 build, user): Animation off did not give a T-pose (the reference pose is a rest pose) and made the layers
  easy to read; the right hand's reach problem was the +10 cm offset.
- **Animation off: keep** toggles per part, from the skeleton's structure (`BuildBodyParts`, logged as `body parts:`):
  root/hips/other rigs, legs (hips' children off the spine chain), torso (spine chain to the chest), neck+head, face
  (Head's descendants), left / right arm (the shoulders' subtrees), gear+weapon (the rest under the spine).
- **Body offsets** (AvP / MOHW), character frame (+X right, +Y forward, +Z up): body right / up / forward = the root's
  local position (taken back off the head point in ExactHeadPoint, so the view stays: MOHW); torso turn = the spine
  bone about up at its pivot (AvP); each shoulder outward / up / forward (AvP). **Neck pitch / yaw / roll**: in the
  head lock's target (rel * E * D^s * neutral), or without the lock the Head bone turned about the character's axes.
  Relative edits remember the local they started from (RelEdit), since they run at every edit point and some bones
  aren't re-animated in between.
- **Hand rotation** pitch / yaw / roll per hand, about the controller's axes, between the controller and the
  calibration (crot * E * calib).
- **Mesh list** button: bpvr_meshes.txt = the player entity's components + every entity attached to the owner, found
  by scanning for the owner's attachment handle (the gun link's `+0x18`), each validated by `[entity+0x10] == link`.
  Bone scale is not an option for hiding: the pose's pos.w is scaled with the positions (GRB.exe+AB0ED0), not a
  per-bone scale.

### Mesh list, gun re-attachment, fingers, ADS diff (2026-11-28, 21:47 build)

- **Mesh list (21:26):** the player entity (vtable `GRB.exe+46A1368`) has 72 components; [8]-[31] are 24 of vtable
  **`GRB.exe+45E2BD0`** (the mesh / visual component class, each with its own resource pointer at `+0x38`): the
  body's mesh pieces. [44] = the animated owner (`GRB.exe+4645E28`). 49 entities hang on the owner, all through
  type-2 links (entity vtable `GRB.exe+46A1368`):
  - most on **Prop_RightHand 400 / Prop_LeftHand 104** (2-7 components each: `45E2BD0` mesh + `468AF20`, some with
    their own animated owner `4645E28`): the hand items;
  - **#12 the drawn gun on bone 460** (20 components: 11 meshes `45E2BD0`, firing `4A3D528`, its own owner `4645E28`);
  - **#7 a second weapon on bone 46** (13 components, firing `4A3D528`): the sidearm in the thigh holster (bone 46 is
    in the Hips rig 1..72);
  - **#15 bone 358** (one mesh, 1.61 m up): headgear (358 is under the neck, after the Head subtree);
  - Hips (bone 1), Neck 159, Spine1 74: single-component `GRB.exe+4844388` entities.
  - Bone names: 1 = **Hips** (so 1..72 = the hips / legs rig), 74 = Spine1, 159 = Neck.
- Mesh component vtable dump: analysis/mesh_component_vt.txt (76 slots; visibility not traced yet).
- **Gun attachment (engine route):** the attach link's local is `+0x50` doubles x y z 1 and `+0x70` a 3x4 rotation
  (identity in the dump), composed with the bone by `GRB.exe+1C4600` (mode 0). With Gun follows the controller,
  while the game holds the gun on kGunGameBone (460) the link gets bone kGunAttachBone (400) + that bone's hash
  (skeleton record words 6-7) + our offset; the game's values are put back when it moves the gun (slung) or the toggle
  goes off. The bone-460 pose edit is gone (it fed back into the game's IK: the mesh jerked).
- Fingers: "Animation off: keep" parts 8 / 9 = each hand bone's descendants but Prop_*Hand.
- **ADS diff** (same button): snapshots of the player's and the gun's components at the press, +1.5 s and +8 s
  (holding ADS) -> bpvr_meshes_ads.txt with the fields that only changed on aiming.

### ADS body hide found, gun link not the placer, AER pair body shift (2026-11-29, 07:35 build)

- **Live 07:24 (21:47 build): re-pointing the gun's link did nothing.** The link held our bone (index and hash) in
  every frame, yet the gun's node stayed ~0.4 m from it (on bone 460). The attach system's lookup
  `GRB.exe+ADF0D0(sys, out, owner, &link+0x20)` takes the hash at +0x20, the cached index +0x24 and a version short
  +0x26 (re-resolved by hash via `GRB.exe+7CDD40` when +0x26 != `[owner+0xC40]`), so the link itself is read right --
  but whatever places the gun each frame isn't this link. The mesh list button now also writes **bpvr_gun_hash.txt**:
  every place holding the game's in-hand bone hash (bone 460: `0x08B4DDD5`), with the object it sits in.
- **ADS diff (07:25):** the player's mesh components (vtable `GRB.exe+45E2BD0`) are **0x60 bytes each, back to back**;
  each has a flags dword at **+0x58**: `0xE1` -> `0xE5` while aiming on every body piece, so **bit 0x04 = hidden**
  (the game's ADS body hide). The gun's own mesh components did not change; the player and gun entities' `+0x148` went
  from 0 to a pointer while aiming (candidate for the gun's detail / LOD switch). Others that changed: player
  component [43] (`46E6D60`) +0x2D8, [57] (`47D4D40`) +0x270, [61] (`47D3C90`) +0x1F0, [58] (`480E2C8`) +0x268.
- New: **Hide body meshes** -- "Hide the whole body (as in ADS)" and a 4 x 8 grid of the player's mesh pieces (sets
  bit 0x04 each frame; clears only what we set). Dashboard: settings::Entry::grid draws toggles as grid cells.
- **AER pair body shift:** with Hold position for a pair, the right-eye frame reuses the left frame's eye position,
  so the body (rendered at the new position) leaned away in the right eye when moving. stereo.cpp now predicts the
  next frame's movement at a left frame (anchor now - anchor last frame) and the game shifts the root and the hand
  targets by minus that in the right frame's pose (taken back off the head point).

### Body piece names, the gun's cached record, AER shift removed (2026-11-29, 08:07 build)

- **Body mesh pieces (user, by toggling; order on the player entity):** 0 glasses, 1 neckwear, 2 head, 6 eyebrows,
  7 eyes, 8 mouth, 9 headwear, 10 hair, 11 facial hair, 12 plate carrier, 13 pouches, 14 shirt, 15 arms, 16 hands,
  17 belt, 18 backpack, 19 pants, 24 pistol holster; 3-5, 20-23, 25-31 not identified. The grid buttons carry these.
- **bpvr_gun_hash.txt (08:02):** 120 places hold bone 460's hash 0x08B4DDD5, most of them animation / skeleton tables
  (hash + index pairs like `000E01CC 08B4DDD5`). Two hold the gun's own attachment: a heap record
  `{index 0x1CC (low dword), the gun's link, hash (low dword), the gun entity, bone count 0x24C}` and the same values on
  a thread's stack (in a different order: being used). With the link re-pointed (375), the record still said 460, so
  this cached record is what places the gun. The build finds it (scan for link, hash, entity at +0x08/+0x10/+0x18)
  and re-points its index and hash with the link's, putting the game's back the same way.
- AER pair body shift removed (live: the right eye felt like it lagged).

### Gun drive (back to the bone, without the feedback); AER body shift with its timing (2026-11-29, 08:29 build)

- Live 08:20 (08:07 build): the record search never logged (not traced further); the link re-point never moved the
  gun. **Both link and record re-pointing are removed.** What worked (18:11, 2026-11-28) was moving the game's gun
  bone 460 itself: the engine places the gun from that bone of `[owner+0x1F8]` (node 0.000 m from it at the frame
  callback). Its problem was feedback: it was written at every edit point (the second pass's IK saw it) and 460 is
  not re-animated, so it also carried into the next frame's graph.
- **GUN DRIVE:** while the game holds the gun on kGunGameBone (460), that bone gets kGunAttachBone (400) * the user's
  offset ONLY at point 6 (component +0x168, the last stage); the game's own local is saved there and put back at the
  frame callback (if it still holds ours), so the game's graph and IK only ever see the game's own bone.
- **AER pair body shift, again, with its timing as a setting** (Body follows the held eye: 0 off, 1, 2; default 2).
  Live 08:0x with timing 1 (set at left frames): the left eye's body lagged and the right eye was unchanged, so the
  pose that frame's shift lands in is the other frame's; 2 sets it at right frames.
- Body mesh piece order may differ per launch (user, to be confirmed on the next launch).

### v0.25 committed; pair hold removed; high detail kept; gun skeleton dump (2026-11-29, 09:08 build)

- **v0.25** committed (a06dd6f, branch gpu-occlusion-and-draw-walker): the gun follows (gun drive), head and body
  foundation, rendering and performance solid (user).
- Live (08:29 build): the right-eye head-mesh drift in AER was "Hold position for a pair" itself -- **removed**, with
  the body-shift timing setting. Gun drive works: the gun attaches and follows the hand, but the gun's root (where
  it hangs from the bone) is at the BACK of every weapon, so pistols and rifles need very different forward offsets.
- **High detail (as in ADS):** the pointer aiming puts at `[entity+0x148]` (player and gun) also raises the arms and
  hands to high detail (user). Kept: picked up the first time it appears per entity (with the object's first 16
  bytes), written back while the game has it cleared, only while those bytes still match. Aim once per gun.
- **Gun bones:** the gun entity's own animated owner (vtable `GRB.exe+4645E28`) -> pose / skeleton; each weapon
  change appends its bones (parent, name hash, local and gun-frame positions) to bpvr_gun_bones.txt, to find a grip
  bone (names: CRC32 against the game's strings).
- Hand calibration (user question): ours = conj(controller at the press) * the ANIMATED hand at the press, so it
  depends on the pose and the controller at that moment and isn't kept; MOHW / AvP use a fixed controller -> hand
  mapping from saved settings.
- **Fixed hand mapping (09:12 build, user: "Yes, fixed mapping"):** hand rotation = controller * the hand's pitch /
  yaw / roll settings (about the controller's axes), always on with the arm IK, saved, the same every launch; the
  weapon socket (no arm IK) turns the same way. Calibrate hands removed.
- **Update-rate log (09:16 build, user: was the AER cross-eye the stick turn limited to a frame rate, as in MOHW
  VR?):** every 2 s while turning or moving, `update rates (...)`: fps, in how many frames the game's yaw
  (cam.forward) changed and the longest run of repeated yaw between changes, and how often the eye position changed.

### Turn rate, gun grip bones, hand base, high detail dropped (2026-11-29, 09:34 build)

- **Update-rate log (09:25, AER on, ~48 fps):** the game's yaw changes in every frame while stick-turning (99 of 99,
  ~5 deg per frame) -- not rate-limited like MOHW's 30 Hz. The eye position also changes every frame, ~9.5 cm per
  frame while running. With AER each eye of a pair is a frame apart, so the pair's eyes sit ~9 cm apart along the
  movement on top of the IPD: that (not a stepped turn) is the moving cross-eye; the removed pair hold fixed exactly
  that and made the body lag in the right eye.
- **High detail via [entity+0x148]: no effect** (pointers picked up and written back, nothing changed) -- removed.
  Likely the LOD follows the camera's FOV (ADS zooms in); not traced.
- **Gun bones named** (rifle, 33 bones; CRC32 of the game's strings, `wb-` prefix): 0 wb-gunroot (the back), 3
  wb-ChargingHandle, 7 **wb-HandRight** (`1BD2DF4E`, the grip), 8 wb-HandRight_SYM, 11 wb-Magazine, 13 wb-Receiver,
  14 wb-Scope, 15 wb-Stock, 17 wb-Handguard, 18 wb-Foregrip, 19 **wb-HandLeft** (`68D6F1C1`, the secondary grip), 20
  wb-HandLeft_SYM, 27 wb-Barrel, 28 wb-Muzzle. Gun frame: +Y forward along the barrel, +Z up.
- **Gun grip:** "Hold the gun by its grip" (default on): gun root = weapon hand IK bone * inv(wb-HandRight in the gun's
  frame) * the offset, which moves the gun along its own axes and turns it about the grip. Off: the old root-on-bone.
- **Hand base:** hand = controller * pitch/yaw/roll * base, the base (from the reference pose: wrist -> middle
  knuckle, pinky -> index knuckles) lining the fingers up with the controller's forward and the back of the hand
  outward, so the settings are small adjustments about the controller's axes.
- Rotation settings (hands, gun) step by 1 and 5 degrees (settings::Entry::bigStep).
- **Turn smoothing (10:12 build, user: stick turning "is just very jarring"):** the game's yaw low-passed for the view
  and the hands, MOHW VR's frame-rate independent exponential filter (alpha = 1 - e^(-dt/tau)), "Turn smoothing" ms
  (default 34, 0 off), snapping on jumps over 45 deg. Everything stereo.cpp turns with uses it (eyes, head lock target,
  controller placement, positional head offset).
- Live (09:34 build): the grip-based gun placement and the gun-frame / hand-base offsets work well (user). The two
  weapons' wb-HandRight grips don't align exactly the same: **per-weapon grip profiles** later (more weapons needed).

### Roadmap (user, 2026-11-29)
1. VR aiming (shots from the gun / controller) and holsters, now that the IK works.
2. The HUD's per-eye IPD offset; objective markers (the user is looking for a case that shows them).
3. Later: the holographic optic on **wb-Scope** (gun bone 14); the weapon's attachment data (magnifiers etc., see
   the weapon-part names `Muzzle`, `Sight`, `Underbarrel`... at GRB.exe+45D92EC); per-weapon grip profiles; the two-handed
   secondary grip on **wb-HandLeft** (gun bone 19, under wb-Foregrip 18); LOD / high detail (likely FOV-driven).
- **High res on ADS (user: "either the mesh detail is increased or a blur is removed on ADS"):** not the +0x148
  pointer. Candidates: a forced mesh LOD, or a near depth-of-field blur on the weapon / arms that hip fire applies and
  ADS removes. ADS diff state changes to check: player component [58] (`480E2C8`) +0x268 2 -> 5 and +0x278 0x2A -> 0,
  [43] (`46E6D60`) +0x2D8 1 -> 0x01000003, [57] (`47D4D40`) +0x270 / [61] (`47D3C90`) +0x1F0 0x100 -> 0x1000000, and the
  camera-like blocks in [60] (`4843B18`) / [63] (`4A52750`).

### VR aim: shots from the gun (2026-11-29, 10:17 build)

- **The shot delegate** (analysis/shot_delegate.txt): the shot processor `GRB.exe+215B7F0` takes the weapon item's
  provider handle `+0x238` (valid when `[h]` != 0 and int `[h+8]` >= 1), delegate = `[h]`, and calls the invoker
  `[delegate+0x20]`(delegate, `[delegate]` = object, &shotInfo, item). The player handler's ctor `GRB.exe+34F52E0`
  builds the delegate at handler `+0x40`: `+0x40` = the handler, `+0x48` = `GRB.exe+35472C0` (the player shot
  provider: method(handler, shotInfo, item)); `GRB.exe+3529B20` hands the weapon a handle to it (`[handler+0x38]` =
  &handler+0x40) and stores the aim component handle at `+0x18`, the current weapon at `+0x20`. Then the shot
  processor fires through firing interface `+0x1b8` with {&shotInfo, item}.
- **VR AIM (Shots follow the gun, default on):** the delegate's method pointer (`delegate+0x08`, a heap data pointer)
  -> our wrapper: the original fills the shot, then origin (shot `+0x00`) = the gun's **wb-Muzzle** (`65EF2F27`) and
  direction (`+0x10`) = the gun's +Y (barrel axis), from the gun entity's transform as the engine placed it at the last
  frame callback (fresh within 250 ms). Logged every 5 s when shots happen: shots, how many redirected, the angle from
  the game's own direction.
- Not yet: the crosshair / laser (aim interface `+0x3a8` etc.), the game's own aim (the camera still drives where the
  character aims / animates), ADS.
- **Live 10:41 (10:17 build):** the wrapper ran on every shot, but our direction was ~90 deg from the game's even when
  aiming at the reticle: the gun entity's 3x4 read in the player's row / column layout gave the wrong axis. The user
  still saw shots go muzzle -> reticle, and two separate hit decals per shot. **10:53 build:** the gun's frame comes
  from the bone it hangs from (in our pose at the callback; the engine places the gun exactly there), and the log
  says how far the entity matrix's +Y is from that (which layout the gun's matrix uses). If two decals remain with the
  direction right, a second path (the crosshair's aim target, aim interface `+0x3a8` / the aim-target module
  `GRB.exe+36AB3C0`) still makes a hit of its own.
- UI: eye offsets in cm (0.05 / 0.5 steps; keys EyeForwardCm / EyeUpCm), Recenter view under Rendering, the
  animation keep parts as a 4-wide grid. Mesh list: each body piece's mesh resource (`[component+0x38]`, 0x60 bytes)
  to find what stays the same across launches (the pieces' order doesn't; skinned pieces have no position of their own).
- **Live 10:56 (10:53 build):** the gun's entity matrix and its bone agree to 0 deg (so the 10:41 "90 deg" was the
  user pointing away from the reticle); the provider wrapper rewrote every shot (10-40 deg off the game's direction),
  yet the bullets still went to the reticle: the bullet path reads the crosshair target again. **11:06 build, AIM
  TARGET:** the player's aim interface (the handler's aim component: handle `handler+0x18`, interface at component
  `+0x20`, vtable `GRB.exe+4A52AC8`) gets a vtable copy with slot `+0x3a8` (the target point, `GRB.exe+36EC0E0`) moved
  onto the gun's barrel at the game's own target distance from the muzzle (5 m .. 2 km). (User: keep the origin, compute
  the end point; MOHW cast its ray in 3 m steps -- a real raycast along the barrel is the next step if needed.)
- **Body pieces across launches (user):** the order is the same except Arms / Hands swapped and the pistol holster's
  leg part at 20, its pistol part at 21. Each piece's resource `[component+0x38]` points into an array of 0x18-byte
  records `{pointer, 0x8000000N_0000000M, a 64-bit value}` (e.g. `00000182EEE093B2`): the 64-bit value looks like a
  content id -- to be confirmed stable on a second launch, then the grid keys on it.
- **Live 11:17 (11:06 build):** the provider's direction matched ours (0.0 deg) and the target point was asked for
  twice per shot, yet the bullets still landed on a reticle ("random which eye's reticle"). **The second aim
  calculation, per bullet `GRB.exe+3630EA0`** (firing `+0x3d8`): it reads the aim interface's target `+0x3a8`, aim
  direction `+0x40` (out float4) and **aim ray origin `+0x18`** (returns a pointer to doubles, interface `+0x330`), casts
  from that origin along that direction (the end scaled by `GRB.exe+498CE00`, the hit via `GRB.exe+1A118A0` / `GRB.exe+364D380`)
  and turns the bullet from the muzzle toward the hit: muzzle-to-crosshair convergence on the camera's ray, which our
  stereo moves to each eye in turn. **11:21 build, AIM RAY:** `+0x18` -> our muzzle, `+0x40` -> our barrel (same vtable
  copy). Log: aim rays from the muzzle per 5 s.
- Body pieces this launch (user): Mouth's slot showed the beard, Headwear's the mouth, Hair's the headwear, Facial hair's
  the hair; Arms / Hands swapped; 20 and 21 both pistol holster -- the order shifts per launch: key on the resource ids
  once a second launch's list confirms them.
- **Live 11:3x (11:21 build), user:** in ADS the first shot made two things: a tracer along the gun's muzzle with a
  decal but no impact effect, and a hit at a reticle with an impact effect but no tracer; later shots (full auto)
  mostly land at the reticle. Ruled out: the aim-target module `GRB.exe+36AB3C0` (raycasts from slots `+0x18` / `+0x40`
  of the interface at `[ctx+0x18]+0x20`, so it already uses ours) and the shot queue (`GRB.exe+27E37C0` queues the local
  player's shots, `GRB.exe+27FBB20` drains them into the same shot processor). **11:37 build, LOOK RAY:** the aim
  interface's look position `+0x10` (`GRB.exe+1460EA0`: returns this+0x2d0) and direction `+0x48` (`GRB.exe+36ED360`:
  copies this+0x210) -> our muzzle / barrel too ("Look ray from the gun"); they feed the global player look
  `GRB.exe+5B5FC40` / `+5B5FB00` (forward never read directly; position read by `GRB.exe+1F3C210`, `GRB.exe+282F990`,
  `GRB.exe+282CAB0`). The gun aim is only valid while the game holds the gun on its in-hand bone.
- **Body piece ids confirmed (11:04 and 11:26 mesh lists):** all 24 pieces' resource ids (`[[component+0x38]+0x10]`)
  identical in both launches. The grid now finds each named slot's piece by id (game.cpp MESH IDS: Arms
  `165C84ED8A6`, Hands `131AC088EB8`, Holster leg `182EEE00E28`, Holster pistol `182EEE00933`, ...); unknown ids
  (other gear) keep their position.

### Shot pipeline, press to hit (2026-11-29; v0.26)

1. **Input:** the player's fire input (interface `+0x3b0`, `GRB.exe+3333630`) -> fire press / release `GRB.exe+32C9450`
   -> the fire subsystem (vtable `GRB.exe+49CD6A0`): press `GRB.exe+3320030` sets trigger-held `+0xb9`.
2. **Per frame while held:** fire subsystem update (slot `+0x90`, `GRB.exe+3327000`) ticks each weapon in `+0xa0`.
3. **Weapon trigger tick `GRB.exe+2186EB0`:** ammo / CanFire, `weapon+0xf4` (pending shots) ++, dispatch.
4. **Shot dispatcher `GRB.exe+27E37C0`** (manager global `GRB.exe+5B5F6C8`): the local player's shot is queued
   (manager `+0x30`), others run now; the queue is drained later by `GRB.exe+27FBB20`, into the same processor.
5. **Shot processor `GRB.exe+215B7F0`:** builds the shot info; the weapon's provider (delegate `[[item+0x238]]`,
   invoker `+0x20`) = the player shot provider `GRB.exe+35472C0`: origin = the muzzle (`GRB.exe+2146B70`), direction =
   toward the aim target `+0x3a8` (mode 3: look position `+0x10` / direction `+0x48`). **[VR AIM: our wrapper writes
   the muzzle / barrel here.]** Then firing interface `+0x1b8` Shoot (`GRB.exe+3698C80`) with {&shotInfo, item}.
6. **Shoot** -> firing state machine `GRB.exe+367DFD0` -> Shoot action `GRB.exe+3686230` (fire rate, ammo, per pellet)
   -> per bullet `GRB.exe+36859A0` -> **`GRB.exe+3630EA0`** on firing `+0x3d8`: target `+0x3a8`, aim direction `+0x40`,
   aim ray origin `+0x18` -> a ray, the bullet turned from the muzzle toward its hit, random spread. **[VR AIM: all
   three slots replaced.]** -> the projectile emitter `GRB.exe+2A17340` (pre-check `GRB.exe+2A173F0`, network
   serialize `GRB.exe+2894AD0`, spawn via emitter vfunc `+0x110`).
7. **Live with all of that (11:4x):** the tracer + a decal follow the gun (the projectile), but the hit with the impact
   effect lands at a reticle (no tracer) -- most shots in full auto. So the real hit is a SEPARATE hitscan that
   doesn't go through those slots: it reads the camera / an eye view directly (the reticle "of whichever eye"), or the
   aim interface's fields themselves (`+0x330` origin, `+0x180` aim quaternion, `+0x210` look), not its vtable.
   **Look ray (`+0x10` / `+0x48`) tried and removed** (no effect on the hits; with a helmet the head followed the hand).
- **MOHW parallel:** the same split -- a cosmetic bullet (`FUN_00A93C30` / `FUN_00606BB0`, the visible tracer) and the
  authoritative player hitscan (`FUN_007F4D80`), redirected in the end at `GameWorld::RayCast`'s soldier hit-capsule
  test (`FUN_007D4680`, per cast segment), single player being client-authoritative (Frostbite's local server). Next
  here: find Breakpoint's hitscan -- callers of the raycast query `GRB.exe+C3B4C0` near the firing code, or readers of
  the aim interface fields above.
- Body pieces 3 = Eyelashes, 5 = Eye shader (user).
- **Replication (2026-11-29, analysis/shot_net.txt):** the projectile emitter `GRB.exe+2A17340` -> pre-check
  `GRB.exe+2A173F0` -> the network serialize `GRB.exe+2894AD0` packs the projectile's own data: the position (`[shot]`
  0..0xF -> message +0x38) and the direction (`[shot]+0x10` -> two angles via `GRB.exe+19FD0C0`, quantized into message
  +0x70 / +0x74, a third value +0x78) -> emitter vfunc `+0x110` spawns. So the replicated shot already carries OUR muzzle /
  barrel (the tracer along the gun); the reticle hit with the impact effect is not built from this message.
- **"Whichever eye":** the only thing that knows an eye's position is the render view we set per eye (with AER the main
  view alternates eyes per frame). The global camera pose copy `GRB.exe+5B5D8A0` (written by `GRB.exe+25F28B0`; getters
  `GRB.exe+256CEC0` pose, `GRB.exe+256CEB0` a vector; read by `GRB.exe+2598E80`) is read from `GRB.exe+21166D0`,
  `+2618F70`, `+276B610`, `+2AC29E0`, `+2B92180`, `+33F9E90`, `+33FB5B0`, `+344AF80` -- none in the firing code
  (`GRB.exe+36xxxxx`); not yet checked which one runs per shot.
- Discriminating test: AER off (engine two-view: main view = the left eye every frame) -- if the reticle hits then land
  at ONE eye's reticle every time, the hit reads the main render view's pose. Also: ADS's first shot following the gun
  suggests the hit path is skipped / different for a first, fully accurate ADS shot (spread / recoil state).
- **User (12:1x):** AER is why the reticle hit picks an eye at random (no pattern per shot); on the last few ADS shots
  there was no simultaneous reticle hit, only the muzzle one (to be reconfirmed). Working assumption: the reticle hit
  comes with the spread / recoil step.
- **Spread** (analysis/spread_recoil.txt): `GRB.exe+3691240` (called directly from `GRB.exe+3658990`, no vtable slot)
  rebuilds the **firing component's `+0x700`** every frame = the weapon's base spread (`[[comp+0xC8]]` vfunc `+0x140`) +
  the accumulator `+0x550` (`GRB.exe+3639960`), capped at 1. The per-bullet entry `GRB.exe+36859A0` is the same class
  (handle `+0xC8`, interface `+0x20`, sub-object `+0x3d8` -> `GRB.exe+3630EA0`); the component = the weapon item's
  handle `+0x190` (vtable `GRB.exe+4A3D528`). **12:20 build, NO SPREAD:** `+0x700` zeroed in the shot wrapper (after the
  provider, before Shoot / the per-bullet code).
- **Recoil:** `GRB.exe+36E0620` (size 0xF72, curve-driven) reads the aim interface's angles (`+0x248`, limits `+0x1f0` /
  `+0x208`) and adds kicks; AddAimAngle `+0x260` = `GRB.exe+36EA790` (this, float delta, int axis, int source, int
  layer) -> `+0x4B0 + ((layer*11 + source)*3 + axis)*4`. **NO RECOIL:** our aim vtable copy's `+0x260` drops additions
  called from inside the recoil function (return address) and all on source 8 (scope sway).
- Log: per 5 s, shots with the spread zeroed (and the last value) and the dropped recoil / sway additions.
- **Live 12:2x (12:20 build): neither took effect.** The firing component's `+0x700` read 0.000 in every shot we zeroed
  (so it is not the spread the shot uses, or not set yet at the provider), and 0 recoil / sway additions came through
  the aim interface's AddAimAngle slot `+0x260` (the recoil doesn't add through that interface's vtable). Next: the
  random spread inside the per-bullet code `GRB.exe+3630EA0` (its LCG `[GRB.exe+596AC78]` and where its magnitude
  comes from), and where `GRB.exe+36E0620` actually writes its kick.
- **The whole recoil, read (`GRB.exe+36E0620(recoil, dt, ctx)`, ctx `+0x18` = the aim COMPONENT, its interface at
  `+0x20`):** for each active kick in `[recoil+0x20]` (count u16 `+0x2a`): progress along its curves (handles at kick
  `+0x40` / `+0x48` / `+0x50` / `+0x58` / `+0x60` / `+0x68` / `+0x70`, sampled by `GRB.exe+1CDCD0`, scaled by the kick's
  `+0x78..+0x9c` and the recoil's `+0x154..+0x15c`, ADS / stance factors via interface `+0x958` / `+0x970`); finished
  kicks are freed. Then it **writes the aim component directly** (no vtable call, hence 0 through AddAimAngle):
  `comp+0x4D0` / `+0x4D4` += (1-w) * yaw / pitch and `comp+0x554` / `+0x558` += w * yaw / pitch -- the interface's angle
  array `+0x4B0` (layer 0, source 0) and `+0x534` (layer 1, source 0) -- each with the dirty flag `comp+0x190`
  (interface `+0x170`) = 1; and a positional kick `comp+0x258` (double; interface position `+0x230..`) += the kick.
  Its own outputs go to recoil `+0x70..+0xA8` (a transform, from `GRB.exe+36B2850`), `+0x118` / `+0x11C`,
  `+0x144..+0x14C`, `+0x178`, `+0xB0`.
- So "no recoil" = keep the player's aim interface `+0x4B0` / `+0x4B4` and `+0x534` / `+0x538` (source 0 yaw / pitch, both
  layers) at 0 and the position kick out, written after the recoil runs (the frame callback), the dirty flag set. The
  AddAimAngle filter in the aim vtable copy catches nothing and can go.
- **12:35 build, NO RECOIL (per frame):** at the frame callback the player's aim interface `+0x4B0..+0x4B8` (layer 0,
  source 0, yaw / pitch / roll) and `+0x534..+0x53C` (layer 1, source 0) go back to 0 with the dirty flag `+0x170` set,
  whenever they're not 0. Log: frames cleared and the largest angle (deg, assuming radians). The AddAimAngle filter
  is removed. The positional kick (`+0x238` double) is not touched.
- **The per-bullet spread / reticle convergence, found (2026-11-29, analysis/bullet_weight.txt, setting_lookup.txt):**
  `GRB.exe+3630EA0` gets the aim interface from a global (`GRB.exe+24140C0`: `[[GRB.exe+5B59838]]` vfunc `+0x90`), asks
  `GRB.exe+2A93830` for **game setting `0x3b`** (`GRB.exe+2A479B0`: table `[[GRB.exe+5B5D628]+0x88]` (`GRB.exe+3939C0`),
  `[[table] + 0x3b*8]` -> record, value = float at record `+0x24`) into `+0x14c`, and **returns when it is ~0** (the
  shot keeps the provider's origin / direction). Otherwise `GRB.exe+364D380` builds the end point in the **active
  camera** (`[GRB.exe+5A65B68]`-resolved camera via `GRB.exe+10C27F0`: pose `+0xE0..+0x12C`, FOV `+0xAD0`; random angle,
  radius = the spread) and the bullet turns from the muzzle toward it: the spread AND the reticle-of-whichever-eye hit.
  `GRB.exe+2A93830` has no other caller.
- **Build after 12:35 (not installed: the game was running), NO SPREAD:** setting 0x3b kept at 0 each frame (the game's
  value logged once and put back when the toggle goes off). The firing component `+0x700` zeroing is removed.
- **Live 12:46 (12:42 build):** slow fire now follows the gun every time, hip fire included; rapid single shots and
  full auto revert to the camera aim. The log: setting 0x3b is REWRITTEN BY THE GAME EVERY FRAME (zeroed in ~200
  frames per 5 s; read 0.001-0.078 while firing, 0.0729 at the start): it's the current spread, not a fixed setting, so
  the once-per-frame zero only held when it landed between the game's write and the shot. **Next build:** also zeroed
  in the shot wrapper, per shot, right before Shoot / the per-bullet code. Recoil clears were small (0.17-1.66 deg).
- **Live 12:5x (12:51 build): FIXED (offline).** Zeroing setting 0x3b per shot did it: every shot follows the rifle,
  hip fire and ADS, single and full auto (user verified on an explosive target). **Committed as v0.5.**

### Roadmap after v0.5 (user, 2026-11-29)
1. **Hip fire's shoulder animation:** from the hip the character first shoulders the rifle, delaying the shot and
   pulling our bones. Look in the firing state machine (`GRB.exe+367DFD0` / Shoot action `GRB.exe+3686230`) for the
   "raise before firing" condition, or keep the weapon in its ready / shouldered state.
2. **ADS from the optic's alignment** (online: other players see where we aim; gun down, where we look): detect the
   eye lining up with wb-Scope / the barrel and press ADS through the virtual pad; while ADS, keep the body pieces shown
   (the game's ADS sets the hide bit +0x58 0x04 on every piece: MESH HIDE would clear it) and keep our bone edits over
   the ADS pose.
3. **Head look for others:** only through what the game itself replicates (its aim / look angles), by driving the
   game's aim from the headset -- no custom networking between modded clients.
4. **The body faces the head:** keep the character's facing on the view's yaw so walking backwards doesn't turn it
   around (the strafe / aiming locomotion: find the flag or input that keeps it).
5. UI per eye, objective markers.

### Hip-fire raise: the trigger gates (2026-11-29, after v0.5)
- **Weapon trigger tick `GRB.exe+2186EB0(item)`** (analysis/trigger_tick.txt): sets item `+0x12E` = 1; fails with code 5
  when item byte **`+0x12C`** != 0, code 3 when firing interface `+0x1c0` CanFire is false, code 4 on ammo
  (`GRB.exe+2144C20` -> `GRB.exe+2144C60` / `GRB.exe+2144980`, the magazine via interface `+0x140`); else `item+0xF4`++, dispatch
  `GRB.exe+27E37C0`, then interface `+0x1a0`. Failures report through interface `+0x190`.
- **`+0x12C` writers** (analysis/item12c.txt, gate_writers.txt, block_setters.txt): setter `GRB.exe+2198630` (through
  `GRB.exe+2143060`) from the weapon swap / equip character states (enter `GRB.exe+351ED30` = 1, exit `GRB.exe+34FFB10` = 0;
  the state's update `GRB.exe+353F700` switches on its step +0x22); the dual-weapon pick `GRB.exe+215FBA0`; a timed block
  `GRB.exe+21687F0` / release `GRB.exe+2182F30` (timer +0x100). None is the raise.
- **CanFire `GRB.exe+3697E20`** = byte `[[iface+0x120]+0x58]` (the firing state machine object): copied from the fire mode's
  record (`GRB.exe+3691AE0`, record +0x35), set by the follow-up states created after a shot (`GRB.exe+3692D20`,
  `GRB.exe+3692D60`), cleared at `GRB.exe+3688E80` / `GRB.exe+3692FA4..` -- the fire-mode cycle (semi-auto release).
- Firing state machine `GRB.exe+367DFD0`: states [+8] 0 / 1 / 2, sub-state [[+0x10]+0x18]; state 1's extra gate at
  firing +0x870 = a timer (`GRB.exe+2A9EFD0`, value +0xF40). Shoot action `GRB.exe+3686230`: the fire-request age
  (`now - [x+0x38c] < DAT`) and ammo `GRB.exe+211A2D0`. The fire subsystem press `GRB.exe+3320030` / ticks
  `GRB.exe+3327000` and the dispatcher queue (drained in full each frame, `GRB.exe+27FBB20`) don't wait either.
- So no raise gate statically in the trigger -> shot path: it holds the shot before the trigger tick (the input / the
  character's fire request) or after the provider. **Build 13:29: live "fire gates" log** per VR trigger pull
  (the weapon's +0x12C, CanFire, firing state / sub-state, pending +0xF4 from the pull to the first shot through the
  provider, with times; the game's ADS / high detail [entity+0x148]).

### ADS from alignment (2026-11-29, build 13:29)
- Sight line = the bore (wb-Muzzle along the gun's +Y) raised "Sight line above the bore" (7 cm) along the gun's +Z;
  an eye (both eyes' world positions from stereo.cpp, AER or not) within "Lined up within" (4 cm, release at 1.5x),
  5..100 cm behind the muzzle -> the virtual pad holds LT (hooks.cpp AddVrPad). "Body stays in ADS": MESH HIDE clears
  the game's bit 0x04 on the pieces left shown. The bone edits are not gated on ADS.
- **Live 13:36 (13:29 build), fire gates:** from the relaxed stance a pull fired after 313-343 ms with every weapon gate
  already open the whole time (blocked +0x12C 0, CanFire 1), even when the trigger was released before (the request is
  buffered); while shouldered (a shot < ~1 s before) or in ADS: 15-31 ms. So the hold is the character's stance,
  above the weapon (user: the delay returns once the "shoulder rifle" pose ends with no further shots). The game's ADS
  = high detail [player+0x148] != 0 (on in every ADS pull).
- **Build 13:48: stance diff** (game.cpp STANCE DIFF): snapshots of the player entity, its components (0x800), the
  objects their first 0x400 bytes point to (0x400), the weapon item and its firing component -- relaxed R1 / R2 (3 s
  after the last shot, 1 s apart), at a delayed first shot B and 0.7 s later C; dwords with R1 = R2, B = C, R != B
  counted over up to 6 events -> bpvr_stance_diff.txt.
- **ADS camera (user 13:4x):** the alignment ADS "zooms in" and the view moved down and right while the rifle stayed
  up: the eyes ride the head point, which the game's ADS aim pose drops onto the stock. The projection builder
  `GRB.exe+60BAE0` (via UpdateMatrices `GRB.exe+623F00`) takes its FOV from view +0x44, which we write each frame, so
  the zoom is most likely the eye moving forward / down; build 13:48 logs the game's own requested FOV ("game fov").
  **ADS head hold** (stereo.cpp HeadAnchor): while [player+0x148] != 0 the head point keeps its body-frame offset from
  4 frames before, easing back over 0.25 s.
- **Head base (user: recenter doesn't give the same camera position):** "Set standing height" stores the headset's
  height above the floor (standing space, rig z); with it, the positional head counts its height from that, and a
  recenter takes only the facing and the floor position.
- **Live 14:01 (13:48 build):** the game's ADS FOV never reaches the eyes (it asks 50 -> 26.4 deg over ~0.3 s, the eyes
  keep 100.2): no real zoom. The ADS flag [player+0x148] sets only ~350 ms after LT (the end of the shouldering), so
  the head hold engaged after the head had dropped. **Build 14:07:** the hold starts at the request (the alignment's
  LT, the controller's LT, or the flag).
- **Head lock neutral (user: recentering changes the pitch; the idle animation moves the head):** the head lock writes
  view * neck offset * D^strength * NEUTRAL, the neutral = the head's ANIMATED model rotation taken at the recenter (the
  idle's nod at that moment). **Build 14:07, "Head base from the bind pose":** the neutral = the head bone's model
  rotation in the reference pose [owner+0x1F0] (computed with the hand base). The user's Neck pitch (9) was tuned
  against the old neutral. User's ini: PositionalHead 0 (the standing height only matters with it on).
- **Stance diff, 1 event (14:02; the player turning, so rotations are noise):** leads -- firing component +0x518 0 -> 1,
  +0x284 1 -> 0, +0x4A8 1 -> 0, +0x400 / +0x404 0 -> -1, +0x074 0 -> 312.9; player component [62] (vtable
  `GRB.exe+4A52750`) +0x6D8 2 -> 0, +0x6E0 -2 -> 0; component [44] (vtable `GRB.exe+46C7978`) +0x448 0.643 (cos 50) ->
  0.423 (cos 65); component [39] (vtable `GRB.exe+4A350F8`) +0x50 / +0x54 -> 0; object [52]+0x50 (vtable
  `GRB.exe+46ACC58`) +0x160..+0x170 1.52 -> 1.93. Build 14:07: relaxed pair 2 s after a shot, 0.5 s apart; up to 10 events.
- **Live 14:19 (14:07 build):** the bind-pose head base came out yawed 90 deg right: the reference pose's head +Y points
  to model +X (0.98, 0, -0.21). **Build 14:27:** the base is turned about the model's up by the whole quarter turns
  between it and the animated head (rounded, so no idle in it). ADS: at the request the live head point was already
  ~17 cm back, 6 down, 7 right of the held one (the aim pose moves the upper body at once; hips / legs animated), so
  the held eyes and hands left the torso behind: "both arms shift up and left". **Build 14:27:** the hold's held - live
  (world) goes into the root body offset (`SetAdsBodyShift`), so the body stays under the eyes.
- **Stance diff, 4 of 4 events (14:20-14:22):** player component with vtable **`GRB.exe+480E2C8`** (index 57) int
  **+0x268: 2 relaxed -> 7 shouldered**. The rest is float jitter, counters (component [42] +0x764, [53] +0x108),
  anim-graph node ids ([23]+0x3E8 object, vtable `GRB.exe+4665FF0`), component [42] (vtable `GRB.exe+46E6D60`) +0x45C
  0 -> ~46.8 and +0x4B8 3.50 -> 1.31, firing component +0x074 / +0x158. Writers of +0x268 statically (stance268.txt):
  `GRB.exe+2065020` (-1), `GRB.exe+20B2800`, `GRB.exe+20E4150`, unnamed `GRB.exe+20B953F` -- not yet tied to the class.
  **Build 14:27:** "stance state" log of +0x268 changes (with +0x260..+0x27C); test toggle "Keep rifle shouldered"
  writes 7 over 2.
- **Live 14:50 (14:27 build):** the stance lead +0x268 read 0 the whole session (never 2 / 7): a false lead, so "Keep
  rifle shouldered" did nothing; removed with the stance diff. Hip shots still 312-360 ms. The head base (quarter-turn
  correction 90 deg; the animated head was 87.6 deg from the reference) works: recenter as intended (user).
- **The animation component's main update** `GRB.exe+AFBC30(comp, flag)` (slot +0x270; graph +0x50 runs nested in it):
  its step = the WORLD clock's dt, float `[[comp+0x10]+0x18]+0xF50` (the same clock object the fire-rate timer
  `GRB.exe+2A9EFD0` reads at +0xF40), zero when the flag is set or comp +0x3B8 bit 4; scaled later by comp +0xD0 / +0xD4
  for some terms. Shared by everything, so not a per-character speed.
- **Build 15:03, SKIP RAISE (user: cancel the animations and trigger their states):** from a fire pull / an ADS press
  until the shot / the ADS flag [player+0x148] (0.6 s at most), the player's +0x270 update runs "Skip raise animation"
  (6) extra times per frame (our vtable copy calls the original again; nested edit points skip our edits): the
  shouldering should finish in a frame or two and the graph's own events trigger the states. Log "skip raise:".
- **Live 15:17-15:19, SKIP RAISE:** relaxed hip shot 313-344 ms with 0 extra steps, 250-266 with 1 (2x), 187-219 with
  12 (13x): ~145 ms scale with the animation, **~185 ms don't** -- a fixed hold outside the animation's progress. The
  user also saw the speed-up still flash the most displaced pose, and (side effect) the bullet impacts that sometimes
  froze until they vanished (a quirk of the no-spread / no-recoil shots) played out normally while it was on.
- **Build 15:31, FIRE INPUT:** the player's fire-input object (vtable `GRB.exe+49D4B60`, 312 slots, ctors
  `GRB.exe+32D1040` / `GRB.exe+32CA4C0`; +0x3b0 input entry `GRB.exe+3333630`, +0x3a8 press `GRB.exe+32C9450`, fire
  subsystem [obj+0x418] trigger-held +0xB9) gets its own vtable copy; per pull the log gives when the input entry,
  the press and trigger-held came, and the shot. Test toggle "Fire at the pull" calls the original press at the VR
  trigger's pull / release.
- **User (15:3x):** the raise / ADS animation still shows with Animation off ("the hands get pulled in and the torso
  rotates" -- another layer); cancel it, but keep the game's aim state, which is what other players see (replication).
  Note: the model-space pose [owner+0x200] only gets our head / arm / gun subtrees mirrored at point 6, not the
  Animation-off torso. **Build 15:44, AFTER US:** at the frame callback, once a second during the raise / ADS (and
  every 10 s as a baseline): the bones whose local [owner+0x1F8] differs from what our last edit point left, the bones
  where [owner+0x200] is off our locals walked (cm), and the character's facing change since the start.
- **Live 18:34 (15:44 build):** the fire-input object was NOT found (not at a component's start nor behind its
  pointers), so "Fire at the pull" never pressed (shots 188-203 ms as with Skip raise). AFTER US: at rest
  [owner+0x200] is off our locals in ~41-55 bones; **during each raise / ADS transition in 278** (54 once ADS is on):
  the transition is blended in the model-space pose, which got only our head / arm / gun subtrees. The local pose
  differs from point 6 in ~100 bones at every check (baseline too: the next frame's graph output, 16 ms later; arm
  helper / finger bones of parts 5 / 6 / 7 / 8 / 9). Facing: +0.3 deg in ADS (no body turn).
- **Build 18:37:** "Block transition blends" (on): at point 6 our WHOLE pose (all bones, walked) goes into
  [owner+0x200] whenever Animation off / the head lock / the arm IK is on. The fire-input search also finds the object
  embedded inside a component (a qword = the vtable at some offset) or one pointer deeper. If still missing: look in
  the player manager [GRB.exe+5B5F4E8] objects.
- **Live 19:54 (18:37 build), Block transition blends:** user: hands and weapon no longer affected; the ADS animation
  stops entirely, but some other pose work still moves the torso (also on movement with Animation off). Log: the
  model pose [owner+0x200] is now off our locals in ~51 bones during ADS -- the same as at rest (was 278); the
  transition spike is gone. Facing turned -6.2 deg in one ADS. Fire input still NOT FOUND (not embedded in a
  component nor one pointer deeper). User: ADS isn't a concern for now, as long as the ADS state can be set later
  (e.g. lasers only in ADS) -- it can: the virtual pad's LT (ADS FROM ALIGNMENT) sets the game's own state.
- **The torso's hip bone (73, the root's child on the spine chain) is in the Root part** (`BuildBodyParts`:
  `s.part[s.hips] = 0`); with "Root, hips" kept it carried all its animation (sway, lean, the ADS dip) and the
  reference torso rode on it. **Build 2026-12-02 09:09, "Kept hips: height only" (on):** that bone takes only its
  animated local z (crouch / prone), its rotation and x / y from the reference pose.
- **Build 09:09, fire input:** a one-time background scan of private RW memory for objects starting with vtable
  `GRB.exe+49D4B60`, keeping the one whose [obj+0x418] has the fire subsystem's vtable `GRB.exe+49CD6A0` -- hooked
  only if exactly one (AI may share the class). Logged: "fire input scan:".
- **Build 09:43, reverse references (user: x64dbg's "what contains this pointer", without a debugger):** the fire
  input scan's pass 2 finds every qword holding a candidate's address (the container = the nearest image pointer up to
  0x800 bytes before, its vtable, the offset; tagged when it is the player manager [GRB.exe+5B5F4E8] (within 0x2000) or
  the player entity), pass 3 the holders of any Anvil handle found that way. With several candidates, the one the
  player manager / entity reaches is hooked. Generic helper `ScanQwords(values, fn)` (in-process memory search).
- **Live 09:48 (09:43 build):** 10 objects with vtable `GRB.exe+49D4B60` (most on thread stacks), one with a fire
  subsystem at +0x418 (00000282FEFB8910); hooked, but NOTHING called it and our press never set trigger-held: not the
  player's (32C9450 sits in 8 classes' vtables). Its holders: objects with vtables `GRB.exe+48D2DD0` +0x68,
  `GRB.exe+5B65960` +0x38, `GRB.exe+49C9868` +0xD8, `GRB.exe+489D430` +0x48, `GRB.exe+49C3EF8` +0x50 (none the player
  manager / entity). User: hip fire still shows a transition blend (mostly the hands) -- will use Skip raise for it;
  ADS still shifts arms / head slightly (not a concern now).
- **Build 09:58:** the owner is found from the WEAPON: the fire subsystems (vtable `GRB.exe+49CD6A0`) whose weapon list
  (+0xA0 handles, +0xAA count) holds the player's current item, then the object holding one at +0x418 whose vtable
  +0x3a8 = `GRB.exe+32C9450`. "Fire at the pull" calls `GRB.exe+32C9450(owner, pressed, 0)` directly (no vtable hook);
  trigger-held read from the subsystem +0xB9. Re-scanned on every weapon change.
- **Live 10:03-10:05 (09:58 build):** 15-17 fire subsystems (vtable `GRB.exe+49CD6A0`), NONE listing the player's
  weapon item (the item from FindGun alternated between two objects, rescanning each time): the inferred
  input -> press -> fire-subsystem path is unconfirmed for the player. Shots 312-344 ms, 203 ms with Skip raise 10.
- **Build 10:09, FIRE TRACE:** the player weapon's firing interface (firing component [item+0x190] +0xA8, vtable
  `GRB.exe+4A3D968`) gets its own vtable copy: +0x190 (the trigger tick's can't-fire report, code = 2nd argument),
  +0x1a0 (the trigger tick fired), +0x1b8 (Shoot) -- per pull, the first call of each with its time and the CALL
  STACK (CaptureStackBackTrace, GRB.exe offsets); the shot provider wrapper too. The per-pull line counts the
  can't-fire reports during the wait. The fire-subsystem scan only runs with "Fire at the pull" on.

### The player's real fire path, from live call stacks (2026-12-02 10:24, FIRE TRACE)
Measured with CaptureStackBackTrace in our vtable copies on the weapon's firing interface and in the shot wrapper:
- **Game thread** (frame update) -> `GRB.exe+1A12323` / `+1A1246E` -> a recursive tree walk `GRB.exe+1A12CDB` /
  `+1A12EFE` (3 levels; behaviour / state tree) -> `+1A12CE9` -> **character state update `GRB.exe+353EDE0`** ->
  **`GRB.exe+354FE70`** (the weapon-ready state: flags +0x28 / +0x29, events 0xd4 / 3 / 1 through `GRB.exe+20F7350`,
  starts / stops an action via `GRB.exe+3512B10` -> vfuncs +0xe0 / +0xf0) -> **fire action update (+0xE0)
  `GRB.exe+29CF440`** -> `GRB.exe+29CF4B0` -> **fire action run (+0xE8) `GRB.exe+2A0D1A0`** (gets the weapons via
  `GRB.exe+29D1BC0`, per weapon the trigger tick, AI burst counter +0xE4) -> **trigger tick `GRB.exe+2186EB0`**
  (`+2186FCE` = its firing +0x1a0 call) -> dispatch, queued.
- **Worker thread** (job `GRB.exe+2716BB` / `+26DA8D` -> `+217B14` -> `+231F5D` -> `+24AEB3` -> `GRB.exe+36823C0` ->
  `GRB.exe+286D98B`) -> queue drain `GRB.exe+27FBB20` (`+27FBB96`) -> shot processor `GRB.exe+215B7F0` (provider call
  `+215B973`, Shoot call `+215BA31`).
- **No can't-fire reports during the 313 ms**: the trigger tick isn't called at all until then. The fire subsystem
  `GRB.exe+3327000` is NOT on the player's path (why the fire-subsystem / press-owner searches found nothing).
- **The fire action** (vtables `GRB.exe+4A1AC88` (ctor `GRB.exe+3493820`), `+48CF320`, `+499B578`, `+49BAA38`, `+4A328E8`:
  +0xE0 update `29CF440`, +0xE8 run `2A0D1A0`, +0x168 = `GRB.exe+29D35E0` = **return byte [this+0x130]**): the update
  only runs the action once +0x133 is set; before that it waits for +0x168 (the READY byte +0x130) and then sets +0x132
  and +0x134 = 0x100 and starts it (`GRB.exe+29ACBD0`). **Lead for the ~185 ms: the action's ready byte +0x130 (or
  +0x133)** -- set when the shouldering reports ready. Next: find the player's fire action object (one of those vtables,
  reached from the state at `GRB.exe+354FE70`) and set +0x130 at the pull (a data write).

### Skeleton change (2026-12-02 10:20, NVGs put on in the menu)
- The player's skeleton grew 588 -> 596 bones: 8 NVG bones under the head; every later index +8 (RightArm 373 -> 381,
  the in-hand weapon bone 460 -> 468). The pose-edit state was rebuilt but with the OLD name records (BoneByName read
  `g_records` refreshed only on an owner change): "shoulders 76 / 159", right arm IK on the wrong bones (reach 3.8 arms,
  the right hand lost), gun drive off (index setting 460).
- **Build 10:29:** the names come from the current skeleton's records at every rebuild (and the pose sources refresh on
  a skeleton / bone-count change); the in-hand weapon bone by its hash `0x08B4DDD5`, the no-grip attach by name
  Prop_RightHand; the index settings "attach to bone" (400) / "while the game holds it on bone" (460) removed. Mesh slot
  7 renamed "Eyes/NVG" (user).
- **Build 10:33, FIRE ACTION:** a background scan for objects with the fire action vtables (`GRB.exe+4A1AC88`,
  `+48CF320`, `+499B578`, `+49BAA38`, `+4A328E8`); the player's = its +0xD8 handle resolving to the player's weapon
  component (FindGun's comp) or entity (first 40 hits logged with their +0xD8 target and flags +0x130..+0x137). Per
  pull: the flag bytes logged on every change with the time, and the shot. Test toggle "Fire ready at the pull" sets
  +0x130 from the pull until the shot (0.6 s max). The fire-subsystem route ("Fire at the pull", the press-owner scan)
  was removed: not on the player's path.
- **Live 10:40, FIRE ACTION (the fix):** the player's fire action = vtable `GRB.exe+4A328E8` (its +0xD8 -> the
  player's weapon component; 15 fire actions in all). Per pull without us: +0x130 (ready) set by the game at ~172 ms,
  then +0x132 / +0x133 and the shot at 328-343 ms. With +0x130 set at the pull: shots at 15-32 ms. User: "That is the
  fix for the 180 ms delay". **Build 10:48:** always on in first person, no setting; the central switch
  `settings::FirstPersonFeatures()` (= !kThirdPersonMode, not in the dashboard until a 3rd person mode exists) gates
  it, for the user's planned 3rd person mode to turn every first-person-only feature off at once.
- Fire motion bones (after-us, 1 Hz -- too coarse to time the shot): with NVGs the right arm subtree's unnamed helper
  bones 430-450 (part 6) and the fingers (parts 8 / 9, kept animated) carry the animation's values; at the frame
  callback the model pose is 10-25 cm off our locals at bones 450 / 434 / 433 / 432 / 430 (part 6), at rest and in
  ADS alike. Not yet tied to the moment of the shot.
- **Build 10:51, SHOT MOTION CAPTURE:** for the first 8 pulls / ADS presses, 0.7 s of per-frame snapshots at the
  frame callback: every bone's model position in (A) [owner+0x1F8] walked, (B) [owner+0x200], (C) our last edit
  point's pose walked; both hands' distance from their controller targets; the facing. Logged: per source the 12 bones
  that moved most from the first frame (cm, with the frame), named or "under <nearest named ancestor>", with the part.
- **Live 10:54-10:55, SHOT MOTION (7 relaxed hip pulls, all fired in 15-31 ms):** the hands stayed 0-2.4 cm from their
  controllers and the facing didn't change (one pull 48.8-56.9 deg). What moves, the same in the local pose, the model
  pose and our own last edit: **gear bones under Spine2** (unnamed 479, 477, 466, 467, 529/530 and **Holster_Back 473**,
  part 7, 30-59 cm, peaking ~0.3 s after the pull) and **the right leg: RightFoot 30 / RightToeBase 31 and their
  children, RightLeg children 42 / 43, Holster_Hips 54** (part 1, 30-36 cm, at ~0.6 s: a foot shuffle into the
  shouldered stance); every bone moved at least 1 cm (the kept hips' height). One non-kept bone: 450 under
  RightShoulder (part 6) ~32 cm in our pose. So the firing motion is the parts kept animated -- "Gear + weapon" and
  "Legs" (user's keep grid) -- not the arms.
- 3rd-person gate rule (user): FirstPersonFeatures() only masks features, never writes a setting, so switching back
  restores the user's own choices.
- **User (11:0x):** with the Legs / Gear keeps off, hip fire still moves "the whole capsule back and slightly rotating
  right" (with the keeps on, the upper body's lean forward hid it); user's guess: the foot IK moving the capsule back.
  Animation off never replaces bone 0 (the root: it carries the model's 90 deg facing), so a root offset / turn comes
  straight through. **Build 11:13:** the shot capture also logs the ROOT bone's local change (x / y / z cm, yaw) and
  the ENTITY's world displacement (back / side / up) per pull; "Hold root while firing" (on, Skeleton tools; first
  person only): while the trigger / LT / the ADS flag is on and 1.5 s after, bone 0 keeps its local from before
  (`g_bodyHoldUntil`, IkShared::restRoot; the 5 s log counts the holds). If the ENTITY is what moves, this can't fix it.

### Two-handed grip, upper body lean, toggle watch (2026-12-02, build after v0.55)
- **Two-handed grip** (from MOHW VR's vr_hands.cpp): the off hand's grip (vr_input `GripDown`, MOHW's hysteresis),
  pressed with the off controller within "Two-hand grab radius" (12 cm) of the barrel line and up to "Two-hand reach"
  (70 cm) along it from the weapon hand's grip, holds the gun with both hands until released. At point 6 the gun turns
  about its grip point by the shortest turn taking its own **wb-HandLeft** (hash 0x68D6F1C1) toward the off hand's
  target (no per-weapon secondary-grip offsets: the gun's skeleton gives the support point), and the off arm's IK is
  solved again onto wb-HandLeft (the hand keeps the controller's rotation). Pistols (wb-HandLeft within 12 cm of
  wb-HandRight) keep the weapon hand's aim (MOHW's PISTOLS rule). Shots follow (they come from the gun's bone).
- **Upper body lean:** stereo measures the headset's horizontal offset from the recentre spot (recentred frame); up to
  "Head moves the camera up to" (25 cm) the spine (s.spine) tips by asin(offset / spine-to-head) toward it (game.cpp,
  with the torso turn), so the head bone and the eyes riding it follow; from "Lean input begins at" (25 cm) to "full at"
  (45 cm) the extra lean is added to the left stick (hooks.cpp AddVrPad) in that direction through a curve (0 linear,
  1 / 2 relaxed t^2 / t^3, 3 / 4 steep 1-(1-t)^2 / 1-(1-t)^3). Replaces the positional head's horizontal part. Planned:
  move the player capsule under the head with the hips offset back (so the body stays and can still be shot around a
  corner).
- **Toggle watch:** on every player / gun change the gun's mesh pieces are listed (resource ids); then the player and
  gun entities (0x200), all their components (0x100) and mesh pieces (0x60) are read every frame, 5 s learning (changing
  dwords ignored), then each change of a steady dword logged with [game ADS] / [trigger] / [LT]. For the magazine
  piece (a game reload should set its hide bit) and the ADS high-res switch.
- **Live 12:07-12:12 (toggle watch):** rifle 11 mesh pieces (ids 0x1579093E57E..582, 0x157909xxxxx, 0x140A1D20280 and
  **piece 2 = 0x181B2D0A1EA**), a 4-piece gun on the swap (0x18864C35960 / 93E / 91C, 0x157909419D0). **Piece 2 (id
  0x181B2D0A1EA) set flags +0x58 bit 0x02 for ~0.3 s twice (12:07:25, 12:11:47): the magazine candidate** (no other gun
  piece changed; its id is from another family). ADS: **player entity +0xB4 bit 0x200** set with the +0x148 pointer
  (08400030 <-> 08400230) on every ADS; ~0.3 s before, the player's animation owner (vtable `GRB.exe+4645E28`) +0xB8
  0xF6D -> 0x76D and back; the gun entity's flags didn't change with ADS. Two-handed grip engaged once (0.33 m along,
  0.12 m off). User: lean works -- split its input per axis; the head mesh moved around the view; hold off on forcing
  the capsule forward (ADS enforces the facing; adjust ADS's forward / lateral max speed later).
- **Build 12:3x:** lean input per axis (forward / back and lateral start, full and curve; one camera radius); **head
  sticks to the view** (at point 6 the head bone's local position is set so it sits at this frame's camera pivot from
  stereo `SetHeadPivot`, within 25 cm of its rest place, only with Animation off and the head part not kept; the camera
  now reads the neck + the head's reference local offset instead of the head bone, so it can't feed on our write);
  "ADS detail always (test)" holds the player entity +0xB4 bit 0x200.

### Head sticks fixed, ADS detail test mode 2, magazine confirmed (2026-12-02, 13:44 build)

- **Live 13:38-13:40:** the head was placed every frame (~270 per 5 s) yet the mesh still moved around the view (user).
  Cause: the pivot sent was HeadAnchor's head point *before* the headset's own offset (headOffset: real height /
  neck swing; its horizontal part is zeroed under Lean) and before the eye offset turned with the headset -- i.e.
  where the head already was. Now stereo.cpp UpdateEyesLocked sends `anchor + headOffset - headRot*(0, EyeForward,
  EyeUp) - player` (relative to the player position, so entity motion between the eye update and pose stage 6 doesn't
  count); game.cpp places the head there, clamped to 40 cm from its rest place under the neck (was: skipped past
  25 cm). The log line adds "up to N cm off its rest place".
- **ADS detail mode 1** (entity +0xB4 bit 0x200 held, 08400030 -> 08400230): no visible change (user). The setting is
  now 0-3: 2 holds the player's animation owner (vtable GRB.exe+4645E28, found in the entity's components) +0xB8
  bit 0x800 clear (ADS: 0xF6D -> 0x76D), 3 both.
- **Magazine:** the user reloaded near the end; gun mesh piece 2 (resource id 0x181B2D0A1EA) +0x58 went A1 -> A3 at
  13:40:17.970 and back at 13:40:18.287 -- the hide bit 0x02 during the reload, as at 12:07 / 12:11. Taken as the
  magazine.

### Manual reload v1, HUD size, head timing (2026-12-02, 14:20 build)

- **Live 13:49-13:59 (13:44 build):** the head was placed at the eyes' centre every frame (up to 16-18 cm off its rest
  place under the neck), yet head-worn meshes still moved, "in all axes, more so when moving around" (user). AER ran
  at 50-56 fps, so each eye gets a new image only ~26 times a second, and the compositor reprojects every one to the
  current headset pose: anything fixed to the head (glasses, hat brim) is moved by that reprojection exactly as if it
  were world content. Matching the head to the camera inside each rendered frame can't fix that. The log line now
  adds the pivot's age at placement and placements that reused the previous one's (an eye update / pose stage
  ordering check).
- **Magazine:** rifle reloads at 13:59:18 (button) and 13:59:27 (shot empty, [trigger]) both hid piece 2 (0x181B2D0A1EA,
  A1 -> A3 -> A1 in ~0.3 s). The pistol (4 mesh pieces, ids 0x18864C35960 / 593E / 591C, 0x157909419D0) showed no
  flip in the log (it ended 12 s after the switch).
- **Gun bone names (CRC32):** 0 wb-gunroot, 3 wb-ChargingHandle, 6 wb-EjectionFx, 7 wb-HandRight, 11 **wb-Magazine
  (0xB1EAD5FE)**, 12 **wb-Magwell (0x1F27D31F)**, 13 wb-Receiver, 14 wb-Scope, 15 wb-Stock, 17 wb-Handguard,
  18 wb-Foregrip, 19 wb-HandLeft, 27 wb-Barrel, 28 wb-Muzzle. Bone 10 (0x6D3E417D, wb-Magazine's parent, same place)
  not named. The player skeleton has **Holster_Chest** (also Holster_Hips / Holster_Back).
- **MANUAL RELOAD (game.cpp, settings Reload group, Weapons column):** off-hand grip within MagGrabRadius of
  wb-Magazine takes the magazine (the two-handed grip doesn't take that press); bone 10 (wb-Magazine's top ancestor
  under the gun's body) follows the hand: written in [gunOwner+0x1F8] (local) and, with its descendants, in
  [gunOwner+0x200] if that is a model-space pose of the same skeleton, at the frame callback. Pulled MagPull out ->
  X tapped 150 ms on the VR pad (the game's reload: its own dropped magazine), the magazine piece hidden (bit 0x02,
  every frame), RT zeroed until seated. Off-hand grip in the pouch zone (Spine2 + body forward * PouchForward - body up
  * PouchDown, radius PouchRadius; forward = feet -> toes, up = hips -> neck, at point 6) takes a new one (piece shown,
  bone follows the hand, same hold as when pulled); within MagInsertRadius of its place = seated (bone restored, RT
  back). Let go on the way = dropped (Empty again). The log says whether the bone write survived to the next frame
  callback ("held in N of M frames"). Magazine pieces learned from the game's reloads (the one piece whose bit 0x02
  rises and falls within 1 s) -> bpvr_magazines.txt; 0x181B2D0A1EA built in. Guns without wb-Magazine: game reload only.
- **Phoenix UI (static):** the job "PhoenixPostAIUpdate" (registered in GRB.exe+13F0C00) runs **GRB.exe+B0FE80** on
  the manager **[GRB.exe+5A52388]**: movie handles at [mgr+0x5C] (u16 count +0x66; object = [h] when int [h+0xC] < 0).
  Per movie: +0x20 scale mode (1 / 2 aspect fit / 3), +0x48 the Phoenix player, **+0x7C x, +0x80 y, +0x84 w, +0x88 h**
  (floats), +0x8C flags (0x02 rect changed, 0x10 active, 0x20 laid out this pass), +0x9C flags. GRB.exe+B165A0 lays the
  player out in the rect (GRB.exe+B08170 fits it; GRB.exe+3E0E1C0 / 3E0E250 position / size) and sends a
  ViewportInfoEvent (vtable **GRB.exe+4B3BBF0**, RTTI .?AVViewportInfoEvent@phoenix@@).
- **HUD SIZE (setting HUD size (centred), Technical column, default 0.7):** while in stereo each movie's rect is
  shrunk about its centre and marked changed (0x02 set, 0x20 cleared); the game's rect comes back at 1.0 or when
  stereo stops. Each movie and its rect is logged once ("hud: UI movie ...") -- the per-element list for a future
  tactical watch (if HUD elements are separate movies, they can be chosen one by one).

### Manual reload live, dropped-magazine takeover (17:41 build)

- **Live 17:23-17:24 (14:20 build, render scale 2.00):** 6 manual reloads went through (grab, pull, pouch, seat). The
  gun bone write (bone 10 in [gun owner+0x1F8] / +0x200 at the frame callback) held in **0 of 3-156 frames**: the gun's
  own animation rewrites it before the next callback, so the magazine never followed the hand. Grab distances were
  17-21 cm every time (the hand target is ~18 cm off where the user's hand meets the magazine); user set the grab radius
  to 25 and the pull to 3 cm. Pouch takes at 15-30 cm ahead / 12-15 cm below Spine2.
- User: the game's reload then spawns its own magazine near the well and throws it to the ground, where it stays.
- **Frame rate:** the update-rates log counts game frames (one eye each in AER): 54-61 fps at render scale 2.00
  (3840x4320 per eye), 62-68 near the end. Earlier ~93-108 (render scale 1.5) and 100-130 (1.0).
- **Head pivot timing:** the camera pivot was 4.1-4.7 ms old on average (max ~9.8) when the head was placed, never
  reused: the head placement isn't a frame behind. The remaining head-mesh motion is the per-eye update rate
  (~29 Hz at render scale 2.0) under SteamVR reprojection.
- **New (settings::kDroppedMag, Reload group, 0 leave / 1 in the hand / 2 hide):** at the pull a background search
  looks for a NEW mesh component (vtable GRB.exe+45E2BD0) whose resource is the gun magazine piece's [piece+0x38]
  (baseline of the existing ones taken when the gun is first seen; the gun's component regions first, whole memory
  after 1.5 s; a whole-memory pass takes ~3 s), then its entity (pointer in the component, or a search for the
  component list [e+0x90]). Mode 1 writes the entity's transform block (EntityTransform: rows +0x40/+0x50/+0x60,
  position doubles +0x20) each frame from the off hand until the grip is let go; mode 2 sets +0x58 bit 0x02.
  Logs: `dropped magazine:` lines (found / how / offset / held N of M).

### Head riders, skip to the magazine drop (17:59 build)

- User (17:23 session, 70 fps cap): the helmet kept the animation's motion while moving and "finishing out" after
  stopping with the head still. Cause: the headgear entity hangs from bone 358, a child of the NECK; head sticks only
  placed the head bone. Now the neck's other children within 35 cm of the head (reference pose) keep their
  reference-pose offset from the placed head at point 6 (`head sticks: N of the neck's other children ride the head`).
- User: on the manual reload there's a pause before the game's animation ejects its magazine (like the old fire delay).
  New settings::kReloadFastForward (Reload group, default 6): the SKIP RAISE mechanism (extra animation component
  updates at point 2, HookedPoint) runs from the pull until the game hides the magazine piece itself (bit 0x02 = its
  drop), 1.5 s at most. To keep 0x02 readable our hide is bit 0x04 until then, 0x06 after. The piece now stays hidden
  from the pull until seated (showing it while holding the new one put it back in the gun). Log: `manual reload: the
  game's reload dropped its magazine N ms after the pull (M extra animation steps)`.
- User wants MOHW's grab-zone view (README "Grab zone view": holster rings, pouch, magazine box, seat dots) here when
  holsters are done.

### Head sticks REMOVED (18:15 build)

- User: turning "Head sticks to the view" off fixed the helmet moving with the animation; the head riders changed
  nothing. Head sticks is gone entirely: the setting, the point 6 head placement and riders, the camera read-back
  (neck + rest offset), stereo.cpp's pivot (SetHeadPivot) and the pivot timing log. The camera reads the head as before.

### Head sticks back with a neck mode; dropped magazine by entity diff (18:21 build)

- User: head sticks was wanted (without it the camera and the head mesh disagree in rotation); only the helmet
  motion with it on was the problem. Restored as an Int setting (0 off, 1 head bone as before, **2 the neck**,
  default 2): mode 2 writes the NECK's local position so the head (keeping its own local) lands at the pivot; the
  head and everything on the neck move as one and the separation is at the neck's base. The camera read-back builds
  the head's rest place from the neck's parent + refNeckLocal + refHeadLocal. Riders removed for good (18:06 log:
  the neck's children here were 365 (a lever, 1.67 m off), 366-373 within 11 cm of the head; riding them changed
  nothing). Log: `head sticks (mode N) placed it in N frames, up to X cm off its rest place` in the animation off line.
- **Live 18:06-18:08 (17:59 build):** skip to the drop worked: the game hid its piece 234-281 ms after the pull
  (120-216 extra steps). The resource search found 4 components sharing the gun magazine's mesh before and none new
  after 5 reloads: **the dropped magazine is a different mesh.** Pouch takes worked at 23-38 cm ahead / 5-8 cm below
  Spine2 (the user then set the zone to 48 / 5, which put it out of reach); the new magazine is invisible in the hand
  (bone write held 0 of N), so each was let go within a second.
- **Search v2:** the baseline and the whole-memory pass also list every entity (vtable GRB.exe+46A1368, sorted); after
  the game's drop + 0.4 s, new entities within 3 m are logged with their components (`dropped magazine: new entity`),
  the one with a mesh and the fewest components is taken, and its mesh resource is learned for the next reload's fast
  pass (also the regions where one was found).

### Dropped magazine found, reload timing, neck / hat bones (18:58 build)

- **Live 18:41-18:48 (18:21 build):**
  - Natural reload: the game hides its magazine piece (= drops it) **~844 ms** after the X (skip to the drop 0); with
    skip 6x / 12x: 234-281 ms.
  - **The dropped magazine:** a new entity (vtable GRB.exe+46A1368) 0.8-0.9 m from the player at floor height, 3
    components: a mesh (its own resource per instance: ids F001EE49 / F001ED92 / F001F04D), an animation owner
    GRB.exe+4645E28 and GRB.exe+4654960. Found by the whole-memory entity diff ~2.84 s after the pull. Mode 1 wrote it
    to the hand for 15 frames and **our transform write held in 14 of 14** (the user had let go by then).
  - Bug: at the first reload the fast pass (baseline unfinished) took the GUN's own magazine piece and mode 2 hid it
    (which also faked the game's drop at 16 ms).
- **Search v3:** by signature (a mesh + 4645E28 + 4654960, <= 6 components, within 3 m, not the gun, not found
  before, not in the last whole-memory pass), fast passes every ~5 ms over the regions where dropped magazines were
  found before (and the gun's), whole memory after the drop + 0.4 s otherwise. The resource search is gone.
- **New magazine shown:** at the pouch, mode 1 takes a dropped magazine found earlier (an earlier reload's, else this
  one's) to the hand each frame; seated, it's hidden (+0x58 bit 0x02) and dropped from the pool; let go, it falls.
  The mesh's offset from the gun's magazine bone is learned when one is found at the well (< 15 cm).
- **Head sticks read-back:** any camera bone in the moved bone's subtree gets the correction (live 18:35-18:38 the
  user swept "Head bone"; off the head bone our move fed back into the camera and ran to the 40 cm bound, so mode 2
  wasn't really tested).
- **Neck / hat:** neck = 159 (the Head bone's parent), chest 75 (Spine2), spine 74, hips 73 (the upper body's chain;
  the legs are a separate rig under bone 1 "Hips"). The hat entity hung from hash A8D41082 (bone 358 on 2026-11-28;
  8 more face bones now, so probably 366, a neck child 5 cm from the head); the build logs it (`the hat's bone`).
  With Animation off, **AnimKeepRoot = 1** keeps hips 73 animated, the base of hips -> spine -> chest -> neck -> head.

## 2026-12-02 19:32 build: RELOAD TRACE (where the dropped magazine is made)

Static, done first:
- The dropped magazine's constructors (dump VA -> GRB.exe offset):
  - 4654960 component: FUN_7ff6180e5220 = GRB.exe+C25220.
  - animation owner (4645E28): GRB.exe+AC9590, +ACAB50.
  - entity (46A1368): FUN_7ff6186148e0 = GRB.exe+11548E0 (FUN_7ff61861a4c0 = +115A4C0 likely the dtor).
  - mesh (45E2BD0): GRB.exe+5FF700, +600F10.
- None of them is stored anywhere in the dump as a pointer or an RVA except the unwind tables, so there's no type-registry slot to swap.
- Every visible caller of C25220 makes a DERIVED class (vtables 7ff61bb15b40, 7ff61bd04388, ...). FUN_7ff619760be0 (GRB.exe+22A0BE0) builds an entity plus a 7ff61bd04388 object, so it isn't ours.
- A plain 4654960 object is therefore made by code Ghidra doesn't see (likely Denuvo-hidden).
- Derived-class factory thunks have entries in the writable section at RVA 529C3D8 / 556C7B8: {20800, 0, 7FF61C7606B0, packed ids, ctor, 0...}.

Live trace (`settings::kReloadTrace`, dashboard Reload > "Reload trace (test)", on):
- These objects get vtable copies in which EVERY slot is a 159-byte stub:
  - the gun entity and all its components (mesh pieces included);
  - the weapon item, its firing component [item+0x190] and the weapon component;
  - the player entity.
- The stubs live in our 6 MB RWX block, with one unwind record registered by RtlAddFunctionTable.
- Each stub saves rcx/rdx/r8/r9 in the home area and xmm0-5 in its frame, calls RtSlotHit(ctx, this, ret), then jumps to the original function.
- A test program checked this: register, float and stack arguments pass through, m128 return values come back, and the manual RtlVirtualUnwind walker goes stub -> caller -> main.
- RtlCaptureStackBackTrace stops at the stub, so the trace uses its own walker.
- From the magazine pull (the game's X) for 3 s, each slot that was not called in the 1.5 s before is logged once, up to 200 lines: object, slot, function, thread, caller, stack.
- The found dropped magazine's entity and components are traced too; all of their first calls are logged.
- Our own vtable checks use ReadVt, which sees through the copies. Turning the setting off puts every object back on its own vtable.
- Log lines: "reload trace: +N ms <object> <ptr> slot +0xS = GRB.exe+F (...), called from GRB.exe+R; stack: ...".

## 2026-12-02 19:42 live: RELOAD TRACE result, the magazine drop code (static follow-up in analysis\reload_trace_funcs.txt, reload_drop_spawn.txt)

Every reload, 812-828 ms after the pull (the game's drop at 828-843 ms), the gun entity's slot +0x180 (GRB.exe+1196380, the attached-children list) was called from the magazine-hide path, and the weapon item's slot +0x178 (GRB.exe+2149BD0) from the drop step. Decompiled:

- **Reload action update**: FUN_7ff6197bdb90 = GRB.exe+22FDB90 (this = the reload action, float dt).
  - It is a vtable slot; the vtable entries are at dump 7ff61bd0e1b8 = GRB.exe+484E1B8 and 7ff61bef8d68 = GRB.exe+4A38D68 (two classes).
  - It times the reload from the rounds (+0x41b / +0x41e per-round times on the weapon data) and animation event 0x1000082.
  - While +0x15e is set, it runs the drop step.
- **Magazine drop step**: FUN_7ff619794ab0 = GRB.exe+22D4AB0.
  - Reload action fields:
    - +0x154 = the attachment slot; 8 = done.
    - +0x15c = armed (the step runs on the next frame).
    - +0x120 = the owner handle.
    - +0x128 = the drop data handle.
    - +0x130 = the magazine's transform source; +0x100 / +0x110 = its previous position / rotation, for the throw velocity.
  - Order of the step:
    1. HIDE the gun's magazine part: GRB.exe+22C1430 (this, slot, 1) -> weapon part object vt+0x278 = GRB.exe+3650210 (slot, hide) -> GRB.exe+288E130 -> GRB.exe+283AB10 (gun entity vt+0x180, the children list) -> GRB.exe+61DAE0 (child, visible).
    2. Get the weapon item (GRB.exe+2143060 = FUN_7ff619603060).
    3. Pick the dropped magazine's template from the slot's attachment data, item vt+0x178: GRB.exe+22B9D70 = FUN_7ff619779d70.
    4. **INSTANTIATE**: GRB.exe+116F550 = FUN_7ff61862f550 (template, &entity). It calls template->vt[0x18](template, 0, 0), which clones through code Ghidra doesn't see (why the constructors had no visible callers). Then it sets flags +0xB0 |= 8 and |= 0x800010, calls entity->vt[0x150] (init) and GRB.exe+11CC590 (entity, 0).
    5. Place it at the magazine's current transform: GRB.exe+296B30 (entity, transform, 1).
    6. Add it to the world with the magazine's velocity ((now - previous) / dt) and angular velocity: GRB.exe+11B4C30 on [GRB.exe+5A66390].
    7. Set +0x154 = 8.
- After the spawn, the dropped magazine's 4654960 component slot +0x250 (GRB.exe+C930C0) is called from the world update (GRB.exe+26999D <- +2600E4).

Uses (all allowed, no inline hooks):
- Find the reload action live (its vtable).
- Set +0x15e early to drop at the pull.
- Stop the drop with +0x154 = 8.
- Spawn a magazine on demand (the pouch) by calling GRB.exe+22B9D70 and then GRB.exe+116F550.

Live 19:47-19:48: four pulls logged no calls and no dropped magazine. The game's drop step didn't run in those, so the game itself didn't reload.

## 2026-12-02 20:27 build: head sticks at every edit point + RELOAD ACTION WATCH

- **Head sticks.** Live 19:5x: mode 2 behaved like mode 1, "Root, hips" off changed nothing, and the helmet has always turned with the head.
  - The head look rotation is written at every edit point. Head sticks was only written at point 6.
  - So the helmet (placed from an earlier stage) saw our rotation but the head's position before head sticks.
  - Head sticks now runs at every edit point.
- **Reload action vtables** (NearestRefs from the update slot entries):
  - dump 7ff61bd0e0f8 = GRB.exe+484E0F8 (ctor FUN_7ff6197430d0);
  - dump 7ff61bef8ca8 = GRB.exe+4A38CA8 (ctor FUN_7ff61aa2a180).
  - The update is at slot +0xC0 in both.
- **+0x130 is a BONE REFERENCE**, read by GRB.exe+AE1DD0 (position) / +AE1F40 (rotation) / +AE17A0 (transform):
  - +0: an animated owner's handle (resolved like ResolveHandle);
  - +8: a dword;
  - +0xC: the bone index;
  - +0xE: the skeleton generation, checked against [owner+0xC40]; otherwise looked up through [owner+0x1E8] by +8.
  - The position is read from [owner+0x200] (GRB.exe+A9FCE0 = FUN_7ff617f5fce0).
  - So the dropped magazine spawns at a BONE, with that bone's motion as its velocity.
- **Watch** (ReloadActionFrame):
  - Scans for the two vtables at weapon change, and at a pull when none are known. Logs each action's +0x120 / its +0x188 / +0xD8 handles against the weapon component / item / gun entity / player entity.
  - From the pull for 3 s: the player's actions' dwords +0x100..+0x17F, logged as they change.
  - The bone reference is resolved at first sight and whenever +0x154 / +0x15C change: whose owner (player / gun), bone index, name hash.

### Reload design (user 2026-12-02; to build after the watch)

Steps:
1. **Pull.** The gun's own magazine part rides the off hand. The game's drop is held off: the reload action's +0x154 = 8 until release; or, if the reload action only starts at X, X waits.
2. **Release away from the well.** The drop step is triggered (slot restored, +0x15e / +0x15c armed). The game spawns the magazine at the bone reference, with the hand's last-frame velocity, if that bone is the one we move. Otherwise the spawn's transform is set right after.
3. **Slide it back into the well instead.** It reseats; no reload, ammo unchanged.
4. **Pouch.** A NEW magazine object: template GRB.exe+22B9D70, then instantiate GRB.exe+116F550, held kinematic in the hand.
5. **Insert the new magazine.** This starts the game's real reload (ammo).

Keep a weapon state for bolt lock / charging handle later:
- magazine: in / out, rounds;
- chamber: round or empty;
- bolt: forward / locked back.

The insert reloads the magazine only. When the chamber is empty (the bolt locked back after the last shot), a bolt release or charging handle pull is what chambers. So the game's reload has to be split: the magazine's ammo on insert, the chambering on the bolt. Look for that in the reload action (+0x41b / +0x41e per-round times, and the ammo writes) when it's built.

## 2026-12-02 20:41 live (20:27 build) + 20:46 build

- **Head sticks at every edit point:** no visible difference (user). It now places the head every point; the 5 s log shows up to 24-30 cm off its rest place at times.
- **Reload action, live:**
  - A NEW reload action is created per reload (19CFC0A0710, then 19D38EB3410).
  - Its +0x120 resolves to the WEAPON COMPONENT.
  - The scan found it 1.2-1.5 s after the pull. The drop was already done by then: +0x154 = 8, and the bone reference was reset by GRB.exe+AF0ED0 (handle -> the null sentinel, +8 = FFFFFFFF, +0xC = FFFF). +0x128 was also the null sentinel.
  - Field values seen:
    - +0x100: the bone's last world position (e.g. -3831.9 2907.8 457.9).
    - +0x110: its rotation quaternion.
    - +0x148: a timer counting down 1/s from ~18.9 (the update: below 0, or +0x15f == 0, calls vt+0x80 = finish).
    - +0x14C: 2.635.
    - +0x158 = 0xA.
    - +0x15C..+0x15F = 01 01 01 01; +0x15C went to 0 at ~1969 ms.
- **20:46 build:**
  - The scan learns the pointer path from the weapon component / item / gun entity / player entity to the action (directly in the first 0x2000 bytes, or one pointer on), and logs it.
  - Each frame from the next pull, the action is read through that path, so it is caught before the drop.
  - Root: its own keep toggle ("Root", bone 0 only; "Hips" is now the old "Root, hips" button). Off = held at rest: position 0, rotation = the nearest quarter turn about +Z.
  - Every 5 s the log has the animation's root position range and its largest turn off the facing.

## 2026-12-02 21:20 build: ROOT MODE + reload action STACK CATCH

**Root (live 21:00-21:04 log).** Bone 0's local z is the PELVIS HEIGHT: 82.6-94.2 cm standing / crouching (standing
~93.5, crouch ~79-83), 53-105 cm in a vault / climb; x / y within +-23 cm; turned up to 69 deg off the model's facing in
a vault (2.5-35 deg otherwise). The old "Root" keep toggle held it at position 0, so the hips dropped ~0.9 m into the
floor. Replaced by the Int `RootMode` (Skeleton tools; with Animation off) + `RootSmoothMs` (default 250):
- 0 animated (the game's).
- 1 held: x / y 0, rotation = the model's facing (nearest quarter turn, kept through turns past 45 deg: a new quarter
  only once within 20 deg of it), height = the animation's.
- 2 the same, height smoothed (time-based exponential, tau = RootSmoothMs).
- 3 root animated; each top bone of the neck part (part 3, parent in another part) gets local' = P^-1 * D * P * L with
  D = held(mode 2) * root^-1, so the neck / head / camera sit where mode 2's root would carry them while the body
  keeps the root's motion. Bones still holding our write start from the remembered local (several edit points).
- Log: `root: ... mode N ... (held at N edit points; neck part put back at N, up to X cm; smoothed height Z cm)`.

**Reload action (live 21:05-21:06).** The heap scans at the pull ran 1.3-2.2 s and found 0 of the player's: the
action lives only through the reload (~0.8 s to the drop). The "ms" in the scan lines is the scan's own duration.
STACK CATCH: within the 3 s trace window, each stub call (once per calling site) scans the calling thread's stack (32 KB
up) for a pointer whose vtable is GRB.exe+484E0F8 / +4A38CA8 (also q-8 for the second vtable: the live scans show the
pairs 8 apart), accepted when +0x120 / its +0x188 / +0xD8 resolve to the player's weapon component / item / gun entity
/ entity. It then logs `CAUGHT`, the +0x100.. dump and the bone reference, and the game thread learns the path
(LearnReloadActionPath) for the next reload. The window-close line now gives the stub calls in the window, which tells
apart "the traced copies aren't called" (0) from "every slot was called within 1.5 s before" (the 21:05 windows
logged 0 calls).

## 2026-12-02 21:47 build: ROOT MODE 3 through the camera + the reload action CAUGHT

**Root mode 3 live (21:27-21:28).** Third person (no head sticks: "placed it in 0 frames"): "the body is animating
exactly as intended but the head looks like it's on a gyro stabilizer" (user). First person: "all the root bone motion,
regardless of smoothing". Cause: HEAD STICKS mode 2 builds the view from the neck's PARENT (the chest, on the animated
root) + the neck's rest offset (ExactHeadPoint), then moves the neck there at every edit point (ApplyPoseEdits), so it
undid the put-back. Fix: the hook stores D (IkShared rootDq / rootDp / rootDTick). ExactHeadPoint applies D to that
rest place, and to the read's neck-part top bones where they are still the graph's (rotation not our write). The
hook's 40 cm head-sticks bound is measured from the D-moved rest. Mode 3's own put-back now takes position and rotation
each from the remembered base, because head sticks re-places the position after it.
**Root input.** At the later edit points the root read back was our own write (the smoothed height logged 96 cm, above
the animation's 94 cm max: a body offset). Now the animation's root is taken at the capture point (point 0), and
wherever the buffer still holds our last root output (IkShared rootLastOut, after the body-offset applyRel) that capture
is used. The smoothing steps once per frame at point 0.
The log line adds "the camera: moved by D at N reads, the read's neck part moved at N".

**Reload action CAUGHT (live 21:40, STACK CATCH).** Each pull: the player's action (vtable GRB.exe+484E0F8) is on the
stack +0x230 above a call from GRB.exe+21533E8 at +172 ms; +0x120 -> the weapon component. Path learning found NO
pointer to it in the ids' first 0x2000 bytes (or one pointer on): it is held elsewhere (a list walked by the function
around GRB.exe+21533E8). Fields before the drop: +0x154 = 8 (idle), bone ref empty (null sentinel), +0x148 = 20.0
counting down, +0x14C = 1.0, +0x15C.. 00 00 00 01 -> 00 01 01 01. THE DROP IS ONE FRAME at +828..844 ms: +0x100..+0x10C
= the magazine's world position (-3836, 2920, 458), +0x110..+0x11C its rotation, +0x128 the drop data handle,
+0x130 the bone reference = the GUN's animated owner (vtable 4645E28), bone 11 of 33 (hash B1EAD5FE, parent 10 = our
"wb-Magazine bone 11, moving bone 10"), +0x154 = 0, +0x15C byte 0 = 1 (armed). The very next frame (12 ms) everything is
reset and +0x154 is back to 8. Next for the redesign: the action is known 650 ms before the drop, so a per-object vtable
copy on it (update slot +0xC0 = GRB.exe+22FDB90) can hold or release the drop. Decompile 22FDB90 / 22D4AB0 for the arm
conditions first. Then on release, write +0x100/+0x110 = the hand's previous transform for the throw velocity.

## 2026-12-02 21:58 build: MAGAZINE DROP HOLD (kMagDropHold, Reload column "Magazine drop", default 2)

**The drop step GRB.exe+22D4AB0** (FUN_7ff619794ab0, analysis/reload_trace_funcs.txt), called by the action update
GRB.exe+22FDB90 while +0x15E != 0. The update also counts +0x148 down by dt and calls vt+0x80 (finish) when it goes
below 0 or +0x15F == 0.
- +0x154 == 8: nothing. Otherwise, if +0x15C == 0 it only sets +0x15C = 1 (arms) and returns.
- Next update:
  - hide the gun's magazine piece (GRB.exe+2241430);
  - if +0x128 (drop data), the bone reference +0x130 (valid by GRB.exe+AE8800) and +0x120 resolve, the item's
    template (vt+0x178) is instantiated (GRB.exe+22B9D70);
  - velocity = (bone pos GRB.exe+AE1DD0 - +0x100) * (1/dt); spin from +0x110 vs the bone rotation (GRB.exe+AE1F40)
    through GRB.exe+C6A190;
  - placed at the bone transform (GRB.exe+AE17A0 / +AE16E0) and added to the world (GRB.exe+11B4C30 on
    [GRB.exe+5A66390]);
  - then +0x154 = 8, +0x128 released, the bone reference reset (GRB.exe+AF0ED0: handle released, +8 = -1, +0xC = 0xFFFF).
**Bone reference** = {+0 a refcounted handle object (null sentinel GRB.exe+5968418): [h] = the animated owner, [h+8] its
count, [h+0xC] < 0 = valid; +8 the bone's name hash; +0xC the index; +0xE the generation vs [owner+0xC40], else
looked up by hash via [owner+0x1E8]}. The readers read [owner+0x200] (rebuilt first if [owner+0xC4C] < 0).

**The build (MagDropFrame, run from ExactHeadPoint right after IkFrame, g_ikMutex free).**
- With a drop pending on this pull's action (STACK CATCH -> g_mdAction), while the off hand has the pulled magazine
  (ManualReloadFrame publishes g_mdWantHold / g_mdOff):
  - +0x15C is written 0 each frame (the update re-arms, never drops);
  - +0x148 is kept >= 5 s;
  - +0x100 / +0x110 are refreshed from the bone through the game's readers (velocity = one frame's motion).
- On letting go: +0x15C = 1, so it drops at the next update.
- Mode 2 also moves the bone reference to the off hand's Prop_LeftHand / Prop_RightHand (IkShared propHand, its hash
  from boneHash), through a handle object to the player's animated owner. That handle comes from a memory scan at each
  new owner (MdHandleScanThread: [p] == owner, count 1..1e6, flags < 0); candidates in the gun handle's block come
  first, and each is checked with GRB.exe+AE8800 and read back.
- The new handle gets +1 on its count (the drop's reset releases it); the gun's loses 1 unless that would reach 0
  (then a leak, never a free).
- Until the drop, an earlier dropped magazine from the pool stands in, in the hand (placeInHand), hidden at the let-go.
  The dropped-magazine search restarts at the let-go.
- The trace stubs stay on while this is > 0 (the STACK CATCH needs them); their call logging only with Reload trace.

## 2026-12-02 22:37 build: MAGAZINE DROP HOLD -- the action's finish held

**Live 22:10-22:11 (mode 2 once, then mode 1 from 22:11:13).** The catch, the event, the retarget and the hold all worked.
- Retarget: the bone reference was moved to Prop bone 104 (hash 85562B5C) through handle 7FF4C5F95798, the only
  candidate (count 776, flags 80000000, in the gun handle's block). The handle scan took 3.25 s at load.
- Hold: +0x100 / +0x110 were refreshed from the hand.
- But ~1.1 s after the drop event (~1.9-2.0 s after the pull) the action read as freed: the update calls vt+0x80
  (finish) once +0x15F goes 0. The pending drop was lost, so nothing dropped. User: "grabbing the mag made it work like
  it has from the start, though the magazine does seem to drop/disappear instantly".
- Writes into the freed action went on while its vtable still read right. Now guarded: stop when +0x120 no longer
  resolves to the weapon component it had.

**Fix.** At the catch the action (vtable GRB.exe+484E0F8) gets a copy of its vtable whose slot +0x80 (MdFinishHook)
returns at once while the drop is held, and calls the game's finish otherwise. On release the next update runs the drop
step first (it drops) and then finishes through the game's own. IsReloadActionVt accepts the copy.

**Still open.**
- The pouch magazine is invisible and there is no stand-in: the dropped-magazine search has found nothing all session
  ("not found", 7 new entities within 3 m but none with the signature), so the pool stays empty.
- User 2026-12-02: the LEAN is the cause of the head glitching while moving and moves the camera a lot when on. The
  reference-pose / zero-pose writes cause hard flash frames of meshes. Next session: re-examine every way we
  manipulate the player bones.

### Bone edits: one stage per frame, base facing, root faces the camera (2026-12-03, 07:17 build)

- **The pipeline as it was (read back from the code):** the eight hooks run `ApplyPoseEdits` after their original. Live
  order each frame (22:31): **1 2 | 0 3 | 4 5 6**: graph +0x50 inside component +0x270 (main update), graph +0x58
  (capture) inside component +0x280 (bones update), graph +0x60, `GRB.exe+AB9800` ([owner+0x200] converted back over
  the whole local pose), graph +0x68, all inside component +0x168. The clip component's +0x280 (point 7) has 0 calls.
  Every edit (Animation off's reference pose, root, body offsets, torso / lean, shoulders, neck, head lock, head
  sticks, arm IK, socket) was re-solved and written at all 7 stages; gun drive and the model-pose mirror at point 6 only.
- **EDIT AT THE LAST STAGE ONLY** (`kPoseEditLastOnly`, Skeleton tools "Edit bones at last stage only", default on):
  edits are solved and written once, at point 6. The capture stage runs the steps before the capture DRY (writes land
  in a scratch copy of the bones), so the clean head / hands / root are what they were. Root mode 3's put-back is
  skipped in the dry run. Off = the old every-stage behaviour (A/B for the flash frames, head glitch, and anything --
  the helmet, 2026-12-02 -- that reads the pose before the last stage).
- **Root facing** is now the constant 90 deg (`kRootBaseFacing`): the nearest-quarter-turn rule could snap the held
  facing 90 deg in one frame.
- **ROOT FACES THE CAMERA** (`kRootFacesCamera`, test, "Root faces camera (test)": 1 the game camera's yaw from
  stereo.cpp `SetCameraYaw`, 2 the headset's `g_headTarget`): root rotation = Rz(camera yaw in the character's frame +
  90 deg), position untouched; with or without Animation off. Hold root while firing then holds only the position.
  User question: does the root or the capsule decide the movement-facing animation (back input turns the character;
  ADS strafes / backs up)?
- **Removed:** the ADS head hold's body shift (`SetAdsBodyShift`, `g_adsShiftWorld`); the ADS head hold itself stays.
- **Renamed:** "Kept hips: height only" -> "Lock hips lateral movement" (ini key HipsHeightOnly unchanged).
- **Next (user):** find the game's ADS function and the firing root-motion animation's trigger and stop the animation
  change there (toggle first), the logic still running; replaces Hold root while firing.
- Log: the "pose edits:" line now says where edits are written and the root-faces-camera writes.

### Live 07:2x-07:4x (07:17 build) and the 07:51 build (2026-12-03)

- **User, live:** with "Edit bones at last stage only" no more flashes of other poses; vaulting and running cause no
  glitches. Root mode 3 with smoothing +250 ms smooths the hat's movement. Lean off: head sticks 0 = the hat stays on
  the head; 1 / 2 = the hat follows the camera but takes movement animation. Lean on, head sticks 0: turning the head
  moved the head mesh away from the camera in the turn's direction.
- **Root faces camera (user):** ADS has no separate locomotion animation (the legs are hidden in ADS); with the root
  held to the game camera the game still plays its turn-to-face-the-direction animation without turning the mesh,
  then the forward animation, so no lateral / backwards animation exists. ADS seems only to switch the root's rotation
  to the movement-direction behaviour (so strafing / backing up look right). With the root held, the head still turns
  toward the movement direction.
- **07:51 build:**
  - LEAN from the head point: the headset less the eye offset (Eyes forward / above) turned with it; the reference
    is the recentre spot's head point looking level. Turning the head no longer reads as a lean.
  - Removed: the weapon socket (Prop_RightHand to the controller without Arm IK) and its log lines; the ADS head hold
    (`kAdsHoldHead`, user: the camera stayed put in ADS with it off).
  - HOLD ROOT WHILE FIRING is hip fire only: the VR trigger outside ADS starts it, LT / AdsWanted / the ADS flag end it.
  - SUN TILES: nothing was caught all session (07:21-07:40, render scale 1.75: "no tile-classification constants").
    Suspect: the candidate cache by resource pointer kept a freed address's "no" (render size changed twice while
    loading). The cache is gone (GetType / GetDesc every call); the "none" log line now counts all 1280-byte constant
    buffer writes, to tell a missed buffer from a filtered one.
- **TODO (user):** refactor the dashboard layout of the animation / body settings (the user wants the game up to
  review them first).

### 08:21 build (2026-12-03): dashboard layout, Animation off always on, lean eye orbit, sun tile match

- **Dashboard (Body column, user's layout):** First person (both halves joined, + Head bone) / Skeleton (Lock hips
  lateral movement, Hold root while hip firing, Root mode, Root height smoothing) / "Preserve Animation For:" grid /
  Lean / Head look / Arm IK / Gun / Body / Hands / Hide body meshes / Skeleton tools at the bottom (Pose source, Root
  faces camera (test), mesh list, skeleton viewer, bone list).
- **Removed settings:** `AnimationOff` (now `constexpr true`: every part not preserved takes the reference pose; all
  preserved = full animation) and `PoseEditLastOnly` (last-stage editing permanent). Defaults now the user's tested set:
  preserve hips, legs, gear, fingers; Root mode 3, smoothing 500 ms.
- **Lean eye orbit (user: with lean on and head sticks off the head mesh translated around the camera when turning
  the head):** stereo.cpp turned the eye offset about the head pivot only with Positional head OFF, because the
  headset's position carries the real neck swing. The lean zeroes the headset's horizontal offset, so with lean on
  nothing swung the eyes horizontally. Now the turned offset's x / y apply with lean on too (z only without
  positional head). Hand targets ride the same point.
- **Sun tiles, 08:02-08:16 (07:51 build):** ~1430 writes of 1280-byte constant buffers per 10 s, none matched. Likely
  cause: the recognition needed tileCountAndSizeFloat == tileCountAndSize exactly; at render scale 1.75 an eye is
  3780 px high = 236.25 tiles of 16 (the float may be the exact quotient, the int rounded up), at 2.0 every count was
  whole. Now a float count within (int - 1, int], sizes exact; the "none" line logs the last rejected tile-like ints
  and floats.
- **Choppy turning (user):** RootFacesCamera was still 1 all session (708-812 writes per 5 s). Suspect it first.
- **Head facing (user):** the game has no head facing of its own -- the head faces the body plus an additive look
  animation -- so some layer of head / neck bones follows the movement direction independently of the root (why the
  head turns toward the movement direction with the root held, and the movement animation reaching the hat with head
  sticks 1 / 2). Not yet found.

### 08:28 build: BONE MOTION LOG (test, Skeleton tools "Bone motion log (test)")

- User: the head has no facing of its own (body facing + an additive look), so some head-chain layer follows the
  movement direction apart from the root; "start from the head and capture down the furthest parent that moved".
- At the capture point (graph +0x58, the animation's pose before our edits), for each bone from the head down its
  parent chain to the root: its OWN rotation against the reference pose as model-space yaw (P * (L * Lref^-1) * P^-1,
  P = the parent's animated model rotation, so a parent's turn isn't counted twice), averaged per movement sector,
  and its local rotation / position change per frame, still vs moving. The movement comes from IkFrame: the player
  position's velocity in the character's frame; still < 0.2 m/s; over 1 m/s forward within 30 deg, left / right
  60-120 deg, back past 150 deg.
- Every 5 s: "bone motion (head down its parents, 5 s)" with the frame counts per sector and the furthest parent that
  moved (turns > 0.05 deg or shifts > 0.02 cm per frame while moving, or own yaw differing > 1 deg between sectors),
  then one line per bone from the head down to it.

### Live 08:43-08:48 (08:28 build) and the 08:53 build

- **Head chain (live):** Head 160 <- Neck 159 <- Spine2 75 <- Spine1 74 <- Spine 73 <- root 0. The spine hangs from the
  ROOT directly; the Hips bone is not in the head's chain. Running: every chain bone turns 0.7-1.6 deg per frame (the
  run cycle), the root shifts ~0.35 cm per frame; own yaw while running forward: Head -2.7, Neck +2.2, spines ~0,
  root +89-91 (its 90 deg base). Standing: Head +8.4.
- The 08:28 logger sorted directions against the CAPSULE: every moving frame was "forward", because outside ADS the
  capsule turns to face the way it moves. 08:53: directions against the game camera's yaw, the capsule's yaw against
  the camera per direction is logged, the whole chain is printed, and the furthest bone whose own yaw follows the
  direction (> 2 deg between directions) is named.
- **User:** with head sticks off, Eyes forward 9.2 / above 6.75 cm centre the head on the view in pitch too (a little
  drift only at the pitch extremes). The view hitching was the headset on low power (stick turning smooth).
- **Sun tiles:** no "none" line all session in the 08:43 log (LogLevel 1 hides the matched line), so the constants
  are being caught since the 08:21 tile-count fix.

## 2026-12-03 09:57 build: head turn limit from the faced root

- Bone motion log 09:48 (RootFacesCamera 0, but the logger reads the animation's pose at point 0, before any of our
  edits, so 0 vs 1 does not change its data): the CAPSULE swings to the movement direction outside ADS (yaw from the
  camera: fwd ~0..+13, left +94..+104, right -78..-97). No head-chain bone turns by direction (Head's own yaw -1..-11
  with no left/right sign flip, Neck / Spines within +-3-4 deg, the root 87-94 in every direction). So there is no
  animated "head faces movement" layer; the head follows the capsule frame.
- Root faces camera 1 disparity (body faces the camera, head turns with the capsule): ours. The head lock's rel =
  conj(capsule) * headset was clamped to Head turn limit (HeadLookMaxDeg, ini 90) measured from the CAPSULE. Strafing
  puts the headset ~90 deg off the capsule, backing up up to ~180, so the clamp scaled the head back toward the capsule.
- Fix: RootFaceYaw(frameRot, &yaw) shared by ApplyPoseEdits (faceQ) and IkFrame; with Root faces camera on the limit is
  measured from the faced root (rel' = Rz(yaw)^-1 * rel, clamp, Rz(yaw) * rel'). New 5 s log line "head lock: the turn
  limit ... held the head back in N frames, the widest asked X deg".

## 2026-12-03 10:31 build: the throw from the controller, the gun's magazine on the hand

- Settings: "Lock root to camera forward" (ini RootFacesCamera) and Pose source moved to Skeleton.
- **Live (user, 22:37 build):** the finish hold WORKS: the let-go drops the game's magazine from the hand. But it fell
  with no velocity; the pulled magazine vanished at the pull; nothing showed at the chest (seating still worked).
- **The throw.** Drop step GRB.exe+22D4AB0: velocity = (bone pos now, GRB.exe+AE1DD0 - +0x100) * (1/dt); spin from
  +0x110 vs the bone's rotation (GRB.exe+AE1F40 -> GRB.exe+812A190). Nothing stores a velocity. MagDropFrame copied the
  bone into +0x100 / +0x110 in the let-go frame and the bone hadn't moved by the drop's update -> 0. Now (user: the
  controller's velocity, not the bone's) at the let-go: +0x100 = bone - v * dt, +0x110 = conj(step) * bone rot, with v /
  step from the off controller's world poses (HAND HISTORY: SetHandTargets samples, QPC time; >= 45 ms window), dt =
  the smoothed game frame (MagDropFrame call period). Log: "the throw: the hand's X m/s (...), spin N deg/s, game frame
  N ms". If it comes out doubled (the bone also moved one frame by the drop), drop the extra frame.
- **GUN MAGAZINE IN THE HAND.** The frame-callback write of the gun's bone 10 held 0 frames (17:24): the gun's own
  animation rewrites it. Now the gun entity's animation component (getter GRB.exe+1192620: [[gun+0xA8]+0x10] into
  [gun+0x90]; +0xF0 = the gun's owner, vtable GRB.exe+4645E28) gets the PLAYER's component vtable copy (same class
  GRB.exe+4646620, else logged and off); HookedPoint, for that object, applies the target (bone 10 in the gun's model
  frame = root^-1 * hand * grabOff) after component +0x270 / +0x280 / +0x168, local [owner+0x1F8] and the subtree in
  [owner+0x200]. A reload-trace stub copy of the same class is taken over. ManualReloadFrame: the piece stays SHOWN and
  rides the hand from the pull to the let-go (then hidden, the game's held drop takes over), and from the pouch grab to
  the seat (bits 0x06 cleared against the game's hide). The dropped-magazine search / stand-in / pool are skipped while
  the hook is on (kept for now; remove once this works). Logs: "gun magazine in the hand: gun ... hooked" (or why not),
  and on let-go / seat / drop "at the gun's stages (component +0x270 N, ...; N failed)".
- Not done: letting go of a NEW magazine (from the pouches) just hides it (no drop); reseat; bolt / charging handle.

## 2026-12-03 10:42 build: gun magazine after the player's stages, throw strength, full-magazine pull

- **Live 10:35-10:36 (10:31 build).** Throw works (0.9-3.2 m/s logged, spin 140-1300 deg/s); user wants it +50%. No
  visual change for the magazine: "gun magazine in the hand: ... no animation component on the gun entity" -- the gun's
  [[gun+0xA8]+0x10] index is 0xFFFF / no table, so the gun's pose isn't updated by an animation component of its own
  (the getter GRB.exe+1192620 has nothing). The gun's owner (vtable GRB.exe+4645E28) is a component on the gun entity.
- **Hidden velocity flag?** No: the drop step's velocity is exactly (bone - +0x100) * (DAT_7ff61b9f8250 / dt) with no
  other scale; the spawn request (GRB.exe+11B4C30) gets it as is. Our 45 ms average under-reads the release peak.
  New setting **Throw strength** (Reload, kMagThrowScale, default 1.5): the controller's velocity times it (spin as is).
- **Gun's bone after the PLAYER's stages:** GunMagApply also runs after each player point (HookedPoint, after
  ApplyPoseEdits). The frame callback compares the bone with the last write; once one survives for this gun
  ("gun magazine in the hand: our write ... survived to the frame callback") the piece is shown on the hand, else the
  old hidden behaviour. Logs on let-go / seat: "player's <point> N ... survived N of M".
- **Who poses the gun (diagnostic, once per gun when it has no animation component):** every component of the gun and
  of the player entity, and the player's owner / animation component / graph, with the offsets in their first 0x800
  bytes that hold the gun's animated owner ("who poses the gun: ...").
- **Full magazine (live 10:36:05 / :12):** grab + release right after seating: the game ignored the reload (no action,
  no drop, no sound / HUD) but we went to Empty with the piece hidden. Now no reload action caught 1.5 s after the pull
  (drop hold on; 3 s without a drop seen with it off) puts the magazine back (Idle, shown, fire unblocked).

## 2026-12-03 11:08 build: magazine frozen in the hand, drop from the magazine, flight, skip to the pending drop

- **Live 10:55-10:57 (10:42 build):** the gun's magazine rides the hand. Our write after the PLAYER's stages survived to
  the frame callback in every frame (206 / 206 ...): the gun's pose is written inside the player's animation (the gun
  entity has no animation component; its owner [15] vtable GRB.exe+4645E28 holds itself at +0x428 / +0x468; nothing
  of the player's holds it). User: the magazine shows from the well and from the chest, works on the pistol too; but the
  reload animation plays on it in the hand, and an early let-go hid it until the drop event (~830 ms), which then
  spawned it at the hand. Full-magazine revert worked ("didn't start a reload ... 1515 ms").
- **Approach (user: "stop animations from playing and control their state ourselves" for the magazine and ADS):** the
  game's logic waits on the graph (reload drop / finish are animation events; the ADS flag [player+0x148] sets at the
  raise's end), so the graph keeps running, unseen: every visible bone is ours (Animation off for the body, the gun's
  magazine subtree now), and the timing is ours (extra graph steps to reach an event now; the action held to wait).
- **MAGAZINE FROZEN IN THE HAND:** the moved bone's whole subtree (wb-Magazine ...) gets its rest locals (captured at
  Idle) at each stage write while the magazine is off the gun.
- **Drop from the magazine:** with the piece following, MagDropHold 2 no longer retargets to the Prop bone: the drop
  spawns at the gun's wb-Magazine, i.e. exactly where the visible magazine is.
- **MAGAZINE FLIGHT:** at the let-go the piece flies on in the world (hand velocity x Throw strength, the hand's spin,
  gravity, a rough floor at the player's feet) until the game's drop: MagDropFrame takes the flight's velocity / spin
  and freezes it; two frames later the piece is hidden (the drop step hides it anyway). 4 s cap. An early let-go
  (before the drop event) now keeps flying instead of vanishing. A pouch grab ends a flight.
- **SKIP TO THE DROP** (ReloadFastForward) now stops when the drop is pending (MagDropFrame), not on the game's hide
  (which never comes while held). The user's ini has it 0.

## 2026-12-03 11:19 build: ADS WATCH (what moves the rifle to the camera)

- User: "The arm bones bring the rifle to center on the camera ... find the logic in the functions to neutralize".
- Read back: the eyes AND the hand targets both hang off the same head point (stereo.cpp: head bone of [owner+0x1F8]
  walked, placed with the entity; targets = head point + game*undo*(controller - headset)). Live 10:55 SHOT MOTION
  (ADS press): both hands stayed within 2 cm of their targets at the frame callback, the gun link stayed on bone 468.
  So in the pose arrays nothing pulls the arms; the visible pull is somewhere those numbers don't cover.
- Toggle watch 10:55:31 (ADS press): component [49] (vtable `GRB.exe+46C7978`) +0xE0..+0xE8 goes 0 -> a ~1.1-long
  vector (-0.35, -0.99, -0.29), changing per frame; component [44] (vtable `GRB.exe+4A350F8`) +0x50..+0x60 likewise
  (+0x5C -1.34 -> 0, +0x60 0 -> 0.60). Aim-direction / aim-target candidates for the ADS alignment.
- **ADS WATCH** (game.cpp `AdsWatchFrame`, at the frame callback): from 0.3 s before an LT press / the ADS flag to
  1.2 s after, per frame, measured from the eye midpoint (`g_eyeWorld`): R / L hand bone, its target, the hand-target
  gap, the head bone, the gun's node [node+0x20], node from its bone (468), eyes off the bore line (cm) and the angle
  off the barrel. First 6 presses. Log lines "ads watch N ...".

### Live 12:03 (11:19 build): ADS WATCH result; 12:13 build: graph / ammo watch, pouch magazine

- **ADS WATCH, press 1 (12:03:04):** from the eyes, the targets stayed put (R 50.5, L 56.8 cm), the head bone stayed
  11.2 cm away, the gun node sat on bone 468 (0.0 cm). From +234 ms (the shouldering) the HANDS left their targets:
  R 9.8 cm, L 15.6 cm short, pulled toward the eyes (R 50.5 -> 43.1, L 56.8 -> 45.4), held for the whole ADS. Arm IK
  in that period: "reach 1.26 / 1.19 of the arm" (targets out of reach), forearms still ours at the callback.
- **Cause:** the root line for the ADS period: the animation's root went to y -17.7..-5.0 cm (back), z 85.4..90.3 cm
  (down from ~93.5), turned up to 39 deg -- the ADS stance's root motion. RootMode=3 keeps the animated root and only
  puts the NECK part back ("up to 18.3 cm"), so the head / eyes stay while the shoulders slide ~15 cm back and 8 cm
  down: the targets fall out of reach and the hands stop short, toward the camera. The camera itself does not move to
  the gun (head-to-eye constant).
- **[player+0x148] is a POINTER** set on ADS (0x7FF475E884D0; the gun entity +0x148 gets one too), not a flag. ~15 ms
  after LT the animation owner (component [48], vtable `GRB.exe+4645E28`) +0xB8 0xF6D -> 0x76D (bit 0x800), i.e. at the
  start of the stance, ~330 ms before +0x148.
- **12:13 build:**
  - TOGGLE WATCH now also reads the player's animation graph (`g_graphHook.object`) and animation component
    (`g_compHook.object`), 0x800 each, plus up to 48 heap objects each points to in its first 0x400 bytes (0x200 each);
    and the gun's weapon item and firing component (0x800) -- for the graph input that turns the ADS stance on, and the
    ammo dword (steps down per [trigger] shot) for a reload without the game's reload (no HUD symbol / sounds). Cap 1500 lines.
  - POUCH MAGAZINE: in the empty state with the hand empty and no flight, the gun's own magazine piece rests on the
    pouch (as in a level gun along the body's forward, magazine centred on the pouch zone), hide bits 0x06 cleared; a
    grab there keeps it where it is in the hand (grabOff from the pouch pose). Before the first pull the magazine is
    still in the gun, so nothing on the pouch then.

### Live 12:25-12:27 (12:13 build) and the 12:31 build: finish at the seat, event diff

- **Live:** the pouch magazine shows (user); seated before the game's reload ended it doesn't count (user: "can't be
  seated before the reload finishes"). The toggle watch filled its 1500-line cap from the graph objects in 9 s (590
  graph lines, 331 from graph +0x070 ->, 188 from +0x138 ->, ...), before any ADS: nothing usable for ADS / ammo.
- **Reload action update `GRB.exe+22FDB90`** (decompile in analysis\reload_trace_funcs.txt): while +0x15E (drop armed)
  it runs the drop step, then the float timer **+0x148** -= dt; when it goes below 0 (or +0x15F == 0) it calls the
  action's **finish vt+0x80** and returns. Separately, once (+0x160) on animation event 0x1000082 it sets the timing:
  rounds to load (`GRB.exe+2259D20`) x per-round time (weapon data +0x41B / +0x41E) x +0x14C, + data +0x35C when the
  chamber is empty, passed to `GRB.exe+2ABD720`.
- **12:31 build:**
  - FINISH AT THE SEAT (`g_reloadSeatPending`): MdFinishHook holds the finish from the pull while the magazine is out
    (empty / holding a new one); at the seat the action's timer +0x148 is set to -1, so its next update finishes.
    Log: "finish at the seat: the reload action ... ends now (its timer read N s ...)".
  - EVENT DIFF (in ToggleWatchFrame; graph objects no longer logged per change): per ADS press (LT held >= 1.2 s,
    then released >= 1.2 s) the dwords steady before / in / after ADS that differ only in ADS, scored over presses;
    per trigger pull the dwords (1..2000) that stepped down by 1..10 in 0.25 s, scored over pulls. Log "event diff:".

### Live 12:36-12:37 (12:31 build) and the 12:42 build: early pouch grab, seated hold, ADS stance candidates, ammo is obfuscated

- **Finish at the seat works** (the action's timer read 16-19 s at each seat; set to -1). **Early pouch grab** (user: a
  second magazine flew out of the hand, then the hand's vanished and slid into the well): the pouch grab came before the
  game's drop event (~830 ms after the pull), so the drop spawned from the hand (it's the gun's piece now) with the
  hand's speed and hid the piece; after the seat the reload animation, still running, slid the piece in.
- **12:42 build:** an early pouch grab sets `g_mdCancelDrop`; MagDropFrame writes +0x154 = 8 when the drop comes (no
  spawn, no hide). SEATED HOLD: 2.5 s after the seat the moved bone is written at its rest place (and the idle rest
  capture waits), over the reload animation. The user's ReloadFastForward is 0 (default 6): at 12 the drop event comes
  within ~0.1 s of the pull, so the game's own dropped magazine leaves the hand at the let-go.
- **EVENT DIFF, 3 ADS presses agreeing (94 dwords):** the player entity +0xB4 bit 0x200, +0x148 / gun +0x148 pointers;
  animation owner (vtable `GRB.exe+4645E28`) +0xB8 bit 0x800 cleared; the animation component (heap vtable = our copy)
  +0xA0 byte 1 -> 0; player graph +0x144 / +0x194 / +0x19C pointer bytes; **graph +0x400.. state records, 0x18 apart:
  {+0 state id, +4 flags}: ids 0x7F9 / 0x76D -> 0x129C / 0x3D9 (the ADS stance states)**, +0x400 0x10 -> 0x11; the
  same records mirrored at [graph+0x70] +0x08..; [graph+0x20] +0xD2 byte 0 -> 1; [graph+0x30] +0x94 0x153 -> 0;
  [graph+0x38] +0x38 2 -> 5, +0x44 0x2A -> -1, +0x48 0x2A -> 0.
- **ADS STANCE TEST** (Body, "ADS stance block (test)", `kAdsStanceTest`): 1 [graph+0x20]+0xD2 held 0, 2 [graph+0x38]
  +0x38 held at its non-ADS value, 3 the owner's +0xB8 bit 0x800 held set, 4 the component's +0xA0 held 1; written at
  the frame callback and before the graph's main update (HookedPoint point 1). Log "ads stance test N: W writes, F
  found the game's other value". Judge by the ADS watch's hand-target gap.
- **Ammo is obfuscated** (why the shot diff found none; its "every pull" hits were refcounts at entity +0x138): rounds
  in magazine idx = `GRB.exe+21448F0`(item, idx) = Dec(item + 0x1E8 + idx*0x28) + Dec(item + 0x198 + cur*0x28), cur =
  `GRB.exe+2146EF0`(item) (item+0x190 handle -> vt+0x40(0xC8B69C2D) -> vt+0x140). **Dec = `GRB.exe+1A52020`**: a
  5-qword record {4 byte pointers, key dword at +0x20}; value = key ^ bit-interleave(byte0..3) (bit 4j+m = bit j of
  byte m). Capacity `GRB.exe+214A890`(item, idx); rounds to load `GRB.exe+22B9D20` = capacity - rounds. Writing it means
  encoding through that scheme -- the game's own finish (vt+0x80) does the refill instead.

## 2026-12-03 12:54 build: no game reload animation (the reload's logic, not its animation)
- Reload action (vtable GRB.exe+484E0F8) start, slot +0xB8 = GRB.exe+22F2CC0. It asks for the reload animation with
  GRB.exe+AF64A0(&[action+0x140 animation component]+0x110, 0x760BE06, rate +0x14C, 0, 0), which calls
  [comp+0x110] vt+0x28(signal, ...). It also sets the graph variables (GRB.exe+2304F00), calls weapon component
  vt+0x10(1) and posts message 0xBB96607D (GRB.exe+2268540; HUD/sound?).
- Update, slot +0xC0 = GRB.exe+22FDB90:
  - It only waits on the animation: event 0x1000082 sets the timing, and events 200–0xCE start the drop phase +0x15E.
  - In the drop phase: timer +0x148 < 0, or +0x15F == 0, calls finish (vt+0x80).
- Finish, vt+0x80 = GRB.exe+2A13FE0, only marks it done (+0x56). The manager then calls end GRB.exe+2A251A0, which runs
  complete, vt+0x108 = GRB.exe+22F0E40.
- Complete (the ammo refill):
  - If +0x150 != 2 and !+0x161: event 0x6F on the weapon component +0x48 (GRB.exe+2167E70).
  - If GRB.exe+214EDE0(item) == 1:
    - rounds = GRB.exe+22B61A0(action) = byte [GRB.exe+2147170(item)] +0x41B (+0x41E when +0x15D); 1 if none.
    - GRB.exe+22D11F0(action) ? GRB.exe+2141560(comp, item, rounds) : GRB.exe+2140FF0(comp, rounds).
  - Then weapon component vt+0x258.
- GRB.exe+2140FF0(comp, n) → GRB.exe+21413C0(comp, [comp+0x158] magazine, n, 3):
  - Reserve record = [comp+0x410] vt+0x30(item, ammo type); take = min(n, reserve), or all when n = 0.
  - GRB.exe+218CD60(item, take, type) loads the gun and returns the excess.
  - Reserve written back via GRB.exe+21B9180(comp+0x408, ...); event 0x67 on comp+0x48.
- **GRB.exe+218CD60 contains an `ANTITAMPER_TRIGGER_DATABLOCK` "TamperedMag...". When tampered, the loaded rounds are
  divided by 4.** We never call it directly; the refill runs only through the game's own complete.
- Mod (settings `ReloadAnimBlock`):
  - [player animation component +0x110] gets a table copy whose slot +0x28 is a stub (SigHit). Within 1 s of our
    pull it drops 0x760BE06 and catches the action from the nonvolatile registers / stack (`g_mdAction`).
  - Without the action found, the request passes.
  - At the seat, with no drop phase, the action's own finish is called. Complete then refills.

## 2026-12-03 13:22 build: MOHW magazine handling, reload at the drop, animation request log
- The animation input [player animation component +0x110] has three request slots, each called as
  (object, id, value, ?, optional pointer):
  - +0x20 variable (via GRB.exe+AF6460);
  - +0x28 signal (via GRB.exe+AF64A0);
  - +0x30 flag (via GRB.exe+AF65C0).
  All three are stubbed (SigHit). Every distinct request (kind, id, caller GRB.exe+X) in the 1.5 s after each of the
  first 12 LT / ADS edges, and after the reload press, is logged once, and again on value changes. The first 40
  per window carry a stack. Purpose: find the function that asks for the ADS stance.
- Removed: the ADS STANCE TEST byte holds (user: they don't work) and Skip to the magazine drop (no speedups).
- Reload flow:
  - Grab: the magazine slides down the magwell line (seat → aim point, default 20 cm up the gun).
  - Pull force: it starts once the hand is 1.5 cm past it. Past "Travel to clear the magwell" it is free in the hand.
  - Pushed back in after moving out, it clicks in.
  - Slide-in (MOHW DriveMagazine): it turns toward the aim point from 25 cm, locks onto the line at 6 cm, and seats
    within 2 cm below the seat.
  - The pulled magazine reseats with no reload. X (the game's reload) is pressed only when it is dropped elsewhere.
  - Pouch grab (MOHW PouchGrabInHand) mode 1: the turn comes from the last gun grab plus the hold degrees, at the
    grip's height up the magazine; 160 ms glide.
  - The mesh never needed the game's reload: it is the gun's own magazine piece, moved by its bone.

## 2026-12-03 14:43 — ADS stance: the function, and NO GAME ADS ANIMATION

From the 13:22 build's ADS request log (5 presses, 5 releases; analysis\ads_requests.txt, ads_helpers.txt, ads_setters.txt):

- Slot kinds on the animation input object [animComp+0x110] (table GRB.exe+458F510): +0x20 set int variable
  (GRB.exe+AF6460), **+0x28 set FLOAT variable** (GRB.exe+AF64A0; logged as "signal" before; value in xmm2), +0x30 set
  flag (GRB.exe+AF65C0). Reads: **+0x90 get int** (via GRB.exe+AE00D0), **+0xA0 get flag** (via GRB.exe+AE03A0).
- **ADS-only requests:** variable 0x4898B86A (1 press / 2 release) and flag 0x4BD7CFBA (1 / 0), both from
  GRB.exe+2A3B206 / +2A3B223; flag 0x76E084B5 (1 / 0, GRB.exe+36197D0, driver +0x18C3); float 0x7036B6F3 (press);
  release floats 0x8E148FEF / 0xC5BAFDFD / 0xDBF118E6 (GRB.exe+298B174).
- **Character animation driver** (the object the per-frame pushes run on; +0x600 handle = the player's animation
  component, +0x5F0 a second one, +0x6D4 == 1 = pushes off):
  - **+0x650 pending stance**: 0 none, 1 hip, 2 ADS, 3 ADS + aim flag, **5 = nothing pending**. +0x654 a second pending
    value (6 = none; variable 0x6C7B0D3C), set by GRB.exe+2A1E0C0.
  - **SetStance = GRB.exe+2A1E040** (0x7ff619ede040): if +0x6D4 != 1 and (stance != GetStance() or a different one is
    pending) -> +0x650 = stance. 13 callers (the gameplay states asking for it), e.g. 0x7ff61a94a9c0, 0x7ff61a97aa90,
    0x7ff61a99f410, 0x7ff61a9d8810, 0x7ff61a9fc7f0 (dump addresses; not yet decompiled).
  - **Push = GRB.exe+2A3B120** (0x7ff619efb120; called first by GRB.exe+36197D0, a vtable slot): stance != 5 ->
    variable 0x4898B86A = GRB.exe+229E2C0(stance) (1 -> 2, 2/3 -> 1), flag 0x4BD7CFBA = stance in {2,3}, only when it
    differs from GetStance(); then +0x650 = 5.
  - **GetStance = GRB.exe+29D4B60** (0x7ff619e94b60; 38 callers — the game's logic reads the stance BACK from the
    graph): variable 0x4898B86A == 1 and (flag 0x76E084B5 or 0x23793BFD) -> 3, else GRB.exe+229D670(variable)
    (1 -> 2, 2 -> 1).
- **NO GAME ADS ANIMATION** (settings AdsStanceBlock, Aiming, default on; game.cpp ANIMATION REQUESTS): the four ADS
  values (variable 0x4898B86A = 1, flags 0x4BD7CFBA / 0x76E084B5 / 0x23793BFD = 1) are dropped at the input stubs, and
  two new read stubs (slots +0x90 / +0xA0, call the game's read then SigRead) answer those four ids with the last value
  asked for. So GetStance (and SetStance's compare) see ADS while the graph stays at hip. Log: "ADS stance: the game asks
  for ... DROPPED (its reads answered)". Untested.

## 2026-12-03 14:57 — first-person ADS torso shift: not the stance; the aim offset (test build)

- 14:52 log: the stance drop works (every first-person press "DROPPED", third person "passed on"). The torso still
  moves in first-person ADS: root bone 0 turned -35.4 deg on press 1 (1-7 deg later), root x -9.1..+7.2 cm in 5 s
  windows with ADS vs ~1 cm without. Third person (full ADS animation) looked less drastic to the user.
- **GRB.exe+2A17090** (0x7ff619ed7090; called by GRB.exe+35F4CA0, a driver vtable slot, from the push's vt+0x258 call):
  graph floats from the driver's aim block +0x180:
  - 0x195903AD = wrap(-(+0x194) - (+0x1A4)) deg: the aim's yaw off the body's; 0x82169F23 the same in 0..360;
    0xC30E66EF = +0x198 (aim pitch) deg.
  - 0x61E32BE5 / 0xFB1A35D9 = look yaw off the body (+0x19C), 0x5D0C325D / 0xF2040835 = look pitch (+0x1A0), only when
    GRB.exe+2964D70(driver+0x608) is false.
  - The push GRB.exe+2A3B120 sends another pair: 0x2B1D2D2C = wrap(-(+0xF4) - (+0x104)), 0x886AE32B = +0xF8.
- Outside ADS the body follows the aim (0x195903AD < 1 deg); during ADS it ramps 0.6 -> 24 deg and sits at 24-35, and
  decays after the release: the game logic (which still sees ADS through the read answers) stops turning the body.
- Test build: settings AdsAimHold (Aiming, 0 off / 1 yaw / 2 yaw + pitch) drops those floats while the game asks for
  ADS (held at the pre-press value); "ads root N +ms" lines trace root x/y/z/turn beside the inputs every other frame of
  a 1.5 s ADS window (14 windows).

## 2026-12-03 15:18 — ADS aim offset hold: no effect; Root off (test) toggle

- User: AdsAimHold 1 / 2 made no difference; "the whole thing still shifts up and left". 15:10 log: the hold did drop
  the inputs (aim yaw off frozen), the root still moved. Several presses had root x / y exactly 0 (Root mode 1 / 2) and
  still turned up to 5 deg (the camera facing). The aim yaw offset kept growing press to press (30 -> 63 deg).
- Settings RootOff (Skeleton, test): bone 0 frozen whole -- x / y 0, height and rotation as when switched on, over Root
  mode and the camera facing. Log "root off: bone 0 frozen at ...".

## 2026-12-03 15:40 — Root off: not the root; the arms' parent and the ADS torso trace

- User: Root off made no difference ("It's not the root"); in ADS the arms' mutual parent "follows head look exactly".
- The removed camera lock = v0.55 (cfab39d) stereo.cpp HeadAnchor "ADS HEAD HOLD" (kAdsHoldHead, "Head holds still
  in ADS"): from the ADS request the head point kept its body-frame offset from 4 frames before (the game's ADS drops the
  head down / right onto the stock), eased back over 0.25 s; game.cpp SetAdsBodyShift moved the body under it.
- Skeleton: the shoulders 76 / 380 hang off **Spine2 (75)**; chain 159 neck <- 75 Spine2 <- 74 spine <- 73 hips <- 0.
  s.chest = 75, s.spine = 74 (torso part 2, the reference pose under Animation off). Our only writers of them: torso
  turn and the UPPER BODY LEAN (spine 74 tipped toward the headset's horizontal head-point offset, stereo.cpp ~741 ->
  game.cpp SetLean); the arm IK places the controllers off the head point.
- Trace: ADS press AND release windows, 3 s; "ads torso N" lines: Spine2 / spine / head bone turn since the window
  start (model; yaw about up + tip) beside the headset's (world) and the lean offset.

### 2026-12-03 16:50 — ADS torso trace result (log 16:42, RootMode 3, RootFacesCamera 1, Lean 1)
- In all 6 ADS windows (3 presses, 3 releases), within ~100 ms the ROOT (bone 0) turns +2..+6 deg (always the same way,
  +left) and holds. Spine2 (75), spine (74) and the head bone turn by exactly the root's amount, with tip <= 2.6 deg.
  So nothing writes Spine2 on its own; the arms ride the root. Upper-body lean stays under 2 cm in every window.
- The HEADSET (g_headTarget = smoothed gameYaw * HMD) steps by the same amount. The game camera's yaw (cam.forward)
  jumps in one frame: update-rate lines show "steps max 6.25 deg" / "4.01 deg" in those windows. With
  RootFacesCamera=1 (RootFaceYaw) the root takes the camera yaw, so the whole body turns with the step.
- The game's "aim yaw off body" (wrap(-(+0x194) - (+0x1A4))) drops by the same step each time:
  9.6 -> 3.4 -> -1.2 -> -4.5 -> -8.7 -> -11.2 -> -13.7. It crosses 0, so this is a fixed one-way step per ADS change,
  not an alignment to the body. The capsule facing stays at 168.2 throughout.
- The root position (mode 3, animated) also slides: 12 cm in x in window 1 (+6.1 -> -6.4 -> +1), 2-4 cm in the others.
- Root off can't fix it: with the root frozen, the camera still steps and the body turns against the view instead.
- VR AIM only rewrites shot info (the provider delegate), never the camera, so the step comes from the game.
- NEXT: find which of +0x194 / +0x1A4 steps and who writes it (the camera's ADS transition).

### 2026-12-03 16:58 — the driver's aim block, and the ADS AIM TRACE build
- **Character animation driver vtable = GRB.exe+4A308E0** (dump 0x7ff61bef08e0; 78 slots; analysis/driver_vt.txt;
  ctor-side refs in GRB.exe+3568610). Slot +0x220 = GRB.exe+36197D0 (the push caller), +0x258 = GRB.exe+35F4CA0.
- **Aim block at driver +0x180** (analysis/aimvec.txt, aimblk_writers.txt, aimblk_setters.txt):
  - +0x1B0 (block +0x30) = the aim rotation (quaternion, world). The setter GRB.exe+2A1C700 (block, &quat) writes it
    with mode +0x190 = 2. Then **GRB.exe+29B7090** (0x7ff619e77090) derives +0x194 (block +0x14) = the aim yaw and
    +0x198 = the pitch, measured against the frame rows at block +0x60..+0x88; +0x19C is the look yaw.
  - **+0x1A4 = the body yaw**: setter GRB.exe+2A184A0 (skipped when +0x6D4 == 1). Driver slot +0x90 =
    GRB.exe+360FD40 fills it from the aim interface (QI 0xdf715532 on handle +0x1840) through slot +0x3D8.
  - GRB.exe+35F4CA0 (slot +0x258), when [GRB.exe+5B54428]+0x3E is set: it puts the aim quaternion from +0x19E0 into the
    block, runs GRB.exe+2A17090 (the graph floats), restores the previous +0x1B0 quaternion, and stores it at +0x19E0.
  - So the 16:42 step in "aim yaw off body" is a step in the player's AIM rotation (+0x194), not the body (+0x1A4).
- Build 16:58: AdsAimTrace (game.cpp, ADS windows of ShotMotionCapture) logs "ads aim N: start | ..." at the window
  start, then on every traced frame "ads aim N +ms": the change in the yaws of the aim interface's aim quat +0x180,
  body quat +0x730, look dir +0x210 and the camera snapshot GRB.exe+5B5D8C0, plus every angle-array entry
  (+0x4B0 [layer][source][axis]) that moved since the window opened. NoRecoil=1 zeroes L0/L1 source 0 every frame.

### 2026-12-03 18:15 — ADS POSITION TRACE build
- User: "Why aren't you capturing position? Something is moving, be it the camera or one of the bones." The earlier
  ADS trace only logged rotations, plus the root's own position.
- stereo.cpp now publishes each frame, through SetEyeTrace (game.h), our eyes' centre (anchor + headset offset) and the
  game camera's position (view pose), both relative to the player's position.
- game.cpp AdsPosTrace, in the same ADS windows (every other frame), in the character frame (inverse frame.rot; x right,
  y forward, z up), in cm:
  - "ads pos N: start": the absolute positions.
  - "ads pos N +ms": how far each moved: EYES, game cam, root, hips, spine, Spine2, neck, head, both shoulders, both
    hands.
  - Then "from the eyes": Spine2, shoulders and hands relative to the eyes, i.e. what the view shows moving.

### 2026-12-03 18:27 — ADS POSITION TRACE result: it's the game camera's yaw, not a bone
Log 18:25–18:27, 14 windows. Windows 1–4 used the regular settings. Windows 5–8 had Lock root to camera forward set to 0.
Windows 9–12 had the root frozen. Windows 13–14 had the lock back on.
- **No bone moves much.** In the character frame, at the end of each window:
  - Spine2 and the shoulders move at most 5 cm relative to the eyes (mostly 0.2–2 cm in windows 5–14).
  - Vertical movement is under 2 cm everywhere.
  - The EYES move under 2.2 cm.
- **What does move is the game's camera yaw, in every configuration.** The aim quat, the look dir and the camera
  forward are always identical, and they turn in one step 100–200 ms after each ADS press or release:
  - regular settings: −10.6, −13.8, −13.3, −4.9
  - lock off: −6.9, +3.0, +3.0, +3.6
  - root frozen: −3.8, −2.9, −3.5, −0.6
  - lock on again: −1.9, −0.7
  - The body quat (+0x730) stays at 0.
  - The angle array does not move: only L0 source 1 pitch, ±0.27 deg. So it's not recoil, sway, or an angle source.
    The aim rotation is written directly, as in the 11-05 free-look test.
- **Seen in the view frame** (window 2, a 13.8 deg step): Spine2 and both hands move under 1 cm relative to the eyes.
  The view, the controller placement and (with the lock) the root all turn with the game yaw, so in the headset the
  WORLD turns by the step. With the lock off or the root frozen, the body stays behind and swings across the view.
- **The game camera's position during ADS:** about 30 cm right, 10 cm forward and 157 cm up from the player (over the
  shoulder). From the hip it's about 130–150 cm behind. The step size varies and changes sign, which fits a
  re-aim done when the third-person camera moves between the hip and ADS rigs (keeping the crosshair on its target).
- The mod only feeds the right stick (vr.turnX/Y in hooks.cpp); nothing of ours writes the game yaw.
- NEXT: find the camera's hip/ADS re-aim, or absorb the step in our view yaw.

### 2026-12-03 18:38 — the ADS camera jump's source: the aim behavior switch; "No game ADS camera" build
Static (analysis/aim_main_update.txt, aim_behavior_switch.txt, aim_behavior_ctor.txt, aim_behavior_enter.txt,
gamecam_tasks.txt):
- **Aim component main update = GRB.exe+36E6D70** (0x7ff61aba6d70; component = aim interface − 0x20, so component
  +0x628 = interface +0x608 = the active aim behavior).
  - It resolves the object behind the handle at component +0x28 and calls its **vtable +0xC8**
    (object, [component +0x10], &descriptor). The descriptor starts as the one at handle +0x40.
  - If the answer differs from the current descriptor (handle +0x48), and the active behavior allows leaving
    (vt+0x28), it builds the new behavior:
    - from GRB.exe+36B35E0 (a 0x100-byte object), or as a 0x120-byte object of class GRB.exe+4A503B8, filled by
      GRB.exe+36CB510;
    - the base ctor is GRB.exe+369FF80, base vtable **GRB.exe+4A50008**.
  - With a behavior already active it also builds a **blend** (class GRB.exe+4A501E0, 0x250 bytes). The blend
    duration comes from GRB.exe+1072970. The blend is set up by GRB.exe+36CB8E0 (blend, comp, old, new):
    - new→vt+0x8(old) = GRB.exe+36D0A90: per-behavior tuning floats, then GRB.exe+36DA590 / **GRB.exe+36DA140**,
      which pushes the behavior data's camera setup (data +0x190, tag 0x824a23ba) onto the character's camera stack
      (manager from GRB.exe+12096E0(owner));
    - old→vt+0x10(new);
    - blend vt+0x60.
  - So each aim behavior brings its own camera: hip = 130–150 cm behind, ADS = over the shoulder. The camera's
    re-aim follows the switch.
- "UpdateGameplayCamera" / "PostUpdateCamera" are Theater (cinematics) runtime functions (GRB.exe+D53460), not
  the gameplay camera.
- **Build 18:38: NO GAME ADS CAMERA** (settings kAdsKeepHipAim, Aiming, "No game ADS camera", default on; it replaces
  the AdsAimHold test, which had no effect and is removed).
  - AimBehaviorFrame gives the chooser (handle at component +0x28) its own vtable copy (256 slots + RTTI) with
    +0xC8 → AimDescHook.
  - The hook filters on the owner argument = [component +0x10], so it only touches the player.
  - While g_adsWant[0] == 1 (first person, the setting on), it answers with the last descriptor picked outside ADS.
  - Log: "aim behavior: the chooser ... now goes through ours"; "aim behavior: the game picks X (data, was),
    ADS asked N -> HELD / passed on". The dashboard note shows "hip" / "ADS switch held".

### 2026-12-03 18:58 — ADS camera: swap the camera setup instead of holding the behavior
- User on the 18:38 build (hip behavior held through ADS): the jump is gone, BUT:
  - movement locks: no movement if standing still at the press, or only in the direction held at the press;
  - no high-res arms / gun;
  - the red dot's opaque lens turns clear in ADS (it stays opaque from the hip).
  So the game's ADS logic needs the ADS aim behavior itself.
- Setting is now **AdsCameraMode** (Aiming, "ADS camera", Int 0–3, default 1; replaces AdsKeepHipAim):
  - 0: the game's own camera setups.
  - 1: the hip behavior's data +0x190 (its camera setup handle) = the ADS behavior's.
  - 2: the ADS behavior's = the hip one's.
  - 3: the 18:38 hold.
- In modes 1 and 2 the behaviors still switch; only the camera rig they push is the same.
  - AdsCameraSwapFrame (from AimBehaviorFrame) learns the hip and ADS descriptors from AimDescHook.
  - Handle refcount at handle +8 (+1 while copied); the empty handle GRB.exe+5968418 is never copied.
  - It takes effect at the next switch, so the first ADS after a load still jumps once.
  - Log: "ads camera: hip behavior data ... camera setup ... (parent's too: N) | ADS data ..." and "ads camera: the hip
    behavior now pushes the ADS camera setup".
- Open: is the high-res arms/gun the ADS behavior or the close ADS camera (LOD)? Mode 1 vs 2 will tell.

### 2026-12-03 19:18 — ADS aim behavior: the 0xd88dc792 "aim frame" interface = the camera system
- QI 0xd88dc792 implementations: GRB.exe+36C62E0 (returns this+0x18) and GRB.exe+2149E80 (returns this+0x20).
  - Tiny 0x20-byte class, vtable GRB.exe+4A520A0, interface vtable GRB.exe+4A522E8 at +0x18 (ctor GRB.exe+369B5E0):
    slot 0 = position of the entity at obj+0x10 (GRB.exe+0C6C360), slot 3 = its rotation (GRB.exe+028FD20 matrix -> quat). Mode ignored.
  - 107-slot classes (interface at +0x20): A vt GRB.exe+48244F8 (iface +4824850), B +486ADF0 (iface +486B148),
    C +487A070/+487AE30/+487B458 (iface +487A3C8), D +48A7058/+48A74A0 (iface +48A73B0).
    A reads GRB.exe+139A100 on [GRB.exe+5A68000]; B/C/D read the CAMERA MANAGER singleton [GRB.exe+5B5D5D8]
    (getter GRB.exe+2565340; B uses player index [GRB.exe+5B5B6D8]+0x40, C/D the int at iface+8).
- Camera manager layout: per-player slot idx (0..0x1A, 0x1C = none) at +0x88 + idx*0x50 = camera entity handle;
  +0x91 + idx*0x50 = "override" flag, +0xB0 + idx*0x50 = position offset, (idx+2)*0x50 = stored rotation; +0x30 handle -> fallback list (+0x20 + idx*8 -> +0x28).
  - GRB.exe+2572D00(mgr, out, idx) = camera rotation quat; GRB.exe+2572DD0(mgr, out, idx) = position (float);
    GRB.exe+256B1F0(mgr, out, mode, idx) = position by mode (via GRB.exe+1195480 / +0ADEA20 / +0AE0CA0), or the
    cinematic override at [GRB.exe+5B5F5F0]+0x60 / +0x84 when +0x36A set.
  - Our camera snapshot GRB.exe+5B5D8C0 is inside this manager's static area (0x5B5D8C0 - 0x5B5D5D8 = +0x2E8).
- So the behaviors build their aim from the CAMERA's position/rotation. In B/C/D slot 0 (position) and slot 3 (rotation) take no
  mode, so the hip/ADS "mode 2" only matters for slot 1/2 (positions by mode). Behavior slot +0x98 = GRB.exe+36AA990: point
  (mode ads+1) transformed into the camera frame (rotation slot 3 + position slot 0) -> float4; caches the ADS flag
  (descriptor +0x5C) in behavior +0xDA; behavior +0x10 -> +8 / +9 / +4 / +0xC = the config bytes it branches on.
- Live diff build: bpvr_ads_behavior.txt (game folder) — descriptors / data / live behavior / camera interface class.

### 2026-12-03 19:34 — movement lock = the ADS stance block; ADS bone trace
- User test: ADS camera 3 (behavior held at hip) with "No game ADS animation" OFF -> ADS works and movement is free. The movement
  lock came from the stance block (kAdsStanceBlock), not from the behavior hook.
- Earlier observations still to explain: with the behavior held (mode 3) the optics still turned transparent in ADS -> optics follow
  the ADS aim state, not the behavior switch; the high-res arms / gun did NOT come in -> tied to the ADS behavior (or what it pushes).
- ADS BONE TRACE (game.cpp AdsBoneTrace / AdsBoneReport, before ApplyPoseEdits): the game's own [owner+0x1F8] before our edits at
  GRAPH (graph +0x58) and FINAL (component +0x168) vs a 16-frame pre-press baseline; per bone own move / own turn / model move in
  the character frame; first 6 presses -> bpvr_ads_bones.txt + "ads bones N" log lines. Caveat: a local the graph doesn't rewrite
  each frame can carry our previous frame's write into FINAL.

### 2026-12-03 20:10 — ADS bone trace results (log 19:56-19:57, 6 presses; 1-3 VR on, 4-6 most VR features off)
- The ADS animation's only real OWN translation is the ROOT (bone 0 "Reference"): back 17-22 cm (y), down 6-8.5 cm (z),
  0-6 cm sideways, yaw -35..-51 deg (turns right: the bladed stance), pitch ~-3. Same at GRAPH and FINAL. Hips (1) has
  no own motion: the torso rides the root (Spine2 ends up 9-13 cm back, 8-9 cm down) -> the arm IK stretch.
- Everything else is rotation: Spine (73) pitch -7..-14 (forward), Spine1 (74) -7..-9 (or +2 when Spine is -14),
  Spine2 (75) -3..-9; Neck / Head counter-turn (head pitch up to +12, yaw ±19); thighs flex +18..+34, knees -12..-45
  (legs differ GRAPH vs FINAL: foot IK in the later pass); LeftArm +44..+57 pitch, RightArm +19..+37 pitch / +30..+35 roll.
- Bone 466 (gear part 7, under Spine2): own move 11-15 cm left (x) + 4-9 cm back, turn 35-48 deg -- a weapon / sling helper.
- Face bones under Head: ~1 cm (expression), ignorable.
- High-res arms / gun on ADS, not yet found. Evidence: with the behavior held at hip (ADS camera 3) the optics still
  went clear but no high-res -> tied to the behavior switch (camera rig: ADS camera ~30 cm from the gun vs ~1.4 m behind
  at the hip). Candidates: (a) a near depth-of-field blur set by the hip rig (VR eyes put the arms at ~0.4 m), (b) texture /
  mesh streaming driven by the game camera's distance (the render views' own LOD camera is our eye, so mesh LOD alone
  shouldn't do it). The ADS behavior data diff (bpvr_ads_behavior.txt 20:00) shows no obvious detail flag.
- New camera interface class seen live at component +0x618: vtable GRB.exe+4A1B290.

### 2026-12-03 20:38 — Depth of field found + toggle; ADS animation inputs split
- User: the hip blur on the arms / gun IS depth of field (no menu setting). The "Depth of Field Settings.*" property hashes
  (GRB.exe+5A68018..34, setter GRB.exe+13A8410) are photo-mode camera settings, not this.
- PFX type table (.arch, sorted names, 0x20 each): PFX_DepthOfField entry GRB.exe+57E78F8, its pass type GRB.exe+4A57238:
  +0x10 GRB.exe+36F3020 (resource decl), +0x20 GRB.exe+36F3090 (setup: two half-res targets, effect vt+0x48),
  +0x30 GRB.exe+36F3260 (execute: ctx = [[p2+0x530]+0x48] = the post-process owner; runs [ctx+0xA0] slot 3).
- DoF effect = post-process owner +0xA0 (made in GRB.exe+36F5640), vtable GRB.exe+4A581D0 (10 slots), 0x2F0 bytes,
  helpers +0x1B0 (GRB.exe+45D0790) / +0x210 (GRB.exe+45EA6C8). Slot 2 enabled GRB.exe+3713440: view +0x9D / +0x9B force it,
  else [post settings +0x300]->vt+0x58() unless view +0xAF9 bit 0x02. Slot 3 run GRB.exe+36FEE60 (near blur: settings
  +0x32C / camera +0x213, far: camera +0x214, values settings +0x310..+0x328, +0x1B9 = off). Slot 8 GRB.exe+3716BB0 adds the
  pass (GRB.exe+706B20(graph, GRB.exe+57E7910, 2)) only if slot 2 says so.
- postfx.cpp: "Depth of field" (Game effects, default off) -> vtable copy on the effect with slot 2 = false unless on;
  background scan for the vtable (like taa.cpp), every 30 s while not hooked.
- NO GAME ADS ANIMATION is now settings::kAdsStanceMask "ADS animation inputs dropped" (0..15): 1 stance variable
  0x4898B86A, 2 stance flag 0x4BD7CFBA, 4 aiming flag 0x76E084B5, 8 aiming flag 0x23793BFD (all four locked movement).

### 2026-12-03 21:11 build (v0.75) — shooter stance root hold, ADS settings cleaned up, defaults = the user's settings
- **User (21:0x, mask test):** "the hip fire and ADS shooter stance are the exact same." So the root hold covers both:
  "Hold root while hip firing" → **"Hold root in shooter stance"** (ini key still `HoldRootWhileFiring`). Window
  (game.cpp FireGateFrame): the VR trigger, LT (ours / the controller's) or the game's ADS flag (entity +0x148), with a
  gun, and 1.5 s after (`g_bodyHoldUntil`). ADS no longer ends it.
- **Removed:** "ADS animation inputs dropped" (`kAdsStanceMask` 0-15): SigHit only tracks the four stance inputs
  (`g_adsWant`, still used by AimDescHook), SigRead no longer answers reads (the read stubs stay installed, doing
  nothing). "ADS camera" 0-3 → the toggle **"Cancel ADS camera"** (`kCancelAdsCamera`, ini `CancelAdsCamera`) = the old
  mode 3 (the aim behavior chooser's ADS answer replaced with the hip one); the camera-setup swaps (old modes 1 / 2,
  `AdsCameraSwapFrame`, data +0x190) are gone. "Body stays in ADS" (`kAdsKeepBody`) removed (user: a misunderstanding):
  the game's ADS body hide (mesh +0x58 bit 0x04) is left alone again.
- **Defaults:** settings.h now holds the user's bpvr_settings.ini values (67 changed); snapshot with the game's GRB.ini
  in `configs/v0.75-2026-12-03/`.
- **Game option:** the game's ADS view must be **first person**, not over the shoulder (an in-game option, not in
  GRB.ini). Everything ADS here was found / tested with first-person ADS; over the shoulder likely uses other aim
  behaviors / camera setups.
- **Next (user):** the HUD. "HUD size (centred)" (`kHudScale`, `HudScaleFrame`) never worked: find every separate HUD
  element and how to centre each with the right offset and scale.

### 2026-12-03 21:17 build — HUD ELEMENTS: why "HUD size" may not take, the UI pick and list
- **Static (analysis/ui_layout2.txt, ui_player.txt, ui_player2.txt, ui_vpfields.txt).** The layout pass
  GRB.exe+B0FE80 (job "PhoenixPostAIUpdate") calls GRB.exe+B165A0 for movies with +0x8C bit 0x10 set and 0x20 clear,
  and is time-budgeted (it stops the walk after a tick budget, DAT GRB.exe+5A528C8). GRB.exe+B165A0 lays out only while
  the player's state (core +0x3C8 low byte, read by GRB.exe+3E0D7A0) is 4, 7 or 8, and only with +0x8C bit 0x02: rect
  +0x7C fitted by GRB.exe+B08170 (mode 1: an aspect table, 2: keep the movie's aspect from GRB.exe+3E0D430, 3: a
  pixel-snapped size), then:
  - position: GRB.exe+3E0E1C0 -> GRB.exe+3E2A5F0: core +0x328 / +0x32C (ints), dirty bit 0x02 of core +0x3CC;
  - size: GRB.exe+3E0E250 -> GRB.exe+3E2A630: core +0x318 / +0x31C, dirty bit 0x04;
  - a ViewportInfoEvent (vtable GRB.exe+4B3BBF0) with the rect (GRB.exe+3E0DCA0).
  The core = [player+8]; its native size is +0x320 / +0x324 (set by GRB.exe+3E29F60, which also starts the size there
  if unset). The core's update GRB.exe+3E2A790 (states 4 / 7 / 8): dirty 0x02 -> the stage translation
  (GRB.exe+3E13400 on core +0x3B0), dirty 0x04 -> the stage scale = size / native (GRB.exe+3E13500), then clears +0x3CC.
  So the rect path does reach the renderer's stage transform. Open: whether the HUD movies re-lay themselves out from
  the ViewportInfoEvent (anchoring to the new edges), and whether every HUD element is its own movie.
- **Built (HUD group, Technical column):** "UI element pick (test)" (`kUiPick`, -1 none, the index in the manager's
  list) + "Picked element" (`kUiPickTest`: 0 as is, 1 hidden = moved 4 widths right, 2 half size about its centre).
  The pick's live note: index, the name found, flags +0x8C, state, and the core's applied position / size (if those
  follow our rect, the layout took). "Write UI list (bpvr_ui.txt)" writes every movie: objects, state, scale mode,
  flags, the game's rect and ours, the core's position / size / native size, and every string found through pointers
  in the movie object (+one level), the player and the core. Our rect marks are re-applied for 4 frames (the job's own
  read-modify-write of +0x8C can drop one). HUD SIZE uses the same path.
- Earlier live data (20:53 log): 60+ movies, all with the rect 0, 0, 6720 x 3780 (the full render size at scale 1.75),
  scale modes 0-4, flags +0x8C 0x03 / 0x43 at load.

### 2026-12-04 live (09:37-09:40, 21:17 build) + the 09:53 build — HUD: the rect path is dormant for most movies
- **User:** stepping every pick with "hidden", then HUD size 0.5-0.7, changed nothing visible (HUD or escape menu).
- **bpvr_ui.txt (81 handles):** every movie's rect is now 0, 0, 3168 x 3564 (the eye's render size), but the cores'
  applied values are stale leftovers of older layouts: 3840 x 2160 (the window), 6336 x 3564 (two eyes wide),
  0, 891 3168 x 1782 (16:9 fitted into the eye rect), 1920 x 1080 (never laid out, state 4). No movie has +0x8C bit 0x10;
  most keep 0x02 (rect changed) pending: GRB.exe+B165A0 isn't running for them, so neither the rect nor HUD size can
  reach them. Only two (#62, #65 at the time) took HUD size 0.7 at the core (475, 535 2218 x 2495 = 0.7 of the eye rect;
  #65 also 16:9 fitted) -- with no visible change either. Indices shifted between the sweep and the list (movies come
  and go). No names: the strings found through the player were weapon stats (not the movie's), "zimbabwean" in a core.
- GRB.exe+3E2A790 (the core's update: play time core +0x390 += dt, dirty position / size -> the stage) has one caller,
  GRB.exe+3E0E4B0, called only from GRB.exe+B165A0; B165A0 is reached from the job (bit 0x10) and from the thunk
  GRB.exe+B16870 (edx = 0), referenced from the movie class vtable at GRB.exe+4648618 (slot +0xD8 of the table at
  GRB.exe+4648540). So a movie that isn't stepped this way doesn't advance at all.
- **09:53 build:** a movie is LIVE when its core's play time (+0x390) moved in the last second; the pick now counts live
  ones only (L0, L1, ...), the HUD note shows "N live". New tests 3 / 4: write the core's position / size directly
  (+0x328 / +0x32C, +0x318 / +0x31C) every frame with its dirty bits (+0x3CC |= 0x06), restored when unpicked. The pick
  is logged at the change and once a second for 3 s (core values, flags, play time). If the visibly animated HUD has
  no live movie here at all, it isn't drawn through this manager.
- **Weapon stat names seen in passing (09:38 list, user: "they may come in handy"):** objects with a name string at
  +0x18, pointed to from qwords +0x10..+0x70 of the 0x7FF45D11xxxx memory reached as [movie+0x48] of two UI entries
  (so likely not those movies' players; that region is the engine's mapped data area, like the HUD data store's named
  variables). #53: "Stance Spread", "Spread Recovery Rate", "Spread Min Radius", "Spread Max Radius", "Rotation Spread
  Recovery"; #57: "Damage", "Default Spread", "Default Spread Ironsight", "Detection Range Weapon Base", "Max Range
  Weapon", "Muzzle Velocity Weapon". Not traced: what owns them (a weapon stat table? cf. the spread setting 0x3b that
  NO SPREAD zeroes). To find again: scan for the string, then for pointers to (string - 0x18).

### 2026-12-04 10:31 build — the ADS D-pad HUD element: static search, then UI WATCH
- User: an ADS-only HUD element appears on ADS showing the D-pad inputs; find it from the ADS code.
- Static: GRB.exe+36197D0 (writes the aiming flags) only pushes animation graph inputs (0x76E084B5 / 0x23793BFD ...,
  graph +0x110), no HUD. The HUD data-store setters (GRB.exe+20F74D0 float 90 callers, 20F7350 bool 824, 20F7B50 int
  164, 20F71D0 251, 2995910 62; analysis/hud_setters.txt with the ids) cluster at GRB.exe+3600000-3620000 among others;
  no ADS one identified statically. The exe has no UI names for it (the movies are data); "dpadUp".."dpadRight" are input
  names (GRB.exe+1D4F60), "DISABLE_DPAD" a data string. "AIMING" belongs to GRB.exe+1A79440: the weapon STAT MODIFIER
  source names (BASIC, SCALING PARAMETERS, MODIFIERS FROM WEAPON, PROFICIENCIES, WEAPON DB ENTRY, WEAPON ATTACHMENT,
  COMBAT RATION, PLAYSTYLE, STUN, AIMING, STANCE PRONE / CROUCH / STAND, GRAB, ALERT STATE, DAMAGE LEVEL, INJURY,
  FATIGUE, EXHAUSTED, UNDER FIRE ADVERSARIAL, ...) -- a stat breakdown (debug display?), the family of the "Stance
  Spread" / "Default Spread Ironsight" stat names.
- **UI WATCH (HudScaleFrame):** every UI entry whose flags (+0x8C without our 0x02 / 0x20, +0x9C), core state or live
  status changes is logged "hud watch: #i ..." with the ADS state (stance input 0x4898B86A, ADS from alignment), and
  the handle count when it changes; cap 400 lines. Pressing ADS should name the entry that shows the D-pad element.
- **D-pad down toggles the HUD (user 2026-12-04).** "toggleHud" in the exe is a Steam Input digital action name: GRB.exe+1D4F60
  registers 112 Steam Input action / action-set handles (GetDigitalActionHandle through the ISteamInput interface
  [GRB.exe+59678E8], vt+0x40) into its object: "toggleHud" at +0xC18, "dpadUp" / "dpadDown" / "dpadLeft" / "dpadRight"
  at +0xE48 / +0xE50 / +0xE58 / +0xE60, the action sets ("Empty", "OnFoot", "FastTuning", "Binoculars",
  "VehiclePassenger", ...) from +0xEB8. Nothing else in GRB.exe+1C0000-200000 reads +0xC18 (handles likely walked as a
  table). That's the Steam Input layer only; the game's own HUD toggle (from the XInput pad we drive) isn't traced. The
  10:31 UI WATCH catches it live instead: D-pad down should log the HUD entries' flag / state changes.

### 2026-12-04 10:44 — HUD toggle (D-pad down) read from the UI WATCH

Test: D-pad down x6, ADS x3, down x2 (log 10:37–10:40). Flags = (+0x8C & ~0x22, +0x9C), state = core +0x3C8.
- **Show** (every entry, also first load): `01 xx` → `11 xD` (0x10 set, state 4) → `50 xD` (state 8) → `C0 xD` (state 7).
  0x10 is set only for these frames. The layout job (GRB.exe+B0FE80 → B165A0) only runs entries with 0x10, so **an entry
  is laid out only when it is shown**. That is why the HUD size rect (and the 0x02 re-mark) never did anything.
- **Hide** (HUD toggle): +0x8C 0xC0 cleared (`C1 0F` → `01 03`), +0x9C 0x0C cleared. The entry stays loaded (state 7).
- **HUD toggle set (this session, by core):** C68DE2C1C0, C699FDF860, C68BBC2010 (hide/show), C68B5378A0 (+0x9C 0x0C only),
  C68DE2B060 (hid at 10:39:51). C699BB4B80 goes LIVE when the HUD hides.
  Events: 10:38:07 hide, 10:38:15 show, 10:38:46 hide, 10:38:58 show (+~40 entries loaded at the same time).
- **ADS-only entry:** core C68FED93D0. It is LIVE exactly while stance 1 (10:39:01, 31.8, 37.0, 43.3) and idle at stance 2.
- **Entry indices shift between frames** (2C1C0 was #61, #62 and #70). Core pointers are stable only within one session.
- Build 10:44: "hud show" log (rect at the show and the core's position/size 150 ms later); +0x8C 0x04 left out of the
  watch (it blinks); watch cap 1500.

### 2026-12-04 11:22 — HUD size never applied at a show; all-UI size + offset build

- Log 11:15–11:19: **every show happened with stereo off** (a menu closing re-shows the HUD ~100 ms before "stereo ON";
  the load-in show was before the first stereo ON). HudScaleFrame only applied the size in stereo, so it was 1.0 at each show.
- **The layout does take the rect:** at 11:18:58 entries laid out from the per-eye rect 0,0 3168x3564 ended with core
  0,891 3168x1782 (scale mode 2 fits 16:9 into the eye). Entries left with +0x8C 0x02 pending kept the old core size.
- Build 11:22: the one-element pick tests are removed. HUD size + offset right / down (% of each entry's own size)
  apply to every entry, in and out of stereo. A changed rect on a displayed (+0x8C 0xC0), state-7 entry is followed by
  +0x8C |= 0x12, &= ~0x20 (at most every 500 ms per entry), so the job lays it out at once. Hidden entries get
  0x02 only (setting 0x10 is what shows them). The "hud show" log labels our re-layouts.

### 2026-12-04 11:30 — the 81-entry Phoenix manager list is the MENUS, not the HUD

- Live (user, 11:25–11:28): HUD size 0.5 on every manager entry shrank the main menu; **the HUD was not affected at all.**
  So the manager `[GRB.exe+5A52388]` list = menu pages. The D-pad flag changes seen earlier were menu entries reacting.
- Phoenix is still the only UI system in the exe: shaders `Phoenix_VS_*` / `Phoenix_*` (strings near GRB.exe+4617138 and
  GRB.exe+4622078; their dump addresses are 0x7ff61bad7138 and 0x7ff61bae2078). Other HUD strings: `HUDMarkersList`,
  `HUDWorldMapManager`, `mHudTutorialManager`, `HUD Menu Preset`. There is no Scaleform or Coherent.
- Build 11:30: the **Find UI players** button scans memory for objects starting with a listed core's vtable. Those not
  in the list (and plausible: sizes, state) get the HUD size / offset written straight to the core (position / size + dirty
  0x06 on +0x3CC). The log says whether the dirty bits are consumed. Output file: `bpvr_ui_scan.txt`.
- Fallback if the HUD has no such player: the render side. Phoenix draws use known shaders, so the HUD could be shrunk
  through the viewport while a Phoenix VS is bound (d3d11 vtable hooks are allowed).

### 2026-12-04 11:45 — Steam Input action → game action layer (static)

- Steam Input manager vtable GRB.exe+456E7A0 (slot +0x160 = update GRB.exe+1E6A70). Per controller (array at
  mgr+0x9E0, stride 0x10B0), GRB.exe+1E6620 polls the **92 digital action handles at +0xB98 + 8*i** (vt+0x48
  GetDigitalActionData). Each lands in byte +0x6C+i (previous frame at +0x10+i) and float +0xC8+4*i. It also polls 8 analog
  handles at +0xE78. Action sets are at +0xEB8, activated by GRB.exe+1E28A0 (vt+0x30).
- Index = (handle offset − 0xB98) / 8: **toggleHud = 16**. Indices 75–90 are the raw pad buttons (A … dpadRight). Full list:
  awk over analysis/input_names.txt.
- **Our pad is XInput, not Steam Input**, so this layer isn't in our path. Both layers feed the game's action layer:
  **IsActive(mgr = [GRB.exe+5A67238], id)** GRB.exe+124CA10 (402 call sites) and Value GRB.exe+1244B30. IsActive caches
  per frame: bitmap +0x688 = "asked", +0x634 = result; both are 21 dwords (672 ids), with an rw lock at +0x730.
  analysis/input_queries_all.txt lists every caller with the immediate ids it asks for (InputQueries.java).
- Which id is the HUD toggle comes from the binding data, not code. Build 11:45 logs "input actions:" 60 ms after
  every pad-button change: every id asked through IsActive, and the ids on with the buttons that are off without.
  The HUD toggle's id → its caller in input_queries_all.txt → the HUD code.
- (The 11:30 "Find UI players" scan never ran: no "core vtable" log line, i.e. [core] of the menu cores isn't a pointer
  into GRB.exe, so there was no vtable to search for.)
- Live 11:57–12:00 (11:45 build): IsActive asked for all 672 ids 60 ms after each button change returned **nothing in
  gameplay**, for D-pad down ×12, A, LB and RB alike. Only id 0x236 showed, with A in a menu. Build 12:01 instead reads the
  manager's asked (+0x688) and result (+0x634) bitmaps every frame, ORed over the 400 ms after each button change.

### 2026-12-04 12:07 — the HUD toggle is game action 0x17C (live), asked through data, not a constant

- Passive bitmap log (12:06–12:07, D-pad down ×6 in gameplay): **action 0x17C turns on in the window right after every
  D-pad down release**, and at no other time. It's a tap, firing on release. Gameplay asks 61 ids every frame through the
  manager [GRB.exe+5A67238] (0x17C among them), so the gameplay actions do go through this manager. Other ids seen:
  A = 0x73 (menu) / 0x1D1, LB = 0x72, RB = 0x84, menu release = 0x235.
- **No code passes 0x17C as an immediate to IsActive.** The 4 `MOV EDX,0x17c` sites are a settings-table init
  (GRB.exe+18EFC60 → GRB.exe+189E950), a float table (GRB.exe+25E3B90 via GRB.exe+18E3700, [GRB.exe+5B0CFD0]), and
  GRB.exe+2510810's member init. So the asking code takes the id from data: a table of action ids (a UI input-listener
  list?). Next static step: search the data sections for the dword 0x17C next to code / vtable pointers.

### 2026-12-04 12:14 — action manager structure (static) + HUD toggle context dump

Manager `[GRB.exe+5A67238]`:
- `+0x634` result bitmap. Set by GRB.exe+124CD50 (`BTS`), cleared by GRB.exe+1251C30 (`BTR`).
- `+0x688` "asked this frame" bitmap. `+0x730` rw lock.
- `+0x718` layers (12 bytes each: qword list of contexts, u16 count at +0xA). The u16 layer count is at `+0x722` and the
  capacity at `+0x720` (grown by GRB.exe+1247380). Cleanup: GRB.exe+12492D0. A second list at `+0x724`, count at +0x72E.

Context:
- `+8` int context id. GRB.exe+1248030(mgr, id) = "is context <id> pushed", 38 callers.
- `+0x18` bindings, u16 count at `+0x22`. Each binding entry is 32 bytes: u32 action id, `+4` qword list of binding objects
  (u16 count at +0xE), `+0x10` the current binding object.
- `+0x28` blocker. Its vt+0x18 true = lower layers blocked (GRB.exe+1246D20).

IsActive walks the layers top-down. GRB.exe+124CD50 picks the binding with the highest value (binding object +0x24
float, its +0x18 modifier vt+0x18) and sets the result bit. The others are reset through vt+0x58.

Binding objects: vt+0x40 state (2 = on); +0x20 byte; +0x24 float value; +0x40..+0x5F; +0x60; +0x70 state (4 = reset).

Build 12:14 ("hud toggle:" lines): once the context holding 0x17C appears, it is dumped (vtable, id, all its actions,
first 0x80 bytes, GRB.exe pointers before it, the 0x17C binding objects). Memory is then searched for pointers to it,
logging the nearest GRB.exe pointer before each one, which is the owner's vtable.

### 2026-12-04 13:20 -- 0x17C context owner (live 13:08) + static dead ends; asker watch
- Live: 0x17C is bound in context id 0 (layer 0, 159 actions = the general gameplay context), class vtable GRB.exe+487F568
  (2 slots: dtor GRB.exe+251D3D0, size 0x50; constructed in GRB.exe+25845E0). Its binding objects: vtable GRB.exe+487E168.
  The "owner" candidate (pointer at +0x28 after GRB.exe+457F760) is NOT a class: GRB.exe+457F760 is a 1-slot empty
  base vtable used by hundreds of functions (a generic handle/listener base). Dead end.
- 0x17C is in the gameplay "asked" set every frame (with 0x15A, 0x15E, 0x184, 0x191, 0x192, 0x1C2 ...), so some code
  calls IsActive with the id from memory.
- Every scalar 0x17C in code checked: none is an input id. GRB.exe+79CE70 = alloc size, GRB.exe+3711410 = shader
  permutation id (0x172..0x181 picked by flags, set by GRB.exe+2ABD70), the rest assert line numbers / settings / member init.
- GRB.exe+21A9790 = the gameplay MENU OPENER: static table at GRB.exe+5B54B40 of {enabled byte, menu id, action id}:
  0x72->9, 0x13D->9, 0xDE->0, 0x1C2->6, 0xA5->2, 0xA8->0xB, 0x178->0xB, 0x66->0xE, 0xB8->0xF, 0x70->4; then
  menu id -> GRB.exe+2575BA0/GRB.exe+2571500 and [this+8]+0x1C90/+0x43B8. 0x15A -> GRB.exe+1E2330([GRB.exe+59651C8]).
- IsActive GRB.exe+124CA10: first manager access at GRB.exe+124CA45 (MOV EAX,[mgr+0x688+4*(id>>5)]), EBX = id,
  return address at [RSP+0x78].
- ASKER WATCH (13:20 build): guard page on that manager page for 3 s (5 s after the 0x17C context is seen); records each
  distinct caller of IsActive(0x17C) + its stack; single-step re-arm. Log lines "hud toggle asker:".

### 2026-12-04 16:47 -- HUD toggle asker FOUND -> HUD manager singleton
- Asker watch (16:41): IsActive(0x17C) has ONE caller, returning to GRB.exe+25BB36B = FUN GRB.exe+25BB250 (the HUD
  manager's update, registered by its init GRB.exe+25A18E0 into the update list GRB.exe+5B5DC18 via thunk GRB.exe+2502E50;
  the list is run by GRB.exe+24A0D0: {obj, ?, fn} 24-byte entries, u16 count +0xA). 50k guard hits in 3 s, no crash.
- HUD MANAGER = singleton [GRB.exe+5B5D628], ctor GRB.exe+2510810 (called by GRB.exe+2510640), vtable GRB.exe+4876A80.
  +0x10 groups (u16 count +0x1A); +0x28/+0x30 group handle (current/wanted; resolve [[h+0x18]], tag [+0xC] < 0);
  +0x44 layout mode; +0x50 default layout (2); +0x58 / +0x5B flags; +0x78 HUD context (0xB / 0x2C ...); +0x88 HUD
  option store (0xCD props; vt get/set GRB.exe+20F7350(store, id, &val); 0x8A = HUD on, toggled by 0x17C);
  +0xC0 168 x 0x40 entries (per-element option rows; fields decoded 2026-12-16 evening, see "HUD option rows" in the VR HUD
  section) up to +0x2AC0; +0x38 current HUD preset, +0x40 second preset; +0x2AC0..+0x2AD8 toggle fade timer;
  +0x2B50 colour source (vt+0x40(hash 0xDF715532) -> vt+0xE8 fills HUD colours into GRB.exe+5B5D8A0..D8EC);
  +0x2B58 action id member (0x17C, registered with [GRB.exe+5B615A8]+0x158 vt+0x18).
- Show/hide all: GRB.exe+25F71C0 -> GRB.exe+2B88F40(group, on): group +0x30 component handles (u16 +0x3A), component
  +0x1C visible, +0x1D dirty, vt+0x108 SetVisible, vt+0x110 update.
- Layout mode: GRB.exe+252A200 picks 4 (aspect <= [GRB.exe+4882B10]) or 2 -> GRB.exe+25DF460 -> GRB.exe+2B86C00(group,
  mode) -> per entry in group +0x3C (u16 count +0x46): GRB.exe+B15200 = entry +0x20 = mode, +0x8C |= 0x02. Same entry
  class as the Phoenix manager list -> the HUD's UI entries are reachable here.
- 16:47 build: HudScaleFrame takes these entries too (#1000..), logs "hud manager:" with each entry's in-list status.

### 2026-12-04 16:59 -- HUD size/offset: HUD manager entries only + pending re-layout
- 16:56 log: ~25 of the HUD manager's 33 entries are ALSO in the Phoenix list (rect 0,0 3840x2160). At a HUD show the game writes its rect and lays out in the same frame, so our rect came too late; the re-layout fired only on the write frame (= the show frame). Only #64 took our rect (core 864,918 2112x1188 = size 0.55, offset Y 20%).
- Now: only entries in the HUD manager's groups are changed (menus keep the game's layout); a written rect stays pending until a re-layout (0x10|0x02, ~0x20) runs on a displayed, state-7 entry.

### 2026-12-04 17:13 -- HUD entries: rect +0x7C rewritten EVERY FRAME by the game
- 17:10 HUD trace: of the HUD manager's entries, ~2880 of 2880 entry-frames per 2 s had our +0x7C rect replaced by the
  game's (0,0 6336x3564 / 3840x2160). Writing +0x7C cannot work for the HUD (menus keep theirs). For HUD entries,
  +0x8C 0xC0 is mostly clear even while visible (not a "displayed" bit there).
- 17:13 build: WRITER WATCH -- once, 3 s guard page on a shown HUD entry; logs each instruction writing +0x7C..+0x8C with
  its stack ("hud writer watch:"). That writer is the HUD's per-frame layout input.

### 2026-12-04 19:34 -- HUD = the Phoenix manager's SAFE ZONE; hand targets rebased onto the same frame's head
- Writer watch 19:02: on a shown HUD entry only 3 writes in 3 s, by GRB.exe+B169FF (rbx = entry) in GRB.exe+B16880
  (called from GRB.exe+B10770 = the manager update, while [GRB.exe+59E7F20] != 0). GRB.exe+B16880, per frame, per entry
  of [mgr+0x5C] (u16 count +0x66): target rect = [mgr+0xDC..+0xE8] (x, y, w, h), or for entries with +0x25 set (the HUD)
  the SAFE-ZONE rect w' = w*[mgr+0xB0], h' = h*[mgr+0xB4], x' = (w - w')*0.5 + x, y' likewise (0.5 = [GRB.exe+45382D4]),
  unless GRB.exe+82460(GRB.exe+76BFC0()) is true (then the full rect). Rect differs -> written + 0x8C |= 0x02. Also:
  resolution change (+0xA8 vs [GRB.exe+610DC0()+0x98]) -> 0x02 on all; +0x94 2 -> 3 (start), +0x90 language/text layer.
- 19:30 build: HUD size = [mgr+0xB0]/[mgr+0xB4] scaled (game values kept); per-entry rect writes removed. No offset
  term exists there (x, y shared with menus).
- 19:34 build HAND REBASE: stereo sends hands also as offsets from the raw head point it used
  (SetHandHeadOffsets); PlayerHeadPoint -> RebaseHandTargets(out, player) rebuilds s.target from that frame's head
  point + player + frame rotation. Removes the one-frame movement error (speed x frame) and a frame of head bob between
  the eyes and the hands. Log "hand rebase: ... moved up to X cm".

### 2026-12-09 — World markers (in progress)

- Live (marker dumps, bpvr_hud_draws.txt 10:35:41/48/50): a tag (ADS + A) adds ~35 indexed draws into the HUD's UI
  target (3168x3564 fmt 24; same Phoenix shaders vs ...D76438 / ps ...FC5AB8 as the HUD) plus three 440x106 fmt 28
  label textures. They get the HUD per-eye shift (fixed 0.5 m convergence) and "follow the camera" (user): their screen
  position comes from the game camera, not the eye views.
- `HUDMarkersList` strings: registration only (GRB.exe+2567D10, +30049B0); NotifyMarkerDiscovered GRB.exe+2B520D0 is
  map-discovery logic, not the projection.
- Gameplay camera snapshot GRB.exe+5B5D8A0..+5B5D8DF (pos / right / forward / up), written by GRB.exe+25F28B0 and
  GRB.exe+4E6xx (?); getter GRB.exe+256CEC0 (&pos), GRB.exe+256CEB0 (right row). Getter callers (projection candidates):
  GRB.exe+21166D0, +2618F70, +276B610, +2AC29E0, +2B92180, +33F9E90, +33FB5B0, +344AF80; right-row: +354E770.
  Next: decompile those, find the world -> screen projection the marker draws use, then feed it each eye's camera
  (or reproject the marker draws) and keep them out of the HUD shift.
- **IMPORTANT (user, 2026-12-10):** the markers are placed from the GUN / controller direction, not the head: the game
  camera follows the VR aim. Every game system that uses its camera's look direction is in the gun's frame, not the
  head's (compass, prompts, look-at checks, ...). Keep in mind when anything look-related lands off.
- 2026-12-10 trace results:
  - The camera snapshot readers (GRB.exe+256CEC0 callers) are all distance checks, none projects to screen.
  - GRB.exe+2574860 -> GRB.exe+626970 -> GRB.exe+6BECB0 is a projection through GetActiveCamera's view, BUT it is the
    MAP's (2D: z dropped, rotated by heading; GRB.exe+25900C0 = map-rect bounds test). Caller GRB.exe+345FFE0 = compass
    / map markers. Not the 3D world markers.
  - GetActiveCamera (GRB.exe+10C27F0) has 109 callers; the 3D marker projection is among them but not found yet.
  - stereo.cpp UpdateEyesLocked reads the main view's pose as the engine's camera update wrote it (the game camera)
    and builds the eyes from its YAW only (smoothed) x the headset; the game camera's pitch is not used for the eyes.
    The player's aim interface returns the gun (game.cpp VR AIM: AimPoint / AimOrigin / AimDir overrides), so the
    tag (A in ADS) lands where the gun points.
  - Live check added: "game camera check" log line every 2 s (camera vs head vs gun yaw / pitch, view vFOV).
- **CORRECTION (live 2026-12-10 08:19-08:20, "game camera check"):** the game camera follows NEITHER the gun NOR the
  head. Its yaw stayed 158.8 while the gun swung 50-66 deg away and the head 50 deg away; pitch always 0.0; view vFOV
  50.0 deg. It only turns with the stick. So the world markers are projected with a level, stick-yawed, 50 deg camera:
  fixed in the game's screen, which our HUD layer carries with the head. (The tags themselves land where the gun aims:
  the aim-interface override.)

### 2026-12-10 — Conversation blur = PFX_DepthRangeBlur
- User: a conversation blurred everything but the speakers. DoF was already dropped (postfx.cpp), so it's a separate
  effect: PFX_DepthRangeBlur (type table entry GRB.exe+57E7918; pass type GRB.exe+57E7930, written by GRB.exe+45207C0).
  Only GRB.exe+3716C80 adds that pass (GRB.exe+706B20(graph, GRB.exe+57E7930, 2), else writes frame +0x1CD0 = 0) after
  asking vt+0x10 (slot 2, enabled); it is slot 8 of the vtable at GRB.exe+4A580B0 (data ref GRB.exe+4A580F0).
  Settings strings: "Depth Range Blur Settings.Enabled / Close / Far Depth Start / Range / Blur Power / Radius / Fog
  Blur Intensity" (GRB.ini FogBlur is its fog part). Shaders DepthRangeBlur_* (incl. Lidar / Thermal variants).
- postfx.cpp: "Conversation blur (depth range)" (Game effects, default off): vtable copy with slot 2 = false, objects
  found by a scan for the vtable (no helper check).

### 2026-12-10 13:28 — Crash entering a helicopter (two-view stereo)
- bpvr_crash.log: AV reading 0x18 at GRB.exe+2597C2 (FUN +2597C0: `*a == *b` int compare) from GRB.exe+6E84C6 in
  GRB.exe+6E8360 (per-view draw setup job: ctx [RDX], frame data ctx[5] + viewIndex*0x340 + 0x27C0 / 0x27D0; called by
  GRB.exe+65D920 <- job GRB.exe+6F5180, job descriptor around GRB.exe+45EBE40). It does
  `cmp([[R14+0x930] + 8 + 0x10], [GRB.exe+50AF498])` with no null check; R14 (= R, a large frame-render object,
  0x195CCF9CD90 live, ctx inside it at +0x3FD40) had +0x930 = 0.
- The only other reader, GRB.exe+6E7DB0, sets R+0x928 via GRB.exe+7076A0 and DOES null-check +0x930. So +0x930 can be
  empty and this job assumes it isn't. Not one of our views (main 0x196F1E15EF0, second 0x198CA2E09F0).
- Unresolved: whether the second view (or vehicle entry timing) causes it. Next: does it reproduce; if so, consider
  flat-in-vehicles.
- Vehicle signal (2026-12-10): the "HumanInVehicle" / "VehiclePassenger" / "Is In Vehicle" strings are a state-name
  string set by the boarding code (GRB.exe+2A58C0 etc.) and a stats property table, not a readable flag. Used instead:
  the player entity's attachment link [entity+0x10] (+0x08 type 1 / 2, parent handle +0x10 / +0x18) -- boarding should
  attach the player to the vehicle. game.cpp logs "vehicle check: player link ... type, parent" on every change
  (UNVERIFIED live: the on-foot type and the in-vehicle parent). Two-view crash in helicopters -> settings::AerOn().
- **Live 14:08-14:09 (attachment check):** helicopter, dirt bike and Humvee all gave link type 1 with a parent of vtable
  GRB.exe+46A1368 (the seat?) within ~0.1 s of boarding; no parent on foot. Same class for all three.
- **Steam Input action sets = the vehicle kind:** input object `[GRB.exe+59651C8]` (made GRB.exe+1CA590, init
  GRB.exe+1D4A90); current set at `+0x9F0`, written by SetActionSet GRB.exe+1E28A0 (ISteamInput vt+0x30 per device;
  devices at +0x9E0, 0x10B0 each, count GRB.exe+5965144). Set names (+0xEB8 + 8n, GRB.exe+1D4F60): 0 Empty, 1 OnFoot,
  2 FastTuning, 3 Binoculars, 4 VehiclePassenger, 5 Vehicle, 6 Helicopter, 7 Airplane, 8 Drone, 9 SquadTactics,
  10 (initial), 11 PopUp. Glyph lookups GRB.exe+1D1150 / +1D1BF0. AER in vehicles now = attached && set != 5 && set != 4 (user: passenger in a helicopter didn't crash), or the drone set 8 (user: to be safe).

## 2026-12-10 (evening): vehicles, hand-off, night vision, player identity, auto cover

- **Player identity:** the player is the game's LOCAL player, player manager `[GRB.exe+5B5F4E8]` `+0x298` (handle: object
  at +0, valid while the int at +0xC < 0; GetLocalPlayer `GRB.exe+282F9A0`), read fresh every frame (ReadGate). Co-op
  partners live in the manager's list (+0x288) and are never this handle; after a death it points at the new body. The
  camera is the main view (camera system +0x68), which only shows the local player. New `PlayerIdentityFrame` logs every
  change ("player identity #N") with the class vtable (player = GRB.exe+46A1368) and the list words at +0x288. Untested
  live in co-op / respawn.
- **Vehicle key:** seat = the player's attachment parent; its own link [+0x10] chain is walked up, each entity's mesh
  pieces counted (+0x90 list / +0x9A count, mesh vtable GRB.exe+45E2BD0); key = first piece id of the entity with the
  most (the body). Logged "vehicle key: ... from the seat's chain". Unverified live.
- **vehicle.cpp:** phases boarding (kBoardingSeconds after the attach) / seated / leaving (still attached, action set back
  to a non-vehicle one after a vehicle one); type from the per-vehicle profile ("V<key>.<setting>" in the ini) or the
  action set; controls in tracking space from the grab (wheel: both grips, hands' angle about the centre in the right x up
  plane; handlebars: the hands' line turned about up; flight stick: right hand offset -> left stick, twist -> right stick
  x, left hand up / down -> RT / LT). In a seat the left stick is no longer turned to the head and gets no lean / Body
  Follows; ADS-from-alignment's LT and the manual reload's RT block are off.
- **Hand-off (game.cpp BodyHandoffLevel):** level 1 = no body facing / split / lean / crouch IK / body offset / torso
  turn / Animation off; level 2 also head, arms, shoulders / neck offsets and the gun drive. Defaults: seated 1, boarding
  / leaving 2, ragdoll 2.
- **Ragdoll check: REMOVED the same evening** (user: "disable this until we can find a concrete ragdoll state"). It was: the game's hips (last stage, before our edits) > kRagdollHipsOffCm (55) sideways from the
  character origin for 0.3 s. "ragdoll watch" lines while > 25 cm. Threshold is a guess: prone / cover / vehicles may
  cross it -- check the log. Graph names exist (RagdollBoneControllerNode, LiteRagdollComponent), no runtime flag found.
- **Night vision:** a variant of the HDR lighting pass. Shader registration GRB.exe+79CE70 (FUN_7ff617c5ce70) loads every
  engine shader from `shadercontainer_engine_win64_f.dll` (LoadLibrary at GRB.exe+708AF0) by export name:
  `sg_HDRLighting_NV_ps` / `g_HDRLighting_NV_ps_size` (table slot 0x1CC), THERMAL 0x1CE, engine shader object made by
  GRB.exe+75D7A0. nvg.cpp hooks ID3D11Device::CreatePixelShader (vtable 15) from the first swap chain, keeps the shader
  made from that bytecode, and hudeye's PSSetShader hook stamps its use. An anti-tamper data block names
  `hdrLightingSettings.SetNightVision(true)` -- don't touch that path. Unverified: whether the shaders are made after our
  hook (the log line says whether the container DLL was already loaded).
- **Auto cover:** no player-side names. "Cover" strings are navmesh generation (Build Cover Data, Peeking Config at
  GRB.exe+EDE890, CoverId) and a weapon part type ("Cover" in GRB.exe+4FA2A0's part list). Next: the dashboard's
  Diagnostics "Record animation inputs (10 s)" while going into cover; a graph input that switches can be dropped at its
  push (the reload drop's way, SigHit returning nonzero).
- **Later the same evening (user feedback):** NVG darkening removed (only the detection and the d-pad log stay). A hand
  holding the vehicle's wheel / bars / stick has its arm IK skipped (vehicle::HandOnControls), so the game's driving
  animation holds the control -- the "purely animation driven" option. Vehicle sockets (a wheel bone to put our hand on)
  not searched yet: the vehicle's skeleton would need a bone list like the gun's.
- **NVG glass, open:** a 1x window per eye can't see through the glass: the window's picture is the rendered frame, glass
  included. The glass has to be hidden (the optic glass's way: its mesh's LOD 0 distance, +0x180), which needs its mesh
  piece id (mesh list with the NVG down). Hidden, no window is needed.
- **Live 17:15-17:23 (2026-12-10):** the action set read gave -1 every time: `[GRB.exe+59651C8]` is the 0x338-byte input
  object; the Steam Input manager (vtable GRB.exe+456E7A0, 0xA00 bytes) is at its **+0x2E0** (made in GRB.exe+1D4A90,
  +0x9F0 = 10 at birth); SetActionSet's wrapper GRB.exe+1E2880 takes the 0x338 object and writes `[+0x2E0]+0x9F0`. Fixed
  to `[[GRB.exe+59651C8]+0x2E0]+0x9F0`. Until now every vehicle got alternating eye (the "-1 = attached, not 4/5" rule).
- Vehicle keys seen: 167DF62B03F (2 pieces), 3D0293486A (9), 7B1DE3455B (11) -- the seat entity itself, no parent above.
- NVG toggle = **d-pad right**. The NV shader was never caught although `shadercontainer_engine_win64_f.dll` exports
  `sg_HDRLighting_NV_ps` (pointer to plain DXBC, 15944 bytes, RVA 0x846960) and the hook went in before the DLL loaded.
  Next run logs every shader of that size / from that memory and the total made.

### 2026-12-10 (night) — the two-view crash GRB.exe+2597C2 is the ProjectorAtlas
- User: the 19:34 crash was riding the dirt bike in two-view, no NVG (NVG toggles were 2 min earlier). Same address and
  stack as the helicopter (GRB.exe+6E84CB, +65D964) and as the old pause-menu 3D preview crash (stereo.cpp note).
- The pass: job GRB.exe+6F5180 (FUN_7ff617bb5180: job slot +0x18 = index, +0x20/+0x24 into a 13-wide grid of 0x58 entries
  at `[[R+0xB58]+0x41E8]`) -> GRB.exe+65D920 -> GRB.exe+6E8360 (per entry `ctx[5] + i*0x340 + 0x27C0/0x27D0`), which reads
  `[[R+0x930]+0x18]` and compares it with `[GRB.exe+50AF498]` with no null check.
- R+0x928 is a render-target slot named **"ProjectorAtlas"** (constructor GRB.exe+698BC0 = FUN_7ff617b58bc0, slot type 7;
  neighbours: +0xA68 "FinalOutputRenderSet", ShadowMap, Refraction, BinkVideo). R+0x930 = the atlas texture, acquired by
  GRB.exe+6E7DB0 (FUN_7ff617ba7db0) through GRB.exe+7076A0 as an R32_FLOAT square of `ctx[5]+0x45F8` px, and only when
  the projector list (`ctx[5]+0x4610`) is non-empty; GRB.exe+6E7DB0 runs from GRB.exe+6C8DE0 only when **R+0x690 bit 4**
  is set, called once per renderer per frame from GRB.exe+723320 (FUN_7ff617be3320, the renderer's frame function).
  The constructor clears +0x690 bits 0-2... (bit 4 is written by whole-byte copies; its source not found statically).
- Projected lights = headlights / searchlights: why vehicles trigger it (the helicopter at once, the bike when a
  projector came into play).
- Working theory: the second view's renderer (view +0xA40) runs the projector jobs without its own atlas. stereo.cpp
  "PROJECTOR ATLAS WATCH" logs both renderers' +0x690 / +0x930 on every change ("projector atlas: ...") and keeps them in
  the crash log's note, so the next crash names the renderer (R14) and its state.
- Meanwhile every vehicle (and the drone set) gets alternating eye again (`aerVehicle = attached || set 8`); the dashboard
  toggle "Alternating eye in vehicles" turns it off to reproduce.
- Also: the view anchor's smoothing is off in a vehicle (user: driving let the head fall way behind the mesh).
- NV detection: `shadercontainer_engine_win64_f.dll` was never loaded in the 19:31 run (4789 pixel shaders made, no export
  found): the game's shaders don't come from that DLL at runtime, so matching its bytecode can't work.
- **NVG toggle code search (deployed, untested):** nvg.cpp holds d-pad right back 0.5 s (dashboard Diagnostics "Trace the
  NVG button", on); game.cpp NVG STATE SEARCH diffs the player entity / components / what they point to across the
  press ("nvg state search:" lines, "FLIPS BACK" = toggled by consecutive presses), then guard-watches the best dword on
  the next press ("nvg write watch:" = the writing instruction GRB.exe+X, the value written, GRB.exe values on its stack).
  The 19:32 log's existing toggle watch only showed the gun item's `+0x088 -> +0x0B0` going C -> D for ~1 s per press
  (the hand gesture, not the state).
- **Live 20:06-20:08:** crash again at GRB.exe+2597C2, on foot walking up to a car (user: "it's because of spotlights",
  same as the time before). Crash note: the views' scene renderers (view+0xA40) are NOT R (+0x690 = 00, +0x930 not a
  pointer); R14 = 0x1B637E7D420 matched neither. R = the render path: vtable GRB.exe+45EE930 (base class GRB.exe+45EA430,
  ctor GRB.exe+69BF00 -> +698BC0), 0x2160 bytes, made by the factory GRB.exe+714B10 (stored at factory+0x10); entry
  GRB.exe+714530 (R[0x16B..0x169] = args, ctx = R[0x426][R[0x16C]]) -> GRB.exe+726A10 -> GRB.exe+723320. [R+0xB58] =
  frame data (+0x4610 projector list, +0x41E8 the job grid). stereo.cpp now finds R per view by its vtable.
- **NVG state found (20:06, 8 presses cycling both modes):** player component vtable **GRB.exe+4967E20** (component
  [70] here), dwords **+0x110 and +0x130**: 0x00040008 / 0x00050008 / 0x00060008 -- upper word **4 off, 5 NV, 6 thermal**
  (a 3-state cycle, so "FLIPS BACK" never matched it). Same values in component [68] +0xB0 -> +0x130/+0x150 and
  component [70] +0x1E0 -> +0x28 (0x0004/5/6 8008). The component's type descriptor (slot 5 -> GRB.exe+5738AA8) has
  hashes, no name. Next run guard-watches +0x110..+0x133 on every press ("nvg write watch:" with the writer's stack).
- **Live 20:28-20:30:** the vtable scan found no render path under either view or scene renderer. The helicopter crash
  came 12 ms after the second view was added back (AER in vehicles switched off while seated): the first two-view frame.
  Fault site detail: GRB.exe+6E84A2 `MOV RCX,[R14+0x930]`, +8, GRB.exe+A5470 (+0x10) -> GRB.exe+2597C0 `MOV EAX,[RDX];
  CMP [RCX],EAX; SETZ AL` (RCX = 0x18). The result only feeds GRB.exe+6E0C70 (render state +0x19BB0 and a depth scale);
  GRB.exe+6D53B0 (the pass after) doesn't touch the atlas. **Fix:** stereo.cpp ProjectorFaultHandler (VEH, first in line):
  AV at GRB.exe+2597C2, RCX < 0x10000, return address GRB.exe+6E84CB -> RCX = a placeholder 0xFFFFFFFF (compare false),
  continue; records R14 and logs its +0x690 / +0x930 / +0xB58 / entry args (R[0x16B], R[0x169], R[0x16A]) for 3 s.
  Dashboard: Technical > Alternating eye (AER) > "Spotlight crash fix (two-view)", on.
- NVG: in this run the "vision component" +0x110 read 0x00050008 at all 7 presses; the writers GRB.exe+23C386E / +23C3882 /
  +23C3885 (+0x114 / +0x11C / +0x118) are routine job-thread updates. Not the NVG state (or the NVGs didn't toggle).
- NVG cycle (user): on -> heat -> IR -> off, repeat (4 states). The 20:28 run's player-object candidates hold no 4-value
  chain (only the hand gesture's animation pointers and timers). The search now also diffs GRB.exe's writable globals
  (.arch RVA 0x5083000-0x5D09000, .sbss 0x6151000-0x6192000) and logs "CHAIN over N presses" for a dword whose before
  value equals the previous press's after value, 3+ presses in a row, <= 4 values; the best chain (a global first) is
  guard-watched on the next press. The anti-tamper block naming hdrLightingSettings.SetNightVision has no code refs.
- **Live 20:45:36: the spotlight fix held** -- 7 catches in two-view, no crash. The caught render path 0x1CCCB68D9E0 had
  flags (+0x690) 07 (bit 4 set) and +0x930 = 0 at frame-callback time for 3 s after; its entry args R[0x16B] = its own
  frame data (+0xB58), R[0x16A] = output + 0x7F8 -> one render path per output, shared by both views. Working account:
  the atlas is a transient target acquired by GRB.exe+6E7DB0 in the path's frame function (once per path per frame) and
  released after; the second view's projector jobs run without it.
- Popup after a respawn ("AI teammates", user: couldn't close it, preexisting): input action set went to 10 (start/menus)
  at 20:48:04 with no menu page detected (stereo stayed on, the camera held); an A press at 20:48:40 didn't close it.

### 2026-12-11 — NVG search round 3, RB shoulder swap
- 08:51-08:53 log: 11 presses (some in Erewhon, a safe area where NVG does nothing); globals diff gave only counter /
  pointer "chains" (GRB.exe+596B62C, +50A73A0 ...): noise. User: the first NVG mode (NV) shows in the left eye only, IR
  in both. Search now also snapshots both eye views (0x3000) and their scene renderers (view+0xA40, 0x8000) and logs
  "MAIN ONLY" (the main's dword changed by the press, equal to the second's before and not after); after-press
  snapshots moved to +2.5 / +3.0 s (stage 2 now 3.5 s) to clear the goggles' hand animation.
- RB = the game's third-person shoulder swap (user). (A pad-level RB drop was REMOVED the same day -- user: "we need to find
  the shoulder swap method it calls, and while in first person block that call"; was: hooks.cpp dropping RB on foot in first person outside menus and
  vehicles (settings::kBlockShoulderSwap, Controls "Block RB shoulder swap (first person)", on).
- Auto cover: the user found a spot that triggers it but no recording was taken (Diagnostics "Record animation inputs").
- Correction (user): the NV mode missing from the second eye is the FIRST in the cycle, **heat (thermal)**; IR shows in
  both. The shoulder swap's input action is the Steam Input action "swapShoulderView" (string GRB.exe+456F8D0, next to
  "cycleVisionMode"; handles stored by GRB.exe+1D4F60's list). The press trace now takes any button (Diagnostics "Trace
  a button": Off / D-pad right (NVG) / RB (shoulder swap), default RB); log lines "button trace:" / "button search:" /
  "button write watch:". A 2-value flip shows as a CHAIN over 3+ presses and is guard-watched for its writer + stack.
- **Live 09:07-09:13 (cover + RB):** entering auto cover (crouched against a rock) pushes graph int variables
  **0x36DB491C = 2**, **0x6C7B0D3C = 2** and (sometimes, with an angle -22 / -37 in xmm2) **0x89268B31 = 2** (all from
  the int stub GRB.exe+AF649B). 0x6C7B0D3C comes from the character animation driver's +0x654, set by
  GRB.exe+2A1E0C0 (`if [+0x6D4] != 1: [+0x654] = v`), 22 callers (list in analysis\cover_set.txt). User: facing left of
  the rock, cover also swaps the shoulder; facing right, plain cover. No player-side cover strings (all navmesh).
  Next run: the Diagnostics Record button also guard-watches driver+0x654 for 10 s; hits are now distinct per
  (instruction, return address) so each setter caller is logged with its value and stack ("button write watch:").
- RB trace presses 1-3 (4-7 ran in cover, where the search frame doesn't run): no chain; global **GRB.exe+5A306E8**
  went 1 -> 2 (press 2) and 2 -> 1 (press 3) -- shoulder side candidate, watched on RB presses when no chain shows.
- **Live 09:26-09:33 (RB + slide):** user: the shoulder swap gives left-hand primary grip for free -- keep RB's swap,
  stop the camera moving; stop the AUTOMATIC swaps (cover). Each RB press: the aim-behavior chooser (AimDescHook,
  slot +0xC8) answered the other hip behavior (16143085AA0 <-> 16142FCCE00) and the animation root went x -12 -> +12 cm
  (the body ~25 cm sideways under the head-anchored view). Clean flips over presses 8-10: the object behind player
  component [66] +0x58, **+0x80 = 0 / 0x10000** (byte +0x82; the side flag?), and player component [49] (vtable
  GRB.exe+46C7978) +0x270/+0x274 and +0x280/+0x284 (world x/y, ~25 cm apart: the shoulder camera's position).
  GRB.exe+5A306E8 is rewritten every frame by GRB.exe+6BA600 / +6BA943 (not the side).
- Built: settings::kHoldShoulderCamera (Aiming "Shoulder swap keeps the camera", test, on): AimDescHook answers the
  first hip behavior seen (the right shoulder's) when the game asks for another hip one. SideFlagFrame logs the side
  flag ("shoulder side:") and its changes; RB traces and the Record button guard-watch it for its writers (manual vs the
  cover's automatic swap). The 09:29 Record was the slide (user: the right hand escaped the most there).
- **Live 09:42-09:47:** user: the "camera move" was the body going left-dominant -- expected, keep it. The shoulder
  camera hold was wrong (the chooser answers many hip behaviors: cover, crouch, ...), REMOVED (kHoldShoulderCamera off,
  off the dashboard). RB press 2's side-flag write: GRB.exe+36EAAEE (a fragment) from **GRB.exe+35405D0**, the per-frame
  sync: reads the controller state's **+0x18DC** (1 = left) and sets / clears the side component's flag 2 (vtable +0x6B0 /
  +0x790; that component is found by IsA 0xDF715532; +0x978 = flag test). State = [[player handler +0x8] (IsA
  0xB8682FDB) +0xC0]. Writers of +0x18DC: **A GRB.exe+35F3480** (= stored +0x18E0; callers GRB.exe+34E9AE0, +34FB640,
  +351AE70, +351B810, +3541140), **B GRB.exe+35FBD00** (= value; callers GRB.exe+34E1A40, +34E7310, +34E9AE0, +350E490), **C
  GRB.exe+3603EE0** (toggle; callers GRB.exe+34E9AE0, +353B560); each then notifies GRB.exe+2A3BC60(state, 1 / 2,
  state+0x1904, 1). One copy at GRB.exe+C2A5F0 (state copy). NVG presses this run weren't traced (trace button was RB).
- Built: SideFlagFrame tracks +0x18DC ("shoulder side: a -> b ... after an RB press / AUTOMATIC"), and with
  Diagnostics "Watch shoulder side writes" (on) guard-watches it continuously with its own handler (sidewatch), logging
  each new (instruction, return address) writer with the value and stack. Plan: block cover's setter call by an
  exception at its write instruction that resumes at the setter's own epilogue (the headlight skip's technique).
  Trace button default back to D-pad right (NVG).
- (Correction: the setter / sync addresses above were first written without their leading 3 -- GRB.exe+35F3480,
  +35FBD00, +3603EE0, sync +35405D0 are right.)
- **Live 10:01-10:05 (RB x6, cover L/R/L/R, NVG x3 cycles):** RB swaps = setter **C** (write GRB.exe+3603F07) called
  from **GRB.exe+353B560** (return +353BC35). Cover swaps (all 4) = setter **B** (write GRB.exe+35FBD11) called from
  **GRB.exe+34E9AE0** (return +34E9CED) -- the cover's side logic, which calls A, B and C. Also once at load:
  GRB.exe+35F79F9 (wrote 0, returns to GRB.exe+3551378).
- **Built: block automatic shoulder swaps** (settings::kBlockAutoShoulder, Aiming "Block automatic shoulder swaps", on,
  first person): sidewatch's guard on +0x18DC catches B's write at GRB.exe+35FBD11 and resumes at B's own epilogue
  GRB.exe+35FBD4C (ADD RSP,0x20 / POP RDI / RET -- B's "already that side" path, same stack): no write, no notify. RB's
  toggle C is untouched. Logged "shoulder side: automatic swap blocked (N so far)".
- **NVG heat (thermal) = main view +0x98 = 1 and +0x9C = 0x100** (MAIN ONLY at presses 7 / 10 / 13, the cycle's first
  mode); the second view's stay 0 -> heat in the left eye only. Built: settings::kThermalBothEyes (Bug fixes "Thermal
  vision in both eyes", on): stereo.cpp copies both dwords main -> second view every frame. Button trace default Off.
- **Live 10:10-10:12:** the cover block held on entry (B is asked EVERY FRAME in cover: ~35 blocks a second), but
  leaving cover swapped: the cover logic GRB.exe+34E9AE0 undoes its side on exit with the toggle C (call
  GRB.exe+34E9E8B, returns +34E9E90) or the restore A (call +34E9E92, returns +34E9E97). Built: both blocked from that
  caller only (return address at [RSP+0x28] at the write): C's write GRB.exe+3603F07 -> RDI = [RSP+0x20], RSP += 0x30,
  RIP = the return (C's own exit is a tail JMP); A's write GRB.exe+35F34A6 -> its epilogue GRB.exe+35F34D2. RB's C
  (from GRB.exe+353B560, return +353BC35) is untouched. Block log once a second. Heat in both eyes: confirmed (user).
- NVG glass: still needs mesh lists; "Write mesh list" now keeps the previous file as bpvr_meshes_prev.txt.

### COVER — everything found so far (2026-12-11; user: "in the future we may wish to block the mechanic itself")
Live evidence: 09:11-09:12 recordings (crouch-walking into a rock), 10:01-10:05 and 10:10-10:12 side-watch logs.
Addresses as GRB.exe+RVA (Ghidra base 0x7ff6174c0000).
- **Cover states (callers of the cover side logic):**
  - **GRB.exe+34CEAC0** -- runs every frame while in cover; calls the side logic at +34CECEE (return +34CECF3 seen on
    every in-cover side write).
  - **GRB.exe+34BAED0** -- runs on leaving cover; calls the side logic at +34BAFD4 (return +34BAFD9 seen on the
    leave-cover toggle). Upper frames of that stack: GRB.exe+20F7443 <- +20F2125 <- +2105198.
  - Both are the natural places to block cover itself (they're reached through vtables / a state machine; the side
    logic also has a data reference at the unwind/vtable area 0x7ff63734ff24).
- **Cover side logic GRB.exe+34E9AE0** (state, owner): state+8 = controller (IsA 0xB8682FDB), controller+0xC0 = the
  controller state (+0x18DC side, +0x18E0 stored side), controller+0x90 -> +0x68 flag gate; early-outs on
  GRB.exe+29EDAE0(state, 1). Calls: setter B (side = value) at +34E9CE8 every frame in cover; on exit the toggle C at
  +34E9E8B or the restore A at +34E9E92. (BLOCKED in first person: see "Block automatic shoulder swaps".)
- **Side setters (controller state +0x18DC):** A GRB.exe+35F3480 (= +0x18E0; callers +34E9AE0, +34FB640, +351AE70,
  +351B810, +3541140), B GRB.exe+35FBD00 (= value; callers +34E1A40 [<- +34B5A50, +34B9EF0], +34E7310 [<- +34E8E80],
  +34E9AE0, +350E490 [virtual only]), C GRB.exe+3603EE0 (toggle; callers +34E9AE0 = cover, +353B560 = RB's swap).
  Each notifies GRB.exe+2A3BC60(state, 1 / 2, state+0x1904, 1). Per-frame sync to the side component's flag 2:
  GRB.exe+35405D0 (component IsA 0xDF715532, vtable +0x6B0 set / +0x790 clear / +0x978 test).
- **Animation graph on cover entry** (int stub GRB.exe+AF649B): **0x36DB491C = 2**, **0x6C7B0D3C = 2**, and with an
  angle (xmm2 -22 / -37) **0x89268B31 = 2**. 0x6C7B0D3C is the character animation driver's +0x654, set by
  GRB.exe+2A1E0C0 (`if [+0x6D4] != 1: [+0x654] = v`; 22 callers, analysis\cover_set.txt; the ones passing a literal 2:
  GRB.exe+232D6B0 at +232D900, GRB.exe+3536870 at +3536E30) and pushed / reset to 6 by GRB.exe+2A3B120 (write +2A3B344).
  The cover caller of GRB.exe+2A1E0C0 was not caught (the 09:29 watch hit its 8-writer limit on the push's resets).
  **CORRECTION (2026-12-14 evening, static): +0x654 = 2 / 0x6C7B0D3C = 2 is NOT cover-specific** -- it is the speed level
  (0 idle, 1 walk, 2 run, 3 sprint): GRB.exe+232D6B0 writes 2 whenever a speed is above a threshold and 0 otherwise, and
  GRB.exe+3536870 (a movement update) writes 2 too (analysis\cp_654.txt). Whether those two are the player's writers is
  not proven; either way, dropping it would break normal movement. (Seen on cover entry probably because the player was
  moving into it -- inferred.)
- **Cover data (world side, not the player):** navmesh cover generation -- "Build Cover Data", "Validate Cover Data",
  "Post Process Cover Vaults", CoverConfig / Cover Height Config (coverHeight, covers* tuning, contourConfig.*),
  Peeking Config GRB.exe+EDE890, coverValidPeekingMaterial, CoverId. No player-side "cover" names in the exe.
- Ideas for blocking cover itself: vtable-copy the cover state objects (once their vtables are read live) and refuse
  their enter, or drop graph inputs 0x6C7B0D3C / 0x36DB491C / 0x89268B31 = 2 at the int stub (animation only -- the
  gameplay state would remain), or the exception technique on GRB.exe+34CEAC0's side-effects.
  (2026-12-14 evening: NOT 0x6C7B0D3C -- see the correction above: it is the general speed level. The vtable copy is
  what was built: NO AUTO COVER, 2026-12-13.)
- **CRITICAL fixed (2026-12-11): gear changes lost first person.** Taking the NVG off / putting it on in the back menu
  gave the same animation owner a new skeleton (596 -> 593 -> 596 bones, a new pose buffer [owner+0x1F8]); the exact
  path's body test then failed every 2 s ("through the parents -0.59..1.27 m -> none is a body standing on the
  player's position": the lowest bone must be within 0.3 m of the ground) until a full-body animation (entering /
  leaving cover) moved that bone (-0.19..1.39 m). Fixed: an owner that already passed is trusted -- lowest bone down to
  1 m under the ground ("the same character with a new skeleton (gear change?)" logged). The slow skeleton search
  (fallback) never finds it in that state either.
- **NVG mesh pieces** (mesh lists 10:21 NVG off / 10:22 on, diff by resource id [[comp+0x38]+0x10]): three pieces on the
  player entity only with the NVG on: **1C16F92FE54** (component [33]), **1C621E370F3** ([20]), **1C621E403C3** ([32]).
  Test: Body > Skeleton tools "NVG piece hide (find the glass)" hides one or all (flags +0x58 bit 4, MeshHideFrame).
- **Exact path simplified (2026-12-11; user: "If we know the player why are we polling nearby skeletons?" / "If we are
  searching for a named head bone we shouldn't be picking a bone based on height").** ExactHeadPoint no longer runs the
  "body standing on the player's position" test (three readings scored, lowest bone within 0.3 m of the ground) nor the
  height-picked head cluster (ChooseHead): on each new owner / skeleton it reads the parents, finds the bone named
  **Head** in this skeleton's records ([[local+0x240]+0x70], 8 words per bone, words 6-7 = CRC32 of the name) and uses
  it, read through the parents (mode 2). Rejected (retry every 2 s) only without a parent table, a Head record or with
  non-finite bones. The gear-change "trusted owner" tweak of the same day is gone with the test. The **old skeleton
  search** (pose-shaped memory near the player, the fallback) is no longer reached: PlayerHeadPoint is the exact path
  only. The "Head bone" index setting (kHeadBone = 160) is removed -- 160 was Head in the 588 / 593 / 596-bone
  skeletons, so the eyes stay where they were.
- **NVG models (2026-12-11, user):** model 1's "piece 1" (1C16F92FE54) hid its glass; on the other models the fixed ids
  did little (model 2: the attachment arm only). Mesh lists 10:59 / 11:00 (models 2 / 3, NVG on): model 2 adds
  1BE2EF9223D + 1C621E370F3, model 3 adds 182EEE1326D + 1C0B8C2DAA2 (26 player pieces each; model 1 added 3 -> 28).
  The piece "resource" (comp +0x38) is an ARRAY: +0x8 = 0x80000003 | count (4 / 0x11 / 0xA), then {id, 0, n} entries --
  shared across models (model 3's 1C0B8C2DAA2 lists 1C16F92FE54, 1B02DAED4C0, 1C78CF96909; model 2's 1BE2EF9223D lists
  1C621E370F4, 1C0B8C2DAA2, 1C16F92FE54): the first id is not a model identity. The mesh list now also prints each
  piece's render node LOD (+0x40 -> +0x74, +0x84), mesh LOD distance table ([node+0x28]+0x180) and flags, and keeps two
  older lists (bpvr_meshes_prev.txt, _prev2.txt). Idea for generic NVG detection: the pieces that appear together with
  the head's extra bones (588 -> 596 when the NVG goes on).
- **11:11 mesh lists (models 1 / 2 / 3, NVG down):** every player piece -- NVG ones included -- at LOD 0 with the
  standard table (7 15 25 50 320 320 640; a few 5 / 6 / 15 starts): no LOD signal for the NVG glass. Model 1 pieces
  [14] 1C621E370F3, [15] 1C621E403C3, [31] 1C16F92FE54; model 2 [26] 1BE2EF9223D, [30] 1C621E370F3; model 3 [9]
  1C0B8C2DAA2, [33] 182EEE1326D. Built: MeshHideFrame remembers the mesh ids ADDED to the player when the piece set
  changes (gear on) -- "mesh hide: N piece(s) added" + the dashboard note -- and "NVG piece hide" now hides added piece
  1 / 2 / 3 / all: generic over models. Goal later (user): NVG vision limited to the glass areas (render targets, like
  the optics); first just hide the glass.
- **NVG glass (user, 2026-12-11):** the goggles add 2-3 pieces: the main body, the attachment arm (and on model 1 a
  wire) -- the glass is part of the main body's mesh, no piece or LOD of its own; it is "the same as the optic glass"
  (opaque). Built: **GLASS HUNT** (hudeye.cpp, Technical > Glass hunt): a halving search over the pixel shaders of the
  indexed draws (one frame's set, sorted; the full-screen Draw passes are never skipped), then over that shader's draws
  (kind, count, start, base / instances): the first half of what's left is skipped, the user answers "Glass is GONE" /
  "Glass still THERE". Result: "glass hunt: FOUND -- pixel shader P, draw I count N start S ..." (kept skipped until
  Stop). Skipping is per draw call, so a shader can be dropped for one mesh's part only.
- Glass hunt, first runs (11:28-11:31): only ~50 pixel shaders on the hooked DrawIndexed / DrawIndexedInstanced, and
  skipping half of them never removed the terrain or the arms -> the world is drawn elsewhere, most likely GPU-driven
  indirect draws. Added: optional hooks on ID3D11DeviceContext slots **39 DrawIndexedInstancedIndirect** and **40
  DrawInstancedIndirect** (immediate + deferred, outside the HUD's "every hook in place"), collected / skipped by the
  hunt (signature = args buffer + offset), and per-kind draw counts in the hunt's "N pixel shaders" line.
- **Glass hunt with the indirect hooks (11:39-11:43):** a frame = ~1,900 DrawIndexed, ~3,200 DrawIndexedInstanced,
  ~3,100 indexed indirect, 16 indirect; ~113-120 geometry pixel shaders. User: the NVG is a solid mesh (no hole like the
  optics) -- wants the REAL goggles with real holes at the lenses, not an overlay. Plan: a stencil cut -- lens circles
  (from the NVG's lens bones, per eye) written to the stencil, and a depth-stencil state rejecting them bound around
  the goggles' own draws; later the NV pass limited to the circles. Step 1 built: **NVG DRAW FINDER** (hudeye.cpp,
  Technical > Glass hunt "Find the NVG's draws"): 3 cycles of one frame recorded with the goggles shown and one with the
  added pieces hidden (settings::gNvgForceHide -> MeshHideFrame); the goggles' draws = in every shown frame, in no hidden
  one; logged "nvg draws:" with kind, count / start / base (indirect: args buffer + offset), VS, PS, target and how
  many a frame; plus how many signatures were unstable across frames.
- **NVG draw finder, 12:07 (two runs):** 10 / 13 draws vanished with the goggles, all **indexed indirect** from ONE args
  buffer (0x1B93F9E1960), target 3840x4320 fmt 29 (an eye's G-buffer colour), shaders VS ..B238 / PS ..B578, VS ..81F8 /
  PS ..A2B8, VS ..A378 / PS ..A2B8 (general geometry shaders). The args OFFSETS differed between the runs (600-640,
  3540-3580, 6980-7820 vs 620-1140) and ~1,000 signatures per run were unstable: the indirect draw list is rebuilt per
  frame, the slot is no identity. The slot's CONTENT (index count, start index, base vertex) would be. Built (not yet
  deployed, game running): the args buffer's description logged once ("indirect args buffer ...": CPU-written ->
  shadow it at Unmap; UAV -> compute culling, needs another identifier).
- **Indirect args buffers (12:20, NVG down):** all GPU-written. Two shared ones -- 500,000 bytes and 60,000 bytes,
  usage default, no CPU access, bind 0x88 (shader resource + UAV), misc 0x10 (DRAWINDIRECT_ARGS) -- plus ~30 single-draw
  20-byte ones (misc 0x30 = also raw views). So the engine culls on the GPU (compute) and writes the draw arguments
  there every frame: the slot changes per frame and its content can't be read without a GPU stall (a delayed staging
  copy would describe an older frame's slots). The NVG draws can't be told apart at the draw call by CPU-side data.
  Next lead: the CPU-side instance / draw-record list the culling pass reads (CPU-written: Map / Unmap or
  UpdateSubresource), where each record is still tied to its object -- reachable generically from the "added pieces"
  (all NVG models) through their render nodes.
- **CULLING TRACE built (culltrace.cpp, Technical > Glass hunt "Trace the culling inputs"):** hooks Dispatch (41),
  DispatchIndirect (42), CopySubresourceRegion (46), CopyResource (47), CSSetShaderResources (67), CSSetUnorderedAccessViews
  (68), CSSetShader (69), CSSetConstantBuffers (71), immediate + deferred; Map / Unmap / UpdateSubresource reach it through
  suntiles.cpp's detours (suntiles::AfterMap, UnmapDetour, UpdateDetour). Frames S1, S2 (goggles shown), H1-H4 (hidden:
  gNvgForceHide), R1-R4: every WRITE_DISCARD map / UpdateSubresource hashed in 64-byte blocks per (resource, nth upload);
  H blocks differing from S2 (where S1 == S2) logged with old / new dwords, "reverted" when back to S2 in R. S1 also
  lists the dispatches writing an args buffer (CS, UAVs, SRVs, CBs = the culling inputs) and the buffer copies. Output
  bpvr_culltrace.txt. Needs the NVG's added pieces known (gNvgAddedCount, set when the NVG goes on in the session).
- **Culling trace v1 (12:34):** the culling CSs writing the main args buffer (500,000 B, misc 0x10) read SRV [0] a
  **CPU-written list of 24-byte records** (dynamic, 144,000 B = 6,000 records; others 72,000 B), [1] a 4-byte list
  (100,000 B, dynamic), [3] a 2 MB stride-36 table (default; likely mesh parts), [19] a 98.5 MB raw buffer (SRV + UAV,
  default) updated ~150x a frame by UpdateSubresource boxes -- the scene data (H frames: ~9 of its uploads missing,
  changes with rows of 1.0 / 16.0 and world-position-like floats). The record lists are mapped NO_OVERWRITE: v1 didn't
  read them; the nth-upload keying was noisy (upload counts per frame vary a lot). **v2 built:** dynamic SRV buffers
  <= 1 MB snapshotted at every Unmap; records (by value) that vanish in H2-H4 and return in R listed with their S2
  index; the same frame's DrawIndexedInstancedIndirect slots (hudeye -> culltrace::OnIndirectDraw) printed as ranges --
  to test "args slot = record index x 20"; UpdateSubresource uploads keyed by (buffer, offset).
- **Culling trace v2 (12:43):** the main args buffer's S2 draws were offsets **0-6440 contiguous** (323 slots): the
  culling COMPACTS the visible draws on the GPU, so a slot is not a record's index and the CPU can't predict it. The
  24-byte record lists (144,000 B) were still not snapshotted: they're mapped on one thread and unmapped on another
  (v2 tracked maps per thread). No scene-buffer offsets vanished cleanly. **v3 built:** open maps tracked by resource
  (any thread); at the end of S2 the most-drawn args buffer and the culling's 36-byte-stride table (2 MB SRV, likely the
  mesh parts) are copied to staging buffers (game device from the buffer's GetDevice: the hooks sit on a dummy device)
  and read at the end: every S2 slot's 5 dwords, and the vanishing records matched against the slots' startIndex /
  baseVertex / startInstance and read as part-table indices. Goal: a GPU-side route for the stencil cut -- a compute
  pass after the culling that moves the NVG's slots into our own args buffer (zeroing them in the game's), and a second
  indirect draw per game draw from ours with the stencil-reject state -- so the CPU never needs to know which slot.
- **Culling trace v3 (12:55):** record lists now snapshotted (all 24-byte lists, 3000 / 6000 / 12500 records) but no
  record "vanished" (stale entries stay in the buffers; records may change per frame). **Args readback (S2, main args
  buffer, 381 draws):** slots are NOT visibility-compacted -- a culled candidate keeps its slot with indexCount 0; each
  slot = {indexCount, instanceCount 1, startIndex (into the shared index buffer, e.g. 5655858), baseVertex 0,
  startInstance (small per-list ids, often in runs of three identical parts: 27,28,29)}. A mesh part's
  (indexCount, startIndex) is a stable identity. **v4 built:** the same args buffer also read at the end of H3 and R3;
  parts drawn in S2 and R3 but not H3 = the goggles' parts, and where their startIndex appears in the record lists.
  If that holds, the GPU-side route can recognise NVG slots by startIndex (a small list the CPU learns per NVG model).
- **Culling trace v4 (13:04): the goggles' mesh parts found.** Main args buffer, 728 draws in S2; 18 parts drawn in S2
  and R3 and missing in H3 (only 1 part was new in H3: low noise), by (indexCount, startIndex): 60/2693649,
  66/2693583, 189/2735607, 360/2735796, 360/2744478, 402/2744076, 420/2720712, 462/2721132, 498/2736156,
  588/2692143, 804/2693835, 852/2692731, 978/2694639, 1842/2742234 (one model: index range ~2.69M-2.74M), plus
  720/15387096 and 288/15387816 (same counts as 12:55's 720/15320208 and 288/15320928 -> the startIndex of a part
  CHANGES between sessions: geometry is streamed into the shared index buffer), and 26298/12561048, 28263/15358833.
  The startIndex values don't appear in the 24-byte record lists (they hold a part index, likely into the 36-byte table).
  So: the NVG's parts are identifiable per frame on the GPU by (indexCount, startIndex), but the values must be learnt
  per session / per NVG model -- by a brief hide + args readback, or from the mesh's CPU data (node+0x28) if it holds
  the index offset.
- **NVG PART SEARCH built (game.cpp NvgPartSearch, from MeshHideFrame):** after a culling trace finds the goggles' parts
  (culltrace -> settings::gNvgParts / gNvgPartCount / gNvgPartSearch), the added pieces' component, resource (+0x38),
  render node (+0x40) and mesh (node+0x28), plus everything they point to two levels deep (0x400 bytes each, <= 4000
  objects), are scanned for each part's start index (x1 / x2 / x4); hits logged "nvg part search:" with the pointer path
  and whether the part's index count sits next to it. User note: a freshly equipped NVG starts raised on the helmet;
  one model didn't come down the first time (had to remove / re-add it in the menu).
- **Part search, first run (13:57, NVG model 3 = pieces 1C0B8C2DAA2 + 182EEE1326D):** 13 parts found by the trace
  (54/1970031, 54/1991685, 303/1989540, 318 x5 (1956519, 1985520, 1986207, 1989843, 1997403), 642/1974408,
  738/1978455, 21900/12672246, and again 720 / 288 (15318246 / 15318966) -- the 720 / 288 pair shows up for every NVG
  model). 3,185 CPU objects scanned from the goggles' pieces, **0 hits** for any start index (x1 / x2 / x4). **v5:** the
  trace now finds each part's entries in the GPU part table (36-byte entries, read back) -- logged under the part in
  bpvr_culltrace.txt -- and the CPU search also looks for those entry numbers (and x36).
- **v5 run (14:02, model 3 again):** 21 parts; **no part-table entry holds any start index** (the 36-byte table isn't
  index ranges), and 0 CPU hits again. **v6 built (game.cpp NvgPartMemScan):** after the walk, a one-off scan of all
  private RW memory (own thread) for a part's start index with its index count within 16 bytes (also x2 / x4); each
  hit logged "nvg part scan:" with its containing object (nearest vtable pointer below, <= 0x1000) and 64 bytes around,
  then which walked object (piece path) points at a hit's object.
- **v6 run (14:08, NVG model 3, goggles down and in view per user):** the trace found only the 3 "always" parts
  (720/15679236, 288/15679956, 33/7533210) -- the main parts missing, likely drawn from the second args buffer (the
  trace only read the most drawn one). The memory scan (11.5 GB, 5.4 s) found CPU part lists for those 3: a block
  {count, start} x3 (33/7533210, 288/15679956, 720/15679236) after a header 65707974 00000000 and followed by
  hashes (no vtable), an object vtable GRB.exe+463F700 +0x580 with 32-byte entries {ptr, 0, start, count}, and many
  copies of CPU-side DrawIndexedInstanced args arrays {count, 1, start, 0, startInstance}. 0 links from the goggles'
  walked objects. **v7 built:** the second most drawn args buffer is read back too (S2 / H3 / R3, parts merged), and
  the memory scan follows back-references two levels from each part list, marking any that lands in a walked
  (goggles') object.
- **v7 run (14:14, model 3):** with both args buffers read, the H3 readback held only 264 parts vs S2 494 / R3 445, so
  220 "vanishing" parts are mostly noise (one hidden frame isn't enough -- frames differ a lot). Part search: 0 hits
  in 2,416 goggles' objects (4th run). Memory scan: 211 part-list hits; every back-reference (L1 60, L2 80) came from
  memory with no vtable -- thread stacks (0xF9BD4F....) and copies -- **0 links to the goggles' objects.** Conclusion:
  the mesh-data route doesn't reach the parts' index ranges from the goggles' pieces (they're held by a geometry /
  streaming manager we can't tie back). Recommended: learn per NVG model by a brief hide -- several shown and several
  hidden frames, both args buffers; parts = drawn in every shown frame and in no hidden frame.
- **NVG PART LEARNING built (culltrace.cpp LearnFrame / LearnAnalyse; Technical > Glass hunt "Learn the NVG's parts on
  the d-pad" + "Learn the NVG's parts now"):** 1.5 s after a d-pad right press (nvg.cpp OnDpad -> RequestLearn), if the
  current NVG model (settings::gNvgModelKey = hash of the added pieces' ids, game.cpp) has no parts learnt this
  session: frames 0-2 shown, 3-6 hidden (gNvgForceHide), 7-9 shown; the two most-drawn args buffers copied each frame,
  read 3 frames later; parts = in every frame 0-2, in 8 or 9, in none of 4-6. Kept per model for the session, published
  to settings::gNvgParts / gNvgPartCount; logged "nvg learn:". Failure (0 or > 48 parts) -> note asks to retry.
- **TODO -- REFACTOR (user, 2026-12-11): revisit the NVG part learning once the goggles can be identified more
  positively.** The brief hide is a stopgap: it needs the goggles in view, blinks them once per model per session, and
  depends on frame-to-frame draw stability. Leads: the goggles' CPU mesh data (no route found yet: 4 part searches, 2
  memory scans), the CPU part lists {count, start} found by the scan (who owns them), the 24-byte culling records.
- **NVG LENS CUT built (nvgcut.cpp, shaders/nvg_cut.hlsl, Technical > Night vision):** active when "Lens holes in the
  goggles" is on, the current NVG model's parts are learnt, and no learning / trace run is reading the args
  (settings::gNvgLearning). (1) **Slot pass** (SlotsCS, typed R32_UINT UAVs on the game's args buffer and our copy):
  run on a context's first cut draw each frame and after any Dispatch on it (culltrace's Dispatch hooks ->
  nvgcut::OnDispatch); goggles' slots copied to ours and their instance count zeroed in the game's; idempotent.
  (2) **Lens circle**: once a frame per stencil depth target (D24S8 / D32S8X24), a full-viewport triangle with a
  circle-clip PS writes stencil bit kNvgStencilBit (default 7), colour writes off, the game's state saved / restored.
  Eye: alternating eye = the frame's eye; two views = order of first cut draw per frame (first = left unless
  kNvgLensSwapEyes). Per eye: toggle, radius (% view height), offsets (% view). (3) **Our draw**: after each game
  DrawIndexedInstancedIndirect from a cut buffer (hudeye.cpp), the same offset from our args with the game's
  depth-stencil state + our test (stencil off -> EQUAL on our bit; ALWAYS -> EQUAL on our bit, write mask minus it;
  EQUAL -> our bit added; anything else -> not combinable, no cut); a lens that's off -> the game's state unchanged.
  Logs: "nvg lens cut:" (states made, each game DSS seen and how it's combined, 5 s stats). Known risks: the game may
  use stencil bit 7 (lighting artefacts in the circle -> change the bit), two-view eye order, learnt-part noise, and
  anyone else wearing the same NVG model gets the cut too.
- **Lens cut, first test (14:33-14:37):** the circle showed in the LEFT eye only, as a faint tint (not a hole), only
  on some surfaces (gone looking up). Log: learning kept only 2 parts (288/15468402, 720/15467682 -- the pair seen
  with every model, not the visible goggles; per-frame part counts 311/211/259 shown, 213/442/264 hidden: too noisy);
  game depth-stencil states in the cut draws: stencil read/write 04, FF, 08, all ALWAYS + REPLACE (pass op 3) ->
  the FF writers wiped our bit 7 wherever world geometry landed before the goggles; the tint = the game's lighting
  reading our bit. **Fixes built:** learning v2 (19 frames: 0-4 shown, 7-12 hidden, 15-18 shown; a frame's parts =
  every slot up to the highest drawn; voted: >= 4/5 shown, >= 3/4 after, <= 1/6 hidden); the game's own cut draws run
  with a copy of their state minus our bit (read and write); ClearDepthStencilView hooked (culltrace, slot 53): the
  circle is written again after each eye-target clear, and the n-th clear of a frame = eye n (shared depth target per
  view -> the right eye's circle); any other draw whose stencil test reads our bit on a target holding a circle
  clears the circle first (hudeye's draw hooks -> nvgcut::BeforeOtherDraw), re-written at the next cut draw.
- **Lens cut test 2 (15:49):** the hole showed only against the sky, about every other frame, and the settings didn't move
  it. Learning v2 still found 4 parts (24, 288, 720, 28263) -- its end-of-frame args copies held whatever culling pass ran
  last. Causes found: (1) the game records into deferred contexts on several threads at once, so the global per-target
  "circle written" flag and the n-th-clear eye rule followed record order, not GPU order; (2) every non-cut draw with a
  write-all stencil state (FF, REPLACE) wiped bit 7 wherever world geometry landed before the goggles -- the sky draws
  last, so the hole survived only there.
- **v3 (deployed 16:0x):** learning copies each indexed-indirect draw's 20-byte slot (CopySubresourceRegion on its own
  context, right before it draws, eye-sized colour targets only) -> exact parts drawn into the eye images per frame; cut
  buffers = the buffers those parts came from. The cut: per-context SCOPE (circle written at the context's first cut draw,
  cleared before OMSetRenderTargets* to another depth target, ClearDepthStencilView of it, FinishCommandList,
  ExecuteCommandList, ClearState); inside a scope every other draw whose stencil state touches the bit runs with it
  masked out (hudeye Before/AfterOtherDraw); the eye is picked on the GPU (TickCS after each eye-target depth clear,
  ResetCS at Present, CircleVS: eye = (n-1)*2/K, K = most common clears a frame); slot pass at the first cut draw of every
  command list. Log: "nvg lens cut (5 s): ... eye-target clears a frame a..b (K ..), N distinct eye targets".
- **16:51 hang (fixed):** learning v3 made its slot buffers on culltrace::Install's device -- hooks.cpp installs every hook
  from a DUMMY device / swap chain that it releases right after, so that pointer dangles. Creating buffers on it froze the
  game at learning start (no crash log, no Windows event). Never keep Install's device: take the game's from a live
  object (context->GetDevice / resource->GetDevice). nvgcut already did (args->GetDevice).
- **Lens cut works (17:03, user: "Works very well"; second NVG model learnt and cut correctly).** The eyes looked swapped
  only because NvgLensSwapEyes=1 was left on from the v2 test (not changed in that session): the GPU count rule was right.
  The user's ini was switched to swap 0 with the L / R values exchanged (same holes). Log then: 14..18 eye-target clears a
  frame over 2-3 targets -> v3.1 counts per target (8 GPU slots, TickCS gets the slot in b0; K per target).
- **NVG PROFILES (settings.cpp "N<key>.<setting>", group "NVG profile"):** the lens rows per NVG model, key = game.cpp's
  hash of the added pieces (settings::SetActiveNvg from MeshHideFrame on a change). Caveat: the key is the LAST gear change's
  added pieces -- another piece added after the NVG (a hat) would become the key.
- **Next asked (user): NV / thermal only through the lenses.** Known: NV / thermal are variants of the HDR lighting pass
  (container exports sg_HDRLighting_NV_ps, thermal slot 0x1CE), never caught live. Plan: find the lighting draw whose PS
  changes with the NVG mode, then run it twice -- the NV shader inside the lens circle, the normal one outside -- with our
  own stencil target holding the circles (the scene's circle is gone by then).
- **Why the NV shader was never caught (static, 2026-12-11):** GRB.exe+79CE70 stores each shader in the engine table
  (`*(mgr+0x14) + index*8`: HDRLighting 0x1C7, GammaOnly 0x1C8, LUT 0x1CB, **NV 0x1CC**, NV_ANSEL 0x1CD, **THERMAL 0x1CE**,
  VIG 0x1CF, VIG_LUT 0x1D0; HDRDisplay_ variants too) via GRB.exe+75D7A0 -> GRB.exe+2AE550, which calls the device's
  CreatePixelShader (vtable +0x78) with a NULL output -- validation only -- and keeps the bytecode pointer + size
  (object +0x10 / +0x18, vtable GRB.exe+4580690). GRB.exe+708AF0 then FreeLibrary's the container, so the real D3D
  shaders are made later from another copy; nvg.cpp only looked on calls with an output, by the export's memory.
  Built: every CreatePixelShader call (validation included) copies each lighting variant's size + DXBC checksum while
  the DLL is loaded; later shaders match by them ("night vision: lighting shader <name> made"). hudeye's Draw /
  DrawIndexed / DrawInstanced hooks log the lighting pass per frame ("lighting pass this frame: ...") and once per
  variant per 10 s its state (RT0 / RT1 / depth, viewport, PS SRV and CB slots) -- what drawing it twice needs (NV
  inside the lens circles, the normal variant outside).
- **NVG identity by its pieces:** each NVG key stores its pieces (ini "NP<key>=<id>,<id>", saved with its profile); on a
  gear change the known NVG (own profile, or parts learnt this session) whose pieces are all on the player wins over
  the last change's pieces -- a hat after the NVG no longer takes its place, an NVG worn since loading is found. Unknown
  NVGs still start from the last change's added pieces.
- **Lighting shader fingerprints (2026-12-11 evening):** the 19:07 run took none -- the game loads, uses and frees
  `shadercontainer_engine_win64_f.dll` before our CreatePixelShader hook goes in (the "isn't loaded yet" log line really
  meant "already gone"). Now read from the file at hook time (LoadLibraryEx as image resource + datafile: no code, own
  mapping; the export table searched by name; sg_<name>_ps = the bytecode's address at the DLL's preferred base,
  g_<name>_ps_size its size). A near miss (a lighting variant's size, other checksum) is logged, in case the game's copy
  differs from the file's.
- **Stale NVG parts (same evening):** the cut stopped matching after gear changes in the menu (the goggles' mesh streamed
  back in elsewhere in the shared index buffer). The slot pass now counts the slots it moves (counter element 8, read
  back every 8th frame); none for 1.5 s while the cut is on -> a copy of 4 views' args slots right after their slot pass,
  and culltrace.cpp Relocate() finds the shift that puts the learnt parts on slots with their index counts (per group);
  all placed = relocated, else the next d-pad press learns again.
- **19:52 run:** the 15 lighting fingerprints were read from the file, but no lighting shader was made after the hook
  (installed at the game's swap chain) -- the engine shaders are made before it. The CreatePixelShader hook now goes in
  at our own startup (hooks.cpp, the dummy device's vtable, before the game's device exists).
- **NVG vanishing in first person (same run):** NVG 0BD8A068B12555DA's piece 1BE2EF9223D (id not in the mesh id table)
  took face slot 5 by its position in the piece list and was hidden with the face; its learning then found 0 parts.
  The NVG's own pieces now never take a slot by position (game.cpp MeshHideFrame).
- **Lighting shaders caught (20:09 run, hook at our startup):** all 15 variants made at load (#376-389). The pass: one
  full-screen Draw(6) per eye image (3840x4320 fmt 24 in two-view), no depth target, PS SRVs 0-8 + 12, CBs 1,2,4,5;
  normal = HDRLighting / HDRLighting_VIG, NVG modes = HDRLighting_NV / HDRLighting_THERMAL, x2 a frame in two-view.
- **NV only through the lenses (nvgcut.cpp LensSplitDraw, hudeye DrawDetour):** the NV / thermal lighting draw is split --
  the lens circles into our own D24S8 target (eye from the GPU view counter of the slot circles were last written for, or
  the alternating eye), the last normal variant drawn where stencil bit 0 is clear, the game's NV shader where it's set;
  both from the untouched inputs. Setting "Night vision only through the lenses" (Night vision).
- **Thermal (2026-12-11):** splitting the thermal lighting pass changed nothing -- a view's thermal flag (+0x98 / +0x9C)
  makes the whole scene render as heat before the lighting pass, so only NV is split. Two follow-ups built:
  - THERMAL HEAT SHADERS (nvg.cpp): the engine's Heatmap_AddHeatSource / Heatmap_UpdateHeatmap / ComputeHistogramThermal
    (cs) and Heatmap_RenderHeatmap / PhysicSnow_Draw_ThermalVision (ps) fingerprinted from the container file,
    CreateComputeShader hooked (device vtable 18), binds counted per frame and logged when the set changes -- do bodies'
    heat come from heat sources (then the player's own could be left out: user wants no glow on their body / NVG / helmet)?
  - THERMAL COLOUR FILL (settings kThermalFill, off by default): the flag cleared every frame (stereo.cpp), the
    HDRLighting_THERMAL palette drawn inside the lens circles over the normal scene (fake heat). Logged: whether the
    game sets the flag again every frame.
- **20:44 run:** the heat map shaders (Heatmap_AddHeatSource / UpdateHeatmap / RenderHeatmap) never ran, thermal on or
  off; only ComputeHistogramThermal ran, x2 a frame (per eye) with thermal on. So bodies' heat isn't a heat-source layer:
  each material shades itself as heat when the view's thermal flag is on. The game sets that flag every frame (59 of 59
  re-sets after our clear), so the faked lens-only thermal ("Lens Only Thermal(Faked)") holds while thermal is on.
- **HEAT HUNT (game.cpp heathunt::, dashboard Technical > Heat hunt):** by halves over the float-looking dwords of the
  player's mesh components and render nodes (comp+0x40), 0x300 bytes each: step 0 zeroes them all, then the user answers
  glow GONE / still THERE. Zeroed values are rewritten every frame; Stop puts every value back. Looks for the per-mesh
  warmth value thermal shading uses (to cool the player's own body / NVG / helmet).
- **Heat hunt step 0 (21:00): no glow change** with all 1429 float-looking values of the player's mesh comps / nodes
  zeroed. **Body vs gun compare (21:06, 27 body / 11 gun pieces):** only two consistent differences -- mesh component
  +0x58 flags bit 0x40 (body 0xE1, gun 0xA1) and render node +0x80 float (body 0.1014 all, gun 0.3471 all; zeroing it in
  the hunt did nothing). HEAT TEST setting (Heat hunt) clears the bit and / or sets the node value to the gun's on the
  player's own pieces.
- **Heat test (21:09-21:10): no change** with comp+0x58 bit 0x40 cleared and / or node+0x80 = the gun's on the player's
  pieces. Thermal warmth: parked (not a per-mesh value on the component / node; maybe material or entity level).
- **FIRST PERSON HEAD BONE (view profile 3, 2026-12-11):** a from-scratch mode. settings kHeadBoneView (set by the
  profile) masks FirstPersonFeatures() and LeanOn(); ApplyPoseEdits returns before the last-stage writes (no pose edits);
  stereo.cpp puts the eyes' centre at game.cpp HeadBoneEye(): the bone named Head's world position (ExactHeadPoint now
  stores it with its model rotation and the character frame) + kHeadBoneEyeCm (right / forward / up, model frame +X / +Y
  / +Z) turned by the head's model-space rotation since its neutral (taken per skeleton and at each recenter). No headset
  position; the view's rotation = the headset's. Mesh hiding (MeshHideFrame, inside ExactHeadPoint) runs as before.
- **HEAD BONE BODY IK (game.cpp HeadBoneIk, profile 3, 2026-12-11; user: real head movement moves the neck and down the
  body, camera attached; head turns with the headset; past reach the hips move and the legs bend).** At the last edit
  stage on the untouched animation: target = animated Head + the headset PIVOT's movement (stereo: headset position less
  R*eyeOffset, against refPos less Ryaw*eyeOffset -> nods / turns don't move the body), in the model frame via
  conj(frameRot). Spine (s.spine) leans by two tilts from up (no twist) up to kHbMaxLeanDeg of horizontal reach; then
  hips shift (kHbMaxHipShiftCm) and drop (kHbMaxCrouchCm, never rise); legs two-bone IK back to the animated feet; head
  rotation = headset (model) * a constant taken at the neutral (first frame / recenter); whole model pose mirrored into
  [owner+0x200]. Camera = the Head bone read back + headRot * eye offset. Log: "head bone ik:" every 2 s (pivot, hips,
  drop, lean, head's miss).
- **Head bone IK head rotation, 2026-12-12 (user: head ~30 deg right of the view even after recenter; didn't roll; "accept
  all head bone motion, including rotation, and just layer our rotation on top"):** the neutral-matched head (hm * conv)
  is gone. Stereo sends W = headRot * conj(game yaw) -- the headset's turn from the game camera's level yaw, in the world;
  HeadBoneIk sets the head's model rotation to conj(frameRot) * W * frameRot * the animated head's own (before our
  lean). The camera's eye offset turns with the head bone's real rotation (HeadBoneEye), not the headset's.
- **Head bone mode + arms (2026-12-12, user: "add arm IK and our anti ADS stuff"):** ApplyPoseEdits, profile 3, last
  stage: HeadBoneIk, then the ordinary pipeline continues for the arm IK and the gun drive (s.armsOn / s.weaponOn) with
  the hand-off forced to at least level 1 (no facing / lean / crouch / body offset / torso turn / Animation off). IkFrame
  no longer returns early in this mode (the solver needs the bones). Stereo places the hand targets off the eyes'
  centre (anchor + place * (controller - headset)), rebased on the Head bone. Profile 3 shows Arm IK, Hands, shoulder
  offsets and the Shooter Stance; the user's P3 ArmIk / HandsOnGun / ShooterStance set to 1 (ini backup in the
  scratchpad). Two-handed grip allowed in this mode. Cancel ADS camera / ADS from alignment are global (never masked).
- **Why the view doesn't turn with the left stick:** the view's yaw is the game camera's (right stick / our steering) +
  the headset; the left stick turns the character (and its head, and a vehicle) but not the game camera.
- **HEAD BONE VIEW (2026-12-12, user: "The camera should be following the head bone exactly, and any camera translation
  from our hmd should only go to the head bone"):** HeadBoneIk publishes the animated Head's world rotation A (frameRot *
  model rotation, before our turn). Stereo: W = headset * conj(game yaw) (sent to the solver, layered on A); view =
  W * A * K, K = conj(A) * game yaw at the first frame / each recenter (view = headset at the recenter); T = A * K *
  conj(game) = the animation's head turn since. The eyes' centre = the Head bone + offset (HeadBoneEye), no headset
  position; hands placed with view * conj(headset rotation); the head's pivot movement mapped through T * game * undo.
- **Recenter in the head bone mode (2026-12-12 09:05-09:06 log):** six recenters took head neutrals tens of degrees apart
  (model rotation 0.538 0.446 0.206 -0.685 vs 0.111 0.696 -0.205 -0.679): HeadBoneEye's neutral read the Head bone back
  with last frame's headset turn already on it. Now, with the head bone view on, the eye offset is in the view's axes
  (view = Head bone * K: rigid on the bone, no neutral of its own).
- **CANCEL ANIMATION PER PART (game.cpp HbCancelParts, profile 3):** before the IK, a cancelled part's bones take the
  reference pose [owner+0x1F0] (parts = BuildBodyParts', as Preserve Animation For:); the root (parent 0xFFFF) its own
  toggle -- base facing (kRootBaseFacing about up) at the origin, its animated local logged once. All off by default.
- **Head bone view fix (2026-12-12, user: right stick turned the head and hands; with the camera behind the body the
  head's rotation inverted):** the headset turn had been W = game * R * conj(game) -- about the game camera's axes. Now
  in the head's own frame: view = A * K * R (R = undo * headset), head bone = A * L with L = K * R * conj(K) sent to the
  solver (model: headRot0 * L), room -> world = A * K * undo for the hands and the head's pivot movement. The game
  camera's yaw appears only in K (taken at the recenter). Standing still, the right stick turns only the (invisible)
  game camera -- the game turns the body to it only when moving.
- **Right stick turns the body in the head bone mode (2026-12-12):** a camera steered to the VIEW would loop (view = body +
  head turn; the body follows the camera when moving -> it chases the head turn forever). Instead: our yaw D (g_steer.W,
  the turn stick) is the target -- the camera is steered to D (stereo CAMERA STEER, wantYaw = gameYaw in this mode);
  HeadBoneIk step 0 turns the root about up by D - the capsule's yaw (on its animated rotation; not in a vehicle), so the
  body, head and view turn with the stick standing still; moving, the game turns the capsule to D and the extra goes to 0.
  Movement-follows-head off in this mode (forward = the camera = the body). Setting kHbBodyFacesCamera.
- **ADJUST ANIMATION FOR (game.cpp HbAdjustAnimation, profile 3, 2026-12-12; replaces the cancel toggles):** per part (0
  root, 1..10 BuildBodyParts' parts) and axis, how much of each bone's local motion from the reference pose
  [owner+0x1F0] (root: base facing at the origin) passes: position per component, rotation as the rotation vector of
  anim * conj(ref) (parent's axes; the root's = the model's, Z up) per component. All 1 by default. The hands' grip on
  the gun (LearnAnimHands, now a function) is learnt first from the untouched animation -- the right hand landed below
  the grip because it was learnt from the cancelled pose. SPECIAL MOVES (kHbAnimBoost, first guess): stance input not
  hip / ADS with a gun in hands, or the root > 25 cm from the origin -> all strengths toward 1 over kHbAnimBoostSeconds;
  each change logged "adjust animation: special move ..." with stance / gun / root offset.
- **"Play animation" search (2026-12-12, static):** no standalone play-animation call found for gameplay moves. Gameplay
  ACTIONS (~235 classes: vtables whose slot +0x80 is the shared finish GRB.exe+2A13FE0, DATA refs around GRB.exe+4845438..
  4850720 and others) run on an ACTION MANAGER (vtable GRB.exe+48CE330, 0x100-byte heap object, ctor GRB.exe+299C6F0, made
  in 12 places): update GRB.exe+2A3C260 walks +0x20 (u16 +0x2A) and lists +0x78/+0x88/+0x98 (ptr, u16 +0xA), runs actions
  with state +0x26 == 1 (vt+0xC0), ends +0x56 == 1 ones (GRB.exe+2A251A0); called from GRB.exe+2A335F0 and the manager's
  vt+0x58 GRB.exe+2A33730(phase 2 / 6). Action +0x38 = its manager. Actions drive the animation graph through
  [animComp+0x110] (variables / flags by hash) -- e.g. the reload's float 0x760BE06; the graph has its own climb IK
  (strings ClimbIkNode, ClimbIKEffectorData, ::ANM_CG_Nav_Climb). Scripted / cinematic animation is separate: Kino
  (Anim::UpdateKino, KinoAfterSkeletonWithInteractions) and Theater clips (ActorBodyAnimationClip, GameplayAnimation).
- **ACTION WATCH (game.cpp actionwatch::, head bone mode):** finds the player's manager through the player's components
  (2 levels) and logs "action watch: + class GRB.exe+X" / "- class ... (ran N ms)" -- to name the special moves.
- **2026-12-12 settings:** Near clip plane moved to Technical > Rendering (one value for every profile, 0.01 m as all
  four had). The full-animation boost now keys only on actionwatch::kSpecialClasses (empty until the action watch log
  names the climb / vault / vehicle classes; the stance / root guess caught most idles). Per-part Rotation / Position
  Smoothing (kHbAnimSmooth, s, 0 = off): a low-pass on each bone's adjusted local, fading out with the boost.
- **HEAD DIRECTION (2026-12-12, profile 3, kHbBodyFacesCamera "Body follows hands and movement"):** three yaws. W = ours
  (right stick, g_steer.W = g_cameraYaw). Chest C = HandsCenterYaw (hands placed from W + headset only -> no loop),
  within kChestTurnLimitDeg of the head yaw, held when hands are down, timed kChestTurnSeconds. Legs Lg = g_moveFaceYaw
  while the stick moved the player in the last 150 ms (backward past kLegsFaceLimitDeg from the head), standing held
  until C is past the chest limit from them -> they turn to C (stand-in for turn in place), timed kBodyTurnSeconds.
  Root turned to Lg against capsule + the root's OWN animated yaw (twist 2*atan2(z,w) - kRootBaseFacing: no double turn
  with the game's turn in place); SplitBodyTurn(C - Lg) (helper shared with Body faces 5). Published chest yaw
  g_hbAnimBodyYaw + g_hbDecoupled with the animated head. View: a = Rz(W - chest) * A (stereo), K retaken on a
  decoupled/coupled switch with W set to the old view frame's yaw (no snap). Solver head = Rz_model(W - chest) * headRot0
  * L (neck counter-twist). Camera steered to the chest (HeadBoneBodyYaw). MoveStick re-enabled in profile 3. Vehicles:
  coupled, HbAdjustAnimation and body IK translation skipped (arms only). Log "head direction: ..." every 2 s.
- **Action classes (log 2026-12-12 10:52-11:10, matched to pad buttons):** 49B6DE0 NVG flip (~1.0 s, d-pad right);
  4A39938 crouch / stand (1.2 s, B); 4A32F18 jump / vault (0.3-1.8 s, 15-150 ms after A; some without A = drops?);
  4A1D278 0.24 s unknown (before some jumps); 4A39150 1-7 s constantly (user: turning); 4845940 the base on-foot action
  (runs all session); 484B350 -> 484B208 + 484B490 1-2 s with the base action stopped (user: going prone). Special
  (full animation): 4A32F18, 484B350, 484B208, 484B490.
- **Head bone fixes (2026-12-12):** (1) HAND REBASE put the hands back onto the old head point (CentroidRaw) while stereo
  measured them from the Head bone (g_headBonePos) -- a fixed world offset on both hands and the grab point (two-hand grip
  missed by 14-17 cm while the box lit); now g_headBonePos in profile 3. (2) Decoupled, room -> world = Rz(W) * undo, not
  through the animated head (its turn since recenter swung hands / gun). (3) FirstPersonFeatures() = !kThirdPersonMode
  (head bone mode gets the ADS / reload anim blocks, fire ready, manual reload, shoulder-swap block); head sticks
  excluded there by !kHeadBoneView. (4) Right stick: W's change shifts the held chest / legs facings and their
  TimedYaws at once. (5) Per-part "Full Animation Amount" kHbAnimFull (boost * amount). Open: at the callback the gun's
  node sat 7-20 cm from its driven bone 468 in profile 3 (0.000 m in the other profiles); the entity matrix's +Y = the
  bone's (0 deg), the shots follow the bone.
- **GRAB POINT from the controller only (2026-12-12, user: "the ik should only be an attach point, not an execution
  point"):** t.grab = the controller's tracking origin + half its render-model tip (+ Grab point adjust), in the
  controller's axes -- no longer the wrist target (hand offsets) based; RebaseHandTargets shifts it with t.pos so it
  stays in the pose's frame. Slots, two-handed grip, magazines all test from it; the IK hand is only drawn there.
  (Same day, user: "the wrist of the controller, not the mesh, so the halfway is always halfway the length of the
  controller") -> t.grab = the midpoint of the render model's "base" and "tip" components (vr::ControllerBase, looked up
  with the tip; "controller base:" log line); a model without "base" falls back to halfway wrist target -> tip.
- **SHOTS FOLLOWED THE CHEST (2026-12-12, profile 3):** the pose was read twice per frame (stereo's PlayerHeadPoint, then
  HeadBoneEye's), so IkFrame ran twice: the first run restored the game's gun bone 468 (RestoreGunBone), the second
  measured it -> g_gunAim = the game's held gun (yaw ~ camera + 40, i.e. the chest), and "the gun's node 0.15-0.2 m from
  that bone". HeadBoneEye(..., readPose) now skips the read when stereo already did it this frame.
- **WRIST AT THE CONTROLLER'S BASE (kWristAtControllerBase, default on; user: wrist bone at "the exact base of the
  controller ... Only the hand should follow the direction"):** game::WristInController = render model "base" (Quest+:
  (+-0.3, -0.3, 14.9) cm, OpenVR axes) + Wrist adjust forward / up / outward; stereo places both hand targets with it,
  the grab point undoes it. The per-hand Forward / Up / Out offsets are only used (and shown) when it's off.
- **2026-12-13:** the wrist at the controller's base is always on (toggle + Wrist adjust removed); the per-hand
  Forward / Up / Out offsets are now measured from the base (all profiles zeroed in the user's ini and
  default_settings.h; backup in the session scratchpad). SLOTS VIEW in profile 3: g_w2t (world -> tracking for the
  drawn boxes) was the other profiles' (old head point + game camera yaw) while hands / grab point use the Head bone
  eyes + Rz(W) * undo -> drawn boxes sat away from where the grab is tested; the head bone block now sets g_w2t from its
  own anchor / place. The weapon boxes were already on the gun's sockets (wb-HandLeft, the magazine home, the gun's
  root rotation).
- **2026-12-13 (after alpha-3 7bed67a):**
  - CONVERSATION BLUR: the PFX_DepthRangeBlur vtable copy found 3 objects, hooked 1, logged no drop -> now rescans
    (every 2 min at most) while the hooked object isn't asked. And the effect's pixel shaders (DepthRangeBlur_
    GenHalfTarget / Horizontal / Vertical, plain / Edge / Fog; shadercontainer exports) are fingerprinted (nvg.cpp
    kBlurNames) and their draws SKIPPED while "Conversation blur (depth range)" is off; each logged once per 10 s with
    RT0 / RT1 and blend ("conversation blur: ... SKIPPED").
  - CONVERSATION CAMERA (head bone, on foot): log 09:01-09:03 -- the game held its camera (camera steer: "the game
    holds it -- the view follows it") and swung it; our W followed. Now W is kept while held (turn stick + >45 deg
    jumps only) and kept when steering resumes. Vehicles unchanged.
  - WEAPON SELECTION: Steam Input action names at GRB.exe+1D4F60 (GetDigitalActionHandle into one object:
    interact +0xBD0 (index 7), toggleHud +0xC18 (16), selectPrimaryWeapon +0xC88 (30), selectSecondaryWeapon +0xC90
    (31), selectSidearm +0xC98 (32), nextWeapon +0xCA0, previousWeapon +0xCA8, stowWeapon +0xCB0; base +0xB98);
    polled by GRB.exe+1E6A70 per Steam controller (0x10B0 blocks at +0x9E0) -- only with a Steam controller.
    WEAPON SELECT WATCH (game.cpp weaponwatch, kWatchWeaponSelect): 3 s after key 1/2/3 or pad Y, the weapon component
    page (current item handle +0x1B0, switching +0x3C0) guarded; writes in +0x000..+0x3FF logged with writer / stack.
  - PROMPTS: no readable interaction names in the strings (hashed); next: the UI scan ("Find UI players" / "Write UI
    list") with a "loot cache" / "grab body" prompt on screen, to find the prompt's UI element.
- **Conversation blur is NOT the depth range blur (2026-12-13 09:47):** page 0x17 "NPC conversation" up 09:47:14-40,
  the DepthRangeBlur pixel shaders were made but never drew; meanwhile the UI target took ~170 draws a frame (6-16 in
  gameplay). User: it doesn't move with the camera and shows "visible boxes, almost like someone made a false blur
  texture" -> a UI backdrop (a box-filtered capture drawn in the UI). hudeye: 1.5 s after page 0x17 comes up, one frame
  is recorded to bpvr_hud_draws.txt (UI-target draws with their textures), 3 conversations at most.
- **Conversation backdrop + camera (2026-12-13 10:07 log / dump):**
  - BACKDROP: page 0x17 adds one pixel shader drawing 4 full-screen Draw(6) passes per eye into the final image (the UI
    target, fmt 24 3840x4320, last before the back-buffer composite), textures 4x4 / 64x64 / 4x4; never in gameplay.
    hudeye SkipConversationBackdrop: full-screen passes into the UI target outside page 0x17 are learnt; during it, an
    unknown one (never a lighting variant) is skipped unless kConversationBackdrop.
  - CAMERA: job "Ai::UpdateDialogueCamera" (set up in GRB.exe+13F0C00, fn GRB.exe+13B87A4 = [obj] vt+0x420) on the
    service [GRB.exe+5A65B90] (0x18 bytes, made by GRB.exe+20846A0, vtable GRB.exe+480DDC0). vt+0x420 = GRB.exe+20E4FC0:
    active dialogue (GRB.exe+20A6E60) -> +0x1338 director GRB.exe+20E7A30 (shots; camera transform GRB.exe+20E58C0 on
    +0x2AE0; FOV via [GRB.exe+5B54710]+0xE8) and +0x1340 GRB.exe+20E7FC0. "Ai::UpdateCamera" = GRB.exe+10F94C0 on
    [GRB.exe+5A65B68]. game.cpp dlgcam: vtable copy with slot +0x420 a no-op while kConversationCamera is off.
    The conversation's camera cut (10:07:37, 78 deg in a frame, vFOV 50 -> 15.2) had turned W via the >45 deg jump
    rule; in head bone mode on foot that rule now needs a >2 m teleport too.
- **2026-12-13 (later):** conversation camera / backdrop / depth blur apply in first person only (FirstPersonFeatures;
  labels "1st person: ..."). User: blur gone; the camera no longer follows conversation cuts (the player model moves to
  a fixed spot for the scene while the eyes stay where the talk started -- open; 2026-12-16: the moved body is NOT the
  player entity the eyes ride -- see "Conversations 2026-12-16" and its SCENE BODY CENSUS).
  - MAGNIFIER (ADS + d-pad right; Steam action name "switchScope", gameplay code name-hashed): TOGGLE WATCH gets a 1.5 s
    window after d-pad right while aiming, logging every steady-dword change past the caps, tagged [MAGNIFIER].
  - RETICLES: no reticle / scope shader names in either shader container (material shaders). GLASS HUNT at FOUND now
    copies the found draw's PS textures t0-t15 (mip 0, staging, recorded on the draw's context) and writes them at
    the next presents as bpvr_found_t<slot>_<w>x<h>_f<fmt>.dds (DX10 header; BC / 8-bit / 16-bit formats).
  - switchScope = Steam action handle +0xCC0 (index 37; switchTrigger +0xCB8, switchUnderbarrel +0xCC8) in the
    GRB.exe+1D4F60 table.
  - RETICLE CAPTURE (hudeye reticlecap; user: "the reticle is drawn only to the HUD. Something has to link the optic to
    the reticle"): textures read by UI-target draws are learnt while not aiming; 0.8 s into a held LT, new ones (12 max)
    are copied and written as bpvr_hud_tex_<n>_<w>x<h>_f<fmt>.dds with the texture pointer logged (to search memory for
    what holds it -> the optic's data). 3 presses a session. glasshunt WriteDds / CopyForWrite shared.
  - The HUD reticle isn't hidden by the mod: it only shows in the game's own ADS, which first person blocks (ADS anim
    block, Cancel ADS camera). The aim-behaviour descriptors (bpvr_ads_behavior.txt) are camera rig data (FOV / offsets),
    no reticle. The reticle capture now also asks for "Write UI list" (settings::RequestUiList) at the same moment, so
    bpvr_ui.txt shows the HUD entries (live / idle, strings, names) while the game's reticle is up.
- **Magnifier / reticle results (live 10:51-10:52):**
  - Each ADS + d-pad right flips GUN ITEM +0x9C 2 <-> 1 (held; the game's sight in use), with [item+0x2D0]+0xC2 1 <-> 0,
    gun component (vtable GRB.exe+4A3D528) +0x3D0 / +0x3D4 the flip angles (0 / 90, easing) and +0x154 10 -> 4 -> 10 while
    it plays, gun entity +0x08 0xD -> 0xF -> 0xD. settings::kOpticMagnifier (per optic: Off / magnified at sight 1 / 2)
    picks Magnified vs Holographic from it (game.cpp g_gameSight at the frame callback).
  - weaponwatch: d-pad right while aiming arms the write watch on the gun item around +0x9C (the switchScope handler +
    its stack).
  - Reticle capture 10:51:30: 12 new HUD textures while aiming: tex_7 4096x4096 A8 = the HUD font atlas, tex_11
    256x256 BC3 = a soft radial glow (scope edge?), the rest BC7 (WIC can't decode): 16x16, 256x16 (BC3), 256x256 (tex_2,
    tex_5), 64x64 (3, 8, 10), 32x64, 32x32 (BC3), 64x44. The reticle is most likely tex_2 or tex_5. bpvr_ui.txt has no
    names on the entries. Next capture also searches memory for each texture / view pointer's holders (2 levels).
  - (Same day, user) "Optic Alternate" replaces the magnifier choice: per optic, Off / when the game's sight (+0x9C) is
    1 / 2, plus a full alternate set (OpticAlt*: sight, magnification, window offsets / radius, zero, elevation,
    windage, dot, tube; shown only while it's on); OpticsFrame picks the set. Optics with no profile start Holographic.
- **switchScope traced (live 11:32:05):** gun item +0x9C written by GRB.exe+21968FB in **SetSight GRB.exe+21968F0**
  (item, value): +0x9C = value, then the firing component (QI 0xc8b69c2d at item +0x190) vt+0x218 (refresh). Called by
  **GRB.exe+22EFB40** (handler: event id 0xA3 / 0xA4; this +0x120 = gun item handle, +0x128 attachment slot, +0x12C
  wanted state): if GRB.exe+2146B40(item, slot) (= [[item+0xD8]] +0x88 + 4 * slot, 8 slots, 3 = none) != wanted ->
  GRB.exe+2190EC0(item, slot) (toggle: next state GRB.exe+2572090, set GRB.exe+2194C30); then sight =
  GRB.exe+214F3B0(item) (= GRB.exe+2569F20([[item+0xD8]], 4) -> GRB.exe+214F2C0) -> SetSight. Dispatched by the event
  bus GRB.exe+1A00F30 (listeners per event id: {fn at +0x20}). Other SetSight caller GRB.exe+36523C0.
  game.cpp logs the state object (vtable, 8 slot states, 0x200-byte dump) on gun change and on each sight flip.
- Reticle capture 11:32: 0 new HUD textures -- the game's ADS (where its reticle shows) is blocked in first person; the
  capture also needs 600 frames learnt while not aiming now.
- **Attachment slots (user, 2026-12-13): 0 barrel, 1 magazine, 2 muzzle, 3 rail, 4 scope, 5 stock, 6 trigger,
  7 underbarrel** (the state object [[item+0xD8]], vtable GRB.exe+4877FD0: +0x88 + 4 * slot = the attachment's MODE --
  live: "0 0 0 0 0 0 1 0" at sight 2, "0 0 0 0 1 0 1 0" at sight 1: the magnifier = scope mode 0 / 1, trigger 1 = fire
  mode?; +0x140 + 8 * slot = one object per slot, 0x240 apart). The sight in use = from the scope slot's mode.
  Crash 12:02 (menu, swapping optics; crash log empty): overlapping reticle holder searches shared static buffers ->
  per-search buffers, one search at a time; screen-sized / render-target textures no longer captured.
  - User: the magnifier's alternate (zoomed) mode changes the HUD reticle -> the reticle follows the scope slot's mode.
    Reticle capture also runs 0.4 s after each sight flip while aiming (up to 8): the texture new then = that mode's
    reticle. game::GameSight() exposes g_gameSight.
- **12:33 run:** reticle capture's one genuinely new texture = **bpvr_hud_tex_11, 1024x1024 BC7** (the rest the same small
  set as before; the after-flip captures found nothing new -> likely a reticle SHEET, the mode picking the region).
  Holders: tex_11 in one place with no class header within 0x400 (a plain table); the small HUD images in texture
  wrappers vtable GRB.exe+45CF518 (+0x18 texture, +0x20 view). Scope slot object (vtable GRB.exe+48A3988): +0x08..+0x20
  game-data pointers (0x7FF4... region: the scope attachment's descriptors), then 7 x 0x40 entries {ptr or sentinel
  GRB.exe+5968418, value, name hash (F9442AF3, 997D5652, ECAEE0FB, 9FEEF82B, 8D47F04F, 55CC3A0F, 63662BC6)}. Next build
  dumps those descriptors and 0x40 bytes around class-less holders.
- OPTIC ALTERNATE now from the scope slot's MODE ([[item+0xD8]]+0x98; 0 = base, else alternate; user: drop the manual
  choice); g_gameSight (+0x9C) kept for the reticle capture's flip trigger.
- Reticle: user -- none of the captured HUD textures is the reticle (tex_8 / tex_9 = ADS HUD items). It may be a vector
  shape (Phoenix UI triangles, no texture) or drawn into another target. hudeye RETICLE FRAMES: full draw dumps
  (bpvr_hud_draws.txt) 1.2 s into a held LT and 1.5 s after release (2 pairs a session) -> diff for the ADS-only draws.
- (User: trace from ADS instead.) Game ADS adds one Phoenix UI movie (12:02:28 "83 UI handles (was 82)", entry #55 live
  at once = the scope / reticle overlay). weaponwatch: on each LT press, the UI manager [GRB.exe+5A52388] (handles +0x5C,
  u16 count +0x66) is write-guarded 2 s -> the code that adds the movie + its stack (ADS -> HUD -> movie open, which
  must name the movie / reticle).
  - (User: another HUD element appears with ADS besides the reticle.) The watch now keys hits by writer + call path (first
    3 game frames on the stack), so two movies added through the same code from different callers both log; at the end
    of the UI-manager window every movie entry added (vs the list at arm) is logged: entry / player / core vtables, rect,
    and its strings (FindUiStrings) -- to tell the reticle's movie from the other one.
- **Reticle frames 13:09 (aiming vs not):** LT adds NO UI movie (81 throughout) -- the ADS HUD (ammo + load bar,
  quick item, d-pad attachment options muzzle / fire mode / optic / underbarrel, the reticle) is an existing movie. The
  final image (UI target fmt 24) gets 60 draws aiming vs 38: the extra ones are generic UI quads (ps ...9F84B8, 6
  indices; t3 = a 256x256 mask on all) with t0 = 1024x1024 BC7, **512x512 BC7 (never captured: past the 12 limit)**,
  256x256, 64x64, 64x44, 32x32, 32x64, 16x16, 4x4, text (4096 atlas), plus a full-screen composite (ps ...476AB8) of last
  frame's 3840x4320 RGBA8 layer. User: tex_11 (1024x1024) isn't the reticle -> the 512x512 is the candidate. Capture
  limit raised to 32.
- User: none of the post-13:00 captures (incl. the 512x512) is the reticle. RETICLE HUNT (hudeye reticlehunt,
  settings::kReticleHunt "Reticle hunt (hold LT, grip off hand)"): UI-target draw signatures (kind, count, start, ps, t0)
  learnt while not aiming; while LT is held the new ones are collected 1 s, listed, then hidden one at a time for 2 s in a
  loop; an off-hand grip press logs the one hidden then ("MARKED #n") and saves its textures (glasshunt CaptureFound).
  If nothing hides the reticle, it isn't drawn into the final image's UI layer (3D on the lens? -> the glass hunt).
- **RETICLE FOUND (reticle hunt 13:41):** the reticle disappeared with draw #0 = the aiming-only full-screen Draw(6)
  into the final image (UI target) that composites a 3840x4320 RGBA8 LAYER (t0). Read back: the reticle (circle, four
  ticks, dotted drop line; orange, R up to 129 / G 54, alpha 0) centred at ~(1920, 2160) of the eye. No draw writes that
  layer in the aiming frames recorded -> it's rendered at ADS start / mode change and reused. hudeye reticlelayer: the
  layer = t0 of the aiming-time Draw(6) into the UI target with a full-size RGBA8 t0; every draw INTO it then logged once
  per (vs, ps, count, t0) with its textures saved as bpvr_layer_<n>_t<slot>_*.dds.
- 13:51 run: the layer was found (000001FC319E6E60) but NO draw rendered into it afterwards, through two magnifier flips
  -> it isn't drawn as a render target. Now also watched: CopyResource / CopySubresourceRegion into it (culltrace
  NoteLayerCopy, logs the source), a compute pass with it bound as UAV (NoteLayerUavs, logs the compute shader), a draw with
  it bound as UAV (hudeye RtsUavsDetour), and draws with it as the 2nd render target (Ctx::rtRes1). "reticle layer: written by".
- 13:58 run: again nothing wrote the layer (no draw, copy, compute UAV). Now: every full-size RGBA8 texture composited
  while aiming is tracked (up to 4, "reticle layer <n>:" with sample count, bind / misc flags, usage, and whether an RTV of
  it was ever bound), plus ClearRenderTargetView (vt 50) and ResolveSubresource (vt 57) hooks in culltrace, and
  UpdateSubresource via suntiles -> culltrace::BeforeUpdate.
- 14:05 run: the layer (3840x4320 RGBA8, bind 0x28 = RT + SRV, 1 sample) IS a render target -- cleared twice a frame
  (once per eye) on worker threads. Its draws were missed because hudeye::OnSetTargets (plain OMSetRenderTargets) only
  tracks binds while the HUD shift / dump is on, and Classify's RTV cache can go stale. Fix: binds tracked while a layer is
  known, Ctx::rtLayer checked on each bound view's own resource. Composite issued from GRB.exe+2B4EB9 <- 710642 <- 6DE965
  <- 646426 <- 70FAE7 <- 260374 <- 26DA8D <- 2716BB <- 26D98C <- 7DBF7 <- 775F6 <- 42DD334.
- 14:13 run: even with binds tracked on the view itself, no Draw / DrawIndexed / instanced draw into the layer, though it
  is cleared twice a frame -> it must be filled by INDIRECT draws (DrawIndexedInstancedIndirect / DrawInstancedIndirect,
  the GPU-driven mesh path) -- i.e. the reticle is likely a 3D mesh rendered into its own layer. OnDraw added to both
  indirect detours ('X' / 'Y', the args offset in place of the count). The "UpdateSubresource" hits were a freed layer's
  address reused by a buffer: IsReticleLayer now requires a Texture2D.
- **14:19 run: the reticle's draw found** -- a DrawIndexedInstancedIndirect (args offset 0) into the layer, vs
  ...47F8 / ps ...60F8, viewport 0,0 3840x4320 (one eye), right after the layer's clear. Tracked slots gave only t6 = 64x64
  BGRA blue noise and t7 = 4x4 (engine globals) -> the material's textures are above slot 7. Stack: GRB.exe+765FC4 <-
  6B2598 <- 6D0D20 <- 6CD1B7 <- 6D2C64 <- 6D2DFE <- 6CF671 <- 6B5A32 <- 6B5EA8 <- 6463A9 (the composite: 646426 -- the
  same pass function at GRB.exe+646xxx renders the layer and composites it) <- 70FAE7 <- 260374 ... The reticle = a mesh
  (GPU-driven path). OnDraw now reads all 32 PS + 16 VS slots from the context (PSGetShaderResources) and logs one line per
  distinct draw + texture set, saving each texture (bpvr_layer_<n>_t<slot>_*.dds).
- 14:24 run, all slots: the reticle draw's textures are t6 blue noise 64x64, t7/t12/t26 4x4, t8 3840x4320 R32_FLOAT
  (a depth copy), t13 8x8, t17 1x1 R16_FLOAT, t19 + vs t1/t7/t8/t9 buffers (GPU-driven vertex / instance data).
  NO reticle texture: the reticle's shape is its MESH (geometry, emissive), and a magnifier flip didn't change the texture
  set. Options: one-time capture of the finished layer per optic + mode (crop, saved with the profile + its angular size
  from the game's ADS vfov), or force the game's reticle pass (the pass function around GRB.exe+646300) outside ADS and
  sample the live layer.
- The reticle pass = FUN GRB.exe+646160 (callers: GRB.exe+6F5F40 + 3 data refs). It runs when any of 7 render lists on
  [[param_2+0xB58]+0x41E8] is non-empty (counts at +0x5220, +0x5170, +0x50C0, +0x55E8, +0x5A60, +0x59B0, +0x5538), renders
  bucket 8 (only if one of the first three is non-empty) then bucket 4 via GRB.exe+6B5A80 (the reticle's indirect draw is
  in bucket 4, return GRB.exe+6463A9), then composites (GRB.exe+6B9E400 call -> 646426). So the reticle is a MESH queued
  into a special render bucket, not a texture the pass picks; the asset comes with the optic's own mesh / material.
  (2026-12-13) OnDraw now reads all 128 PS slots + the PS constant buffers.
- **14:35 run: THE RETICLE TEXTURES** -- the reticle draw's t32 = 128x128 B8G8R8A8_UNORM_SRGB (f91), user-confirmed:
  layer_0 = base mode (circle, ticks, centre dot, glow), layer_1 = the magnifier mode (circle, ticks, 4 drop dots). Colour
  on black, alpha 255 everywhere -> drawn ADDITIVE. The draw also binds b3 (64 bytes, material params?) and many engine
  slots (t64.. t99: lighting / atmosphere). The reticle is a quad mesh in render bucket 4 of the pass GRB.exe+646160,
  sampling its material's t32.
- RETICLE LINK (game.cpp ReticleLinkSearch / ReticleLinkFrame): on a new reticle draw, a background BFS (5 hops, 0x400
  bytes a node, 400k nodes max) from g_linkRoots = gun item, gun entity, attachment state object [gun item+0xD8 handle],
  scope slot object [state+0x160] for the t32 texture or its SRV; logs "reticle link: FOUND (depth n) root +off -> node
  (vtable) ..." and keeps the shortest path, re-read every 2 s ("the path now reaches ...") -- with the game's ADS blocked
  again that shows whether the texture is resident without it.
- 14:50 run: forward walk (5 hops, ~170k objects, 94 ms) from gun item / entity / attachment states / scope slot: NO path
  to either reticle texture or its view. Added the BACKWARD search (hudeye ReticleReverse, after the forward walk): memory
  scan for holders of the texture / view, the object around each (OwnerOf, by vtable), their holders, 4 levels, classes
  logged per level; a holder the forward walk reached = "JOINED" -> game::ReticleLinkAdopt keeps forward + tail path,
  re-read every 2 s.
- 15:05 run: backward from the reticle texture: level 0 holder = a texture wrapper (vtable GRB.exe+45CF518, +0x18
  texture / +0x20 view, as the HUD images), higher levels lost in class-less objects -- the wrapper is held through HANDLE
  CELLS ({+0 obj, +0xC flags < 0}, null sentinel GRB.exe+5968418). Reverse search now treats a hit with [at+0xC] < 0 as a
  handle cell (next target = the cell itself, offset 0), scans with sorted targets (5 levels, 48 targets a level, 2048
  hits); forward walk now 6 hops / 1.2M nodes. No path in the blocked-ADS phase (nothing kept to re-read).
- 15:12 run: PATHS FOUND (forward, 6 hops, ~750k objects, ~0.5 s): e.g. gun item +0x378 -> (vt GRB.exe+457FE18) +0x40
  -> +0x88 -> +0x290 -> +0x268 -> (vt GRB.exe+4BBC750) +0x320 = texture / +0x328 = view; gun entity +0x148 -> +0x348 ->
  +0x120 -> +0x358 -> (vt GRB.exe+45CF508) +0x40 texture / +0x48 view; backward JOINED at level 1 via (vt GRB.exe+4BA40E0)
  +0x20. The kept path followed the magnifier flip (reached the sight-1 texture) but broke once ADS ended (nothing /
  garbage) -> those paths are ADS-time render data. Backward holders include a MESH COMPONENT (GRB.exe+45E2BD0) at levels
  1-2. Now: roots also = the gun entity's mesh pieces (GunMeshPieces, up to 16), every path kept (32) and re-read every
  2 s: "reticle link: paths now RR0?.. (n of m reach a reticle; LT held/up, sight)" + each path's offsets once.
- 15:19 run: with the 16 mesh-piece roots the walk hit its 1.2M cap -> 0 paths; the flip's texture was dropped (search
  busy 40 s with the backward pass). Now: 3M-node cap (reserved), a texture seen while busy is queued and searched next,
  backward search only once a session.
- 15:29 run: 32 paths, ALL reaching a reticle texture from 15:29:13 to the log's end (15:30:13) through LT releases and a
  magnifier flip -- unchanged, so likely resident outside the game's ADS. Shortest family: gun item +0xB8 +0x300 +0x80
  +0xD8 +{0x188, 0x198, 0x1A0, 0x238, 0x260, 0x290} (5 hops); also gun item +0xB8 +0x300 +0x80 +0xD0 +0x90 +..., +0xD8
  +0x68 +..., +0xD8 +0x150 +...; mesh piece 0 +0x40 +0x388 +0x90 +0x228 +{0x348..}. NOTE: there is no "No game ADS
  animation" setting (I misnamed it); only "Cancel ADS camera" exists, so no earlier phase truly blocked the game's ADS.
  Now each status line ends "[game ADS on/off]" (hudeye GameReticleDrawn: a layer composited in the last 0.4 s) and is
  logged when either changes.
- 15:35 run: with "Cancel ADS camera" ON the game drew NO reticle layer at all (no composite 15:35:13-15:36:30) -> the
  reticle draw needs the game's ADS camera. With it off: 18 + 12 paths; many keep reaching a reticle texture with
  [game ADS off] (LT up) -> the textures STAY RESIDENT outside ADS. But the paths are different in every search / session
  (6 hops through unrelated objects, several = arrays listing many textures, i.e. caches) -> not a structural chain.
  Next (proposed): learn the material -> texture layout from the code that binds t32 for the reticle draw (stack
  GRB.exe+765FC4 <- 6B2598 <- 6D0D20 ...), then follow known fields from the gun's mesh pieces.
- **MATERIAL BINDING (decompiled 2026-12-13, from the reticle draw's stack):** draw item +0x58 -> +8 = the material
  instance M; GRB.exe+708410(M, ctx, pass, flags) applies it: GRB.exe+6B7410(B = M + 0x18): B+0x1C != 0 = inline lists
  (VS textures: count byte B+0x1E, slots B+0x20.., objects B+0x38 + 8i; PS: count B+0x1F, slots B+0x22.., objects
  B+0x48 + 8i), else GRB.exe+6B6E20: VS table [B+0xD8] (GRB.exe+68B350), PS table T = [B+0xE0] (GRB.exe+68AFE0: entries
  [T+0x08] + 8i, count u16 T+0x12, entry {u32 slot, +8 texture object}; UAV-ish list [T+0x14] count T+0x1E uses +0x50;
  handle list [T+0x20] count T+0x2A, entry +8 = handle resolved by GRB.exe+7F690(h + 8)). Texture object +0x48 = the
  D3D11 shader view. SRV set via GRB.exe+2BAA90(state, stage 0 VS / 1 PS, slot, view). Also GRB.exe+720B40(M, ...) binds
  engine-global textures by kind (M +0x1A9 list, count u16 +0x1B3).
- RETICLE MATERIAL (game.cpp MaterialSearch): from the gun entity + its mesh pieces, 4 hops / 600k objects, every node
  tested as M; one with a PS slot-32 texture (view vtable = hudeye::SrvVtable, learnt from the first PSSetShaderResources)
  logged with its path and all slots, marked if its slot-32 view is one the game drew. Runs 2 s after a gun item / sight
  change and every 10 s, no ADS needed.
- 16:02 run (material search): slot 32 is EVERY material's first slot (16+ gun-part materials, cap hit), none of them a
  drawn reticle. Three optics' reticle textures seen (sight 1 / 2 on the magnifier scope, then sight 0 on another optic).
  MaterialSearch now uncapped: counts all slot-32 materials, logs only those whose slot-32 view is a drawn reticle
  ("DRAWN RETICLE") or reticle-like (square <= 512, B8G8R8A8_UNORM_SRGB), plus a tally of slot-32 texture sizes / formats.
  (Handle-list textures, T+0x20, not read yet.)
- **16:33 run: RETICLE MATERIALS FOUND WITHOUT ADS.** Signature: a material whose ONLY pixel texture is slot 32, 128x128
  B8G8R8A8_UNORM_SRGB (f91) -- 1 such of ~233 slot-32 materials on the gun. Chain (same classes every time, offsets vary
  = array entries): gun mesh piece (GunMeshPieces) +0x40 / +0x100 -> (vt GRB.exe+45D0540) +0xE0 / +0x30 -> (vt
  GRB.exe+45CE8C8) +0x108 / +0x188 / +0x388 -> (vt GRB.exe+45EEA88) +0x188 / +0x1D8 / +0x238 -> the material.
  - Optic A (sight 0): one material on mesh piece 0 (found from 16:33:35, ADS off throughout).
  - Magnifier scope (sight 2 / 1): TWO materials, one per mode, each on its own mesh piece: piece 1 -> the sight-2 reticle
    (drawn 16:35:30), piece 0 -> the sight-1 reticle (drawn after the flip, 16:36:23). Both present before either was
    drawn -> each mode's reticle is a separate mesh piece, resident while the optic is on the gun.
  Next: a class-restricted walk per mesh piece (only 45D0540 -> 45CE8C8 -> 45EEA88 -> material) as the runtime reader,
  and the piece <-> mode mapping (piece flags / visibility per sight).
- (User: the magnifier was the SECOND optic, equipped ~16:35:12, tested with "Cancel ADS camera" off only.)
- **RETICLE READER (game.cpp ReadReticles / ReticleReaderFrame / ReticleViews):** every 0.5 s on the game thread: each
  gun mesh piece (GunMeshPieces, up to 32) -> pointers of class GRB.exe+45D0540 -> of class 45CE8C8 -> of class 45EEA88 ->
  any pointer that reads as a material whose only PS texture is slot 32 in B8G8R8A8(_SRGB). Logged ("reticle reader:
  sight, scope mode, game ADS -- [piece n mesh id flags (hidden = +0x58 bit 4), view, size]") when the set / flags /
  sight / scope mode change; ReticleViews() for the optic draw. The walk / material searches are switched off; the
  drawn reticle's view is still logged once each ("the game drew the reticle view ...").
- 16:48 run (reader): it found ONE single-slot-32 material (piece 0, view ...3D28, 128x128 f91), never one the game drew
  (the magnifier's two modes drew views ...8D68 / ...8F28); after the swap to the sight-0 optic it found none. So the
  class-restricted path misses the real reticles. Now: the reader logs per piece a/b/c/materials/single-slot-32 counts,
  and the full MaterialSearch runs again 2 s after each gun / sight change (not every 10 s) -- its "DRAWN RETICLE" path
  vs the reader's counts shows where the restricted walk diverges.
- 16:57 run (Cancel ADS camera off throughout): the class-restricted reader found 0 (chains differ per session: this time
  e.g. +0x338 +0x78 (vt 45D2230) +0xB8 and +0x340 (vt 45CE8C8) +0x8 (vt 45EEB68) +0x18 +0x10). The UNRESTRICTED material
  search (depth 4 from the gun entity + mesh pieces, ~100-150 ms) with the reticle-like test (only PS texture = slot 32,
  square, B8G8R8A8_UNORM_SRGB) found, BEFORE the game drew them: optic 1's reticle (view ...EB28, drawn 16:58:25) and
  both magnifier reticles (...4268 = sight 2 / scope mode 0, ...2668 = sight 1 / mode 1). One extra candidate (...B3E8)
  was present with both optics (not optic-specific). Optic 1 also drew a second view ...2CE8 (16:58:13) not found.
  16:59:19: 7 new views drawn into the layer at once (something else uses the layer -- menu / map?).
- **RETICLE READER take 2 (2026-12-13, user: "build the reader and remove the layer logger"):** game.cpp FindReticles
  (own thread, 1 s after a gun / sight / scope-mode change + every 5 s): gun entity + mesh pieces walked 4 hops, a
  reticle = material whose only PS texture is slot 32, square 16..512, B8G8R8A8(_SRGB). hudeye RETICLE CHECKSUM: FNV-1a of
  the top mip via one staging copy at Present, read 2 frames later -> the reticle's identity across sessions. Learning:
  hudeye's layer draw now only reads PS slot 32 and calls game::ReticleDrawn(view) -> once hashed, (optic key
  g_opticResId, scope mode != 0) -> hash saved in bpvr_reticles.txt (next to the DLL). CurrentReticleView(): the learnt
  one for optic + mode, else the only one if exactly one, else 0. Log: "reticle reader: optic .. mode .. -- n reticle(s)
  on the gun: hashes; using view (learnt / the only one / none)", "LEARNT optic .. mode .. -> reticle ..".
  Off: the layer logger's texture captures / DDS writes / stacks (the first-draw hitch), reticlecap (LT HUD captures +
  holder scans), the material diagnostic search and the link walks.
- 17:13 run (after a restart, no aiming): bpvr_reticles.txt had 4 learnt entries (optic 140A1D1F13B = the magnifier: mode
  0 -> 7C332967F3C0D0A6, mode 1 -> 2429AD4F9F3D7D75; optic 181B2D0D45E: 0 -> 52E2026AFFBDE7A0, 1 -> 3399074783FF84E2).
  Magnifier: the reader found 4 reticle-like materials on the gun (7C33, 52E2, 2429, 239F575067105D61) and PICKED THE
  LEARNT ONE FOR EACH MODE, switching on the flip with no game ADS. Optic 181B: the reader found NO reticle on the gun
  for 30 s while it was on; its learnt 52E2 then showed up with the magnifier -> suspect mislabel (learning used the
  optic / mode when the hash came in). Fixed: optic + mode captured at the draw; a drawn view the reader hasn't found
  triggers MaterialSearch once (logs its material's shape / path).
- 17:20 relearn (file deleted first) gave the SAME 4 entries -> no mislabel: optic 181B2D0D45E mode 0 = 52E2026AFFBDE7A0,
  mode 1 = 3399074783FF84E2; magnifier 140A1D1F13B mode 0 = 7C33.., mode 1 = 2429... 17:22 session (restart, no aiming
  needed): optic 181B mode 0 -> picked 52E2 (learnt) from the gun; mode 1 -> 3399 NOT on the gun (only 52E2 found);
  magnifier: both modes picked on the flip. 52E2 (181B's mode-0 reticle) is also on the gun with the magnifier fitted.
  Open: where optic 181B's mode-1 reticle lives (needs its draw with the new missed-reticle search).
- User: the first optic's d-pad right "just changes to a secondary reticle" (scope mode 1; the game's sight value stays).
  In mode 1 the reader still found only the mode-0 reticle's material, unchanged -> the secondary reticle is another
  material. GRB.exe+7F690(x) = *x, so the PS table's handle list = entries [T+0x20] + 8i, count u16 T+0x2A, {u32 slot, +8
  handle}, texture object = [handle + 8] -- MaterialPsTextures now reads it too (the inline and table lists before).
- **GAME RETICLE in our optic (2026-12-13):** ScopeStamp reticleView / reticleDeg / reticleGain (game.cpp OpticsFrame:
  CurrentReticleView() + per-optic "Game reticle size" (deg, full width as seen, 0 = the old dot / crosshair; default 2.5)
  and "Game reticle brightness", each with an Alternate: copy). scopeview binds the game's view at t1 (SavedPipeline now
  keeps t1 too); constants 32 floats (Extra.x = gain; Params.z = 1 on, Params.w = half width in uv x =
  tan(deg / 2) / (tan right - tan left)). shaders/scope_view.hlsl GameReticle(): the texture centred on the zero point,
  * gain, gamma 1/2.2; holographic = glow over the scene (alpha = brightest channel), magnified = added to the picture
  (no crosshair). Colour = the texture's own (the game tints it -- orange in the layer; tint not read yet).
- 17:34 run (game reticle in our optic): the reader's finds FLICKER -- optic 181B: 3 reticles (52E2, 239F, 3399) at
  17:35:50.075, 1 at 17:35:50.906, 2 at 17:36:01; the magnifier's 7C33 / 2429 never found that session (only 52E2) ->
  "none" -> the old dot / crosshair. The paths to inactive reticles go through objects that come and go (draw data?).
  User: magnifier holo mode showed the right reticle briefly then ours (placeholder); magnified mode looked right (likely
  the game's own reticle inside the copied frame); red dot mode 0 right, mode 1 not.
  Fix: (1) a per-session cache, hash -> AddRef'd view, filled whenever a reticle is seen; (2) when the learnt reticle
  for the optic + mode isn't cached, a background scan of process memory for D3D11 shader-view objects (first qword =
  the SRV vtable), filtered to square <= 512 B8G8R8A8 textures, hashed -- independent of the game's structures.
- View scan trigger (user: only when a new optic is attached): once when the optic or scope mode changes to one whose
  learnt reticle isn't cached, plus one retry 5 s later; never periodic; nothing once cached.
- 17:48 CRASH: the view scan (memory scan for the SRV vtable, then GetResource on each hit under __try) called a method on
  memory that only looked like a view -> execution jumped into garbage (crash log: three faults in d3d11 from our
  SafeViewDesc on the scan thread, the last a call to a bad address). __try can't make arbitrary COM calls on unverified
  memory safe. Scan REMOVED. Instead: while the learnt reticle for the optic + mode isn't cached, the reader's search runs
  every 1 s for 15 s after the optic / mode changes (its finds flicker; one catch stays cached).
- (User: works; but the first optic after a level load only gets its reticle once re-equipped.) A new gun entity (level
  load) schedules one fresh 15 s search burst 20 s later.
- RETICLE CHOICE (settings kOpticReticle / kOpticAltReticle, "Reticle" / "Alternate: reticle" in the optic profile): 0 =
  the game's (learnt), 1 = ours (dot / crosshair), 2.. = discovered reticle n. Every hash cached is numbered in discovery
  order (g_known; learnt ones first, in file order) and saved as "K <hash>" lines in bpvr_reticles.txt; names "Found n:
  <top 16 bits of the hash> (not loaded)" refreshed every 2 s (game.cpp RefreshReticleNames). A chosen reticle not on hand
  this session -> ours.

## 2026-12-13 (evening): conversations in third person, seat head, no auto cover, reticle registry, video memory
- **Log 18:12-19:24 (71 min, ended in a crash 19:24:00 at GRB.exe+1E4420, write to 2, during a cutscene VIDEO inside an NPC
  conversation; user: Windows reported out of video memory first).** No leak found in the mod's own resources: every
  texture / buffer it makes is a fixed pool or made once (second view the same object all session; "our copy and views
  made" once). During the video the 3D scene stopped (TAA 0 runs) while the page-0x17 conversation "stays in stereo".
  Built: hudeye VideoMemoryFrame -- "video memory: N MB in use of a M MB budget (..%), shared .., +d since the first
  reading, peak" every 10 s, at once past 90 % or on a 500 MB jump (IDXGIAdapter3::QueryVideoMemoryInfo).
- **CONVERSATIONS IN THIRD PERSON** (settings::kConversationThirdPerson, Technical > Game effects, on; user: "enable third
  person for those conversations ... and allow the camera director to do its thing"): stereo.cpp puts view profile 0 in
  force while menu page 0x17 is up and gives the user's back 0.5 s after it closes -- settings::SetTemporaryViewProfile
  (the values captured / applied as on a dashboard switch; Save writes the USER's profile as ViewProfile meanwhile; a
  profile picked by hand ends it). In third person FirstPersonFeatures() is false, so the dialogue camera job, the depth
  range blur and the backdrop all run as the game means them.
- **SEAT HEAD** (First Person Head Bone; user: driving with the hand-off at "Below the shoulders" / "Nothing" "was
  allowing head animation through" -- HbAdjustAnimation returns in vehicles and the view rode the animated head). In a
  seat with BodyHandoffLevel() < 2: HeadBoneIk's base head rotation = the animated ROOT * the reference pose's head
  relative to the root (SeatHeadRotation: [owner+0x1F0] walked with the root at identity, once per skeleton) -- for the
  published view base and the head bone alike; base kind 2 (0 animated head, 1 on foot decoupled) published with
  HeadBoneAnimRotation, and stereo.cpp retakes K from the LAST view frame when the kind changes (boarding -> seated: no
  jump). The Head bone's model position is low-passed in the character's frame (SeatHeadSmooth, settings::
  kSeatHeadSmoothSeconds 0.5, Weapons > Hand-off "Seat: head position smoothing"; a jump over 0.5 m starts again).
- **NO AUTO COVER** (settings::kNoAutoCover, Weapons > Aiming, on, first person; game.cpp coverblock). The cover state
  class: vtable **GRB.exe+4A1FAE0**, 14 slots, 0x70 bytes, ctor GRB.exe+34798E0 from the factory GRB.exe+3558AB0 (called
  by the controller's state builder GRB.exe+3586BE0); +8 = the controller (IsA 0xB8682FDB), +0x18 = handle to the cover
  settings ([GRB.exe+5B665A0]+0x168), +0x20 children, +0x64 a timer, +0x68 / +0x69 / +0x6A flags. Slots: 0 dtor, 1
  GRB.exe+34B86C0 enter (ctx+0x22B = 1, children entered), 2 GRB.exe+34CEAC0 update, 3 GRB.exe+34BAED0 exit, 4
  GRB.exe+34C86B0, **5 GRB.exe+34905A0 the ENTRY TEST** (ctx+0x68 = 0, then GRB.exe+3488270(state, 1) == 0), 6
  GRB.exe+34919B0, 9 GRB.exe+34C46C0 (sends event 0x126), 10 GRB.exe+34C2010 init (builds the children), 12
  GRB.exe+34C8090 shutdown (event 0xFB). ctx = [controller+0x90]: +0x20.. the cover found (valid byte +0x68, ids +0xC8 /
  +0xCC / +0xCE), +0x148, +0x22A / +0x22B. GRB.exe+3488270(state, entering): the cover check -- GRB.exe+3489BA0 (detect:
  GRB.exe+34D4020 finds it, GRB.exe+35822E0 tests, GRB.exe+356E1C0 / +3586440 store it in ctx+0x20) -> 0 valid, 1 none,
  2, 3 (GRB.exe+34E1840 false), 4 no request. GRB.exe+34B06B0(state) = leave cover (ctx+0x68 = 0, +0x148 = 0).
  GRB.exe+20F7350(machine [controller+0x38], event id, args) = send an event to the state machine (825 callers).
  The block: the player's own state object (found by a pointer walk from the controller of SideFlagFrame, on a thread: 3
  hops, lists read whole; +8 must be that controller) gets a copy of the vtable whose slot 5 clears ctx+0x68 and answers
  false -- the detection never runs. Log: "no auto cover: the cover state of controller .. found", "installed",
  "N entry tests refused". UNTESTED live (slot 5 as the entry test is from the decompile).
- **RETICLE REGISTRY** (user: the reticle finder "seemed to be pretty brittle"; log: the magnifier's reticles never found
  in the 18:12 session, optic 181B's second one late). nvg.cpp WatchDevice hooks ID3D11Device::CreateShaderResourceView
  (vtable slot 7); game.cpp ReticleViewCreated holds (AddRef) each view of a 2D, square 32..512, B8G8R8A8, single-sample,
  non-RT / non-dynamic texture (64 MB / 2048 views at most); ReticleCreatedFrame (every Present) hashes it 0.7 s later
  (all-zero = not filled: again, up to 6 times) and keeps it in the reticle cache when the hash is a known one
  (g_wanted = g_known, bpvr_reticles.txt), else releases it. hudeye reticlehash: 8 copies in flight, Forget(view), an
  unreadable / empty texture answers 1. Also: only reticle-shaped views are ever held or learnt (CacheHold, ReticleDrawn);
  the layer slots expire 3 s after their last composite and the stalest is replaced (they filled up with freed layers);
  learning happens where the hash arrives (LearnDrawn from CacheFile). The gun walk (FindReticles) stays for optics not
  learnt yet ("the only one").

## 2026-12-13 (night): thermal looks, Third Person remade, setting moves, diagnostics cleanup, pouch snap

All built and deployed 21:48, UNTESTED live.

- **THERMAL PIPELINE (offline, analysis\shaders: all 1023 engine pixel shaders disassembled).** `cb_g_Frame` = cb1:
  `m_NightVision` offset 1316, `m_ThermalVision` 1320 (cb1[82].z), `m_WhiteHotThermal` 1476 (cb1[92].y). 91 engine
  shaders (every Deferred* lighting pass, DeferredDecal*, SunSkyModel*) branch on cb1[82].z: heat =
  sat(albedo.r * sat(depth * 5000)) + emissive luminance * 10000 (+ a bright-light term). So **heat is the G-buffer's
  albedo red**, written by the MATERIAL shaders (not in the engine container); `HDRLighting_THERMAL_ps` only passes it
  on. The palette pass = `DepthRangeBlur_ThermalVertical_{7x7,11x11}{,_Ansel}{,_HDR}_ps` (8 variants): `if_nz cb1[92].y`
  -> grey (z = 0.5 + 0.75 * min(1, 2 * sat(heat - 0.3)); rgb = luma * z, or 1 - luma * z when cb5[2].y != 0), else the
  LUT palette (t2 t_g_ThermalLUT). The game has white hot / black hot built in; nothing found that sets the flag (the
  static hunt for the CPU fill of m_WhiteHotThermal was a false lead).
- **THERMAL MODES** (nvg.cpp; settings::kThermalMode, "Thermal look", Technical > Night vision: Game's palette / White
  hot / Black hot). The 8 palette shaders are fingerprinted from the container file (kThermalVNames); when the game makes
  one, two patched copies are made (NoteThermalV / PatchThermalV): `if_nz` 0x0404001F -> `if_z` 0x0400001F (the grey
  branch always); for black hot the `ne r1.w, 0, cb5[2].y` operand retargeted to cb1[92] and the opcode to `eq`
  (0x0B000039 -> 0x0B000018). DXBC checksum = the modified MD5 over the bytes from offset 20, rewritten at +4
  (DxbcChecksum; our value is checked against the game's own first). hudeye PsDetour binds the copy in place of the
  game's shader (nvg::ThermalModeShader). Real thermal only (the faked lens-only thermal keeps its palette). Log:
  "thermal modes: N of 8 thermal pass shader fingerprints read", "... made ... 2 of 2 copies made", "... bound -> its
  white hot copy". Patch validated offline on the 7x7 variant; the 8 share the two patched instructions.
- **THERMAL SHADERS collector** (nvg.cpp SaveThermalShader; settings::kSaveThermalShaders, "Save thermal shaders",
  Technical > Diagnostics, on). Toward no glow on the player's own body: every pixel shader the game makes whose
  bytecode reads cb1[82].z is saved once to `<game folder>\bpvr_thermal\<size>_<checksum>.dxbc` (600 at most) -- to
  find, offline, what the material shaders write into albedo red in thermal (a per-object heat constant / texture).
- **THIRD PERSON, REMADE** (user: "basing it off our newest first person, with everything 100 percent game animation
  except the head and neck ... restore reticle aim and use head look to aim(inputs still allowed)").
  - Masks (settings.h): ArmIkOn / WeaponToControllerOn / AimFromGunOn / AdsFromAlignmentOn / ShooterStanceOn = setting
    && FirstPersonFeatures(); ThirdPersonHeadOn = kThirdPersonMode && kTpHeadLook. So in Third Person: the game's own
    aim (its ADS, reticle, shots through the camera), no arm IK, no weapon on the controller, no optic picture, no
    shooter stance; "Cancel ADS camera" stays the user's setting.
  - game.cpp ApplyPoseEdits returns early in Third Person; at the last edit point it runs ThirdPersonHead only: the
    chest's facing from the pose (reference pose walked from an identity root, TpRefFromRoot), the view
    (g_headTarget) relative to it clamped to kTpHeadYawDeg 80 / kTpHeadPitchDeg 50 / roll 30, eased (kTpHeadSeconds
    0.12); the head's whole turn D^w split neck (kTpNeckShare 0.35) / head, written to the local pose [owner+0x1F8]
    and, for the neck's subtree, to the model-space pose [owner+0x200]. Weight 0: no fresh view, body handed to the
    game (hand-off level 2), a special move, not upright, a conversation (settings::gTemporaryProfile), the view more
    than 60 deg past the yaw limit ("looking behind"). Log every 3 s: "third person head: ...".
  - stereo.cpp CAMERA STEER is always on in Third Person (not in a conversation): the game camera, and with it the
    reticle, follows the headset; the turn stick still turns the view.
  - Rows: group "Third person" (centre column, profile 0 only): Head and neck follow the headset, yaw / pitch limits,
    neck share, smoothing. Hidden in profile 0: Skeleton, Preserve Animation For:, Head look, Body, Arm IK, Hands,
    First person.
- **SETTING MOVES.** settings.cpp GlobalBodyRow = groups "Hand-off to the game" and "First person": shown in the centre
  column but ONE value for every profile (plain ini keys, not P<n>.). Hand-off rows (seated, boarding, seat head
  smoothing, boarding seconds) + "No auto cover" (group "First person", hidden in Third Person) moved there from the
  Weapons column.
- **CHEST TARGET, LOW HANDS** (game.cpp HandsCenterYaw; user: "as the hands get lower the more the center point moves up
  and outward"): the push for low hands now goes along the controllers' own forward plus up, weighted by how far they
  point down.
- **POUCH SNAP** (user: "magazines from the ammo pouch need to snap to the hand"). New key `PouchSnap` (Choice: At the
  hold / At the grip's height / Off (as grabbed)), default at the hold; the old `PouchGrab` (0 = as grabbed, the user's
  value) is gone. The snap now also runs when the new magazine shown is a dropped-magazine entity (was gunHook only).
- **DIAGNOSTICS REMOVED** (user: "remove any diagnostic tools we don't need, such as the glass search"): glass hunt (+ its
  found-draw texture capture), heat hunt + heat test, NVG draw finder, indirect args buffer log, NVG piece hide,
  shoulder side watch toggle (the block keeps its guard), reticle hunt, reticle capture, reticle link (forward +
  backward pointer walks), reticle material search, the class-restricted reticle reader, the reticle layer write log
  (its ClearRenderTargetView / ResolveSubresource hooks are gone). hudeye.cpp 2720 -> ~1440 lines, game.cpp -860.
  KEPT: the culling trace ("Trace the culling inputs", now under Diagnostics -- it shares its hooks with the lens cut and
  is the tool for the parked goggle-ID refactor), NVG part learning (now under Night vision), Trace a button, Watch
  weapon selection writes, Record animation inputs, UI list / UI players, mesh / bone lists, skeleton viewer.

## Cutscenes: the cinematic manager (2026-12-14, static trace; not yet confirmed live)

- User: the first cutscene of a new game came out turned 180 deg (the first-person view stayed on: Head bone + our own turn),
  and a second, 3D one showed the conversation's blurred backdrop. "the cinematic manager needs to have authoritative
  positioning on ... camera transform specifically", "to include rotation".
- Strings: "UpdateCinematicManager" (`7ff61bba1890`), "Ai::UpdateCinematicManager", "AfterPhysicsUpdateCinematicManager",
  "CinematicScene", "HandleCinematic", "FTUECinematic", "UI Cinematic Overlay Display", "CinematicId".
- Job setup `GRB.exe+13F0C00` (the one that also registers "Ai::UpdateDialogueCamera") registers "UpdateCinematicManager":
  function `GRB.exe+13857C0`, object = the **cinematic manager singleton `[GRB.exe+5A67F38]`** (made by `GRB.exe+136AD00`,
  0xBD0 bytes; 30 references).
- Manager: `+0x10` array of cinematic objects, `+0x1A` (u16) count -- every REGISTERED cinematic (`GRB.exe+1379A10`, from a
  cinematic's init `GRB.exe+136AD20`); **`+0x5C` (int) = cinematics RUNNING**: `GRB.exe+136E640` (a cinematic state's enter
  handler, vtable slot +0x38 of the table at `7ff61bb92d60`) adds one, writes the frame index to `+0x60`, sets the camera
  manager's `[GRB.exe+5A65B68]+0x60 = 5`, saves time values on `[GRB.exe+5A67F60]` and raises event 0x14;
  `GRB.exe+1370860` takes one off. `GRB.exe+12D9590` tests `0 < [mgr+0x5C]`. The update calls `GRB.exe+13855C0` each frame
  while `+0x5C != 0` (it sets the camera manager's `+0x60 = 4`).
- Per cinematic: `+0x26C` state, `+0x204` flags, `+0x2B0` time, `+0x3B5` stop requested, `+0x3D8` pending.
- `GRB.exe+136D130(mgr)` (8 callers) is NOT "playing": true when `mgr+0x60` == this frame's index (clock
  `[[GRB.exe+5A6B808]+0x98]+0xF38`, index +0x2C), or byte `[[GRB.exe+5A68000]+0x28]`, or the weak handle at
  `GRB.exe+5A65F40` -- a camera cut this frame.
- **Live evidence (log 2026-12-14 09:21-09:25, new character):** the Steam Input action set was 10 from the first cutscene's
  start (09:21:38) until controls came back (09:25:49, set 1 OnFoot); the back menu did not switch to 10. The camera
  manager's mode `+0x5C` stayed 3 (our gate) throughout. Menu page 0x11 (first-time tutorial) sat between the two cutscenes.
- **Mod (game.cpp `cutscene`, `CutsceneUpdate` / `CutsceneOn`):** a cutscene = set 10 held 0.25 s, or `+0x5C > 0` while the
  player has no control set (1..9); only with the player camera (the start menu holds set 10 too); off 0.3 s after both
  stop. "cutscene watch" logs every change of: running count, registered count, action set, camera manager mode pair, the
  cut byte, `[GRB.exe+5B5F5F0]+0x36A`. **Next log decides whether `+0x5C` alone is right** (does it rise for both
  cutscenes; does it ever rise while the player has control).
- **Scene view (stereo.cpp `UpdateEyesLocked`, settings `kCutsceneView` 0 off / 1 stereo with the game's camera / 2 flat
  screen, `kSceneHeadLook`):** mode 1 puts the Third Person profile in force (as conversations do) and replaces the view
  built from the camera's YAW with the camera's whole basis (`FromBasis(right, forward, up)`) at the camera's position;
  the headset's rotation / movement since the scene began go on top in the camera's frame when `kSceneHeadLook`.
  Camera steering and the third-person head follow are off (`settings::gSceneView`). The frustum is still the headset's:
  a shot's own FOV (long lens) is not reproduced.
- **Backdrop in cutscenes (hudeye.cpp):** no baseline learning while a cutscene is on (the 09:23 cutscene's backdrop pass
  had been learnt as normal). The backdrop is now also known by shader id (nvg.cpp `ShaderId` = bytes 4..11 of the DXBC
  checksum, kept per pixel shader at creation): learnt in any conversation (page 0x17) once the baseline has 600 frames of
  gameplay, saved in `bpvr_backdrop.txt`; in a cutscene only a known id is skipped (other new passes are logged --
  fades etc. stay). The depth range blur setting counts in cutscenes whatever the profile. In that log none of the 14
  depth range blur shaders ever drew, so the cutscene's blur was not that effect.

## Mesh pieces on other characters (2026-12-14)

- User: on two new characters the legs were hidden "and were a different mesh setting than what my main character is".
  Log 09:21:37: 12 of 21 pieces had ids not in the table (`kMeshSlotIds`, the main character's 24) and took a slot by
  their POSITION among the components; position 2 (default hidden, "Head") was another piece there.
- Ids don't generalise: a face preset's pieces share an id range (main `186A341xxxx`, new `18C6940xxxx`), clothes are other
  ids again; base-body pieces are shared (eyes `165C84C88F5`, mouth `165C84C8910`, arms `165C84ED8A6`, hands `131AC088EB8`).
- The resource record at `comp+0x38` is `{object, ?, int valid (negative), id}`; a sibling class (vtable near
  `7ff61bda8188`, name function `GRB.exe+2B416B0`) calls the object a **VisualBodyPart** ("VisualBodyPart (%s)"; the name
  getter `GRB.exe+276490` is stubbed to "UNKNOWN" in this build, so no names). Category strings "GLOVES / HEADWEARS /
  SHOES / PANTS / VESTS" belong to the photobooth (`GRB.exe+4FA2A0`), not followed.
- The game's own ADS changes nothing useful on the pieces (bpvr_meshes_ads.txt).
- **Mod (game.cpp `piecebones`, EXPERIMENTAL):** the position fallback is gone. A piece with an unlisted id is searched
  once for a table of the skeleton's bone hashes (record objects, mesh, node, two steps deep, never into the entity);
  the body parts of those bones give a group -> the toggle named for what it covers (head -> slot 2, torso -> 14,
  arms -> 15, legs -> 19); mixed / not found = never hidden. Logged as "mesh bones: piece id ... -> ..." with every table.
  **Whether bone hashes sit in those objects is not known** -- if the log says "not found" for all, the next step is the
  VisualBodyPart object's layout (a type / slot field).

### 2026-12-14 (afternoon): cutscene detection, piece bone lists, head-bone camera steer, seat forward, grip lag
- **Input action set 10 = the UI's set**, not a cutscene flag: the back menu (menu page 0xF) and conversations (page 0x17)
  hold it too, and it lingers ~1.3 s after a conversation closes. A cutscene = set 10 with menu page 0 for 250 ms and no
  conversation page in the last 2 s. The cinematic manager read (`[GRB.exe+5A67F38]`) gave "0 of 0 registered" the whole
  session (wrong or null singleton): not used for detection.
- **A mesh piece's own bone list:** piece id = `[[comp+0x38]+0x10]` (record 0's id) -> record 0's object
  `obj = [[comp+0x38]+0x00]` is the piece itself; `[obj+0x38]` -> the bones it is skinned to, 8 bytes per entry, bone hash
  first (one face-preset piece showed 4-byte spacing). Records 1..3 point to OTHER pieces' objects (links). The list's count
  field is not known (read until 3 hashes in a row aren't skeleton bones). Groups: head >= 85% of body bones, legs >= 70%,
  arms >= 90%, torso+arms with head < half = upper garment (Shirt); else "Other pieces" (slot 24).
- **Head bone camera steer:** with the body decoupled (on foot), the camera target is now W + the headset's look
  (yaw and pitch), not the chest yaw; markers are drawn for the game camera and showed head-locked otherwise. In a seat
  (body = view source) the target stays our turn W. "game camera check" logs the final view's angle from the camera too.
- **Seat forward:** the view's neutral in a seat (base kind 2) = conj(seat base) * (root as animated * Rz(-kRootBaseFacing))
  in world (frameRot), blended in over 0.6 s; it used to keep the boarding animation's head yaw of the switch frame.
- **Grip lag:** IkFrame (grips, slots, two-hand grip, magazine) ran before RebaseHandTargets, on hands = render-thread world
  positions - this read's player: they lagged by the distance moved (hand rebase log: 15-30 cm while running). Now IkFrame
  builds them from the last rebase's head (character frame, `g_rebaseHeadModel`) + `g_handRel`; HandsCenterYaw too.
- **Head bone IK reach** published (`HeadBoneIkReach`): spine lean reach beyond the animated offset + hip shift; Body Follows in
  the head bone view walks (left stick, game camera frame) once the headset pivot is past min(lean bound, 90% reach).

### 2026-12-14: AER choppiness (log 10:53:44-10:55:34)
- AER ran 50-62 fps = 25-31 new eye pairs a second; the compositor loop (our worker's WaitGetPoses) held a clean 90 Hz,
  so SteamVR's own timing looked fine (2-3 ms: it only sees our resubmits). Each pair stayed up 3-4 headset frames.
- Two-view just before: 30-34 fps, and the compositor loop dropped to 60-66 Hz (missed vsyncs).
- Against the AER snapshots (best-visuals 2026-11-26: AER reached 80-90 fps uncapped; v0.85: render scale 1.65):
  render scale 2.0 now, LevelOfDetail 2 -> 4, GrassQuality 2 -> 3 (AO, fog, long-range shadows are cheaper now). VRAM
  38-57% of 23 GB: no paging.
- FRAME TIMING probe (perf.h, "Log frame timing", Diagnostics): every 5 s the frame interval spread, the real Present's
  blocking time, the mod's own ms per frame (present-side, views, pose read + IK, pose edits) and how many headset frames
  each new image stayed up (1/2/3/4/5+).
- **Cause found (user: normal stereo "feels dramatically better"):** the AER pair hold (stereo.cpp, the right eye reuses
  the left eye's view rotation; Steam Link applies eye 0's pose to both) ran BEFORE the First Person Head Bone block,
  which then rebuilt the rotation from the current headset. So in that profile (default since alpha 3) the right eye was
  drawn with a headset rotation one game frame newer than its submitted pose: every head turn put the eyes out of step.
  Fixed: the Head Bone block holds its own rotation per pair (left eye's whole view rotation reused by the right eye).

### 2026-12-14: cutscenes are probably Theater scenes, not the cinematic manager (static trace)
- Log 10:23:21: the opening cutscene was caught by the input set alone; `[GRB.exe+5A67F38]` (cinematic manager) said
  "0 of 0 registered" throughout, and the camera manager's cinematic override flag stayed 0.
- The same job setup (`GRB.exe+13F0C00`) registers **"UpdateTheater"**: function `GRB.exe+13A7B30` on
  `[GRB.exe+5A67FF8]`. It clears the cut byte `[[GRB.exe+5A68000]+0x28]`, calls `GRB.exe+D568E0(frame value)` and
  `GRB.exe+13A7B80([GRB.exe+5A68010])`.
- `GRB.exe+D568E0` (under the lock `GRB.exe+5A59140`): while byte `[GRB.exe+5A59138]` and `[GRB.exe+5A59130]` are set,
  `GRB.exe+D76CB0([GRB.exe+5A59170], dt)` = the Theater engine update: unless engine `+0x30`, walks its player list
  (`+0x20` pointer, `+0x28` u64: count = low 28 bits, bit 60 without bit 59 = pointer relative to `+0x20`) and updates
  each player with byte `+0xA1` set through `GRB.exe+D77410`.
- Player (`GRB.exe+D77410`): `+0x70` int, 1 = playing (time `+0x80` ticks advances by dt x speed
  `[[player+0x28]+0xE0]+0x278`, fraction kept in `+0x88`), else evaluated at `+0x78`; `+0x28` = its scene.
- Mod: `cutscene::ReadTheater`; a playing player counts as a cutscene only with no gameplay control (input set not
  1..9) and no menu page ("by the theater" in the log). "cutscene watch" logs the player / scene on every change,
  "theater:" every 10 s (players, playing, time moved). Not yet seen live.

### 2026-12-14 (afternoon 2): spikes, steering, cutscene head, AER HUD size, attachments
- **Spikes (log 12:38-12:53):** "frame timing" put single 0.6-0.9 s frames inside the mod's present-side work
  (12:46:16, 12:49:02, 12:49:27 = an AER switch) and one 0.9 s frame outside it (12:49:07). At 12:46:07 video memory was
  19.6 of a 19.96 GB budget (Windows had lowered it from 23.4 GB), during the opening cutscene's camera cut 48 m away.
  "Wait for GPU readbacks" waited 32-40 s of every minute in normal stereo from 12:46 (5000-5900 real waits a minute):
  now AER only, and each read waits at most `kReadbackWaitMaxMs` (3 ms) by spinning on DO_NOT_WAIT.
- `bpvr_hud_draws.txt` had grown to 506 MB (appended every session): now rewritten at each session's first dump.
- **World markers stuck after the cutscene:** 12:48:29-12:49:00 the game turned its own camera a full circle while the
  player stood; one wrong-way window flipped the steering, the flip-back held steering 15 s, twice. Now: 4 s of no
  live checks after steering resumes; on foot a flip needs 3 wrong-way windows in a row and the momentum hold is 3 s.
- **Cutscene head view 90 deg left:** the reference pose's root lacks the base facing (`kRootBaseFacing`, 90 deg) the
  animated root carries; the reference is now walked with the root at Rz(kRootBaseFacing) (as SeatHeadRotation does).
- **HUD per eye:** "0 shifted ... viewport not a half / whole" all session, in AER and stereo -- the UI-target search
  picks a different texture each time (12:45 the lighting target `...ACE0`, 12:49 `...80A0` which then got no draws).
  AER shift (log): +-15% of the width / -9.7% of the height = the exact frustum's centre (+-12.1% / -9.65% on Quest 3)
  plus the IPD part (2.3%). AER HUD size now x (symmetric / exact frustum span, both axes averaged; ~1.22 on Quest 3).
- **Gun skeleton names (CRC32, from bpvr_gun_bones.txt):** wb-gunroot E3B52940, wb-Scope 63E0810E, wb-SideRail
  C52894E4, wb-TopRail E8392375, wb-Muzzle 65EF2F27, wb-FlashHider 8AF5A9E5, wb-FlashHiderEnd 258A66A3, wb-Barrel
  6260D60A, wb-Magazine B1EAD5FE, wb-Magwell 1F27D31F, wb-Stock 287982BD, wb-Handguard C1CB9692, wb-Foregrip 8AB836E2,
  wb-Receiver BBDE768C, wb-ChargingHandle 5417DBE7, wb-BoltCarrier 9F45D0B6, wb-EjectionFx 0F797979, wb-Bipod
  FCFA051D, wb-HandLeft/Right(+_SYM). Strings in the exe: only wb-HandLeft(_SYM), wb-HandRight_SYM, wb-ref-anim,
  wb-LightRoot, wb-gunroot. Unnamed on the rifle: 8679B4DD (under the receiver; trigger?), C6DFDB6B (under the
  handguard), CB9CE76D (barrel child, parent of wb-FlashHider), 6D3E417D (parent of wb-Magazine), 1D1C14F6 / E7132995
  (handguard left / right), A4C82310 (child of wb-SideRail), 3BC3FD65 / C01C5EAD (charging handle chain), 2146C11C.
  Gun frame: +X right, +Y forward (barrel), +Z up.
- **MOVABLE ATTACHMENTS v0.1:** sockets wb-Scope, wb-SideRail, wb-Foregrip, CB9CE76D, wb-Stock. `AttachApply` (beside
  GunMagApply at every gun / player animation stage): local position = animated + offset (gun frame -> parent frame),
  restoring the animated value first when our last write is still there; model pose subtree mirrored. `AttachFrame`
  (IK frame, before ManualReloadFrame): bone indices via GunBoneInGunFrame, boxes, the off-hand drag (rails = Y only),
  SaveNow on release; offsets `kAttachOffCm` per weapon (PerWeapon keys "Attach<n>...").

### 2026-12-14 (evening): left-hand switching through the game's shoulder side
- Setter C `GRB.exe+3603EE0(state)` (decompiled): `state+0x18DC = (state+0x18DC == 0)`, then GRB.exe+2A3BC60(state, 1 / 2,
  state+0x1904, 1). Setter B `GRB.exe+35FBD00(state, value)`: only when different, same notifications. (RVA -> address:
  0x7ff6174c0000 + RVA; C = 0x7FF61AAC3EE0.)
- Mod: SideFlagFrame publishes the controller state and +0x18DC (`g_sideState`, `g_sideNow`); `SetGunHand(hand)` calls C
  when the side differs (our return address is not cover's, so the automatic-swap block lets it through). In first
  person the gun hand `wside` = side (1 = left -> 0); kLeftHanded is applied once per controller state and on change;
  `settings::gWeaponHand` feeds vr_input (RT on that trigger; kMirrorControls swaps Move/Turn, A/X, B/Y, LS/RS, LB/RB).
- Left hold: gun grip socket wb-HandRight_SYM 7BB1B843, support wb-HandLeft_SYM 51389046 (fallback the plain ones);
  grip box right offset, per-gun yaw / roll (kGunRotDeg[2] / [1]) and the magazine hold's right / yaw / roll mirrored.
- Pistol-grip grab: off-hand grip press not in the support box but within 9 x 12 x 14 cm of the gun's grip socket ->
  SetGunHand(off).
- Weapon selection by code: still untraced (kWatchWeaponSelect never run). NVAPI VRS: RTX 4090 present; needs the NVAPI
  SDK (github.com/NVIDIA/nvapi, libs MIT).
- **VARIABLE-RATE SHADING (vrs.cpp):** NVAPI from github.com/NVIDIA/nvapi (third_party/nvapi: nvapi.h + lite headers,
  amd64/nvapi64.lib; MIT), linked statically (loads nvapi64.dll at run time; imports unchanged). NvAPI_Initialize,
  NvAPI_D3D1x_GetGraphicsCapabilities (bVariablePixelRateShadingSupported), an R8_UINT surface of 16 x 16 px tiles
  (index 0 full / 1 = 2x2 / 2 = 4x4, ellipse rings about the image centre), NvAPI_D3D11_CreateShadingRateResourceView,
  per context NvAPI_D3D11_RSSetShadingRateResourceView + RSSetViewportsPixelShadingRates (numViewports 0 = off). On at
  the G-buffer bind (rendersize.cpp's test: 3+ targets, first R8G8B8A8_UNORM_SRGB), off at the next target change
  (OMSetRenderTargets / ...AndUnorderedAccessViews), FinishCommandList and ClearState. Deferred-context support isn't
  documented in nvapi.h: the first calls per context kind log their return codes.
- **Hitches, log 15:04-15:58 (readback wait off):** worst 15:29:55-15:31:16 (frames to 0.99 s) and 15:41:08 (0.89 s); the
  mod's own per-frame work stayed at 1-3 ms. 15:29:33-15:30:40 was an NPC conversation that ran as a Theater scene
  ("theater 1 of 95 playing", no HDRLighting pass caught, the conversation backdrop drawn): video memory cycled ~3 GB ->
  16-18 GB -> ~3 GB every 4-5 s (budget lowered to ~20 GB at the peaks), Present blocked 12-20 ms a frame. Other spikes:
  +4-6 GB jumps, often at menu / stereo restarts. ALLOCATION WATCH (nvg.cpp, device vtable 5 / 3): each second over 200 MB
  of textures / buffers created is logged with the biggest kinds and their creator module+offset.
- **VRS live:** NVAPI init 0, supported YES; on deferred and immediate contexts both return 0; ~1000-1400 G-buffer binds a
  second matched (the test catches every 3+ target SRGB bind).
- **EYES ON THE BODY (game.cpp ExactHeadPoint, kEyesOnBody):** the Head bone world was BoneWorld(modelH = the pose's
  header: its own origin / rotation); now + (entity position - modelH.origin) -- the eyes on the character's current
  position. "eyes on the body (3 s)" logs the gap while moving (avg, along the movement, largest).
- **Log 16:10-16:34 (one death, no hitches; user: earlier hitchy runs had many deaths):** "eyes on the body" gap 0.0 cm at
  4-14 m/s (incl. the motorcycle 16:28:16-16:29:29) -> the pose origin IS the entity position at the read; the camera lag
  is elsewhere. ALLOCATION WATCH: the game (creator GRB.exe+763DB7) re-creates its whole render-target set on view size
  changes -- 7680x4320 (~6.1 GB: fmt 10 x5 1265 MB, fmt 24 x5 632 MB, fmt 28 x4 506 MB, fmt 41 x4 506 MB, ...), 3840x2160
  (~2.6 GB), 3840x4320 (~2.4 GB) -- at 16:14:12/22/24, 16:18:36/37, 16:25:05/20, 16:26:14, 16:28:23/34/55, 16:29:21/32/46,
  16:30:22, 16:33:56. Buffers by GRB.exe+764CF0 (streaming, up to 280 MB at once at load). Our own: 7680x4320 RGBA x3 by
  dxgi.dll+A1B78 and one by +A3796 (the worker's slots / pair texture) at stereo start; vrclient_x64.dll+14F05F 7680x4320.

## Camera lag, menu/death memory, stale picture: investigation + fixes (2026-12-14, log 16:10-16:34)

- **CORRECTION (eyes on the body):** the check was a no-op -- ExactHeadPoint sets lh.origin = player (entity+0x20)
  unconditionally before modelH is copied, so `player - modelH.origin` is 0 by construction. The pose header has no
  usable world origin (origin 0, identity rotation, flags 04000000; sometimes a stale spawn). The eyes have come from
  entity+0x20 + the entity rotation since the 16:48 build. Setting removed.
- **CORRECTION (transform refresh):** GRB.exe+298370 rebuilds a node from its attachment ONLY for a type-2 (bone) link;
  type-1 links (the player in a vehicle seat: 'player link ... type 1') are pushed EAGERLY: GRB.exe+2949F0 writes the node
  and walks its children (link+0x28). GRB.exe+2923B0 is a 'parent handle resolves' test, not a dirty test. For a type-1
  seat, GetWorldTransform GRB.exe+28FD20 returns the same bytes as a raw read of entity+0x20 / [link]+0x40.
- **Seat view rotation one frame behind (fixed):** HeadBoneIk (animation workers) places g_hbAnimHead / g_hbSeatView with
  IkFrame's s.frameRot = the PREVIOUS callback's character rotation; the eyes' position uses this callback's. Now published
  as g_hbFrameRotUsed and rebased at the callback by g_headBoneFrameRot * conj(used) (not while decoupled on foot: there the
  yaw is rebuilt from W with hbBody from the same old rotation).
- **Camera trailing the body (open):** pose read, eye build and view write are all in the game-thread callback (slot +0x10
  of GRB.exe+597FB20, after the camera -> view apply); the unmeasured link is when the renderer reads the body's world
  transform. RENDER-TIME POSITION PROBE (stereo.cpp OnGBufferPass, from the OMSetRenderTargets detours at the first G-buffer
  bind after each Present) logs "render-time position (3 s)": the character's offset along its last frame's movement, in
  frames. "Eyes lead the movement by" (kEyeLeadFrames, default 0) writes the views that many frames ahead (view only).
- **Menu / death full-size frame (fixed):** TeardownLocked wrote rect (0,0,1,1) + the saved modes (4/4); FlatViewRect only ran
  at the next Present, after the renderer had taken the views (the renderer reads the rect between the callback and that
  Present). So every stereo-off frame rendered 7680x4320 and the size-keyed pool (creator GRB.exe+763DB7) built a ~4.9 GB
  set (fmt 10 x5 1265 MB, fmt 24 x5 632, fmt 28 x4 506, fmt 41 x4 506, fmt 34 x3 379 ...) for ~100 ms, then the 3840x2160
  set. All 8 stereo-offs in the log. The pool frees a size's set ~10 s after its last use (video memory -4.9 GB ~10 s
  later). Fix: FlatViewRect(true) inside TeardownLocked; the AER switch keeps the eye rect (no other size) and its frame
  isn't shown.
- **The frozen picture (fixed):** flat at window size draws only the top-left quarter; nothing cleared the rest, so the
  window (TV, whole buffer, swap effect 0) kept the teardown frame around the menu. ClearOutsideScreen (hooks.cpp,
  ClearView after PublishEyes) blacks it. The headset showed, for one Present at each switch, the previous layout's frame
  with the new layout (kRenderPoseLagFrames = 1): the top of the left eye going flat, and coming back a flat frame
  submitted as stereo with a pre-menu stamp. FRAME LAYOUT: each frame update's layout + region kept and used by the
  Present that shows it; FrameStamp carries screenU/V and skip; ShowScreen copies only the region, once per frame.
- **Stereo-start stall (fixed):** each return to stereo after a menu ran settings::Save() twice on the game thread
  (~80 ms each: the standing-height button pressed by "recenter on menu exit", then the auto standing height), plus
  bpvr_gun_bones.txt appends (~85 ms) for a new gun entity after a respawn. SaveNow now wakes a saver thread; the gun
  bone text is written on its own thread.
- **Review fixes (same day):** Save() now captures + formats under g_saveMutex and writes after letting it go (g_fileMutex,
  .tmp + MoveFileEx) -- the game thread's profile switches take g_saveMutex, so holding it through the ~80 ms write moved
  the stall instead of removing it. SetTemporaryViewProfile / the dashboard ViewProfile pick now apply under the lock
  (an async Save could capture the old profile's live values under the new profile's name). The standing-height button
  seeds the auto estimate (it overrode the button in the same frame -- 103.5 cm at 16:25:03 -- and saved a second time).
  Eye lead = velocity (QPC interval) x a smoothed frame time; a >25 m/s speed jump keeps the last velocity; reset on an
  entity change. The probe keeps recordings that start after the next callback apart; the note says "character ... on
  at recording" (what is measured, not what is drawn). AER-switch teardown: if the next frame update doesn't set up,
  FinishResetup restores the flat view (and SetupLocked keeps the pre-switch saved modes). Retired: ADS BEHAVIOR DIFF
  (bpvr_ads_behavior.txt, ~80 ms game-thread writes, up to 24 a session) and the ADS bone report (held g_ikMutex ~80 ms
  on a worker). Every file open/close on this machine costs ~80 ms (log), so no file I/O on the game thread.

## Back-menu crash in the Phoenix UI teardown (2026-12-14 18:55:52)
- Once in 7 back-menu opens that session, 0.17 s after Start (the menu page normally comes up ~0.2 s after): access
  violation on job thread 2796 at GRB.exe+126749A = `XADD [RDX+8]` in the destructor GRB.exe+1267460 (vtable
  GRB.exe+46C1A90, 0x30-byte object; refcounted handles at +8 / +0x10, null sentinel GRB.exe+5968418). RDX = [obj+0x10]
  = BC23D70A00000000 (-0.01f in the high dword: the object's memory was freed and reused, or overwritten).
- Chain (stack scan): GRB.exe+B06850 (destructor, vtable GRB.exe+4648CE8, 0x48 bytes) calls GRB.exe+B08C70 twice with
  its handle at +0x20 on [[GRB.exe+5A52388] (Phoenix UI manager) + 0xF8]; B08C70 takes the handle's object (atomic
  exchange 0), deletes it via GRB.exe+21A350 (virtual destructor), removes the handle from the list and releases +0x18.
- CAUSE (review 19:10, strong but not proven without a dump): the MOD. The garbage {0.0f, -0.01f} is bit-exact the
  rifle E493B3C4's saved scope offset (Attach0Forward = -1 cm -> -0.01 m; the only -1 in any profile). AttachApply (run
  after every player animation stage, HookedPoint) writes the socket's local position (12 bytes) at bones + 0x20 * 14
  and its rotation at +0x10; with obj+0x10 = bone 14's position slot the bone array starts at 0x7FF4024A65A0 (16-byte
  aligned) and obj+0x00..0x0F falls in bone 13's untouched rotation -- vtable and +8 intact, +0x10 garbage. Freed-pose
  garbage makes the math collapse to the bare offset (pointer bits read as tiny floats; near-zero quaternions leave it
  unrotated). Timing: in the 18:52:12-18:55:34 back menu the gunsmith rebuilt the gun (entity 2852AAE0, 37 bones ->
  4D502D60, 38 bones) -- the only gun change of the session; g_gunCachedGun / g_gunCachedOwner, g_gunMag.owner and
  g_attach.owner kept the dead gun (nothing cleared them; the frame code didn't run in the menu) while the player's pose
  hooks ran 107 times and wrote into it. The crash came at the next back-menu open, when the UI object living in that
  memory was torn down.
- FIX (GUN ALIVE, game.cpp; v2 after review): a check at EVERY write, through the game's handles. The gun cache keeps
  the gun's item (recorded in InstallEvalHook while the cached gun is the current weapon, LiveGunEntity = FindGun
  without its busy test) and the owner's slot in [ent+0x90]. GunEntityAlive: ResolveHandle(item+0xD0) == ent and
  [[ent+0x90]+8*slot] == owner (a holstered gun stays alive; a gunsmith rebuild makes the item's handle name the new
  entity). InstallEvalHook publishes g_liveGunEnt / Item / Owner / Slot while the cached gun is alive (it no longer
  moves the cache: a weapon switch mid-reload still restores the old gun, as before). GunOwnerLive(owner, gun, bones):
  the published owner and gun, GunEntityAlive, vtable GRB.exe+4645E28, skeleton count. AttachApply / GunMagApply /
  GunWriteBone check it; g_gunMag / g_attach carry their gun entity (a new gun at a reused owner address doesn't pass)
  and are cleared when no gun is alive; AttachApply / GunMagApply run one at a time (static scratch).
- Same review (sweep for stale cached-pointer writes): SideFlagFrame drops the shoulder state on a body change (IkFrame
  drops it before SetGunHand if it is another body's) and the side guard VEH stops re-arming when unconfirmed for
  0.5 s; stereo.cpp writes the views' thermal / jitter / skip bytes only while they are still the game's views.
  Rejected by the verifiers: optic mesh LOD (shared resource), reload reset, aim interface, NoRecoil, magazine drop
  actions, fire actions, move-speed driver, dropped magazine, PFX vtable copies.
- Final review (20:05): a gun rebuilt at the SAME entity address now resets the gun cache (InstallEvalHook: owner no
  longer at its slot, or another bone count -> "gun alive: ... the gun cache starts over"); the live gun is published
  only when it changes (no momentary owner 0 for the workers); AttachFrame takes the owner only when g_gunMag's gun is
  the gun in hand (the gun-change frame paired the old gun with the new gun's socket indices -- older bug); the
  teardown clears the second view's skip byte whenever the main view is current (the view is reused then). Known
  limit: the side guard lapses in a first-person setup where IkFrame has nothing to do.
- 2026-12-14 19:49 INCIDENT: a sed with an empty computed line number replaced every line of game.cpp. Rebuilt by
  replaying all 291 edit steps since the beta commit (transcript) on the beta tree: every other replayed file came out
  byte-identical, and anchor line numbers matched. Edits to game.cpp since go through the Edit tool (snapshots).
- crashlog.cpp now dumps 0x40 bytes at rbx / rcx and keeps bpvr_crash_history.log, so a repeat can be compared.

## Conversations as scenes (2026-12-14)
- settings::gConversation (stereo.cpp FrameUpdate: page == 0x17, or the conversation's scene held through the page's short
  drops). Depth blur (postfx DrbEnabled, nvg blur draw skip) and
  the backdrop (hudeye SkipConversationBackdrop) are off in conversations whatever the profile -- the user's 18:50 test
  had the Third Person profile in force, which let both run.
- With kConversationThirdPerson the conversation also sets gSceneView (eyes = the dialogue camera's whole transform) so
  the CUTSCENE HEAD VIEW (kSceneHeadView / kSceneHeadMeters / kSceneHeadAnim, now labelled "Scenes:") applies; held
  through the page's short drops while the temporary profile is held.

## Play-session fixes (2026-12-14 evening)
### Off centre / can't move / camera forced back (stereo.cpp, Body Follows; log 19:23-20:25)
- HEAD BONE PIVOT REFERENCE: `HeadBonePivotDiff(hmd, refPos, &refEye)` = head pivot (headset - R(hmd) * kHeadBoneEyeCm)
  less the pivot AT the recenter (recentre spot - Rz(g_refYaw) * g_refTilt * e; g_refTilt = the recenter's headset
  rotation with its yaw off, stored in UpdateEyesLocked's recenter; with a standing eye height the reference height is a
  level look's -- and since 2026-12-17 that height is measured as one, LevelEyeHeight: see "Head height vs head pitch").
  Was `refPos - Rz(current headset yaw) * e`: a level head turn read as the headset's arc round the neck
  (2 rho sin(turn/2), 16-22 cm at 180 deg), leaned the body and started follows. The HEAD BONE BODY IK and, in FIRST
  PERSON HEAD BONE, the recentre creep both use it now (same offset, same metric). Residual: 2|rho - e| sin(turn/2) if
  the eye offset isn't the user's real neck-to-headset distance (log fit ~8 cm vs 11.05).
- BODY FOLLOWS EPISODES (`FollowEpisode`, `FollowStart`, `FollowTake`, `FollowCheckEnd`, `FollowEnd`; both the head-bone
  block and the other profiles' LeanOn block, Positional movement 2 only -- Lean to move unchanged, hooks.cpp untouched):
  only the body's movement toward the head is taken into g_refPos, clamped to r - stop; no follow input while the user's
  left stick is past 0.1 (episode kept); during the stick the head eases in to the stop distance over
  kFollowStickReanchorS (0.3 s, 0 = off); ends at r <= stop + 0.5 cm, level with the head along the start direction, no
  progress (r -1 cm or 1 cm taken in) for 1 s of follow input, or 5 s of follow input; cooldown 0.3 / 0.5 / 2 s. One
  log line at the start (r, room side/forward, headset yaw from the recenter's, what the old reference would have read,
  stick) and at the end (reason, duration, max r, taken in / re-anchored / safety-net cm, W turn, stick).
- SAFETY NET (head bone): r past HeadBoneIkReach for 0.2 s -> g_refPos moved so r = the reach (where the IK holds the
  head; not the lean bound, which would jump the camera ~30 cm). Logged at most once a second.
- TURN ABOUT THE HEAD (kFollowTurnAboutHead, default on; head bone, on foot, body decoupled, Body Follows): the turn
  stick's change d to W (hbTurnD, set where the turn stick turns g_steer.W, not for teleport jumps) moves g_refPos.xy so
  the head's world offset is kept: diff' = Rz(-d) diff. Not applied when the body isn't decoupled (place is the animated
  head's frame there, not W).
- Settings (Lean group, Body Follows rows): FollowStickReanchorS "Follow: while you move, re-centre over" (0.3 s);
  FollowTurnAboutHead "Follow: turn stick turns about the head" (on; shown in the head bone profile only).

### Pouch magazine, magazine piece, auto cover, movement trace (game.cpp; log 19:21-20:25)
- POUCH MAGAZINE / NO GAME DROP (`ManualReloadFrame`, MAGAZINE FLIGHT): the pouch magazine showed only at the flight's 4 s
  cap -- with the reload animation dropped, +0x154 stays 8, MagDropFrame never freezes the flight, and the gun's single
  piece can't be on the pouch while it flies. Now, when this reload's action is the one whose request was dropped
  (`settings::kReloadAnimBlock && g_mdAction == g_sigBlockedAction && IsReloadAction`), the flight ends 150 ms after its
  FIRST floor clamp (`r.flyLandedAt`, reset at the let-go) or 2 s after the let-go (strong throws are still in the air at
  1 s), logged "no game drop, its animation was dropped: ...". `ReloadTraceOpen` now also clears `g_sigBlockedAction` at
  each reload press, so an action at a reused address can't match a past reload's drop. MagDropHold 0 with the
  animation blocked is still broken (the 3 s noDropSeen revert; pre-existing, untouched).
- GAME RE-HIDE WATCH (diagnostic): per reload (reset in `askReload`), "magazine piece: the game set bit 0x02 (hidden) during
  the flight" (once) and "... while the hand / the pouch showed it" (once; frames counted, the count logged at the seat).
  REMOVED 2026-12-17 ("Manual reload cleanup" below): no line in the 12-16 log's two full reloads; the per-frame clear of
  0x06 on the shown piece it sat in stays.
- MAGAZINE PIECE FROM ITS BONES (`MagPieceByBones(gunEnt, magBone, moveBone, why, n)`): each gun mesh piece's own bone list
  (`[[comp+0x38]+0x00]` +0x38, 8-byte entries, hash first; read until 3 non-gun hashes in a row) against the gun skeleton:
  a candidate has >= 1 bone in the moved bone's subtree and none outside it except the moved bone's ancestors; one
  candidate -> it; several -> the single one with a bone in wb-Magazine's own subtree; else 0 (unsure: the old learning).
  Run at the gun's first ManualReloadFrame (logged with every piece's counts and whether it agrees with a learnt id),
  retried every 3 s up to 5 times while the piece is unknown. Not written to bpvr_magazines.txt. Seen working in the logs
  (was UNTESTED): a piece picked "from its bone list (all its bones on the magazine)" at 12-16 20:16:42 and 12-17
  09:50:13 (guns with no learnt id), and the rifle's learnt 0x181B2D0A1EA piece logged "learnt; its bone list agrees".
- COVER WATCH (`coverblock::WatchFrame`, each frame from SideFlagFrame; `coverblock::Forget` on a new body): ctx =
  [controller+0x90]; changes of +0x22B (cover entered / left: set by GRB.exe+34B86C0, cleared by GRB.exe+34BAED0) and of
  +0x68 (cover found; at most one line in 2 s, counted), each with the block's state (`BlockStatus`: installed and on /
  installed but off / NOT installed, try N). "cover ENTERED ... the block lapsed" or "... a way in that skips the entry
  test!" are the lines to look for.
- FIND THE COVER STATE AGAIN (`coverblock::FindState(ctrl, &foreign, budget, &how, &blocks)`, `Frame`): no give-up after 6
  tries -- tries 5, 10, 20, 40, then every 60 s apart, budget 60000 / 100000 / 150000 blocks. Order: the learned path
  (`g_path`, qword slots from the controller, from the last walk that found one), a walk from the state machine
  [controller+0x38] (4 hops, a third of the budget), then the walk from the controller (3 hops). Pages checked with
  VirtualQuery (`PagesOk`, PageCache) before every read: no guard / no-access page is touched. Nodes past the budget aren't
  kept; a 2 MB direct-mapped cache replaces the every-pointer set. THE ARENA (`NearSibling`): a state with +8 = the
  controller and one of the group's vtables (GRB.exe+4A1FBC0, 4A1FB50, 4A1F858, 4A1F8C8, 4A2E558, 4A1F938, 4A1FC30,
  4A2E4E8) -> its page and the pages either side searched for cover (inferred bump arena). Note (`gNoCoverNote`, now 72
  chars): "on" / "on -- but IN COVER" / "installed, off" / "searching (try N)" / "not found (try N; again in S s)".
- MOVEMENT TRACE (`MoveTraceFrame(obj)`, after MoveSpeedFrame in the aim offset push; settings::kLogMovementTrace, ini
  LogMovementTrace, Diagnostics "Log movement starts / stops (per frame)", default off): for 2 s after each on-foot stick
  push (the stick the game gets past 0.10) / release (under 0.08), one line per frame: stick, speed level (the game's
  g_ghGame[3] and the graph's 0x6C7B0D3C through the original read slot), gait 0x8ACFFE95, stance, driver +0x6BC / +0x6C0
  / +0x6B0 (float and bits) / +0x6B4, measured speed (`g_msSpeedNow`, IkFrame, any speed), move multiplier. 40000 lines
  a session at most.
- The 1 s "move speed" line (GhDescribe) now has driver +0x6B0 (float and bits); its cap in MoveSpeedWatch went from 1500
  lines to 20000. The move-speed multiplier squaring (StatHook) is unchanged (the user's decision; fixed later that night
  with the user's yes -- SPEED MULTIPLIERS APPLIED ONCE below).

### Move stick: skip the game's dead zone (hooks.cpp AddVrPad; inertia review fix 2, verifier's corrections)
- MOVE STICK DEAD ZONE SKIP (`AddVrPad`, settings::kMoveStickGameDeadzone, ini MoveStickGameDeadzone, Controls "Move
  stick: skip the game's dead zone", 0-0.5, step 0.01, default 0.24, 0 = off): the summed on-foot move vector (the
  user's stick turned by MoveStick + the LeanStick lean / Body Follows input, normalised past 1) past our own dead zone
  0.08 (was 0.05) is sent as length G + (1 - G) * min(1, (len - 0.08) / (kStickFullDeflection - 0.08)), its direction
  kept. Why: a sustained 0.12-0.16 stick was ignored by the game (19:32:16-24), Body Follows' 0.17 stuck under it
  (19:32:15). Only the move stick (the turn stick still goes through `apply`, 0.05 dead zone, linear); not with
  `inVehicle` (vehicle::Seated() / the drone) nor settings::gInVehicle (the game thread's attachment check) -- the
  vehicle's sticks keep vehicle.cpp's kVehicleDeadzone and ApplyPad. Both views. G = 0 is the old path exactly.
  NoteMoveInput still gets the un-remapped vector; SetMoveStick (CUSTOM MOVE SPEEDS' direction blend, the movement trace)
  gets the remapped pad value. One log line per change of G ("move stick: the game's dead zone skipped ...", 50 max).
- G is NOT calibrated: only "a sustained 0.16 is ignored" is proven; 0.24 (XInput's standard left-thumb dead zone) is a
  guess; the game's zone may be per axis (then a small diagonal still loses each axis to it) and small input may
  register without starting a move (19:26:28). Calibrate: G = 0, Log movement starts / stops on, a slow stick sweep;
  the least stick length that turns the speed level on = G.
- FollowMinInput's row note no longer calls it "the game's dead zone" ("past the game's dead zone: Controls' skip"):
  with the skip on any follow input past 0.08 clears G; its range (0.1-1) and the built-in 0.1 are unchanged.

### Stick dead zone, Lean to move, menus, Body Follows backoff (2026-12-14 late; review items 2, 3, 6, 7, 9)
- MOVE STICK DEAD ZONE (settings::kMoveStickDeadzone, ini MoveStickDeadzone, Controls "Move stick dead zone", right
  after the skip row, 0.02-0.3, step 0.01, default 0.08; clamped to that range where it's read): ONE radial dead zone for
  the move stick. hooks.cpp `AddVrPad` remaps from it (was the fixed `kOurDeadzone` 0.08); stereo.cpp `UserMoveStick(&pad)`
  = GetPad && hypot(raw moveX, moveY) > it, the "your stick" test of both Body Follows blocks (the LeanOn block and the
  head-bone block; was |x| > 0.1 || |y| > 0.1 per axis -- a raw (0.09, 0.09) walked the body at ~G while the follow read
  the stick as idle and kept adding its input). The raw length is the one the skip sees (MoveStick only rotates). With
  the skip off the move stick still uses `apply`'s 0.05.
- LEAN TO MOVE KEPT (`AddVrPad`): `ownX/ownY` = the user's stick after MoveStick, before LeanStick's input is added. With
  the skip on and `haveLean && kPositionalMove == 1` (stereo.cpp publishes LeanStick as lean-to-move input only in
  Positional movement 1, as Body Follows' input only in 2): the user's stick past the dead zone is remapped and the lean
  input added linearly as before (lean / kStickFullDeflection), the sum clamped to length 1; the user's stick inside the
  dead zone -> `apply(stick + lean)`, the old path exactly. Positional movement 2 / none: stick + follow input summed
  and remapped as before.
- NO REMAP IN MENUS: the skip only when `game::MenuPageId() == 0` (any page, the map and conversations included, or -1
  = the page manager not known yet -> the old linear `apply`).
- BODY FACES MOVEMENT: with the skip on, `game::NoteMoveInput` gets the pad value the game gets (sThumbL / 32767, after the
  remap; the real pad's if nothing was written), not the pre-remap vector. Its own 0.3 threshold (game.cpp) is unchanged:
  game-space lengths G..0.3 (raw ~0.08-0.15 with G 0.24) still don't turn the body.
- Skip log line: now also on a dead-zone change (50 max), naming the dead zone and the exclusions.
- BODY FOLLOWS BACKOFF (stereo.cpp `FollowEpisode::Backoff {run, quietCount, maxCooldownMs}`, kept across `FollowStart`'s
  reset; `FollowCheckEnd` sets `blockedEnd` (no progress / the 5 s timeout) or `normalEnd` (under the head / level with
  it)): `FollowEnd` doubles the blocked cooldown per blocked end in a row -- 2, 4, 8, 15 s (cap 15 s); a normal end or a
  recenter (`FollowRecentred`, called in both blocks on `recentredNow`; also clears a pending cooldown) resets it via
  `FollowBackoffReset`, which logs one summary line if the run reached 2 ("N blocked follows in a row ... ended by ...").
  Logging: the first blocked end as before; the first repeat's start and end lines (the end line says "blocked 2 times
  in a row ... the further repeats are only counted"); after that `e.quiet` (run >= 2 at the start) suppresses both the
  start and the end line of each blocked repeat, with a "still blocked" line every 20 of them. Ends for other reasons
  (Positional movement changed, off here) are logged and don't reset the run.
- settings.cpp FollowStickReanchorS row note: "0 off: the follow waits for you to let go" (was "0 off; no follow input
  then" -- there is never follow input while the stick is in use).

### Move speeds once, cover by the node table, near-cover watch, review items (2026-12-14 night; game.cpp)
- SPEED MULTIPLIERS APPLIED ONCE (`StatHook`; user: "Yes, fix it"): the stand / crouch / prone posture stat now comes
  back `r * sqrtf(g_moveMult)` (0 when the multiplier is <= 0), was `r * g_moveMult`. The speed path reads the stat twice
  per move -- the movement step GRB.exe+3616470's target velocity (+0x6BC x factor) and GRB.exe+35FBC40's +0x6C0 =
  |velocity| x factor, the animation's (and so the body's) speed -- so the multiplier came out squared: log 19:21-20:25,
  +0x6C0 / +0x6BC = mult^2 over 266 samples (rms 0.0044, against 0.130 for mult), measured speed = +0x6BC x mult^2. Now
  +0x6C0 = +0x6BC x mult (check: the 1 s "move speed" line's +0x6C0 / +0x6BC = its "move x"). A third reader of the stat
  (~3 reads a frame, 120-129/s at ~42 fps) is unidentified and gets sqrt(mult) too. Sprint, ADS stat and Off unchanged.
  VALUES TUNED BEFORE 2026-12-14 FELT LIKE THEIR SQUARE: the shipped defaults (default_settings.h) 1.0 / 0.9 / 0.75 and
  ADS 0.85 / 0.75 / 0.6 ran at 1.0 / 0.81 / 0.56 and 0.72 / 0.56 / 0.36 of the run speed (review correction: not the
  settings.h code defaults); square whatever the dashboard shows to keep the old feel
  (default_settings.h and the user's ini are untouched; the 2026-12-06 "x0.85 forward 3.1 m/s, x0.65 lateral 1.8 m/s"
  notes are squared figures).
- COVER STATE BY THE GAME'S OWN TABLE (`coverblock::TableNode(ctrl, vt, vtAlt, size, cachedIndex, &read)`, `Frame`):
  the primary lookup, the one the game's tree runner (GRB.exe+1A12E10 -> GRB.exe+1769BA0) makes every tick. T =
  [ctrl+0x48] must be GRB.exe+5B66A70 with byte [T+0xC] != 0; E = [T]; for index i: w = word [E + i*10] (0xFFFF
  skipped), page = w & 0xFF UNSIGNED (MOVZX at GRB.exe+1A12E92) < word [ctrl+0x12], offset = (w >> 8) * 0x20 with offset
  + 0x70 <= 0x400, node = [[ctrl+8] + page*8] + offset; accepted only if [node] = GRB.exe+4A1FAE0 or our copy, [node+8]
  = ctrl, word [node+0x10] = i and word [E + i*10 + 8] = i. Index cached (`g_coverIndex`, 393 tried first, else the scan
  i = 0..word[T+0xA]-1; the table is shared by every owner of the class). Logged once a session: "cover state = table
  index N of M (the static count's 393 confirmed / found by the scan: NOT ...)"; per controller "found: ... (the game's
  node table ..., index N of M; P arena pages)". [ctrl+0x48] = 0 or [T+0xC] = 0 -> "isn't built yet" (logged once per
  controller), asked again each second, never a failure and no walk. No match (built, or another tree-def's T) -> one
  line per controller with [ctrl] (expected GRB.exe+4A303B8), [ctrl+0x48] (expected GRB.exe+5B66A70), word [T+0xA]
  (612 expected) and the page count; the table is asked again each second and the old walk (`FindState`, its own thread,
  its backoff and budgets) runs only once the table has missed for 3 s -- a last resort, its line now says so. Every
  read SEH-guarded; every page VirtualQuery-checked (`PagesOk`). The per-second check of an installed state now also
  needs [state+8] = the controller ("isn't the controller's any more ... looked up again"). Read-only apart from the
  existing per-object vtable pointer write; nothing in GRB.exe's image is written.
- Dashboard note (`gNoCoverNote`): on / on -- but IN COVER / installed, off / "waiting for the body's state tree" / "not
  in the table; the walk is searching (try N)" / "not in the table (walk try N; next in S s)" / "looking for the cover
  state". `BlockStatusText` says "waiting for the state tree" / "not in the table, the walk searching" / "not found".
- NEAR COVER WATCH (`coverblock::NearWatchFrame(ctrl, entity, blockOn)`, from `WatchFrame(entity)`; looked up in `Frame`
  by the same table: vtable GRB.exe+4A1FC30, size 0x80, `g_nearIndex` 400 first; at most 10 misses per controller; "the
  near-cover state of controller ... = ... (table index N of M)"). WATCH ONLY, no block: each frame, while kNoAutoCover &&
  FirstPersonFeatures(), [[state+0x18]+0x169] turning on / off is logged -- "NEAR COVER ON (state, [+0x18] ...): its
  point x y z (w) (state+0x60..+0x6C), D m (H across) from the player" (distance to the body's transform position,
  EntityTransform +0x20 doubles) and "near cover off ... after N ms" -- 300 lines a session. Its [state] / [state+8]
  re-checked each frame (else looked up again). UNTESTED: whether +0x60.. is world space (the distance will say).
- Review items (impl review, 2026-12-14 evening):
  - 1 / 10 MOVEMENT TRACE (`MoveTraceFrame`): while the stick is pushed and the game's speed level (g_ghGame[3]) is
    still 0, a change of the stick's length by > 0.01 keeps (or reopens) the window for 2 s more; every 0 <-> non-zero
    change of the game's speed level is one line "movement trace: speed level A -> B at stick length L (x y), N ms after
    the push / release -- the move STARTED / stopped", in or out of a window (the G calibration's reading). lastT is
    reset when a window opens, so its first line's frame time is 0. Row note: "2 s after each push / release (longer in
    a slow push), on foot".
  - 4 COVER WATCH caps: +0x22B 2000 lines, +0x68 300 (separate counters, a "no more" line at each cap); +0x68 only
    logged while kNoAutoCover && FirstPersonFeatures() (its changes aren't counted otherwise).
  - 5 `coverblock::Forget()` (new body) also clears g_foundFor, g_state, g_tries, g_nextTry, g_table and the near-cover
    state, and bumps `g_gen` so `Frame` starts over even for a controller at the same address.
  - 8 `MagPieceByBones`: a candidate now also needs a bone on wb-Magazine's own subtree (moveBone != magBone; equal
    bones are the old rule); exactly one candidate, else 0 and the old learning (the several-candidates tie-break is gone:
    every candidate now has one).

### Terrain virtual texture: frame queue cap, tile counters, refresh button (2026-12-14 night; hooks.cpp, readback.cpp)
From the terrain VT analysis (its verdict: the render scale doesn't mis-size the VT; the likely cause of the low-detail
terrain is the feedback readback dropped while the GPU runs ~3 frames behind, plus at most 4 new tiles per good frame).
VT facts used (static, GRB.exe+X; dump = 0x7ff6174c0000 + X; all globals in `.arch` 0x5083000-0x5D09000, RW):
- GRB.exe+6C7D70 copies the count (16-byte buffer) and the list (entries x 128 B: 131072 / 524288) into staging slot
  [VT+0xE8] of 3 and advances it; GRB.exe+6B7130 (the VT update) maps the count with flags 0x31 (READ, DO_NOT_WAIT;
  0x21 = blocking, only after a full reset), and the list only if the count came back; busy -> VT+0x1B8 = 0, no
  sorting / processing / tile rendering that frame. GRB.exe+59A6E50 = VT+0x1B8 (written at GRB.exe+6B73E1); it keeps its
  old value when 6B7130 returns early (scene+0x219 == 0 with byte GRB.exe+5A6B4A8 set, or scene+0xA0 != 0).
- GRB.exe+6F34A0 (request processing) writes GRB.exe+59A6E54 = atlas entries (word [cache+0x4E]), GRB.exe+59A6E4C =
  queued = min(missing, slots [+0x2AA]), GRB.exe+59A6E48 = the high-water mark of queued, and byte
  [[GRB.exe+59A2850]+0xC1] = (queued == slots) (GRB.exe+59A2850 is returned by the getter GRB.exe+5AE180).
- Byte GRB.exe+5A4F6F1: 6B7130 tests it after the +0x5C check (before the scene early returns), clears it and calls
  GRB.exe+6DD110 (every entry's LRU / flags zeroed). Set by terrain code GRB.exe+5B2060, +582AF3, +5B7012, +5B7B32,
  +5B80E5, +5B8102, and by 6B7130 itself on a +0x5C change (with VT+0x1EE, the full reset).
- c = float GRB.exe+52668E8 (GRB.exe+622900, every frame): the DDX/DDY ratio's render-resolution factor; never read live
  before this.

- MAX FRAMES QUEUED AHEAD (`hooks.cpp FrameLatency(swapChain, w, h)`, from `HookedPresentBody` on every non-test Present,
  VR or not; settings::kMaxFrameLatency, ini `MaxFrameLatency`, Rendering "Max frames queued ahead", Choice "The game's
  own" / "1 frame" / "2 frames" / "3 frames" = 0-3, default 2 -- not in default_settings.h, so the built-in 2 applies to
  the user's ini too). `IDXGISwapChain::GetDevice(IDXGIDevice1)`: GetMaximumFrameLatency on a new device (by pointer) is
  logged as the game's own value; SetMaximumFrameLatency(setting) when > 0, the game's value put back at 0. Looked at
  again when the swap chain pointer, the buffer size (ResizeBuffers) or the setting changes, and every 5 s: a value
  different from ours = the game set its own (logged, taken as its new own, ours set again). 50 log lines a session
  ("frame latency: ..."). Row note `gFrameLatencyNote` "now N (the game's M); 1 costs fps"; `gFrameLatencyNow` /
  `gFrameLatencyGame` go into the terrain line. The game's swap chain is swap effect 0 (blt model, log 19:22), so the
  device's value applies. D3D/DXGI calls only. Unverified: the game's own value (DXGI's default is 3), the fps cost of 2
  at render scale 2.0, and that it ends the starvation (the terrain line says).
- TERRAIN TILE COUNTERS (`readback.cpp`; read-only). The Map hook (`MapDetour`) now classifies every Map(READ or
  READ_WRITE, DO_NOT_WAIT) by `VtBucket`: a STAGING buffer of ByteWidth 16 (the count) or 131072 / 524288 (the list);
  per bucket it counts calls, first-try DXGI_ERROR_WAS_STILL_DRAWING, what the game got (differs only in AER with Wait
  for GPU readbacks on) and up to 8 distinct buffers (the VT ring is 3: more = another system's 16-byte readback is
  counted too). `TerrainFrame(stereo)` (hooks.cpp OnPresent, after the stamp, VR connected) samples the globals above at
  each Present; a gap over 1 s restarts the window. Every 5 s, while stereo ran in the window and for the 3 windows after
  it stops (a menu's catch-up), one line, 2000 a session: "terrain tiles (5.0 s, stereo S of F frames, fps): count
  readback N/s (N a frame, B buffers), P% still drawing; list readback N/s (B buffers), P% still drawing; requests 0 on
  P% of frames, else avg / max of E atlas entries (at them on P%); new tiles queued N a frame (max, most ever), slots
  full on P%; c C (min-max); max frame latency N (the game's M)". Reading it: count readback mostly still drawing and
  requests 0 = starvation; requests at the entries = saturation; neither = throughput. Count Maps per frame ~1 = the VT
  update runs once a frame, ~2 = per eye (the analysis's open question). Caveats: sampled once per Present (a per-eye
  update shows its last value); 59A6E50 is stale on 6B7130's early returns.
- REFRESH TERRAIN TILES (Diagnostics button "Refresh terrain tiles", key `RefreshTerrainTiles`; `settings::
  ConsumeTerrainRefreshButton`, run by `readback::OnPresent` -> `RefreshTerrainTiles`): byte GRB.exe+5A4F6F1 = 1 once,
  the game's own light refresh. Written only if game::VerifyBuild passed (checked once), the RVA lies in the in-memory
  PE section `.arch` with IMAGE_SCN_MEM_WRITE, VirtualQuery says committed + writable (no guard), and the byte reads 0 or
  1; else "terrain tiles: refresh NOT requested -- <why>" and nothing written. `RefreshWatch` logs when the game clears
  it ("the game took the refresh after N ms") or "wasn't taken in 5 s". Row note `gTerrainRefreshNote`: "terrain goes
  coarse for a moment, then refills" / "requested: ..." / "taken after N ms; coarse, then refills". The analysis expects
  every tile to drop at once (the entry arrays are uploaded whole) and a refill at <= 4 tiles per good frame: a
  diagnostic, useless while the readbacks starve.
- Not done: the VT's own resource pointers ([VT+0x88..0x98], [VT+0xA0..0xB0], VT = [render path+0xC20]) to confirm the
  ByteWidth match, the tile-render countdown [[VT+0x1A0]+0] / byte GRB.exe+53D8E08, scene+0x219 / +0xA0, VT+0x1EE and
  component+0x5C across a menu, and an event query for the busy readback's age (the verdict's extra counters); the
  targeted VT-only wait (option 2: the verdict calls it unsound); the full reset (VT+0x1EE).
- Round-two review fixes (22:38 build): Body Follows' own input is remapped with no dead zone when your stick is idle
  (a raised "Move stick dead zone" >= its 0.1 minimum had stalled every follow); the backoff run also ends when the
  head comes back inside the bound; "Max frames queued ahead" only while SteamVR is connected (0 = the game's own
  otherwise); the terrain tiles line only with "Log frame timing"; a controller whose node table isn't the player
  tree-def's gets the last-resort walk at most twice; the ADS "old feel" numbers corrected to the shipped defaults.

## Review fixes (2026-12-15)

### Render slice (hudeye, nvg, nvgcut, vrs, dashboard, scopeview / smaa / sharpen, taa, culltrace, readback)
- HUD DRAW DUMPS (HE-1, hudeye.cpp): every bpvr_hud_draws.txt trigger (A press, LT hold / release "RETICLE FRAME",
  NPC conversation, the first 3 UI-target searches) only with the new Diagnostics toggle `HudDrawDumps` (default off);
  when on, Analyse copies the records / targets and a detached worker formats and writes the file (one mutex keeps the
  dumps in order). The UI-target search itself still runs without the file. Each source counts its own dumps; the log
  names it (`markerWhy`; was "WORLD MARKER frame 4 of 3"). The Sleep(1) at Present is gone: the recording stops at one
  Present (state 2) and is read at the next (also no torn in-flight records).
- SHARED UI TARGET (HE-2): two views, draws reached the UI target and none had an eye (ne == ud) = the one full-width
  target -- latched: no 5 s re-looks, one quiet look a minute, cleared when on / AER changes. Dashboard row "HUD placed
  per eye" now shows `gHudPerEyeNote` ("two views: one shared HUD target, no shift (AER only)" / "on: N HUD draws
  shifted per eye"). HUD per eye still does nothing in two views -- functional limit, not fixed.
- hudeye per-bind work (HE-3): the reticle-layer view loop only while a layer was composited in the last 3 s; rtRes1
  removed; RtsUavsDetour's Bind gated like OnSetTargets; the RTV cache flushed when stereo / AER flips.
- RETICLE CHECKSUM (RH-1): Map(READ, DO_NOT_WAIT) retried for 30 Presents (then blocking), rows copied out, the same
  byte-wise FNV-1a (identical checksums) on a worker thread (`g_hashing` keeps a view from being queued twice).
- CONVERSATION BACKDROP (HE-4): an id is saved only after 2 separate conversations (`g_convIndex`), dropped when the
  shader draws in gameplay, and the new "Game effects" button `ForgetBackdrop` clears them; bpvr_backdrop.txt is read by a
  worker at Install and written by workers (was file I/O under g_convMutex on a recording thread).
- THERMAL SHADERS (NVG-1, nvg.cpp): off by default under a NEW ini key `SaveThermalShaderFiles` (the old
  SaveThermalShaders=1 in the user's ini / default_settings.h no longer applies); when on, the hook only queues a copy, a
  worker lists bpvr_thermal once and skips files already there.
- SHADER IDENTITIES WITH A REFERENCE (NVG-2): lighting / blur / heat shaders AddRef'd and kept; a re-made one becomes
  current (NormalFor / ThermalFor bind it), up to 7 older ones still recognised; all logged.
- NVG LENS CUT (nvgcut.cpp): SLOT AGING (NVGCUT-1) -- an eye-target counter slot with no clear for 120 frames is freed
  (history, K = 2 reset; g_lensSlot = -1 if it pointed there); "all 8 slots taken" is logged now. PER-CONTEXT DIRTY FLAG
  (NVGCUT-2) in the lock-free Scope table (g_ctx only past 128 contexts); OnClearDsv's eye-target test + tick only with
  the cut on and an NVG worn. LensSplitDraw puts the game's shader back after an `inside` other than it (LS-1: the
  thermal colour fill left HDRLighting_THERMAL bound).
- VRS (VRS-1, vrs.cpp): on only while stereo::ViewFrustum(0) is valid (stereo frames; false 250 ms after the last); a
  context left on is turned off at its next target change. IsGBuffer's cached view + result are one atomic word.
- DASHBOARD (DASH-1): an image identical to the last upload isn't sent; the tab's image goes into its own D3D11 device's
  two shared textures and only SetOverlayTexture is under the overlay mutex (SetOverlayRaw = fallback). Not done here
  (vr_runtime.cpp, another file): skip taking the overlay mutex in the stereo loop when the screen isn't shown.
- BACK BUFFER VIEWS (BB-1): scopeview, smaa and sharpen make their back-buffer RTV per Draw and release it at the end --
  no view of a swap chain buffer outlives the frame, so the game's ResizeBuffers can succeed. No hooks.cpp change needed.
- REGION COPIES (SC-1): scope view copies only each magnified eye's sampled box (the window's bounding box through Map,
  +4 px); SMAA (+64 px across the seam) and sharpening copy only the half in AER.
- TAA (TAA-1): a full table reuses an entry whose object lost our vtable; an object found again at a known address has
  its entry's views reset before hooking (stale history handles); scans that hook nothing back off 30 s -> 5 min.
- NVG LEARNING (CT-1, culltrace.cpp): the 19 learn frames are copied into ONE staging buffer and read with DO_NOT_WAIT on
  later Presents (blocking only after 60 tries); LearnAnalyse returns false while waiting.
- READBACK WAIT (readback.cpp): Maps whose return address is inside our DLL (`__ImageBase` .. SizeOfImage) are never
  waited on -- the mod's own DO_NOT_WAIT readbacks had become AER spin-waits.
- Left as is: Refresh Terrain Tiles' byte write into GRB.exe's .arch section (a guarded diagnostic, but a write into the
  game image); staging textures not pooled in the reticle checksum; BPVR_LOG's file I/O on render threads (log.cpp).

### Core slice (stereo, hooks, vehicle, vr_runtime, log, crashlog)
- CRASH LOGGER, SELF-GUARDED FAULTS (SL-2, crashlog.cpp): faults in dxgi.dll are no longer all skipped. The handler
  unwinds a copy of the fault context (RtlLookupFunctionEntry + RtlVirtualUnwind) through this DLL's frames; a frame whose
  C scope table (__try begin / end / filter / __except target) covers its address is one of our guarded regions
  (ReadBytes / WriteBytes, Guarded*, the nvg byte compares, RtSafeQword ...) and is skipped; every other mod fault is
  logged with its dxgi.dll offset and "THE MOD'S OWN CODE". Checked in a standalone test (guarded memcpy, a deref under
  a caller's __try, a /GS frame = skipped; a plain deref, a C++ try/catch frame, an unguarded memcpy = logged). No heap
  in the handler (stack buffers, GetModuleFileNameW; module ranges taken at Install); a thread-local guard keeps its own
  probing from re-entering it. The stack line lists GRB.exe and this DLL only (the system dxgi.dll printed under the
  same name before). Each entry also flushes bpvr.log.
- LOG WRITER THREAD (SL-6, log.cpp): lines go into a 1 MB ring (a short SRW lock, no I/O on the calling thread); a
  writer thread writes it every 150 ms (sooner at a quarter full); a full ring is written out by the logging thread
  (backpressure, nothing dropped); ERROR lines are written out before Log returns; the crash logger's LogFlushForCrash
  (no allocation, never waits on its own thread, ~100 ms at most for another); the rest at exit. Lines keep CRLF.
  bpvr.log of the last session is kept as bpvr_prev.log (only when the host is GRB.exe). Also: "update rates" Event
  level for its first 30 lines then DETAIL; the controller tip / base lines only when the device, model or result change.
- LOADING = FRAME SYNCS STOPPED (SL-1, stereo.cpp OnPresent): the callback counts as stopped only when no frame callback
  ran since the previous Present AND for kLoadingAfterMs -- a 250 ms+ stall inside a frame that had its callback (the
  pool building the eye set, a mod search) is no longer a loading screen (the 19:23:27 black flash).
- VEHICLE STATE AGE (SL-3, vehicle.cpp / hooks.cpp): vehicle::Frame stamps the state; the XInput side (hooks.cpp AddVrPad
  via vehicle::StateCurrent(), ApplyPad) treats a state older than 500 ms as not in a vehicle (gInVehicle too); the grab
  is kept while stale. Seated / CurrentPhase / CurrentType unchanged for the in-frame readers (game.cpp hand-off / IK,
  stereo.cpp steer run before that frame's Frame). Not done: Frame itself still only runs from IkFrame (game.cpp).
- RECENTRE AT STEREO START (SL-4, stereo.cpp): the room reference survives teardowns; a stereo start recentres only the
  first time, after a player change (PlayerGeneration), after SteamVR was disconnected, or with "Recenter + standing
  height after menus" on -- never in a re-setup (AER switch, SL-5). The recenter press is read every frame (no second
  recentre a frame later); the menu exit takes its recenter press back at once (the flat screen no longer re-places
  itself in the menu delay). Logged: "stereo start: recentre ... / kept".
- SECOND VIEW STILL LISTED (SL-5, stereo.cpp FrameUpdate): with the main view and output unchanged but the output's
  second entry no longer our view (count >= 2 and list[1] == g_view2), the view is forgotten untouched and stereo is
  re-set up through the re-setup path (a new view); 5 times a session at most, then stereo off. TeardownLocked never
  touches the count when g_view2 is 0.
- HEADLIGHT LOG ON CHANGE (SL-7): the path line only when the path / flags / atlas change (40 at Event, then DETAIL),
  plus a 30 s DETAIL count.
- AER PAIR RESET (SL-8): aerEye / pairValid / hbPairValid start fresh at each set-up (g_setupCount).
- SEAT TYPE HELD (SL-9, vehicle.cpp): once a seat has had a vehicle input set (4-8), non-vehicle sets (10 / 11 UI, the
  leaving sets) keep that type and scheme -- no car flip, no grab reset.
- HOOK BATCHES (SL-10, hooks.cpp): this file's hooks are created + MH_QueueEnableHook'd and enabled by one MH_ApplyQueued
  per batch (XInput: 12 hooks, one freeze; swap chain + window rect; Present alone), falling back to one-by-one if a pass
  fails. Order: swap chain hooks -> nvg shader hooks -> the d3d11 installers (still one MH_EnableHook each: other files)
  -> Present last. The `if (ctx && dev)` block got its braces.

### Mesh hide reworked + game-1 F2 / F3 / F4 / F9 (game.cpp, settings) -- 2026-12-15
- **Facts used (mesh investigation + verification):** every head item incl. caps / glasses / neckwear / NVG pieces is a
  skinned mesh component (vtable `GRB.exe+45E2BD0`) on the player entity. Handle record `[comp+0x38]` = {object, +0x8 a
  count, +0xC bit 31 loaded + 24-bit add/release count (`GRB.exe+2B874F0` / `+2B87590`), +0x10 piece id}. Piece bone list =
  `[obj+0x38]` (8-byte entries, hash first), **u16 count `[obj+0x40]`, capacity `[obj+0x42]`**. Skeleton record word 4:
  high byte kind (04 face), low byte rig layer; the Neck subtree (159-379 on 596 bones) = 192 x 0406 face (incl. throat
  373-379), Neck/Head, gear layers 0108 (NVG, 3 bones 357-359) / 0109 / 010A (other headgear), helpers 0102 / 0504 / 0105 /
  0507. Component flags u16 `+0x58` bit 0x04 = hidden (also the game's ADS hide); mesh vtable `+0x1E8` = `GRB.exe+602A30`
  clears it on (re)activation. The bone A8D41082 ("hat bone") is probably a chin / jaw helper, not a hat socket; Prop_Head
  161 is the head socket.
- **`meshhide` (game.cpp, replaces MeshHideFrame):** `MeshHideStep(stereo)` runs every frame from `HudScaleFrame` (stereo.cpp
  FrameUpdate, stereo or not) -- no longer inside ExactHeadPoint. Own skeleton read (`ExactLocalPose` -> `[local+0x240]`,
  records `[skel+0x70]`) on pointer / count change: per bone F face / C core / G gear / O other head / body. Per piece (cache
  by id + skeleton bone count; unread pieces -- record not loaded -- retried every 1 s): F/C/G/O/B/X counts; head region =
  F+C+G+O >= 85%; auto class by F/(F+C+G+O): >= 0.8 skin, <= 0.2 or G > half accessory, else unsure. Decision (head pieces,
  Head setting on): hide whole body > per-piece override > the NVG's gear piece stays > Hide whole head > forced skin (eyes
  `165C84C88F5`, mouth `165C84C8910`) > named ids (kMeshSlotIds: Glasses / Neckwear / Headwear accessory, the other head
  ids skin -- named head ids always go by class while the setting is on) > auto class > "Unsure pieces". Other pieces /
  Head Off: the buttons (named id slot, else MESH PIECE BONES group slot).
- **Engine (F4, MISSED 3/4/8):** pieces we hid kept as (component, id); only our bits cleared; only components read from the
  player's list this frame are written; only the u16 at +0x58; a new player entity (`ReadGate().localPlayer`, vtable
  `GRB.exe+46A1368` checked) drops them unwritten. Stereo down (flat, menus, photo mode, loadout preview) = every piece we
  hid shown again. Decisions + log listing rebuilt only on a change of pieces / skeleton(s) / settings; no 32-piece cap.
- **ADDED PIECES / NVG (F2):** prevIds / added / gNvgModelKey / the NVG set reset per player entity; the NVG = a known
  NVG (`FindNvg`) else the added pieces skinned to gear bones that aren't head skin (same key hash as before); only those
  pieces are exempt from hiding. Limit: an NVG model without gear bones is found only through a saved NVG profile.
- **piecebones (MISSED 2):** own bone list read with the u16 count at +0x40 (the 3-miss read as the fallback); cache keyed
  by g_ik's bone count too (searched again when the skeleton changes).
- **Settings:** `MeshHead` (per view profile; Choice Off / Hide head, keep accessories / Hide the whole head; P1-P3 default
  1, P0 0, masked in Third Person), `MeshHeadUnsure` (global; Show default / Hide), per-piece overrides
  `MeshPiece.<hex id>=1 show / 2 hide` (global, settings.cpp `g_meshPieceOverrides`, game thread copies on a generation
  change); dashboard rows "Head piece" (live selector over the head pieces, name = "n/N class[!] short-id F C G") and "This
  piece" (Auto / Show / Hide). While the dashboard draws the selector (EntryVisible stamps `gMeshPieceRowSeenAt`), the
  selected piece blinks 0.4 s / 0.4 s. With Head on, the head buttons (0, 2-11) are hidden. Slot 7 renamed "Eyes"; shipped
  defaults (settings.h + default_settings.h P1-P3) hide '4', Eyes, Hair, Facial hair. CUTSCENE HEAD VIEW keeps the user's
  own Head setting (`gUserMeshHeadMode`).
- **Mesh list (Write mesh list):** + the player entity's handle record; per piece component +0x08 / flags / +0x5A / +0x5C,
  record +0x8 / +0xC decoded, F/C/G/O/B/X + A (bones outside the anchor head mesh = the piece with most face bones >= 100),
  class + rule + decision, head pieces' bone indices with category letters; the skeleton's Neck subtree (index, parent,
  type, hash, category, name); links of type 1 (`[link+0x10]`) and type 2 (`[link+0x18]`) to the owner's OR the player
  entity's handle, each with `+0x28` / `+0x30` printed and `+0x28` followed while it is a valid link (3 deep; layout
  unknown); ReadVt for component vtables ("on our copy"). Still a button on its worker thread.
- **F9:** ToggleWatchFrame + InstallFiringTrace behind the new Diagnostics toggle `WatchToggles` ("Watch flag flips + fire
  trace (log)", default off); off again = the firing interface gets the game's vtable back (only while it holds our copy);
  the watch list is rebuilt fresh when it turns on.
- **To test:** the new character + main character in P3 (head gone incl. eyes / '4' / hair / beard, caps / helmets /
  glasses / NVG kept); the mesh list on bare head, cap, helmet, glasses, bandana, NVG on/off, long hair + beard (thresholds
  0.8 / 0.2 are unverified); menu / photo mode / stereo off -> whole body back; NVG lens cut after putting an NVG on in the
  menu and after a respawn; the blink and overrides.

### game-1 F1 / F5 / F6 / F7 / F8: stale game pointers + reload / facing fixes (game.cpp) -- 2026-12-15
- **LIVE AIM INTERFACE (F1):** `LiveAimIface()` -- g_aimIface only while (a) the PlayerGeneration() it was stored in
  (`g_aimIfaceGen`, set at both stores in InstallAimTargetHook) is current and (b) the interface still holds our vtable copy
  (`&g_aimVtCopy[1]`) at +0. Else g_aimIface AND `g_aimDescObject` (the ADS AIM BEHAVIOR chooser) are cleared (log "vr aim:
  the aim interface ... forgotten", 20 max). NoRecoilFrame (writes +0x4B0 / +0x170) and AimBehaviorFrame (writes the
  chooser's vtable) take the interface only from it. InstallAimTargetHook (haveGun frames, earlier in IkFrame) re-stores
  the new player's, so the gap is only the frames with no usable gun. AdsAimTrace (reads only) unchanged.
- **RELOAD ACTION ALIVE (F5):** `ReloadActionListed(act)`: -1 not a reload action (vtable), 1 listed in its action manager
  (act +0x38, vtable GRB.exe+48CE330; lists +0x20 / +0x2A and +0x78 / +0x88 / +0x98 with u16 count +0xA, all states), 0 not
  found. Live 12-14 (action watch): the held reload action stays listed from the catch to the seat and leaves one frame
  after it. ManualReloadFrame checks this reload's action (reloadAsked; askReload clears g_mdAction) each frame in kEmpty /
  kHolding: seen listed once and then not (or -1) = gone -> g_mdAction cleared (CAS), `r.actGone`; in kEmpty THE GAME
  DIDN'T RELOAD returns the magazine to the gun at once (log "the game's reload action ended before a seat"); at the seat
  the finish / the timer write only go to a live action (one never seen listed keeps the old vtable-only test), else
  "finish at the seat: ... the seat refills nothing". A kHolding seat after a cancel still refills nothing (no new reload
  is asked -- not done, the game's no-animation reload path is unproven).
- **GUN DROPOUT GRACE + GUN CHANGE CLEANUP (F6):** gunEnt 0 with a reload in progress waits up to 1 s for the same gun
  (nothing of ours written, firing blocked, finish held; logs "the gun left the hand while ..."), then the reset as before.
  The reset now releases `g_reloadSeatPending` itself, and shows the old gun's magazine piece again whenever that gun is
  alive (GunEntityAlive with the item / owner / slot recorded while it was the cached gun) and the piece is still among
  its GunMeshPieces -- not only while the cache still names it; no recorded item = the old rule (cached) + the piece test.
- **FIRE ACTION CHECK (F7):** FIRE READY AT THE PULL repeats the scan's test before each +0x130 write (vtable in
  kFireActionVts, ResolveHandle(+0xD8) == the scanned weapon component or player entity); a failed one is dropped from
  g_fireActions and a rescan asked (at most every 10 s; log "fire action: ... failed its check", 20 max).
- **ROWS ARE FIXED (F8):** CheckFacing no longer sets g_frameColumns (rows, proven live twice); log-only, on foot only (not
  gInVehicle / vehicle::Seated()), again per new player entity, 6 results a session max.
- **No new settings.** To test: normal manual reloads (seat refills, log "finish at the seat: the reload action ... ends
  now"); a vault / climb or a quick sling mid-reload (< 1 s keeps it, longer resets with the magazine back in); a weapon
  swap with the magazine out (old rifle shows its magazine when drawn again); a respawn / fast travel / save load (log
  "aim interface ... forgotten (the player changed)", then recoil still removed once the gun is in hand); a hit reaction
  or dive while the magazine is out (look for "the reload action ... is gone").

### game-2 F1-F10: reload watch / magazine handle / trace stubs / move speeds / scope glass / smoothing (game.cpp) -- 2026-12-15
- **RELOAD ACTION WATCH GATED (F1, ReloadActionFrame):** the whole watch (its log, the full-memory ScanQwords scans, path
  learning, per-frame reads) runs only with "Reload trace (test)" (`ReloadTrace`, built-in default 0). `g_raIds` (the STACK
  CATCH's and SigFindAction's ids) are still stored every frame; `g_raCaught` is dropped while gated. With it on: a weapon
  change = a non-zero component unlike the last non-zero one (was: every switch, FindGun's 0 during +0x3C0 counted), and a
  pull never scans (the stack catch has the action at ~+160 ms). 31 scans / 69 s of full-memory reads per hour gone.
  (2026-12-17: the watch itself is now REMOVED -- ReloadActionFrame only stores `g_raIds`; "Manual reload cleanup" below.)
- **THE GAME'S OWN HANDLE (F2, MagDropFrame / MdRetarget):** MdHandleScanThread (a ~3 s full scan per body for "handle
  objects" whose filter let junk through) and its globals are removed. Mode 2 retargets the drop's bone reference through
  `g_ik.ownerHandle` (= `[gun link+0x18]`, set by IkFrame while the gun is a type-2 attachment to the owner), and only after
  `MdHandleOk`: `[h]` = the owner, `[h+0xC]` < 0, 0 < `[h+8]` < 1e6, not the null handle -- then the game's bone-valid test
  (AE8800) on the new reference, then MdHandleOk again right before InterlockedIncrement(h+8). Any failure = the game's
  own drop from the gun's magazine bone (logged).
- **GUARD ARMED ONLY WHERE IT BLOCKS (F3, SideFlagFrame):** `sidewatch::Watch` only under the VEH's block condition
  (`kBlockAutoShoulder && (kFirstPerson || kHeadBoneView) && FirstPersonFeatures()`), else disarmed (Third Person). Guard
  faults on the page counted (`sidewatch::g_pageHits`), logged every 5 s with "Log frame timing" ("shoulder side watch: N
  guard faults ... armed / disarmed", 2000 lines max). SideFlagFrame reads +0x18DC once a frame (was twice: each read trips
  our own guard). Not done: caching the side from the VEH (a read inside the single-step handler can trip a guard another
  thread re-armed).
- **SMOOTHING CLOCK (F4, HbAdjustAnimation):** dt from NowSeconds (QPC), clamped 0..0.1 s; dt ~0 keeps the smoothed state
  (the reset to raw is only for a bone not yet smoothed). g_hbBoost uses the same dt.
- **MOVE SPEEDS IN THIRD PERSON (F5, AnimRequestFrame):** the animation-input stubs are installed in Third Person too while
  "Custom move speeds" is on (were first person only, so Third Person depended on an earlier first-person profile). The
  ADS-edge logging windows stay first person; every first-person part of the stubs keeps its own FirstPersonFeatures() test.
  Third Person with "Third person head look" off: IkFrame stops early, no stubs, the game's speeds (unchanged).
- **RETIRED DIAGNOSTICS IDLE (F6):** AdsBoneTrace returns while no window is open (its window was retired 2026-12-14 with
  `if (false && ...)`; it still read the whole pose twice a frame under g_ikMutex). GRAPH INPUT DIFF (GdBucket -> GdPush /
  GdFrame) only with the Diagnostics toggle "Log movement starts / stops" (`LogMovementTrace`, default off) and stops for
  good after its 8 logs (`g_gdDumps`).
- **OPTIC RE-CHECKED (F7, ScopeGlassFrame):** the optic's component and slot are cached with node and mesh; before every
  LOD write and the restore, `[gun+0x90][slot]` -> component, `+0x40` -> node, `+0x28` -> mesh are re-read. A break = cache
  and g_opticResId dropped, nothing written / restored (log "not where it was" / "no longer on gun", 20 max), searched again.
- **DRIVER CHECKED (F8):** `g_msDriver` is `std::atomic<uintptr_t>`; MoveSpeedWatch clears it (CAS) the moment it no longer
  matches the input object; `MoveSpeedFrame(obj)` calls the game (GRB.exe+295B480 / +20AA220, now in `MsStatComponent` under
  SEH) only while `MsMatches(drv, obj)` (or g_sigObject). Not done (MISSED 5): MoveSpeedWatch / MoveSpeedFrame still run on
  whichever thread pushes the graph input, with static locals.
- **TRACE STUBS ONLY WHEN USED (F9) + UNTRACE ONLY THE LIVE (MISSED 2):** `ReloadTraceWanted()` = `kReloadTrace ||
  (kManualReload && FirstPersonFeatures() && kMagDropHold != 0)` in ReloadTraceFrame and ReloadTraceOpenTrace. Turned off
  (e.g. first person -> Third Person), `RtUntraceAll(entity, comp)` writes the game's vtable back ONLY into objects
  reachable now: this frame's player entity and weapon component, and each traced gun (`g_rtGuns`, remembered with its item)
  whose item's entity handle (+0xD0) still names it -- the gun, its current components, its item, the item's firing
  component. Others (dead bodies, freed guns, dropped magazines) just lose their label and, if alive, keep the pass-through
  copy. Labels are pruned at every 2 s retrace (objects no longer on a copy of ours; reads only).
- **REFERENCE POSE RETRY (F10, TpRefFromRoot / SeatHeadRotation):** a failed reference-pose read is retried every 0.5 s for
  the same skeleton (was: latched until the owner / bone count changed); failure logged once, success "on a retry".
- **No new settings rows** (reused: ReloadTrace, LogMovementTrace, LogFrameTiming). Not touched: MISSED 1 (seat-pending
  finish hold -- game-1 F6 releases it in the reset), MISSED 4 (dlgcam's fixed 256-slot copy).
- **To test:** manual reloads with Magazine drop 2 -- with the gun's magazine not following the hand, look for "the drop's
  bone moved ... through the player's handle" (or a "dropping from the gun's magazine bone (...)" reason); no "reload action
  scan" / "magazine drop hold: ... places hold" lines and no hitch at spawn / weapon switches; first person -> Third Person
  -> first person (log "reload trace: N objects back ...", "reload trace: off (...)"; reloads still caught after coming
  back); custom move speeds in a Third Person profile started fresh (game launched in it); the "shoulder side watch: N guard
  faults" lines in first person vs Third Person (should stop / be "disarmed"); cover still doesn't swap shoulders in first
  person; profile 3 Root / Hips smoothing (smoother, no pops); scope glass on rifles with optics + gunsmith optic swaps.

### game-3 S4-1..S4-6: head-bone neutral, game frame, reticle candidates, investigation traces, attachments, menu watch (game.cpp) -- 2026-12-15
- **HEAD NEUTRAL FROM THE REFERENCE POSE (S4-1 + the verifier's recenter case, HeadBoneEye):** the eye offset's neutral is
  `g_headBoneRefRot` (the Head bone of the reference pose `[owner+0x1F0]`, root at identity + kRootBaseFacing -- read in the
  same ExactHeadPoint call that sets g_headBoneOwner) at a new skeleton AND at each recenter. Was the live head of the
  skeleton's first read (before IkFrame hooked it: the spawn / get-up animation, 15-68 deg off in the 2026-12-14 log -> eyes
  4-12 cm off until a recenter), and at a recenter last frame's pose already carrying our head edit. Fallback when the
  reference can't be read: the live head, taken again once 2 s into the skeleton. Log "the head's neutral taken (...) from
  the reference pose's Head ... (the live head ..., N deg from it)".
- **GAME FRAME (S4-2; also core SL-3 / MISSED 2):** IkFrame's non-IK systems are functions now: `WorldFrame(entity, owner,
  haveGun)` = weaponwatch::Frame, dlgcam::Frame, the vehicle check (vehicle::Frame, the only gInVehicle writer; moved
  verbatim) and `GunSystemsFrame(entity, haveGun, gun, gunInHands, pos, rot)` = VR aim hooks / UpdateGunAim, AdsAlignFrame,
  the reticle reader, g_scopeMode / g_gameSight, OpticsFrame, FireGate, ScopeGlass, ReloadTrace / ReloadAction, ToggleWatch,
  NvgStateSearch, SideFlag, GunParts, AnimRequest, NoRecoil, AimBehavior, NoSpread, gAimNote (same order; BodySlotsFrame now
  just before them). IkFrame calls them as before (same lock); `GameFrame()` (HudScaleFrame -> stereo FrameUpdate, every
  frame, game thread) runs them itself, under g_ikMutex, when IkFrame didn't reach them the frame before (`g_sysFrame /
  g_sysIkFrame / g_sysFallbackFrame`, `SystemsHere()`): Third Person with head look off (incl. the temporary profile 0 of
  conversations / cutscenes), every body feature off, stereo down -- while the player camera is up and no back menu. Never
  twice in a frame; one frame without at a switch. No pose read there: gunInHands = false (no VR aim gun frame, no optic
  window). Log "game frame: the game systems ... run from the pose read / from the frame update / paused". Note: game-2 F5's
  "Third Person with head look off: no stubs" no longer holds -- AnimRequestFrame now runs there too (custom move speeds).
  Not done (MISSED 1): the systems still run inside g_ikMutex in IkFrame -- measure with perf::kPoseEdits before moving them out.
- **RETICLE CANDIDATES (S4-3 + MISSED 2 / 4):** no COM call on a view pointer read from game memory any more. The RETICLE
  REGISTRY keeps every hashed, non-known reticle-shaped view held as a candidate (`g_heldCand`: view, hash; own budget 32 MB
  / 1024) for as long as the game holds it (every 5 s: AddRef + Release through our reference, count 1 = the game let go ->
  released; also released when the cache holds the same view). FindReticles collects pointers only (no TextureDesc), every
  read through a PageCache (no guard / no-access page touched). The worker keeps only views `HeldReticleView` (pointer
  compare against the cache, its queue, the registry queue and the candidates) matches; the game thread re-checks each
  frame, promotes a found candidate into the cache (`PromoteCandidate`, a "discovered" reticle as before) and publishes ONLY
  cache views (held for the session): learnt -> CacheFind(hash), "the only one" -> CacheFind(its hash). The list is cleared
  on gun / sight / scope mode / optic change (`g_retGen` drops a search started before it); no gun -> `ReticleReaderFrame(0,
  ...)` publishes 0. Periodic search (5 s) only for 60 s after a change and not once the learnt reticle is cached.
  SaveLearnt writes bpvr_reticles.txt on a worker (newest text wins).
- **INVESTIGATION TRACES (S4-4):** new Diagnostics toggle `LogInvestigationTraces` ("Log body / ADS / shot / gun traces",
  `settings::kInvestigationTraces`, default 0) gates AfterUsCheck, ChestWatch (both call sites), ChestLeakWatch,
  BodyCameraTiming, ShotMotionCapture (+ ADS aim / pos / root / torso), AdsWatchFrame, CameraChestWatch (its 120-line cap now
  before g_ikMutex), WHO POSES THE GUN (InstallGunMagHook) and the ATTACHMENT STATES dump (+ a 30-dump cap). (2026-12-17:
  WHO POSES THE GUN is now REMOVED, "Manual reload cleanup" below; the toggle keeps the others.)
- **ATTACHMENTS / KEYS ONLY ON CHANGE (S4-5):** AttachApply returns at once unless kAttachMove, some socket has an offset /
  turn for this gun, or a socket still holds our write (the verifier's exact condition). GunSkeletonKey cached in
  GunSystemsFrame until g_gunHashes / g_gunParents change. The by-name hand bone and gIkHandNote rebuilt only when the
  owner / bone count / chain changes.
- **MENU WATCH BACK-OFF (S4-6, MenuWatchThread):** the global (ManagerFromGlobal) is checked every 0.25 s while there is no
  manager; ScanForManager only once a local player was seen (PlayerGeneration() > 0) and the global failed 5 s, then 10, 20 ...
  160 s apart, 8 scans at most per missing spell (log "scanning memory for it (n of 8)").
- **To test:** profile 3 load / respawn: eyes in the right place from the first second (no recenter needed), recenter
  changes nothing visible; Third Person with "Head and neck follow the headset" off: board / leave a vehicle ("vehicle: in a
  vehicle" lines), a conversation (dialogue camera moves), "game frame: ... run from the frame update" in the log; first
  person scopes: the game reticle still shows on learnt optics and on a new optic after one ADS, after gunsmith / weapon
  swaps; registry log "candidates: N held"; no "who poses the gun" / "attachments:" / "ads pos" lines unless the new toggle
  is on; boot: no "scanning memory" lines before the world.

### Integration of the 2026-12-15 review fixes (build check)
- Full `build.ps1` clean (no errors, no warnings) before and after the items below.
- **DASH-1 follow-up (vr_runtime.cpp RunSession):** the stereo branch takes `dashboard::OverlayMutex()` only while
  `screen.shown` (HideScreen did nothing once hidden, but the lock was taken every headset frame against the tab's upload).
  `screen` is local to the worker thread, so the read needs no lock.
- **Cross-file declarations moved into headers:** `bpvr::LogFlushForCrash()` into log.h (was declared in crashlog.cpp),
  `bpvr::vehicle::StateCurrent()` into vehicle.h (was declared in hooks.cpp).
- **default_settings.h:** the dead `SaveThermalShaders=1` line removed (NVG-1 moved the toggle to `SaveThermalShaderFiles`;
  the old key was ignored).
- Note: game-3's GameFrame runs WorldFrame (vehicle::Frame included) when IkFrame doesn't, so the core slice's SL-3 caveat
  "vehicle::Frame only runs from IkFrame" no longer holds while the player camera is up; and game-2 F5's "no stubs in Third
  Person with head look off" is superseded (AnimRequestFrame runs from GameFrame there).

### Follow-up to the review fixes' own review (2026-12-15)
- Head class: an ACCESSORY needs positive evidence -- gear-dominant, or face <= 0.2 with gear bones or mostly HAT BONES
  (Skel::hat: 'other head' bones in the Neck's subtree outside the Head's, 365-372). Head + Head-helper pieces with few
  face bones (hair, ponytails, rigid glasses) are UNSURE, so "Unsure pieces" / "This piece" decide them.
- Added-pieces NVG rule: needs the NVG's own layer (Info::nvgLayer: gear bones with type low byte 0x08), not 0109/010A.
- Mesh hide prune: a component still in this frame's list whose resource id changed gets our 0x04 cleared before it is forgotten.
- Head reference pose read retried every 0.5 s while it failed; HeadBoneEye re-takes the neutral once it succeeds.
- GameFrame falls back only after IkFrame missed 3 frames (one failed pose read no longer drops ADS-from-alignment / optic).
- MeshHideAfterSetup (game.h) runs the hide again right after SetupLocked succeeds: no head on the first stereo frame.
- crashlog: bpvr.log flushed (at most every 50 ms) also for faults at a seen rip and past the entry cap (never for our
  own guarded reads). log.cpp: bpvr.log becomes bpvr_prev.log only when >= 256 KB.
- The "Refresh terrain tiles" byte (GRB.exe+5A4F6F1) is in .arch = the game's read-write data section (flags C0000020),
  not code; .xcode (read-only) holds the vtables.
- (verifier's corrections) The crash-time flush is rate-limited to once a second, not 50 ms. bpvr.log also becomes
  bpvr_prev.log when the last session left anything in bpvr_crash.log (read in OpenLog, before crashlog::Install empties
  it), so an early crash's short log survives. Known gap left: a hidden piece whose component briefly drops out of the
  list while a new resource streams in is forgotten with our bit still set (the game's own ADS exit clears it).

## Batch 2 (2026-12-15)

### Real crouch -> the game's crouch (First Person Head Bone + Head bone IK; untested)

Plan: scratchpad inv2/crouch.txt section 2, with the review's corrections C1-C11 (verify1.txt). Fixes the double crouch
(the IK's hips dropping under the game's own 35-46 cm crouch: eyes 0.74 m).

- **Stance**: anim graph int `0x8ACFFE95` (0 stand, 1 crouch, 2 prone). `RealCrouchGaitFrame(obj)` reads it each frame in
  the aim-offset push (SigHit, after MoveTraceFrame) through the ORIGINAL read slot `g_sigOrigCell[3]` on the hooked
  input object. It checks `obj == g_sigObject` and runs in `__try` (`realcrouch::StanceRead`).
  - C1: never `GRB.exe+AE00D0` on obj. That function takes the component+0x110 holder; obj is `[component+0x110]`, with
    our table copy.
- **Tap**: B for at least 120 ms AND at least 2 XInput polls, never longer than 250 ms (the prone hold is about 430 ms or
  less).
  - It is ORed in `hooks.cpp AddVrPad` after SlotPadButtons. B there is always the game's B (the mirror swap happens
    earlier, in vr_input). Not in a vehicle or the drone.
  - `game::RealCrouchPress()` counts the polls that carried it (C6).
  - At press time a menu page (`MenuPageId() != 0`, and -1 counts as a menu), `gSceneView` or `gTemporaryProfile` drops
    the tap, or ends it if it already started (C7).
  - `game::NoteUserCrouchButton()` records your own B before ours is added.
- **Decision** (`RealCrouchIk`, in HeadBoneIk right after H0, under g_ikMutex; the shared state is atomics, C11).
  - You are DOWN when the headset pivot (d.z) is `RealCrouchDownCm` below the standing eye height for `RealCrouchHoldMs`.
    You are UP again above `RealCrouchUpCm`, which is clamped to at least 5 cm less than the down line.
  - A tap needs all of these:
    - the stance is fresh, is 0 or 1, and differs from you;
    - not stopped, not paused, no manual override;
    - this stance's last tap was not refused;
    - our last tap was at least 1.5 s ago, and your B has been up for at least 0.3 s;
    - on foot, not in a vehicle or the drone;
    - speed level (`g_ghGame[3]`) is not 3 (sprint);
    - not in cover (`coverblock::g_inCover`);
    - no special move;
    - only action classes `4845940` / `4A39150` are running (C5; `actionwatch::g_otherClass` / `g_readTick`, set in
      actionwatch::Frame);
    - no menu page, no scene or conversation;
    - the hand-off is below 2;
    - for a crouch tap, the standing head has been learnt.
  - A stance change after your own B sets a manual override (no taps until you next cross a line).
  - A refused tap is never repeated until you next cross a line (C6). A tap is refused when polls carried it but the
    stance had not moved 850 ms after its start. If the stance can't be read at that point, the tap is treated the same
    way. Three refusals in a row pause the taps for 30 s.
  - Hold mode (C10): stance 0 -> 1 -> 0 within 0.6 s of our crouch tap, without your B, stops the feature until the
    setting is turned off and on again.
- **Standing head Hs**: the animated Head's z, run through a 3 s EMA. It samples only while the game stands, on foot, not
  sprinting, not in cover, no special move, w = 0. Ready after 1 s of samples. Reset only for a new animation owner (C3:
  a bone-count change from NVGs does not reset it). While w > 0 and Hs is not ready, liveDrop is frozen.
- **Offset**: `d.z += w * liveDrop`, where `liveDrop = clamp(Hs - H0.z, 0, 0.8)`. The head target becomes Hs + your
  real dz.
  - Latch L is set when you are DOWN with stance 1, or when our crouch tap is less than 0.6 s old.
  - L clears when the stance is 0 with liveDrop under 3 cm, on prone, or when an offset gate fails (C2: off foot, a
    special move, a scene or conversation, the setting). A held-back tap never clears it.
  - While the stance is stale, w is held.
  - w eases toward L over 0.15 s plus 1 s per metre of liveDrop.
- **IK**:
  - The hip clamp's lower bound is `-riseCap`. riseCap = w x `RealCrouchRiseCm`, limited per leg so that hip joint to
    foot is at most 0.97 (thigh + shin).
  - The hips step runs on `drop != 0`, the legs step on `fabs(drop) > 0.0005`.
  - Step 3b: the Head's local position is lifted up only (C4), by `clamp(T.z - head.z, 0, w x RealCrouchStretchCm)`.
  - With w = 0 the IK is exactly what it was before.
- **Settings** (Body column, group "Head bone IK", per profile, shown in P3 only). Rows 2-6 are hidden while RealCrouch
  is off; that check comes before the head-bone rows' own `return true` (C9).
  - `RealCrouch` "Real crouch crouches the game", default 1. Its note is the live status (`gRealCrouchNote`). It needs a
    standing eye height above 0.
  - `RealCrouchDownCm` 30.
  - `RealCrouchUpCm` 18.
  - `RealCrouchHoldMs` 150.
  - `RealCrouchRiseCm` 10.
  - `RealCrouchStretchCm` 20.
  - Diagnostics: `LogRealCrouch` "Log real crouch (per frame)", default 0.
  - default_settings.h: P0-P3 keys added.
- **Log lines**:
  - `real crouch: stance read 0x8ACFFE95 = N (input object ..., the graph's original read slot GRB.exe+X)`
  - `real crouch: ON -- ...`, or `OFF: no standing eye height ...`
  - `real crouch: standing head learnt X cm (N samples)`
  - `real crouch: head -38 cm -> DOWN (crouch below 30 / stand above 18); gait 0 -> B tap #N (standing head ...)`
  - `real crouch: gait 0 -> 1 (our tap | your B | the game's own, N ms after our tap #N)`
  - `real crouch: tap held back: sprint | cover | special move | action GRB.exe+X | manager not found | menu | scene |
    your B | vehicle / drone | prone | not learnt | hand-off | manual override (your B) | the last tap was refused | paused
    ... | the game's crouch is hold-to-crouch ...`
  - `real crouch: tap #N didn't take (...) -- not repeated until you cross a line again | 3 in a row: taps PAUSED 30 s`
  - `real crouch: tap #N not delivered (...)`
  - `real crouch: STOPPED -- ... HOLD ...`
  - `real crouch: offset ON | off (...)`
  - Every 2 s while w > 0: `real crouch: w ...; standing head ..., animated ... (game drop ...), real ... -> target ...;
    hips ... (rise cap ...), head lift ..., miss ... cm`
  - With LogRealCrouch on, for 2 s after each tap or stance change: `real crouch frame: ...`
  - The event lines are capped at 2000, held-back at 300, the 2 s line at 3000, frame lines at 20000.

### Grip slots: game input actions, rear hip slots, primary stowed on the stomach (2026-12-15; untested)
Plans: scratchpad inv2/actions.txt, slots.txt, with verify2.txt's corrections. Files: settings.h / .cpp, default_settings.h,
game.cpp / .h, slotview.h / .cpp, hooks.cpp.

- **Game input actions on the grip slots** (game.cpp SLOT GAME ACTIONS, `SlotActionsFrame`):
  - The action list keeps 0-14 (the pad buttons, unchanged) and appends: 15 Weapon primary 0x3E, 16 Weapon sidearm 0x3F,
    17 Weapon secondary 0x40, 18 Swap weapon (game's delay) 0x3B, 19 Sidearm toggle 0x41, 20 Next weapon 0x3C,
    21 Previous weapon 0x3D, 22 Holster 0x53, 23-31 Item 1-9 = 0x1E0-0x1E8, 32 Cycle items 0x44, 33 Cycle items (d-pad left)
    0x42, 34 Cycle vision 0x43, 35 Toggle HUD 0x17C, 36 Custom game action id. Append only: the saved value is the index.
    A later mod action ("Swap headgear") goes at 37. Tables: `kSlotActionNames / kSlotActionMask / kSlotActionGameId`,
    each checked against `kSlotActionCount` (37) by a static_assert.
  - The queue: `GRB.exe+1248270(mgr, id, -2)`, where mgr = `[GRB.exe+5A67238]`.
    - Checked first: vtable `GRB.exe+46BAA80`; byte mgr+8 != 0 (its update `GRB.exe+12338E0` runs); id < 0x2A0; the pending
      count u16 mgr+0x6E6 < 64; the pending list (+0x6DC) readable.
    - The call sits in `CallQueueGameAction`, a `__try` function of its own. A fault sets `g_slotActionsOff`: the slot game
      actions are off for the session, and the pad actions keep working.
  - Threads:
    - `BodySlotsFrame` (IkFrame, g_ikMutex) hands each press edge's id to `g_slotTap[side]`, and a held custom id to
      `g_slotHold[side]` (honoured while stamped within 250 ms).
    - `SlotActionsFrame` runs at the end of `GameFrame` (FrameUpdate, game thread), outside g_ikMutex. Stereo's g_stateMutex
      is held there; that is safe because the game's +0x6E8 sections make no callouts.
    - It is skipped in a FrameUpdate that the Present fallback drives. hooks.cpp `OnPresent` brackets `stereo::OnPresent`
      with `game::SetInPresent(true/false)` (a thread_local), because Present and the frame callback run on the same thread
      (13532).
  - Gun-hand rule: `SlotResolve(s, p, side)` skips a slot whose action is a weapon id (0x3B-0x41, 0x53;
    `settings::GunHandGameId`) for the hand that isn't `s.weaponSide`. The off hand's reload misses into a stomach box no
    longer swap weapons. Items, the HUD toggle and the custom id answer either hand. The callers are BodySlotsFrame (side),
    the hover (side) and ManualReloadFrame's pouch test (`off`).
  - Re-queue: only the direct selects 0x3E / 0x3F / 0x40, and only while the game's update took the id (pending 0) but
    nothing asked for it.
    - It stops when the game asked, or when the current weapon item (weapon component +0x1B0) changes.
    - At most 6 tries; after 12 frames still pending it is given up.
    - No other id is ever queued twice.
  - Gate: the same as the pad actions (wherever BodySlotsFrame runs). Third Person is logged once.
  - Custom rows (per slot): `Slot<n>GameId` "Game action id" (Int 0..671, outer step 16; its note shows the hex) and
    `Slot<n>GameHold` "Hold while gripped" (queued every frame while the grip holds the slot).
    - Shown only for the selected slot with its action at "Custom game action id"; never for the pouch.
    - EntryVisible now parses the slot number with `atoi` (the old one-digit parse read "Slot10" as slot 1).
  - Defaults (settings.h and default_settings.h's Slot<n>Action lines; the user's own ini still overrides them):
    Slot0/1 stomachs 15, Slot6/7 shoulders 17, Slot4/5 hips 16, Slot3 right chest 23 (Item 1), Slot2 left chest 24 (Item 2),
    rear hips 0.
  - Diagnostics button `WriteInputBindings` "Write input bindings (bpvr_input_bindings.txt)".
    - Walks the pushed layers (mgr+0x718, count +0x722) and every registered context (mgr+0x724, count +0x72E; 12-byte
      records).
    - For each context: id, vtable and blocker. For each action: the id, whether it was asked / on this frame, and each
      binding object (+0x14 device, +0x80 swap, +0x90 -> inputs at +0x50 / +0x5A), with each input's device and its u32
      codes (+0x38 / +0x42) and alternative codes (+0x44 / +0x4E). Also mgr+0x630.
    - Collected on the game thread, written by a detached thread.
- **Rear hip slots** (settings.h):
  - `kSlotCount` 11; 9 "Left hip rear" {-15, -19, -6}, 10 "Right hip rear" {15, -19, -6}. Size {16, 16, 22}, priority 4,
    action None. No overlap with the front hips.
  - `kSlotBone` (enum SlotBone) replaced game.cpp's 9-entry anchor list and the `(i == 4 || i == 5)` frame choice: kOnHips
    takes the hips' frame, every other bone the chest's.
  - Every per-slot table is sized by its initializer, with a static_assert against kSlotCount.
  - `kSlotEditNames`: the gun's boxes are now 11 and 12. Rows: `BPVR_SLOT_ROWS(9)` and `BPVR_SLOT_ROWS(10)`.
  - `slotview::kBoxes` is 18.
  - The overlay budget:
    - A slot of priority 0 is never valid, so no overlays are made for it.
    - With "Show grip slots" off, slotview's thread destroys every face overlay it made (`DestroyAll`); they are made again
      when the view comes back on.
- **Primary stowed on the stomach** (game.cpp STOWED PRIMARY):
  - The bone: hash `0x48674E6D` (bone 509, or 517 with NVGs), found by hash at the skeleton build. The secondary's
    `0x776266E1` is logged and left alone.
  - Written at point 6, in the BODY SLOTS block after the slot centres. Target = Spine1 + chestQ * offset (the stomach
    slots' bone and frame); rotation = chestQ * QEuler(pitch, m*yaw, m*roll), with m = -1 while `gWeaponHand == 0`. The
    right offset is negated the same way.
  - It saves the game's local on the first write since the last put-back. It is mirrored into [owner+0x200] like the gun's
    bone (`stowDriven`), and `RestoreStowBone` (called from `RestoreGunBone`) puts the local back at the frame callback if
    our write is still there.
  - Conditions: the setting on, `FirstPersonFeatures()`, hand-off < 2, not `gInVehicle` / `vehicle::Seated()`, and the live
    skeleton record's hash ([pose+0x240]+0x70 + 16*b + 12) still 0x48674E6D.
  - Axes: in the gun's own frame the barrel is +Y and the top +Z (bpvr_gun_bones.txt: wb-Muzzle y ~0.76 m, pistol grip
    z -0.12; the root is the rear). The link's local rotation has been identity, so the stow bone's +Y is the barrel; the
    first slung primary's link is dumped to confirm this.
  - Defaults: right 22, forward 20, up 20 cm; pitch -45, yaw 90, roll 0. The stock sits up at the right chest, the barrel
    runs down-left at 45 deg, the right side (ejection port) faces out and the magazine points toward the right hip.
  - Rows (group "Stowed primary", Weapons column, global): `StowPrimaryFront` "Primary on the stomach" (default on;
    its note is the live state), then `StowPrimaryRightCm` / `ForwardCm` / `UpCm` and `StowPrimaryPitch` / `Yaw` / `Roll`,
    shown only while the toggle is on. No default_settings.h keys.
- **Log lines**:
  - `body slots: right hand took Right stomach (Weapon primary) -> game action 0x03E` (200).
  - `body slots: left hand skipped Right stomach (Weapon primary: the gun hand's) -> took ...` (50).
  - `body slots: boxes placed (11 slots; anchors ...)` or `NOT placed: an anchor bone is missing` (20).
  - `slot actions: Right stomach (right hand) -> game action 0x03E (Weapon primary) queued (manager ..., pending 1)`, or
    `NOT queued: <why>` (400).
  - `slot actions: 0x03E frame N after the queue: result R, asked A, pending P` for frames 1-3 (900). Expect result 1,
    asked 1, pending 0. In a menu, expect asked 0 or "NOT queued: the manager isn't updating".
  - `slot actions: current weapon item A -> B (x.x s after 0x03E Weapon primary)`, within 2.5 s of a weapon id (300).
  - `slot actions: 0x03E Weapon primary MISSED (...) -- queued again (try k of 6)`, `... given up`, or
    `no answer in 12 frames` (300).
  - `slot actions: ... held: queued every frame ...` and `... released ... after N queued frames` (300).
  - `slot actions: the game's queue GRB.exe+1248270 faulted ...` (3). Present fallback: `slot actions: FrameUpdate driven
    from Present ...` (once). Third Person: once.
  - `input bindings: collected N contexts (M pushed), K actions ...`, then `input bindings: bpvr_input_bindings.txt
    written (...)`.
  - `body slots view: N face overlays made (...)` and `body slots view: off -- N face overlays destroyed (...)` (40 each).
  - `stomach stow: stow bones 509 (48674E6D, ...) / 510 (776266E1, ...), parent 508 / 508; 588 bones` at each skeleton
    build (40).
  - `stomach stow: on: bone 509 at the stomach` / `off` / `Third Person: masked` / `hand-off Everything` /
    `in a vehicle` / ... on each change (60).
  - `stomach stow: the slung primary is gun ... link ... on bone 509 (ours 509), node ..., 0.000 m from our bone now`,
    plus the link's qword dump (10).
  - Every 10 s while writing: `stomach stow: wrote N frames, ours at the callback M (put back M); slung primary ... node
    0.000 m from its bone (avg of K ...)`. Expect ~0.000; a large value means the engine doesn't place slung guns from our
    bone.

### Static secondary grip for gunstock users (2026-12-15; untested)

Plan: scratchpad inv2/static.txt section 2, with verify3.txt corrections C1-C8. C9 is left alone: the pistol two-hand
threshold is unchanged and only logged once as a known issue. User: "every muzzle should point at the same position for any
gun with that setting"; moving the off hand's IK away from its controller is allowed. Mod-side math only: no new game calls,
no new writes beyond the existing gun-bone and arm-bone writes at point 6.

- **Idea**: a one-time calibration in the WEAPON CONTROLLER's frame (x right, y forward, z up; stored for the right hand).
  The gun's BORE is the shot line: wb-Muzzle (0x65EF2F27) x/z along the gun's +Y, the same line UpdateGunAim feeds to the
  shot provider, the aim ray and the optics. That bore is placed on a line fixed to the controllers. The per-gun GunRot is
  ignored. GunOffset is kept as a parallel shift (the default 0 / 0.5 / 0 leaves the line unchanged). The off hand's IK
  stays on the gun's wb-HandLeft.
- **Controller data** (`IkHand::ctrlPos / ctrlRot / ctrlValid`, IkFrame hands loop): the controller's origin
  (`cpos - crot * WristInController`) and `crot` (no hand settings), in the character frame. `RebaseHandTargets` shifts
  ctrlPos with pos.
- **Game thread** (IkFrame gun block, g_ikMutex held):
  - `StaticGripFrame`, called after the weapon's profile is put in (SetActiveWeapon) and before the grab test:
    - It snapshots the rows into IkShared in metres: `sgB` (bore point), `sgQ` (QEuler of pitch/yaw/roll), `sgS` (off
      controller), `sgAimFrom`, `sgOneHand`, `sgSlip`. With the gun in the left hand they are mirrored: x -> -x, and q
      (x, y, z, w) -> (x, -y, -z, w).
    - It reads wb-Muzzle only when the feature is wanted or a calibration is running.
    - Gate (`staticOn`): (the weapon's `StaticGrip`, or `StaticGripAll` and not a pistol) and calibrated (|Sec| >= 10 cm)
      and `FirstPersonFeatures()` and Arm IK and the gun drive and the grip / muzzle bones and the weapon controller
      tracked and `!vehicle::HandOnControls(gun hand)` (C5).
      - Pistol test (C8): `gunHandLeftValid` and `HL.y - HR.y < 10 cm`. Both bones are the _SYM ones with the gun in the
        left hand, as IkFrame reads them.
      - Arm IK is an extra gate of mine: without it the hand isn't at the controller, so the gun would leave the hand.
    - While on, it moves the secondary grip box: centre `Pc + Rc * grab` (the off hand's calibrated GRAB point, C2), turned
      `Rc * sgQ`, the per-weapon box size. This runs after the existing box write (C1).
  - `StaticGripAfter`, called after `gunOffPos` is set: the calibration capture, the shot-line check and the 5 s line.
  - `g_heldWeaponKey`: the weapon key given to SetActiveWeapon, for the logs.
- **Hook** (`ApplyPoseEdits` point 6, after the arm IK):
  - `twoHand` is now computed before the root (C1).
  - `StaticGripRoot`:
    - R0 = Rc * sgQ, B = Pc + Rc * sgB, d0 = R0 * Y.
    - Line mode (two-handed, "Both hands"): v = S - B, D = |v|, and r = the calibrated off controller's distance off the
      bore. d = cos(th) u - sin(th) w, with th = asin(r / D), u = v / D, w = Rc * oc less its u part.
    - The line needs D > max(1.25 r, 15 cm), S ahead of B now and at the calibration, and |rNow - r| < the slip allowed.
      Otherwise that frame uses the weapon controller alone.
    - The line's turn is kept in the gun's frame (R = R0 * turn) and faded in or out over 150 ms.
    - root = R with the bore station (wb-Muzzle x / z at wb-HandRight's y, less gunOffPos) at B. Any non-finite result
      falls back to the old path.
  - `StaticGripBlend`: the static share `sgW`, 150 ms, blends position AND rotation (C4). On a fade-out it blends from the
    last static root. A gap over 250 ms snaps.
  - The old two-hand QFromTo turn runs only while `sgW < 1` (C1).
  - Weapon hand back on the gun (C3): the weapon arm is re-solved onto A' = root * inv(adj) * G (blended from A while
    `sgW < 1`).
    - Skipped when HANDS ON THE GUN has the animation's grip for that hand: it places the hand on the gun itself.
    - If ArmIk's reach clamp leaves the hand short by more than 5 mm, the gun is moved (not turned) into the hand. The gun
      bone's parent is re-read before its local is written.
  - Comment fix (C6): the line has no "no first-order leak". The weapon controller's rotation noise reaches it through B
    and o, at a gain of about (|sgB| + r) / D.
- **Calibration** (button, 30 s window, `FirstPersonFeatures()` only, C8):
  - It captures once the two-handed grip has held 2 s and the weapon controller has stayed within 1 cm / 2 deg for 0.5 s.
    It uses the gun as currently placed (`s.gunRoot`, any mode).
  - B = Pg + Rg * (station - gunOffPos). It stores b = Rc^-1 (B - Pc), Q = Rc^-1 Rg, S = Rc^-1 (So - Pc), and the off
    grab point, mirrored to the right hand's convention.
  - Euler angles: pitch = asin(f.z), yaw = atan2(-f.x, f.y), roll = atan2(-(QX).z, (QZ).z). The round-trip error is logged.
  - It writes the rows (clamps are logged), then calls `settings::SaveNow()`.
- **Settings** (Weapons column):
  - `StaticGrip` "Static secondary grip (gunstock)": group "Weapon profile", so per weapon; default 0; its note is the live
    state.
  - Group "Static grip" (global, not per profile or weapon):
    - `StaticGripAll` "Static grip on every gun", 0.
    - Button `StaticGripCalibrate` "Calibrate from this gun (hold it two-handed on the stock)"; its note is the
      calibration status.
    - `StaticGripAimFrom` "Two-handed aim from": Choice {Both hands (line), Weapon hand only (rigid stock)}, 0.
    - `StaticGripOneHand` "Calibrated aim one-handed too", 1.
    - `StaticGripSlipCm`, 5 (1..20).
    - `StaticGripPitch` / `Yaw` / `Roll`: deg, +-180 (C8).
    - `StaticGripRight` / `Forward` / `Up`: the bore point, cm, +-60.
    - `StaticGripSecRight` / `SecForward` / `SecUp`: the off controller, cm, +-100.
    - `StaticGripGrabRight` / `GrabForward` / `GrabUp`: the grip box centre, cm, +-100.
    - All default 0, so the feature is inert until calibrated.
    - Visibility: the tuning rows show once calibrated or with either toggle on. No default_settings.h keys.
- **Log lines**:
  - `static grip: calibration armed for 30 s -- hold the gun two-handed on the stock and keep still (weapon X, right hand)`.
  - Calibration ends with one of:
    - `static grip: calibrated from weapon X (right hand): bore point x y z cm, pitch/yaw/roll p y r deg, off controller
      x y z cm, off grab point x y z cm (r R, D D cm; Euler round trip 0.000 deg)`. A `-- CLAMPED ...` suffix means a
      bad hold.
    - `... TIMED OUT ...`.
    - `... NOT armed -- Third Person`.
  - `static grip: weapon X ON (two-handed: the line from both hands; right hand)` or `... off (<why>)`, on each change
    (100).
  - 1.5 s after a weapon change or turning on: `static grip: weapon X shot line dir dx dy dz through x y z cm (the weapon
    controller's frame, right hand), A deg / C cm from the calibration (now: line)` (60). Pass with the stock still: under
    0.2 deg and under 0.5 cm. A GunOffset up/right shows here as cm (the cheek weld).
  - Every 5 s while on: `static grip: N frames line, M weapon-hand-only (slip a, short D b), K one-handed; line vs
    weapon-hand ray avg .. max .. deg; D ..-.. cm; r now .. (cal ..) cm; jitter rms .. deg line / .. deg weapon hand; the
    weapon hand short of the gun's grip F frames (up to .. cm ...)` (300). The jitter is the frame-to-frame turn: with
    the stock still, that is the noise.
  - Once: `two-handed grip: KNOWN ISSUE (left as it is) -- weapon X looks like a pistol (wb-HandLeft .. cm ahead of the
    grip) but its span .. cm is over the 12 cm pistol rule ...` (static.txt F4: pistols aren't exempt from the off-hand
    turn. Changing the threshold is the user's decision.)

### Mesh hide test: extra flag bits on the hidden head (eyes; 2026-12-15; diagnostic, untested)

- **Why**: the eyes (piece 165C84C88F5, flags 0xE1) are still seen with the head hidden. Our hide bit `+0x58 0x04` only
  takes a piece out of the main draw lists. The walker GRB.exe+4AE630 skips a piece only on bit **0x02**. These lists ignore
  0x04:
  - the shadow cascades (4..7)*0x478, which need piece bit **0x80**;
  - the "set 2" pass lists, which need bit **0x40**;
  - the +0x6B40 and +0x78A8 lists, which no piece bit gates.
  (glass_writers.txt 434-450, caller FUN_7ff61796d1c0 only; verify3 eyes 2/3.)
- **Setting** (Diagnostics, Technical column, so one value for every profile): `MeshHideTest` "Hidden head: extra flag
  test", Choice, default 0:
  - 0 Off;
  - 1 "Also set 0x02 (no pass)";
  - 2 "Also clear 0x40 (set 2)";
  - 3 "Also clear 0x80 (shadows)".
  `settings::kMeshHideTest` / `kMeshHideTestNames`; no default_settings.h key.
- **Code**: game.cpp `meshhide` (`Test`, `g_test`, `TestRestore`, `TestRestoreAll`; `ReleaseAll`, `MeshHideStep`):
  - **Which pieces**: only head-path pieces the hide wants hidden this frame (`p.headPath && want`, the blink included).
    Never `gNvgForceHide && p.inNvgSet` (NVG part learning).
  - **Gate**: the same as the head hide itself, `userSet || FirstPersonFeatures()`.
  - **Tracking**: kept apart from `g_ours`, because a piece the game had hidden itself is never in g_ours. Per piece, the
    bits WE set (0x02, only if it was clear) and the bits WE cleared (0x40 / 0x80, only if they were set).
  - **Restore**: exactly those bits go back when:
    - the mode changes (then the new mode applies in the same frame);
    - the piece is no longer hidden (each blink too);
    - stereo goes off (`ReleaseAll`);
    - a new player entity shows up. Only components in that frame's validated list are written; the old ones are forgotten
      unwritten.
  - **Another resource on a live component**: only our 0x02 is cleared; 0x40 / 0x80 are never written there.
  - The mesh list (bpvr_meshes.txt) shows the mode and, per piece, `mesh hide test (mode N): we set XX, cleared XX`.
- **Log** (80 lines a session):
  - `mesh hide test: mode A (name) -> B (name)`. A ` -- held off: Third Person` suffix means the gate is closed.
  - `mesh hide test: mode N on M pieces; eyes 165C84C88F5 flags XXXX -> YYYY (head setting H; K piece(s) tracked)`, or
    `... eyes 165C84C88F5 not on the player ...`. Logged at each change of M; the blinking piece is not counted.
    Expected for the eyes (0xE1 plus our 0x04 = 0xE5): mode 1 `00E5 -> 00E7`, mode 2 `00E5 -> 00A5`, mode 3
    `00E5 -> 0065`.
  - `mesh hide test: <why> -- the test bits of N piece(s) put back (W written ...)`.
- **Reading the result** (verify3 eyes 3):
  - Mode 1 removes the eyes but modes 2 and 3 don't: the culprit is +0x6B40 or +0x78A8, and only "no shadow" (0x02)
    works.
  - Mode 2 removes them: it is a set-2 pass. Mode 3 removes them: the shadow lists.
  - The follow-up row `MeshHeadShadow` needs index 0 = "as now (0x04 only)" as its default, head-path pieces only, and a
    deliberate per-profile decision (verify3 eyes 6).

### Headgear trace: phase A of the headgear swap (2026-12-15; diagnostic, untested)

- **Why**: the game applies a headgear change only when the back menu (page 0xF) closes. In bpvr.log 20314-20461, 7 pieces
  and the 588 -> 596 bones arrive 85-95 ms after the close, on the same entity. The apply call and the place the worn
  headgear is stored are unknown, so the swap action waits for this trace. There is no swap action yet.
- **Setting** (Diagnostics): `HeadgearTrace` "Headgear trace (log)", Toggle, default 0 (`settings::kHeadgearTrace`; no
  default_settings.h key).
- **Code**: game.cpp `namespace hgtrace` (`Step`, `Pass`, `TraceOne`, `Untrace`, `TakeSnap`, `Diff`, `OpenWindow` /
  `WindowEnd`), called every frame from `HudScaleFrame` right after `MeshHideStep`. That is the game thread under stereo's
  state lock, never under g_ikMutex. No game function is called. Off costs one setting read.
  - **Tracing**: the RELOAD TRACE stubs (`RtTrace`), once a second. Each object is traced only 3 s after it first shows in
    the list, so the mod's own vtable hooks get there first; they refuse an object that is already on a copy.
  - **Never traced**:
    - the animation component `[[entity+0xA8]+0x10]` (pose edits `g_compHook`);
    - the clip component (vtable GRB.exe+4646950, `g_clipHook`);
    - the hooks' own objects (`g_compHookObject` / `g_graphHookObject`);
    - anything on another hook's copy (RtTrace's own rule).
  - **Labels**: `player entity`, `player component [i] (GRB.exe+VT)`, `player mesh piece [i] (id X)`. Mesh labels are
    refreshed each pass; existing labels such as the reload trace's `weapon component` are kept.
  - **RtTrace** now returns 1 traced / 0 left alone / -1 not traced (no slots, or the budget `kRtMaxThunks` 30000 /
    `kRtMaxVts` 256 is out). It takes `quiet`. The reload trace's calls and lines are unchanged.
  - **RtSlotHit** accepts either window:
    - The reload window works exactly as before: hits, STACK CATCH, `kReloadTrace`, the 1.5 s per-slot filter, 200
      lines.
    - The headgear window has its own `g_hgWinAt` / `g_hgWinMs` / `g_hgWinLogs` / `g_hgWinHits`: the same per-slot filter
      against its own start, 1000 lines a window, no STACK CATCH.
    - The filter is per vtable SLOT, not per object (verify2 headgear 1). Once a slot is logged in a window, the same
      slot on another object of that class isn't, and a slot that other mesh pieces call every frame never logs.
  - **Windows**: the back menu closing opens a 3 s window. Each A press (`hooks::LastPadButtons() & 0x1000`) while it is
    up opens a 2 s window.
  - **S0**, taken when page 0xF shows up:
    - the entity: 0x400 bytes;
    - each non-mesh component: 0x400 bytes, with qword 0 stored as the game's own vtable;
    - 0x100 bytes behind every readable heap pointer in those blocks (VirtualQuery-checked, up to 20000);
    - player manager `[GRB.exe+5B5F4E8]+0x288`: 4 words, plus 0x800 bytes of each object they point to.
  - **S1**: taken at the first change of the component list after the close (pointers, count and each mesh piece's
    resource record), +250 ms to settle; or 3 s after the close; or at a re-open first.
  - **Diff** (400 lines): components removed / added / given another class or resource first. Then the changed qwords,
    the most telling first:
    - id? (in [0x100'0000'0000, 0x400'0000'0000) and not readable);
    - pointers (readable heap, or GRB.exe+X);
    - integers;
    - floats.
  - **Off**: `Untrace` puts the entity and the components listed now back on their own vtables and drops their labels.
    - While the reload trace is wanted, its objects stay traced: the entity, and anything labelled by it.
    - Objects no longer on the player stay on the pass-through copy and are never written.
    - Turned off with no player body: nothing can be restored.
- **Log lines**:
  - `headgear trace: on -- ...`
  - `reload trace: vtable GRB.exe+VT (player component [i] (GRB.exe+VT)): N slots traced`: the first copy of each class.
  - `headgear trace: player P (N components): T object(s) traced (M mesh pieces, the entity counted), W waiting 3 s, S
    skipped (...), O left alone (...), B not traced (budget); V traced vtables, U of 30000 stubs`, on each change (100).
  - `headgear trace: <label> P: vtable GRB.exe+VT not traced -- no game-code slots or the stub budget is out (...)`, once
    per vtable (60).
  - `headgear trace: back menu up (page 0xF): S0 -- entity P, N components (M mesh pieces), K blocks behind pointers,
    players +0x288 w0 w1 w2 w3 (J objects read); T ms`
  - `headgear trace: window open (A press with the back menu up | the back menu closed; 2000 | 3000 ms; ...)` and
    `headgear trace: window closed (...): N call(s) logged[ (cap reached)], H stub call(s) in it` (300). H = 0 means the
    traced copies were not called.
  - **The calls**: `headgear trace: +N ms <label> <object> slot +0xS = GRB.exe+F (first call since traced | last called X
    s before; thread T), called from GRB.exe+R; stack: GRB.exe+.. <- ...`. When the reload window is open too, the prefix
    is `reload + headgear trace:`. Filter by the cap's labels `(id 182EEE0582A)` and the hair `(id 1B02DA98E3E)`.
  - `headgear trace: back menu closed (page now 0x0, K A press(es) while it was up): S1 at the first component change ...`
  - `headgear trace: the player's component list changed N ms after the close`
  - `headgear trace: S1 (<why>) N ms after S0: entity ... ; changed qwords: a id?, b pointers, c integers, d floats ...`
  - Then the diff lines:
    - `headgear trace: component removed: [i] P mesh piece (id X)` (or `added`, or `component [i] P now ... (was ...)`);
    - `headgear trace: [comp i] GRB.exe+VT +0xOFF A -> B (id?)`;
    - `[comp i] GRB.exe+VT +0xOFF -> P +0xII A -> B`;
    - `[entity] +0xOFF ...`;
    - `[players +0x288 #k] P +0xOFF ...` / `[players +0x288 word k] ...`;
    - `headgear trace: diff done -- N line(s); M changed qword(s) not logged (cap 400)`.
  - `headgear trace: off (turned off): R object(s) of the player P back on their own vtables, K left to the reload trace
    (it traces them), L no longer on the player left on the pass-through copy`
- **Next (phase B)**:
  - Run DecompileList on the stack frames of the cap pieces' removal and of the close window's first calls.
  - Find the field the diff shows changing: the item id behind an "id?" or a pointer.
  - Only then build the "Swap headgear" action (phase C). Run it outside g_ikMutex (verify2 headgear 2). Write no
    PlayerCustomization / Loadout field (verify2 3). Keep the pair of headgear ids across respawns (verify2 4). Test the
    588 <-> 596 skeleton change with the gun drive live (verify2 5).

### Terrain readback hold (2026-12-15; readback.cpp, setting `TerrainReadbackHold`; untested)
Fix for terrain that only sharpens after a menu: in two-view stereo the game's VT copy pass runs twice a frame, so the
count ring slot is overwritten before the game reads it back (DO_NOT_WAIT read: "still drawing") and the requests are lost.
The hold skips a copy into a count slot the game hasn't read back yet, so the slot keeps its older, finished data.
- **Game side**:
  - VT update GRB.exe+6B7130 maps the count buffer +0x88[E8], then the list buffer +0xA0[E8], engine flags 0x31
    (0x21 = blocking, after the full reset GRB.exe+6AC540).
  - Copy pass GRB.exe+6C7D70 copies through the wrapper GRB.exe+7639C0 -> GRB.exe+2B33E0 -> CopySubresourceRegion (vtable
    slot 46). Count box [0,4); list = entries << 7 bytes. Then E8 = (E8+1) % 3.
  - Requests land in VT+0x1B8 / GRB.exe+59A6E50 (0 when the read failed).
- **Mod side** (D3D calls only, nothing written to the game):
  - Learned table of 8 slots (`g_ring`): a 16-byte STAGING buffer the game Maps with DO_NOT_WAIT = a count slot; the
    128 K / 512 K STAGING buffer it Maps right after a count slot came back = that slot's list buffer (only that exact
    buffer is ever held: review T2). An entry not read for 2 s can be reused (generation bump, held copies dropped first: T7).
  - State word per slot: generation << 8 | unread 0x10 | held-in-a-row (low 4 bits, max 3).
  - `readback::HoldVtCopy` is called first from culltrace.cpp's CopySubresourceRegion / CopyResource detours (true = skip
    the original). Holds only when: setting on, two-view stereo (not AER: T6), slot unread, < 3 in a row, not part of a
    reset burst, and the VT's shape (16-byte STAGING dst at offset 0, 4-byte box from 0). Idle when TerrainFrame hasn't run
    for 250 ms.
  - The Map hook (vtable slot 14) is `MapDetour` -> `MapBody` (the old logic) plus the before / after steps; a read that comes
    back clears the unread flag and drops the held copy.
  - T1: a held copy is stored (src AddRef'd, box, offsets, context) and re-issued on the immediate context before a
    BLOCKING read of that slot (with its held list copy); our own re-issue passes the copy hook (`t_reissuing`). Burst guard:
    two count copies back to back on one thread / context (the full reset) are never held, and the one held just before is
    issued then. Residual: if GRB.exe+5B5E60 (between the reset's copies) issues a copy of its own, the burst isn't seen and
    slots 1/2 may hand back the pre-reset requests once.
  - Dashboard note `gTerrainHoldNote` (5 s): "held N/s (list M/s); readbacks ok K/s[; capped C]", "off (the game's own); ...",
    "AER: not used (its own wait); ..." or "flat: not needed; ...".
- **Log lines**:
  - `terrain hold: count ring buffer %p learned (table entry %d[; reused ...])`, `terrain hold: list buffer %p learned (read
    right after count buffer %p came back: its pair)` (20 a session).
  - `terrain hold: active (two-view stereo)` / `terrain hold: idle (the setting is off | flat frames | alternating eye: its own
    readback wait instead | no stereo frame for 250 ms: VR disconnected?)` (40).
  - Once / capped: `terrain hold: first held copy (...)`, `first held list copy (...)`, `count copy into %p held, its list
    buffer not known yet (...)` (3), `a copy into count buffer %p NOT held -- not the VT's shape (box ...)` (3), `a held
    count|list copy into %p issued on the immediate context before the game's blocking read ...` (10), `count copies into 2
    ring slots back to back (... the full reset?) -- the held one issued now ...` (5), `the table is full ...` (3).
  - The 5 s `terrain tiles` line gains `; hold on (two-view)|off|idle (flat)|idle in AER (...): held count copies X/s (list
    Y/s), max R in a row, capped C, read after a hold Z/s, re-issued before a blocking read N, reset bursts B (held copies
    released Rl), not the VT's shape S; K count slots known`; its queued label is now "new tiles queued (the last update's,
    sampled) avg" (T4: kVtQueued keeps its last value, it is not a per-frame count).
  - Trace ("Log frame timing" on, 1500 lines a session; 3 s after each of the first 2 stereo starts, 1 s into the first flat
    window, 1 s after each of the first 3 hold toggles): `terrain trace: start (<why>) -- 10 Presents; ...`, `terrain trace fN
    PRESENT stereo %d aer %d hold active|idle|off latency %d (the game's %d); K count slots known`, `terrain trace fN.E
    COPY|HELD count|list #i res %p ctx %p imm|def tid %lu box L-R[ (CopyResource)]`, `terrain trace fN.E MAP count|list #i
    res %p ctx %p tid %lu flags 0x%X -> ok|still drawing|failed`, `terrain trace fN.E REISSUE ...`, `terrain trace: end`.
- **Pass** (two-view, ~40 fps): held count copies ~25-40/s (list about the same), capped ~0, read after a hold ~20-40/s;
  count readback ~40-60 % still drawing, list readback > 0/s; "requests 0 on 60-70 % of frames" is a pass (T5); the ground
  sharpens in stereo with no menu trip. Hold off -> back to "100% still drawing; list readback 0.0/s".
- Not done: the VT ring pointers aren't checked against `[[VT+0x88+8i]+0x28]` (no stored VT pointer); learned from the
  game's own Maps instead.

### Batch 2 integration build (2026-12-15)
- build.ps1 of all six batch-2 features together: 0 errors, 0 warnings; imports d3d11 / USER32 / GDI32 / KERNEL32 only.
- Cross-checks done: slot actions append-only (pad 0-14 as before, game actions 15-35, custom 36, kSlotActionCount 37 --
  a later mod action such as "Swap headgear" goes at 37: SlotGameId gives -1 and SlotGunHandOnly false for it, so only its
  own dispatch is needed); no duplicate ini key in the expanded settings table (646 rows); every per-slot array sized by its
  initializer with a static_assert against kSlotCount = 11 (names, bones, offsets, sizes, priorities, actions, custom ids /
  holds, the edit names = kSlotCount + 2, slotview::kBoxes = 11 + 2 + 5 = 18), BPVR_SLOT_ROWS(0..10); EntryVisible: the
  slot rows parse the number whole (Slot10 is not Slot1), the real-crouch rows are hidden before the head-bone "shown" line,
  the Static grip / Stowed primary rules sit before the Body-column part; default_settings.h: Slot0-8Action match
  kSlotAction, the six P<n>.RealCrouch* keys match the code defaults; the AddVrPad order is the slot pad mask, then
  `NoteUserCrouchButton` (a slot held on pad B counts as your own B: a manual override), then the real-crouch B tap.
- settings.h: the "Refresh terrain tiles" comment no longer says "at most 4 tiles a good frame" (T4).

## Batch 3 (2026-12-15)

### Full-animation action kinds: using items, interacting (game.cpp actionwatch; untested)

User: "Have there been any new action candidates for the full animation list? Bandages and other useables should have full
animation." Plan: scratchpad inv3r/fullanim.txt A-D, with verify1's corrections 1-6 + "Missed", and verify2 (4A3A670 is the
game's attachment switch, not an item use). **No bandage / heal class has been seen in any log yet**: its first run will show
as a `NEW class ... [unknown: unknown]` line.

- **Class table** (`actionwatch::kClasses`; it replaces `kSpecialClasses`). GRB.exe offsets of the action vtables, with
  their kinds:
  - **Move**: `4A32F18` jump / vault; `484B350`, `484B208`, `484B490` going prone (the old list). Uses `kHbAnimBoost`,
    unchanged, with no time limit.
  - **Use** (LIKELY): `4A280A0` LB item use / throw (thumbrest LB, ids 4D 4E), and its action-factory sibling `4A27250`
    (ctors GRB.exe+3493E20 / +3493EC0). Gives the boost plus the arms handed to the game.
  - **Interact** (LIKELY): `4848008` interact / loot (X, 0x100), `4847B50` short pickup, `4A3A428` weapon pickup (X, 0x16F).
    Boost only.
  - **Noise** (counted only, NEW line only): `4845940` base on-foot action, `4A39150` turning, `4A39D90` walking start /
    stop, and `4A3A670` attachment switch.
  - **Named, nothing changes**: `484E0F8` reload, `484E860` holster -> `484F2A8` draw (Y swap), `4A39938` crouch / stand.
  - **Unknown until a test names them**: `484FC80` (ran 11 s after an LB tap), the 5 s timers `484F1A0` / `4A3A320`,
    `4999E50`, `4A37FA0`, and anything new.
- **Watch** (`actionwatch::Frame`, from MeshHideStep on the game thread):
  - It now runs in EVERY profile; before, it ran in Head Bone only. In Third Person it reads at most every 50 ms; only its
    head look reads the result there.
  - No per-frame allocation: fixed arrays (64 running, 96 class stats) instead of std::map / vector.
  - It publishes `g_kindMask`, `g_kindClass[3]` (the first Move / Use / Interact class running), `g_special`,
    `g_otherClass` and `g_readTick`.
  - Use / Interact classes stop counting once they have run 20 s (logged once per class).
  - **Freshness** (verify1 C5 / F6): readers use `actionwatch::Kinds()` / `Special()`, which give 0 once the last read is
    250 ms or more old. That covers HbAdjustAnimation, ThirdPersonHead's "special move" and REAL CROUCH's `special`.
    `Clear()` also runs when the manager or entity is lost.
- **Manager** (`FindManager(comps, count, log)`):
  - It now enumerates every object with vtable GRB.exe+48CE330 through the player's components (up to 8, 2 levels deep)
    and picks the one listing the most running actions (`ScanManager`).
  - **Re-search on foot only** (`EmptyCheck`). Condition: nothing running for 5 s, with no vehicle phase, gInVehicle, scene,
    conversation or menu page. If it finds the same manager, the next try is 60 s later.
- **Boost** (`HbAdjustAnimation`, Head Bone):
  - Move with `kHbAnimBoost`, Use with `kHbAnimBoostUse`, Interact with `kHbAnimBoostInteract`.
  - The blend is the same (kHbAnimBoostSeconds tau, kHbAnimFull per part).
  - The note reads "special move / using an item / interacting N%".
- **Using items: arms to the game** (`UseArmsShare(s)`, after BodyHandoffLevel; ApplyPoseEdits point 6, g_ikMutex held):
  - **When**: a Use class is running and `kHandoffUseArms && FirstPersonFeatures()`.
  - **Held back** (logged with the reason):
    - in a vehicle (any phase, gInVehicle, Seated);
    - a manual reload is under way (ManualReloadFrame state != ready). It is published by `MdPublish` as `g_mrMagOut` /
      `g_mrMagOutTick`, fresh for 500 ms;
    - a grip slot is held (`s.slotHeld`);
    - an attachment is being dragged (`s.attachHeld`).
  - **Share**: linear over `kHandoffUseArmsSeconds` with a smoothstep.
  - **Blend** (ApplyPoseEdits): the game's own arm / forearm / hand rotations and the gun bone's local are snapshotted
    right after the pose read, before Animation off. After every arm and gun write, each one is moved toward the game's by
    the share (XfBlend). `writtenFore` / `gunWritten` follow the blended values.
  - **At share 1**: the arm IK and the gun drive don't run (`!armsGame`). Only a bone Animation off changed is written
    back to the game's.
  - **Not BodyHandoffLevel**: the vehicle hand-off log and gHandoffNote are untouched. The head, the head bone IK / camera
    and the STOWED PRIMARY write stay ours.

**Settings rows**

| Key | Section | Label | Kind / scope | Default |
|---|---|---|---|---|
| `HbAnimBoostUse` | Adjust animation for: (Head Bone only) | Full animation when using items | Toggle, per profile (P0-P3 in default_settings.h) | 1 |
| `HbAnimBoostInteract` | same | Full animation when interacting | Toggle, per profile (P0-P3) | 1 |
| `HandoffUseArms` | Hand-off to the game | Using items: arms to the game | Toggle, global, hidden in Third Person; note `gUseArmsNote` | 1 |
| `HandoffUseArmsSeconds` | same | Using items: arms blend time | Float 0-1 s, global, hidden in Third Person | 0.25 |

**Log lines** (action watch: 5000 lines a session, then only NEW lines, +500)

- `action watch: N manager candidate(s): <p> (<n> running) ... -- picked <p>`, then `action watch: the player's action
  manager found: <p>`. The `NOT found yet` line appears for the first 10 tries, then every 20th.
- `action watch: NEW class GRB.exe+X [kind: name] (action <p>) -- pad XXXX (last 600 ms XXXX), input ids on in the last
  600 ms (n): ids, gait g, aim stance s, speed v, gun <p>, vehicle phase f[ (in a vehicle)], menu page m`. Every class, the
  first time it runs in a session.
- `action watch: + class GRB.exe+X [kind] #n (action <p>) -- <same context>` and `action watch: - class GRB.exe+X [kind]
  (ran N ms)`. Sightings 2-25 for starts and 1-25 for ends, for every class except Noise.
- `action watch (30 s): X [kind] xN a.aa-b.bb s | ... || running now: X (N s) ...`. Only for windows where an action ended.
- `action watch: manager <p> lists nothing for 5 s on foot -- searched again: the same one, kept (next try in 60 s) | switched
  to | none found, kept <p>`. Capped at 60.
- `action watch: GRB.exe+X [use|interact: name] has run N s -- no longer counted for full animation (logged once per class)`
- `adjust animation: special move ON: fuller (special move|using an item|interacting, GRB.exe+X name)` / `adjust animation:
  special move off`. Capped at 1000.
- `using items: arms to the game ON (GRB.exe+X name; blend 0.25 s)`, `using items: arms kept -- in a vehicle | manual reload:
  the magazine is out | a grip slot is held | an attachment is held (GRB.exe+X name)`, `using items: arms back to the
  controllers (item use over|were kept; the game's share S, blend T s)`. Capped at 300.

**Test** (one session; about 5 s idle between steps; then one short run in First Person Immersive)

1. Stand still on foot (Head Bone). Expect:
   - `manager candidate(s)` and `found`;
   - `NEW class GRB.exe+4845940 [noise: base on-foot action]`;
   - no repeating `lists nothing` lines.
2. Tap LB with each usable item selected. Expect:
   - `NEW class GRB.exe+4A280A0 [use: ...]` (or 4A27250, or a NEW unknown) with ids 4D 4E;
   - `adjust animation: special move ON: fuller (using an item, ...)`;
   - `using items: arms to the game ON`;
   - the arms and the gun easing to the game's throw / use animation and back, with no snap;
   - the stowed rifle staying on the stomach.
3. Heal / syringe / bandage (take damage; fall 6-8 m for an injury). Report the NEW line(s) and their durations: any heal
   class is still unknown, so it gets no full animation yet. Report also what the character did.
4. With the LB item, also tap it and wait 11 s (484FC80, verify1 C1). Report what the character did.
5. Start a manual reload (magazine out), then tap LB. Expect `using items: arms kept -- manual reload: the magazine is out`.
   Do the same while holding a grip slot: expect `arms kept -- a grip slot is held`.
6. Loot a body, pick up ammo, open a crate, pick up a weapon. Expect:
   - NEW / + lines for 4848008, 4847B50 and 4A3A428 `[interact]`;
   - `special move ON: fuller (interacting, ...)`;
   - NO `using items` line.
7. ADS, then switch sight (d-pad right) / muzzle (d-pad left). Expect `NEW class GRB.exe+4A3A670 [noise: attachment
   switch]`, with no boost and no arms line.
8. Vault, prone, jump. Expect `special move ON: fuller (special move, GRB.exe+4A32F18 jump / vault)` etc., as before.
9. Board a car and get out. The vehicle `hand-off:` lines are unchanged and no `using items` ON appears; an LB use in a seat
   gives `arms kept -- in a vehicle`.
10. Switch to First Person Immersive and tap LB. Expect the action watch lines (the watch runs there now) and `using items:
    arms to the game ON`, with no boost line (the boost is Head Bone's).
11. Third Person: no `using items` line. A vault turns the head look off ("special move" in the Third Person head note) and
    it comes back afterwards. A stale special no longer holds it off.
- At the end, check that `action watch (30 s)` lines are still appearing.

### View fixes: focus follow and seat zero (stereo.cpp UpdateEyesLocked, game.cpp focuswatch; untested)

Plans: scratchpad inv3r/focus.txt B-E (with verify1's focus corrections 1-3 and "Missed") and inv3r/vehicle.txt A (with
verify1's vehicle fixes 1-4). Plan B of vehicle.txt (boarding ends when the body is still) was NOT built.

**A. Focus follow** (user: "There is also a focus ability, it used to set my yaw in the direction of whatever the focus could
be but now it seems to do nothing. I'd like to re add that.")

- **The game's focus** is a state of the player controller's state machine, like cover:
  - class vtable **GRB.exe+4A2BA68** (14 slots, 0x70 bytes), ctor GRB.exe+34F3CE0 from GRB.exe+3556830 (next to cover's
    factory GRB.exe+3558AB0);
  - tree-node base GRB.exe+19F4CE0: +8 the controller (IsA 0xB8682FDB), word +0x10 the node index;
  - **+0x18** the near target's handle (slot 5 GRB.exe+3506360), **+0x20** the focused target's handle;
  - +0x20 is set at the start (slot 2 GRB.exe+3539900: camera mode 0x47 pushed, look-at set). It is set back to the null
    handle **GRB.exe+5968418** at the end GRB.exe+354A8A0 (mode 0x47 popped; the camera restore only with
    [GRB.exe+5B54290]+0x2C) and in slot 1 GRB.exe+351C440;
  - a handle is set when qword +0 != 0 and bit 31 of int +0xC is on; "is focusing" GRB.exe+35147F0 = camera mode-0x47 test
    OR +0x20 set (we read the second half);
  - game action **0x1A9** (hold Y): result / asked bits at [GRB.exe+5A67238] **+0x668 / +0x6BC bit 9**. It may be only a
    pulse, so it is a diagnostic, and the trigger only while the module isn't known (seen within 150 ms).
- **focuswatch** (game.cpp, before GameFrame; called at the end of `GameFrame`, game thread, every frame, reads only):
  - The controller: `coverblock::g_ctrl` (SideFlagFrame's, from the gun's handler). It is looked up again per controller,
    PlayerGeneration() and coverblock::g_gen.
  - The lookup: `coverblock::TableNode(ctrl, GRB.exe+4A2BA68, 0, 0x70, index)` (cover's node-table lookup, the index cached),
    else `ArenaScan`: the controller's arena pages ([ctrl+8], word count +0x12, 1 KB each), qword == vtable with the next ==
    ctrl.
  - Retries: 1 s (tree not built), 5 s (10 tries), then 60 s.
  - Validated (vtable, +8) every frame. Published as atomics: `game::GameFocusNow()` returns {state 0 / 1 module / 2
    fallback, moduleKnown, actionOn, available}, all 0 once 250 ms stale.
- **stereo.cpp** (`FocusFollow g_focus`, under g_stateMutex):
  - Before `steering`: `focusFollow = FollowGameFocus && state != 0`, with no vehicle phase, no gSceneView, no
    gTemporaryProfile, `(CameraFollowsHead || Third Person || Head Bone)` and `g_steer.havePrev`; at most 10 s per hold.
  - `steering &&= !focusFollow`: CameraSteer is false, so the player's own right stick goes to the game.
  - New first branch: `d = remainder(cam - prevCam)`. A cut over 45 deg is not adopted (a teleport is taken whole). The rate
    is capped at 360 deg/s. Then `W += d`, `hbTurnD = d` (TURN ABOUT THE HEAD), `gameYaw = W`. The turn stick is not added.
  - It stops the frame the module clears. For 1 s after (`focusJustEnded`), the steering branch adopts no >45 deg camera jump
    and its resume does not set W = the camera's yaw.
  - It covers Head Bone with CameraFollowsHead = 0. Profiles where the view already follows the camera are left alone.
  - **Not gated by FirstPersonFeatures()**: a camera-steer feature (Third Person's head look steers the same camera).
  - TeardownLocked resets it.

**B. Seat zero** (user: "Getting in vehicles doesn't zero the player camera on the seat forward, it plays through some of
the animation then offsets the camera from an earlier point")

- Cause (vehicle.txt F1): straight ahead in the seat frame was the LAST RECENTER's headset yaw. The view = seat forward +
  (headset yaw now - its yaw at that recenter).
- SEAT FORWARD block (UpdateEyesLocked, First Person Head Bone):
  - A 128-entry ring of the headset's yaw from g_refYaw (cos / sin). It is cleared when g_refYaw changes.
  - **Once per seat attach**: `vehicle::AttachCount()`, a new atomic bumped at each "vehicle: boarded seat", including a seat
    change. At the first seat-frame frame of a new attach, `seatZ` = the wrap-safe mean of the last 0.5 s.
  - `zq = Rz(-seatZ * s)`, where s = the seat frame's own smoothstep. Its timer is now **SeatTurnSeconds** (was a fixed 600
    ms; 0 = at once). A re-entered seat frame (SeatHeadRotation retry, Seated / Leaving flicker) turns the SAME zero in again
    with the k blend: no re-capture, no jump.
  - Applied at `akz = ak * zq`: `headRot = akz * R`, `localTurn = k * zq * R * conj(k)`, `place = akz * undo` (hands,
    g_w2tPlace / grip slots, the head IK target). `lastAk = akz` carries it out of the seat (no snap).
  - A recenter anywhere clears it (seatZ = 0, that attach counts as zeroed). g_refYaw / g_refPos / the neutrals are
    untouched.
  - Gate: `kSeatZeroYaw && FirstPersonFeatures()`. The capture is still logged when the setting is off (A/B).
  - Not applied with HandoffSeated = Everything (no seat frame); logged once per attach.
- **Per-boarding log budget** (game.cpp WorldFrame): each new seat parent gives 10 `vehicle check: the game's input action
  set` lines, taken before the session's 80 (those lines end in ` [this boarding's budget]`).
- Known limit: a seat change that keeps the seat frame throughout (hand-off below Everything while boarding) keeps the old
  zero.

**Settings rows**

| Key | Section | Label | Kind / scope | Default |
|---|---|---|---|---|
| `FollowGameFocus` | Movement (Weapons column) | Follow the game's focus turn | Toggle, global; note `gFocusFollowNote` | 1 |
| `SeatZeroYaw` | Hand-off to the game | Seat: where you face = the seat's forward | Toggle, global (GlobalBodyRow), shown in Head Bone only; note `gSeatZeroNote` | 1 |
| `SeatTurnSeconds` | Hand-off to the game | Seat: turn the view to it over | Float 0-2 s / 0.05, global, Head Bone only | 0.6 |

All three are in default_settings.h.

**Log lines**

- Focus watch: `focus watch: the focus module of controller <c> = <m> (the game's node table, index N of 612[, found by the
  scan] | the arena scan, N pages -- NOT by the table: ...)`, `focus watch: NO focus module of controller <c> found (try N;
  ...)`, `focus watch: controller <c>'s state tree isn't built yet ...`, `focus watch: the game's focus ON (its module |
  the fallback: ...; module <m> +0x20 handle <h> -> target <t>; game action 0x1A9 on X, asked Y)`, `focus watch: the game's
  focus off after N ms (its module's +0x20 cleared | ...; game action 0x1A9 on in N of M frames)`. 200 lines a session.
- Focus follow: `focus follow: on (the game's focus module | game action 0x1A9 held (fallback ...); camera C, W W, the
  headset +H from the recenter's yaw) -- steering paused`, every 0.5 s `focus follow: +N deg adopted (camera C, W W); 0x1A9
  on in N of M frames`, `focus follow: off after T s (the game's focus ended | 10 s | the setting | a vehicle / scene): N
  deg adopted; ...; steering resumes`, `focus follow: camera +a / +b / +c deg from the focus's end at 250 / 500 / 1000 ms
  (not followed)`. Guards: `focus follow: a camera cut of N deg in a frame -- not adopted`, `focus follow: frame turn N deg
  capped to M`, `focus follow: skipped (in a vehicle | a scene | ...)`, `focus follow: the hold passed 10 s`.
- Seat zero: `vehicle: boarded seat <p> (vehicle K, input set S; seat attach #N)`, then `seat forward: ...` and `seat zero:
  your facing now is the seat's forward (seat attach #N; the headset was A deg from the last recenter's yaw -- n samples
  over 0.5 s, B now; the view C deg off the seat's forward; turned in over 0.60 s)`. Also `seat zero: the seat frame is
  back (seat attach #N) -- its zero (A deg) turned in again`, `seat zero: cleared by the recenter (it was A deg)`, `seat
  zero: kept in the view on leaving the seat frame (A deg)`, `seat zero: not applied -- the seated hand-off is
  Everything`. 200 lines a session.

**Test** (First Person Head Bone; one session)

1. Focus: on foot near a hold-Y focus prompt, head still, hold Y for 3 s, release, look ahead for 2 s, then turn your head.
   Expect:
   - `focus watch: the focus module ... found` (once, after the first second with a gun);
   - `focus watch: the game's focus ON (its module ...)` and `focus follow: on (the game's focus module ...)` together;
   - +N lines growing toward the camera's turn (~40 deg on 12-15);
   - `focus watch: ... off after` and `focus follow: off after ... the game's focus ended` in the same frame;
   - the 250 / 500 / 1000 ms line (it shows whether the game restores its camera);
   - no `camera steer: ... flipped` line in the 4 s after;
   - the user: the view ends on the target and stays there.
   Repeat with the turn stick during the hold, and once with Camera follows the head off.
2. Third Person: the same hold turns the view (the feature isn't first-person gated).
3. Vehicle: recenter, physically turn ~90 deg, walk to a car, board as driver. Expect:
   - `vehicle: boarded seat ... seat attach #N`;
   - up to 10 `vehicle check: ... [this boarding's budget]` lines;
   - `seat forward: ...`, then `seat zero: your facing now is the seat's forward (... the headset was ~90 deg ...)`.
   Looking physically straight, the view should be along the seat's forward, with the hands under the controllers.
4. Recenter in the seat: expect `seat zero: cleared by the recenter` and no jump. Then drive for a while: no second `seat zero:
   your facing` line for the same attach.
5. Exit: expect `seat zero: kept in the view on leaving the seat frame`, then `head direction: ... (view kept at X deg)`, with
   no snap.
6. A / B: `SeatZeroYaw=0` gives `seat zero: OFF (the setting) -- not applied` and today's 40-70 deg offset.

### Conversation head view position: the scene head frame (game.cpp SceneHeadFramePlace, stereo.cpp SCENE VIEW; untested)

User: "first person view in conversations put the camera at the head location when the conversation started, not where
the head bone currently is".

**Logs (12-15).**
- The 19:55:57 conversation ran as a scene (Third Person profile in force, `scene view: ... (conversation)`). The eyes were
  on the head from its first frame until 19:56:31 (`back on the scene camera (8.24 m)`), and again 19:56:50-59.
- At 19:56:59.889 the user turned `Scenes: stay in your head when close` off (`dashboard: ... = 0`). The later
  conversations (19:59:27, 20:16:22) never used the head view.
- No log line has the player's position or its attachment state during a conversation. The only `character transform:`
  line (18:50:57, once per entity) says `(itself)`, i.e. not attached at that moment.

**Code (PROVEN).**
- Our pose read rereads `[owner+0x1F8]` every frame, and `HeadBoneWorldView` is fresh, with a 0.2 s limit. Nothing in the
  scene view latches the head's position.
- The bones are placed at the entity's own `+0x20`, with the rows of `EntityTransform` (`[[entity+0x10]]` when linked).
- The engine places this pose with `GetWorldTransform` (`GRB.exe+28FD20`) of `[owner+0x10]`:
  - `GRB.exe+AF4DE0` (the model-pose rebuild, run when `[owner+0xC4C] < 0`) copies it into the `[owner+0x1F8]` and
    `[owner+0x200]` headers (`GRB.exe+AB9790`).
  - The world bone readers `GRB.exe+A9FCE0` and `+A9FF70` (behind `GRB.exe+AE1DD0`, 187 callers) return header origin +
    header rotation * model bone.
  - Decompiles: `analysis/inv3_convhead_dec.txt` and `inv3_convhead_dec2.txt`.
- When the entity is ATTACHED (`[ent+0x10]` set), `GRB.exe+28FE40` takes the node `[[ent+0x10]]` for the position too
  (`node+0x20` doubles, after `GRB.exe+298370` updates the node from the parent handle `[link+0x18]` when `[link+8] == 2`).
  The entity's own `+0x20` is never read then.
- So an attached player got the node's rotation at the entity's old position. LIKELY this is the conversation's "head where
  it started", but it is not proven: the link state in a conversation has never been logged.

**Fix.**
- `SceneFrameActive()` = `gSceneView || gTemporaryProfile || gConversation || CutsceneOn()`. While it holds,
  `SceneHeadFramePlace` (called from `ExactHeadPoint`) places the bones with the engine's own world transform:
  - It uses `[owner+0x10]`, or the player entity when that is missing or more than 50 m off.
  - Position and rows are read (not called) between two checks of the block's writer bits `+0x70 & 0x7FF00000`.
  - While a writer holds the block, the last good read is used (up to 0.1 s), else the old frame.
- The caller's `player` becomes that position too, so `IkFrame`, `g_playerWorld` and `RebaseHandTargets` keep the bones'
  origin.
- `g_headBonePos` and `g_headBoneFrameRot` follow, and with them `HeadBoneWorldView` (position, and the rotation when
  `kSceneHeadAnim` is on), the `kSceneHeadMeters` distance switch, and `HeadBoneEye` in a first-person conversation.
- Not attached, the result is identical to before.
- Outside scenes nothing changes: the seat and vehicle paths were tuned on `+0x20`, and the node might lag a frame there.
- stereo.cpp SCENE VIEW: `inHead` / `wasInHead` reset at each scene's start. They had carried over, so the 19:55:57
  conversation entered the head without an `on the player's head` line, and with head animation off it would have kept
  the previous scene's `headYaw`.
- No new setting. The extra trace uses the existing Diagnostics toggle `LogInvestigationTraces`.

**Logs.**
- Always on:
  - `scene head frame: <in a scene / conversation | play> -- <source>; frame X Y Z, the entity's own +0x20 X Y Z (D m apart);
    pose entity [owner+0x10] P (the player); link [entity+0x10] L (state S, parent handle H), node N; [owner+0x200] header
    D m from the frame` on each change of source, link or pose entity (60 lines in scenes, 40 in play).
  - The sources are:
    - `the engine's world transform: the attachment node [[entity+0x10]]` (the fix acting);
    - (2026-12-16) `... the entity's own block (self node: [[entity+0x10]] = the entity)` -- every 12-16 conversation: the
      player's link is a self node, not an attachment (see "Conversations 2026-12-16" below);
    - `... the entity's block (not attached)` (same as before);
    - `the last good world transform (block busy)`;
    - `the entity's own +0x20 (world transform unreadable)`;
    - `the entity's own +0x20 (play)`.
  - `scene view: head at X Y Z (frame source S), moved D m since this head view began; scene camera D m from it; the
    entity's own +0x20 D m from the frame, the pose header [owner+0x200] D m` at the head view's start and every 2 s in it
    (400 lines).
- With `LogInvestigationTraces`:
  - `scene frame trace: ...` every 1 s in a scene: frame, the entity's own position, both pose headers, `[owner+0xC4C]`,
    the root bone, `[[owner+0x1F8]+0xA0]` (the transform the anim update hands `GRB.exe+AB2230`, unnamed), the last head,
    how far each moved since the scene began, and busy reads.
  - `scene frame trace (play): the player is attached ...` every 5 s while attached in play.
  - 600 lines in all.

**Test (one session).**
1. Dashboard: turn `Scenes: stay in your head when close` back on (the user's ini has it off since 19:56:59), and turn on
   `Log body / ADS / shot / gun traces`. Use a first-person view profile, with `Conversations in third person` on.
2. Talk to an NPC who walks or turns you during the dialogue, and look around between the shots. Expect:
   - `scene head frame: in a scene / conversation -- ...`;
   - `scene view: the eyes are on the player's head ...` at the first close shot (also in the first conversation after a
     cutscene);
   - `scene view: head at ...` every 2 s.
3. If the head moves in the game, `moved` must grow with it, and the view must stay in the visible head.
4. Read the result:
   - Source `attachment node` with `the entity's own +0x20 D m from the frame` growing confirms the cause, and the view
     follows the head.
   - Source `entity's block (not attached)` with the head static while the body visibly moves means the cause is
     elsewhere. Then the `scene frame trace` lines show which read moves: the root bone or `+0xA0` (root motion kept in
     the pose), or nothing (a theater puppet / clone of the player: the next step is the theater actor list).
5. Once with `Conversations in third person` off (the Head Bone profile stays in force): the same `scene head frame` line,
   and the eyes on the head throughout.
6. Play after the conversation: `scene head frame: play -- the entity's own +0x20 (play)` and no jump on leaving.
   `scene frame trace (play)` lines appear only while attached (vehicles?). Their `m apart` decides whether play should
   use the node too.

### Conversations 2026-12-16: the self node, the second body, the backdrop's final image (built, not deployed, untested)

User: "conversations keeping the view in the head... It does work, but what I realized is that some conversations move the
player mesh to a different position... It moves the one that doesn't have idle animations away. The skeleton head we attach
to has idle animations playing. Also the blur is still present". Files: hudeye.cpp, game.cpp, postfx.cpp, settings.h / .cpp,
default_settings.h. Evidence: the 12-16 08:50-10:09 log (bpvr_prev.log after the 10:44 relaunch; the 12-15 log is gone).

**The head view rides the real player (PROVEN for the 12-16 talks).**
- Two conversations used the head view: 10:00:09-10:00:37 and 10:04:33-10:04:43 (the vendor, then the shop page 0x18).
- Every `scene head frame` line: pose entity `[owner+0x10]` = the player; link `[entity+0x10]` state 0, parent handle = the
  null handle `GRB.exe+5968418`, node `[link]` = THE ENTITY ITSELF; the frame 0.00 m from the entity's own `+0x20`. The head
  moved 0.04-0.11 m over 28 s; one pose owner (596 bones) and one player identity all session.
- So on the player `[ent+0x10]` is a SELF-REFERENCING transform node (state 0), and the 12-15 "attached player" theory is
  disproved for these conversations. SceneHeadFramePlace keeps its frame (no fix needed). Its label: source 5 `the engine's
  world transform: the entity's own block (self node: [[entity+0x10]] = the entity)`; source 2 (`attachment node`) only when
  the node is another object; the line adds `(the entity itself: a self node, not an attachment)` / `(another object: an
  attachment)` after the node.

**The second body: SCENE BODY CENSUS** (game.cpp `scenecensus`, `SceneBodyCensusStep` from HudScaleFrame after MeshHideStep;
Diagnostics `Scene body census (log)`, key `SceneBodyCensus`, default off). Logging only, nothing written.
- The moved body is not the entity or pose the mod reads (above). Leads, none traced: theater-staged talks (12-15: a theater
  player added, 75 -> 76, 1 playing; 12-16's five talks: 0 of 94 playing); casting / spawning strings TheaterCasting
  `GRB.exe+46D8FD8`, "Spawned Cinematic Entity ID:%s" `GRB.exe+46D6F98`, AcquireActorWithSkeleton `GRB.exe+458BFD8`,
  AcquireActorById `GRB.exe+458BFC0`, CloneSkeletonPose `GRB.exe+45889D8`, HumanConversation `GRB.exe+4845BF8`.
- When: 1.5 s after `gConversation` or `CutsceneOn()` rises, every 5 s while it holds (8 a scene), once 2 s after it ends.
  One worker at a time (a due census waits 0.5 s); 200 lines a session.
- Game thread copies: the player (`meshhide::g_entity`, vtable-checked), its position (`EntityTransform` +0x20), its piece
  ids (`meshhide::g_cur`, sorted), its pose owner (`ExactLocalPose`), its pieces' `+0x58` flags OR / AND as the GAME has them
  (our 0x04 from `g_ours` cleared, the mesh hide test's `set` / `cleared` bits undone; `hidden by the game` = 0x02 or 0x04),
  `g_headBonePos` (the eyes' head point, fresh < 0.5 s), `cutscene::ReadTheater()`, the menu page, `gSceneHeadView`.
- Worker: `ScanSorted({Base()+kEntityVt (GRB.exe+46A1368)})` over all private RW memory (~3 s); hits 8-aligned, not the
  player, transform readable and finite, within 30 m, component list `[e+0x90]` / u16 `[e+0x9A]` 1..256. Nearest first, 24
  listed. Per entity: mesh pieces (vtable `GRB.exe+45E2BD0`), ids shared with the player (`MeshResourceId` = `[[c+0x38]+0x10]`),
  flags OR / AND; `ExactLocalPose` owner and `[owner+0x10]`; the model pose `[owner+0x200]` (`ReadExactPose`, bit 26 clear)
  bone count and its Head (CRC32 "Head" in the skeleton's records) = header origin + header rotation * model bone
  (`BoneWorld`; the engine's `GRB.exe+A9FCE0`); movement of the entity and its head since the last census.
- Lines: `scene body census N (when; conversation / cutscene / after the scene): K character entities in memory, M within 30 m
  (ms); theater P of Q players playing (first, scene, vt, time); menu page, the eyes on / not on the head`;
  `scene body census N: the player ... the game's own flags OR / AND (n of ours left out), h hidden by the game; pose owner,
  model pose B bones, its Head ... (D m from the eyes' head point)` -- the formula's check on a known body (expect ~0);
  `scene body census N:   entity E at ..., D m from the player (dx dy dz); P mesh pieces, S of the player's I ids, flags OR /
  AND; pose owner O ([owner+0x10] X = itself / = THE PLAYER), model pose B bones; Head ...; moved / new` and
  `-- LIKELY A SCENE DOUBLE of the player` when B == the player's and S >= 20.
- Reading: a double = the player's bone count + about 20 or more of its piece ids; its position and movement name the moved
  body. Its flags vs the player's (game's own) say which one the game draws.
- Next, if a double is found ("SCENE ACTOR", not built): keep it in scenes (re-checked each frame: vtable, id overlap, 30 m);
  `HeadBoneWorldView` reads its Head (reads only), so kSceneHeadMeters measures against it; MeshHideStep applies the head
  hide (0x04) to its head-path pieces with its own restore list; optionally a row to hide the real player's pieces (0x04)
  while the double is shown, restored at the scene's end. If no second entity exists, the body is render-side: a draw census
  of the skinned draws.

**SCENE BODY CENSUS V2 (2026-12-16 evening; built, not deployed, untested; scratchpad sess1929 conversations.md + verify.md).**
User (the 19:45 run): "With third person off my head still landed in the spot where I started the conversation as my body
moved away". The v1 run (toggle on 19:45:48-19:46:19: the end of talk 3 and all of talk 4, both Third Person) could not have
seen a walking body: all 168 entity lines were the player's own gear within 1.5 m (0 of its 27 ids, 161 no pose, 7 a 21-bone
pose), "365/366 more within 30 m not listed", g_last held only the 24 listed, no "LIKELY A SCENE DOUBLE". 5-7 entities existed
near the player only during the talks (390 within 30 m vs 383-384 after; 17471-17478 in memory vs 17468-17469), none listed.
The player entity and its head never moved (+0x20 -3870.40 3053.89 458.54 in all 7; model Head 0.01-0.20 m from the eyes).
Changes (game.cpp `scenecensus`, logging only):
- Timing (`SceneBodyCensusStep`): the toggle going on sets `reset` (the worker clears its maps) and a PLAY BASELINE at once;
  then every 30 s outside scenes (`PlayingInWorld()`, else retried in 1 s; the next one 30 s after a scene ends). In a scene
  the first census at 0.3 s (was 1.5 s), then every 5 s (8 a scene); once 2 s after it. A due census waits 0.5 s while a scan
  runs, 1 s without a player body.
- One `ScanSorted` pass for both vtables {GRB.exe+46A1368 entity, GRB.exe+4645E28 pose owner}, hits split by the qword read
  back. A `PageCache` checks every pointer followed from a hit (`[e+0x10]` link, the transform, the pieces list, each piece;
  `ModelBones` / `ModelHead(..., &pages)`: `[owner+0x200]`, the header to +0x250, the skeleton, the first bone, the records and
  the bones).
- Every entity within 100 m (transform +0x20 finite, a component list 1..256) becomes an `Info`: position, distance, pieces,
  ids shared with the player and NON-BASE ones (base = 131AC088EB8, 165C84C88F5, 165C84C8910, 165C84ED8A6, every character's),
  flags OR / AND, `ExactLocalPose` owner, `[owner+0x10]`, model pose bones and Head.
- Pose owners: not the player's, `ModelBones == the player's`, a world Head (`ModelHead`) within 100 m; owners of a scanned
  entity are counted only; the rest get `[owner+0x10]`, its vtable and its pieces (page-checked).
- Play baseline: one line `scene body census N (play baseline; every 30 s outside scenes): E character entities in memory, W
  within 100 m (X within 30 m), B bodies (100+ bones); P pose owner(s) with the player's 596 bones besides its own within 100 m,
  Q of them not a scanned entity's (ms)` (40 a session, apart from the 600). Kept as `g_play` / `g_playOwners`.
- Scene / after censuses: the header (in memory, within 100 m / 30 m, bodies, pose owners, ms, `compared since play` -- the
  scene's first census against the play baseline -- or `since the last census`, theater, page, the eyes), the player line, then
  - BODIES (100+ bones) by non-base ids then distance, 10 listed: `BODY entity E at ..., D m from the player (dx dy dz); model
    pose B bones, Head ...; P mesh pieces, S of the player's I ids (N not the base body's), flags; pose owner O ([owner+0x10] X
    = itself / = THE PLAYER); NEW since play / moved d m, its head h m since ... / MOVED ...` and `-- LIKELY A SCENE DOUBLE of
    the player (its bone count, 5+ of its non-base piece ids)` (was 20+ of all ids). In-scene censuses after the first list
    only new / moved (> 0.5 m) bodies and doubles; `N more bodies within 100 m not listed (U unmoved ..., C past the first 10)`.
  - `the player's gear: G entities within 2 m (under 100 bones, none of the player's ids; k with a pose), P mesh pieces, the
    farthest D m; moved up to d m since ..., n new` (one line).
  - The rest, NEW or MOVED over 0.5 m since the reference, nearest first, 12: `NEW since play: entity ...` / `MOVED 0.84 m, its
    head ... since the last census: entity ...`; `N more entities new or moved ... not listed`.
  - `POSE OWNER O with the player's B bones (not a scanned entity's): Head at ..., D m from the player (dx dy dz), h m from the
    eyes' head point; [owner+0x10] X (vt GRB.exe+V[, THE PLAYER]): pieces, shared, non-base; NEW / moved` (6, by non-base ids).
  - After the scene: `GONE after the scene: entity / pose owner P (scene only: not in the play baseline / in the play baseline
    too), in the scene at ..., D m; B bones, pieces, ids (non-base); pose owner, [owner+0x10]` (16: scene-only first, then
    bodies, then distance) from `g_sceneSeen` / `g_sceneOwners` (every in-scene census's whole in-range set, the latest
    details); then `K entities / pose owner(s) seen in the scene are gone (n listed)`.
  - `g_last` / `g_lastOwners` = the WHOLE in-range sets now (v1 kept the 24 listed). 600 lines a session (was 200).
- User checks without a build (conversations.md (1); verify.md: the user never said the walking body was non-idle or had a
  head): in a Third-Person-off talk turn on "Hide the whole body (as in ADS)" -- the walking body vanishes = the player's own
  pieces drawn elsewhere (render-side), stays = a separate entity; and does it have a head (the mod hides the real head).
- Zero-code workaround (verify.md): SceneHeadView=0 with ConversationThirdPerson=1 puts the eyes on the dialogue camera, which
  stays 1.8-3.8 m from the real player -- it relies on the game's dialogue camera being restored there (Third Person only;
  in first person game.cpp's dlgcam skip keeps it off).

**Camera steer paused in every conversation (2026-12-16 evening, stereo.cpp `steering`).** With "Conversations in third
person" off neither `gTemporaryProfile` nor `gSceneView` is set, so the steer kept feeding the virtual right stick against the
conversation's camera (19:44:40.814 `camera steer: the game camera didn't move with the horizontal stick for 1.2 s: the game
holds it`, vertical at 19:44:48.632; input set 10 = UI). Now `&& !settings::gConversation` (the page and its short drops,
`g_convSceneHeld`): in First Person Head Bone on foot the `!steering` branch keeps W (turn stick only); other profiles follow
the game camera's yaw there, as in scenes.

**Final image: colour formats only (2026-12-16 evening, hudeye.cpp `NoteFinalImage`).** 19:44:00.492: `000001F5FE281CA0`
3840x4320 fmt 41 (R32_FLOAT), t0 of the back-buffer composite, was taken as a final image (size-only test) and 1101 of 1102
draws of `1F2C22C5C55F489F` into it were skipped. Now a new texture is kept only for DXGI formats 9 / 10 (R16G16B16A16), 23 /
24 (R10G10B10A2), 26 (R11G11B10_FLOAT), 27 / 28 / 29 (R8G8B8A8, sRGB), 87 / 90 / 91 (B8G8R8A8, sRGB) -- never single-channel or
depth (39-41, 53-57, 60-65). A screen-sized one refused is logged: `conversation backdrop: screen-sized texture P (WxH fmt F, tK
of the back-buffer composite) not taken as a final image: not a colour format` (once per texture in a row, 8 a session) --
verify.md: what samples that t0 is still worth seeing. The backdrop itself (5944C1A4341D9F70 into the fmt 24 UI target) was
skipped on every draw in all four 19:43-19:46 talks.

**The blur: CONVERSATION BACKDROP (hudeye.cpp).**
- Evidence (12-16): the skip logged nothing in any talk (`1 shader id known`, E41C66E462632E51 from 12-14 under the old
  one-sighting rule -- unconfirmed as the backdrop). (1) It compared only the HUD pick's UI target: at 10:00:09 the composite
  read the lighting pass's own RT0 `00000227BF3536A0` for the whole talk while the mod watched the gameplay copy BF36D5E0
  (with two views the UI target is looked for once a minute). (2) At 10:04:33 the UI target was right (picked 10:04:28,
  the lighting wrote it at 10:04:37), yet no skip and no "new in this conversation" line: the backdrop's shader was most
  likely already in the baseline -- learnt outside `g_convUp`, which included menu pages (the vendor's shop 0x18 draws the
  same kind of backdrop) and the 0.5 s after a page closed.
- Changes:
  - (a) FINAL IMAGE: `NoteFinalImage` at every Draw(6) / DrawIndexed(6) into the back buffer (`rtRes == g_back`): the bound
    pixel views' resources that are SCREEN-SIZED (TexInfo `w * 2 == back width` -- an eye, two views -- or `w == back width`,
    in case AER composites a whole-width one; `h == back height`) go into `g_finalSrc[4]` with a tick; `IsFinalImage` =
    pointer match read in the last 2 s. One GetResource per bound view; TexInfo only for a new texture. Log: `conversation
    backdrop: final image P (WxH fmt F, tK of the back-buffer composite) -- the UI target / NOT the UI target` (24 a session).
  - (b) SkipConversationBackdrop's targets: `watched` (ui / ui2) or `finalImg` (never the back buffer itself); the baseline
    `g_convBase` learns on the same set, other screen-sized targets go into `g_eyeBase` (256 each). NORMAL = in either set:
    with the dialogue camera the final image is the lighting's own target, so a gameplay pass that drew there or anywhere
    screen-sized must never be taken for the backdrop (a skipped tone map / copy would break the picture). The not-in-
    baseline skip, the TWO SIGHTINGS learning and the gameplay drop all use that.
  - (c) `g_baseLearn` (set at Present): no conversation / cutscene for 3 s AND `PlayingInWorld()` (in the world, no menu page,
    no cutscene) AND no back menu. The baseline, the TWO SIGHTINGS gameplay drop and `g_convPlayFrames` (the 600-frame
    gate) all go by it; outside it and outside scenes the skip returns before any lock.
  - (d) On the conversation page a known id is skipped on ANY screen-sized target; the not-in-baseline rule stays on the
    watched / final targets; cutscenes: a known id on the watched / final targets.
  - (e) The UI target looked for again 1 s after a scene starts and 0.5 s after it ends (`convRelookAt`: `nextTry = now`,
    `passes = min(passes, 19)`, when the shift is on) -- for the HUD per eye too.
  - (f) `g_convPasses` (per pixel shader, 24 a scene + 16 more into the image you see, under `g_convMutex`; listed image
    first, then the page's, then by draws): where it drew (1 UI target, 2 final image, 4
    other screen-sized), in `g_convBase`, in `g_eyeBase`, known, on the page, draws, skipped. At the scene's end:
    `conversation backdrop: that conversation / cutscene is over -- N full-screen pass shader(s) into screen-sized targets, M
    draw(s) skipped` and one `conversation backdrop:   pixel shader P id I into <targets>: D draw(s), S skipped; on the
    conversation page / outside the page; normal in play: into the image you see YES / no, elsewhere YES / no; known backdrop
    id YES / no` per shader (16 a scene, 400 lines a session). At the start: `conversation backdrop: a conversation began --
    watching UI target ..., final image ...; baseline N shader(s) (+M elsewhere) over F frames of play, K known`.
  - The skip's per-shader `skipped` line: once per shader per scene (60 a session); it was logged on every change of the
    last skipped shader.
  - Bind (RtsUavsDetour / OnSetTargets) also runs while `g_convUp` or `g_baseLearn`: with the HUD per eye off (a cutscene
    with the HUD hidden) the targets weren't followed and the skip compared a stale one.
- Test: one conversation where the blur shows (a first-person profile, "Conversations in third person" on), then one with
  it off. Expect `final image ... NOT the UI target` early in the talk and, at its end, the summary. The backdrop = the
  shader(s) on the conversation page into the final image with 4 Draw(6) per eye per frame; "skipped" > 0 means it was
  removed. If it shows a `YES` under normal in play, real play drew it too (an in-world UI blur?). Optional:
  "Write HUD draw dumps" for the 1.5 s frame (the backdrop's real target and shader).

**PFX_DepthRangeBlur (postfx.cpp DrbScan) is not the visible blur** (no tracked-shader draw, one scan `3 found, 1 hooked`, no
rescan, so the hooked object was asked every window and the game never wanted it on). Robustness only:
- The scan skips its own thread's stack (`GetCurrentThreadStackLimits`): its `vt` / `shadow` locals were the 2 extra hits.
- Hits (16 at most) count when LINKED to a post-process owner (vtable `GRB.exe+4A57B40`, collected by the same pass, 8 at
  most): inside an owner's first 0x800 bytes or pointed to from them. None linked (the owner's layout for this effect is not
  traced): every hit, as before. Log: `depth range blur: H hit(s) of the class vtable, O post-process owner(s), L hit(s)
  linked to one -> N effect object(s): K hooked, A already ours (...; this thread's stack skipped)`.
- Each 30 s window: `asked N, M dropped (S of the asks in a conversation / cutscene)` at log level 1 when M > 0, else
  `asked N, 0 dropped -- the game never wanted it on` at level 2.

Not changed: the DoF and DRB gates (no gate leaves a blur on); the other screen-space blurs (PFX_EdgeBlur `GRB.exe+4A57960`,
PFX_RadialBlur `GRB.exe+4A571B8`, PFX_MotionBlur, GaussianBlur5x5) -- only if the backdrop fix leaves the blur.

### Attachment grip actions, NVG grab, the Cycle vision fix, press arbitration (game.cpp; untested)

Users: "since we have grip slots for attachments on a rifle to move those attachments, we should also allow them to be assigned
actions, such as gripping a scope switches to the alternate, etc." and "I'd also like to be able to swing the NVGs down by
grabbing them, maybe a quick on off grip to toggle the dpad action for them". Plans: scratchpad inv3r/attachgrip.txt A-F and
inv3r/nvggrab.txt A-F, with verify2's attachgrip corrections 1-12 and nvggrab corrections 1-9. Files: settings.h / .cpp,
default_settings.h, game.cpp / .h, hooks.cpp, slotview.h. No game code written or patched; the only game call is the existing
`QueueGameAction` (GRB.exe+1248270 through `CallQueueGameAction`, SEH, validated manager), from GameFrame outside g_ikMutex.

**A. The Cycle vision fix** (settings.h SLOT ACTIONS)
- 0x43 is NOT vision: its only consumer GRB.exe+34CB210 (handler vtable slot GRB.exe+4A268C0) cycles the inventory's category-3
  items through GRB.exe+21948B0. In all 11 game-ADS d-pad-right presses 0x43 was on with no vision change.
- Index 34 keeps id 0x43 and is renamed "Cycle items (d-pad right)" (a saved 34 keeps its meaning).
- APPENDED at 37, after the custom id: "Cycle vision (NV / thermal)" = **0x38** (LIKELY cycleVisionMode: on in every press that
  changed vision). `kSlotActionCount` 38, `kSlotActionCycleVision` 37; the mask / id tables and their static_assert follow.
  SlotGameId / SlotGunHandOnly / GameActionName / EntryVisible recognise the custom id by equality, so 37 needs no new dispatch.
  The next appended slot action (e.g. "Swap headgear") goes at **38** now, not 37.
- A slot queuing 0x38 also calls `nvg::OnDpad(0x0008)` (SlotActionsFrame), so the NVG part learning and the d-pad result line run.
- Still unproven: whether 0x38 alone cycles (the pad always sends 0x38 + 0x43 together).

**B. Press arbitration** (IkShared `gripNow[2]`, `pressTaken[2]`, `pressBy[2]`; `TakePress`, `PressTaker`)
- IkFrame's gun block reads both grips once a frame (`vrinput::GripDown`). BodySlotsFrame uses that same snapshot. Each hand's
  edge is computed per hand; the old single `gripWas` belonged to whichever hand was the off hand.
- A press taken on its edge stays taken until that grip is let go. Precedence within one frame:
  1. an attachment's drag (Move attachments ON);
  2. MANUAL RELOAD's magazine / pouch;
  3. the two-handed grip or the pistol-grip hand switch;
  4. an attachment's action;
  5. (BodySlotsFrame, either hand) the NVG grab;
  6. the body slots.
- This fixes verify2 attachgrip 7. Before, a magazine grab or an attachment drag inside a stomach / chest box also took that slot,
  because only the two-handed grip's hand was excluded.

**C. Attachment actions** (settings.h `kAttachActs`, `kAttachAction`, `kAttachActAim`; game.cpp AttachFrame,
`AttachActionPress`, `AttachActionFrame`, `AttachHoldsLt`)
- The game's switch ids (handler vtable GRB.exe+4A26DB0, update GRB.exe+34CC440; slot = [[gun item +0xD8] +0x88 + 4 * slot]):

  | Choice | Id | Slot | Notes |
  |---|---|---|---|
  | 1 Switch sight | 0x56 | 4 | ADS context only |
  | 2 Muzzle / suppressor | 0x5A | 2 | also bound in gameplay context 0 |
  | 3 Fire mode | 0x59 | 6 | ADS context only |
  | 4 Underbarrel mode | 0x57 | 7 | ADS context only |
  | 5 Rail mode (untested) | 0x58 | 3 | no live context seen: LIKELY does nothing |

- **The choice list** (`kAttachActionNames.names`, 52 values):
  - 0 None, then 1-5 the attachment actions above;
  - 6-15 reserved: empty names, which settings.cpp Adjust now steps over (any Choice row);
  - from the fixed offset `kAttachActSlotBase` = 16, the grip-slot actions passed through, without None and the custom id
    (`AttachChoiceSlotAction`).
  - A passthrough pad button is held while the grip stays down (`g_attachPadMask`, ORed in SlotPadButtons while IkFrame stamps).
    A passthrough game id is queued once. The gun hand's weapon ids are refused, because only the off hand grips attachments.
- **Boxes** (AttachFrame):
  - With Move attachments OFF, every socket with an action gets a box. Its centre is the socket's gun-frame place, cached at the
    2 s re-find (`sockPos`, no per-frame GunBoneInGunFrame), plus this gun's offset, through `s.gunRoot`.
  - Gate: `(FirstPersonFeatures() || kHeadBoneView) && !gInVehicle`, gun in the hands. `s.attachActBoxes`.
  - AttachApply's early-out is unchanged.
  - With Move ON the grips drag as before.
- **The press** (`AttachActionPress`, the end of IkFrame's gun block, off hand only):
  - A free press in an action box runs it at once.
  - A press the two-handed grip took, with the hand in an action box too, runs it only on a release within 0.35 s (a held
    foregrip stays the grip). The Underbarrel box always overlaps the grip box, so it defaults to None (verify2 8).
  - A press the magazine or the pistol-grip switch took never runs an action.
- **The game side** (`AttachActionFrame`, GameFrame, game thread, outside g_ikMutex, never from a Present-driven FrameUpdate):
  - Refused: a menu page; Third Person or a vehicle; the reload GRB.exe+484E0F8 or a switch GRB.exe+4A3A670 already running
    (read from the action watch's last read, `ActionClassRunning`); within 300 ms of the last one; another one running.
  - The ADS signal is the game's input action set (`GameInputActionSet`): [[[GRB.exe+59651C8] +0x2E0] +0x9F0] == 2 FastTuning,
    read the way the vehicle check reads it (verify2 3).
  - In set 2 the id is queued at once. 0x5A is queued at once too.
  - Otherwise, with "Aim briefly to switch", LT is held (`g_attachLtUntil`, renewed each frame, so it expires 250 ms after the
    game thread stops). The id is queued once set 2 shows, within 600 ms at most.
  - 0x5A: with no 4A3A670 and no mode change 300 ms after the queue outside ADS, it goes the aim-briefly way once (verify2 2).
  - No 0x02 queue (verify2 1) and no pad fallback (verify2 9).
  - The watch: the slot's mode, and 4A3A670's start and end.
  - Done when 4A3A670 ends, or 150 ms after a mode change when no switch action is seen, or after 2.5 s (verify2 6). LT is let
    go then, followed by a 300 ms cooldown.
  - `g_attachActRunning` marks the box as held in the view.
- **hooks.cpp AddVrPad** LT line: `!inVehicle && ((AdsWanted() && !ShooterStanceOn()) || AttachHoldsLt())` (verify2 4: the Shooter
  Stance is on by default and must not mask it).
- **Risk** (verify2 12): the forced LT may trigger the game's controller aim-assist snap (GRB.exe+36E7600), which turns the yaw.
  Test with enemies near.

**D. NVG grab** (settings.h `kNvgGrab*`; game.cpp `NvgGrabGate`, BodySlotsFrame, `NvgGrabFrame`; `kSlotNvg` = -2 in s.slotHeld)
- **Bones**: at the skeleton build (IkFrame), `s.nvgBone` holds the bones whose record word 4 low byte is 0x08 (layer 0108) and
  that sit under the Head. They are found by type, never by index: with NVGs, 357 / 358 / 359 under Head 160 (bpvr_bones.txt).
  0109 / 010A are other headgear (verify2 nvggrab 4).
- **The box** (ApplyPoseEdits point 6, the BODY SLOTS block):
  - The anchor is the centroid of those bones. With none, it is the Head + {0, 10, 6} cm, used only with "Also without goggles".
  - The head's frame is the Head's model rotation x conj(reference), applied to the offset rows and to the box rotation.
  - `s.nvgCenter` / `nvgQ` / `nvgHeadOff` / `nvgTick`.
- **Live** (`NvgGrabGate`): the setting, `FirstPersonFeatures()`, `MenuPageId() == 0`, goggles worn (bones or `gNvgModelKey`)
  unless "Also without goggles", and point 6 within 250 ms.
- **The press** (BodySlotsFrame, either hand):
  - It needs an untaken press, not the off hand on the barrel or inside the gun's grip box, and the NVG priority (default 7)
    above the score of the slot under the hand.
  - Then `slotHeld = kSlotNvg`. A release within `NvgGrabTapSec` (0.35 s) asks `NvgGrabFrame`.
  - A longer hold falls through to that slot from then on: its pad mask and its game action (verify2 nvggrab 7). With no slot
    under the hand, it does nothing.
- **The vision** (`VisionMode`, no new atomic, verify2 nvggrab 3): `nvg::ThermalOn() || gThermalWanted` is thermal, else
  `nvg::NightVisionOn()` is NV, else off. The game's cycle is off -> thermal -> NV -> off.
- **The taps** (`NvgGrabFrame`, GameFrame, outside g_ikMutex):
  - Mode "On / off (swing down / up)" (default) targets off from any vision, else "Goggles on =" (Night vision by default). It
    taps through the cycle, waiting for each change, with 150 ms between taps.
  - One retry 700 ms after a tap that changed nothing. That wait counts from the end of the goggles' flip GRB.exe+49B6DE0 when
    it runs.
  - Limits: 4 taps; 2.5 s (4 s once the flip was seen, since the interval with goggles on is unknown, verify2 nvggrab 2). A menu
    page aborts.
  - "Cycle (d-pad right)" taps once, with no retry.
- **Send**:
  - 0 queues game action 0x38;
  - 1 queues 0x38 + 0x43 (T1's second step);
  - both then call `nvg::OnDpad(0x0008)`, which runs the NVG part learning and the d-pad result line.
  - 2 is the pad's d-pad right for 120 ms (`g_nvgPadTapUntil` -> SlotPadButtons; hooks.cpp's d-pad edge calls OnDpad). It is
    NOT sent in input set 2, where the d-pad right switches the sight (verify2 nvggrab 1).
- **The view**: `slotview::kBoxes` 19 (the NVG box last; BodySlotsFrame's static_assert). Held while gripped and for 0.3 s after a
  tap; hover with a hand inside.

**Settings rows**

| Key | Group (column) | Label | Kind / scope | Default |
|---|---|---|---|---|
| `Attach<i>Action` (i 0-4) | Attachments (Weapons) | Action on grip | Choice 0-51, per attachment type (Choice: never per weapon); shown for the selected attachment | Scope 1, Side rail 0, Underbarrel 0, Muzzle 2, Stock 0 |
| `AttachActAim` | Attachments | Aim briefly to switch (outside ADS) | Toggle, global; note `gAttachActNote` | 1 |
| `NvgGrab` | Grip Slots (Weapons) | NVG grab (quick grip on the goggles) | Toggle, global; note `gNvgGrabNote` | 1 |
| `NvgGrabMode` | Grip Slots | NVG grab does | Choice: 0 On / off (swing down / up), 1 Cycle (d-pad right) | 0 |
| `NvgGrabOnMode` | Grip Slots | Goggles on = | Choice: 0 Night vision, 1 Thermal; On / off only | 0 |
| `NvgGrabSend` | Grip Slots | NVG grab sends | Choice: 0 Game action 0x38, 1 0x38 + 0x43, 2 Pad d-pad right | 0 |
| `NvgGrabTapSec` | Grip Slots | Quick grip within | Float 0.10-1.00 s, step 0.05 | 0.35 |
| `NvgGrabNoGoggles` | Grip Slots | Also without goggles | Toggle | 0 |
| `NvgGrabRight` / `Forward` / `Up` | Grip Slots | NVG box right / forward / up | Float -30..30 cm (the head's frame) | 0 / 0 / 0 |
| `NvgGrabWidth` / `Depth` / `Height` | Grip Slots | NVG box width / depth / height | Float 4-40 cm | 16 / 14 / 14 |
| `NvgGrabPriority` | Grip Slots | NVG grab priority | Int 0-10 (slots 3-6) | 7 |

- The NvgGrab rows other than the toggle are hidden while it is off. "Goggles on =" shows only in On / off. These rules sit in
  EntryVisible before the Weapons column's `return true`.
- Every key above is in default_settings.h.
- The AttachMove note (`gAttachNote`) now ends "-- grips move them" or "-- grips run their action".
- The plan's NvgGrabMode order (Cycle = 0) was swapped so that On / off is the default.

**Log lines** (each capped: attachments 300 + 600, nvg grab 600 + 300 + 100s)
- `attachments: gun P action boxes (Move attachments off): Scope = Switch sight, Muzzle device = Muzzle / suppressor; slot modes
  [[item +0xD8] +0x88] a b c d e f g h`. Logged once per gun.
- The press:
  - `attachments: Scope grip (left hand, grip) -> Switch sight`;
  - `... inside the two-handed grip box -- the grip's; a release within 0.35 s runs X`;
  - `... the left hand's press is the magazine / pouch's, no action`;
  - `... -> pad Y, held while the grip stays down`.
- The game side:
  - `attachments: Scope grip (left hand) -> Switch sight: 0x56 queued (in the game's ADS: input set 2 FastTuning; manager P,
    pending 1)`, or `... 0x56 not live (input set 1: no game ADS) -> holding LT (Aim briefly to switch)`.
  - Then `attachments: Scope action: the game's ADS up after N ms (input set 2)`.
  - `attachments: Scope action: frame 1..3 after the queue: 0x56 result R asked A, pending P`.
  - `attachments: Scope action: the game's switch action GRB.exe+4A3A670 running, N ms after the queue`.
  - `attachments: Scope action: slot 4 mode a -> b, N ms after the grip`.
  - `attachments: Scope action done: slot 4 mode 0 -> 1 after 0.xx s (switch action ran 750 ms; sight 2 -> 1) -- LT released`.
  - The other outcomes:
    - `... done -- the switch action ended WITHOUT a slot mode change`;
    - `no change in 2.5 s (the game refused)`;
    - `gave up: the game's ADS didn't come up in 600 ms (...)`;
    - `aborted: ...`.
  - 0x5A outside ADS: `attachments: Muzzle device action: no switch 300 ms after 0x5A outside the game's ADS -> holding LT ...`.
  - Refusals: `attachments: X grip (h hand) -> Y NOT run: the game's reload (GRB.exe+484E0F8) is running ... | a switch
    (GRB.exe+4A3A670) is still running | a menu page is open | 300 ms after the last one | ...`.
  - A passthrough: `attachments: X grip (h hand) -> grip-slot action Y: game action 0x0NN queued`.
- Press arbitration: `body slots: left hand's press taken by <taker> -- <slot>[ / the NVG grab] not taken`.
- NVG grab:
  - At the skeleton build: `nvg grab: the goggles' bones (layer 0108 under the Head 160): 357 358 359 (3 of 596 bones)`.
  - `nvg grab: active | inactive -- <why> (goggles' bones N, NVG pieces ..., anchor ...)`, on each change.
  - `nvg grab: goggles (bones 357 358 359) at +x +y +z cm from the head (right / forward / up, the head's frame), vision V`,
    1.2 s after each vision change (T2: off vs NV should differ by more than 5 cm if the flip moves the bones).
  - `nvg grab: right hand on the goggles (vision off; a release within 0.35 s taps, a longer hold falls through to Right
    shoulder)`, then either `nvg grab: right hand held the goggles past 0.35 s -- no tap; falls through to Right shoulder` or
    `nvg grab: ... held N s, no tap`.
  - `nvg grab: right hand quick grip (0.21 s) -> on / off: off -> night vision (2 taps), sends Game action 0x38 (cycle vision)`.
  - `nvg grab: tap 1: game action 0x38 queued (manager P)`, then `nvg grab: 0x38 frame 1..3 after the queue: result R, asked A,
    pending P`.
  - Then nvg.cpp's own `night vision: d-pad right pressed: night vision off -> off ..., thermal off -> on`.
  - `nvg grab: off -> thermal after N ms (tap 1/2)`, `nvg grab: the goggles' flip GRB.exe+49B6DE0 running, N ms after tap k`.
  - The end: `nvg grab: done -- vision night vision, 2 taps, N ms`, or `still X 700 ms after tap k -- once more`, or
    `gave up: ...`, or `pad d-pad right NOT sent: the game's ADS (input set 2) ...`.

**Test** (one session; First Person Head Bone; Move attachments OFF; "Show grip slots" on helps)
1. A rifle with a magnifier optic: hold LT and grip the scope box with the off hand. Expect, in order:
   - `0x56 queued (in the game's ADS ...)`;
   - the frame-1 bits `result 1 asked 1`;
   - `switch action GRB.exe+4A3A670 running` within ~50 ms;
   - `slot 4 mode 0 -> 1`;
   - `done ... (switch action ran ~750 ms ...)`.
   The optic set flips.
2. The same without LT. Expect `holding LT`, then `ADS up after N ms`, then the step-1 lines with `-- LT released`. Watch for a
   yaw snap with enemies near (aim assist).
3. A suppressor gun: grip the muzzle box outside ADS. Expect `0x5A queued (... gameplay too ...)`, then either the switch
   (`ran ~1.6-1.8 s`, `slot 2 mode a -> b`) or `no switch 300 ms after 0x5A ... holding LT` followed by the switch.
4. Two-handed grip on the foregrip with Underbarrel set to an action: each press gives `two-handed grip: ON` and `... inside the
   two-handed grip box -- the grip's; a release within 0.35 s runs Underbarrel mode`. A hold ends with `-- the grip held N s:
   the two-handed grip's, no action`. A quick re-grip under 0.35 s gives `(left hand, a quick tap on the two-handed grip) ->
   Underbarrel mode`, then a switch or `no change in 2.5 s`.
5. Pull the magazine with the off hand inside a chest box: expect `manual reload: magazine grabbed` and
   `body slots: left hand's press taken by the magazine / pouch -- ... not taken`, and NO `body slots: ... took`.
6. During a reload (X), grip the scope: expect `NOT run: the game's reload (GRB.exe+484E0F8) is running`. With a menu page
   open: `NOT run: a menu page is open`, or no line at all when no pose read runs there. LT is never held in a menu.
7. Move attachments ON: only `attachments: X taken / let go` (drag), no action lines.
8. NVG grab with goggles on (NvgGrabMode On / off): quick-grip the goggles three times, ~2 s apart. Expect:
   - the bones line;
   - `active`;
   - `quick grip ... off -> night vision (2 taps)`, `tap 1 ... 0x38 queued` with result 1 / asked 1, `off -> thermal`,
     `tap 2`, `thermal -> night vision`, `done`;
   - then `night vision -> off (1 tap)`.
   If 0x38 gives result 1 but vision never changes, set NvgGrabSend to "0x38 + 0x43", then to the pad.
9. In game ADS with NvgGrabSend = pad: the grab must NOT switch the sight (`pad d-pad right NOT sent ...`). With 0x38: no sight
   switch (no 4A3A670 line).
10. Hold the goggles longer than 0.35 s with the hand also in a shoulder box: `falls through to Right shoulder` and the weapon
    swap still happens.
11. The T2 `goggles ... from the head` lines for vision off vs night vision: more than 5 cm apart means the box follows the flip.
    If they don't differ, the gear bones aren't animated and the box stays at the goggles' raised place.
12. A grip slot set to "Cycle vision (NV / thermal)": `slot actions: ... game action 0x038 (Cycle vision (NV / thermal)) queued`
    and the vision cycles. A saved "Cycle items (d-pad right)" (34) still sends 0x43.

### Batch 3 integration build (built 2026-12-16 01:42)
- build.ps1 with all four batch-3 sections above: exit 0, 0 errors, 0 warnings (/W3); dxgi.dll 2,307,584 bytes; imports d3d11 /
  USER32 / GDI32 / KERNEL32 only.
- One wiring fix: game.cpp `NvgGrabFrame` -- the run's LATER taps and its retry (`QueueGameAction(0x38)`, GRB.exe+1248270) now
  return early while `t_inPresent` (a FrameUpdate the Present fallback drives), like `SlotActionsFrame` / `AttachActionFrame`;
  only the first tap had that check. No new log line: the run waits, or its budget ends it (`nvg grab: gave up: over the time budget`).
- Cross-checks (no other change needed):
  - Settings table: 672 rows (batch 2: 646; +26 = the four sections' rows), no duplicate key in the preprocessed table, every
    group one contiguous run per column. default_settings.h: every new key present at its code default (P0-P3
    `HbAnimBoostUse` / `HbAnimBoostInteract` = 1; `HandoffUseArms=1`, `HandoffUseArmsSeconds=0.25`, `SeatZeroYaw=1`,
    `SeatTurnSeconds=0.6`, `FollowGameFocus=1`, `Attach0..4Action` = 1 / 0 / 0 / 2 / 0, `AttachActAim=1`, the `NvgGrab*` rows),
    no duplicate keys, chunks 14,433 / 14,383 / 13,405 bytes.
  - EntryVisible: `HandoffUseArms*` (hidden in Third Person) and `SeatZeroYaw` / `SeatTurnSeconds` (Head Bone only) sit before the
    tpRow / GlobalBodyRow rules; the `NvgGrab*` rows before the Weapons column's `return true`; `HbAnimBoostUse` / `Interact` are
    "Adjust animation for:" rows (key[6] not a digit: the part selector passes them; per profile, Head Bone only);
    `Attach<i>Action` under the Attach<digit> selector rule (Choice: not per weapon); `FollowGameFocus` outside Lean's `Follow*` rule.
  - Slot actions: pad 0-14 and game actions 15-35 keep their ids (34 renamed "Cycle items (d-pad right)", still 0x43), custom 36,
    "Cycle vision" 0x38 appended at 37, `kSlotActionCount` 38. The attachment choice: 16 + 36 passthrough = 52 values, 6-15 reserved.
  - `slotview::kBoxes` 19 = 11 slots + 2 gun boxes + 5 attachments + the NVG box (BodySlotsFrame's static_assert). RISK: with every
    box valid that is 114 overlays (6 per box) against SteamVR's 128 for the whole system; typically about 16 boxes are valid.
  - hooks.cpp AddVrPad LT: `!inVehicle && ((AdsWanted() && !ShooterStanceOn()) || AttachHoldsLt())`. `SlotPadButtons` adds the
    attachment passthrough mask (while the slots' stamp is fresh) and the NVG grab's 120 ms d-pad right.
  - Press arbitration: one `GripDown` per hand per IkFrame (`s.gripNow`, the gun block runs on every IkFrame). Takers in order:
    attachment drag, magazine / pouch, two-handed grip, pistol-grip switch, attachment action, then in BodySlotsFrame the NVG grab
    and the slots. The only grip reader outside it is vehicle.cpp's wheel grab, which runs in a vehicle only: attachment boxes are
    off there, but the NVG box and the slots are not. For the slots this was already the case before batch 3.
  - Action-watch kinds:
    - Move = the old special classes (4A32F18, 484B350 / 208 / 490). It drives the boost, ThirdPersonHead and REAL CROUCH through
      `Special()`, which is fresh only (250 ms).
    - Use (4A280A0, 4A27250) gives the boost and `UseArmsShare`. Interact gives the boost only.
    - 4A3A670 (attachment switch, d-pad) is Noise and 49B6DE0 (goggle flip) is unknown, so neither an attachment action nor the
      NVG grab hands the arms to the game.
    - REAL CROUCH's `g_otherClass` (anything but 4845940 / 4A39150) is unchanged.
    - `AttachActionFrame` / `NvgGrabFrame` read `g_running` on the game thread, after `actionwatch::Frame` (MeshHideStep), in the
      same HudScaleFrame.
- Logs to check, beyond the four sections' tests: no `nvg grab: tap N:` line while FrameUpdate is driven from Present (the
  `slot actions: FrameUpdate driven from Present ...` line marks it).

## Batch 2 / batch 3 fixes, item-use hand-off, view steer (2026-12-15 / 16)

### Batch 2 review fixes (built and deployed 2026-12-15 21:57)
- readback.cpp terrain hold: StoreHeld AddRefs the destination too; ReleaseHeldRefs(HeldCopy) releases source and
  destination (DropHeld, ReissueForRead, ReleaseHeldNow); ReissueForRead kind 1 only issues while h.dst is the slot's
  list; PairList drops the held kind-1 copy when the pair changes.
- RealCrouchIk: hold mode needs 2 suspect taps within 450 ms (not sprinting, no special move).
- hgtrace: with no player readable at turn-off it waits up to 60 s; 5000 lines a session, the diff 20 a session.
- Slot taps older than 250 ms are dropped (logged). RestoreStowBone clears the saved bone only after a good read.
  The eyes lookup runs only in the test. slotview: createBlocked after a failed CreateOverlay, cleared when the view
  turns off.

### Batch 3 review fixes (built and deployed 2026-12-16 02:11)
- M1 NvgGrabFrame: Run.tapTaken / bitsRead (result 1 seen in the 3 frames after the queue = the game took the tap: no
  retry, a slow flip only waits); the time budget is checked first (no stale tap after a stall); a frame gap over
  250 ms restarts the wait; the pad send waits 1.2 s before its retry.
- M2 attachment actions: a press the two-handed grip took runs no action unless kAttachActInGripTap
  ("Quick tap inside the two-handed grip runs it", default off).
- M3 left as is: the full-animation strength per part (kHbAnimFull) is the user's own; the boost uses it.
- M4 SceneHeadFramePlace: every candidate bounded at 25 m from the entity's own +0x20 (logged, 20 lines); not in a
  seat unless a cutscene.
- L1 settings Adjust: empty choice names are stepped over only on Attach<i>Action rows.
- L3 AttachActionFrame / NvgGrabGate refuse in a scene / conversation (gSceneView, gTemporaryProfile).
- L4/L5 view steer (below): the rate cap carries the excess (debt, |debt| <= 45 deg); its once-per-hold lines are
  capped per session too.
- L6 stereo.cpp seat zero: seatK / zApplied reset when the Head Bone seat block hasn't run for 0.5 s.
- L9 AttachActionFrame kAimWait: the 600 ms give-up runs before any queue.

### Item-use / interact hand-off (2026-12-16)
- UseArmsShare: kKindInteract also hands the arms over when kHandoffUseArmsInteract ("Interacting (loot, pick up):
  arms to the game", default on). A held grip slot keeps the arms only when its action is not an item use (game ids
  0x1E0-0x1E8, 0x44 / 0x42 / 0x43, or the pad LB); the NVG box (kSlotNvg) keeps them.

### VIEW STEER (viewsteer.h / .cpp, 2026-12-16)
- One arbiter for every caller that may turn the view (our yaw W). Callers: Set(caller, Request) every frame while they
  want it (lapses 250 ms after the last Set), Clear() when done. stereo.cpp UpdateEyesLocked: Pick() once a frame ->
  the highest priority among enabled, fresh requests (equal: the earlier keeps it); the others wait (logged).
- Request kinds: kFollowGameCamera (the game camera's yaw changes into W: cuts over 45 deg not taken unless a teleport,
  the rate capped with the excess carried) and kTurnTo (W toward a yaw at a rate). maxSeconds caps one hold.
- Settings: ViewSteer (master), FollowGameFocus (the focus caller's own), ViewSteerPriorityFocus (0-10, 5),
  gViewSteerNote. Callers: kFocus (game.cpp focuswatch::Frame requests while the module's +0x20 is set, or 0x1A9 as
  the fallback).
- Log lines: "view steer: <caller> has the view (priority p, ...)", "view steer: <caller> waits -- <winner> has the
  view", "view steer: <caller> on (...) -- steering paused", "view steer: <caller>: +x deg adopted (...)",
  "view steer: <caller> off after t s (...)", "view steer: <a> takes over from <b>".
- To add a caller: an id in viewsteer::Caller, its name in kNames, its toggle in CallerToggle, a priority in
  settings::kViewSteerPriority (+ its dashboard row and default), and Set/Clear from where it knows it's active.

## VR HUD foundation (2026-12-16)

User: "X to Loot" popping up on the secondary hand (where X is), "right stick to carry" above the primary hand, a compass that
can point to world markers / objectives with a pick of which one, and the ammo on the top of a magazine, readable by pulling the
magazine out. Plan: scratchpad hudr/design.txt, research hudr/prompts, ammo, markers, overlays, uielems, with the corrections in
hudr/verify1 and verify2. Built 2026-12-16; untested in game.

**Rules kept.** The game is only READ (game.h Read / ReadBytes, SEH-safe). Nothing in GRB.exe's image is written or hooked; the
ammo counters are never written (the game's load quarters a magazine it finds tampered with). The only game calls are two
getters: the capacity GRB.exe+214A890(item, 0) and the weapon data GRB.exe+2147170(item). They run from hudsrc::Frame
(HudScaleFrame, game thread, outside g_ikMutex), never from a Present-driven FrameUpdate (`game::InPresent()`), with their
object chain checked first and each call in its own `__try`. The first fault turns both off for the session. GRB.exe+2146F40 is
never called. The game's own HUD is not changed in this build, and world markers are never touched or hidden.

### Modules
- **hudsrc.h / .cpp** (game thread): reads the prompts, ammo and markers, builds a `vrhud::Snapshot` (OpenVR axes) each frame and
  calls `vrhud::Publish`. No IVROverlay calls, no GDI. It also owns the watches and the two dump buttons.
- **vrhud.h / .cpp** (its own thread): copies the snapshot, decides what shows where, draws the panels with GDI into its own
  D3D11 textures and hands them to SteamVR. No game memory.
- **vr_input** (VR worker): `PadButtonHand(gameBit, &hand, &label)` (any thread), `RequestOriginsReport()` (serviced in
  `Update()`, IVRInput stays on the worker), `SetRenderModels()`; `g_profilePub[2]` is set in RefreshControllerTypes.
- **vr_runtime.cpp** RunSession: `vrinput::SetRenderModels(...)` after `vrinput::Init`; `vrhud::Start(screen.overlay, system,
  compositor)` after `slotview::Start`; `vrhud::Stop()` before `slotview::Stop()`.
- **game.cpp** hooks (exact-string edits; +42 lines):
  1. `FireGateFrame` top (under g_ikMutex): `hudsrc::NoteGun(item, comp)` -- two atomics and a tick; a 0 item is ignored.
  2. `ManualReloadFrame`, right after `const Xf seatML`: the scope-exit struct `HudMagPublish` calls `hudsrc::NoteMagazine` on
     every way out after that point (the earlier exits publish nothing; hudsrc drops a magazine not noted for 150 ms).
     - mode 1 = `(kPulling && movedOut) || (kEmpty && magInHand)` (the old one out), 2 = `kHolding` (a new one from the pouch),
       0 otherwise;
     - valid = `magFollow && mode && r.haveGrab && s.target[off].ctrlValid`;
     - `magML = hand * r.grabOff * XfInv(moveInMag)`: the gun-axes frame at the magazine's seat point as the hand holds it
       (verify2 ammo correction 3, not the bone's own rotation);
     - `rel = XfInv(XfOf(ctrlPos, ctrlRot)) * magML`: in the off-hand controller's frame (the controller itself, without the
       hand settings: IkHand ctrlPos / ctrlRot). Both are in the character frame, so rel stays constant while held.
  3. `IkFrame`, right after `BodySlotsFrame(s, player, frame.rot)`: `hudsrc::MagazineWorld(frame.rot)` (the World-attach pose:
     QuatRotate(frameRot) then `stereo::WorldToTrackingRel`, BodySlotsFrame's conversion; outside hudsrc's leaf lock).
  4. `HudScaleFrame`, after the IN-GAME HUD ONLY block: `hudsrc::Frame(stereo, hudShown)`. At that point `hudShown` is already
     `why == 0` (HUD manager shows the HUD, no back menu, no menu page). The "no UI manager" early return publishes nothing, so the
     panels hide when the snapshot goes stale.
  5. `bool InPresent()` next to `SetInPresent` (declared in game.h).

### Data flow and locks
1. IkFrame (game thread, g_ikMutex held): NoteGun (atomics), NoteMagazine (leaf `g_magMutex`, copies only), MagazineWorld
   (`g_magMutex` for the copy, then stereo's `g_w2tMutex` outside it).
2. HudScaleFrame -> `hudsrc::Frame` (game thread, g_stateMutex held, outside g_ikMutex): the reads, the getter calls, then
   `vrhud::Publish` -- one struct copy under the leaf `g_snapMutex`.
3. The HUD thread (`vrhud::ThreadProc`), every 33 ms (8 ms while the count is World-attached):
   - copies the snapshot;
   - every 1 s, the controller roles (`GetTrackedDeviceIndexForControllerRole`) and `GetTrackingSpace`;
   - reads `LatestHands` / `LatestHead`;
   - plans visibility, content and placement;
   - draws and uploads only the panels whose content key changed, outside every lock;
   - then takes `dashboard::OverlayMutex()` once, only if there is an IPC call to make (create / destroy, flags, width,
     `SetOverlayTexture`, transforms, alpha, show / hide).
4. IVROverlay is never called from the game thread. IVRInput calls stay on the VR worker.

### The snapshot contract (vrhud.h; everything in OpenVR axes)
- Rig poses (x right, y forward, z up) are converted with `vrhud::RigToOpenVr`: a point (x, y, z) -> (x, z, -y); a rotation is
  conjugated by that basis (qC = -90 deg about X), q -> (x, z, -y, w), so the converted frame is the same physical frame. This
  matches PoseFromOpenVR (controller +X / -Z / +Y = rig right / forward / up) and slotview's `toVr`.
- `prompt[kMaxPrompts = 8]` (third pass 2026-12-16; was `prompt[4]` with `label[4]`, `verb[24]`): `{valid, id, padBit, hand,
  label[8], verb[32], hold, dim, progress, source}` in priority order, at most `kMaxPromptsPerHand` = 3 per hand (hudsrc keeps to it,
  vrhud draws the first 3 of a side). hand -1 or an empty label = vrhud asks `PadButtonHand` itself. padBit may be the HUD-only
  pseudo bits `vrinput::kPadBitLT` 0x0400 / `kPadBitRT` 0x0800. progress < 0 = not known. source: `kPromptSourceTable` /
  `Store` (0x41) / `Asked` / `Legend` (0x40).
- `ammo`: `{valid, count, reserve, predicted, plusOne}`.
- `mag`: `{valid, mode, rel[3], relRot[4], worldValid, trk[3], trkRot[4]}`. Origin at the magazine's top (seat point); axes
  +X = gun right, +Y = gun up (out of the top), +Z = toward the stock. rel / relRot: in the off-hand controller's frame; trk /
  trkRot: tracking space. vrhud puts the count `VrHudAmmoUpCm` along +Y and turns it RotX(-90 deg): facing +Y, the text's up
  toward the muzzle.
- `compass`: `{valid, target[3], north[3], distM, label[40]}`. target = tracking-space position; north = `RigToOpenVrVec(WTT(p +
  world Y) - WTT(p))`, only its horizontal part is used.
- `tick`, `stereo`, `inGame`.
- Cross-checked at integration: hudsrc fills every field vrhud reads, in OpenVR axes.

### Offsets and game data
**Prompts** (`PromptFrame`; THIRD PASS 2026-12-16, built, untested in game)

User: "did not pick up A for climbing over things and such, did not pick up Y for focus, and while X worked for looting and so
did Right Stick, X for vehicle interaction did not appear. Every button prompt should appear". Research: scratchpad
trace2/prompts.md with verify.md's corrections. The first build showed the five ids of a fixed table from the asked bitmap
alone; a bit there only says some code polled that action this frame. Everything below is READS on the game thread (hudsrc::Frame,
under stereo's g_stateMutex as before), lock-free and validated; no game call, no hook, nothing written; no new lock.

- Input action manager `[GRB.exe+5A67238]`, used only if its vtable == GRB.exe+46BAA80 and byte +8 != 0. The asked bitmap: +0x688,
  21 dwords (672 ids), one 84-byte ReadBytes a frame (its update GRB.exe+12338E0 clears it; IsActive GRB.exe+124CA10 sets a bit).
- **Four sources, merged in this order** (up to 3 a hand, 8 in all; the same button with the same id or verb once):
  1. **A, property 0x41** of the HUD data store `store = [[GRB.exe+5B5D628]+0x88]` (getter GRB.exe+3939C0; the HUD manager's vtable
     GRB.exe+4876A80 checked): the player-state prompts the game's own prompt widget draws (GRB.exe+33EEE70 -> +33FF0F0 ->
     +34041E0). Published with ctx 0x28 by GRB.exe+35EC500 from a per-character prompt owner (vtable GRB.exe+4A32210; update
     +360C3F0, clear +36082A0) whose records come from AddPrompt GRB.exe+35F21B0 (20 call sites in 19 functions; focus
     GRB.exe+350D950 -> 0x1A9; the ids `kStorePromptIds`: 0x1A9 0x10A 0x10D 0x108 0x109 0x124 0xC3 0xC4 0x52 0x5E 0x5F 0x106 0x183
     0xE 0x12 0x18 0x1AA 0xD; GRB.exe+34DCAC0 adds one with no constant id). In the game's order, shown while listed.
  2. **W, the asked bitmap** for world interactions (asked only while available): a candidate is a fixed-table id, or an id with a
     descriptor in the hint table's context 0x28 that is not in the current context signature's baseline. Never an id the store
     owns while 0x41 reads (`kStorePromptIds`, an id listed there). Debounce: asked in the last 6 frames or 250 ms. Order: the table's
     rows, then the rest by id.
  3. **T, the fixed table** (`kPromptIds`): always W candidates when asked (never baselined); the button when the action has no
     pad binding in the pushed contexts; the verb when the game's text can't be read (verbs for other ids: `kVerbs`, below).

     | Id | Pad bit | Verb | |
     |---|---|---|---|
     | 0x16F | X 0x4000 | Pick up | a weapon on the ground; class GRB.exe+4A3A428 |
     | 0x100 | X | Interact | loot / short pick-up; classes GRB.exe+4848008 / +4847B50 |
     | 0x102 | X | Release | while carrying (input tag RELEASE, X; was "Use" until 2026-12-16 evening) |
     | 0x104 | RS 0x0080 | Throw | while carrying (input tag "Throw", RS in context 0; was X "Use" until 2026-12-16 evening) |
     | 0x103 | RS 0x0080 | Carry (hold) | a body near |
     | 0x11 | X | Enter / Exit | the vehicle; GRB.exe+2B56390 SetInteractionAction(0x11); new in the third pass |
     | 0x1A9 | Y 0x8000 | Focus (hold) | the 0x41 list's own; this row is its fallback while the store can't be read |

  4. **L, property 0x40** (the context control legend; row `VrHudPromptLegends`, default on, lowest priority): built by
     GRB.exe+2AB9110(ctx) from the hint table (ctx 0x37 'HumanInTurret' from GRB.exe+22F8970, 0x38 from GRB.exe+2A09250; cleared to
     ctx 0xA9 by GRB.exe+2A64CB0; GRB.exe+2AB92B0 sets a given list); drawn by GRB.exe+33EDE90 / +33FA4D0. ctx 0xA9 = none.
- **The list reader** (`ReadList`, never locked): store+0xC = the reader / writer word (readers in the low 20 bits, a writer adds
  0x100000; +0x10 writer thread, +0x14 recursion). Skip the frame when `& 0x7FF00000`. holder = `[[store] + id*8]`, V = `[holder]`,
  V's vtable GRB.exe+48DC478 (the setter GRB.exe+2A499D0 allocates a new 0x20-byte V and frees the old), V+8 ctx (0x41: 0x28, or
  0xA9 = empty), V+0x10 the entries, u32 V+0x18 (count = >> 16), at most 16, copied in one read. Each 0x40-byte entry (copy
  GRB.exe+2A4E110): +0 hold (the source's float +0x40 over the threshold DAT_7ff61ba16968 = GRB.exe+4556968), +1 / +2 / +3 flags (+2: two qwords at
  +8 / +0x10), +0x18 the descriptor's handle, +0x20 the verb override (a bare wchar*), +0x28 the object's name, +0x30 the icon,
  +0x38 the style (0x5748D47D normal; 0x5C48631B when source +0x3C == 4, 0x5FC51A05 when source +0x4E -- meaning unknown, drawn
  dimmed), +0x3C the hold progress 0..1 (normal style only). After every pointer is followed: the lock word (no writer), the holder
  (still V) and V's vtable / ctx / entries / count read again (verify's ABA note); a change = the last list kept, read next frame.
  30 skipped frames in a row or 10 failed reads = the list unused (logged with the reason).
- **The descriptor R** (Resolve: p = the handle record, valid while int [p+0xC] < 0, R = [p]; the null handle GRB.exe+5968418):
  +0x18 the action id, +0x28 a secondary action (valid while u8 +0x30; 0x26E none, GRB.exe+2A93160), +0x2C the verb's loc id,
  +0x30..+0x34 flags. A secondary action becomes a second prompt with the same verb on its own button.
- **The hint table** `[GRB.exe+5B615D0]` (lookup GRB.exe+2A8ECD0(out, ctx, id), list builder GRB.exe+2A8EE70): +0x18 = 16-byte records
  {int ctx, qword handle list at +4, u16 count at +0xE}, the record count u16 at +0x22, ctx < 0xA8; the match is R+0x18 == id (the
  first). Context 0x28 = the interaction prompts (0x11 / 0x103 GRB.exe+2B56390, 0x103 GRB.exe+301B050, 0x10B GRB.exe+2AFDC00, every
  AddPrompt id). `g_hint.d[id]` = context 0x28's descriptor per id, rebuilt when the table / its list / the count changes (checked
  every 1 s). "Has a ctx-0x28 descriptor = promptable" is an inference (verify 5).
- **The context signature**: the pushed layers `[mgr+0x718]` (12-byte records {qword context list, u16 count at +0xA}, the count u16
  at `[mgr+0x722]`) top-down, each layer's contexts last to first (GetBinding's order); a context's id at +8. FNV-1a over (layer,
  id); taken as current after 3 frames in a row. The manager's lock +0x730 is not taken.
- **The baseline** (per signature, `g_base.known`): learnt in the first 2 s of each appearance (asked in >= 90% of at least 10
  frames) and unioned into what that signature learnt before; then 10 s windows add ids asked in >= 98% of their frames (>= 50) and
  drop ids asked in none. The fixed table's ids are never baselined. Until a signature has learnt, only the table's ids are W
  candidates. Cost: an interaction the table doesn't know, stood at for ~10 s, is baselined until a window passes without it.
- **The seat's 0x11** (`SeatRule`): 0x11 is enter AND exit (verify: X with 0x11 on in the seat -> "vehicle: off the seat" 0.6 s
  later). On foot (`vehicle::CurrentPhase() == None`) "Enter". Seated, the first 2 s of each boarding (`vehicle::AttachCount`)
  count the frames 0x11 is asked: >= 90% = asked every seated frame -> not shown seated (`prompts: vehicle seat: 0x11 asked in N
  of M frames ...`); else "Exit" when asked. Boarding / leaving: not shown. A 0x41 / 0x40 entry for 0x11 (the game shows it):
  no seat rule, the game's own override when it has one ('DRIVE' + object 'Trail TX' on foot, hold 1, 19:29 session), else
  "Enter" / "Exit" by phase (2026-12-16 evening; before, the override was replaced). The seat rule logged verdict 1 (asked every
  seated frame) in all five boardings of the 19:29 session, so a seated Exit can only come from a 0x40 / 0x41 entry; ctx 0x2D
  (the driver legend) has a 0x11 descriptor with loc 23725 (ctx 0x28's is 25988: likely exit / enter).
- **The button** (`PadForAction`, GetBinding GRB.exe+12458A0's walk read only): the snapshot of every pushed context's 32-byte entries
  ({u32 id, +4 qword binding list, u16 count +0xE, +0x10 the current binding}; copied at a signature change and every 1 s), top-down,
  in each the first entry with the id, its first binding with device +0x14 == 0 (the pad: the UI icon code GRB.exe+2B112C0 asks 0)
  or 3; none = the next context down. Blockers (+0x28 vt+0x18) can't be evaluated without a call: ignored. The binding's inputs
  (GetInputDescription GRB.exe+256D700): +0x90 -> list +0x50 (u16 count +0x5A), the input whose device +0x14 is the binding's (3:
  0) -> pad codes +0x38 (u16 count +0x42). +0x80 = the LB / RB swap flag (0xE0 on every binding seen; dumped, not followed).
  **Pad codes (VERIFIED 2026-12-16 evening on the 19:29 session's bpvr_input_bindings.txt; the first guess A B X Y / LB LT RB RT
  was wrong):** the pad name table GRB.exe+4569DC0's Button1..4 = **A X Y B** (clockwise from the bottom), ShoulderLeft1 / 2 =
  **LT / LB**, ShoulderRight1 / 2 = **RT / RB**: 0 A 0x1000 (VAULTPARA 0x0D, SKYDIVE 0x10C, menu ACCEPT 0x73, driver HANDBREAK
  0x27), 1 X 0x4000 (RELOAD 0x5F, INTERACT 0x100 / 0x16F, INTERACT|EXITVEHICLE 0x11, RELEASE 0x102, WATERREFILL 0x1AA), 2 Y 0x8000
  (FOCUSCAMERA 0x1A9, SWAPWEAPON 0x3B, SWAPHANDGUN 0x41), 3 B 0x2000 (CROUCH 0x08, ROLL 0x0C, SWIMUNDERWATER 0x120,
  SLIDEDOWNLADDER 0x183, STOPCONVERSATION 0x106, menu BACK 0x77, passenger EXITSP 0x12 / SWITCHSEAT 0x13 in context 3), 4 D-pad
  down 0x0002 (binoculars 0x37), 5 left 0x0004, 6 up 0x0001 (drone 0x4B), 7 right 0x0008 (NV 0x38), 8 Back 0x0020 (map 0xDE), 9
  Start 0x0010, 10 LT (pseudo 0x0400; AIM 0x02), 11 LB 0x0100 (USESELECTED 0x4D..0x51), 12 RT (pseudo 0x0800; FIRE 0x04), 13 RB
  0x0200 (SHOLDCAMERA 0x71, OPENFASTWHEEL 0x191), 14 LS 0x0040, 15 RS 0x0080 (Throw 0x104, driver LOOKBEHIND 0x1F); the stick
  directions 0x28..0x2F no button. Two codes = a chord: the shoulder / trigger is the modifier, two of a kind keep the second as
  the button (SOFTSKILL 0x184 = 11 + 13 = "LB+RB"; 0x26A = 13 + 1 = "RB+X"; photo mode 0x208 = LS+RS).
  `CheckMapping` (2026-12-16 evening: LOG ONLY): a majority over the known ids asked this frame with a single-code binding --
  0x5F X, 0x08 B, 0x3B Y, 0x10C A, 0x02 LT, 0x04 RT (polled every frame on foot, so it settles at once), 0x16F / 0x100 / 0x11 X,
  0x103 RS, 0x1A9 Y, 0x0D A -- decided once 3 were seen: `prompts: button mapping verified | differs from the default layout
  (rebound controls?): N of M known actions bound as the default layout: 0x5F X ... -- logged only`. It never disables the walk
  (the old first-mismatch verdict hid every non-table prompt for the rest of the 19:29 session, and it would flag a rebind).
  `ButtonFor`: the binding whenever found with a button, else the table's, else (no pad binding at all) **the tag sibling**:
  the first other id with the same first input tag that has a pad binding (`TagSibling`, per binding snapshot; logged once per
  id `prompts: 0x18 has no pad binding in the pushed contexts: its input tag PING is shared with 0x17, bound to A ...`; how =
  "tag sibling 0x17 (PING)"). For 0x18 'SYNC SHOT' (a 0x41 entry, unbound in context 0, bound to A only in input contexts 15 /
  30; tag PING = 0x17's, A in context 0) -- an inference: that the game's widget names the button by the tag isn't proven. No
  button = not shown (`prompts: 0x.. "verb" isn't shown: no pad button (why)`, once per id).
- **The verb** (`ChooseVerb`, 2026-12-16 evening order): the entry's +0x20 override (the game's 'DRIVE', 'CLIMB', 'CLEARED HOT',
  'SYNC SHOT' -- kept, also for 0x11), else 0x11's "Enter" / "Exit" by the vehicle phase, else `LocText(R+0x2C)` (plain or bank),
  else the table's verb, else `kVerbs` (verb-only rows, apart from kPromptIds so the candidate / baseline rules don't change: 0x0D
  Climb, 0x12 Exit, 0x13 Switch seat, 0x18 Sync shot, 0x1F Look behind, 0x26 Brake, 0x27 Handbrake, 0x2A / 0x2F Lights, 0x33 Order
  assault, 0x5F Reload, 0x106 Leave, 0x120 Dive, 0x124 Stop, 0x183 Slide down, 0x1AA Refill water ...), else the first input
  tag's name (`TagName`, cached; title case, '_' as a space), else "Use". Its source is logged with the prompt ("verb by ...").
  `LocText` = GRB.exe+12842F0's lookup read only (the game's loc function GRB.exe+13D7CC0 is never called: it allocates game
  strings): mgr `[GRB.exe+5A673A0]`, skipped while `[mgr+0xD0] != 0`; tables `[mgr+0x28]` (u16 count +0x32), T = Resolve; first
  pass: the FIRST table with U = Resolve(T+0x40) -- an id in U's sorted int array (+0x10, count +0x18 & 0x3FFFFFFF) has no text;
  second pass: S = Resolve(T+0x28) / Resolve(T+0x30), S+0x18 = 16-byte {wchar* text, int id at +8} sorted by id, count [S+0x20] &
  0x0FFFFFFF, binary search. `[S+0x20] == 0`, or not found = **the compressed bank** of the same S (below), then the next S.
  Text into CP-1252 (other scripts: the next fallback), [tags] / <markup> / {placeholders} / %s stripped. Cached per loc id
  (4096). The lock +0xA0 not taken. (In the 19:29 session the plain arrays gave nothing for all 57 hint descriptors.)
- **The compressed bank** (`BankText`, GRB.exe+1299160 ported read only, 2026-12-16 evening; analysis/pr_locdecode.txt): data =
  `[S+0x28]`, int `[S+0x30]` (0 = none; taken as the byte size only when it covers the tables, else page checks only). All values
  big-endian: u16 thr at 0, u16 n at 2; dictionary nodes k = 0..n-1 {u16 a, u16 b} at 4 + 4k; the block count u16 at 4n + 4;
  12-byte blocks {u32 firstId, u32 textOff, u32 idxOff} at 4n + 6. The id's block = the last with (int)(id - firstId) >= 0, rel =
  id - firstId < 0x10000. Index at idxOff: {u16 count, u16 end0, then {u16 rel_i, u16 end_i}}; rel 0 = text bytes [0, end0); else
  lo = 0, hi = count, while hi - lo > 1: mid = (lo + hi) / 2, u16 #2mid+2 <= rel ? lo = mid : hi = mid; need lo < count and u16
  #2lo+2 == rel; the string = [u16 #2lo+1, u16 #2lo+3). Byte codes over text + [start, end): b < thr: b; b == 0xFF: (b2 << 8) |
  b3; else (b << 8) - thr * 0xFF + b2 (u16); then + 1. Expansion: node {a, b}: b != 0 = push a, follow b; b == 0 = emit the
  character a, then pop (empty: the next byte code). Bounds: code < n (node n would be the block count -- OPEN: confirm on live
  data), stack 1024, 128 characters (more: cut), 512 text bytes. The dictionary and block table cached per (S, data, size), at most
  16 banks. Logs: `prompts: loc bank of S P: N dictionary nodes, B blocks (ids from F), thr T, ...` / `... : <why> -- its texts
  aren't read`, the first 12 decoded `prompts: loc bank: id N -> 'text' (B bytes, C characters; S P)`.
- `PadButtonHand`: undoes Update's mirror swap (A<->X, B<->Y, LS<->RS, LB<->RB when `gWeaponHand == 0 && kMirrorControls`), then
  the hand from kPadActions' default path (Touch / Index), or the WMR / Vive wand / Steam Frame layout table; LB -> left, RB ->
  right; the pseudo bits LT -> the off hand, RT -> the gun hand (Update's trigger rule; labels "LT" / "RT"). Labels A B X Y LS RS LB
  RB, D-pad double presses 2xY / 2xA / 2xX / 2xB; on Index the left hand's X / Y show as A / B. False for Start and Back. A binding
  changed in SteamVR's binding UI is not followed (the report's origins show it).
- vrhud: up to 3 rows per hand on a 512 x 192 canvas (rows centred); a hold prompt: the glyph 21 px, a dim ring round it and the
  progress arc in amber (when known), "Hold: " in front of the verb unless the game's text starts with "hold"; dimmed = glyph and verb
  halfway to the plate. The content key carries hold / dim / progress in 5% steps.
- **Settled by the 19:29 session (2026-12-16 evening):** climb / vault = **0xD** (VAULTPARA, A), a 0x41 entry with the override
  'CLIMB' (loc 23728, R+0x30 = 00 00 01 01 01 -- the only ctx-0x28 descriptor with +0x34 set; AddPrompt from GRB.exe+3537700;
  asked too, but the asked path leaves it to 0x41); the old candidates 0x108 0x109 0x10A 0x10D 0x124 are not it (0x10C = SKYDIVE,
  0x10D = PARA). The vehicle on foot = a 0x41 entry for 0x11 ('DRIVE', 'Trail TX', hold). 0x40 was ctx 0xA9 (empty) on foot. The
  pad code numbering (above). The plain loc arrays held none of the prompt texts (the bank decoder followed). The input tags (469
  actions named). The seat rule: 0x11 asked every seated frame. The baseline: the same 62 ids in all six dumps.
- **Open**: whether the seated legend (0x40, hint ctx 0x2D) or 0x41 lists 0x11 / 0x12 (a seated "Exit": one dump seated as driver
  and one as passenger); whether the bank's first decoded texts are right (the dictionary bound code < n; the language); whether
  the game's widget names 0x18's button by the tag (the tag sibling); whether a low vault is 0xD with another override and what
  R+0x34 = 1 means; the styles 0x5C48631B / 0x5FC51A05; which HUD element draws the world interactions; binding +0x80 (0xE0
  everywhere); whether a prompted id resolves to a lower, blocked context's binding.

**Ammo** (`AmmoFrame`; item and comp from NoteGun, fresh 150 ms, 1 s while a magazine is out)
- `Dec(rec)` = GRB.exe+1A52020: byte pointers at rec+0 / 8 / 0x10 / 0x18 (re-read every time), key at +0x20; bit j of byte m is
  value bit 4j+m, then XOR the key. Each value read twice, kept only if both agree and lie in 0..999.
- Slot 0 only: mag0 = Dec(item+0x1E8), ch0 = Dec(item+0x198) (GRB.exe+21448F0: +0x1E8 / +0x198 + cur * 0x28). The last good pair
  is kept for 500 ms.
- Slot records (GRB.exe+2142DC0 writes, refresh GRB.exe+21A2B90): `Resolve(comp + 0x290 / 0x2C8 / 0x300) == item` picks the
  record at comp+0xC8 / 0x318 / 0x110; u16 +0x40 = reserve, u8 +0x42 = rounds in the gun. "agrees" = +0x42 == mag0 + ch0. Records
  can be stale after an equip (verify2 correction 8).
- Capacity GRB.exe+214A890(item, 0) = `[Resolve(item+0xD8)+0xC8]` vt+0x38(slot); result masked to u16, accepted 1..200. Checked
  first: S = Resolve(item+0xD8), `[S+0xC8]`, its vtable and slot +0x38 inside GRB.exe (SizeOfImage from the PE header).
- Weapon data GRB.exe+2147170(item) = S vt+0xB8 (checked the same way): data+0x250 != 0 = bolt / pump (the shot takes the
  chamber, "+1" when ch0 > 0), +0x358, +0x24C (logged).
- Calls: at an item change, when a new magazine enters the hand, then every 2 s while a magazine is out or Ammo watch is on.
- The fire slot chain (GRB.exe+36974B0 = firing interface vt+0x140) is only logged: fc = Resolve(item+0x190), interface fc+0xA8
  (vtable GRB.exe+4A3D968), A = Resolve(fc+0xA8+0x38), B = Resolve(A+0x1F8), C = Resolve(B+0x78); 1 when C+0x104 and B+0xA8.
- Which count: mode 1 = live mag0 (firing is blocked during a reload and the refill comes at the seat). Mode 2 = predicted
  min(cap - ch0, reserve) (the load's discard rule, GRB.exe+218CD60); it switches to min(cap - ch0, mag0 + reserve) only once a
  seat has shown the game keeps the old rounds. Mode 2 shows nothing without the capacity.
- Reserve-fed guns (verify2 correction 6: the cycle GRB.exe+2187B30 takes the round from the reserve when +214A8C0(item) == 0):
  mag0 == 0 while the record's rounds in the gun > ch0 for 500 ms hides the count until mag0 > 0.

**Markers** (superseded 2026-12-16 second pass: see "Marker manager layout + compass scan (2026-12-16 second pass)" below. The
first build's scan rejected any list over 1024 entries, so in the open world it never succeeded and only north worked.)

**Marker manager layout + compass scan (2026-12-16 second pass)** (research trace2/markers.md with the corrections in
trace2/verify.md; user: "Compass points north but never at any hud markers. I put a mission objective, a map beacon, and a
weapon aim marker and did the write marker list" -- the log said `marker list NOT written: over 1024 markers`)
- Manager `mgr = [GRB.exe+5B5D700]`, one instance: made by GRB.exe+2510450 / +24F64C0 (vtable GRB.exe+4879FD8), zeroed by the
  destructor +25179F0 and the teardown +2800400.

  | Offset | Field |
  |---|---|
  | +0x10 | pending handle array (u16 count +0x1A); register GRB.exe+25C4E30 only queues here and returns -1 |
  | +0x1C | free-id array, u32 ids (u16 count +0x26) |
  | +0x48 | record pool blocks (u16 count +0x52); 0x38-byte records from GRB.exe+24F8C90 |
  | +0xA0 | u64 pointer to the list: an array of 8-byte pointers to records |
  | +0xA8 | u32: capacity bits 0-13, flags 14-15, count 16-31 (the game reads the count as `MOVZX word [mgr+0xAA]`) |
  | +0xB0 + t*8 | widget handle per type (5 types) |
  | +0xD8 / +0xDC / +0xE0 | spin word (1 = held) / recursion depth / owner thread (TEB+0x48, -1 when free) |
  | +0xF0 | frame counter |
  | +0xF4 | "widgets 0-2 present" (GRB.exe+25C32C0); new markers are taken in only while it is set |
  | +0x108 | handle record of the marker the CAMERA LOOKS AT (in the sub-object at +0xF8; 2026-12-16 evening: not the route -- see "Looked-at marker" below) |

- The list holds EVERY registered marker, the world map's places included: thousands in the open world. The game grows it up
  to 0x3FFF (append GRB.exe+25F4620; a fatal path at 0x3FFF). It is DENSE: the per-frame update GRB.exe+25BAE60 (thunk
  +2502E40, under the lock) first compacts -- GRB.exe+25F4C00 sorts the free ids and RemoveAtSwap GRB.exe+19DA60 moves the
  LAST record into each hole, writing the new index to rec+0x34 and M+0x1EC -- then appends the pending markers (rec+0x34 =
  M+0x1EC = index, the u16 at +0xAA incremented). A dead entry lives only between unregister GRB.exe+25EB9D0 and the next
  compaction, and retire GRB.exe+2ABA180 has already set its M+0x1EC = -1.
- Record (0x38): +0x00 handle record h (M = [h] while `[h+0xC] < 0`); +0x08 + t*4 u32 style id per widget type (0xA9 = none;
  written by GRB.exe+25302A0 and +25E4D20); +0x1C + t*4 i32 item index in widget t (-1 = none; GRB.exe+25DDEF0, from the widget
  add +3469D60 / remove +346A110); +0x30 u8 update phase (frame % 15); +0x31 u8 dirty; +0x34 u32 its own list index. Widget
  types: 0 = 3D world markers, 1 = compass / minimap (LIKELY the top compass bar: its item update +345FC50 reads both the
  heading +55BAD98 and the zoom +55BAD94), 2 = world map.
- Marker M: +0x10 float4 world position (z up); +0x78 desc (styles at desc+0x80 / +0x90 / +0xA0, getter +2A921E0; desc+0x1C the
  icon id, mirrored at M+0x114); +0xF0 owner handle; +0x114 icon; +0x181 + t*0x14 in-range byte per widget (+2ABA160; compass =
  M+0x195); +0x1D4 area radius, +0x1D8 / +0x1DC the game's 3D / horizontal distance; +0x1EC list index; +0x1F0 place index (kind
  2: into [GRB.exe+5B5D5A8]+0x188, stride 0x40); +0x259 source kind (below); +0x25C..+0x25E unknown (+0x25E 0x11 / 0x10 on
  places, 0x1A on the beacon; the dump lists them); +0x25D area type (2 = area); +0x25F bit 0 registered, bit 1 ACTIVE
  (register sets it when desc+0xD4 is under the threshold, else later via +2ABA950; retire clears it; the widget item loop
  +344BE90 drops the items of a marker without it), bit 3 TRACKED (2026-12-16 evening: set only on the tracked mission's point
  + area, moving with the menu's track presses; every other marker 03 / 83), bit 7 a view / frustum bit (set about -55..+55
  deg ahead and the same behind, clear at the sides).
- M+0x259 source kind (from the route set-up +25DBF90; 2026-12-16 evening, from the 19:29 session's 7 Erewhon dumps): 0
  compass-only markers with no owner (icon 0x2C, on the surface: vehicles / helipad?); 1 entity-owned (owner Resolve(M+0xF0)):
  people (icon 0x7 AI teammates / 0x1 players, NPCs; the marker 1.4-1.8 m above its owner), the aim PING (icon 0, world +
  compass styles; its owner a spawned ping entity, vtable GRB.exe+46A1368, exactly at the marker; one ground sample), icon 0x2C
  (owner vtable GRB.exe+46A6E50); 2 world-map place (~1215: icon 0x23, a couple 0x19); 4 hub services (icon 0x24, compass + map
  styles only); 5 the MAP BEACON (LIKELY the per-player slots GRB.exe+264D800 makes, four at obj+0x120 stride 0x40, registered
  only when placed; desc+0x08 0x40019701); 6 mission objective points + their areas (the area at the point's x / y, radius
  30-175 m) -- the tracked one with M+0x25F bit 3; 7 other mission points (1-20 km); 10 disabled. (Was: 5 GUESS ping slots, 6
  GUESS custom beacon -- both wrong.) desc+0x08 is a per-descriptor data id (0x40020890 / 93, 0x40020821 / 23 / 27 places,
  0x40019701 the beacon): maybe a stable subtype id (not yet checked across launches).
- Not category signals: the style id values (D / 4 / 8 on every marker; only 0xA9 = none means something), the item indices,
  the desc pointers (heap). The compass in-range byte M+0x195 was 0 on every line of the Erewhon dumps but fired for 9-50
  markers outside with the game's HUD on Full (19:53-20:21): it follows the game's own compass options.
- **Looked-at marker** (was "Navigation target"; 2026-12-16 evening, sess1929 markers.md + verify.md): the update compares
  GRB.exe+2569D80([GRB.exe+5B5D5A8]) against the handle at mgr+0x108 and refreshes it; the HUD item callback GRB.exe+34614C0
  gives that marker its own style (hashes 0x537A4E4C / 0x5DB5349D). It is the marker the CAMERA LOOKS AT, not the route: null
  with the tracked objective (flags 8B) behind the camera; the beacon when the camera was on it (within a ~15-20 deg cone); 33
  changes in 3.5 min as the user looked around (15 beacon, 6 #1266, 1 #1274, 11 none); a person at 133 m during a prompt. The
  second pass's "Waypoint" target mode followed it, so the arrow pointed wherever you last looked (and fell back to the nearest
  marker, an AI teammate at 4 m). Now logged and dumped only (`LookedAtMarker`). The getter (if u8[wm+0x920] & 1,
  Resolve(wm+0x508), else Resolve(wm+0x88) when that is empty; otherwise, when [GRB.exe+5B5D628] is set and its u32 +0x78 == 9,
  none, else Resolve(wm+0xA8)) is the world map's focus, not traced further. In hudsrc terms: `Resolve(mgr + 0x108)` -- p =
  [mgr+0x108], M = [p] while `[p+0xC] < 0` (not `Resolve([mgr+0x108])`, one dereference too many).
- **The scan** (hudsrc.cpp `MarkerScanStep`, lock-free; the manager's lock is never taken): u32 +0xA8 read once (n = >> 16,
  cap = & 0x3FFF); rejected only when n > cap or n with no list. A pass starts 100 ms after the last one finished, only with the
  lock word +0xD8 free, and runs in slices: 0.25 ms of the game thread a frame (at least 64 entries), the budget growing by
  0.25 ms per 200 ms of pass age; after 1 s it finishes in one go, after 2 s (the lock held) it is thrown away. Pointers are
  copied 512 at a time (the chunk dropped at each slice). Each slice re-reads the lock word (held: the slice waits) and the
  array pointer; the end re-reads the array pointer. Only a moved array throws the pass away -- a changed count doesn't, because
  every entry is checked against its own index. Over 64 unreadable records or an unreadable pointer stops the pass.
- **Per entry** (`CheckEntry`, all reads): the 0x38-byte record in one copy; `rec+0x34 == i`; `rec+0x08 != 0xA9 || rec+0x0C !=
  0xA9` (a world or compass style; replaces the first build's desc+0x80 / +0x90 test; NOT a filter for the map's places, which
  carry styles D / 4 / 8 -- it rejected 0 entries in all 7 Erewhon dumps); `[h+0xC] < 0`, M = [h]; `M+0x1EC == i`;
  `(M+0x25F & 3) == 3` (the first build checked bit 0 only); `M+0x259 != 10`; M+0x10 finite, |x|, |y| < 30000, |z| < 10000, not
  all 0; the owner is not the local player. A candidate also carries desc / kind (desc+0x1C), source (M+0x259), the area radius
  and `onCompass` = `rec+0x0C != 0xA9 && rec+0x20 != -1 && M+0x195 != 0` (on the game's compass now: counted and shown, not a
  filter). Kept: the nearest 256 by horizontal distance from the camera snapshot GRB.exe+5B5D8A0 (the current target kept past
  the cap).
- **Categories** (2026-12-16 evening, `MarkerCategory`; user: "there was 260+ markers ... We need a way to limit it to
  categories"): from M+0x259, the icon (desc+0x1C, else M+0x114), M+0x25F bit 3 and the record's two style ids; first match
  wins: no compass style (rec+0x0C == 0xA9) = never a target; source 5 Beacon; source 6 / 7 Objective with bit 3, else Mission;
  source 1 icon 0 with a world style Ping, icon 0x7 / 0x1 Person, else Other; source 2 Place; source 4 Service; anything else
  Other. Erewhon counts per dump: no compass 12 (40 in d7), Beacon 0-1, Objective 0-2 (point + area), Ping 0-1, Mission 56-58,
  Person 13 (41), Place 1215, Service 10 (11), Other 9 (11). Only the categories on (`kVrHudMarkerCat`; default Objective,
  Beacon, Ping) and, with `VrHudMarkersGameCompass`, only `onCompass` ones become `k.cands` (the compass in every mode and the
  wrist Markers page); every candidate is counted per category. At the pass's end an area within 1 m (x / y) of a point of the
  same category is dropped (the tracked point #1266 and its area #1267 share x / y). A tracked bit on another source than 6 / 7
  is counted (an entity-owned objective would show there).
- **Looked-at marker** (`LookedAtMarker` / `UpdateLookedAt`, at each pass's end, logged on change, never a target):
  Resolve(mgr+0x108), id = M+0x1EC within the count, the list's record at id passes CheckEntry without the style filter and
  names the same M.
- **Revalidate** (every frame): follows the marker, not the saved index -- `[h] == M`, `[h+0xC] < 0`, id = M+0x1EC, 0 <= id <
  count, `[[list + 8*id]] == h`, `M+0x78 == desc`, `(M+0x25F & 3) == 3`, finite position; t.i = id. (The first build read
  list[t.i]: a compaction moved a newly placed marker -- at the list's end -- whenever any other marker went, and Picked
  silently switched.)
- Target modes (`VrHudCompassMode`, 2026-12-16 evening; was `VrHudCompassPointsAt`), all over the categories on: 2 Priority
  (default; was Waypoint) = a Ping, else the Beacon, else the tracked Objective -- the nearest of the best rank at least 2 m
  away, the current target kept against another of the same rank -- else the Nearest rule; 0 Nearest = the first candidate at
  least 2 m away, kept unless another is nearer by max(1 m, 5%); 1 Picked = kept while listed, Next / Previous wrap through the
  candidates by distance (in Nearest / Priority the presses are only logged).
- Cost estimate: one 0x38-byte copy per entry (~0.1 us, the pool is contiguous) plus ~8 scattered reads per styled entry (~1 us);
  each pass's time is logged.
- Placement: `stereo::WorldToTracking` of the position and of position + world +Y (north, LIKELY; the dump's heading check
  compares the HUD heading GRB.exe+55BAD98 with atan2 of the camera forward GRB.exe+5B5D8C0, and logs the axis constant at
  GRB.exe+454DFF0).

**HUD option rows** (`WriteHudOptions`): `[GRB.exe+5B5D628]` (vtable GRB.exe+4876A80) +0xC0, 168 rows x 0x40 bytes, appended
numbered to bpvr_hud_options.txt with the option store pointer [+0x88]; the byte diff against the previous dump is logged (up to
12 rows, 8 bytes each). Nothing is written to the game.

**HUD option rows decoded (2026-12-16 evening; hudsrc.cpp `ReadGameHudRows`, `HudOptionWatch`; scratchpad sess1929
hudoptions.md + verify.md).** User: "You can also check the game's interface settings, which lists out the hud elements
available to off, dynamic, or always". Disassembly from `Scylla\GRB_dump.exe` (dumpbin, read only).
- The three 19:49-19:51 dumps: 1 = Off in Erewhon (HUD context 0x20), 2 = Off outside (0x2A), 3 = Full outside. 1 and 2 are
  byte-identical (the rows don't depend on the area or the HUD context). Off -> Full changes 55 rows: byte +0x00 00->01 on 52
  (1, 4, 5, 23, 24, 26, 40, 43, 45, 50, 52, 70, 72, 78, 79, 81, 83, 90-92, 94, 97, 99-104, 108-110, 112-117, 123, 124, 129-132,
  139, 144, 146, 147, 153, 158, 162-164) and +0x0C 1->0 on 141-143. 7 rows are hidden in both (32, 51, 95, 107, 118, 152, 154).
- Row R = mgr + 0xC0 + R * 0x40 (the code: `((R+3)<<6)+mgr`); R = the game's HUD element id 0..0xA7 (0xA9 = none; the
  setters' bound 0xA8). Constructor loop GRB.exe+25108BD..2510970. Fields (`kHudRow*` constants):
  | Offset | Field | Code |
  |---|---|---|
  | +0x00 u8 | shown now | setter GRB.exe+25DC810 (compare-and-write; keeps row 32 = row 95 OR row 154 at +25DC85B); IsRowVisible GRB.exe+258E930 (115 call sites, 20 tail jumps) |
  | +0x01 u8 | dynamic now | setter GRB.exe+25DC920 (also each matching HUD group component's +0x23 via GRB.exe+2B86710); getter GRB.exe+258EA50 |
  | +0x02..03, +0x1A..1B | padding, never written (the random-looking bytes) | |
  | +0x04 u32 | enum A hash: 0x5BFDEEE6 (0, default), 0x57E0569E, 0x57CD4CCD, 0x571081CF | index <-> hash GRB.exe+2B3D730 / +2B3D760; setter +25DC8F0, getter +256CC30; only row 32 non-default (ctor +2510B0B) |
  | +0x08 u32 | enum B hash: 0x5FD5373A, 0x596654E0 (1, default), 0x55794360, 0x54D75741 | GRB.exe+2B3D970 / +2B3D9A0; setter +25DC9F0, getter +256CC70 |
  | +0x0C u32 | 'extra' (rows 141-143's own option) | setter GRB.exe+25DCA20 |
  | +0x10 u16[5] | per preset L 0..4: low byte shown, high byte dynamic | setter GRB.exe+25DCD10(mgr, L, row, word) |
  | +0x1C u32[4] | per second-preset k enum B (k 3 = its custom slot) | setter GRB.exe+25DCD30 |
  | +0x2C u32[5] | per preset 'extra' | setter GRB.exe+25DCD50 |
  Each setter queues an event object on a change (vtable GRB.exe+487C650, row +0x18, bool +0x1C, GRB.exe+254BD40; or
  GRB.exe+487C5F0, GRB.exe+254BCA0). Manager: +0x38 current preset L (ctor 0), +0x3C (2), +0x40 second preset (ctor 1),
  +0x2B88 |= 1 when L = 4, +0x2B8A row 118's auto flag.
- Presets: ApplyPreset GRB.exe+25DCB30(mgr, L) sets shown / dynamic from word[L] and +0x0C from extra[L] on every row but
  32, 51, 95, 154, then stores L at +0x38. In the data Full = preset 0 and the user's "all off" = preset 4 = Custom (the
  per-element handler GRB.exe+2D85910, vtable slot GRB.exe+4907E78, writes the preset-4 words only when the page's preset is 4:
  +2D85D25). word[4] is 0 on 59 rows (the 52 option rows + the 7 always hidden). Presets nest: shown patterns 11111 (109 rows),
  11110 (38), 11100 (10), 11000 (7), 10000 (4); no preset uses Dynamic. Presets 1-3 unnamed.
- The menu's choice: shown = (choice != 2), dynamic = (choice == 1): 0 Always, 1 Dynamic, 2 Off (GRB.exe+2D85CB1..D18); the
  game's settings snapshot reads mode = !shown ? Off : dynamic ? Dynamic : Always (GRB.exe+2D63BDC..C00).
- Rows with their own logic (keep them out of any later hide): 32 (= 95 OR 154, style enums; GRB.exe+2D83D10 cases 3-5), 51 /
  95 / 154 (options 7 / 6 / 5 of the class at [GRB.exe+56D8250], GRB.exe+2D859F7..2D85A88), 96 (GRB.exe+2D83D10 case 7), 118
  (option 0 = automatic, [mgr+0x2B8A]; GRB.exe+2D9EBAB, +2DAFB7E). 107 / 152 hidden in Full though word[0] = 1: unresolved
  (an option after the preset, or the threshold list GRB.exe+25DBB30 at [mgr+0x2BA0]).
- Rows can't name themselves (no ids, no loc ids; the enum hashes are shared). Call-site groups (unverified): marker filter
  predicates GRB.exe+343D260..343DC5C and the HUD item callbacks GRB.exe+3461xxx..3467xxx use 100-115, 118, 144-149, 109 / 110;
  the prompt widget code GRB.exe+33EB0BC..33FC6E0 uses 24, 68, 139, 99, 95, 154. Row 40 = interaction prompts (hypothesis).
- `ReadGameHudRows` (read only): `[GRB.exe+5B5D628]` -> manager, vtable checked, pages checked (`PagesReadable`), one 10.7 KB read
  of the rows, +0x38 / +0x3C / +0x40. `WriteHudOptions` now adds a header (`preset [+0x38] L (Full / unnamed / Custom), [+0x3C],
  second preset [+0x40]; now N Always, N Dynamic, N Off`), one decoded line per row (`row R: Always|Dynamic|Off presets AAAA-
  (custom word 0001), enum A i, enum B i, extra v (per preset ...) [note]`), the byte diff with EVERY row in the file and the
  decoded diff (`row 100 Off->Always (custom word 0000->0001)`, preset changes) -- all rows in the file, 12 in the log line.
- HUD OPTION WATCH (`HudOptionWatch`, Diagnostics `HUD option watch (log)`, key `HudOptionWatch`, default off): from
  hudsrc::Frame (HudScaleFrame: every frame, menus included), every 250 ms while on: read the rows, compare shown / dynamic,
  the extra value, the per-preset extras, the five words, the enums and +0x38 / +0x40 with the last read, log the decoded
  changes. 600 lines a session, 16 rows a line. Nothing hidden or written yet (a later hide would call the game's own setter
  GRB.exe+25DC810 from the game thread, never ApplyPreset / SetPreset GRB.exe+25DCAF0 or the preset words).

### Panels (vrhud.cpp)
- Pool `kPanels` = 8, fixed ids: 0 prompt left, 1 prompt right, 2 watch, 3 ammo, 4 test, 5-7 spare. Keys `bpvr.hud.<n>`, flag
  `VROverlayFlags_IsPremultiplied`, sort order 3, created hidden and only for enabled panels while VR HUD is on (4 by default).
  All are destroyed when VR HUD is off and at Stop. A CreateOverlay error turns that panel off and blocks creation until VR HUD is
  toggled; the note then names it.
- Drawing: GDI at 2x (ANTIALIASED_QUALITY, Segoe UI, no ClearType), 2x2 box downsample, premultiplied with a = max(r, g, b) and
  backing plates a >= 0.6. Two alternating RGBA8 `MISC_SHARED` textures per panel on the thread's own D3D11 device
  (UpdateSubresource + Flush). Redrawn only when the content key changes.

  | Panel | Canvas | Width | Anchor |
  |---|---|---|---|
  | Prompt (per hand) | 512 x 192 (third pass; was 512 x 128) | `VrHudPromptWidthCm` 9 cm | that hand's controller: up 7 cm, back 2 cm, tilt 35 deg |
  | Watch | 256 x 256 | `VrHudWatchWidthCm` 6 cm | off-hand controller: right 4, up -1, back 13 cm; turn 90, tilt 0, roll 180 |
  | Ammo | 128 x 64 | `VrHudAmmoWidthCm` 4 cm | off-hand controller (Controller) or absolute (World), on the magazine frame |
  | Test | 512 x 256 | 10 cm | gun-hand controller: up 15 cm, back 2 cm, tilt 35 deg |
  | Wrist screen (panel 5, 2026-12-16) | 512 x 384 | `VrHudWristWidthCm` 8 cm | off-hand controller: right -4, up -1, back 12 cm; turn -90, tilt 0, roll 90 (see "Wrist screen" below) |

- Offsets are the right hand's, in OpenVR controller axes (+X right, +Y up, +Z back); R = RotY(turn) * RotX(-tilt) * RotZ(roll).
  "Mirror offsets on the left hand" negates right, turn and roll (S R S, a proper rotation).
- Visibility: snapshot <= 500 ms old && `stereo` && `inGame` && `FirstPersonFeatures()`; test content skips these and only needs
  VR HUD on. Fades: in 120 ms, out 250 ms (SetOverlayAlpha; the old content stays during a fade-out).
- Watch: the face pose from `LatestHands` and the offset; arrow angle = atan2(d . faceRight, d . faceUp) with d the horizontal
  direction to the target, N the same; redrawn on a 2 deg turn or a new distance text; the rose dims when |normal . Y| < 0.35;
  look to show at 40 deg, hidden past 55. Device-relative with our own pose sample, so it lags about 3 deg at 200 deg/s.
- Ammo, Controller: device-relative to the off-hand controller, re-sent past 2 mm / 1 deg. World: an absolute transform, re-sent
  when the snapshot's tick or the transform changes (one game frame behind: MagazineWorld's pose is published by the next Frame).

### Settings rows (Weapons column, group "VR HUD", after Reload; inline default = default_settings.h, its own 4th chunk)

| Key | Label | Default |
|---|---|---|
| `VrHud` | VR HUD (note `gVrHudNote`) | 1 |
| `VrHudPrompts` | Prompts on the button's hand | 1 |
| `VrHudPromptUpCm` / `BackCm` / `TiltDeg` / `WidthCm` | Prompt height / back / tilt toward you / width | 7 / 2 / 35 / 9 |
| `VrHudPromptLegends` | Control legends (turret / seat) -- property 0x40, lowest priority (third pass 2026-12-16; "VrHudPrompt" prefix: shown with Prompts on) | 1 |
| `VrHudAmmo` | Ammo on the magazine (Choice Off / Out of the gun) | 1 |
| `VrHudAmmoUpCm` / `WidthCm` | Count above the magazine top / Count width | 1 / 4 |
| `VrHudAmmoAttach` | Count follows (Choice Controller / World) | 0 |
| `VrHudAmmoReserve` | Show reserve | 0 |
| `VrHudCompass` | Compass watch (off-hand wrist) | 1 |
| `VrHudCompassMode` | Compass target (Choice Nearest / Picked / Priority (ping, beacon, objective); note `gCompassNote`). 2026-12-16 evening: value 2 is Priority (was Waypoint, the looked-at marker) and the default under this NEW key (was `VrHudCompassPointsAt`; before that `VrHudCompassTarget`) | 2 |
| `VrHudCompassNext` / `Prev` | Next / Previous compass target (buttons -> `ConsumeCompassStep`) | -- |
| `VrHudMarkersGameCompass` | Markers: only on the game's compass (`kVrHudMarkersGameCompass`; M+0x195 != 0, and a category on). 2026-12-16 evening; "VrHudMarkers" rows show with the compass or the wrist Markers page on | 0 |
| `VrHudMarkersObjective` / `Beacon` / `Ping` / `Mission` / `Person` / `Place` / `Service` / `Other` | The category grid (4 wide, lit = used; `kVrHudMarkerCat[8]`, labels Objective / Beacon / Ping / Missions / People / Places / Services / Other) | 1 / 1 / 1 / 0 / 0 / 0 / 0 / 0 |
| `VrHudWatchRightCm` / `UpCm` / `BackCm` | Watch right / up / back (`kVrHudWatchCm[3]`) | 4 / -1 / 13 |
| `VrHudWatchYawDeg` / `TiltDeg` / `RollDeg` | Watch turn / tilt / dial roll | 90 / 0 / 180 |
| `VrHudWatchWidthCm` | Watch width | 6 |
| `VrHudWatchLook` | Show only when looked at | 1 |
| `VrHudMirrorLeft` | Mirror offsets on the left hand | 1 |

- `VrHudWatchRollDeg` is not in the plan: with turn 90 and tilt 0 alone the dial is upside down in the palm-down watch-check on
  both hands; 180 makes it upright.
- EntryVisible: the sub-rows only while VR HUD is on; each feature's tuning rows only while that feature is on.
- Diagnostics (Technical column, after HeadgearTrace): `VrHudTest` 0, `WriteVrHudReport` (button), `PromptWatch` 0 (`kPromptWatch`),
  `AmmoWatch` 0 (`kAmmoWatch`), `WriteMarkerList` (button), `WritePromptSources` (button -> `ConsumePromptSourcesButton`, note
  `gPromptSourcesNote`; third pass), `WriteHudOptions` (button).

### Log lines (all capped)
- vrhud: `vrhud: started (device ok, up to 8 panels)`, `vrhud: VR HUD on` / `off -- N panels destroyed`, `vrhud: panel N (name)
  made`, `vrhud: panel N (name) NOT made: overlay error E -- no more made until VR HUD is turned off and on`, `vrhud: roles: left ->
  device N, right -> device M (gun hand right)`, and with "Log frame timing" on, while panels exist and one was shown or redrawn:
  `vrhud: 5 s: loop avg X us max X us, redraws N (max X ms), upload max X ms, overlay lock max X ms`.
- Report ("Write VR HUD report"): `vrhud report: overlays: N HUD made, N failed`, a line per panel, the roles, `vrhud report: game
  X (0x4000) -> left hand, label X` per pad button, the snapshot; from the worker `vrhud report: PadX origin: device N, component
  'x_button' (...)` per pad action and `vrhud report: model '...' (left hand, device N) components (n): ...`; from the game thread
  `hudsrc report: frame ...`, `hudsrc report: prompts: ...`, `hudsrc report: ammo: ...`, `hudsrc report: markers: ...`.
- Prompts: `prompt watch: on / off`, `prompt watch: asked +0x16F -0x100 (now ...)` (debounced over all 672 ids, at most 10 a second),
  `prompt watch: always asked (90% of N frames in 10 s): ...` (excluded from the change lines). Third pass (`PromptLine`: at most 10
  a second, 2000 a session): `prompt watch: context set S (N contexts, top-down layer:id): ... -- new: its baseline is learnt in 2 s`,
  `prompt watch: baseline of context set S (new | seen before): +N polled every frame, M in all: ...`, `prompt watch: baseline of
  context set S after 10 s: added ...; dropped ...`, `prompt list 0x41 (ctx 0x28): +0x10D (loc N 'text', verb '...', object '...',
  hold H progress P, style S, flags .., R+0x30 .., secondary 0x..)`, `prompt list 0x41: -0x10D after N ms`, `prompt watch: asked
  candidate +0x16F (the fixed table | hint context 0x28, not in the baseline; loc N 'text')` / `-0x16F after N ms`, `prompts: shown X
  "Pick up" (0x16F, from table | 0x41 | asked | 0x40, verb by override | vehicle phase | game text [(bank)] | table | verb table |
  input tag | default, button by binding | table | tag sibling 0x17 (PING): game X)[, hold][, dimmed] on the left hand`,
  `prompts: 0x16F (asked) hidden after N ms`. Always (capped): `prompts: hint table P: context 0x28 has N descriptors for M action
  ids` / `prompts: hint table: <why> -- ...`, `prompts: property 0x41 readable (ctx 0x28, N entries)` / `not readable (<why>)` /
  `skipped for 30 frames`, (2026-12-16 evening) `prompts: button mapping verified | differs from the default layout (rebound
  controls?): N of M known actions bound as the default layout: 0x5F X 0x8 B ... -- logged only` (once), `prompts: 0x18 has no pad
  binding in the pushed contexts: its input tag PING is shared with 0x17, bound to A ...` (once per id, 20), `prompts: loc bank of
  S P: ...` / `prompts: loc bank: id N -> 'text' ...` (40 in all), `prompts: vehicle seat: 0x11 asked in N of M frames (the first
  2 s) -> ...`, `prompts: 0x.. "verb" isn't shown: no pad button (why)` (once per id), `prompts: prompt sources dump N: ..., K
  shown, mapping check ..., game text P plain / B bank / M missing -> bpvr_prompt_sources.txt`.
- bpvr_prompt_sources.txt (game folder), one section per press: the input manager and its device (+0x630), the UI's device
  ([GRB.exe+59651C8]+0x320, 1 = keyboard); the context set top-down; the mapping check's verdict and the known actions' bindings,
  each with the button the prompts take (0x5F 0x16F 0x100 0x11 0x08 0x3B 0x1A9 0x10C 0x0D 0x02 0x04 0x103 0x71 0x184 0x17C 0x18
  0x17); (2026-12-16 evening) **"shown now"**: each prompt the HUD shows (or would show, the HUD's prompts off) -- label, verb and
  its source, id, source, the button's source, hold, dimmed, hand -- with Prompt watch off too; the lists 0x41 / 0x40 entry by entry
  (action, loc id and text, secondary, R+0x30..+0x34, hold, progress, style, flags, verb override, object, R, the button and its
  source, the secondary's); the game text block (found plain / bank / missing / excluded, then each loc table: T, the filter U,
  each S's plain count [S+0x20] and bank [S+0x28] / [S+0x30], the bank's dictionary and blocks once decoded); the asked ids, the
  baseline, the shown candidates, the seat rule; the hint table, every context with its descriptors (id, loc id 'text' [(bank)],
  secondary, flags; at most 6000); the input tag names per action
  ([GRB.exe+5B5D6F8]+0x58 + id*0xC: {handle list, u16 count +0xA}, each variant's wchar* at T+0x28); every action bound in the
  pushed contexts with its pad button, context, device, codes, LB / RB swap, and the contexts binding it top-down.
- Ammo: `ammo: weapon item P, component P`, `ammo: raw item+0x190..+0x240: ...`, `ammo: records (byte pointers, key) ...`, the
  change line `ammo: item P cur C mag0 M ch0 C (slot 1: a / b) | rec slot k +0x40 R +0x42 L (agrees) | cap N, data+0x250 0 | magazine
  ...`, `ammo: capacity call +214A890 -> N`, `ammo: weapon data +2147170 -> P: +0x250 ...`, `ammo: capacity not asked: ...`,
  `vrhud: magazine rel x y z cm (mode m), spread X mm over 1 s`, `ammo: seat: predicted P (keep K / discard D), actual A after 500 ms
  (before B) -> keep | discard | ...`, `ammo: the game's load KEEPS / DISCARDS the old magazine's rounds ...`, `ammo: magazine 0 while
  the record has N in the gun: reserve-fed ...`; faults: `ammo: capacity call GRB.exe+214A890 FAULTED ...` (error).
- Markers / compass (2026-12-16 second pass; categories + looked-at 2026-12-16 evening): `markers: scan: manager P, count N of
  capacity C (flags F, P pending); K checked, passed: record a, index b, style c, handle d, M index e, active f, enabled g,
  position h, not the player's i = V candidates (O on the game's compass now); categories (+ = on): Objective+ 1, Beacon+ 0,
  Ping+ 0, Mission 57, Person 13, Place 1215, Service 10, Other 9, no compass style 12; U used (categories on[, on the game's
  compass]), A areas dropped as their point's, K kept; tracked bit (+0x25F 0x08) on another source than 6 / 7: T; looked-at
  marker (mgr+0x108) #i <cat> kind259 S kind 0x.. at X m | none (why); T ms over F frame(s), lock busy B/s, D scans thrown away`
  (the first finished pass, then every 60 s; also `dump scan` with each dump), `markers: no scan has finished for X s (N failed
  in a row): <why>` (after 10 s of failures, once a minute), `markers: looked-at marker (mgr+0x108) #i <cat> kind259 K desc P kind
  0x.. icon 0x.. at X m[, on the game's compass] (M P)` / `markers: looked-at marker (mgr+0x108) none (why)` (each change, 200 a
  session), `markers: dump N written: count N of capacity C, L listed with a world / compass style (K candidates), S without a
  style counted; looked-at marker ... -> bpvr_markers.txt`, `markers: heading check: hud X deg, camera atan2(x,y) Y deg (axis
  constant ...)`, `markers: distance check #i: ours A m (horizontal H), game +0x1D8 B m (+0x1DC C)`, `markers: marker list NOT
  written: <why> (30 frames)`, `compass: target -> #i <cat> kind 0x.. (+0x259 K) at N m (Nearest | Picked | Priority: no ping /
  beacon / objective, nearest ...)`, `compass: target -> #i <cat> kind 0x.. (+0x259 K) at N m (Priority ...)`, `compass: target
  #i (<cat>, kind 0x..) gone (failed its re-check through the list); picking again`.
- bpvr_markers.txt (game folder), one section per press: the manager line (count, capacity, the +0xA8 word, flags, pending,
  list, the last pass's cost), the looked-at marker raw ([mgr+0x108] -> M, its +0x1EC, checked or why), the heading check, the
  entries per reason and per filter passed, the records with a style / an item per widget type, then one line per entry with a
  world or compass style (the looked-at one always; at most 3000): `#i [LOOKED-AT] why | M | src +0x259 flags +0x25F icon +0x114
  place +0x1F0 | styles t0..t4 | items t0..t4 | in range +0x181 / +0x195 / +0x1A9 | kind desc | pos | distances | ON COMPASS |
  area | owner | cat <category> | id <desc+0x08> | +0x25C <+0x25C +0x25D +0x25E>` (the last three on candidates; 2026-12-16
  evening); raw desc / M bytes and strings for the first 100 candidates that are NOT world-map places (source 2) and the
  looked-at one; per source kind; per category (candidates / on the game's compass, nearest; "(on)" = used); per descriptor.
- HUD options: `hud options: dump N written (the first ...)`, `hud options: dump N vs N-1: K rows changed: row R +0xOO aa->bb ...`.
  (2026-12-16 evening) `hud options: dump N written (the first ...): preset L (Full), A Always, D Dynamic, O Off`, `hud options:
  dump N vs N-1: preset L (name), K rows changed; preset a (..) -> b (..); row R Off->Always (custom word 0000->0001) ...` (12
  rows; all in the file); `hud options watch: on -- HUD manager P, preset [+0x38] L (name), second preset [+0x40] k; A Always, D
  Dynamic, O Off of 168 rows`, `hud options watch: preset L (name), K rows changed; row R Off->Always (custom word 0000->0001);
  ...` (600 a session), `hud options watch: the HUD manager isn't readable now (loading?)`.

### Test plan (one session; VR HUD is on by default)
1. Session start. Expect `vrhud: VR HUD on`, `vrhud: started (device ok, up to 8 panels)`, `vrhud: panel 0 (prompt left) made`,
   panels 1-3 made, `vrhud: roles: left -> device N, right -> device M (gun hand right)`. Then turn on "VR HUD test content":
   `vrhud: panel 4 (test) made`. Report: every panel sits where intended, the test panel's axis cross shows +X right and +Y up, the
   test ammo count sits 5 cm ahead of the off-hand controller facing up, the watch's look line reads "shown" when you look at it.
   With "Log frame timing" on: the `vrhud: 5 s` line every 5 s.
2. Press "Write VR HUD report". Expect the `vrhud report: PadX origin: device N, component '...'` lines for every pad action, the
   `vrhud report: model '...' components (n)` lines and `vrhud report: overlays: 5 HUD made, 0 failed`. Then turn on "Show grip
   slots" and press it again; any limit shows as `vrhud: panel N (name) NOT made: overlay error 13` and in the VR HUD note.
3. Switch the gun to the left hand. Expect `vrhud: roles: ... (gun hand left)`; the watch and the prompts move to the mirrored side,
   and the test prompt "Test: Interact" moves to the right hand labelled A (mirrored controls). Then turn test content off.
4. Prompt watch on (third pass). Press "Write input bindings" and "Write prompt sources" once on foot. Then a vaultable wall and
   a climbable ledge; a focus point (hold Y); a vehicle (enter as driver and as passenger, sit 3 s, exit); loot a body, pick up a
   weapon, open a crate and a door, carry a body and drop it; a turret if one is near. Expect `prompts: hint table ...`, `prompts:
   property 0x41 readable ...`, `prompts: button mapping verified: N of N known actions bound as the default layout ...` within a
   second on foot, `prompts: loc bank of S ...` and the first `prompts: loc bank: id N -> '...'` lines (check the words and the
   language), `prompt list 0x41 (ctx 0x28): +0x1A9 (...)` near the focus point, `prompts: shown Y "..." (0x1A9, from 0x41, ...)`,
   `prompts: shown A "CLIMB" (0xD, from 0x41, verb by override ...)` at a ledge, `prompts: shown X "DRIVE" (0x11, ..., hold)` at the
   vehicle, `prompts: vehicle seat: 0x11 asked in ...` 2 s after boarding; seated as driver the legend (RS Look behind, D-pad left
   Lights, A Handbrake, B Switch seat, D-pad up Order assault, if "Control legends" is on) -- press "Write prompt sources" seated
   as driver and as passenger (a seated "X Exit" / "B Exit"?); `prompt list 0x40 (ctx 0x37): ...` on a turret; reload / swim /
   intel prompts with X / B and real verbs. Report the game's own prompt text for each and whether a panel flickers.
5. Ammo watch on (Manual reload on). Five single shots; pull and reseat; a manual reload with a part-used magazine; an empty
   reload; the sidearm. Expect `ammo: item ... mag0 25 ch0 1 | rec ... (agrees) | cap 30 ...`, `ammo: capacity call +214A890 ->
   30`, `vrhud: magazine rel x y z cm (mode 1), spread X mm over 1 s` (a few mm while held), `ammo: seat: predicted 30 (keep .. /
   discard ..), actual 30 after 500 ms -> ...`. Report: does the count on the magazine match the game's HUD, is it readable and
   facing up, does a new magazine show the predicted count in blue? Try "Count follows" = World and compare.
6. Compass. Baseline, then press "Write marker list". Place a custom waypoint and dump; tag enemies and dump; track another quest
   and dump; stand by a vehicle and dump. Expect `markers: scan: manager ..., N entries, K valid, lock busy 0/s`, `markers: dump 1
   written (K live, J kinds)`, `markers: heading check: ...`, `markers: distance check #i: ...`, `compass: target -> #i kind 0x..
   at N m (Nearest)`. Report: does the arrow point at the waypoint, does N match the game's compass, how does look-to-show feel,
   and which kinds (desc+0x1C) are the waypoint / objective / tagged enemy? Switch to Picked and step with Next / Previous.
7. Game HUD options. Press "Write HUD option rows", turn the game's compass option off, press it again. Expect `hud options: dump
   2 vs 1: 1 row changed: row R +0xOO 01->00`.
   (2026-12-16 evening) Name the rows: "HUD option watch (log)" on; in the game's Interface settings (Custom, everything Off) set
   each element to Always in list order, ~1 s each, then the first one to Dynamic; then step through each preset, closing the
   menu each time. Expect one `hud options watch: preset 4 (Custom), N rows changed; row R Off->Always (custom word 0000->0001)`
   per element (all at once at the menu's close = the game applies only on exit: one element per visit then) and `preset 4
   (Custom) -> 0 (Full)` lines that name presets 1-3. Report the element names in list order (a photo of the list).
8. Report any hitch when the panels redraw (the 5 s line's redraw / upload / lock maxima).

### Integration build (2026-12-16)
- build.ps1: exit 0, 0 errors, 0 warnings (/W3); dxgi.dll 2,408,960 bytes; imports d3d11 / USER32 / GDI32 / KERNEL32 only (no
  static openvr link).
- Settings table: 706 rows (30 new: 24 in "VR HUD", 6 in Diagnostics), no duplicate key in the preprocessed table, every titled
  group one contiguous run per column. Every new non-button key is in default_settings.h at its inline value. Chunks 14,515 /
  14,382 / 13,404 / 502 bytes (the VR HUD's own 4th chunk; chunks 1-2 were already over 14 KB before it -- 14,433 / 14,383 at
  batch 3 -- and stay under MSVC's 16,380-byte literal limit).
- One fix: vrhud.cpp's World attach re-sent the absolute transform only when `snapshot.tick` changed; GetTickCount64 steps about
  16 ms, so two game frames could share a tick and the second pose was dropped. It now also re-sends when the transform differs.
- Risks (untested): premultiplied alpha and GDI text quality; panel placement and sizes (offsets from the controller's tracking
  origin, not the model's base); the prompt read may be sparse at HudScaleFrame (P6); capacity assumed returned in AX (masked
  u16); slot records stale after an equip; the magazine pose only while the gun's own piece follows the hand (the dropped-magazine
  stand-in shows no count); north = world +Y unverified; marker bounds 30000 / 10000 from the research (if the world is larger,
  every marker is rejected and the dump says "out of bounds"); Nearest can pick tagged enemies or loot; a fault caught inside a
  getter could leave a game lock held (both take none per the decompiles); the getters run under stereo's g_stateMutex, as the
  slot game actions already do; PadButtonHand follows the default bindings only.

### VR HUD review fixes (built and deployed 2026-12-16 03:50)
- **Game calls off the stereo lock (F1):** hudsrc::Frame only records a request (g_reqComp / g_reqWhat / g_reqItem, release).
  hudsrc::GameCalls() runs it from stereo.cpp HookSlot10 right after FrameUpdate() returns: the game thread, with g_stateMutex
  and g_ikMutex free (both are lock_guards inside FrameUpdate; std::mutex isn't recursive), never the Present path (OnPresent
  calls FrameUpdate directly, under SetInPresent). It drops a request whose item is no longer the current gun, keeps every
  pre-check, the SEH wrappers and the g_callsOff kill switch, and publishes through a seqlock (g_resSeq ...). AmmoFrame applies
  a result only when item AND comp match. Results arrive one frame late. The Present-fallback mode (no frame callback) never
  fetches capacity -- the new-magazine count stays hidden there.
- **Throttle (F4):** g_callAt is a file static outside AmmoState; weapon-change and new-magazine requests need 500 ms since the
  last one, the periodic one 2 s; a new-magazine edge is kept until a request is made. A published result for the same item +
  comp is restored at once after an item reset.
- **Drawn magazine pose (F3):** ManualReloadFrame keeps per-call locals `shownMove` / `haveShown`, set wherever the drawn pose is
  final (publishMove after its glide, placeInHand's raw hold, the flight block, the pouch block; moveToHand is never called
  -- removed 2026-12-17, "Manual reload cleanup").
  HudMagPublish publishes World mode's ml7 = shownMove * XfInv(moveInMag) (raw hold if nothing was drawn); Controller mode's rel
  is unchanged.
- **Compass:** north from the camera point whenever WorldToTracking works (northValid), so the watch shows N with no target;
  valid still = a target exists and always comes with north. kMaxCands 256; a target past the cap is kept as the last
  candidate while it passes CheckMarker. Failed scans: 3 quick (16 ms) retries, then the 100 ms cadence (failStreak).
  WriteMarkerList's string / style scans stop after 100 live markers.
- **Ticks (L1):** Age(now, t) clamps every cross-call tick difference in hudsrc; vrhud's snapshot age is clamped too.
- **Panel thread:** SetOverlayTexture is checked: a failed hand-over keeps the texture as `pending` with its key (no redraw, no
  upload) and is retried 3 times at once, then once a second (texFails / texRetryAt); a texture whose hand-over failed doesn't
  count for the fade-in. A failed transform is re-sent once a second (placeFailedAt). First transform / show error per panel
  logged once. Opaque mask (m_opaque: MaskCircle / MaskLine / MaskPoly) makes glyph discs and the compass arrow solid. Ammo
  fade-out 60 ms (kAmmoFadeOutMs). vrinput::ServiceReport() runs the origins report on the worker after the frame's submit.
  slotview's CreateOverlay failure line names the VR HUD's overlays (up to 5).
- **Open (low):** with more than 256 markers passing CheckMarker, the farthest can't be stepped to unless already picked. The
  F3 comments mention moveToHand, which is never called (harmless; the lambda and those mentions removed 2026-12-17,
  "Manual reload cleanup").

### Compass / marker fix (2026-12-16 second pass; built, not deployed, untested)
- Why the compass never had a target: in the whole 12-16 morning session no marker scan succeeded (no `markers: scan:` line;
  "Write marker list" logged `NOT written: over 1024 markers`). The u16 count at mgr+0xAA is real: the list holds every
  registered marker, world-map places included. 1024 was the research plan's guess, not a game limit (the game's is 0x3FFF).
  North needs no marker, so only N worked. See "Marker manager layout + compass scan (2026-12-16 second pass)" above.
- hudsrc.cpp: `MarkerRec` (the 0x38-byte record), `MarkerWhy` (the filters in order, counted per pass), `CheckEntry` (replaces
  CheckMarker), `NavTarget` / `UpdateNav`, `EntryAt` + `MarkerScanStep` (replaces MarkerScan: sliced passes), `LogScan`,
  `Revalidate(Cand&)` (follows M+0x1EC), `ModeName` / `ChooseTarget` (Waypoint), WriteMarkerList rewritten for thousands (its own
  full walk; map-only entries counted by reason; a line per styled entry, at most 3000). `MarkerState::entries` is gone.
- Settings: `VrHudCompassPointsAt` (new key, Choice 0 Nearest / 1 Picked / 2 Waypoint (the game's route), default 2) replaces
  the row `VrHudCompassTarget`; `kVrHudCompassTarget` keeps its name, default 2; default_settings.h line changed to match.
- Test (one session):
  1. Load in, VR HUD on. Expect within a second `markers: scan: manager ..., count N of capacity C ...; passed: ... = V candidates
     (O on the game's compass now, K kept); nav target ...; T ms over F frame(s)` and a `markers: nav target ...` line. Report N,
     V, O and T (the pass cost; expect under ~1 ms in total over a few frames).
  2. Nothing placed: press "Write marker list". Place a map beacon: press it again. Track a mission objective: again. Put a weapon
     aim marker (ping): again. Tag an enemy: again. After each, expect `markers: nav target ...` when the route changes and
     `markers: dump N written ...`. Send bpvr_markers.txt: the NAV entry, its +0x259 / icon / styles, and the new lines between
     dumps name the beacon, the objective, the ping and the tagged enemy (the GUESSES: 6 = beacon, 5 = ping slots).
  3. Compass on Waypoint: the arrow should point where the game's own route leads (the beacon, else the objective), labelled
     "Waypoint". Remove the beacon: it should switch to the objective, or to "No route, nearest". Switch to Picked and step with
     Next / Previous: a picked marker should stay picked while loot and enemies come and go.
- Open: is Resolve(mgr+0x108) the beacon / the objective (step 2)? Which M+0x259 / desc+0x1C values are which kind? Is widget
  type 1 the top compass bar (the `ON COMPASS` flag assumes it)? The meaning of wm+0x920 bit 0 and the three world-map handles was
  not traced (reading mgr+0x108 avoids needing it).
  - Answered 2026-12-16 evening (the 19:29 session's 7 dumps): mgr+0x108 is the LOOKED-AT marker, not the route; 5 = the map
    beacon, 6 / 7 = missions (bit 3 = tracked), 1 = people / the ping, 2 places, 4 services. See below.

### Marker categories + Priority target (2026-12-16 evening; built, not deployed, untested)
User: "The wrist watch works, but there was 260+ markers, because in the settings there are markers for teammates, locations,
enemies, discoverables, etc. We need a way to limit it to categories." Design: scratchpad sess1929 markers.md with verify.md's
corrections.
- hudsrc.cpp: `MarkerCat` / `MarkerCategory` / `CatName` / `CatWanted` (see "Categories" above); `Cand` gains `flags` (M+0x25F),
  `cat`, `lookedAt` (was `nav`), `dup`; `ScanPass` / `MarkerState` count per category (`kCatSlots` = 8 + no compass style),
  `used`, `trackedElsewhere`, `dups`; `MarkerScanStep` keeps only the categories on (and `onCompass` with "only on the game's
  compass"), drops an area at its own point's x / y; `NavTarget` / `UpdateNav` -> `LookedAtMarker` / `UpdateLookedAt` (log
  only; the Waypoint re-read in CompassFrame's target-gone path removed); `ChooseTarget` mode 2 = Priority (`PrioRank`: ping 0,
  beacon 1, objective 2, else 3; >= 2 m; same rank keeps the current); labels "Beacon 1/3", "Other 0x2C 3/9" (the kind only for
  Other) on the watch, the note and the log; `LogScan` / the report add the per-category counts; WriteMarkerList adds `| cat |
  id desc+0x08 | +0x25C..+0x25E`, the per-category block, and the deep block for the first 100 non-place candidates.
- vrhud.h `markers.m[]`: `nav` -> `cat`; vrhud.cpp MarkersPage labels by category ("Beacon", "Objective area", "Other 0x2C"),
  "None in the categories on".
- Settings: `VrHudCompassMode` (NEW key: the user's saved `VrHudCompassPointsAt=1` no longer keeps Picked; default 2 Priority);
  `VrHudMarkersGameCompass` 0; the category grid `VrHudMarkers<Category>` (Objective, Beacon, Ping on).
- Test: Priority on. In a hub, nothing placed: the watch says "no target" or names an Objective; the wrist Markers page lists
  only Objective / Beacon / Ping (the scan line's "categories" shows the rest counted but off). Place a beacon: the arrow goes
  to "Beacon 1/1". Ping (aim + A): "Ping 1/2" until it expires, then back to the beacon. Track / untrack a mission in the menu.
  Turn on People: the AI teammates appear on the wrist page. Outside Erewhon, near an enemy camp: tag an enemy, a loot box, a
  vehicle -- "Write marker list" after each; new kinds land in Other ("Other 0x.." names the icon) until named.
- Open: enemies, loot, vehicles, animals and collectibles have no category yet (no dump outside Erewhon); is bit 3 only ever on
  sources 6 / 7 (the scan line counts it elsewhere)?; a ping on an enemy and co-op players' pings / beacons are unverified; what
  are the source-0 / icon-0x2C markers?; is desc+0x08 stable across launches?; should the Priority order be the user's choice?

## Wrist screen (2026-12-16; built, not deployed, untested)

User: "We should also add a screen also attached to the wrist that can display other hud elements, such as current items,
mission objectives, etc on swappable pages of the screen. Maybe use a grip box to swap pages". Design: scratchpad
trace2/wrist.md with verify.md's corrections. v1 ships the pages that need no new game data; items / objectives / health get two
discovery dumps instead of empty pages.

### Modules and flow
- **vrhud.cpp** (HUD thread): panel `kWrist` = 5 (512 x 384, the pool's first spare). Placement `WristPanelOffset(offSide)` on
  `devices[offSide]` (device-relative); look to show = the watch's rule (face normal within 40 deg of the eye, hidden past 55);
  also hidden while the off hand's grip is held (`vrinput::GripDown(offSide)`: a palm-up handguard hold can turn the inner wrist
  to the eyes while aiming). Pages built from the snapshot: `WeaponPage`, `StatusPage`, `MarkersPage`, `SlotsPage` (settings
  only) -> `WristView` -> `DrawWrist` (title + a dot per page on, a rule, 6 rows of label 25 px / value 28 px bold, or compact: two
  columns of 6 cells, 17 px label over 22 px value; row styles normal / dim (last seen) / target (amber + left bar); an optional
  small arrow per row). Redrawn on a key of every row's text + style + arrow (10 deg steps) + border + flash. The page index:
  `settings::kVrHudWristPage` (saved via `settings::SaveNow`), steps = `g_wristStep` (the grip) + `settings::ConsumeWristPageStep()`
  (the dashboard), through the pages turned on; a 150 ms amber title flash on a change. `g_wristShownAt` stamped every loop the
  panel's plan is visible (`WristShown()`: within 150 ms). Facing (Status, Markers) = atan2(f . east, f . north) with f the
  headset's horizontal -Z, north = `snap.compass.north`, east = north x up.
- **hudsrc.cpp** (game thread) `WristFrame(s, now, weapon, status, markers, report)` after AmmoFrame and CompassFrame, each block
  while its page is ON and `live`. Frame now asks `AmmoFrame(wanted = ... || wristWeapon)` and `CompassFrame(wanted = ... ||
  wristMarkers)`. No new game call: the weapon block copies `g_ammo` (item / recSlot / mag0 / ch0 / capacity / reserve / loaded /
  reserveFed / data250); the slot records `comp + kSlotRecord[k]` +0x40 (u16 reserve) / +0x42 (u8 in the gun) of
  `PlayerWeaponComp(localPlayer)` = [[e+0x90] + 8 * u16 [[e+0xA8]+0x46]] (FindGun's path, count +0x9A, no busy test) -- kept as
  last seen (`g_slotSeen`, forgotten on a new component); status = `game::WristGameNow()` + `vehicle::CurrentPhase / CurrentType`
  + the camera snapshot GRB.exe+5B5D8A0 + the HUD heading GRB.exe+55BAD98 (radians -> deg; the fallback when north is unknown);
  north set by `NorthDir(cam)` (CompassFrame's northAt) when the compass didn't; markers = `g_mk.cands[0..5]` (nearest first) with
  the compass target forced in as the last row when it isn't among them (2026-12-16 evening: only the categories on; `m.cat`),
  distance / bearing (atan2(dx, dy), clockwise from world +Y) recomputed from the camera now.
- **game.cpp**: `WristGameNow()` (public, after `InPresent`): realcrouch::g_gait (fresh 500 ms), g_ghGame[0] / [3], g_gameSight,
  the new `g_attachModes[8]` + `g_attachModesTick` (stored in GunSystemsFrame where it already reads [[item+0xD8]+0x88], only when
  the read succeeds), VisionMode(). `RealCrouchGaitFrame`'s gate OR'd with `kVrHud && kVrHudWrist && kVrHudWristPageOn[1] &&
  kHeadBoneView && FirstPersonFeatures()` (the same read through the original slot, once a frame; RealCrouchIk stays behind
  kRealCrouch). **BodySlotsFrame** page swap: before the per-hand loop the box from `vrhud::WristPanelOffset(off)` ->
  `vrhud::OpenVrToRig` (point (a, b, c) -> (a, -c, b); rotation (x, y, z, w) -> (x, -z, y, w), the inverse of RigToOpenVr) on
  `s.target[off].ctrlPos / ctrlRot`, centre pushed 1 cm out along the face normal (rig local -Y), size {width + 2 margin, depth,
  height + 2 margin} (InGunBox: x the screen's right, y into it, z its up); live only with `vrhud::WristShown()`, "Page swap" on,
  priority > 0, first person, the off controller's pose valid. On the GUN hand's press edge (canTake, side == s.weaponSide) in the
  box with `kVrHudWristGrabPriority` > the slot's score and > the NVG grab's when also in the goggles' box: `s.slotHeld[side] =
  kSlotWrist` (-3), `TakePress(kByWristScreen)` (PressTaker appended), logged. Release: <= tap time -> `vrhud::StepWristPage(+1)`;
  >= `vrhud::kWristHoldMs` (600) with "Hold does: Previous page" -> -1; else nothing (logged). After the loop
  `vrhud::NoteWristGrab(hover, held, holdReady)` (border: amber / green / blue). kSlotWrist < 0: no pad mask, no slotview box
  (the overlay budget stays 114 + 6), slotKeeps keeps the arms like the NVG box. slotview's failure line now says "up to 6".
- **vrhud.h**: `kWrist`, Snapshot `weapon` / `status` / `markers` (+ `kWristMarkers` = 6), `StepWristPage`, `WristShown`,
  `NoteWristGrab`, `WristPanelOffset`, `kWristHoldMs`, inline `QuatMulHud` / `PanelOffsetPose` (PanelOffset's R as a quaternion:
  qY(yaw) qX(-tilt) qZ(roll), the mirror negating right / yaw / roll) / `OpenVrToRig`.

### Settings (Weapons column, "VR HUD", after "Show only when looked at"; default_settings.h VR HUD chunk)

| Key | Label | Default |
|---|---|---|
| `VrHudWrist` | Wrist screen (off-hand inner wrist) (note `gVrHudWristNote`: "page 2/4 Status; shown" / why hidden) | 1 |
| `VrHudWristPage` | Wrist screen page (Choice Weapon / Status / Markers / Slots -- APPEND ONLY) | 0 |
| `VrHudWristNext` / `Prev` | Wrist screen: next / previous page (buttons -> `ConsumeWristPageStep`) | -- |
| `VrHudWristPageWeapon` / `Status` / `Markers` / `Slots` | Page: ... (`kVrHudWristPageOn[4]`) | 1 / 1 / 1 / 1 |
| `VrHudWristRightCm` / `UpCm` / `BackCm` | Wrist screen right / up / back (`kVrHudWristCm[3]`) | -4 / -1 / 12 |
| `VrHudWristYawDeg` / `TiltDeg` / `RollDeg` | Wrist screen turn / tilt / roll | -90 / 0 / 90 |
| `VrHudWristWidthCm` | Wrist screen width | 8 |
| `VrHudWristLook` | Wrist screen only when looked at | 1 |
| `VrHudWristGrab` | Page swap: quick grip on the screen | 1 |
| `VrHudWristGrabTapSec` | Page swap: quick grip within (0.10-0.50: always below the 0.6 s hold) | 0.35 |
| `VrHudWristGrabHold` | Page swap: a 0.6 s hold does (Choice Previous page / Nothing) | 0 |
| `VrHudWristGrabMarginCm` / `DepthCm` | Page swap: box past the edges / box depth | 2 / 8 |
| `VrHudWristGrabPriority` | Page swap: priority (slots 3-6, NVG 7) | 8 |

EntryVisible: every `VrHudWrist*` row only with `kVrHudWrist`; the `VrHudWristGrab*` tuning rows only with `kVrHudWristGrab`.
Diagnostics (Technical column, after WriteHudOptions): `WriteHudStore`, `WriteInventory` (buttons -> `ConsumeHudStoreButton` /
`ConsumeInventoryButton`).

### The pages' data
- WEAPON: "Rounds" = mag0 (+1 when ch0 > 0) / capacity (? unknown), ", N left" = the record's reserve; reserve-fed guns: the
  record's +0x42 "in the gun". "Sight" = attachment slot 4's mode (0 main, 3 no scope, else alternate) + item +0x9C raw. "Fire
  mode / muzzle" = slots 6 / 2 raw (3 = none; values not mapped -- AttachActionFrame's watch logs the slot mode on each switch).
  "Vision" = VisionMode. The other two slot records greyed (all three with no gun; none when no record matched the item). Slot
  names by k: Primary / Sidearm / Secondary -- LIKELY (select ids 0x3E / 0x3F / 0x40 -> slot 0 / 1 / 2), unverified.
- STATUS: on foot Stance (gait; First Person Head Bone only, else "-"), Speed (g_ghGame[3]), Aim (g_ghGame[0]: 2 Hip / 1 ADS /
  0 Other), Facing (headset; "Heading (game)" fallback), Grid x, y, z (m, the camera snapshot); in a vehicle: Vehicle (type,
  phase), Facing, Grid, Vision.
- MARKERS: "kind 0x.." (+ "route" = nav, "area"), "NE 045, 340 m", the arrow = bearing - facing (10 deg steps); target row amber.
- SLOTS (compact): slots with a priority > 0 and an action grouped by action (+ custom id), places paired "Stomach L+R"; the pouch
  (with Manual reload), the NVG grab (Cycle vision / Goggles on / off), the attachment actions by type (or "Drag to move" with
  Move attachments on), this screen's page swap.

### Discovery dumps (hudsrc.cpp; read only, the game thread, written by AppendFileAsync, a diff logged against the last dump)
- **Write HUD store** (`WriteHudStore`, bpvr_hud_store.txt): HudStore() (the manager's vtable checked) -> holders [store] +
  id * 8 for id 0..0xFF (about 0xCD are the game's; later ids may be past its table), the holder's first 0x20 bytes, V = [holder],
  V's vtable as GRB.exe+X, V's 0x40 bytes as qwords / floats / ints (+0x08..), ReadStr of V's pointer fields; per vtable the ids;
  the diff: ids whose V moved (a new value set: the list setter allocates a new V) or whose dwords changed (as hex, float, int).
  Writer bits (store+0xC & 0x7FF00000) delay it a frame, up to 30. Per verify: no name inside V; key the type by V's vtable.
- **Write inventory** (`WriteInventory`, bpvr_inventory.txt): comp = PlayerWeaponComp; header + comp +0x000..+0x3F8; the item
  list comp+0x24 (8-byte pointer at the odd offset) / u16 +0x2E (at most 160 listed), copied in one read with the lock +0x74 /
  list / count re-read after (writer bits or a change: retried next frame, up to 30); per item the handle -> item, vtable, the
  category getter vt+0xA0 DECODED FROM ITS CODE BYTES (`DecodeGetter`: B8 imm32 C3 / 33 C0 C3 / 8B 41 d8 C3 / 8B 81 d32 C3 /
  0F B6|B7 41 d8 C3 -- never called) and vt+0x1D8's 16 bytes, +0x000..+0x1F8 as qwords, strings two pointer levels deep
  (`ObjectStrings`, 8-aligned heap-like pointers only, 50 ms budget for the whole dump), the data object Resolve(item+0xA0) (its
  vtable, 0x80 bytes, strings); the equipped-per-category table (byte +0x16D, u16 +0x182, [+0x178] + cat * 8, at most 32) with
  the item index it names; the diff: items new / gone, kept items' changed qwords (8 shown), the category table.

### Test (one session; VR HUD and the wrist screen are on by default)
1. "VR HUD test content" on: the wrist screen shows on the off hand's palm side with a grey frame and "TEST look N deg". Check
   that its text reads upright with the palm turned toward you (text up toward the fingers); if not, tune "Wrist screen roll"
   (90 / -90 / 0 / 180) and "turn". Report the values that look right. Then test content off.
2. In game, palm up: the screen shows (the note says "page 1/4 Weapon; shown"). Holding the gun: "Weapon: Primary" with
   "Rounds 28+1 / 30, 120 left" etc. -- check the numbers against the game's HUD, and the slot name against the weapon you hold
   (Primary / Sidearm / Secondary are a guess). Fire a few rounds, switch fire mode and the suppressor (attachment actions) and
   note the "Fire mode / muzzle" numbers for each state.
3. Tap the screen with the gun hand's grip (quick): the next page and an amber title flash; the log `wrist screen: right hand on
   the screen ...` then `... let go after 0.2 s -> next page` and `vrhud: wrist screen page Weapon -> Status (+1)`. Hold 1 s and
   let go: the previous page (the border turns blue past 0.6 s). Aim normally with both hands: the screen should stay hidden.
4. Status: stand / crouch / prone, walk / run / sprint, aim; get in a vehicle. Facing should match the game's compass.
5. Markers: with markers around, up to 6 rows; the compass target in amber; the arrows point where the markers are as you turn.
6. Diagnostics: "Write HUD store" at full health, after a 6-8 m fall, after a bandage, after cycling items, after tracking
   another quest, after the map; "Write inventory", use a bandage, again, cycle d-pad left / right, again. Send
   bpvr_hud_store.txt, bpvr_inventory.txt and bpvr.log (`hud store: dump N vs N-1: ...`, `inventory: dump N written ...`).
- Open: the screen's roll / turn defaults (step 1); the weapon slot names; the fire-mode / muzzle values; whether the gun hand
  reaches the box comfortably (margin / depth); which HUD store ids hold health / injury (lead: float 0xAB) and the selected item
  (0xA8, value offset by type); whether the item list is really comp+0x24 / +0x2E and which categories 2 / 3 are; item names.

## Hands at the solve, solve rotation (2026-12-16)

User: the gun "hitches and jump a cm or so" when the aim crosses straight ahead (static grip on or off), and moves "very
choppy". Two workflow traces + a review (all code paths in game.cpp / stereo.cpp):
- **Frame order:** the animation job (ApplyPoseEdits, point 6) runs BEFORE the frame callback; the callback reads the pose
  (PlayerHeadPoint -> IkFrame builds s.target from g_worldHand / g_handRel of the PREVIOUS callback -> RebaseHandTargets on
  the Head bone just read), and only then stereo samples the controllers (LatestHands -> SetHandTargets /
  SetHandHeadOffsets). Image K = the pose solved before callback K with the eyes from callback K's head sample, so the
  gun carried a controller sample 2 callbacks old (~70 ms at 28 fps).
- **Stale rotation:** the solve used s.frameRot (the previous callback's entity rotation) for HeadBoneIk's capsule yaw,
  root counter-turn dRoot, head delta and the hand targets, while the engine draws with the rotation of the frame being
  drawn. The shooter-stance capsule holds ~7-10 deg off the head look, then catches up (near the middle of a sweep), so
  the drawn body / hands / gun swung by the per-frame capsule step about the capsule while the decoupled view didn't.
  Live check (11:30, "solve rotation" line): the solve's own read vs the drawn rotation 0.0 deg max; the old way up to
  4.3 deg.
- **Fix:** SolveRotationFrame (point 6, on foot, not in a scene) reads the entity rotation through EngineWorldTransform
  (writer bits checked) -> g_solveRot (rejected if > 20 deg from s.frameRot); HeadBoneIk uses g_solveRot (also
  g_hbFrameRotUsed, so stereo's rebase is identity). RefreshHandTargets (right before the arm IK): every valid target
  re-expressed in g_solveRot's frame (conj(solve) * frameRot), then placed again from stereo::NewestHandRel (newest
  LatestHeadAndHands sample, the callback's placement `place`, the eye offset turned by the headset's turn since the
  callback: B * hmd_new * conj(hmd_K) * conj(B), B = headRot * conj(hmd_K)) on the Head bone as this solve posed it
  (BoneModelOf chain walk), grab / ctrlPos / rot carried by dq = crNew * conj(ctrlRot). The off hand is not refreshed
  while it carries a magazine (g_mrMagOut) or an attachment (s.attachHeld): those are placed at the callback from its
  target. Settings kHandsNewestSample / kSolveFreshBodyTurn (Arm IK). Logs "hands at the solve (1 s)", "solve rotation
  (1 s)".
- **Left:** at 25-30 fps everything moving with the hands or the head steps at the game rate (rotation-only reprojection
  on the Oculus driver; motion smoothing unsupported). Static grip calibration and the callback's grab tests still use
  the callback's targets (mm-level). (Corrected 2026-12-19: the driver is Valve's Steam Link, `vrlink`; "oculus" is its
  tracking-system name. See "Frame synthesis (2026-12-19)".)

## Magazine pull, seat entry and seat neck (2026-12-16 evening; built + deployed 22:17)

Status 2026-12-17 (user: "Works"; the 12-17 09:43-10:27 log, the only run of this build: 11 grabs, 10 pull / reseat cycles,
10 magwell snaps reaching "the pulled magazine is at the hand's hold now"): WORKING -- the pull following the hand, the
reseat arming, the magwell snap, and the seat entry spin (user: the driver-seat animation plays "with no additional
spinning"). NOT exercised in that log: the click-back (the kPulling push-back below: 0 "pushed back in, it clicks into place"
lines -- the 10 pull / reseat cycles were the kEmpty reseat path, "the pulled magazine reseated"; the user's "Works" may cover
it, the log has no click-back event), the pouch snap's height fix and a full reload (0 let-go throws, 0 "game's reload asked",
0 pouch grabs, 0 seats). The seat neck has only its reference-pose read logged.

- **Pull (ManualReloadFrame kPulling):** the grab stores `grabHandInGun` = the hand in the gun root's frame. Each frame
  `target = -dot(hand - (root.p + root.q * grabHandInGun), wellAxis)`: how far the HAND has moved down the magwell line,
  not the magazine held rigidly off the wrist (a wrist tilt used to slide it). Stretch band kMagPullForceCm, default 0
  under the new key MagPullStretchCm (was 1.5 cm). Click-back: `movedOut && pathS <= 2% travel && target < -max(band,
  0.5 cm)` clears movedOut and keeps kPulling (no drop to kIdle, no re-grip). `!grip || broke` still go to kIdle.
- **Reseat arm (heldGoingIn):** leftWell arms on `d > lockR || along < -(seatRange + 1 cm)`. Before, only d > lockR
  (6 cm) armed it, so a magazine freed at 3 cm and pushed back stayed drawn seated (slideIn lockT = 1) but never seated
  and was thrown + reloaded on release.
- **Magwell snap (cameFree, kMagwellSnap < 2):** handInMag.p[2] = the gripped height (snap 1) or -kMagHoldCm[2] (snap
  0); it used to be gripped + hold (doubled). The pouch snap got the same fix. snapFrom / snapTo are eased by
  smoothstep((dist(asGripped, seatML) - pull) / range) while kEmpty && magInHand && !flying; done at f >= 1 (log
  "the pulled magazine is at the hand's hold now").
- **Seat entry spin (stereo.cpp seat frame):** the seat forward (kSeatFrom -> kSeat) and the zero-yaw turn (seatZ)
  were two slerps, each taking its own way round (19:54 log: +177 and +95 left for a real 88 right). Now one slerp
  from kSeatFrom to kSeat * zEnd, then the applied z turn taken back out: `k = Slerp(kSeatFrom, kSeat*zEnd, sm) *
  conj(zq)`.
- **SEAT NECK (HeadBoneIk, before WalkParents):** in a seat with BodyHandoffLevel() < 2, the neck's local rotation is
  nlerped toward the reference pose's ([owner+0x1F0] bone s.neck, RefNeckLocalRot, cached per owner, retried every
  0.5 s) by kSeatNeckAnimPct (default 0 = held). The view rotation already comes from the root (SeatHeadRotation), so
  this changes only the Head bone's position = the eye anchor. The hold ramps in / out over kSeatTurnSeconds (review:
  it switched in one frame at Boarding -> Seated, and SeatHeadSmooth restarts on that frame). Open: the rest pose may
  drop the eyes on a leaning bike seat; if so, hold only the turn about the seat's up axis (dP = cur * conj(ref),
  twist about the root's up in the chest frame).
- **Review fixes (same build):** ExactLocalPose takes an optional PageCache and checks every hop; census Pieces reads
  the resource id with a page check; play baselines slow to 5 min once the 40 summary lines are spent (logged once);
  hudsrc BankFor keeps one entry per S up to 128 (oldest out one at a time), and the 12 decoded-text check lines
  have their own counter.

## Compass swipe + the swipe cycle (2026-12-17; built, deployed with the review fixes below, untested)

User: "Compass works with priority, where aim pings, map beacons and guided mission markers appear on the compass. Please add a
grip box to swipe though the markers just like our touch screen. It did initially pick up a marker to a item pickup in the world
nearby, but after picking that up it hasn't done so again."

### The box (game.cpp BodySlotsFrame; the wrist screen's page swap is the model)
- `PanelGrabBox(oc, op, oq, wM, hM, marginCm, depthCm, center, q, sizeCm)` (after `kSlotCompass`): the wrist block's math moved
  verbatim and now shared -- `vrhud::OpenVrToRig`, the 1 cm push (rig local -Y = out of the face), `QuatRotate(oc.ctrlRot)` +
  `oc.ctrlPos`, `QuatMul` + `NormalizeQuat`, size {w + 2 margin, depth, h + 2 margin} cm (InGunBox axes: x the panel's right, y
  into it, z its up). The wrist block now calls it.
- The compass box: `vrhud::WatchPanelOffset(off)` (the watch's own placement formula, height = width) -> `PanelGrabBox` with
  `VrHudCompassGrabMarginCm` (0-10) / `DepthCm` (2-30). Live only with VR HUD + compass + `VrHudCompassGrab` + priority > 0 +
  `FirstPersonFeatures()` + the off controller's pose + `!s.twoHanded && !s.gripNow[off]` (the off hand free; `s.twoHanded` is only
  ever true while the off grip is held, so the grip test alone covers the static grip too) + `vrhud::WatchShown()`.
- The press (GUN hand only, `canTake`): `compassIn`, `compassTakes` = priority > the slot's score and > the NVG grab's when also in
  the goggles' box. In both the wrist's and the watch's boxes: the higher priority, a tie the box whose centre is nearer the grab
  point (`Dist3`); the loser logs nothing more (`lostToOther`). A box that lost to a slot / the NVG grab logs the REAL winner
  (review fix: `winner` / `winnerPrio` computed once after the arbitration in the take order wrist -> compass -> NVG -> slot,
  and `blocker` = what the box's priority didn't beat: the slot's score, else the NVG grab's; before, with the hand in both
  boxes, the wrist's line could name the slot while the compass box took the press). Taken: `s.slotHeld[side] = kSlotCompass` (-4),
  `TakePress(kByCompassSwipe)` (PressTaker appended). Release: <= the wrist's tap time ("Page swap: quick grip within", shared) ->
  `hudsrc::SwipeCompass(+1)`; >= `vrhud::kWristHoldMs` (600) -> `SwipeCompass(-1)` (ignores the wrist's "Hold does" choice); else
  nothing. After the loop `vrhud::NoteWatchGrab(hover, held, holdReady)` while the box is live or held. kSlotCompass < 0: no pad
  mask, no slot view box (the overlay budget: 114 + 6 + 2 more boxes' 12 faces would pass SteamVR's 128), slotKeeps keeps the arms.

### The swipe cycle (hudsrc.cpp, the game thread)
- `SwipeCompass` -> `g_compassSwipe` (atomic); Frame: `step = ConsumeCompassStep() + g_compassSwipe.exchange(0)`, `via` "swipe" /
  "dashboard" / "swipe + dashboard"; `CompassFrame(s, now, wanted, step, via, listButton, report)`. A step while the compass isn't
  wanted is dropped (logged).
- `MarkerState`: `cycle` (`CycleEntry` {h, M, desc, rank, dist}), `picked`, `pickMode`, `lastStepAt`. The cycle is [Auto, marker
  1..n] in every mode. Order: `CycleRank` (PrioRank: Ping 0, Beacon 1, tracked Objective 2; else 3 + the category index), then the
  distance at joining. `StepCycle`: fresh order (`SyncCycle(true)`) when empty or 15 s (`kCycleFreshMs`) since the last step, else
  `SyncCycle(false)` (drop entries no longer candidates, insert new candidates where they sort); at = the shown target's place + 1
  -- the pick's, or (review fix) Auto's own target's when Auto has one in the cycle; 0 otherwise; to = (at + step) mod (n + 1); from
  Auto with a target a `to` of 0 goes on past Auto (`step > 0` -> 1, else n). Before, Auto was always place 0, so the first Next
  re-picked cycle[0] -- under Priority almost always Auto's own target (the arrow didn't move, "Priority" -> "Picked"). to 0:
  `picked = false`, `ChooseTarget(mode, "swipe: Auto")`; else the entry's candidate is the target, `picked = true`,
  `pickMode = targetMode = mode`. Each finished scan with a non-empty cycle runs `SyncCycle(false)`. One marker: a step only
  switches it between Auto and Picked.
- A pick holds until: `Revalidate` fails ("gone"), it isn't a candidate after a scan (its category off / changed, off the game's
  compass with that option, or gone -- `DropPick` says which), "Compass target" changes, or the marker manager changes. Then back
  to Auto (`DropPick` logs, ChooseTarget runs on that path). Menus / the map (`!wanted`) keep a pick (`haveTarget` kept only when
  picked); the first frame back re-checks it.
- THE TARGET THROUGH A MISSED PASS (MarkerScanStep, before the sort): a compaction can move the target into a slot the pass has
  already checked. A target not in `found` is followed by `Revalidate` (its own index), then that entry goes through `CheckEntry`
  + the categories on + "only on the game's compass"; kept with the fresh reads when it passes (logged). Deviation from the plan's
  "Revalidate passes": CheckEntry too, so a target the pass did see and filter out (category off, untracked, disabled, off the
  game's compass) still leaves instead of being put back with its old category.
- Labels: `s.compass.label` = the category (Other: + the kind) + " n/m" (its place in the cycle) when picked + " (area)". The note:
  "Picked: ..." or the mode's Auto ("Priority: nearest" when Priority fell back to the nearest). Snapshot `compass.mode[24]` /
  `compass.picked` (vrhud.h): "Picked" or the Auto name, set whenever the compass is wanted.
- `kCompassTargetNames[1]` "Picked" -> "Nearest, held" (`ModeName(1)` the same; value and rule unchanged, the saved ini too).

### Ping diagnostics (hudsrc.cpp `LogPingShapes`)
- 12-17 09:43 log: #1283 "Ping" (82 m, there at the first scan after loading) went at 09:49:59.039, 0.7 s after the loot
  interaction GRB.exe+4848008 started; #1284 (85 m) went at 09:50:19.055 with the gun pointer change after the weapon-pickup
  interaction GRB.exe+4A3A428. The real aim ping #1314 appeared 0.2 s after an A press and lived at most 21 s. From 09:51:59 on
  every scan shows Ping 0 -- no other item got a marker of this shape. MarkerCategory's fields (source 1, icon 0, world + compass
  styles) can't tell them apart; the one real-ping dump record predates desc+0x08 / M+0x25C, and its owner vtable GRB.exe+46A1368
  is also every map place's owner's. No discriminator proposed.
- Now: each finished pass collects the Ping-shaped candidates (before the categories' filter, up to 32: `ScanPass::pings`);
  `g_pingSeen` {M, desc, at, i, missed}. "appeared" (desc, desc+0x08 data id, kind, flags, M+0x25C..+0x25E, owner + vtable as
  GRB.exe+X, distance, on the game's compass, "in the first pass: there at load"); "gone after X s" once missing from 2 finished
  passes in a row. Cleared with the manager.

### vrhud.cpp
- `WatchShown()` (`g_watchShownAt`, stamped in the watch's visible branch only with an overlay handle, not failed, `hasContent`),
  `NoteWatchGrab()` (`g_watchGrab` / `g_watchGrabAt`), `WatchPanelOffset()` (PanelOffsetPose of the watch's rows, mirrored like the
  wrist; the watch loop now places the overlay with it: `FromPose(op, oq)`, the same R as PanelOffset).
- `WatchView` gains `mode`, `picked`, `ring`. `DrawWatch`: the mode line (14 px; bold amber when picked) and, drawn last, the ring
  (radius 120): 1 amber hover, 2 green held, 3 blue past the hold, 4 thin grey = the box live with "Show grip slots" on. The key
  adds mode / picked / ring. The wrist screen's border gets the same state 4 (a 3 px grey frame). Mode line (review fix): it was at
  cy-58..cy-36, BEFORE the opaque arrow, whose stem (radius 40-58, 7 px) crossed it with the target ahead. Now text box cy-38..cy-20
  (inside the stem's inner end straight ahead; the distance's digits start ~cy-9), drawn AFTER the arrow on its own `PlateRound`
  (text width + 12, max 136 px, cy-39..cy-18, radius 10): a diagonal arrow loses at most a corner under the plate.
- SlotsPage: "Compass watch (gun hand)" / "Tap next, hold back" (the compact page's 12 cells can drop it).
- The report line adds the compass mode / picked, the watch shown / hidden and the swipe box state.

### Settings (Weapons column, "VR HUD", after "Previous compass target"; default_settings.h VR HUD chunk)

| Key | Label | Default |
|---|---|---|
| `VrHudCompassGrab` | Compass swipe: quick grip on the watch ("gun hand: tap next, 0.6 s hold back") | 1 |
| `VrHudCompassGrabMarginCm` | Compass swipe: box past the edges (0-10 cm) | 2 |
| `VrHudCompassGrabDepthCm` | Compass swipe: box depth (2-30 cm, "through the watch") | 8 |
| `VrHudCompassGrabPriority` | Compass swipe: priority (0-10; "slots 3-6, NVG 7, page swap 8"; 0 = off) | 8 |

EntryVisible (before the VrHudCompass / VrHudWrist prefix rules): `VrHudWristGrabTapSec` (shared tap time; note now "= the next
page / marker") with (wrist && its page swap) || (compass && its swipe); the `VrHudCompassGrab*` tuning rows only with the swipe
on. `VrHudCompassNext` / `Prev` (same keys) notes: "the marker after the one shown (= the swipe)" / "the one before (= a hold on
the watch)" (review fix; were "Auto, then each marker ..." / "back one ...").

### Log lines (all capped)
- game.cpp: `compass swipe: <hand> hand on the watch (let go within 0.35 s = next marker, after 0.6 s = previous)` (300); `compass
  swipe: <hand> hand let go after X s -> next marker | previous marker | nothing (between a tap and a hold)` (300); `compass swipe:
  ... in the watch's box, but the swipe's priority N is not above <slot>'s priority N | the NVG grab's priority N -- <the wrist
  screen's page swap | the NVG grab | slot | nothing (no slot there)> (priority N) takes the press` (50; the wrist screen's line
  the same shape, `the page swap's priority`, naming the compass swipe when it won); `grip boxes:
  <hand> hand in both the wrist screen's and the compass watch's boxes -- <which> takes the press (priority W / C[, the nearer
  box])` (50).
- hudsrc.cpp: `compass: <via> next|previous -> #N <cat> kind 0xK at D m (picked j/n; Auto = <mode>)` and `-> Auto (<mode>)[ -- no
  markers in the categories on]` (300); `compass: swipe order (n): Ping #1314 11 m, Beacon #1305 179 m, ...` (fresh order, up to 6;
  100); `compass: picked #N <cat> (kind 0xK) gone (failed its re-check through the list) | left the candidates (its category is
  off) | left the candidates (its category changed, or not on the game's compass) | dropped: Compass target changed -- back to Auto
  (<mode>)` (200); `compass: no marker manager | the marker manager changed -- the pick #N <cat> dropped` (20); `compass: Next /
  Previous (<via>) dropped -- the compass is off (menu / VR HUD off / not first person)` (10); `markers: the target #N <cat> was
  missed by this pass (moved by a compaction) -- kept: it passes its re-check` (50); `markers: Ping-shaped marker #N appeared[ (in
  the first pass: there at load)]: desc ... id ... kind ... flags ... +0x25C .. .. .., owner ... (vtable GRB.exe+X), D m, game's
  compass 0|1 (M ...)` and `markers: Ping-shaped marker #N (M ...) gone after X s` (100 together).

### Test
1. Compass on, Priority. Look at the watch: the mode line says "Priority" just above the distance; walk toward the target (arrow
   straight up) -- the line stays readable. With "Show grip slots" on, a thin grey ring = the swipe box is live (the wrist screen
   gets a thin grey border the same way).
2. Gun hand into the watch: the ring turns amber. A quick grip: "Picked" in amber and the marker AFTER the one Auto showed (Auto
   on Ping 1/3 -> "Beacon 2/3": the arrow moves); the log `compass swipe: right hand on the watch ...`, `... let go after 0.2 s ->
   next marker`, `compass: swipe order (3): ...`, `compass: swipe next -> #... (picked 2/3; Auto = Priority)`. Tap again: 3/3,
   then back to Auto ("Priority"), then 1/3. A hold from Auto on 1/3: 3/3 (the one before, round past Auto).
3. Hold 0.6 s (the ring turns green, then blue) and let go: back one. Between 0.35 and 0.6 s: nothing.
4. Grip the handguard with the off hand: the ring goes away (the box isn't live). Same while the off hand holds a magazine.
5. Pick a beacon, open the map / a menu, come back: still picked. Remove the beacon: `compass: picked ... gone ... -- back to Auto
   (Priority)`. Pick a marker and change "Compass target": `dropped: Compass target changed`. Pick one and turn its category off:
   `left the candidates (its category is off)`.
6. Dashboard "Next / Previous compass target" in Priority: they step the same cycle (`compass: dashboard next -> ...`).
7. Ping diagnostics: place an aim ping near a loot item / a weapon on the ground (one that gets a "Ping" marker) and press "Write
   marker list" while both exist; send bpvr.log (`markers: Ping-shaped marker ... appeared / gone after`) and bpvr_markers.txt.
- Open: should the compass hold follow the wrist's "Hold does" choice (now always previous)?; a separate, longer hold?; Picked ->
  "Nearest, held" rename (display text only); should a menu reset a pick?; loot on the compass (a category once a dump names it)
  vs keeping item markers out of Ping. (Resolved by the review fix: the first Next from Auto goes to the marker after Auto's.)

## Scene double and the bokeh depth of field (2026-12-17; built, deployed with the review fixes below, untested)

User (census v2 run, 12-17): the conversation body "that is not idle animated and part of the conversation does have a head, but it
isn't wearing my headgear (cutscenes seem to always remove it) / There was not visible body under me / With third person off the camera
stays in the same position as on ... the blur is gone"; a second NPC "never had any blur". Files: game.cpp (`scenedouble`, census
fixes), game.h, stereo.cpp, nvg.cpp / nvg.h, hudeye.cpp / hudeye.h, postfx.cpp, settings.h / .cpp, default_settings.h,
shaders/bokeh_copy.hlsl + build_bokeh_copy.cmd + bokeh_copy_ps.h. Evidence: bpvr.log 10:25-10:27 (four talks: NPC A and NPC B, third
person on and off) and bpvr_prev.log (12-16 evening).

### Evidence: the scene double
- The real player entity never moves in a talk (00000247144A2180, censuses 2-7: -3870.62 3053.03 458.69); from 5.3 s in the game
  hides one of its pieces. The eyes rode that frozen head (census: its model Head 0.04-0.25 m from the eyes' head point).
- The double is a NEW character entity (vtable `GRB.exe+46A1368`) the game makes for the talk and frees after it; its pose owner's
  `[owner+0x10]` = itself.
  - A-on `0000024719AE49F0` (census 3, appeared between 0.3 s and 5.3 s): 1.9 m from the player, model pose 588 bones (the player 596),
    21 mesh pieces, 20 of the player's 27 ids, 17 not the base body's; GONE after the scene. A-off `000002471F7132A0`: same shape and
    spot. B-on: none at 0.3 / 5.3 s; at 10.3 s, in the theater part (theater 1 of 95 playing), `00000246CF10A190`: 518 bones, 16
    non-base ids, 4.6 m. B-off `000002471F7AC800`: 588 bones, 17 non-base ids, 1.0 m.
  - The NPC is swapped for a scene copy too (A: 464-bone `0000024795488360` -> `0000024719C08B20` / `0000024758F38D60`).
  - NPCs share 0-3 non-base ids. "Bone count within 16" alone would miss B's 518-bone theater double: the test is 8+ non-base ids.

### `scenedouble` (game.cpp, after `scenecensus`)
- Settings: `kConversationSceneDouble` (key `ConversationSceneDouble`, Game effects, default 1, note `gSceneDoubleNote`: "looking
  (search N; F whole-memory)" / "found, X m away" / "now: in its head" / "not found (40 searches)" / "not looking: nothing would use
  it now" / "no scene now" / "off"). Runtime flags (no ini):
  `gSceneDoubleEyes` (the eyes are in it, stereo.cpp), `gConvDoubleWanted` (third-person-off conversation page, held 0.5 s).
- `Step(stereo)` = `SceneDoubleStep`, game thread, from HudScaleFrame after `SceneBodyCensusStep` (forward-declared there and in game.h).
  Scene = the setting && (`gConversation` || `CutsceneOn()` || `gConvDoubleWanted`). At its start: a new generation (`g_gen`; older
  results dropped), the state forgotten, the first search at +0.3 s. A worker's result is adopted when none is kept or it has more
  non-base ids (the old one's pieces shown again first). `g_dropped` (16, oldest out): {entity, `searches` started when it was let
  go}; a result for that address is refused only when `r.search <= searches` (review fix: it used to be refused for the rest of the
  scene, silently, so a double the game re-made at the same address for the next theater part was never taken; a search begun
  after the drop re-checked vtable / ids / pose owner / Head itself; the refusal logs once a scene).
  Validation: the vtable every frame (page-checked); every 0.5 s `scenecensus::Pieces` >= 8 non-base ids of `meshhide::g_cur` and
  within 12 m of the player; a failure lets it go (pieces shown again, or forgotten unwritten when the vtable is gone) and searches
  at once (the back-off reset). At the scene's end: pieces shown again, everything forgotten.
- SEARCHES (review fixes): only while a CONSUMER exists -- `stereo && (gConvDoubleWanted || (gSceneView && kSceneHeadView &&
  UserViewProfile() != 0))` (the reviewer's formula without `stereo` on the first term: its only reader, UpdateEyesLocked, runs
  only once stereo is set up); none = no search (a kept double is still validated), the note "not looking", one log line a scene
  after 1 s. Due while none is kept (`nextSearchAt`) or the theater's playing count changed (read every 0.25 s; resets the
  back-off); one at a time; 40 a scene. The worker posts `Done` {search, gen, found, full} with its result under `g_mutex` (read
  together); at a search's end with no double kept `nextSearchAt = end + min(1000 << min(empty-1, 3), 8000)` ms -- 1, 2, 4, then
  every 8 s (before: due 1 s after the last STARTED, so ~3 s whole-memory passes ran back to back, up to 40 a scene, also in flat
  cutscenes and with the head view off). Whole-memory passes: `kFullCap` 4 a scene (`Job::allowFull`), then the hint regions only
  (logged once a scene).
- `Worker(Job)`: `ScanSorted({GRB.exe+46A1368})` over the hint regions (200000 hits), then, if nothing passed and `allowFull`, all
  private RW memory (2000000 hits). HINTS (review fixes): `g_hints` = {address, AllocationBase} of the doubles adopted this session,
  one per allocation (a newer one in the same allocation replaces it), 8, the oldest out; the job carries the player's address +
  these, and the WORKER makes the regions afresh (`HintRegions`): `HintRegion(a)` needs a in committed private PAGE_READWRITE memory
  now, then spans the whole allocation from `AllocationBase` to its last region (walked with VirtualQuery while `AllocationBase`
  matches, `kHintWalk` 4096 regions) -- VirtualQuery(a)'s own region started at a's page, so a double allocated lower in the same
  heap segment was missed and the search fell through to the whole-memory pass -- clipped to a 256 MB window round a inside the
  allocation; overlapping regions merged. `ScanSorted`'s regions path now queries each region again as it reads it and reads only
  its MEM_COMMIT / MEM_PRIVATE / exactly PAGE_READWRITE runs (as the whole-memory path; before it read the stored {base, size}
  blind, so a region released and reused for a thread stack could have its PAGE_GUARD page consumed by the SEH read). The dropped
  magazine's hint regions (`DropSearchThread`, `RegionOf`) go through the same path and get the same check. Each hit,
  sorted / unique: not the player, 8-aligned, `pages.Ok(e, 0xB0)` and the vtable again; `EntPos` (link `[e+0x10]` and the block
  page-checked) within 10 m; `scenecensus::Pieces(..., &pages)` >= 8 non-base ids; `ExactLocalPose(..., &pages)` owner with
  `[owner+0x10] == e`; `scenecensus::ModelHead(owner, Crc32("Head"), ..., &pages)` with >= 100 bones. Best = most non-base ids, then
  nearest. Posted under `g_mutex`.
- `ReadChain`: `[owner+0x1F8]` (page-checked to +0x250, the skeleton to +0x78, the first bone), the records `[[pose+0x240]+0x70]`
  (16 bytes each: parent = word 0, CRC32 name = words 6-7), the Head's ancestors (a root = parent 0xFFFF or >= itself, as
  WalkParents), and the reference `[owner+0x1F0]`: the path's rotations composed from the root at `kRootBaseFacing` (as ExactHeadPoint).
  No reference: the player's `g_headBoneRefRot` (logged). Re-read when the owner or the local pose pointer changes; a failure is
  retried after 0.5 s.
- `ReadHead` / `HeadView` = `SceneDoubleHeadView` (once a frame, `g_frame`): the path's 32-byte bones composed (pos + parent.q *
  local.pos, parent.q * local.q); its frame = `EngineWorldTransform(ent)` (the node page-checked to +0x74, the block's writer bits
  clear), else the block read directly; `MatrixQuat(rows, g_frameColumns)`. NOT `EntityRotation`: its "character transform" line
  logs each change of entity, and the player's is read every frame too. World Head = `BoneWorld` with flag bit 26 cleared, rotation =
  frame * (model q * conj(ref)). Torn-read guard: a jump over 0.5 m from its frame held up to 3 frames. A failed read while the same
  double is kept gives the last good one for 0.25 s (a third-person-off scene view would otherwise end and take its straight-ahead
  again). Once per double: its Head against its model pose's `[owner+0x200]` Head (the engine's placement) -- a check of the chain.
- `HideStep(want)`: the double's components `[e+0x90]` / u16 `[e+0x9A]` 1..256, page-checked, vtable `GRB.exe+45E2BD0`, id
  `[[c+0x38]+0x10]`; ids = `meshhide::g_pieces` with `want && headPath` (the player's profile's head pieces). Bit 0x04 at `+0x58`
  set when clear (tracked in `g_hidden` as (comp, id)), cleared on ours otherwise; a component with another id: our bit off,
  forgotten; one no longer in the list, or the entity not reading as the double: forgotten unwritten. `SceneDoubleHideNow()`:
  stereo.cpp on the frame the eyes enter. The only game-memory write here; the same kind MeshHideStep makes on the player.
  ENTRY FRAME, THIRD PERSON ON (review fix): MeshHideStep runs before UpdateEyesLocked, and with the temporary Third Person
  profile in force it builds with head mode 0 until `gSceneHeadView` (raised in UpdateEyesLocked, the same frame the eyes enter)
  makes it use the user set next frame -- so HideNow found no ids and the head showed for a frame. Now meshhide `Rebuild` keeps
  `g_userHeadIds` (want && headPath, sorted) whenever it built with the user's own settings (`g_piecesUser = userSet ||
  !gTemporaryProfile`; empty kept too: the user's head mode 0 hides nothing), and HideStep takes those while `!g_piecesUser` (one
  such rebuild this session: `g_userHeadIdsOk`; else the current list, as before). The hidden line then adds "your own profile's,
  kept from its last piece list". (The reviewer's other option, an "armed" frame before the eyes move, would delay the entry.)
- Census fixes (`scenecensus`): `kDoubleIdsAny = 8, kDoubleBoneSlack = 16`; BODY `dbl` = 100+ bones && (8+ non-base ids || (bones
  within 16 of the player's && 5+)); the pose-owner scan takes bone counts within 16 (was exact); both labels ` -- LIKELY A SCENE
  DOUBLE of the player (B bones to its P; N of its non-base piece ids)`; `Snap::doubleEyes` -- with the eyes in the double, the
  eyes' head point is its last Head (`scenedouble::LastHead`) and the header says "on the scene double's head".

### stereo.cpp
- FrameUpdate (after `g_convSceneHeld`): `gConvDoubleWanted` = the page 0x17 with third person off (held 0.5 s through its drops) &&
  the setting && `FirstPersonFeatures()` && `UserViewProfile() != 0`.
- UpdateEyesLocked SCENE VIEW: `dblConv = gConvDoubleWanted && !gSceneView`; `dblRead` = the setting && (gSceneView || dblConv) &&
  `SceneDoubleHeadView`; `scene = gSceneView || (dblConv && dblRead)`. Head view when `(dblConv && dblRead) || (kSceneHeadView &&
  UserViewProfile() != 0 && (dblRead || (haveHeadPoint && HeadBoneWorldView)))`, the double's head used when read; `inHead` = always
  with dblConv, else the camera within kSceneHeadMeters (+0.5 to leave) of that head. A switch between the player's head and the
  double's is a new head view (`headYaw`, `startHp` again). `gSceneDoubleEyes = headView && dblRead` (false outside a scene);
  `SceneDoubleHideNow()` on the frame it rises.
- HEAD BONE block: with `gSceneDoubleEyes && gConvDoubleWanted && !gSceneView` (`dblKeep`) anchor / headRot / headOffset are saved
  before it and put back before `right / forward / up` -- it still runs for the real body (pose read, body IK, hands); the AER pair
  already holds the scene-view values.

### The blur: the game's bokeh DoF (nvg.cpp, hudeye.cpp)
- SHADER NAMES: the ShaderId (DXBC checksum bytes 4..11, little-endian) of every container export `sg_<name>_ps` that has a
  `g_<name>_ps_size` (nvg.cpp `ReadNamesRaw` / `ReadNamesFrom`, in TakePrintsFromFile while the file is mapped; ~2400). Ids:
  `5944C1A4341D9F70` TextureMulColor_ps (cb_g_DirectDisplay, point sampler: a plain textured quad), `1F2C22C5C55F489F` BokehDOFWeight_ps,
  `A8EEDDA39BA9728A` BokehBlur2_ps, `4DD4642564FC4987` TemporalAA_ColorBoxYCoCg(_Clamp)_ps, `E41C66E462632E51` PassThrough_ps /
  Texture_ps, `BFC7637642ADE693` LightFlare_ps (full list: scratchpad wf4/conv/shader_ids.txt). API `ShaderIdName(id)`,
  `ShaderName(ps)`, `ShaderNamesReady()`.
- The bokeh: BokehDOFWeight (t0 t_DepthBuffer, t1 t_SourceTexture0, cb5 cb_g_DOF: colour * 16 * CoC, CoC = clamp(|P.x / depth + P.y|
  * P.z, 0.075, 64)), BokehBlur1AB(_HQ) (two targets), BokehBlur2(_HQ) (t0 depth, t1, t2 -> (sum / weight) * 1/16, alpha 1/16). It
  drew only in third-person talks (dlgcam GRB.exe+20E4FC0 / director GRB.exe+20E7A30 running): 12-16 19:43:57 BokehDOFWeight 1102
  draws, 19:45:15 BokehBlur2 2742 draws, never in play; with third person off none. 12-17: A-on 19 passes (16 listed = A-off's
  16; the 3 hidden by the 16-line cap = the bokeh by draw count), B-on's 6 hidden passes < 816 draws each (at most a short bokeh:
  "never had any blur"). Neither postfx gate covers it (DofEnabled answered off by the game; the depth range blur never drew).
- nvg.cpp `kBokehNames` {BokehDOFWeight, BokehBlur1AB, BokehBlur1AB_HQ, BokehBlur2, BokehBlur2_HQ} fingerprints + `Track()` (as the
  blur shaders), `MatchBokeh` in HookedCreatePixelShader; `BokehStage(ps)` 1 / 2 / 3.
- hudeye.cpp `BokehDraw<K>` from DrawDetour after the backdrop skip: links by resource across contexts (`bokehdof::g_links`, 8:
  {target, the scene's SRV referenced, its resource, Present no.}, let go after 2 Presents at OnPresent): Weight RT0 -> its t1;
  Blur1AB RT0 / RT1 -> its t1's scene; Blur2's scene = its t1's. Gate: in a conversation / cutscene `!kDepthRangeBlur`, else
  `FirstPersonFeatures() && !kDepthOfField`. Blur2: blend on RT0 -> skipped; RT0 == the scene -> skipped (in place); same w / h,
  1 sample -> `BokehCopyDraw`: the mod's copy PS (`g_bokehCopyPs`: Load at SV_Position, alpha 1/16 as BokehBlur2's) and the scene
  at t0 via the originals, the game's draw args, the NVG cut wrap; the real PS (PSGetShader) and t0 put back; else left. The copy PS
  is made once from the context's device. `RecentBokehReplaced()` (2 s) -> postfx `gDrbNote` "off; bokeh replaced".
- SkipConversationBackdrop: a bokeh stage is never skipped or learnt there (its last pass's target would be left unwritten).

### The backdrop learner (hudeye.cpp)
- `Learnable(id)` = no engine name, or a name with Blur / Bokeh / DOF. Learning AND the "new to the baseline" skip need it; a known
  id needs it to be skipped. `LoadBackdropIdsAsync` drops saved ids that aren't (waits up to 5 s for the names; saves the file).
- Forget race: on 12-17 `5944C1A4341D9F70 drawn in gameplay -- forgotten` came at 10:25:24.104, 18 ms before `menu page 0x17 up`
  (the conversation's first frame drew while `g_baseLearn` was still true) -- the same draw put it in `g_convBase`. Now a learnt id
  is forgotten only after drawing in 30 separate Present frames of real play (`g_playChecked`: ps -> {id, last Present, frames});
  every baseline insertion is kept with its time (`g_baseRecent`) and those of the last 1.5 s are dropped when a scene starts.
- Summary: 40 pass lines (was 16), each with its name; `g_convPasses` 48 / 64 (was 24 / 40); after the list `conversation backdrop:
  new since the last <kind>: <names>; gone: <names>`.

### Log lines (all capped)
- `scene double:` (80 a session): `a conversation|cutscene began -- looking for the player's stand-in`; `FOUND entity E (B bones, the
  player P), N mesh pieces, S of the player's I ids (K not the base body's), D m from the player, its Head H m from the player's
  head; T ms into the scene (hint-region|whole-memory pass, search N, M ms)`; `search N found the same entity E again`; `none yet
  (search N: C entities within 10 m checked, best K non-base ids; hint regions + whole memory | hint regions | hint regions only:
  the whole-memory cap, X MB of hint regions; M ms)` (searches 1, 6, 11, ...); `entity E replaces F` / `entity E (search N) not
  taken`; `entity E (search N) not taken -- it was let go in this scene after that search began (a later search may take it
  again)` (once a scene); `4 whole-memory passes in this conversation|cutscene -- the hint regions only from now (the player's and
  N double(s)' memory)` (once a scene); `no search now -- nothing would use the double (stereo is off: a flat scene | no scene
  view: ... | "Scenes: stay in your head when close" is off | your own view profile is Third Person)` (once a scene, after 1 s);
  `entity E dropped (why) -- looking again`; `the reference pose's Head rotation read from its own reference
  pose | NOT read ...: the player's used | NOT read (nor the player's)`; `its Head read through its own parents at ..., D m from its
  model pose's Head [owner+0x200]`; `its head moved D m in a frame and stayed there: following it`; `N head piece(s) hidden on the
  double (why; ...)` / `N head piece(s) shown again (why)` / `... forgotten unwritten`; `the scene ended -- entity E let go`; `40
  searches in this conversation -- no more`.
- `scene view:` `the eyes are on the scene double's head | on the player's head | back on the scene camera (scene camera D m from
  the scene double's | the player's head, ...)`; `the eyes moved to the scene double's head (D m from the player's head; scene camera
  C m from it, limit L m[ -- third person off: always in it])`; `the eyes moved back to the player's head (the scene double isn't
  readable now)` (200 together); the 2 s `head at` line names the double's own frame or the player's frame source.
- `depth of field (scenes):` `N of 5 bokeh shader fingerprints read`; `shader NAME made (P)`; `NAME draw 'D' N verts, RT0 ..., t1
  ..., blend B -- linked ... | REPLACED by the sharp scene | skipped (...) | NOT replaced: ... (left) | left: ...` (once per pass per
  scene, 40 a session); `that conversation|cutscene's bokeh: weight W, blur1 X, blur2 Y draws; R replaced (S skipped, L left; ...)`
  (100); `the copy shader couldn't be made`.
- `shader names: N engine pixel shaders named from the container file (K ids shared by more names)`.
- `conversation backdrop:` `id X is NAME, an engine shader -- not a backdrop: dropped`; `N pass(es) first seen in the 1.5 s before
  this scene dropped from the baseline (its lead-in)` (40); `shader id X (NAME) drawn in 30 frames of gameplay -- not the backdrop:
  forgotten`; pass lines with `(NAME)`; `new since the last ...: ...; gone: ...`.

### Decisions on the open questions
1. The hide bit on the double: written (bit 0x04 at +0x58, only on components validated that frame, tracked and cleared again) --
   heap data, the same write MeshHideStep makes on the player; without it the double's face / hair show from inside its head.
2. The late double: an instant switch (no fade). A fade needs render-side work; the dialogue camera's own cuts are instant too.
3. Coop: no "absent at the scene's start" requirement (a double made before the first search, 0.3 s in, would be missed). A
   teammate with the same gear within 10 m could be taken; the most non-base ids wins, then the nearest. Watch the FOUND line.
4. The bokeh layout: blend -> skip, in place -> skip, same size -> copy, else left and logged. Next if `NOT replaced: its target
   isn't the scene's size`: a sampled (scaled) copy. If the blur stays while `REPLACED` is logged: the blur hunt diagnostic.
5. A-on's 3 hidden passes are inferred to be the bokeh; the raised cap and the names in the next log confirm it.
6. The gate reuses "1st person + scenes: depth blur" (DepthRangeBlur, default 0 unchanged: no new key).
7. Third person off: gated only on the new setting, not on "Scenes: stay in your head when close" (that one is about the dialogue
   camera's distance, which third person off doesn't have).
8. TextureMulColor: no longer learnt or skipped as "new to the baseline" (`Learnable`). Earlier sessions skipped it; if a
   conversation's UI element (bars, a fade) came back, that was it.
9. Who adds the bokeh (a second DoF object or a cinematic adder; the shader set registered around GRB.exe+792970) is not traced;
   the render-side replacement doesn't depend on it.
- Plan deviations: the copy shader writes alpha 1/16 (BokehBlur2's constant alpha) rather than the scene's; the frame fallback
  reads the block directly instead of `EntityRotation` (log spam); `SceneDoubleHeadView` holds the last good read 0.25 s;
  SkipConversationBackdrop never skips a bokeh stage; a known id must be `Learnable` to be skipped.

### Test
1. Talk to NPC A and NPC B with "Conversations in third person" on, then off. Say where the eyes are (frozen head vs the stand-in's,
   1-2 m apart), whether any face / hair shows from inside, and whether the blur is there.
2. Send the `scene double`, `scene view`, `depth of field (scenes)`, `shader names` and `conversation backdrop` lines.
3. If no `FOUND`: the `none yet` lines' "best K non-base ids" say how close it came. If `REPLACED` is logged and the blur stays, or
   `NOT replaced`, say so (next: the blur hunt / a sampled copy).
4. Review fixes: with third person on, the first frame in the double's head shows no face / hair (the `hidden on the double` line
   says "your own profile's, kept ..." on that frame). A flat cutscene (Cutscenes = flat) logs `no search now -- ... stereo is off`
   and no `none yet` lines. A talk without a double: the searches space out (1, 2, 4, 8 s after each end), at most 4 whole-memory
   passes, then `the hint regions only from now`. A theater part that re-makes the double: FOUND again (no silent refusal), or the
   once-a-scene `not taken -- it was let go ... after that search began` line followed by a later FOUND.

## Manual reload cleanup (2026-12-17; built, deployed with the compass / scene double review-fix build)

User: "clean up any old/unnecessary code surrounding magazine grips and reload while preserving exactly how it functions".
Behaviour-preserving: no setting added or removed, no default changed, every state-transition log line kept (some lose
their diagnostic tails). ManualReloadFrame 1511 -> 1378 lines, game.cpp 31820 -> 31293.

Removed (dead):
- `moveToHand` (the lambda in ManualReloadFrame; never called) and the comments naming it.
- SKIP TO THE DROP's leftovers: `g_reloadFastUntil` (only ever stored 0), `g_reloadFastCalls`, `State::ffAt`; and
  `g_reloadSeatAt` (stored at FINISH AT THE SEAT, never read).
- The first dropped-magazine search's leftovers: `EntityOfComp` (no caller), `g_dropKnown`, `DropFind::full`.
- `IkShared::holsterChestPos` (written at point 6, never read; `s.holsterChest` stays for its one-time log).

Removed (settled diagnostics, logging / reads only):
- RELOAD ACTION WATCH (`ReloadActionFrame` with "Reload trace (test)": ReloadActionScanThread's full-memory scans,
  LearnReloadActionPath / ReloadActionByPath, `g_raFound` / `g_raPath` / `g_raCaught`, the +0x100..+0x17F change log).
  ReloadActionFrame now only stores `g_raIds` (STACK CATCH, SigFindAction). Kept: kReloadActionVts, g_raPullAt,
  g_raCaughtWin, g_mdVtCopy, IsReloadAction(Vt), LikelyHeap, LogReloadBoneRef (the CAUGHT line).
- ANIMATION REQUESTS at the reload press (`SigOpenWindow("reload press")` in ReloadTraceOpen: up to 200 request lines + 40
  stack walks per reload, no toggle). The other windows (ADS edges, boarding / leaving a seat, Record) stay; SigHit's
  reload-animation drop has its own 1 s window from g_raPullAt.
- WHO POSES THE GUN (InstallGunMagHook's component dump under Investigation traces); InstallGunMagHook lost its unused
  playerEnt / playerOwner parameters.
- The write-survival counters: the per-frame bone check (`r.checks` / `r.held` / `r.wrote`), `GunMagCounts` with
  g_gunMag.applied / viaPlayer / failed / survived / lost, and the dropped magazine's `dropChecks` / `dropHeld`. Kept: the
  followWorks test (gunHook), r.saved / r.written (restoreBone), dropWrote / dropWritten / dropFrames.
- GAME RE-HIDE WATCH (the per-reload re-hide counters and their three log lines). Kept exactly: the shown piece's per-frame
  `Read +0x58; if (f & 0x06) Write f & ~0x06`.

Factored (same statements, same order, same mutex):
- `stageTarget(inGun)`: the GUN MAGAZINE IN THE HAND target publish (SEATED HOLD, publishMove, the flight, the pouch).
- `endFlight()`: `r.flying = false` + `g_gunMag.flying = false` (THE GAME DIDN'T RELOAD, the flight's end, the pouch grab
  under its `if (r.flying)`).
- `holdGrabOff(baseQ, gripped, snap)`: THE HOLD shared by THE MAGWELL SNAP and THE POUCH SNAP (the pouch's redundant `h`
  went: it equalled gripped for snap 1).

Comments: the MANUAL RELOAD header rewritten to the current flow (both paths: gunHook and the fallback); SKIP TO THE DROP's
labels renamed THE GAME'S DROP (what gameDropSeen / noDropSeen / g_gameDropAt drive); g_mdAction's sources (the STACK CATCH
and SigHit's reload-animation drop); ManualReloadFrame's stranded description moved onto it; the DroppedMag / ManualReload
settings.h comments; the long narratives (GUN DROPOUT GRACE, GUN CHANGE CLEANUP, RELOAD ACTION ALIVE, HudMagPublish, THE
GAME DIDN'T RELOAD, NO GAME DROP) condensed, their labels and the cited review ids (game-1 F5 / F6) kept.

Kept on purpose: the "Reload trace (test)" row (the trace stubs outside first person, call logging, tracing the dropped
magazine); the "Log body / ADS / shot / gun traces" row (its other traces, ATTACHMENT STATES included); the dropped-magazine
fallback and its search (the first pull on a newly seen gun runs before the stage write is seen to hold); Magazine drop
(MagDropHold) and the trace stubs it needs.

## Head height vs head pitch (2026-12-17; built, not deployed, untested)

User: looking around "seems to affect the height of my skeleton ... I'm fairly certain that it's just the head lowering when
looking down or too high up, as side to side feels fine ... maybe a small 'head deadzone' that acts as a height deadzone?"
Workflow wf5 (analyst + adversarial check). Findings: no double-counted pivot arc (eye = H_anim + place * (p_hmd - p_ref*):
the rotated eye offset cancels while T_anim = I, i.e. HbAnim3* / HbAnim4* = 0); the vertical FOV is exact. The real cause
is the REFERENCE: the standing eye height was measured on the raw headset z, which moves with pitch by the eye offset's arc
dz = e_y sin(p) - e_z (1 - cos(p)) (+2.7 cm at 15 deg up, -3.1 at 15 deg down), and the auto estimator was a top-end tracker
(rise tau 2 s, fall tau 60 s, |forward.z| < 0.26), so a look up ratcheted it up (log: 89.0 -> 89.5 -> 90.0 cm after one
recenter; 373 of 497 "head bone ik" lines "down 1-3 cm"). View height = H_anim.z + e_z + (hmd.z - standing): every cm of
bias lowers the view (it rides the Head bone) and drops the hips; a reference too low gives a target the hips can't rise to
(a miss). Secondary: the Head bone's translation was one game frame late (the solve runs before the callback).

### Fix A: pitch-free standing height (stereo.cpp; not a setting)
- `ActiveEyeOffset()`: kHeadBoneEyeCm in FIRST PERSON HEAD BONE (HeadBonePivotDiff's e), else (0, kEyeForwardCm, kEyeUpCm)
  (the other profiles' lean head point). `LevelEyeHeight(hmd) = hmd.z - (R_hmd e).z + e.z`.
- The standing-height button (also pressed by every recenter through PressRecenterStanding) stores round(LevelEyeHeight)
  and seeds the estimator (g_autoStandEst + g_autoStandReset). Log `head base: standing eye height set to %.1f cm (level
  look; raw %.1f, pitch %+.0f)` (pitch = asin(forward.z) of the headset).
- Auto estimator (kAutoStandingHeight): the 15 deg gate kept (the check: e != the real neck pivot at large pitch, so a wider
  gate brings the bias back). Samples: LevelEyeHeight while |forward.z| < 0.26, hmd.z > 0.3, its speed (low-passed, tau
  0.3 s) < 5 cm/s and not more than 5 cm under the estimate; averaged into 1 s bins; the estimate = the MEDIAN of the last
  21 bins (even count: the mean of the middle two). The button seeds 3 bins with its value. Symmetric: one transient bin
  can't move it either way. kStandingHeightCm starts moving when the rounded estimate differs by >= 1 cm and then steps
  toward it by at most 0.5 cm per finished bin until it gets there (no height yet, 0: taken in one go); saves <= every
  30 s, as before. Logs `auto standing height: %.1f cm (level look; the median of %d s of level, still looks: %.1f cm)`
  (every 2 cm up and at the end of a move up) and every step down: `auto standing height: down a step, %.1f -> %.1f cm
  (the median ...)` (<= 300 a session).
- (2026-12-17 review) Was: bins excluded only past 15 cm under the estimate and kStandingHeightCm set to the median in one
  step. A held 1-15 cm duck (11 of 21 still, level seconds) flipped the median to the duck and dropped the standing height
  by the whole gap in one frame -- refPos.z down, the head target and the view up by it while the user hadn't moved (the
  re-centre absorbs only steps under 3 cm, and is off by default). Now the button is the way to take a lower height.
- gStandingNote: "headset now X cm, level look Y cm".

### Fix C: the head's one frame of position lag (settings::kHbHeadPosLagFix "Head: remove one frame of position lag", on)
Order per frame: solve k+1 (ApplyPoseEdits, point 6: HeadBoneIk, then RefreshHandTargets / arm IK) -> callback k+1
(PlayerHeadPoint reads the Head bone back -> stereo anchor = headPos + Rotate(headRot, e)). The solve reached for
SetHeadBoneIkTarget's dW from callback k.
- Callback (stereo.cpp, end of the HEAD BONE BODY IK block): stores g_hbSent* = {dW sent, the head pivot hmd.pos - R_hmd e
  (tracking), place, head.sequence, ok = the gate, tick}. Gate: setting && FirstPersonFeatures() && have && kHeadBoneIk &&
  the anchor was built on the Head bone && hbKind != 2 && vehicle phase None && !gSceneView && !gTemporaryProfile.
- Solve (game.cpp HeadBoneIk, right after reading g_hbIkDelta): `stereo::HeadIkNewest(delta, pivot, &pred, &newer)` = the sent
  dW + Rotate(place_k, pivot(newest vr::LatestHead) - pivot_k), clamped to 5 cm (the pivot returned is the one the clamped
  target stands for); false (target as sent, no view comp) when the last callback's gate was off or > 250 ms old. So the Head
  bone, the head's meshes (goggles) and the hands placed on it at the solve (HANDS AT THE SOLVE: Head as posed + eyeOff +
  newest controller offset) all follow the newest headset sample together.
- The solve records `HeadBoneIkSolve` (game.h; g_hbSolve under g_hbIkMutex, `HeadBoneIkLastSolve(out, 100 ms)`): deltaUsed,
  pivotUsed / pivotOk, predicted, newerSample, lagMove / lagMoveModel (the move HeadIkNewest gave the target: deltaUsed less
  g_hbIkDelta, world and through g_solveRot into the model; 0 off foot or with the fix off), achieved (solved Head - H0, world
  through g_solveRot), dModel (after REAL CROUCH), drop, leanDeg, miss, onFoot, tick.
- HAND REBASE (2026-12-17 review): the hand offsets stereo gives (g_handRel = hand - (headPos + comp)) are measured against
  the head as callback k SENT its target, but the Head bone callback k+1 reads carries that target moved on by solve k+1's
  lagMove -- so rebasing onto g_headBonePos put the hands one frame of head-pivot movement ahead of their controllers.
  PlayerHeadPoint now rebases onto g_headBonePos - Rotate(g_headBoneFrameRot, lagMoveModel) * w (w = the view comp's
  clamp((1.5 cm - miss) / 1 cm, 0, 1): past the IK's reach the head didn't take the move) when the hands hang off the Head
  bone (hbAnchor) and that solve had onFoot && pivotOk. That is H + sent_k, what rel_k was measured against.
  g_rebaseHeadModel is NOT moved with it (verify pass, 2026-12-17): RebaseHandTargets' third argument keeps it on the
  uncorrected g_headBonePos, because IkFrame's GRIP LAG grab points and HandsCenterYaw pair it with the NEXT callback's
  g_handRel, which stereo measures from the uncorrected Head bone + hbLag (moving it put the off-hand magazine ~1 cm/frame
  against the head's motion). Hands RefreshHandTargets re-places
  are overwritten there anyway; the ones it skips -- the off hand while a magazine is out (g_mrMagOut) or an attachment is
  held, every hand with kHandsNewestSample off or no fresh sample -- no longer swim with the head. Off: lagMove 0, identical.
  Log `hand rebase (10 s): the head position lag fix's move taken off the Head bone in N frames, up to X cm` (<= 100).
- Callback: comp = Rotate(place, pivot_now - pivotUsed) * w, w = clamp((1.5 cm - miss) / 1 cm, 0, 1), |comp| <= 5 cm; anchor
  += comp (the residual between the solve's sample and this callback's). Only the head's OWN movement: reference moves
  (Body Follows' take, TURN ABOUT THE HEAD, the safety net, a recenter, the height re-centre) keep their old one-frame timing.
- The ARM IK and WORLD TO TRACKING blocks of the head-bone branch moved below the body IK block (they read the anchor; neither
  reads anything the body IK block changes). Hand rel / g_handBasisEyeOff are taken against headPos + comp, so the next
  rebase (the Head bone already carries the target) doesn't add it twice.
- Off: no HeadIkNewest call, comp 0, headPos + 0.0 -- identical to before.
- Log (Event, every 10 s while on, <= 180): `head position lag (10 s): the solve moved the head on by avg / max ... (a newer
  headset sample in N of M frames); the view added avg ... (vertical ...), max ...; E eased (the IK missing its target), S
  without a fresh solve`.

### Slow height re-centre (settings::kHbHeightRecentreS "Head: slow height re-centre", s, 0 = off)
- Not the user's dead zone: the wf5 check showed a dead zone on d.z also freezes the VIEW through small real vertical head
  movement (the view rides the Head bone) -- a comfort risk. Instead the recentre creep's vertical twin: g_hbHeightCreep (m)
  is added to the reference height (refPos.z = standing + creep; HeightRecentreOn() = setting > 0 && kHeadBoneView &&
  FirstPersonFeatures(), else exactly 0). Updated in UpdateEyesLocked's AUTO STANDING HEIGHT block: on foot, kHeadBoneIk, not
  a scene; when |HeadBonePivotDiff(hmd, ref + creep).z| < 3 cm and the level eye height's speed < 5 cm/s, creep += dz * (1 -
  e^(-dt / S)); clamped +-10 cm; 0 at each recenter / standing-height button; an auto-estimator step under 3 cm is taken out
  of the creep (reference continuous). Logs `head height re-centre: the reference height is %+.1f cm on the standing eye
  height ...` (every 1 cm, <= 200), `... cleared by the recenter`, `... off -- ...`.

### Head height check (log only)
- g_hbHeightCheckUntil = now + 10 s at each recenter and standing-height button; in the head-bone branch, 5 Hz while it
  runs, <= 600 lines a session: `head height check: pitch, headset (raw) cm, level look cm, reference cm (standing,
  re-centre); model d xyz cm -> hips down, lean, miss; eyes %+.1f cm off the expected height (lag fix %+.1f cm)`, where
  expected = H_anim.z + refEye.z + hmd.z - reference (H_anim.z = headPos.z - achieved.z). Same-frame samples to fit the
  neck's real pivot (rho) before FIX D (a neck pivot share for the body IK, not built).

### Settings rows (centre column, "Head bone IK", per profile; default_settings.h P0..P3)
- `HbHeadPosLagFix` "Head: remove one frame of position lag" (Toggle, 1).
- `HbHeightRecentreS` "Head: slow height re-centre" (Float 0-120 s, step 1, 0).

### Test
1. Recenter looking ~20 deg down: "standing eye height set to X (level look; raw Y, pitch -20)", X about a level recenter's.
2. Stand straight, look up 10-15 deg for 10 s, then level: "head bone ik" z stays 0 +-1 cm with "down 0 cm" (before: -2..-3).
3. Nod down 45 deg and hold 3 s, then up 45 deg and hold: no lasting drift; the check lines give the residual per pitch.
4. A/B "Head: remove one frame of position lag" ducking / stepping: hands and gun stay on the controllers. During a manual
   reload hold the new magazine still and lean in: the magazine stays put (also with "Hands from the newest controller pose"
   off); "hand rebase (10 s)" lines.
4b. Duck ~10 cm behind cover looking level for 15 s: no view jump; no "auto standing height: down a step" lines (the bins
   are left out).
5. Optional: re-centre at 20 s, stand slouched 2 cm for 30 s: "head height re-centre" lines, reference following.

## AER image path and temporal effects (2026-12-17; built, not deployed, untested)

User: "AER could use another look ... something visually feels off about it. Partially I noticed that Steam's foveation cuts
in half horizontally. But some shaders seem to ghost a bit on head movement. I'd like to ensure all shaders are compatible
with AER." Plan: wf5 analysis keys aerImage / aerTemp, with the adversarial check's corrections. Phases C (per-eye motion
vectors through cb_g_Pass) and D (per-eye history stash) are NOT built. (Phase C: built 2026-12-18, "AER same-eye motion
vectors" below.)

### 1. VRS on each eye's own axis (vrs.cpp; no new setting)
- The "foveation cut" is the mod's own VRS: one surface centred on the image centre with the radius a fraction of the image
  half-size. AER renders each eye's exact off-centre frustum, so the image centre was 15 deg outward / 13 deg down from the
  eye's axis and the full-rate area reached ~17 deg nasal / ~20 deg up (two-view: +-37 deg).
- Now `Choose(Axis*)` at every G-buffer bind (stereo frames only; false = no VRS): two-view -> the old centred axis (cx = cy
  = sx = sy = 0.5, the same float operations: bit-identical surface). AER -> per eye: cx = -hl / (hr - hl), cy = vt / (vt -
  vb) (from the top), sx = halfH / (hr - hl), sy = halfV / (vt - vb), halfH / halfV = the largest tangents of either eye
  (vr::GetEyes, as stereo.cpp's centred frustum) -> the rings sit at the same angle from the eye's axis as in two views.
  Quest 3: left 62.1% / 40.4%, right 37.9% / 40.4%; expected tile split ~35 / 37 / 28% (two-view unchanged 24 / 33 / 43%).
- The eye: `taa::AerRenderEye()` (the scene renderer's sr+0x80 pose copy against NoteAerFrame's records -- the TAA's own
  test, 478/478 agreement live) first; else the latest frame update's eye, found by the published frustum being EXACTLY that
  eye's tangents (stereo.cpp: hl = tanLeft, hr = tanRight, vb = tanTop, vt = tanBottom in AER; a torn read matches
  neither); else a union surface (both eyes' ellipses, the left eye's cy / scale; kind 3).
- Surfaces cached (`g_surf[6]`, keyed by target size, axis, rings; LRU eviction releases the evicted view, as the single
  surface was released on a size / ring change before). `Apply(c, view, on)`.
- Logs: `variable-rate shading: surface for WxH (TWxTH tiles), centre X% / Y% (centred (two views) | left eye axis | right eye
  axis | both eyes' axes): full rate ..., 2x2 ..., 4x4 ... of the tiles; view N` (<= 60); the 10 s line gains `(AER: left eye
  axis N, right N, both eyes' axes N; the recorded frame's eye differed from the latest frame update's in N)`. Note: "...;
  AER: each eye's own axis".

### 2. AER pair position (stereo.cpp `AerPairStep`; setting `AerPairPosition`)
- Mechanism (confirmed in code by the check): the right eye of a pair reuses the left frame's rotation and stamp, but its
  position is this frame's eyes' centre (anchor + headOffset). Called in UpdateEyesLocked's job loop for every AER frame,
  with anchor, headOffset and the eye vector Rotate(headRot, eyeLocal); covers the Head Bone branch and the other profiles
  (the job loop is common).
- Left frame: stores pair id, centre, player (entity +0x20, doubles). Right frame of the same pair (not gSceneView): d =
  centreR - centreL, m = playerR - playerL, head / IK = d - m; stats only when |m| and |d| < 5 m.
- Choice 0 "Own frame" (today). 1 "Head held (body moves)": pos = centreL + m + eyeVecR, only if the player was read and |d -
  m| < 30 cm. Only `pos` changes -> WriteViewPose(viewPos = pos + lead) and stamp.camPos; SetEyeWorld, the hands, the IK,
  HeadAnchor keep the real anchor. No option 2 (kAerHoldPairPosition, removed 2026-11-29, not offered again).
- Log every 10 s (Event for 30 lines, then Detail, <= 1000): `alternating eye pairs (10 s): N pairs; the right eye X mm avg /
  Y max off its IPD point (character movement A mm, head / IK B mm, vertical C mm); AER pair position: own frame | head held
  in N pairs, own frame kept in M`. Note gAerPairNote.

### 3. Temporal phase A diagnostics (aerconst.cpp; no behaviour change)
- A1 census: `aerconst::ReadNames(base)` from nvg.cpp TakePrintsFromFile (the container file mapped as an image resource)
  reads every `sg_<name>_ps` / `sg_<name>_cs` export whose name starts with one of 16 prefixes (TemporalAA_, SSBN_Compute,
  SSBC_ComputeAO, SSLR_RaytraceTemporal, SSPIR_Apply, SSShadowMask, GIDynUpdateCamera, GIDynUpdateSample,
  NV_GodRayTemporalFilter, VolumetricFog_Apply, ScreenCloudAndFog, CubemapCloudAndFog, DepthReproject, MotionBlur,
  UpdateExposure, AnalyseHistogram): id = u64 at bytecode + 4, size; same bytecode under several names counted once.
  `OnShaderMade` (nvg.cpp HookedCreatePixelShader / HookedCreateComputeShader, objects only) puts matching objects in a
  1024-slot open-addressing table (lock-free reads; an address reused by another shader gets value -1). `OnShaderBound`
  (hudeye.cpp PsDetour, culltrace.cpp CsShaderDetour -- always on) counts binds. Line every 30 s, and 5 s after each stereo
  start / AER switch (the running window logged first as "before the switch"), <= 240: `temporal passes (S s, why; AER N
  frames, two-view N, flat N): <name> binds (x a frame), ...; not run: <kinds> (never made)`.
- A2 jitter (taa.cpp `BeforeUpdateMatrices`, game thread, right before GuardedUpdateMatrices): +0x95 / +0x97 and the counter
  `[[GRB.exe+59B8318]+0xF0]+0x2C`; a 32-frame window at each stereo start (> 0.5 s gap) and each change of pattern / jitter
  flag / AER: `TAA jitter (why): pattern P = name (jitter on|off)[ -- written for AER (the game's own G)]; the index counter
  stepped by 1 in N of M frame updates (by 0 in a, more in b); AER: the left eye got even|odd|even and odd indices (even n,
  odd n), the right eye ...` (<= 60).
- A3 constants (aerconst.cpp `OnUpload`, from suntiles.cpp's hooks): `NoteViews` (stereo.cpp after UpdateMatrices) keeps a
  12-entry ring {frame seq, view, eye, view+0xE0 position}. cb_g_Pass uploads (1312 bytes) are main-view ones when the
  DOUBLE m_EyePositionPrecise (@0) is within 1 mm of a ring entry (not the float m_EyePosition @352: ~1 mm float precision
  at km-scale coordinates -- the check). The first main-view upload per (seq, view) stores m_ViewProj @704 and
  m_ViewNoTranslationProj @768. A sample (2 s after each stereo start / AER switch, then every 60 s, <= 60) compares the next
  8 frames' m_PrevFrameViewProj @512 / m_PrevViewNoTranslationProj @576 with the last frame's (seq - 1) stores: equal /
  jitter terms only (registers 0-1 differ, 2-3 equal: each register is one output component) / different / no last frame;
  in AER also against the same eye's (seq - 2). cb_g_Frame (2128, recognised by 0.05 < m_DynamicResolutionRatio.x @1440
  <= 1): fog TemporalJitter @992 and m_FrameAAJitter @1424 for 8 frames (new frame = m_CurrentTime @0 changed) with the fog
  jitter's period (1 / 2 / 4). cb_g_TemporalAA_Constants (192): MaxViewDepthParams @160 (the motion-vector threshold x / z)
  and SubPixelJitter @112 per run with the render eye. Lines `pass constants (...)`, `frame constants (...)`, `TAA constants
  (...)`.

### 4. Phase B AER-only toggles (dashboard "Alternating eye (AER)", all default off; off = nothing written)
- `AerTaaNoMotion` "AER: TAA ignores motion vectors" (aerconst.cpp TaaUpload): cb_g_TemporalAA_Constants recognised by
  FullResSize x FullResSizeInv = 1 and LowResSize x LowResSizeInv = 1 (@80 / 88 / 96 / 104, FullResSize >= 16); in AER
  MaxViewDepthParams.x (@160) = 0 and, if .z (@168) is 0 or not finite, .z = 1 (0 / 0 = NaN would send every pixel down the
  motion-vector branch). NOT NoMotionVector (@188: it zeroes the velocity = no reprojection at all).
- `AerJitterPattern` "AER: jitter pattern" (Choice 0-8: 0 the game's, 1-4 Halton 4 / 8 / 16 / 32, 5 two, 6 four, 7 eight, 8
  sixteen samples; taa.cpp): main view +0x95 written in BeforeUpdateMatrices (the projection, GRB.exe+605280) and in Hook8
  right after the game's slot 8 (GRB.exe+3716630) rewrote it (SubPixelJitter, the getter GRB.exe+611D50) -- the two agree.
  Only in AER, with "TAA history per eye" on and a TAA object hooked (else Hook8 can't re-apply it and the two would differ);
  +0x97 untouched; the global counter untouched. Off again: the game's own pattern (captured in Hook8) written back once.
  Hook8 now calls ViewOf once (as before) and uses it for both. Log every 10 s while written: `AER jitter pattern (10 s): P =
  name written N times before UpdateMatrices and M after the TAA's setup (the game's own G)`.
  (2026-12-17 review) BeforeUpdateMatrices runs only on stereo frames, so when stereo stopped (menu / back menu, a flat
  cutscene, Stereo off, SteamVR lost) g_jitterView stayed set and Hook8 (the TAA keeps our vtable) went on writing the AER
  pattern into the flat game's view (and into a new view made at the old address). Now BeforeUpdateMatrices stamps
  g_jitterUseTick each frame it writes; Hook8 writes only while that is under 250 ms old, else it clears g_jitterView /
  g_jitterWant (CAS) and stops -- the game's own setup gives the view its pattern back on the next frame. Log (20): `AER jitter
  pattern: no stereo frame for N ms -- not written any more (the game's own setup restores its pattern)`.
- `AerSsbnTemporal` "AER: bent-normal history off" (settings::kAerSsbnTemporalOff; aerconst.cpp BentUpload): cb_BentNormal
  (320) recognised by DynamicResolutionRatio x Inv = 1 (@128 / 132), Size x TexelSize = 1 (@224 / 232, Size >= 8), CameraFar
  > 0 (@260); in AER UseTemporalFilter (@292) = 0 when the game had it on.
- 10 s line (Event for 30, then Detail, <= 1000; only when any of these buffers was written): `AER constants (10 s, mode):
  TAA constants N written (R recognised, A in AER), motion vectors ignored in M; bent normals ... (the game's temporal filter
  on in T), history off in H; pass constants N, main view M[ (none matched the views' positions: the closest X mm off)];
  frame constants N (R recognised)`. Dashboard notes gAerTaaNote / gAerSsbnNote / gAerJitterNote.

### Upload hooks (suntiles.cpp)
- `CandidateSize(res)`: constant-buffer ByteWidth when it is 1280 (sun tiles) or `aerconst::Watches` (1312 / 2128 / 192 /
  320), else 0. WRITE_DISCARD maps are kept per thread (up to 4 in flight; before: one, a second Map before the first's
  Unmap dropped the first) and dispatched at Unmap; UpdateSubresource (no box) copies up to 2304 bytes, dispatches, passes
  the copy. Present: `aerconst::OnPresent()` from suntiles::OnPresent.
- Not seen if the game uploads these buffers another way (UpdateSubresource1, NO_OVERWRITE ring buffers): the 10 s line's
  counts will show 0 then.

### Test
1. AER on, VRS on: the sharp area is centred in each eye and as wide as in two-view; the surface lines show the two axes.
   If the cut remains with VRS off too, and also in two-view, it is the stream's foveation (Steam Link "Preferred Foveated
   Sharpness" / Legacy quality).
2. AER, First Person Head Bone: stand by a wall / door frame, turn and nod; hold the gun close. "AER pair position" Own frame
   vs Head held; report the `alternating eye pairs` mm line for each.
3. One minute two-view, one minute AER, in grass, inside a lit building and near water: report the `temporal passes`, `TAA
   jitter`, `pass constants`, `frame constants`, `TAA constants` and `AER constants` lines.
4. AER on, flip ONE of "AER: TAA ignores motion vectors", "AER: jitter pattern" (16 samples), "AER: bent-normal history off"
   at a time, in the same three places, turning the head; report which removes the ghosting / interior noise.

## AER HUD and world markers (2026-12-17; built, not deployed, untested)

User: in AER "some elements of the hud don't IPD offset but some do. World markers do not"; earlier "AER Hud is not IPD offset
and scales differently than regular stereo". Analysis: scratchpad wf5 out.txt `aerHud` + `check` (the checker's verdicts
applied: F1 -- zeroing view +0x790's off-centre -- NOT done, +0x790 is copied into +0x900, which other passes read as the
previous projection). Research for the marker fix: analysis/aerhud_mk1..3.txt, aerhud_vtD.txt, aerhud_consts*.txt (with
hud_mk2 / mk6 / mk7, proj_builder, mk_fix6, hud_mk4).

### Why normal stereo looks right
Two views draw the HUD into ONE shared full-width UI target laid into both halves: no draw has an eye, nothing is shifted
(the 2026-12-15 SHARED UI TARGET latch). The whole HUD and the markers have zero disparity (infinity); the two-view
projection is centred (settings::ProjectionMode 0), so the game's marker projection is right in each eye.

### The game's 3D marker update (all from the decompiles)
- Marker manager `[GRB.exe+5B5D700]` +0xB0 + t*8 = handle of the widget of type t (5 types; 0 = 3D world markers). Registered
  by the widget itself: GRB.exe+3446410 (`FUN_7ff61a906410`) makes a handle for the widget object (GRB.exe+213A80) and
  GRB.exe+25C4DA0 stores it under the widget's type (widget +0x18) when the slot is empty.
- Widget classes: vtable GRB.exe+4A0C7B8 (base) and GRB.exe+4A107A8 (subclass; deleting dtor GRB.exe+34166F0 writes D, then B,
  frees 0x2B0); 61 slots each (the next class's table starts right after both); second interface at +0xE0 (vtable
  GRB.exe+4A04B28: slot 0 item add GRB.exe+3469D60, slot 1 remove GRB.exe+346A110). Both tables' slot 53 (+0x1A8) =
  GRB.exe+345F670; the generic widget GRB.exe+4A04948 has a stub there.
- Per frame: slot 37 (+0x128) GRB.exe+344AF80 -> item loop GRB.exe+344BE90 (0x28-byte records, the array pointer as Ghidra
  shows it at widget +0x116 -- unaligned, unverified -- u16 count +0x120; record [0] = the marker's handle) -> per marker
  GRB.exe+345D960: fills a scratch item INSIDE the widget at +0x130 (+0x130 marker M, +0x138 the clip object, +0x140 the
  style), sets item +0x74 / +0x78 (widget +0x1A4 / +0x1A8) to
  [GRB.exe+58D1E00] (0, 0 in the dump), calls `this->vt[0x1A8](this, this + 0x130)`, then the clip's slot +0x90 (takes
  the position).
- GRB.exe+345F670 (widget, item): GetActiveCamera (GRB.exe+10C27F0) -> GRB.exe+612E50(view, world pos doubles, out) or, edge-
  clamped, GRB.exe+6128D0 (rotates the direction to the clamp, then +612E50). +612E50: view matrix from the pose at view
  +0x130 (GRB.exe+73F420) times the projection at view +0x790 (multiply GRB.exe+1C4600, row vectors), divides by w (|w| >
  1e-5; returns 2 behind, 1 outside [-1, 1], 0 on screen). Then (a radial term from an object's +0x9F0..+0x9FC, only in game
  modes 0x27 / 0x28) GRB.exe+B16320 -> stage units, `round(v * 10) * 0.1` (GRB.exe+455B94C = 10, GRB.exe+4570A94 = 0.1) ->
  item +0x74 / +0x78.
  Item +0x58 = the NDC vector's heading * 57.3 (GRB.exe+1C9190), +0x80 on-screen byte, +0x82 flags.
- Projection block (builder GRB.exe+60BAE0; symmetric part GRB.exe+609E20): +0x20 (sx, 0, 0, 0), +0x30 (0, sy, 0, 0), +0x40
  (offX, offY, zz, -1) [GRB.exe+454E000 = 0, -1], +0x00 doubles (0, 0, zt, 0). With view +0x48 / +0x4C non-zero the builder
  writes them to +0x40 / +0x44 (stereo.cpp writes `(hr + hl) / (hr - hl)`, `(vt + vb) / (vt - vb)` there per AER eye). So
  NDC = (sx * tan - offX, sy * tan - offY): a centred projection of the same span gives NDC + off.
- GRB.exe+B16320: aspect = view +0xCC / +0xD0 (pixels; 16/9 = GRB.exe+45E534C without a camera), f = aspect * 0.5625
  (GRB.exe+45E533C); f <= 1: y /= f, else x *= f; x = (x + 1) * 960, y = 540 - y * 540 (GRB.exe+46493DC / +46493D8: a 1920
  x 1080 stage; in a tall AER eye the stage is the middle band, bpvr_ui.txt's "3840x2160 band at y 1080").
- GetActiveCamera: camera manager `[GRB.exe+5A65B68]` mode +0x5C: 1 -> `[[GRB.exe+5A61578]+0x68]` (GRB.exe+2219C0) when that
  global is set, 2 -> +0xE8, 3..5 -> +0x178, else `[GRB.exe+5A65B78]`.

### AER marker fix (aermark.cpp; setting `AerMarkerFix` "AER: correct world markers per eye", on by default, untested live; turn off if markers look wrong in AER)
- Default on (orchestrator's decision after the 2026-12-17 review asked for off): the task allowed on when the layout was
  verified in the decompiles (slot 53, the item fields, the projection's off-centre convention and the stage conversion all
  were), and AER markers are wrong without it. Still open live: the safe-zone question (Not done, below) and the state where
  one eye's UI target isn't known yet (that eye's markers corrected but not shifted). The one-eye-closed test is the check.
- A shadow vtable per class (taa.cpp's pattern): `g_table[2][1 + 64]` = the qword before each class table + 61 slots + 3
  qwords, read from the image once (check: both slot 53 = GRB.exe+345F670 and all 61 inside the image, else off for the
  session: `AER markers: the marker widget's class tables don't match this game build`); slot 53 -> `MarkerHook<K>`.
- `aermark::Frame(g_setup)` from stereo.cpp HookSlot10 (the game's frame callback, game thread, stereo or not): with the setting
  and settings::AerOn(), and stereo up, each registered widget (Resolve(mgr +0xB0 + t*8)) whose vtable is B or D, type field
  == t and 0x2B0 bytes plainly readable gets `&g_table[K][1]` (every 15 frames; every frame while none is hooked). Setting or
  AER off: each hooked widget still registered and still carrying ours gets the game's table back. A widget no longer
  registered is forgotten without a write. Hooks stay through menus (inert there).
- MarkerHook: pass-through unless `settings::kAerMarkerFix && hudeye::AerShifting()` (HUD per eye on, AER, a UI target known).
  Else: item +0x74/+0x78 and the active camera's +0x790 +0x40/+0x44 read before the call; the game's slot called; position
  unchanged -> kept (early return); camera / off-centre changed during the call -> left; else `x += (offX - 0.02 *
  kHudOffsetX) * 960 * max(f, 1)`, `y -= (f <= 1 ? (offY + 0.02 * kHudOffsetY) / f : offY + 0.02 * kHudOffsetY) * 540`,
  rounded to 0.1. The HUD per eye then shifts the draw by 2 * fracX_N = -off_N (+ 0.02 * kHudOffsetX, + the IPD term at
  "HUD distance"): the marker lands on its target in eye N whichever eye's projection the game used (infinity depth).
- Log: `AER markers: widget P (type T, class GRB.exe+X) hooked: ...` / `... has the game's own table back (why)` / `... no
  longer registered: forgotten` (40 together); every 10 s while hooked and called (Event 30, then Detail): `AER markers (10
  s): N marker updates through our slot, M moved (last off-centre ox oy -> sx sy stage units), K kept (no new position), L
  left (the projection changed during the update), C without a camera; P passed straight through (the HUD per eye not
  shifting)`; once (5): `AER markers: the game's active camera view P is not stereo's main view Q`. Note gAerMarkerNote.

### HUD per eye in AER (hudeye.cpp)
- F2 `HudAerDepth` "AER: HUD depth" (Choice 0 "HUD distance", 1 "Infinity (as normal stereo)", default 1; HUD group): in AER
  target = 0 instead of +-ipd / 2 / dist. Also keeps the HUD's edge inside the other eye's frustum (tan 0.809 < 0.839). The
  on/off line ends `distance D m` or `infinity (as two views)` and is logged again when the choice changes.
- F3 non-indexed HUD layers: Analyse learns the scene lay-in pixel shaders (non-indexed 'D' / 'd', 3 or 6 vertices from 0,
  whole-target viewport, into the UI target; only with no reticle-layer composite in the last 3 s, no conversation /
  cutscene, t0 not a reticle layer; up to 8, kept for the session): `hud per eye: scene lay-in into the UI target: ps P (vs
  V, 'D' 6 verts) -- in AER the only non-indexed draw there left alone`. In AER with something learnt, BeforeDraw shifts a
  non-indexed draw into the UI target when its real t0 (PSGetShaderResources) is a reticle layer, or (ps not learnt) t0 is
  DXGI 27-29 / 87 / 90 / 91 and not the UI target / back buffer / final image, no conversation / cutscene, not a bokeh or
  lighting ps. First shift per ps logged (16): `hud per eye: AER: a non-indexed draw into the UI target shifted as a HUD
  layer: ps P, t0 T (WxH fmt F[, the reticle layer])`. Nothing learnt: the old rule.
  (2026-12-17 review) The order was: reticle layer first, then the learnt lay-in -- and reticlelayer::NoteComposite registers
  ANY full-size RGBA8 t0 of a Draw(6) into the UI target seen while LT is held, so a config whose final post output (the
  lay-in's t0) is full-size RGBA8 had the whole laid-in scene registered as a "layer" at the first LT press and shifted with
  the HUD from then on. Now: (1) NonIndexedHudLayer returns false FIRST when s.ps is a learnt lay-in (IsLearntLayIn), and
  when t0 is a known lay-in source; (2) THE LAY-IN'S SOURCES g_layInSrc[4] (identities only, oldest replaced, cleared by
  FlushRtvCache): noted by Analyse (each learnt or known lay-in record's srvRes[0]; Analyse's quiet also needs LT not held
  now) and by NoteComposite (a Draw(6) into the UI target with a learnt lay-in ps, LT not held, no layer composite in 3 s);
  NoteComposite never registers a known lay-in source as a layer (`reticle layer: P not taken -- it is the scene's lay-in
  source`, 6; `hud per eye: scene lay-in source N: P -- ...`, 12); (3) a non-layer t0 the UI target's size (w == rtW && h ==
  rtH) is never shifted (as the check asked) -- only the registered reticle layer of that size is.
- F4 UI target in AER: the ANALYSIS statics moved above the mode-change block; when the HUD comes up in the other mode than
  the last search ran in: passes = min(passes, 17), nextTry = now + 1.5 s, the 5 s line +10 (`hud per eye: now M, the UI
  target was found in M': looking for it again in 1.5 s`, 20). AER records 2 Presents per search (recordLeft; both eyes'
  composites). A new pick with no second keeps the previous pick as g_uiTarget2 in AER when no RTV flush happened since it
  was picked (g_rtGen / g_uiTargetGen) and it still took indexed draws in the recorded frames (alive, in use; `hud per eye:
  AER: UI target P found, the previous one Q kept as the second`, 10).
  Per-eye shifted counts: one eye 0 and the other > 0 over 5 s -> a new search (10 a session): `hud per eye: AER: only the
  left|right eye's HUD was shifted (a / b) -- looking for the other eye's UI target`. 5 s line: `... N shifted (left a /
  right b), ... F full-screen left alone, X non-indexed shifted (5 s)` (40, +10 per switch, 400 a session).
- F5 (log only): UiEye's eye (Present's prediction) on the UI draws against (a) taa::AerRenderEye() -- the eye of the frame
  being DRAWN, from the scene renderer's pose copy (view +0xA40 -> +0x80 matched to NoteAerFrame's per-eye positions; the
  TAA's and VRS's own test), sampled on every 8th UI draw (a game-memory read + taa.cpp's lock) -- and (b) stereo::AerFrameEye()
  (the LATEST frame callback's eye, set next to taa::SetAlternating; -1 when older than 250 ms), every UI draw. `hud per eye:
  AER eye check (5 s): Present's prediction agreed with the frame being drawn (its renderer's pose copy) on A of N sampled UI
  draws, with the latest frame callback on B of M` (30). (2026-12-17 review: (b) alone was the first version -- with the game
  thread a frame ahead of the render thread the callback's eye is already the next frame's, so (b) reads ~0% while the
  prediction is right.) The switch rule: move the shift onto the rendered frame's eye (taa::AerRenderEye) only once (a) reads
  100%; if (a) reads ~0%, the prediction is inverted. (b) is context only (how often the game thread runs a frame ahead).
- `hudeye::AerShifting()` = g_on && g_aerEye >= 0 && a UI target known (aermark's gate).

### HUD size in AER (game.cpp HudScaleFrame, F6)
- k (the averaged symmetric / exact span ratio) unchanged; when HudScale * k > 1 the HUD size row's note (gHudNote) reads
  `AER: HUD size capped at 1.00 (wanted W; above 1/k can't match normal stereo)`; `hud scale: AER: HUD size capped ...` /
  `... no longer capped` on each change (20).

### Not done
- F1 (centred +0x790 for the whole frame): rejected by the check (+0x900 previous-projection readers).
- F7 (markers at infinity with the HUD at "HUD distance"): with the default depth (infinity) both match normal stereo.
- Open: whether the marker movie is scaled by the HUD safe zone (then markers sit at HudScale x their angle in both modes).

### Test
1. AER, HUD up: compass / ammo at the same depth as two-view; compare "AER: HUD depth" both ways.
2. Ping ~20 m ahead, one eye closed then the other: the marker on the spot in each eye; "AER: correct world markers per
   eye" off -> off the spot (side and high), differently per eye. Again with a marker 30-40 deg to the side.
3. ADS in AER: the game's reticle single and straight ahead (F3 line in the log).
4. Toggle AER with the HUD up: a `now alternating eye ... looking for it again` line, then an analysis line, both per-eye
   counts > 0.

## OpenVR session lock for other modules (2026-12-17; built + deployed 16:55)

- vr_runtime.cpp: a named mutex `Local\BPVR_OpenVR_<pid>` (SessionLockHandle, created before the first VR_Init) is held
  around VR_InitInternal2 and both VR_ShutdownInternal calls (LockedShutdown: the early one after a missing IVRSystem /
  IVRCompositor, and the session teardown). The wait is bounded (2 s; logged and gone ahead if another module holds it).
- Why: the separate GRB AI Tuner mod (src\aimod, version.dll) shows its menu as its own SteamVR dashboard tab when this
  mod has SteamVR running. openvr_api changes its init token only after its cleanup, so a shutdown in progress can't be
  seen from outside; the AI Tuner takes this mutex (opened, never created) around each short batch of IVROverlay calls
  and re-checks the session inside it, so its calls can't overlap our init or shutdown. Both sides wait with a timeout.

## Image clarity: post chain, vignette toggle, colour log (2026-12-17; built, untested)

Investigation (workflow, 3 analysts + verifiers; analysis\shaders_all disassembly, bpvr.log):
- Gameplay tone map = HDRLighting_VIG_ps every stereo frame (plain HDRLighting only in menus / flat). Order inside it: scene *
  exposure + bloom (t2) -> vignette `pow(max(1 - ((u-0.5)^2 + min(v-0.5,0)^2), 0), cb_g_HDR m_CameraParams.x)` -> filmic
  curve (g_AdaptionData) -> m_ColorParams (.w gamma in log space, .x offset, .y saturation lerp around luma, .z contrast
  around 0.5) -> vibrance (m_VibranceControls) -> optional 3D LUTs (_LUT variants, m_FilmLUTParams). cb_g_HDR = cb5, 224
  bytes (layout in gradelog.cpp FormatHdr). Each VIG / plain pair (also _LUT and HDRDisplay_) declares identical inputs.
- Game sharpening (PFX_Sharpen GRB.exe+57E7CD0; SharpenCS_cs / _HDR / _HDR_HIGHRES / CAS_FILTER_cs, cb5 cb_g_Sharpen 112
  bytes: m_WidthHeightToggle u4 @0, m_Params @16, m_Range @32, m_Params2 @48, CAS const0-2 @64-96): besides sharpening, a
  frame-seeded integer hash noise darkens pixels (`c + a*n*(c^3 - c)`, a from m_Params.y / m_Params2.y / .z, luma, depth)
  and the end is `luma + m_Params.z * (c - luma)` (saturation). Live values unread before this build.
- No film grain or lens dirt effect in the engine container. PFX_ChromaticAberration, ColorBalance (3D LUT grade),
  Desaturate, EdgeBlur, RadialBlur, HurtScreen, Raindrops exist; whether any runs in play is unknown (nothing logs them).
- Submit: R8G8B8A8_UNORM + ColorSpace_Auto (gamma, correct). Two-view submit crop ~3087x3620 per eye at render scale 2.0
  vs SteamVR's 2900x3104 target. VRS (if on) is the largest mod-side softener off-centre.

Built:
- settings kVignette (default on = the game's) / gVignetteNote, row "Vignette" in Game effects.
- nvg.cpp PlainTwin (3->0, 4->2, 11->8, 12->10 in kLightingNames), NoVignetteShader (hudeye.cpp PsDetour binds it via
  the original PSSetShader while Ctx.ps keeps the game's shader; logs `vignette: X bound -> Y` on change), NormalFor
  maps too (NV lens split). kSharpen fingerprints + Track (HookedCreateComputeShader), SharpenShader / SharpenName.
- gradelog.cpp: armed every 5 s at Present for 3 frames; nvg::OnLightingDraw (scene variants) records CopyResource of the
  bound PS cb5 (PSGetConstantBuffers1 range when 11.1) into a staging buffer, two slots (both eyes); culltrace.cpp
  Dispatch / DispatchIndirect -> OnDispatch: CSGetShader, a sharpening shader -> its CS cb5 the same way. Present maps
  DO_NOT_WAIT from 3 frames later (dropped after 120), logs `colour log: tone map (...)` / `colour log: game sharpening
  (...)` when the text changes or every 60 s, and writes the measured vignette strength into the row's note.
- Review fixes (same day): the staging buffers start as, and are put back to, all 0xFF (read-write staging): a deferred
  copy exists only once the game executes its command list, so a DO_NOT_WAIT map can succeed on old contents -- a read
  still showing the sentinel at both ends is waited for (dropped after 120 frames). The copy runs with
  `culltrace::SetOwnCopy(true)` (thread_local `t_ownCopy`: CopyResourceDetour calls the original directly), so it never
  enters readback::HoldVtCopy's per-thread pairing or the trace. The sharpen line leaves out m_Params.x / m_Params2.x
  (the noise's per-frame seeds). Failures (no cb5, too small, >1 MB, staging not made, never arrived) are logged, 8 max.
- Deployed dxgi.dll 2,835,456 bytes.

## Stereo clarity: VRS foliage, TAA history in motion, two-view jitter (2026-12-18; built + deployed, untested)

Symptom: two-view, render scale 2.0 (each eye 3840x4320), ~37 fps; the image shimmers under head motion and alpha-tested
ferns show blocky 4x4 stair-steps in the periphery. Analysis (2026-12-18): three causes, one of them the mod's.

### Correction: the TAA's paths
- The plain ReprojectionMatrix path (rebuild NDC from UV and depth) is only the sky: closest depth >= MaxViewDepthParams.x /
  .z (0.01 / 3.33e-7 = 30000 live). Every other pixel takes the t14 velocity when it is non-zero, else the camera
  reprojection at the closest-depth texel. (The older note "far pixels: matrix, near pixels: motion texture" was wrong.)

### DXBC reader (dxbc.cpp, new; read only)
- `ReadPsFeatures(code, size)`: the SHEX / SHDR chunk walked (opcode = tok & 0x7FF, length = (tok >> 24) & 0x7F; custom data
  0x35 and length-0 tokens take the next dword; extended-opcode bit 31 inside the length): discard (opcode 13), dcl_output
  (101) of oDepth 12 / oDepthGE 38 / oDepthLE 39 / oMask 15, and OSGN / OSG5 / OSG1 system values 65 / 66 / 67 / 68.
- `FindImmediate32(code, size, value, offsets, cap)`: every 32-bit immediate operand equal to value in the instructions
  (declarations skipped; operand token: components bits 0-1, type 12-19, index dimension 20-21, index representations 22-30,
  extended bit 31; interface_call's function index skipped); -1 if any instruction can't be walked.
- Checked offline (a scratch test build over analysis\shaders_all and the game folder's bpvr_thermal\): all 1177 engine pixel
  shaders and 600 saved material shaders parsed; discard in 432 engine shaders and oDepth in 26 -- exactly what the
  disassembly shows; 407 of the 600 materials discard; the operand walk never failed; 0x3CCCCCCD is the only such
  immediate in each of the 17 TemporalAA_*_ps (bytes 0x4BDC, 0x4C18 for the EnhancedNeighborClamping ones, 0x4BAC for the
  NoClamp ones).

### 1. VRS: alpha-tested at full rate (vrs.cpp; setting `VrsFullRateDiscard`, Toggle, on)
- Why: coarse shading evaluates discard once per 2x2 / 4x4 block; 339 of 468 saved G-buffer material shaders discard
  (alpha test, dissolve dither), so foliage became screen-fixed blocks larger than the TAA's 3x3 clamp window.
- `vrs::NoteShader(code, size, ps)` from nvg.cpp `HookedCreatePixelShader` (and for the mod's own thermal / TAA copies made
  through the original CreatePixelShader): flags the object in a 16384-slot open-addressing table (written under a mutex,
  read lock-free). No reference is held (it would keep streamed material shaders alive): every creation overwrites its
  address's entry, so a reused address is re-judged before it can be bound.
- `vrs::OnPixelShader(c, ps)` from hudeye.cpp `PsDetour` (every context, the game's shader, before any swap): only while
  that context has the surface on (`g_ctxOn`); wanted full rate = setting on and flagged; NVAPI
  `NvAPI_D3D11_RSSetViewportsPixelShadingRates` (viewport 0, the same table, enableVariablePixelShadingRate false / true;
  the surface stays bound) only when the context's state `g_ctxFull[slot]` changes. Slot lookup cached per thread
  (`SlotCached`; a cached "no slot" trusted only while `g_slotGen` hasn't moved).
- `OnSetTargets` (G-buffer bind): starts from the bound shader (`PSGetShader` + Release) -> `Apply(c, view, true, coarse)`;
  the off paths (next target change, `OnEndOfList` from FinishCommandList / ClearState) clear `g_ctxFull` with the surface.
- Log: the 10 s VRS line ends `; alpha-tested at full rate ON|off: N flagged pixel shaders known (of M made: discard, depth
  out, coverage out, unreadable), S rate switches, pixel shader binds at full rate F / coarse K`. Note `gVrsDiscardNote`.
- (Review 2026-12-18) The counts are per context slot (`g_slotCount[64]`, `alignas(64)`, relaxed load + store by the
  context's recording thread; `Frame()` sums them and subtracts the previous sums), not process-wide `fetch_add`s every
  recording thread contended for at every bind. With the setting off `OnPixelShader` returns before counting unless the
  context is still at full rate (its next bind puts it back to coarse), so the on / off fps comparison measures the feature.

### 2. TAA history in motion (nvg.cpp, hudeye.cpp; setting `TaaMotionHistory`, Choice The game's / 2x longer / 4x longer)
- The weighting (every TemporalAA_*_ps; TemporalAA_ColorBoxYCoCg_Clamp_ps.asm ~720-725, ~919-938): m = pow(min(0.025 *
  |motion px|, 1), 0.8), the current weight >= m. At 37 fps a 10-30 deg/s turn = 6-19 px a frame -> m 0.25-0.75.
- `aerconst::TaaPixelShaderName(code, size)`: the census entry of group 0 (TemporalAA_) ending `_ps`, by id + size.
- nvg.cpp `NoteTaaHistory` (in HookedCreatePixelShader): the bytecode's checksum re-computed and compared first; exactly one
  0x3CCCCCCD immediate required (else "SKIPPED" with the reason, the game's shader stays); two copies with the literal x 0.5
  (0.0125) and x 0.25 (0.00625), checksum re-computed (`DxbcChecksum`), made through `g_createPs` (the original). The game's
  object AddRef'd and kept (32 entries); the same bytecode made again reuses the copies.
- `nvg::TaaHistoryShader(ps)` from `PsDetour` (after the census and VRS calls, before the thermal / vignette swaps): the copy
  for the setting bound with the original PSSetShader; `Ctx.ps` keeps the game's shader.
- Log: `TAA history in motion: <name> made (...): the motion literal 0.025 at byte 0x... -> copies ...` or `... SKIPPED: why`;
  every 10 s while set `TAA history in motion (10 s): mode -- N TAA binds, M swapped ...`. Note `gTaaMotionNote`.

### 3. TAA jitter (two views) (taa.cpp, stereo.cpp; setting `TwoViewJitter`, Choice The game's (both eyes the same) / Eyes differ / Off)
- In two-view both views read one counter with one pattern: identical SubPixelJitter per eye every frame (log pairs).
- B2 extended to two views: `g_tvView[2]`, `g_tvMode`, the game's values per view captured in `Hook8` after the game's slot 8
  (GRB.exe+3716630: +0x97 = 0, then +0x95 = pattern and +0x97 = 1, every frame). "Eyes differ": the second view's +0x95 =
  `OtherPattern(game)` (1->6, 2->7, 3->8, 4->8, 5->1, 6->1, 7->2, 8->3: a different table with a similar count; not a shorter
  Halton -- Halton 16 indexes the same table by counter & 15, equal to Halton 32 whenever counter & 31 < 16). "Off": +0x97 = 0
  in both views. Written in `BeforeUpdateMatrices(main, second, aer, eye)` (now with the second view; after stereo.cpp's
  +0x97 mirroring) and in Hook8 after the game's setup, so each view's projection and SubPixelJitter agree. Two-view only,
  Anti-aliasing on, "TAA history per eye" on, a TAA object hooked; 250 ms staleness guard (`g_tvUseTick`). The game's values
  back once (`TvRestore`): setting 0, AER on, AA off, unhooked, no second view, and `taa::OnStereoStop` from stereo.cpp
  `TeardownLocked` before the flat view's UpdateMatrices.
- Log every 10 s while written: `TAA jitter (two views, 10 s): ... written N times before UpdateMatrices and M after the TAA's
  setup (the game's own: ...)`; `TAA jitter (two views): why -- the game's own values back`. Note `gTwoViewJitterNote`.
- (Review 2026-12-18) AER -> two-view: `TeardownLocked` doesn't stop B2, so for up to 250 ms Hook8 still wrote the AER
  pattern into the main view's +0x95 after the game's setup, and the first two-view frame's "Eyes differ" took
  `OtherPattern(AER pattern)` for the second view's projection while its TAA got `OtherPattern(game)`. `BeforeUpdateMatrices`
  now takes the game's pattern as `gameBase` = `g_gamePattern` (Hook8's capture) while `g_jitterView` is still the main
  view, else the view's +0x95; used for the second view's pattern and the note. (Two-view -> AER is covered by
  `OnStereoStop` in the teardown every AER switch goes through.)

### 4. Diagnostics (read only; aerconst.cpp, taa.cpp)
- Jitter check: `Hook3` keeps a thread_local `RunJitter` for the length of the game's run: the view, the rendered jitter =
  the scene renderer's projection row 2 x / y (sr = [view+0xA40], sr+0xB0 / +0xB4; the scene setup GRB.exe+4D7070 copies view
  +0x480..+0x4AF to sr+0x90..) minus the unjittered row 2 (view +0x790 +0x40; AER: the recorded eye's own +0x790), and the
  counter. `TaaUpload` (inside the run, same thread; `taa::CurrentRunJitter`) converts with the inverse of GRB.exe+605280:
  px = ndc.x * LowResSize.x / 2, -ndc.y * LowResSize.y / 2. GRB.exe+605280 adds 2 jx / (c w), w = the view's full-res
  viewport (round(target +0x10 * rect w), GRB.exe+6109C0), c = the float at GRB.exe+52668E8 (rewritten every frame); the
  TAA constants' builder GRB.exe+370E4B0 writes LowResSize = floor(c * FullResSize), so c w = LowResSize. (Review
  2026-12-18: the first version used c * LowResSize -- c twice, and c cached once; with c < 1 agreeing runs read as
  mismatches. c is now only logged once with both sizes.) Compared with SubPixelJitter @112: equal (0.01 px), one step off
  (= the view's previous run's SubPixelJitter, or its next run's), other, unknown (not inside a TAA run, no scene renderer
  copy, AER eye unknown, no low-res size). Two-view: both views'
  SubPixelJitter at one counter value compared. Only the stereo views' runs (`stereo::Views`). Line every 10 s in stereo:
  `TAA jitter check (10 s, two-view|AER): ...` (1000 a session).
- (2026-12-18, DLSS in AER) `RunJitter` also carries Hook3's own AER decision for the run, read only: `aer` (the run's view
  is `g_altView`), `eye` (`EyeOfFrame`, else `g_altEye`, & 1), `eyeDetected` (from `EyeOfFrame`, the pose copy, not the
  callback's fallback) and `ownPrev` (the eye's previous render was patched in: both `Apply` calls on +0x8B0 / +0x900 kept
  `.at`). Nothing else in Hook3 changed; dlss.cpp classifies each TAA run by these (see DLSS / DLAA, DLSS in AER).
- TAA settings: LowResSize @96, FullResSize @80, RejectionAvoidanceMax @120 / Inv @124, MinLiveColorNear @140 / Far @144,
  distances @148 / @152 (the asm's cb_g_TemporalAA_Constants comment block), cb_g_Frame m_DynamicResolutionRatio @1440:
  `TAA settings (changed|every 60 s, mode): ...` (looked at once a second, at most a line every 2 s, 400 a session).
  The change test (`SameVals`) is NaN / inf safe (review 2026-12-18: `fabs(inf - inf) <= tol` is false, so one non-finite
  field logged "changed" every 2 s).

### Dashboard: Choice rows show their note (dashboard.cpp; review 2026-12-18)
- The Choice branch of `DrawMenu` drew only label, `<`, the choice and `>`, so `gTaaMotionNote`, `gTwoViewJitterNote` (and
  the older `gAerJitterNote`, `gCutsceneNote`, `gHandoffNote`, ... ) were written but never shown. With a non-empty note
  that fits (40 px or more), the choice is drawn left after `<` and the note (small, dimmed, right-aligned, ellipsis) fills
  the rest up to `>`; without one the row is drawn as before (centred).

### Files
- New: dxbc.cpp / dxbc.h (build.ps1). Changed: vrs.cpp / .h, nvg.cpp / .h, hudeye.cpp (PsDetour), taa.cpp / .h, stereo.cpp
  (BeforeUpdateMatrices call, TeardownLocked), aerconst.cpp / .h, settings.h / .cpp (three Rendering rows after "VRS: half
  rate within"), default_settings.h (VrsFullRateDiscard=1, TaaMotionHistory=0, TwoViewJitter=0), dashboard.cpp (Choice row
  notes, review).
- Deployed dxgi.dll 2,855,424 bytes; after the review fixes (VRS per-slot counts, jitter check scale, "Eyes differ" after
  AER, NaN-safe TAA settings test, Choice row notes) 2,855,936 bytes.

## Row trim for two-view (2026-12-18; built, not deployed, untested)

User: "Trim it next". Two views render each eye's half as the centred frustum [-halfH, halfH] x [-halfV, halfV] and the
worker crops each eye's real tangents out of it. On a Quest 3 (up-positive tangents, both eyes up 0.966, down 1.428) the
top ~16% of each half (up-tangents 0.966..1.428) was rendered and never submitted. The trim renders only the rows an eye
shows, at the same pixel density and the same pixel positions. Basis: the trim spec and its four readers (stereo-core, hud,
consumers, ssbc; decompiles + bpvr_hud_draws.txt 19:23:30 + bpvr.log), then a review and fix pass.

### Engine facts used (decompiles)
- View rect `+0xA4` x, `+0xA8` y, `+0xAC` w, `+0xB0` h (0..1; game.h `kViewRect`). Stereo runs in mode 4 (SetupLocked: scene
  `[[output+0x30]+0x1B4]` and both views' `+0x10` = 4). ComputeViewport `GRB.exe+605CC0` returns at once for mode 4 (`if
  (param_3 == 4) return;`; its callers output SetRect `GRB.exe+61F750` and the view viewport update `GRB.exe+626900` pass
  the view's own `+0x10`), so a rect with y > 0 is never rewritten by the engine. The UpdateMatrices helper `GRB.exe+623820`
  forces view `+0x10` to the scene's mode.
- Pixel rect `GRB.exe+6109C0` (from the helper, UpdateMatrices `GRB.exe+623F00`): x = round(outW * rect.x) + outX, y =
  round(outH * rect.y) + outY, w = round(outW * rect.w), h = round(outH * rect.h); stored at `+0xC4..+0xD0` (w and h times
  `+0x3C`), then the projection builder `GRB.exe+60BAE0(view, w_px, h_px, ...)`.
- The builder: aspect = (w_px / h_px) * view `+0x38` (the DLL's aspect scale); `+0xACC` minimum aspect (the DLL writes 0).
  So the trimmed view's projection is built from ITS rounded pixel rect: the aspect scale must be taken against (W/2) /
  (H - k), or the horizontal FOV comes out H / (H - k) too wide (1.19x on Quest 3).
- A size change (view-size-changed flag `+0x93`) makes the renderer build another set in its size-keyed target pool, so the
  rect is written only when it differs bit for bit, and the same floats every frame for the same k and height.
- Live, never yet: a rect with y > 0 rendered (the 2026-11-05 split-screen test and every DLL rect so far used y = 0).

### Producer (stereo.cpp; setting `TrimRows` "Trim unseen rows (two views)", Rendering, Toggle, on)
- `TrimRowsFor(eyes, outH, &vtMax)`: halfH / halfV = the max over both eyes; up = max(`eyes[e].tanBottom`) (SteamVR's raw
  "bottom" is the up tangent); **k = floor(H (halfV - up) / (2 halfV)) - 4**. 0 (no trim) when halfH or halfV < 0.2 (the 1.0
  fallback, no real tangents), H < 64, up >= halfV, k < 8 or k >= H / 2. One k for both views (the size-keyed pool and the
  per-eye TAA history want both eyes the same size). H = the output's height (`kOutputSize` `+0x10` size[1]; SyncOutputSize
  keeps the main output at the back buffer's).
- The 4 guard rows: the compositor's bilinear tap at the crop's edge, and the top taps of sharpen / SMAA (full-half passes,
  not changed; both off in the user's settings), stay off the stale rows above the rect.
- **vtTrim = halfV - 2 halfV k / H**: the tangent of row k in the untrimmed centred image, so the trimmed render's rows k..H
  are the untrimmed image's rows k..H pixel for pixel.
- Job loop, per view (`trimView` = k > 0 && !exactV, i.e. projection mode 0): rect `EyeRect(x, k, H)` = {x, k/H, 0.5,
  (H-k)/H} through `EnsureRect` (read back, written only on a bitwise difference) before GuardedUpdateMatrices; AER's main
  view gets {0, 0, 0.5, 1} the same way. hl / hr = -halfH / halfH, vb = -halfV, vt = vtTrim; vFOV and off-centre from these
  as before; **eyeAspect = the rect's own pixel aspect** `trimAspect` = (size[0] / 2) / (H - k). Not through
  `settings::ProjectionMode()` 1 (it zeroes `stamp.tanHalfV`: the whole half submitted, stale band included).
- Three frames, kept apart: `g_viewFrustum[view]` = {hl, hr, vb, vtTrim} (the trimmed top: sun tiles, VRS, hudeye, the AO
  copy read it); `stamp.camTan[e]` = {hl, hr, -halfV, halfV} (the whole half: scopeview maps camTan over the whole half, and
  its rows inside the rect are unchanged); `stamp.tanHalfV` = halfV (the worker, vr_runtime.cpp SubmitHeld, crops v from
  (halfV - up) / (2 halfV) = 0.1618 -> row 698.8, inside the rect from row 694). `stamp.rightHeight` stays 1. Untrimmed,
  every value (rect, vFOV, aspect, off-centre, camTan) is bit-identical to before.
- `g_rowTrimFrac` = k / H, published with the frustum stamp; `stereo::RowTrim(&topFrac)`: true while the latest stereo frame
  (ViewFrustum's 250 ms liveness) is two-view and trimmed.
- `!haveHead` path: while the main view's rect still has y > 0 the stamp gets the last trimmed halfH / halfV
  (`g_trimHalfH / V`), so the worker crops instead of submitting the stale band.
- TeardownLocked, re-setup branch (an AER switch): writes the rect the NEXT set-up renders at (`TrimRowsFor` from the current
  eyes and output when `!AerOn() && kTrimRows`, else {0, 0, 0.5, 1}). (Review) The teardown also clears `g_rowTrimFrac` and
  `g_viewFrustumAt`: ViewFrustum / RowTrim stayed live for 250 ms after the game's centred projection came back, so the flat
  frames got the AO copy, the trimmed lens-circle frame, the HUD's shared shift and the VRS axis.
- Log: `row trim: each eye renders rows k..H of its half (n of H, p% fewer), top tangent vtTrim (eye up), pixel aspect a` /
  `row trim: off (off | AER: not used | no headset tangents | nothing to trim)` on each change (60 a session); the 5 s detail
  line `eyes: ... row trim k of H rows` (its "half aspect" is now the main view's own). Note `gTrimRowsNote` ("rows 694-4320
  of 4320: 16% fewer").
- Quest 3 at render scale 2.0 (7680x4320, an eye 3840x4320): k = 694, rows 694..4320 (3626), 16.1% fewer; vtTrim 0.9692 (eye
  0.966); pixel aspect 1.0590; off-centre y (vt + vb) / (vt - vb) = -0.191; the rect's centre at tangent -0.229 (12.9 deg
  below the eye's axis); expected `render size` G-buffer 3840x3626.

### HUD: the shared target's vertical shift (hudeye.cpp) and the markers (aermark.cpp)
- Two-view UI: each view lays its scene into ONE shared eye-sized UI target (non-indexed Draw(6)), the Phoenix HUD goes on
  top as indexed draws (viewport the whole target), and a composite Draw(6) puts it into the view's half (dump 19:23:30:
  lay-ins #488 / #2802, HUD #394 / #400 and #2853 / #2859, composites #1605 / #3224). Layout: Phoenix manager
  `[GRB.exe+5A52388]`, per-frame update `GRB.exe+B16880` gives each entry the manager's screen rect `[mgr+0xDC..+0xE8]` (the
  view's pixel size) or the safe-zone rect (scaled by `[mgr+0xB0]` / `+0xB4`, centred); `GRB.exe+B08170` mode 2 (73 of 81
  entries) fits the 16:9 movie to the width and centres it vertically; `GRB.exe+B165A0` rounds the core position `(int)(v +
  0.5)`. With the trim the UI is laid out in W x (H-k) and centred there: k/2 rows (~13 deg) low.
- OnPresent: `trimmed` = stereo, two views, `RowTrim(&topFrac)` with 0 < topFrac < 0.5; `trimH` = round(H (1 - topFrac));
  `shift2` -> fy = 0.5 (vb + vt) / (vt - vb) + kHudOffsetY * 0.01 (= -k / (2 (H-k)) + the offset), `g_fracX[kShared]` =
  kHudOffsetX * 0.01 (no IPD term: one target for both eyes). Not gated on kHudPerEye or the in-game HUD (subtitles, menus
  kept in stereo, the HUD with per-eye placement off).
- `UiEye` returns `kShared` (2) for a whole-target viewport while the shift is on, and (defensive, logged once: `hud per eye:
  row trim: the UI target is WxH with the view's rows as its viewport`) for an eye-height target whose viewport is its bottom
  trimH rows. BeforeDraw rounds kShared's dx / dy to whole pixels (-k/2 rounded away from zero puts the HUD on its old row).
  `NonIndexedHudLayer` (the ADS reticle layer) runs for kShared too.
- `EyeTall(h, bh)`: the back buffer's height or trimH -- NoteFinalImage, SkipConversationBackdrop and Analyse's eye-sized
  checks.
- trimH change: RTV cache flushed, the UI target looked for again in 1.5 s (`hud per eye: row trim now N rows a view (was
  M)`), `g_sharedShiftRes` cleared; a change while stereo stays up (the dashboard toggle) also forgets `g_uiTarget` /
  `g_uiTarget2` (the view's targets are re-made at the new size).
- 5 s: no draw fits the target -> latched once (`hud per eye: two views, row trim: none of the N draws into the UI target
  covers it ... about D deg low; one look a minute`); (review) only with the in-game HUD down: the lay-in reaching the target
  -> "target found, no HUD drawn", nothing reaching it -> one re-look a minute (`hiddenRelookAt`); HUD up and nothing shifted
  -> lostTarget as in AER. The 5 s line gains `both views N: row trim`; the "HUD placed per eye" note reads `on|off; two
  views, row trim: N HUD draws moved F% of the height (5 s)` (F = -9.6 on Quest 3 without HUD offsets).
- `hudeye::TwoViewShifting()` = g_on && g_twoViewShift && a UI target known && (review) `g_sharedShiftRes` -- the target a
  kShared draw last moved, set in BeforeDraw, cleared on a trimH change, the "don't fit" latch and the 5 s lostTarget -- is
  `g_uiTarget` or `g_uiTarget2`. Not a time window: markers would be lifted but uncorrected for a frame when the HUD returns.
- aermark.cpp: the markers are indexed UI-target draws, so the lift puts them ~13 deg above their targets; the existing
  correction (the active camera's `+0x790 +0x40` off-centre: two-view off[0] = 0, off[1] = (vt + vb) / (vt - vb); sy = +k/2
  rows in stage units, with the same HUD offset terms) takes it back out exactly. Installed with `AerOn() ? kAerMarkerFix :
  kTrimRows`; MarkerHook acts on `(kAerMarkerFix && AerShifting()) || TwoViewShifting()`. (Review) The two-view lift and its
  marker correction always go together under TrimRows; `kAerMarkerFix` ("AER: correct world markers per eye") stays AER
  only. Note `gAerMarkerNote`: `AER only (two views: with the row trim)` / `on (two views, row trim)`; the 10 s line ends `--
  two views, row trim`.

### NVG lens circles (nvgcut.cpp)
- The circles are placed as % of the draw's viewport (nvg_cut.hlsl CircleVS: centre vp.y + vp.h (0.5 - y%), radius r% of
  vp.h); the trimmed viewport would move them ~13 deg down and shrink them to (1 - topFrac).
- `CircleFrame(vp)`: with `RowTrim` 0 < topFrac < 0.5 the eye's virtual full-half frame, Hf = h / (1 - topFrac), TopLeftY = y
  - (Hf - h) (negative: legal, D3D11 clips); else vp unchanged (AER: never trimmed). Used as both the circle constants
  (FillCircle) and the circle draw's RS viewport (WriteCircle sets and restores it), in Draw (stored with the scope, so the
  end-of-scope clear draws the same circle) and LensSplitDraw. Shader unchanged (comment only; the compiled headers as
  committed).

### VRS (vrs.cpp)
- `Choose()`, two-view: fr = ViewFrustum(0); trimmed (vt + vb != 0): cx = sx = 0.5, **cy = vt / (vt - vb), sy = -vb / (vt -
  vb)**, kind 4 `two views, trimmed` (Quest 3: cy 0.404, sy 0.596 of the G-buffer's height); untrimmed `Axis{}` bit for bit as
  before. Assumes the G-buffer is the trimmed view's size (W/2 x (H-k)). Kind-name lookup bounds-safe; the AER counters take
  kinds 1-3 only.

### Sun tiles (suntiles.cpp)
- Fix gate `kSunTileFix && isCentred && !isEye` (the `aer &&` dropped); ViewFrustum(0) with nullptr for the AER flag. Both
  views share the trimmed frustum ([-halfH, halfH] x [-halfV, vtTrim]), so the main view's serves either view's upload.
  Untrimmed: centred, isEye == isCentred, nothing corrected. The row moved from "Alternating eye (AER)" to Rendering (key,
  label, default unchanged).

### AO (SSBC): the eye's frustum (nvg.cpp, culltrace.cpp; setting `SsbcFix` "AO: eye's frustum", Toggle, on)
- `SSBC_ComputeAO_cs` rebuilds view positions as pos = depth * (ndc * ProjFoVScale, -1), ndc = mad(uv', (2, -2), (-1, 1))
  (asm 476-480 the centre pixel; 507-509 the samples, in .zw); uv' = texture uv * cb1[90].y (cb_g_Frame @1440
  m_DynamicResolutionRatio). `cb_g_SSBC` (116 bytes) has no offset member: ViewMatrix @0, ProjAspectRatio @64,
  **ProjFoVScale @72 (cb5[4].zw)**, TextureSizeRcp @80, HorizonBias / Rcp @88 / @92, Intensity @96, CloseRange* @100-108,
  CameraFar @112 -- so it can't be fixed in its constants. `SSBC_DeinterleaveAO_*` don't use ProjFoVScale. (The off-centre
  error is the "slight lighting artifact" of projection mode 1, Off-centre culling trace.)
- Recognised at creation in `HookedCreateComputeShader` (device vtable slot 18, original `g_createCs`): `MatchSsbc` = size +
  DXBC checksum from the container's export (`ReadPrintsFrom`; today 13260 bytes, 5021F7646BAE4FE82C28252E5E6860C0).
  `NoteSsbc` keeps our copy of the bytecode (the container DLL is unloaded later), the device and the game's object (AddRef'd,
  up to 8 objects); `DxbcChecksum` of our copy checked against the game's.
- Sites, strict (`FindSsbcSites`): A = {00004002, 40000000, C0000000, 0, 0, 00004002, BF800000, 3F800000, 0, 0} (the centre
  pixel's mad: x at A + 24, y at A + 28) and B = {00004002, 0, 0, 40000000, C0000000, 00004002, 0, 0, BF800000, 3F800000} (the
  samples' mad: z at B + 32, w at B + 36); each exactly once; the dword 5 before each = 0x0F000032 (mad, length 15); the
  instruction at hit + 40 = 0x08000038 with 00208AE6 5 4 at +20..+28 (mul by cb5[4].zwzz = ProjFoVScale). Anything else: no
  copies, logged once. In today's .cso: A at 0x2B34 (x 0x2B4C, y 0x2B50), B at 0x2EE0 (z 0x2F00, w 0x2F04).
- Literals (`SsbcLiterals`, one function for both sides, so the key bits agree): for {hl, hr, vb, vt} (up-positive) **x = 2
  hl / (hr - hl)** (-1 centred), **y = 2 vt / (vt - vb)** (+1 centred; = 1 + the view's `+0x4C` off-centre). Key = x bits |
  y bits << 32; (-1, +1) = the game's own (no copy). Trimmed two-view on Quest 3: x = -1, y = 0.809.
- Copies OFF the render threads: `nvg::PrepareSsbc(frusta, count)` from stereo.cpp UpdateEyesLocked every frame update (game
  thread). Two-view: count 1 when both views' frusta are bitwise equal, else 0 (review: projection mode 2, or mode 1 with
  eyes that differ, could never bind a copy); AER: 2 (both eyes' exact frusta from the eye tangents, {l, r, tanTop,
  tanBottom}: the views alternate). A missing copy is made with `g_createCs` on the stored device under `g_ssbcMutex`; 8
  literal pairs a session (`kSsbcCopies`), never released; a failure kept (not tried again). Otherwise a lock-free look-up.
- Bind: culltrace.cpp `CsShaderDetour<K>` (CSSetShader, context slot 69, immediate and deferred code): with kSsbcFix,
  `nvg::SsbcShader(sh)` -- sh one of the game's SSBC objects, ViewFrustum(0) live, literals != (-1, +1); two-view also needs
  ViewFrustum(1)'s key equal (the bind can't tell the views apart); copy made -> `g_orig[K].shader(c, copy, ci, n)`. The
  context's `s->cs`, `nvg::OnComputeShader` and aerconst keep the game's. AER: ViewFrustum(0) = this frame's eye (the sun
  tile fix's assumption).
- Log: `AO (SSBC) eye's frustum: SSBC_ComputeAO_cs fingerprint read (N bytes)` / `... made (P, N bytes): its (-1, 1) literals
  at bytes ...` / `... SKIPPED: why; no copies, the game's AO stays` / `... copy i for x X y Y (bits) ...`; every 10 s while
  set and running (400 a session): `AO (SSBC) eye's frustum (10 s): N binds with the copy (x .. y ..), M with the game's (a
  no stereo / a centred frustum, b no copy for the frustum, c the two views' frusta differ); n copies made this session, f
  failed`. Note `gSsbcNote` ("copy: N of M AO binds / 10 s (y 0.809)", "no off-centre frustum now", ...).

### SSBN diagnostic (aerconst.cpp, read only)
- The bent-normal AO (`SSBN_Compute*_cs`, used instead of SSBC at the top AO settings) rebuilds positions WITH an offset:
  `mad r3.xy, uv, ViewPosFromUV.xy, ViewPosFromUV.zw` (@160; SSBN_ComputeHigh_cs.asm 241) and back with UVFromViewPos (@176;
  297-298, 318-319). Whether the game fills the .zw from the real (off-centre) projection is unknown (no decompile of the
  builder).
- `BentUpload` (cb_BentNormal) -> `SsbnPositionsLog`, before B3: a line when the pair changes (> 1e-3 relative; the last two
  remembered, so AER's alternating eyes aren't changes; 2 s apart at least, 40 a session): `SSBN positions (two-view|AER):
  ViewPosFromUV (...), UVFromViewPos (...), dynamic resolution r; frustum {...} -> off-centre would be (...) / (...); .zw
  match <verdict>`, expected ViewPosFromUV = ((hr-hl)/r, -(vt-vb)/r, hl, vt), UVFromViewPos = (-r/(hr-hl), r/(vt-vb), -r
  hl/(hr-hl), r vt/(vt-vb)), r = DynamicResolutionRatio @128. Verdicts: the eye's frustum (SSBN right), a centred one (fix
  its .zw at upload, @168 / @172 and @184 / @188, as B3 rewrites @292), neither (layout or signs differ: raw values), or
  centred now (can't tell without the trim / AER). Nothing is written.

### Settings
- settings.cpp, Rendering after `TwoViewJitter`: `TrimRows` "Trim unseen rows (two views)", `SunTileFix` "Sun tiles: eye's
  frustum" (moved from "Alternating eye (AER)"; key, label, default unchanged), `SsbcFix` "AO: eye's frustum".
  default_settings.h: TrimRows=1, SunTileFix=1 (moved next to them), SsbcFix=1.

### Not changed (why)
- Horizontal stays centred: the right view is Hi-Z tested against the left view's (Off-centre culling trace); a left view cut
  at the left eye's edge no longer covers the right eye's outer band (0.839..1.376), and things there vanish.
- AER isn't trimmed (its exact frustum fills the half). AER <-> two-view (and "Alternating eye in vehicles") now changes the
  main view's pixel size, as does toggling the trim: the pool builds a set once (a hitch).
- The game's vignette (if on) takes the rect's centre as its own: a darker top band, as in AER.
- sharpen.cpp / smaa.cpp process the whole half (the guard rows above).
- (Review) "Nothing inside changes" holds for the geometry: passes that look past a pixel (TAA history reprojected from above
  the rect while pitching up, SSBC taps, screen-space bloom / shafts) now meet the image's edge 4 rows above the first row
  submitted, as at the other edges (untrimmed: ~700 rows of margin). More guard rows would cost ~51 rows per degree near the
  top (Quest 3, H 4320); none added (it would need a new dashboard row). TrimRows off is the A/B.

### Open (live)
- First run: each eye starts ~16% down its half (desktop mirror), `render size` G-buffer 3840x3626 (render scale 2.0, Quest
  3), `variable-rate shading: surface for 3840x3626 ... (two views, trimmed)`.
- UI target after the trim: resized to W/2 x (H-k) (expected: the size-keyed pool) or kept at H with the view's rows as its
  viewport (UiEye's defensive branch logs once); neither -> the 5 s latch line. One HUD draw dump in two-view answers it.
- The ADS reticle layer: drawn at the layer's centre (then the shared shift is right) or projected from 3D (then it must be
  left alone): ADS with the trim, the reticle straight ahead or ~13 deg off.
- Stretched Phoenix entries (layout modes 0 / 4: #59 LIVE full rect, #55, #64, #80): laid out over the whole trimmed rect and
  moved up with the rest, they leave the bottom k/2 rows of the UI target uncovered. BeforeDraw can't tell them from centred
  mode-2 cores (same viewport, no vertex read). If one is a full-screen overlay (a fade, a damage tint), it needs its own
  handling: not shifted, or the manager rect (0, -k, W, H).
- SSBN centred or not: the `SSBN positions` verdict at the top AO settings.
- SSBC exactness: ProjFoVScale.y = (vt - vb) / 2 for the trimmed view (cb_g_SSBC's builder not decompiled), and the AO
  targets at the rect's pixel size (TextureSizeRcp and cb1[90] map uv 0..1 onto the rect).
- A TAA band at the top edge while pitching up fast: if seen, a configurable guard-row count (k = floor(H v0) - guard).
- The marker movie scaled by the HUD safe zone or not (as in AER: "Not done" there).

### Files
- stereo.cpp / .h, settings.h / .cpp, default_settings.h, suntiles.cpp, vrs.cpp, hudeye.cpp / .h, aermark.cpp, nvgcut.cpp,
  shaders/nvg_cut.hlsl (comment only), nvg.cpp / .h, culltrace.cpp, aerconst.cpp.
- Built with build.ps1 (no warnings or errors): dxgi.dll 2,873,856 bytes. Not deployed.

## Audio listener (2026-12-20; static trace, analysis/audio_dec1..9.txt; fix built, untested)
- Wwise is linked into GRB.exe, exports by name: SetPosition GRB.exe+3785630, SetDefaultListeners +3784D60, SetListeners
  +3784F40, RenderAudio +3783B90, Query::GetListenerPosition +3788540.
- Audio manager AM = [GRB.exe+5A65FF8]; init GRB.exe+1408430 -> GRB.exe+13799C0 registers L = [AM+0x2D8] ("*Default
  Listener*") and L+0x30 ("*VoiceChat Listener*"), SetDefaultListeners({L}). The listener's AkGameObjectID is the address L;
  slot cache 3 x 0x30 at L.
- Per frame: the camera manager's final-pose writer GRB.exe+2444EA0 (writes cm+0x180/+0x190/+0x1C0.., cm+0x140 = active
  camera vfunc +0x4B0) calls GRB.exe+1346AC0(comp), comp = [GRB.exe+5A67D90] (getter GRB.exe+1320F90) -> GRB.exe+13418A0
  (comp+0x30) -> GRB.exe+140B500 -> GRB.exe+137F2E0 (changed?) -> GRB.exe+140AA40 -> SetPosition(L) (Y/Z swapped by
  GRB.exe+1384D70). Photo mode path GRB.exe+108D230 calls it too.
- comp: +0x38 mode (0 entity, 1 identity, else camera), +0x4C forward push, +0x54 smoothing time, +0x60/+0x70/+0x80 rows
  (right / forward / up), +0x90 position, +0x110 smoothed quaternion, +0x120 smoothed position (float4), +0x140 slot.
  Camera mode 3: target = cm+0x190 + R(cm+0x180) * (cm+0x140 + (0, d, 0)); +0x120 lerped, +0x110 slerped (GRB.exe+7D9FC0) by
  t = min(dt / +0x54, 1); snaps on cuts / >= 10 m jumps. The player entity is used only in a branch (player in list
  [mgr+0x7E], GRB.exe+13FCE90) believed not normal play.
- Voices: character sound slots bone-attached (GRB.exe+12C7630 -> +12D6760, bone id slot+0x450), world positions, panned by
  Wwise against L. Emitter update GRB.exe+1339730 skips moves < 0.1 m.
- Timing: the listener is built before the camera -> view apply and before our frame callback: a write at callback N is used at
  N+1. **Fix (audiolistener.cpp, kAudioListenerAtEyes):** comp+0x54 = 1e30 (t ~ 0, restored when off / stereo torn down),
  comp+0x110 = the centre eye's rotation (rows -> quaternion; the forward row +0x70 checked the next frame, conjugated if it
  doesn't match), comp+0x120 = the centre eye's position. Log "audio listener (10 s)".
- **Capsule test (game.cpp CapsuleFacesEyes, kCapsuleFacesEyes):** after HeadBoneIk the player's transform block rows (+0x40,
  writer bits +0x70 checked) turned about up to the headset yaw; log "capsule faces eyes (2 s)" says if the game keeps it.
- **TimedYaw via (2026-12-20):** the legs' timed turn takes the chest's facing; a near-half turn (> 2.4 rad) goes the way whose
  arc holds the chest (the legs no longer swing round the back).

## Shoulder guard in cover only (2026-12-20)
- Cost measured: the guard on the controller-state page (+0x18DC) faulted ~730-1200 times a frame (24-36k/s), each a guard
  fault + single-step trap + VirtualProtect on the game thread.
- Cover side logic GRB.exe+34E9AE0 (analysis/cover_fn_d.txt): its swap branch runs only while [[controller+0x90]+0x68] != 0
  (the cover watch's "found" byte; +0x22B = in cover); in it setter B is called whenever the side differs from the cover's
  wanted side (every frame while blocked); the other branch (+0x68 == 0) runs the exit undo: toggle C while a timer
  (param_1+0x38, set on the swap) is pending, else the restore A when [GRB global +0xE18] is set. B's other callers are
  cover code too.
- Now (game.cpp SideFlagFrame): guard armed while +0x68 or +0x22B is set and 4 s after (coverblock::g_coverFound /
  g_inCover); off otherwise. Safety net: an automatic +0x18DC change (no RB in 1.5 s, not SetGunHand within 0.5 s) is set
  back to g_wantSide (SetGunHand / RB) through toggle C, at most once in 2 s, giving up after 3 in 10 s.

## Column trim for two-view (2026-12-20; built, not deployed, untested)

User: "Trim the right eye's unused columns inside two-view. That's about 19.5% of that eye's width rendered and never shown
... build this". The row trim's horizontal twin. Setting `TrimColumns` "Trim unseen columns (two views)" (Rendering,
Technical, after TrimRows; Choice Off / Right eye / Both eyes, append-only; default 1 Right eye; default_settings.h
`TrimColumns=1`); note `gTrimColumnsNote`.

### Producer (stereo.cpp)
- `TrimColumnsFor(eyes, halfW, mode, out[2][2])`: halfH = the eyes' widest |tangent|; per view v (= eye v) {cl, cr} =
  floor(halfW (gap / (2 halfH))) - 4 with gap = tanLeft + halfH (left side) / halfH - tanRight (right side); 0 under 8 or over
  halfW / 4. Mode 1: view 1 only (the left/main view whole: the right view is Hi-Z tested against the left view's, "Off-centre
  culling trace"); mode 2: both. Quest 3 at 7680 wide: right view cl = 749 (0.1951 x 3840 - 4), cr = 0; "Both eyes": left cr
  749 too. Not in AER, without real tangents, with projection mode 2; and (a review point) not when the views' widths would
  differ while Anti-aliasing is on and "TAA history per eye" off -- the game's one TAA object remakes its history whenever the
  target size differs (slot 9 GRB.exe+37193B0, taa.cpp), so without the per-view state swap there would be no AA.
- `EyeRectCols(x, cl, cr, k, W, H)`: x' = (x W + cl) / W, w' = (W/2 - cl - cr) / W (whole pixels: GRB.exe+6109C0 rounds
  W x' and W w'); no column trim = EyeRect's floats bit for bit.
- Job loop: hl = -halfH + 2 halfH cl / halfW, hr = halfH - 2 halfH cr / halfW (the kept columns' outer edges in the untrimmed
  centred image); viewAspect = (halfW - cl - cr) / (H - k); aspectScale and the off-centre x from these (so the pixel density is
  unchanged: (hr - hl) / w' px is 2 halfH / halfW). `g_viewFrustum[v]` = the trimmed frustum; `stamp.camTan` = the whole half
  (hlFull / hrFull); `stamp.tanHalfH` = halfH, so the worker's crop (vr_runtime.cpp SubmitHeld u0 = (tanLeft / halfH + 1) / 2 =
  0.1951 for the right eye) lies inside the rectangle (from 749 / 3840 = 0.1951 - 4 px). `stamp.fsTrimCols[e]` = {cl /
  halfW, 1 - cr / halfW}.
- Published with the frustum (same 250 ms liveness): `g_viewUv[v]` (u0, v0, u1, v1 of the half), `g_viewPx[v]` (w, h),
  `g_colTrimOn`. API: `stereo::ViewRect(view, uv, px)`, `ColumnTrim()`, `ViewForWidth(w)` (the view of that pixel width when
  the two differ, else -1). Teardown clears `g_colTrimOn`; the re-setup branch writes the main view's "Both eyes" columns too;
  the no-head stamp crops while the main rect is narrower than the half or the second view's starts right of the middle (not
  in AER).
- Log `column trim (right eye|both eyes): left view renders columns a..b of its half ..., frusta ..., pixel width ...` /
  `column trim: off (why)` on change (60); the 5 s `eyes:` line adds `column trim left cl|cr right cl|cr of halfW`.

### View identity on the render threads (aerconst.cpp)
- A cb_g_Pass upload recognised by its eye position (the view ring, NoteViews) names its view. While `ColumnTrim()`, each upload
  is recorded per (context, buffer) -> view (-1 for an unrecognised upload, e.g. a shadow pass, clearing the entry) and per
  context -> the last recognised view (`NotePassView`; 64 + 32 entries, LRU, own mutex). `aerconst::PassView(ctx, buffer)`:
  exact (ctx, buffer), else the newest entry for that buffer, else the context's view; `ContextView(ctx)`. `OnUpload` gained
  the context (suntiles.cpp's Unmap / UpdateSubresource detours pass theirs).

### Consumers
- AO (SSBC, nvg.cpp / culltrace.cpp): two-view frusta from the job loop (`viewFr`), `PrepareSsbc` count 2 when they differ.
  `SsbcShader(cs, view, &perView)`: at the bind (view -1) with differing frusta -> perView, the game's object bound and
  remembered in `t_ssbc` (thread-local {context, game object, bound}); `SsbcAtDispatch<K>` (Dispatch and DispatchIndirect
  detours, after the DLSS own-work guard): `CSGetConstantBuffers(2)` (cb_g_Pass is cb2 in SSBC_ComputeAO_cs's reflection),
  `PassView(c, cb2)`, that view's copy bound via the original CSSetShader if it differs from the bound one; view unknown ->
  the game's (counted "differ"). Any other CSSetShader on that context clears `t_ssbc`. 10 s line `AO (SSBC) eye's frustum,
  column trim (10 s): ... left view N, right view M; view unknown U`.
- Sun tiles (suntiles.cpp): with `ColumnTrim()` an upload is matched against BOTH views' centred offsets (the game writes the
  centred offset for the view's own span); equal spans ("Both eyes", symmetric) -> `ContextView(ctx)`; unknown -> left alone
  (counted). Line `sun tiles (column trim, 10 s)`.
- VRS (vrs.cpp): `ChooseAxis(out, c, targetW)`: per view cx = -hl / (hr - hl), sx = halfH / (hr - hl) (halfH from ViewRect: the
  whole half's span over u1 - u0), cy / sy as the row trim; the view by the G-buffer's width (`ViewForWidth`), else
  `ContextView(c)`, else both axes on one surface (kind 5 "two views, column trim: both views' axes").
- HUD (hudeye.cpp): assumption (not decompiled, see Open): the Phoenix layout is the MAIN view's pixel size (manager rect, once
  a frame), drawn per view with NDC over the viewport. So per view the HUD viewport becomes Wm wide (the main view's width)
  with TopLeftX += W/4 - x0_v - Wm/2 (+ the HUD offset X x Wm): "Right eye" -> left view unchanged, right view {-cl, W/2}
  (its pre-trim pixels exactly); "Both eyes" -> +-c/2. Scissors mapped the same way (x0 + (x - x0) Wm / w + dx). The view by
  target width, else viewport width, else `ContextView` (equal widths only); unknown -> HUD offset only (counted).
  `UiEye` also takes a left-edge viewport as wide as either view as kShared. `EyeWide` (half the back buffer, or either view's
  width) in the eye-sized checks (final image, backdrop skip, Analyse). Up to two more UI textures (`g_uiTarget3/4`, picks 3
  / 4 of the same search while the column trim is on; "Right eye": each view's own size); `IsUiTarget` in onUi, the lay-in
  learning, the layer exclusion and `TwoViewShifting`. A change of the views' widths flushes the RTV cache, forgets the UI
  textures and looks again in 1.5 s. Logs `hud per eye: two views, column trim: ...`, `hud per eye: column trim (5 s): N HUD
  draws placed for the left view, M for the right, U with the view unknown`, `hud per eye: column trim: UI textures ...`.
  Per-eye HUD shift (fx) in two views computed from the whole half (the trimmed frusta widened back).
- Markers (aermark.cpp): installed with `kTrimRows || kTrimColumns > 0` in two views; the existing correction takes out the main
  projection's off-centre x ("Both eyes": (hr + hl) / (hr - hl); "Right eye": 0).
- NVG lens circles (nvgcut.cpp, shaders/nvg_cut.hlsl, nvg_cut_vs.h recompiled): Circle cbuffer +`cols` (80 bytes): per eye the
  full-half frame across as fractions of the viewport (-u0 / (u1 - u0), 1 / (u1 - u0)); CircleVS takes the frame of the eye
  it picked BEFORE the lens swap. `FillCircle(..., targetW)`: where the views' widths differ each view has its own depth /
  lighting target, whose clear count can't tell the eyes apart -> the eye = `ViewForWidth(target width)`, passed as known.
- Frame synthesis (fs.cpp, shaders/fs.hlsl, fs_capture_cs.h / fs_capture_packed_cs.h / fs_synth_cs.h recompiled): capture
  checks FullRes.x against the view's kept columns (ViewRect) and maps x -> x - c0 (Src.x end column, Src.w first column);
  FsSynth +`Cols[2]` (SynthCb 336 bytes): only columns c0..c1 warped / sampled, the edge clamp at the rectangle's sides.
  (FsAlphaStatsCS, the one-shot alpha statistic, still counts the stale columns.)
- Unchanged, checked: the worker crop (tanHalfH unchanged), scopeview (camTan = the whole half), sharpen / SMAA (whole halves;
  the 4 guard columns), DLSS (features per eye slot by the run's own TAA sizes: EnsureFeature remakes on a size change),
  TAA history (per view by taa.cpp's state swap -- required, above).

### Open (live)
- VRAM: "Right eye" makes the views different sizes, so the size-keyed pool keeps a set per size (the row trim kept "one k for
  both" to share one); at 2.0 an eye set is ~2 GB (the 4.9 GB 7680x4320 set, 2026-12-14). Check the "video memory" line.
- The HUD assumption: the right view's UI texture size (its own, or a shared wider one) and whether Phoenix lays out once in the
  main view's size (then exact) or per view in the view's own size (then the right eye's HUD comes out 1.24x wide, centred).
- The right eye's outer band with "Both eyes" (Hi-Z of the left view).
- First frame after a toggle: the per-view tables are empty -> the AO / sun tiles / VRS / HUD use their fallbacks once.

### Files
- stereo.cpp / .h, settings.h / .cpp, default_settings.h, vr_runtime.h, aerconst.cpp / .h, suntiles.cpp, nvg.cpp / .h,
  culltrace.cpp, vrs.cpp, hudeye.cpp, aermark.cpp, nvgcut.cpp, fs.cpp, shaders/nvg_cut.hlsl, nvg_cut_vs.h, fs.hlsl,
  fs_capture_cs.h, fs_capture_packed_cs.h, fs_synth_cs.h; README.md.
- Built with build.ps1 (no warnings or errors): dxgi.dll 3,326,464 bytes (with the main session's same-day game.cpp / stereo.cpp
  / settings changes). Not deployed.

## DLSS / DLAA (2026-12-18; built, not deployed, untested)

User: "have another task implementing DLSS, turned off by default" / "also try implementing DLAA separate, to see which
has a better effect". NVIDIA's DLSS (NGX SDK 310.9.16, `third_party/dlss`) over the game's TAA output, per eye, the
game's TAA always still running underneath. Basis: the design spec, the mapping (readers: TAA pass, DLSS SDK, the mod's
hooks, post chain, and a critic), the render-scale lever research and its check (decompiles), then a review and fix pass.
Setting `Dlss` (Off / DLAA (native) / DLSS Quality / Balanced / Performance), `DlssPreset`, `DlssJitterSign`.

### Engine facts: the TAA pass
- One full-screen PS draw per view per frame, recorded by `GRB.exe+3708F10` from TAA object slot 3 (`GRB.exe+36FB850`;
  taa.cpp Hook3 wraps it); constants built by `GRB.exe+370E4B0`. Gameplay binds only `TemporalAA_ColorBoxYCoCg_Clamp_ps`
  (TAA mode 2); the container has 18 `TemporalAA_*_ps` exports, 13 distinct bytecodes.
- Inputs: **t13** colour = the tone map's (HDRLighting(_VIG)_ps) output: display-referred, gamma ~1/2.2, 0..1,
  R10G10B10A2_UNORM (bloom, vignette, grade already in) -- valid DLSS LDR input (no IsHDR, no exposure); its alpha is the
  tone map's near-moving-object mask, passed through as o0.w (asm 976). **t14** motion (object input[3] `+0xA8`) = 2 x
  (previous - current) UV, +y down, non-zero only where an object wrote motion. **t15** depth (input[1] `+0x98`) = LINEAR
  view depth, turned back into device Z inside the TAA: Z = (cz.y - cz.x d) / (cz.z d - cz.w), cz = cb2[20] = `cb_g_Pass`
  clipZToViewZ @320 (asm 511-514, 563-566). t16 responsive mask (`GRB.exe+5A4F710`), t18 / t23 colour / alpha history.
- `cb_g_TemporalAA_Constants` (cb5, 192 bytes): ReprojectionMatrix @0, FullResSize @80 / Inv @88, LowResSize @96 / Inv
  @104, SubPixelJitter @112, MinLiveColorNear @140 / Far @144, MaxViewDepthParams @160, HdrEnabled @176, NoMotionVector
  @188. `cb_g_Pass` uploads are 1312 bytes; cb1 m_HdrParams @2112 (HDR branch only).
- Outputs: RT0 the image (o0.w = t13.a), RT1 colour history, RT2 alpha history. Viewport {0, 0, FullRes}, set from the
  output's size.
- Camera motion is computed in the shader (asm ~505-631): sky (closest depth >= MaxViewDepthParams.x / .z) always by the
  matrix; elsewhere t14 x 0.5 where non-zero, else the camera's reprojection at the 3x3's closest depth. DLSS takes no
  camera, so it needs a full per-pixel vector: the mod's pass below.
- Jitter: each low-res sample sits at the pixel centre + SubPixelJitter (render px, +y down); the live "TAA jitter check"
  (bpvr.log 2026-12-18 11:06: equal 776) shows the rendered jitter = SubPixelJitter in every run. Halton 32; both eyes the
  same in two-view (unless `TwoViewJitter`).
- History reset: the TAA's flag self `+0x19C` makes `GRB.exe+370E4B0` force MinLiveColorNear / Far to 1.0 (live otherwise
  0.125 / 0.05).
- Dynamic resolution: LowResSize = floor(c x FullResSize), c = float `GRB.exe+52668E8`; the scene is drawn in the TOP-LEFT
  c-rect of full-size targets, history and output stay full size (AAFILTER_STRETCH_DYNAMIC_RESOLUTION_ps reads cb1[90] =
  c). Live today c = 1 ("TAA settings ... LowResSize 3840x3625, FullResSize 3840x3625": the row trim's eye), so DLAA is the
  native case.
- Post chain after the TAA (game sharpening (CAS), motion blur, UI) runs at full size and reads depth through c.

### Contexts and NGX
- The TAA run logs from the job threads that record the tone map on DEFERRED contexts; the draw's own context is logged by
  the first record ("a deferred / the IMMEDIATE context").
- NGX D3D11 CreateFeature / EvaluateFeature refuse deferred contexts ("Must be an immediate context", nvsdk_ngx.h 516-518,
  656-658) and the library isn't thread safe (line 18): every create, evaluate and release runs on the immediate context's
  thread -- hudeye.cpp `ExecuteDetour` (vt 58) or the Present hook -- under `g_ngxMutex`.
- DLSS's output must be UAV-writable (`NVSDK_NGX_Result_FAIL_RWFlagMissing`): a texture of the mod's, then drawn into RT0.
- Splitting the game's list after the TAA draw (FinishCommandList mid-list) is NOT done: the first Map of each resource
  after a FinishCommandList on a deferred context must be WRITE_DISCARD
  (`D3D11_ERROR_DEFERRED_CONTEXT_MAP_WITHOUT_INITIAL_DISCARD`), so a NO_OVERWRITE ring buffer spanning the split would
  fail, and ExecuteCommandList refuses lists with queries begun on another context. Lists that would need it (case 3)
  keep the game's TAA image.

### Record time (dlss.cpp; the game's worker threads)
- TAA draw: hudeye.cpp `IsTaaDraw` -- the context's game PS (`Ctx.ps`, the game's even while the TAA history copy is
  bound) has a `TemporalAA_` export name (`nvg::ShaderName`, by bytecode id) AND `taa::CurrentRunJitter` reports Hook3's
  run active on this thread. After the original draw: `dlss::AfterTaaDraw(c)` (Draw / DrawIndexed / DrawInstanced /
  DrawIndexedInstanced; every other game draw `NoteWork`).
- What a deferred list writes (per context `Track`, 64 contexts, a 2048-entry open-addressing set by resource with a
  generation number per list; 3/4 full = overflow, then nothing counts as made earlier): `NoteTargets` from hudeye.cpp
  `RtsUavsDetour` (OMSetRenderTargetsAndUnorderedAccessViews; KEEP counts skipped), rendersize.cpp OMSetRenderTargets,
  culltrace.cpp CSSetUnorderedAccessViews; `NoteGameCopy` from culltrace.cpp CopyResource / CopySubresourceRegion (a
  Texture2D destination; the mod's own `t_ownCopy` copies excluded); after `FinishCommandList(TRUE)` the targets and
  PS / CS UAVs still bound (`SeedBound`). Dispatches `NoteWork` from culltrace.cpp. Not seen (blind spot): Clear*View,
  ResolveSubresource, UpdateSubresource into a texture. A change of `Wanted()` bumps `g_epoch`: a list recorded across it
  counts as incomplete.
- Constants on the recording thread: aerconst.cpp `TaaUpload` -> `NoteTaaConstants` (192 bytes, tagged with the run's
  `RunJitter::seq`: a record takes only its own run's); `PassUpload` -> `NotePassConstants` (clipZToViewZ @320 of the
  1312-byte `cb_g_Pass`; in stereo only uploads matched to a view's position, not a shadow pass's; flat: every one).
  Plausible = Z(1 m) and Z(1 km) inside 0..1 and apart; DepthInverted = Z(1 m) > Z(1 km); the last plausible value is
  the fallback.
- The record (skipped and counted when any check fails): the slot (2026-12-18, DLSS in AER: decided per run, at record
  time -- no live stereo frame update (`stereo::ViewFrustum` false: menus, title, loading) "flat frames", no record;
  AER (`RunJitter::aer`) the run's eye, 0 left / 1 right, an eye not from the pose copy "AER eye not recognised"; two-view
  the main view = left 0, `stereo::Views` second = right 1, from the pair stored at the last Present while two-view was
  live; any other view "other views". Until then flat frames used `game::ReadGate().mainView` as slot 0), sizes sane
  (full 64x32 .. 16384, low <= full, whole numbers), HdrEnabled 0, t13 / t14 / t15 + RT0 bound, "plain" (Texture2D
  views of mip 0, no sRGB colour or RT0, no MSAA, viewport exactly {0, 0, FullRes}, colour >= LowRes, RT0 >= FullRes);
  kept: the SRVs, their textures, RT0 (referenced), the viewport, the 48 TAA floats, clipZ, the jitter (rendered:
  `rj.ndc` x LowRes / 2 with y negated; fallback SubPixelJitter), the reset (MinLive 1 / 1), which of t13 / t14 / t15
  this list wrote; since DLSS in AER also `aer` and `ownPrev` (the run's own).
- Case 2's copy draw, recorded right after the TAA draw when the list was seen from its start, didn't overflow and wrote
  none of the three: CopyVS / CopyPS Draw(3), RT0 only, the TAA's viewport, t0 = DLSS's output, t1 = t13, b0 = the eye's
  32-byte gate buffer (sizes + Gate.x, written on the immediate context only). Every state it touches is taken first
  and given back (`DrawState`; b0 through PSGetConstantBuffers1 / PSSetConstantBuffers1 when it was a ranged bind).

### The cases (OnFinish, after the game's successful FinishCommandList)
- after = the game's draws / dispatches since the TAA draw + copies after it into t13 / t14 / t15 or out of RT0.
- **2** copy draw recorded: evaluated BEFORE the list runs (its inputs come from earlier lists); the list's copy draw puts
  DLSS's image in. **1** no copy, after = 0 (the TAA draw was the list's last): evaluated AFTER the list ran, then copied
  into RT0 on the immediate context. **3** neither: not used, its layout logged. **0** the TAA drawn on the immediate
  context itself: evaluated and copied right after its draw.
- Records go into a table by command list (64 lists x 4 records), the list referenced until it runs or 4 Presents pass
  ("lists never executed"). The first record of each case is logged once.

### Execute time (the immediate context: hudeye.cpp ExecuteDetour, K = 0 and GetType immediate)
- `BeforeExecute`: case 2 -> `Evaluate(no copy)`, then the gate opened only if it succeeded. `AfterExecute`: case 2 gate
  closed again (a later run of the list copies nothing); case 1 -> `Evaluate(copy)`.
- `Evaluate`: `ID3D11DeviceContext1::SwapDeviceContextState` into the mod's own state (`CreateDeviceContextState` with the
  device's feature level and `__uuidof(ID3D11Device)`), the feature (below), the motion / depth textures (R16G16_FLOAT,
  R32_FLOAT, the feature's creation size), MotionCS dispatched 8x8 over LowRes, `NGX_D3D11_EVALUATE_DLSS_EXT`, the copy
  (cases 0 / 1); then ClearState on the mod's state and the game's state swapped back.
- Evaluate parameters: pInColor = t13's texture; pInOutput = the eye's texture (R10G10B10A2_UNORM when typed UAV store and
  shader load are supported, else R16G16B16A16_FLOAT; FullRes, SRV | UAV); pInDepth / pInMotionVectors = the mod's;
  InJitterOffset = the rendered jitter in render px, negated on both axes by default (`DlssJitterSign`: as the game's, X
  only, Y only); InRenderSubrectDimensions = LowRes, bases 0 (the top-left c-rect); InMVScale 1 / 1; InReset = a new
  feature, the TAA's reset, or more than 2 Presents since the eye's last evaluate (`kGapPresentsTwoView`). (MinLive 1 / 1 in
  more than 30 runs in a row: not taken as a reset any more.) Since DLSS in AER (2026-12-18) also: a two-view <-> AER
  switch (`Slot::switched` on both eyes, at the first evaluate of the other mode), an AER gap of more than 3 Presents
  (`kGapPresents`: AER evaluates each eye every other Present), and an AER run without `ownPrev`; the reasons are counted
  (`resetWhy`: new feature / switch, the TAA's, a gap, AER without its own previous frame).
- The own-work guard `dlss::InOwnWork()` (thread-local, `dlss::Guard`): every detour in hudeye.cpp, culltrace.cpp,
  rendersize.cpp, readback.cpp (Map), suntiles.cpp (Map / Unmap / UpdateSubresource) and nvg.cpp (Create*, the allocation
  watch) passes a call made inside it straight to D3D; NGX's own calls run inside it.

### NGX and the features
- Started on the Present thread the first time a mode is picked: `NVSDK_NGX_D3D11_Init_with_ProjectID` (a GUID-like id of
  the mod's, `NVSDK_NGX_ENGINE_TYPE_CUSTOM`, "1.0", data folder `<mod folder>\bpvr_ngx`, PathListInfo = the mod folder,
  a logging callback into bpvr.log as "NGX:"), `GetCapabilityParameters`, SuperSampling_Available / NeedsUpdatedDriver /
  MinDriverVersion / FeatureInitResult, FreeMemOnReleaseFeature = 1. `Shutdown1` when the setting goes back to Off or
  after a failure; no DLL-unload path (the DLL is pinned). Any failure: off for the session (`Fail`), the reason in the
  log and the note.
- One feature per slot, `NGX_D3D11_CREATE_DLSS_EXT`, flags MVLowRes | DepthInverted (when clipZToViewZ says near = 1); not
  IsHDR, not MVJittered, no auto-exposure; the preset hint written to all six `DLSS_Hint_Render_Preset_*` keys.
- Native (LowRes = FullRes): DLAA's quality value at FullRes. Reduced: the mode's value (DLAA picked at a reduced size:
  MaxQuality), its render-size range from `NGX_DLSS_GET_OPTIMAL_SETTINGS` (cached per slot, logged); created at the run's
  own size while the lever holds c (presets L / M cost what the creation size costs, guide s3.2.2.1), else at the range's
  maximum (the game's own dynamic resolution moving c: one feature for the ramp). Runs outside the range are skipped
  ("render size outside DLSS's range"), not evaluated. Remade (with InReset) when the mode, preset, output size or depth
  direction changes or the render size leaves [min, creation size].

### Motion / depth pass (shaders/dlss.hlsl MotionCS, cs_5_0, 8x8; build_dlss.cmd -> dlss_mv_cs.h)
- Per render texel t (inside LowResSize): d = t15; z = (cz.y - cz.x d) / (cz.z d - cz.w) (asm 511-514 / 563-566).
- Camera: cur.xy = t x LowResSizeInv, x (2, -2) + (-1, 1); cur = (xy, z, 1); prev = (row0 . cur, row1 . cur) / (row3 . cur)
  of ReprojectionMatrix; motion UV = (prev - cur.xy) x (0.5, -0.5) (asm 560-573; the sky's 508-521 is the same).
- Sky (d >= MaxViewDepthParams.x / .z, asm 505-506): the camera's. Else m = t14.xy: |m|^2 != 0 -> m x 0.5, else the camera's
  (asm 556-559, 574); NoMotionVector != 0 -> 0 (asm 630).
- Out: MV = motion x LowResSize (render px, current -> previous, the direction DLSS takes: current + MV = previous);
  depth = saturate(z). Not the TAA's 3x3 closest-depth dilation (DLSS dilates render-resolution vectors itself, guide
  s3.6.2): each texel's own depth decides the sky test and the camera path.
- CopyVS / CopyPS (dlss_copy_vs.h / dlss_copy_ps.h): one triangle over the TAA's viewport; rgb = DLSS's output at
  SV_Position, a = t13.a at lo = clamp(int(pos x FullResSizeInv x LowResSize), 0, LowRes - 1) (asm 441-443, 740-741,
  757-760, 976); Gate.x = 0 -> discard (RT0 keeps the TAA's image).

### DLSS proper: the render-scale lever (heap writes at Present; `LeverFrame`)
- c (`GRB.exe+52668E8`, previous c `+52668EC`, image .data, READ only) is written only by `GRB.exe+622900`
  (`GRB.exe+622B34` / `+622B4E`), once per window-output present, inside the output's vtable slot 1 `GRB.exe+2B5DF0` right
  after the swap-chain Present wrapper `GRB.exe+7694C0` returns, on the same thread: writes made in the mod's Present hook
  (hooks.cpp, after the real Present) decide the next frame's c.
- `GRB.exe+622900`: adaptive iff ((P == 0 || X+0x990 in {1, 2}) && S+0x1AB) or scene component bytes +0x19 / +0x1A
  (component index `[GRB.exe+59A72D8]` in `[[output+0x30]+0x8A0]`): c = clamp(c_prev x 0.95 (frame times output
  +0x7D0..+0x7D8 above S+0x198; x 0.5 if output+0x7DC == 0) or x 1.025 (after a 10 s hold, output+0x7E4), S+0x190,
  S+0x194). Else c = X+0x9A8 (P != 0) or 1.0. Last, c = 1.0 if the camera override `GRB.exe+13FCE80` says so.
- Objects (all heap, each checked by its vtables and outside GRB.exe's image before a write; `FindLeverObjects`):
  - output = `[GRB.exe+59B8340]` (kMainOutput); **X** = `[output+0x40]`, the post-FX block (0x10C0, made in `GRB.exe+5FF5C0`,
    ctor `GRB.exe+53D210`, vtable `GRB.exe+45D9E40`); `[X+0x980]` = `GRB.exe+45D3568`, its TAA sub-block (ctor
    `GRB.exe+4F8D40`): X+0x990 AA mode (2 = TAA), +0x994 jitter pattern (4), +0x9A8 the fixed scale (1.0).
  - **S** = `[GRB.exe+5991BF8]` (0x2A0, getter `GRB.exe+511BD0`, ctor `GRB.exe+4FA080`, vtable `GRB.exe+45D7C98`; `[S+0x138]`
    = `GRB.exe+45D3508`; defaults `GRB.exe+4FB130`: +0x190 1.0, +0x194 1.0, +0x198 15.5 ms, +0x1AB 0): S+0x190 / +0x194
    the adaptive clamp, S+0x1AB dynamic resolution on.
  - P = `[output+0x48]` (post-process owner, vtable `GRB.exe+4A57B40`, P+0x140 = output; slot +0x110 `GRB.exe+37125D0`
    returns `[[this+0x140]+0x40]` = X; the same class is taa.cpp's Hook3 context).
  - Records: T = `[GRB.exe+5991C00]`, current = T + 0x18 + `[T+0x10]` x 0x2A0 (17; PC uses record 6 = T+0xFD8);
    `GRB.exe+500C40` copies a record into S.
- Writes, every Present while wanted: S+0x190 = S+0x194 = v, S+0x1AB = 1, X+0x9A8 = v (X+0x9A8 saved first). c = v in
  every branch except the camera override. v = (NGX's optimal width + 0.25) / the eye's FullRes width (floor(c x FullRes)
  lands on NGX's width); without NGX's numbers 0.6667 / 0.58 / 0.5.
- Wanted: a DLSS mode (2-4), two-view or AER stereo live (AER since 2026-12-18, DLSS in AER: its one view renders both
  eyes, so both share one c; LeverValue takes AER's 3840x4320 eye sizes from the evaluates), nothing failed, X+0x990 1 or
  2, and DLSS evaluating both eyes (a successful evaluate each within 45 Presents; AER evaluates each eye every other
  Present) -- so the lever starts from c = 1 after the first evaluates, and a stop because evaluates ceased waits 10 s
  before trying again. A two-view <-> AER switch (`LeverFrame`'s stereoKind 0 / 1 / -1 against `liveKind`) drops the
  cached v and holds the lever off until both eyes have evaluated at or after that Present (`kindSince`,
  `BothEvaluatedSince`): the old mode's v on the new eyes could fall under NGX's minimum (AER Performance 0.500065 on
  two-view's 3625 rows = 1812 < 1813). That wait is no failure: no 10 s retry delay, no lift.
- Stop (Off, DLAA, stereo off / menus, a two-view <-> AER switch until both eyes evaluated, a failure, objects not
  recognised, AA not TAA): S+0x190 / +0x194 / +0x1AB from
  the current record (read fresh), X+0x9A8 = the saved value. Each restore is owed until it succeeds and retried every
  Present (after Off too); a new post-FX block drops X's (it holds the game's own scale).
- The game's own "Temporal Injection" is this mechanism: the menu apply `GRB.exe+6048F0` forces record 6, writes rec6+0x1AB
  (T+0x1183) = display `+0xAC` and fires the observer (hash 0x2B141E4) -> `GRB.exe+514630` -> `GRB.exe+500C40`. Other
  re-copies into S (preset `GRB.exe+51B160`, observers `+514630` / `+5145E0`, the photo-state pair `GRB.exe+2D9CF90` /
  `GRB.exe+2DA94E0` that zero and restore rec+0x1AB, data reload `GRB.exe+50ED00`) run on the game thread and are
  overwritten by the next Present's write.
- **Camera override** `GRB.exe+13FCE80` (-> `+13FCE90`): the first live view's camera entity in the set at
  `[GRB.exe+5A6B808]+0x3F0` (key tag 0xFBB63E47; queue `GRB.exe+13FB640`, cached hint byte `GRB.exe+53D8E08`) -> c = 1.0,
  whatever the lever. Probably cinematics and some menus. DLSS is always sized from the run's cb5 LowResSize / FullResSize,
  never from v; the log shows "got c min .. max".
- Passes honouring c: 273 of the 1023 dumped shaders read cb1[90] (`cb_g_Frame` m_DynamicResolutionRatio @1440): deferred
  lighting, GI apply, decals, terrain / grass G-buffer, SSR, SSBC AO, screen-space and cascade shadow masks, volumetric
  fog, clouds, tone map, exposure histogram, motion blur, depth-range blur. Not: ClusterCulling (Hi-Z, CPU-sized rects),
  SS shadow blur, SSS; Hi-Z build, GIDynUpdate and SSBN aren't in the dump. Seen live once (2026-12-17 22:43:48-22:44:05,
  probably Temporal Injection): c 0.667, tone map 2561x2881 on 3840x4320, sun tiles 161x181, the mod's sun-tile fix matched.
- vrs.cpp `Choose`: while `dlss::Wanted()`, cx, cy, cx2, sx, sy x c (c from `dlss::RenderScale()`, quantised to 1/64); c = 1
  leaves the axis bit-identical.

### Present (`dlss::OnPresent`, hooks.cpp after the real Present; not for DXGI_PRESENT_TEST)
- The view keys (since DLSS in AER, 2026-12-18: the `stereo::Views` pair stored only at a Present with two-view live, 0 at
  every other Present -- AER, flat, a teardown -- so a flat or teardown frame's run recorded after the next frame update
  finds no view; AER runs need none; the flat main-view key and `g_aer` are gone), the epoch, NGX start / shut-down,
  `LeverFrame` (stereoKind: 0 two-view, 1 AER, -1 neither), c read for the log, `Expire` (lists older than 4 Presents),
  the 10 s log and the note (`gDlssNote`, at once on a mode change). Off, failed and nothing left over: the note only.
  `Wanted()` = the setting on and nothing failed (until 2026-12-18 also not AER).

### Log lines
- `DLSS: NGX ready -- DLSS available (driver minimum a.b), data folder ...` / `DLSS: off for this session -- <reason> (the
  game's TAA image stays)` / `NGX: ...` (NGX's own) / `DLSS: NGX shut down (why)`.
- `DLSS: eye N's first TAA run -- a deferred | the IMMEDIATE context; colour / motion / depth / output formats and sizes;
  render WxH of WxH; jitter as rendered | the TAA's SubPixelJitter; MaxViewDepthParams; NoMotionVector; clipZToViewZ (depth
  inverted: near = 1 | near = 0, far = 1 | NOT usable)`.
- First of each case: `... TAA draw is on the immediate context ...` / `... was its command list's last (its inputs made in
  that list: ...) ...` / `... TAA inputs were made by earlier command lists ...` / `... TAA list NOT usable -- N game draws
  / dispatches (or copies touching its views) after its TAA draw ...`.
- `DLSS: eye N's render-size range for NGX quality value q at WxH -- dynamic resolution | NOT given ...`; `DLSS: eye N's
  feature made -- render WxH (takes .. ; this run WxH) -> WxH, mode (NGX quality value q), preset, depth, flags`.
- Every 10 s while on: `DLSS (10 s): mode, preset, jitter sign (N runs took the TAA's SubPixelJitter); eye 0: N evaluates
  (TAA lists: immediate a, evaluated after b, before c, not usable d), failed, resets, features made, render WxH -> WxH;
  eye 1: ... | runs not used: other views, without this run's TAA constants, HDR output, odd sizes, bindings missing,
  inputs not plain 2D, NGX not ready, no depth conversion, no output texture, render size outside DLSS's range, dropped,
  lists never executed`; with case 3s `DLSS (10 s): last unusable TAA list ...`. Since DLSS in AER (2026-12-18): `DLSS
  (10 s): <mode> in two-view | AER | two-view and AER (switched) | ... (no evaluates) | no stereo (flat frames keep the
  game's TAA), ...`; each eye's resets split (new feature / switch, the TAA's, a gap, AER without its own previous frame)
  and its jitter as DLSS got it (`jitter x a .. b, y a .. b px (N of M the same as the eye's previous)`, with ` -- NOT
  MOVING ...` or ` -- kept on one side of 0 on x / y / x and y ...` from `JitterProblem`, at least 8 evaluates); runs not
  used adds `flat frames`, `AER eye not recognised`; then `evaluates two-view N, AER N; two-view <-> AER switches N`, in
  AER `| AER motion: the camera's only ('AER: TAA ignores motion vectors' on) | the objects' vectors per eye (...) | the
  objects' vectors against the OTHER eye's previous frame`, and a `| jitter: ...` hint naming the row that decides it.
- (2026-12-18, DLSS in AER) `DLSS: two-view -> AER (eye N's run first, render WxH -> WxH) -- both eyes' DLSS histories
  reset at their next evaluate; ...` (200 a session); `DLSS: eye N's first two-view | AER TAA run -- ...` once per eye and
  mode; `DLSS render scale: two-view -> AER -- v worked out again once both eyes have evaluated in AER ...` (DLSS modes,
  100 a session).
- Lever: `DLSS render scale: <mode> -- v X[ (NO v fits every eye's range: the eye's size, DLAA's quality value)]: eye 0
  FWxFH -> wxh (NGX's optimal wxh, range wxh .. wxh[ -- NOT given]); eye 1 ...[; aimed N px over NGX's optimal size (runs
  refused before)]` (once per change of mode or either eye's output size) / `DLSS render scale: <mode> -- NGX's optimal
  settings not given for eye k's WxH (...): the standard v` / `writing v ... (S: min max dynamic; X: AA mode, scale; c
  now)` / `DLSS render scale: N runs refused as outside NGX's range at v X -- the retry works v out again, aimed N px over
  NGX's optimal size` (at a "DLSS not evaluating both eyes" stop with refusals since v was written) / `stopped (why) --
  ... back | NOT back yet` / `put back after the stop` / `not written -- why`; every 10 s in a DLSS mode `DLSS render
  scale (10 s): asked v, got c min .. max`.
- (2026-12-18, "Fix both now") v from NGX's optimal size on BOTH axes of BOTH eyes (`LeverValue`): the engine's render size
  is floor(c x FullResSize) per axis (log: Quality 0.666732 -> 2560x2416, Performance 0.500065 -> 1920x1812), so v =
  (px + 0.25) / full per axis (`ScaleFor`), raised until every axis of every eye floors to at least NGX's minimum; 1.0 if
  no v fits. The old width-only v floored 3625 rows to 1812 < NGX's minimum 1813: Performance was refused (44 runs), the
  lever stopped and the features were remade native under the Performance label. Now (3840x3625 per eye) Quality 0.666828
  -> 2560x2417, Balanced 0.580207 -> 2227x2103, Performance 0.500207 -> 1920x1813 (NGX's optimal sizes). A refusal stop
  (`g_outOfRangeAll`, never reset by the 10 s line) drops the cached v and lifts the target 1 px per axis (at most 4; back
  to 0 at a mode change). Untested in game.

### Settings
- settings.cpp, Rendering after `SsbcFix`: `Dlss` "DLSS / DLAA" (Choice, note `gDlssNote`), `DlssPreset` "DLSS model
  preset" (DLSS's default / J / K / L / M), `DlssJitterSign` "DLSS jitter sign" (Negated (expected) / As the game's / X
  negated only / Y negated only). default_settings.h: Dlss=0, DlssPreset=0, DlssJitterSign=0. Names append-only.
- Off: nothing initialised, nothing recorded; every hook's added work is a check of `dlss::Wanted()` or `InOwnWork()`
  (plus the list-boundary calls, which return at once with nothing pending).

### Not in this build
- (AER was here until the later 2026-12-18 build: see DLSS in AER below. Both of its inputs now exist -- camera-only
  motion through B1, same-eye t14 through "AER: motion vectors per eye" -- and the jitter stays the user's rows'.)
- A texture mip LOD bias at c < 1 (guide s3.5; a CreateSamplerState hook). Skipping the game's TAA draw (its GPU time; the
  draw would have to stay as a per-frame fallback, with the reset +0x19C set when switching back). GPU timing. Splitting
  lists (case 3).

### Live: the first test (bpvr.log 2026-12-18 16:05-16:15; noted 2026-12-18, later)
- Two-view, each eye 3840x3625 (render scale 2.0, row trim). NGX started 4 times (snippet 310.9.16 from the game folder,
  arch 0x190 = Ada; NGXCore from the driver store after harmless error-126 lookups); "DLSS's default" resolved to preset K
  for DLAA / Quality / Balanced, M for Performance.
- **Case 2 everywhere:** every eye's TAA run on a deferred context with its inputs made by earlier lists ("evaluated
  before its list runs, its copy draw puts it in"); immediate / after / not usable 0 in all 44 10 s lines, 0 failed,
  every skip counter 0 (Performance's refusals apart); evaluates per eye = half the TAA binds (e.g. 416 / 416). Formats
  colour 24, motion 34, depth 41, output 24; clipZToViewZ -3.33333e-07 -0.01 -1 0 (depth inverted, near = 1); flags 0xA.
- **Lever:** S and X recognised (S min 0.667 max 0.667 dynamic 0; X AA mode 2, scale 1), "asked 0.6667, got c 0.6667 ..
  0.6667", both stops gave record 6 and the scale back (TAA settings ratio 1 again). Quality 2560x2416, Balanced 2227x2102
  (one row under NGX's optimal: accepted). **Performance rounding:** v 0.5001 floored 3625 rows to 1812 < NGX's minimum
  1813: 44 + 46 runs refused, the lever stopped ("DLSS not evaluating both eyes"), features remade native (quality value
  5) -- ~1 s of the game's TAA upscale from 1920x1812, then ~9.7 s of DLAA under the Performance label. Fixed: the
  "Fix both now" note under Log lines.
- **Cost per mode** (5 s frame-timing lines in neighbouring windows; GPU bound): Off 40.1-40.5 fps (24.7-24.9 ms), DLAA
  32.6-33.5 fps (29.9-30.7 ms: ~+5.7 ms for both eyes, near the ~2 ms an eye estimated below), Quality 41.3-42.0 fps
  (23.8-24.2 ms: about break-even), Balanced 43.1-44.7 fps (22.4-23.2 ms); AER without DLSS 63.4-64.4 fps. VRAM: NGX + two
  native features + the mod's textures ~1.35 GB (peak 12,423 of 23,370 MB); NGX's network buffer 67 MiB a feature.
- **Hitches (not changed):** NGX Init on the Present thread ~1.5 s ("no two-view frame for 1484 ms"; hidden from "frame
  timing ... max", which drops intervals >= 1000 ms), Shutdown ~0.5 s (520-576 ms max). A feature ~40-70 ms; a DLSS mode
  makes two per eye (native while the lever starts from c = 1, then reduced); the flat back menu (3840x2160, DLAA on slot 0)
  remakes eye 0's at each open and close.
- **No jitter all session:** `TwoViewJitter` = 2 (Off, left from the 11:05 session): 38 lines "jitter off in both views",
  SubPixelJitter 0. DLAA / DLSS got no sub-pixel offsets (nothing for the reduced modes to rebuild from) and
  `DlssJitterSign` is untested. ("N runs took the TAA's SubPixelJitter" counts fallbacks, not jitter.)
- **AER:** 0 evaluates ("AER: not yet", `Wanted()` needs !g_aer): the AER picture was the game's TAA. One run at the
  switch: the first AER frame (3840x4320) went through DLAA before the Present that sets `g_aer` (a 3840x4320 feature on
  slot 0, eye 0 275 evaluates to eye 1's 274). Not changed then; the later 2026-12-18 build classifies each run at record
  time (DLSS in AER below), and the 22:26:40 log shows the same slip (eye 0's 3840x4320 DLAA feature made at the switch).
- **The TAA history row under DLSS:** CopyPS draws DLSS's image over the TAA's output, so "TAA history in motion" changes
  nothing visible while DLSS evaluates. Every Off window had 4x history, jitter off and VRS off (as at the end of the 11:05
  session): "no shimmer without 4x" is untested.
- First stereo start: ~7 s of 0 runs, every counter 0 (`taa::CurrentRunJitter` false until the TAA object was hooked,
  "12.8 GB scanned in 7078 ms"; `AfterTaaDraw` counts nothing then). NGX's log: the bpvr.log copy stops at its 400-line cap
  (16:09:48) and bpvr_ngx\ is rewritten at each start; from Quality (16:14:30) NGX logs "Erasing cache helper" for two
  resources ~28 a second (one continuing in DLAA after), none in the earlier DLAA window -- cause unknown.
- Answered below: the case (2), the depth direction (inverted), NGX's range at the eye's size (1920x1813 .. 3840x3625),
  the lever holding c = v, the cost. Still open: the jitter sign, ghosting on the hands / gun / NPCs, Performance at
  1920x1813.

### Open (live)
- The case counts: which layout the game's TAA lists have (1, 2 or 3). Mostly 3 = DLSS never shows: then a different
  boundary is needed.
- The depth direction and clipZToViewZ in the first-record line; in flat a shadow pass's cb_g_Pass upload could pass the
  plausibility test.
- The jitter sign (a still image must not shake). Whether anything after the TAA reads RT0's alpha (kept anyway).
- NGX's render-size range at the eye's size (the `render-size range` lines); SwapDeviceContextState mid-frame on the game's
  immediate context (documented, untested here).
- The lever live: the "writing v" line's S / X values (record 6's data values were never read), c = v held, every pass at
  c < 1 with 3840x3626 eyes (Performance's 0.5 is below the consoles' lowest record, 0.6111); Hi-Z ClusterCulling at c < 1;
  of the mod's own passes before the TAA only VRS was changed (the lever research also named nvgcut, aerconst, scopeview
  and culltrace; most mod code works from viewports or after the TAA). c also drives terrain VT feedback, sun-tile counts,
  the exposure histogram and LOD metrics.
- Cost: the guide's J / K figure (1.06 ms at 3840x2160 output on an RTX 4090) suggests ~2 ms per eye at 3840x3626, two-view
  ~37 -> ~32 fps for DLAA; only the DLSS modes can gain frame rate. VRAM: two features at the eye's size plus ~0.4 GB of
  the mod's textures.
- Licence: the NVIDIA RTX SDKs license asks for attribution with NVIDIA's marks; the README carries the line. The
  headers and `nvsdk_ngx_s.lib` are in git, the runtime DLL, the debug library and the guide are git-ignored.

### DLSS in AER (2026-12-18, later; built, untested)

User: "AER ignores motion vectors and same eyes seem to have the same effect on TAA, but no effect on the hands and gun
ghosting ... Can we get dlaa working in AER?" Basis: the DLSS spec and mapping above, the 22:21-22:54 log, then a review
and fix pass. Only a syntax check (`cl /Zs` of dlss.cpp, taa.cpp, aerconst.cpp, hudeye.cpp, vrs.cpp, stereo.cpp); not run
in game. No new hooks, game calls or game-memory fields: the lever's same heap fields, now also written in AER.

- **What AER gives DLSS:** ONE view (the main view) per frame, alternating eyes, at the eye's whole half (3840x4320, never
  row-trimmed) with the eye's exact frustum. taa.cpp Hook3 takes each TAA run's eye from the scene renderer's pose copy
  (`EyeOfFrame`; fallback `g_altEye`) and patches the view's previous blocks (+0x8B0, +0x900; +0x5F0 when the view already
  holds the next frame) to THAT eye's previous render for the run, so the cb5 constants built inside the run
  (ReprojectionMatrix) are same-eye, and `CurrentRunJitter`'s jitter is the eye's own frame's. Hook3 now hands its decision
  on in `RunJitter` (`aer`, `eye`, `eyeDetected`, `ownPrev`; see the TAA section's diagnostics).
- **Run classification, at record time** (`AfterTaaDraw`, in this order; each counted in the 10 s line):
  1. **Flat frames** -- no live stereo frame update (`stereo::ViewFrustum(0)` false: menus, the title, loading screens; the
     stereo teardown clears it at once): no record, the game's TAA image, the features untouched ("flat frames").
  2. **AER** (`RunJitter::aer`): slot = the run's eye (0 left, 1 right). An eye that came only from the frame callback's
     fallback (`!eyeDetected`) isn't trusted -- one eye's image must never go into the other eye's history -- and the run
     keeps the game's TAA ("AER eye not recognised").
  3. **Two-view**: slot = `SlotOf(view)`, the pair `OnPresent` stores only while two-view is live (main = 0, second = 1);
     otherwise "other views" (a flat or AER -> two-view teardown frame's run recorded after the next frame update: the
     frame update -> Present lag of one; seen live as "view already on the next frame in 1" at 22:33:11 and 22:35:21).
  The mode comes from the run itself, never from a Present-time flag: the first AER frame after a switch is no longer
  evaluated as two-view (the 16:05 slip above, and 22:26:40.293's eye 0 3840x4320 DLAA feature).
- **Slots = eyes in both modes:** each keeps its own feature, output texture, motion / depth textures and history; in AER
  each is evaluated on its own eye's frames, every other Present. `Record::aer` / `ownPrev` go with the record.
- **Two-view <-> AER switch** (`Ngx::kind`: -1 none since NGX started, 0 two-view, 1 AER; compared at each evaluate;
  `ShutdownLocked` sets -1): both eyes' `Slot::switched` (InReset at their next evaluate), `g_switches`, the `DLSS:
  two-view -> AER ...` line. A feature is remade only where its size no longer fits (`EnsureFeature`): AER's 3840x4320
  against two-view's trimmed 3840x3625 remakes both at each switch (~40-70 ms each).
- **Resets** (InReset; `resetWhy` 0-3): a new feature or a switch; the TAA's own (MinLive 1 / 1); a gap since the eye's
  last evaluate of more than 3 Presents in AER (`kGapPresents`: a skipped AER frame or more) / more than 2 in two-view
  (`kGapPresentsTwoView`, as before: a gap of 3 there is two of the eye's frames left to the game's TAA while the next
  run's motion covers one frame); an AER run without `ownPrev` (no previous render of its own eye yet: its cb5 reprojects
  against the other eye's frame).
- **Jitter:** the run's rendered jitter, converted and signed exactly as in two-view (`DlssJitterSign`). `g_jit` per eye
  (under `g_ngxMutex`): the x / y range in render px and how many evaluates repeated the eye's previous jitter.
  `JitterProblem` (at least 8 evaluates): 1 the eye's jitter never moves, 2 x or y stays on one side of 0. Live (22:26:40,
  `AerJitterPattern` 4 = Halton 32, the user's built-in default): "the left eye got odd indices (even 0, odd 16), the right
  eye even (even 16, odd 0)", and 22:26:42's AA jitter alternates x >= 0 / x < 0 frame by frame -- each eye samples one
  half of every pixel sideways. Flagged in the line and the note, the hint names "AER: jitter pattern" 7 / 8 ("8 samples"
  / "16 samples"); nothing is written for DLSS (the jitter rows stay the user's). Two-view's `TwoViewJitter` = 2 (Off) is
  the "no jitter" case.
- **Motion:** MotionCS unchanged, from the run's cb5 and t14. B1 ("AER: TAA ignores motion vectors") zeroes cb5
  MaxViewDepthParams.x before DLSS copies the constants, so every pixel takes the sky path: the camera's motion only (kept
  on purpose: B1 stays the A/B for DLSS too) -- the hands and gun then ghost under DLSS as under the game's TAA. B1 off with
  "AER: motion vectors per eye" (aerconst.cpp): t14 against the same eye's previous camera. Neither: the objects' vectors
  against the OTHER eye's previous frame. The 10 s line reads the settings (never writes them) and says which.
- **Render-scale lever:** also in AER (above: one c for both eyes, the switch wait).
- **Note** (`WriteNote(..., where, warn)`): `<mode> (two-view | AER | two-view, AER): L / R evaluates per eye in 10 s[, c
  x]`; with a warning the shorter `<mode><where>: L / R per eye[, c x]; <warn>` -- in priority `camera motion only: 'AER:
  TAA ignores motion vectors' on` (AER evaluates with B1 on), `no jitter: 'TAA jitter (two views)' is Off` / `no jitter (an
  eye's offset never moves)`, `half-pixel jitter per eye: 'AER: jitter pattern' 7/8`. No evaluates: `waiting for stereo
  gameplay (menus keep the game's TAA)`. "AER: not yet" is gone.
- **The 22:21-22:54 log (the build before this one):** two-view DLAA / Quality / Balanced / Performance all case 2, 0
  failed; Performance at 1920x1813 for both eyes (v 0.5002, "render size outside DLSS's range 0", no refusals: the "Fix
  both now" change works). "TAA jitter (two views)" Off for most of it, including the jitter-sign changes at
  22:25:57-22:26:14, so the sign is still untested. AER 22:26:40-22:33:02 and 22:33:11-22:35:11 with DLAA picked: 0
  evaluates ("AER: not yet"); "TAA jitter check (10 s, AER)" equal 581-601 of as many (the eye's rendered jitter =
  SubPixelJitter in every AER run).
- **Open (live):** the case counts in AER (expected 2, as two-view); each eye's jitter range and the flags; the resets per
  reason (switch, gap, no own previous: Hook3's own "TAA alternating eye" lines already show "own previous frame given in
  104, none yet in 0"); the hands and gun with B1 off and per-eye vectors; the lever at 3840x4320 (Performance 1920x2160
  expected) and the switch wait; the switch hitch (two feature remakes).
- Files: taa.h (`RunJitter` fields), taa.cpp (Hook3 fills them), dlss.cpp / dlss.h, settings.h (the `kDlss` comment),
  aerconst.cpp (the `TaaUpload` comment).

### Files
- New: dlss.cpp / dlss.h, shaders/dlss.hlsl, shaders/build_dlss.cmd, shaders/dlss_mv_cs.h, dlss_copy_vs.h, dlss_copy_ps.h
  (fxc), third_party/dlss (SDK 310.9.16). Changed: hudeye.cpp, culltrace.cpp, rendersize.cpp, readback.cpp, suntiles.cpp,
  nvg.cpp, aerconst.cpp, hooks.cpp, vrs.cpp, settings.h / .cpp, default_settings.h, build.ps1 (dlss.cpp, advapi32.lib,
  nvsdk_ngx_s.lib, nvngx_dlss.dll copied to build\ when present), install.ps1 (nvngx_dlss.dll in and out), .gitignore.
- Built with build.ps1 (no warnings or errors): dxgi.dll 2,990,592 bytes, imports d3d11, USER32, GDI32, KERNEL32 and
  ADVAPI32 only; nvngx_dlss.dll 58,956,912 bytes in src\dll\build. Not deployed.

## AER same-eye motion vectors (2026-12-18)

Built, not deployed, untested in game. User, after "AER: TAA ignores motion vectors" made AER look like two-view: "the hands
and gun are a bit shimmery ... like they aren't always there" -- "Fix them next". Basis: the design (three readers -- the
G-buffer velocity with a forge shader extraction, the consumers of the previous camera, the mod's upload path -- and a
skeptical designer's verdict with corrections; steps 1-9, diagnostics A-E), two implementers (the patch; diagnostics C / D),
a review and fix pass. Setting `AerMotionPerEye` (Off / Same eye / Same eye, characters follow the player), Off by default
in this test build. This is phase C of "AER image path and temporal effects" (not built there).

### Engine facts: the velocity (shader scans)
- **Target:** the G-buffer's RT5 (SV_Target5: o5.xy, o5.zw = 0), most likely R16G16_FLOAT (34; diagnostic C logs it); the
  TAA reads it as t14 (object input[3] +0xA8; diagnostic C checks it is the same texture). Grass: `movc o5, cb7[5].y`
  (cb_g_ModelDesc MotionVectorsEnabled @84).
- **Encoding** (every material PS that writes o5; scratchpad thermal_asm\10156_C3FEE2AB60D5.asm 339-348): o5.xy = (prevNDC -
  curNDC) x (1, -1) = 2 x (prevUV - curUV). The current half is the pixel itself (SV_Position x m_VPosToUV @976 x cb_g_Frame
  m_DynamicResolutionRatio.y @1444): always the eye being drawn. The previous half is the VS's previous clip x, y, w
  (usually TEXCOORD5). |v| <= 1e-5 -> (1e-5, 1e-5): every pixel of a velocity-writing (moving) material is non-zero, so the
  TAA always takes t14 there (characters, hands, gun), never its camera reprojection; static materials use variants without
  o5 (0). 8 of 214 live velocity PS copy a per-vertex velocity instead (`mov o5.xy, v5.xyxx`).
- **Forge extraction** (scratchpad forgevs: DataPC_dx11.forge, DataPC_TGT_WorldMap_dx11.forge,
  DataPC_GRN_GhostRoom_dx11.forge; type-3 blocks decoded with the game's oo2core_7_win64.dll): 10,512 unique VS, 7,011
  unique PS, names stripped; 68 of 100 live bpvr_thermal PS found among them by checksum.
- **Two vertex shader families, disjoint** (cb_g_Pass = cb2 in both):
  - GPU-driven (t19 instance records, 1,940 VS): current = (double position - @32 m_ViewTranslationPrecise) x @768
    m_ViewNoTranslationProj; previous = the previous record (t19 record+5..+9) and bone palette, minus @64
    m_PrevViewTranslationPrecise (doubles, cb2 rows 4-5), x @576 m_PrevViewNoTranslationProj (rows 36, 37, 39). Every
    character VS (the 2,138 readers of m_CharacterExtendedNearClipDistance @1296 are all t19; 688 write velocity); the optic
    reticle mesh is drawn through t19, so the gun very likely too (not proven).
  - Per-draw (cb_g_CInstance at cb4, 364 VS): current m_WorldViewProj @0; previous = previous bones (t8) x
    m_PrevFrameObjectMatrix @128 (cb4 rows 8-11; 56 use the current m_World) x @512 m_PrevFrameViewProj (rows 32, 33, 35).
    m_PrevWorldViewProj @192 is read by no shader (0 of the 10,512 forge VS, none in the container).
  - Engine container (analysis\shaders_all, 2,423 shaders): 148 VS read previous rows -- 26 velocity writers through @512
    (GPU grass x16, PropsImposter*Wind x8, Wire x2) and 120 water VS (@576 / @848 / @1232 into a TEXCOORD2 none of the 129
    water PS uses; water writes 4 targets). @1232 m_PrevProjectorPosition addresses the previous water simulation textures.
  - No other stage reads them: no engine PS / CS / HS / DS / GS, none of the 600 live material PS, none of the 7,011 forge PS
    (cb2 rows 4, 5, 32-39, 53, 77; cb4 rows 8-15).
- **Nothing that reprojects an old texture reads cb_g_Pass's previous camera:** each has its own constants, built on the CPU
  from the view's previous blocks -- TAA ReprojectionMatrix (cb5 @0), SSR temporal cb_g_SSLR @64 / @128, water reflections
  cb_g_SSPIRCommon @0, bent-normal AO cb_BentNormal @0 / @64, screen-space shadows @64, god rays m_mHistoryXform, occlusion
  DepthReproject cb_g_Reproject @256, motion blur @0, GRAA @0; fog, clouds and GI have none. So rewriting EVERY main-view
  upload in AER changes only motion-vector maths: no pass to tell apart, no upload to split, and the view's +0x8B0 / +0x900
  blocks those constants come from stay the game's (the old whole-frame override of those broke occlusion).
- **The velocity texture's readers:** TAA t14 (per-eye history in the mod: wants same-eye vectors); SSBN t2 (moves its one
  shared history by it: "AER: bent-normal history off" with the row); MotionBlur t3 (would blur over two frames); SSLR
  temporal t5, HDRLighting / HDRDisplay t7, PhysicSplash t1 (non-zero tests only: unaffected).

### Engine facts: the pass constants (analysis\mv_passconsts.txt, mv_projconsts.txt, mv_frameconsts.txt)
- Builder `GRB.exe+6EA580` (FUN_7ff617baa580; cb @0 = block+0x810): @512 (block+0xA10) = the previous view (view+0x8B0,
  FUN_7ff617bff420) x the previous projection view+0x900, re-jittered in place by `GRB.exe+605280` with the CURRENT jitter
  when param_4 is set; @576 (block+0xA50) the same with the translation zeroed; @64 (block+0x850) = view+0xA00..+0xA18
  doubles; @848 (block+0xB60) = floats of them. @640 / @704 / @768 by `GRB.exe+6E2290` from view+0x460 (jittered) or
  +0x790; @32 / @832 by `GRB.exe+6E14C0` (view+0xE0.. doubles; @32.w / @844.w = the constant at `GRB.exe+45381F8` only when
  block+0x44 == 3 or (block+0x68 & 0x40), else 0).
- End-of-frame copy `GRB.exe+618680`: view+0xA00..+0xA1F = view+0xE0..+0xFF masked by `GRB.exe+4570A20` (x / y / z kept, .w
  zeroed); +0x900 = the frame's +0x790. So @64.xyz(n) = @32.xyz(n-1) bit for bit (expected; diagnostic A measures it),
  @848.xyz = @832.xyz(n-1), and @512 / @576(n) = @704 / @768(n-1) apart from the jitter terms (live: fully equal with the
  jitter off, two-view 11:10:56-11:13:56).
- **In AER frame n-1 is the other eye's:** every vector carries the eye-to-eye parallax (and the other eye's off-centre).
  The mod's per-eye TAA history then follows wrong vectors; B1 (`AerTaaNoMotion`, MaxViewDepthParams.x = 0) hides that by
  ignoring t14, and the hands and gun, which move with the head, are left with the camera reprojection: the shimmer.
- @640 m_ProjMatrix register r = (proj+0x20[r], +0x30[r], +0x40[r], (float) proj+0x00[r]): the jitter and the off-centre
  sit only in @648 (P[2][0]) and @664 (P[2][1]); register 3 = (0, 0, p, 0), p = @696. Hence the shear: register 0 += (dj0 /
  p) x register 3, register 1 += (dj1 / p) x register 3.
- Live: ~58 main-view cb_g_Pass uploads a frame in AER (36-39k of 44-46k a 10 s), ~59 per view in two-view; one upload per
  view-frame has a different @704 even with the jitter off (another pass kind, not an unjittered variant). The buffers are
  1312 B, DEFAULT usage, no CPU access (culltrace): they arrive through UpdateSubresource, whose source suntiles.cpp's
  UpdateDetour copies and hands on (a deferred UpdateSubresource copies its data at record time).

### The patch (aerconst.cpp "AER: MOTION VECTORS PER EYE"; settings::kAerMotionPerEye)
- **Where:** `PassUpload` (a mutable pointer now; returns 1 patched, 2 a main view not patched, 3 not a main-view upload),
  after the ring match (@0 within 1 mm of a NoteViews entry), `dlss::NotePassConstants` and the sample (`SamplePass`: the
  game's own values), and only while stereo runs in the ring entry's mode (flat can't match entries left from stereo).
  `MvUpload` under the existing `g_mutex`. No game memory is read on the recording threads, and the eye is the ring
  entry's (never the "current" eye: the workers record behind the game thread).
- **Store** `g_mv[2]` ([eye] in AER, [view] in two-view; cleared at a mode change, a stereo start and an AER switch): up to 8
  frames each (2026-12-18: was 4 -- every frame update takes two, its main frame and the odd upload's frame; each frame
  also keeps its first upload's @0 and its upload count), by content -- the @32.xyz bits; @384
  m_ViewToWorld only tells frame updates apart (the same @32 and seq with another @384 joins the frame: "view-to-world
  changes within a frame"); the oldest by (seq, insertion order) evicted. Per frame up to 4 pass kinds: @640 without @648 /
  @664 plus the jitter-free registers 2-3 of @704 / @768, each with its first upload's @640 / @704 / @768 and a count.
- **Source kind** (whose @768 the game's previous matrices come from: the builder takes view+0x900, the previous MAIN
  projection, whatever the upload's kind): learnt from the game (`MvLearn`) -- the kind of the frame the game's @64 names
  whose @768, sheared, gives the game's @576 (`ModelFits`). AER: each eye's on the other eye's uploads; two-view: the same
  view's. Each eye keeps its own key (in the exact projection modes the eyes' projections can differ bit for bit), resolved
  as the write resolves it (`MvFindKind`: the key, the most uploads). Learnt at once when the frame has no kind with the
  key (first use, or the projection changed: an ADS zoom); when it has one but that kind doesn't fit while another does,
  changed only after `kMvMisfits` = 8 such uploads in a row (review: the first version re-pointed it at every upload that
  fit another kind, so the check and the other eye's write could take different kinds within a frame).
- **The odd upload (2026-12-18, "Fix both now"; session 16:05-16:15):** one main-view upload per eye / view and frame update
  has another @32 (>= 0.5 m from the eye in AER) and another pass kind -- a frame of its own, newer than the update's main
  frame. S (then the newest older frame) landed on it: AER stale 37443 of 37443 (would patch 0); two-view diagnostic A
  predicted only that upload, from its own frame update (a = 0). The game's side fit the model throughout.
- **Values:** S = the same eye's previous MAIN frame (`MvPrevious`, expected seq-2 in AER, seq-1 in two-view): the newest
  older frame that HAS the eye's source kind; never one of the upload's own frame update (the same seq and the same @0 bit
  for bit), and for an upload without the source kind (the odd one) nothing of its seq; the newest seq, within it the
  newest (insertion order) of the frames with at least half the seq's most source-kind uploads (review: "the most uploads"
  could take an update two back after a head-still relabel put two main frames in one seq). nullptr ("none") until the
  eye's source kind is known. k = S's source kind, dj = this upload's @648 / @664 minus k's:
  - @64.xyz (64-87) = S's @32.xyz (.w at 88 kept: 0); @848.xyz (848-859) = S's @832.xyz (.w at 860 kept);
  - @576 = Shear(k's @768), @512 = Shear(k's @704), in double, rounded once. This upload's own jitter (the one its
    SV_Position is rasterised with, the current half of every vector) cancels by construction, and so does the eye's
    off-centre (both sides are eye E); an unjittered upload gets an unjittered previous matrix, as in the builder;
  - untouched: @0, @32, @640, @704, @768, @844, @860, @1232, @1296.
- **Value 2, "characters follow the player":** @64.xyz = S's @32 + the player's step from S's frame update to the last one
  (`MvPlayerStep(S.seq, cur.seq - 1)`: entity +0x20 doubles, read in `NoteViews` on the game thread into each ring entry;
  only under 0.5 m), @848.xyz = that as floats; @512 / @576 as value 1. Only the GPU-driven family reads @64 (@848 feeds
  only water), so the characters' translation is right for the player's body, hands and (probably) gun while walking or
  strafing; grass, wires and per-draw props stay exact for the world; NPCs get their motion relative to the player. Stick
  yaw is not compensated.
- **Checks per upload** (AER; the first failure counted by its reason, nothing written then):
  - (a) attribution: the game's @64.xyz bit-equals an @32.xyz of the OTHER eye's stored frames (fo). If it equals one of the
    same eye's: "already the same eye" (the pair reset repeated an eye -- the game's values are right); neither: counted,
    one example a 10 s window;
  - (b) model: the game's @576 = the other eye's source kind's @768 in fo + k x register 3 in registers 0-1 (residual <=
    1e-6 of the register's largest term, |k| <= 0.01), registers 2-3 within 2 ulp;
  - (c) S exists ("none"), is under 100 ms old and |@32 - S's @32| < 0.5 m ("stale"), has the source kind ("kind"), the same
    frustum (|dj| <= 0.01, @640 register 3 = (0, 0, p, 0) with S's p: "frustum"), a forward direction (register 3 of @768)
    within 30 deg ("angle"); then (b) ("model").
- **Written** only in AER with the row on and "TAA history per eye" on (same-eye vectors are wrong with a shared history);
  else the values are computed and counted ("would patch"). Two-view and flat: nothing written, ever (bit-identical).
- **After-check:** what the GPU gets (read back from the upload when written): @64 = S's @32 bit-exact; @576 registers 2-3
  = k's @768 bitwise; registers 0-1 against the exact double shear in ulps; a probe point 0.5 m ahead of the eye (along
  @768 register 3) through the game's (@576, @64) and the patched pair, in the TAA's pixels (FullResSize / 2 per NDC unit,
  `g_taaVals`: "-" until a TAA run in a stereo view) = the shift removed.
- **The remaining error:** each object's own previous transform (t19 record+5..+9 and the previous bone palette; cb4 @128,
  t8) is presumably the last frame's (n-1, the other eye's), while the camera now comes from n-2: one frame of the object's
  own world motion stays. Head still or head only: about exact. Jogging (~3.5 m/s at 62 fps): ~56 mm a frame on the gun and
  hands, the order of the 63 mm IPD error removed; more when sprinting. Value 2 covers the translation for characters.

### Diagnostics (read only; all in this build)
- **The proof line** (aerconst.cpp OnPresent, every 10 s with AER uploads; Event for 30 lines, then Detail, 1000):
  `MV per eye (10 s, AER, how): main-view pass constants N; the game's previous = the other eye's last frame (@64
  bit-exact) A, already the same eye B, neither C; same-eye frame found D (seq-2 E, older F), none G (no source kind yet
  G0), stale H (age >= 100 ms h1, distance >= 0.5 m h2, both h3, other h4; not the source kind h5), kind /
  frustum / angle / model rejects I / J / K / L; patched | would patch P (P / N %)[; n passed the checks]; after: @64 = the
  same eye's @32[ + the player's step] bit-exact a, @576 registers 2-3 = the same eye's last @768 bitwise b with the
  recovered shear = this frame's jitter step (max err x ulp); shift removed at 0.5 m ahead avg / max px; player moved avg /
  max mm per frame[; the player's step added in u, not known in v]; source kind learnt: eye L yes|no, eye R yes|no (learnt
  / changed, uploads with more kinds fitting, fitting only another kind than the source); kinds in the last full frame (* =
  source): L n (uploads ...), R ... (uploads beyond 4 kinds, view-to-world changes within a frame); @844.w {..}, @860.w
  {..}[; neither, e.g. ...]`. how = "off: would patch", "Same eye", "Same eye + player", or either with ", 'TAA history per
  eye' off: would patch". Pass (diagnostic B: AER, row Off, B1 off; head still, turning, walking): A / N >= 99%, D / N >=
  99% with E dominant, L ~ 0, "fitting only another kind" small; head still: the shift about the eye-to-eye parallax (tens
  to 100+ px). The longest line is ~1.9k characters of log.cpp's 2048 (vsnprintf cuts the tail: the "neither" example).
  (2026-12-18, after the odd-upload fix) Expected: P / N ~ 98%; H ~ one upload per eye-frame, h5 = H, all by distance (h2):
  the odd uploads, still gated (nothing new excludes them). The "neither" example's "this eye's last" is S, or before the
  eye's source kind is known its newest older frame of any kind, tagged "(any kind: no source kind yet)".
- **The frames line** (2026-12-18; AER and two-view, every 10 s with any; Event for 30 lines, then Detail, 1000): `MV
  frames (10 s, AER | two-view): S = the same eye | view's previous main frame (...); for the source kind's uploads S's age
  min / avg / max ms, distance m[; the stale ones (H): age ..., distance ...]; frame updates finished: eye L | view 0 n,
  eye R | view 1 n; beside their main frame (another @32: the odd uploads) f frames in u updates, k uploads (per update, at
  most m in one), their @32 from the main frame's min / avg / max m[; e.g. <eye> seq s: n uploads, @640 x, y, z / ., p,
  jitter / off-centre terms @648 @664 (= | NOT the source kind's key; kinds); @32 - the main frame's @32 (x y z) = d m;
  |@32 - its @0| m (the main frame's m); |@0 - the main frame's @0| m]` (`MvCloseUpdate`: at the first upload of a new
  frame update, the one before is finished; its main frame = the most source-kind uploads, then the most uploads). Expected
  S age ~31 ms (AER, seq-2) / ~16 ms (two-view), distance centimetres; about one odd frame per update.
- `MV per eye (AER | two-view): eye L | eye R | view 0 | view 1's source kind learnt | CHANGED -- the game's previous
  matrices are its @768 sheared; its @640 x, y, z / ., p; f of the frame's n kinds fit (this one u uploads)` (24 a session).
- **Diagnostic A** (two-view, every 10 s, 60 a session; needs "TAA jitter (two views)" = The game's, else the line says
  so): `MV prediction (10 s, two-view): the source kind's uploads with the same view's last main frame N (another kind's
  o: @64 = that frame's @32 bit-exact o1, check b o2); @64.xyz = last @32.xyz bit-exact a,
  within 0.1 mm otherwise b; @848.xyz bit-exact c; the game's @576 = the source kind's @768 sheared (check b) in m;
  predicted (the source kind in that frame) p: @576 registers 2-3 max d ulp, registers 0-1 max x ulp of the register's
  largest term; @512 e / y ulp; probe error at 0.5 m max f (the pass figure); @640 register 3 = (0,0,p,0) in g; @652 / @668
  = 0 in h; kinds per frame ...; source kind learnt ...; @844.w values {..}, @860.w values {..}`. Registers 0-1 are
  cancelling sums (no head roll), so they are measured in ulps of the register's largest term (`MvRegUlp`, scaled as
  `ModelFits` is), registers 2-3 in their own (review). Pass: a / N >= 99% (only within 0.1 mm: gate (a) needs a
  tolerance), m ~ N, d <= 2, f < 0.01 px, g = N. (2026-12-18: N counts only the source kind's uploads, S = `MvPrevious`;
  the odd upload is o -- not comparable with N from before; the 16:05-16:15 session had a = 0 from S on the odd frame.)
- **The sample** (`pass constants`, 8 frames at each stereo start / AER switch and every 60 s): `PassRec` keeps @32; the
  line ends `@64 m_PrevViewTranslationPrecise = @32 of the last frame (seq-1[, the other eye]) bit-exact in a, of the one
  before (seq-2[, the same eye]) in b` -- the decisive eye check (CompareMatrix's "registers 0-1 only" can be the jitter
  or, in AER, the IPD: a pair shares its rotation; and its 1e-5 is ~3 cm at 3 km). Two-view too (seq-1 expected).
- **Diagnostic C, the velocity G-buffer's cb2** (rendersize.cpp, hudeye.cpp, suntiles.cpp, aerconst.cpp; only while
  `aerconst::MvDiagActive()` = AER stereo at the last Present -- otherwise one call per G-buffer bind and one relaxed load
  per draw):
  - suntiles.cpp `Dispatch` passes the destination (Unmap: the pending map's resource; UpdateSubresource: dst) to
    `aerconst::OnUpload(byteWidth, data, dst)`; a lock-free 1024-slot table keeps each cb_g_Pass buffer's last upload
    status (the address with the status in the top byte, 8 probes; written only in AER): `PassBufferStatus(buffer)` 0 never
    seen, 1 patched, 2 a main view not patched, 3 not a main-view upload (`kPass*`, aerconst.h).
  - At each 6-target G-buffer bind (`vrs::IsGBufferTargets`, count 6; both OMSetRenderTargets detours, after the DLSS
    guard): `VSGetConstantBuffers(2, 1)` (released at once) looked up. No VSSetConstantBuffers detour.
  - (Review) thread_local `t_mvGBuffer` (set at such a bind, cleared by the thread's next bind) and
    `rendersize::OnMvPassUpload(status)` from OnUpload: the uploads made while that thread's targets are the G-buffer. A
    pass that binds its targets first and uploads after reads "not main view" at the bind, and the last-writer table can't
    tell which thread's upload a deferred list carries. Assumes thread-affine deferred contexts; ClearState or a list change
    without a new bind keeps the flag.
  - RT5 (kept by address only): `velocity G-buffer: RT5 (the velocity target) is WxH, view format f, texture format t
    (expected 34, R16G16_FLOAT)` once a session; at the game's TAA draw (hudeye.cpp `DlssNoteDraw`: the thread-local TAA
    run test first, then `IsTaaDraw`), once per AER start, 20 a session: `velocity G-buffer: at the TAA draw (AER), t14 IS
    | is NOT the G-buffer's RT5 (its view format f; ...)` or `... t14 is empty`.
  - Every 10 s (Event for 30, then Detail, 1000): `velocity G-buffer cb2 (10 s): N checks at the bind; carried a main-view
    upload P (patched Q), not main view O, never uploaded through the hooks X; nothing bound at cb2 Y; pass constants
    uploaded while that thread's targets were the G-buffer: main view M (patched R), not main view S`. Pass: main view
    (either figure) >= 99% and X = 0 (X > 0: uploads outside the hooked paths -- UpdateSubresource1, a copy from a ring,
    CopyResource -- go unpatched).
- **Diagnostic D, the runtime shader scan** (nvg.cpp `ScanPrevCamera`, dxbc.cpp `ReadsCbRows`): every VS (new
  `HookedCreateVertexShader`, device vtable slot 12, installed next to slot 18's CreateComputeShader hook; read only, the
  DLSS guard first; `previous-camera shader scan: CreateVertexShader watch on`), PS and CS the game makes, each bytecode
  once (checksum, size, stage): reads of cb2 rows {4, 5, 32-39, 53}; for a VS also whether a value from them reaches a
  TEXCOORD or SV_Position output (a forward per-component walk of the temp registers with branch joins -- best effort:
  outputs by register, no loop fixpoint, no break / continue / ret paths). A line every 30 s while the counts change (40 a
  session): `runtime shaders reading the previous camera (cb_g_Pass rows 4-5, 32-39, 53; 30 s): VS n of m made (t write a
  TEXCOORD from them, s SV_Position[: the first two] -- best effort), PS/CS k (expected 0; PS .. of .., CS .. of ..)[:
  first four by name or id and size]; cb2 indexed by a register, rows unknown: VS, PS, CS; bytecode not readable u`. Pass:
  k = 0. (2026-12-18, "Fix both now": the 16:05-16:15 session failed it on CS 522FF70E73B43AF4 15188 B and CS
  B89143F39F838C22 16324 B, whose cb2 can be any buffer.) Now a shader counts only when its RDEF names the buffer at b2
  `cb_g_Pass` (dxbc.cpp `CbNameAt`: RDEF resource bindings, 32-byte entries / 40 for 5.1; bounds-checked, __try; = the
  disassembler's reflection on all 2,423 container shaders: 977 cb_g_Pass, 3 cb_g_Matrix, 1,443 none at b2); the line:
  `runtime shaders reading the previous camera (cb_g_Pass rows 4-5, 32-39, 53, only where the shader's RDEF names cb2
  cb_g_Pass; 30 s): VS n of m made (...), PS/CS k + u with cb2 not named (expected 0 + 0; PS .. + .. of .., CS .. + .. of
  ..)[: first ...]; cb2 indexed by a register, rows unknown: VS, PS, CS; cb2 another constant buffer (not counted): VS, PS,
  CS[: first ... with "cb2 = name"]; cb2 not named (no RDEF, or none at b2; VS not counted): VS n (t a TEXCOORD from the
  rows, s SV_Position), PS, CS[: first ...: no RDEF | its RDEF has no constant buffer at b2, rows read | cb2 indexed];
  bytecode not readable u`. **Pass: k + u = 0 + 0** (review: u = PS / CS reading the rows with cb2 NOT named -- 481 of
  600 live material PS have no RDEF and the two CS are probably not container shaders, so a stripped reader must not pass
  by dropping out of k; u > 0 = save that bytecode for offline reading). The VS figures drop: the stripped material
  families land in "not named". Checked offline (a scratch build, not shipped): the forge's 10,512 VS -> 2,304 readers (exactly the disassembly's
  1,940 + 364), all into a TEXCOORD, none into SV_Position; its 7,011 PS -> 0; the container's 2,423 -> 148 VS (26 + 38 +
  84), no other stage; nothing unreadable. (Without the branch join -- writes inside a branch never clearing -- 464 VS
  falsely "wrote SV_Position from the previous camera".)
- Not built: **the velocity probe** (if C or D fails, or the hands still smear with A-C passing): a small box of RT5 under
  the hands copied to a staging texture through readback.cpp's own-Map path, the mean |v| in px with the row on and off --
  the only way to see the float-position path (Open, below).

### Dashboard
- settings.cpp, "Alternating eye (AER)", right after `AerTaaNoMotion`: `AerMotionPerEye` "AER: motion vectors per eye",
  Column::Technical, Kind::Choice 0-2 (`kAerMotionPerEyeNames`: Off / Same eye / Same eye, characters follow the player;
  append-only), note `gAerMvNote[96]`. default_settings.h `AerMotionPerEye=0` (this test build; once validated, 1 or 2 as
  the user's built-in default with `AerTaaNoMotion=0`). Code never writes it.
- The note (OnPresent, every frame): "the other eye's vectors (AER only)" (Off) / "needs 'TAA history per eye'" / "on; acts
  in AER only" / "hidden: 'TAA ignores motion vectors' is on" / "on; counted every 10 s" (before the first AER window ends)
  / "on: P of N passes / 10 s" / "on: nothing patched (see log)". B1's `gAerTaaNote` says "hides 'motion vectors per eye'
  -- turn off" when both are on (B1 zeroes MaxViewDepthParams.x: the TAA never reads t14 and the fix is invisible).
- With it: "AER: bent-normal history off" when the census shows SSBN running. "TAA history in motion" is independent.

### Live: the first session (bpvr.log 2026-12-18 16:05-16:15; noted 2026-12-18, later)
- In force: the row Off, B1 on (motion vectors ignored in 641 of 641 AER TAA runs), `TwoViewJitter` Off. AER only
  16:11:22.7-16:11:40.6 (one full 10 s line, two partial), player standing still (0.0 mm a frame), head moving. So
  nothing was written and the hands / gun weren't tested; DLSS didn't run in AER then either (it does since the later
  2026-12-18 build: DLSS / DLAA, DLSS in AER).
- **The game fits the model:** the AER sample `@64 = @32 of the last frame (seq-1, the other eye) bit-exact in 465` (465
  of 465); A = D = N = 37443 (100%, E 36802 = 98.3%); two-view check (b) 99.6-100% in every window and the sample's
  seq-1 bit-exact in every upload.
- **The mod's S was wrong (the odd upload, above):** stale 37443 of 37443, would patch 0; "older 641" = one upload per AER
  frame, finding S in its own frame update. Two-view diagnostic A: a = 0 in all 38 lines, @576 registers 2-3 off by
  1.1e6-2.06e9 ulp, the probe "-" (once 31544 px) -- its "predicted" set was only the odd upload (about 1 in 58, = the TAA
  runs a view). Fixed by the new S rule (Values, above) and the 8-frame store; the stale counts now say which test fired.
- **Diagnostic C passed:** at the bind 1923 main view (patched 0), not main view 0, never uploaded through the hooks 0
  (nothing bound 1282, two of five binds a frame); uploaded under the G-buffer 1031 main view of 1069; t14 IS RT5, RT5 34
  (R16G16_FLOAT) 3840x4320. A patch would reach the velocity shaders.
- **Diagnostic D failed k = 0** on two unnamed compute shaders (CS 522FF70E73B43AF4, CS B89143F39F838C22, made from
  16:06:33, before stereo), PS 0 of 4289; hence the RDEF check (above). VS: 1300 of 5916 read the rows, 1298 into a
  TEXCOORD, 2 into SV_Position (best effort; none offline).
- The source kind flipped for one frame in both views at 16:07:48 and 16:07:59 (near 0.01 -> 0.1 and back) and was
  relearnt at once; otherwise learnt once per stereo start. Check (b) loses 115-242 uploads in windows with a DLSS switch
  (two-view paused 0.5-1.5 s).

### Open (live)
- Diagnostic A's figures: @64 bit-exact (gate (a) rests on it), @576 within 2 ulp, the probe < 0.01 px, one source kind.
- Gate (b)'s tolerances (registers 2-3 within 2 ulp; registers 0-1 1e-6 relative, |k| <= 0.01): if the game's @576 differs
  more, the source kind is never learnt and nothing is patched ("source kind learnt: no", model / kind rejects, A's ulps).
- `kMvMisfits` = 8 is a guess (~57 main uploads a frame: one odd upload a frame never re-points the kind); frequent "source
  kind CHANGED" lines or a high "fitting only another kind" count -> revisit.
- The float-position path: the GPU-driven VS pick (double position - @64) or a float position stored in the instance rows
  by saturate(instance flag + @844.w), the previous one by the previous flag + @860.w (= (float) view+0xA18, probably 0
  after the 618680 mask). An object on the float path ignores @64; if its float translation is relative to the other eye's
  camera, an IPD-sized x error stays on it. The proof lines log the distinct @844.w / @860.w; only the velocity probe or the
  visual test settles the hands and gun.
- Whether the gun's own draws are the GPU-driven family (if per-draw, @512 still covers it); whether per-object previous
  data really is one frame old in AER (presumed); velocity written another way (the 8 live PS copying a per-vertex
  velocity) isn't covered -- diagnostic D flags VS writing a TEXCOORD from the rows.
- @512 can't be bit-exact (about 1 ulp on a world-space float matrix: ~0.25 mm at km coordinates); it feeds only the
  per-draw family, grass and wires.
- The ring keeps 12 entries: value 2 and "player moved" need S's and seq-1's entries still in it (normal AER pacing).
- With same-eye vectors: SSBN (history off with the row), motion blur over two frames. DLSS in AER (2026-12-18, later;
  the DLSS section) takes these vectors through t14 when B1 is off; with B1 on it gets the camera's motion only.

### Files
- Changed: aerconst.cpp / .h (`PassUpload`, the MV section, `SamplePass`, `NoteViews`' player, `OnUpload`'s dst and the
  status table, the 10 s lines and notes, `PassBufferStatus`, `MvDiagActive`), suntiles.cpp (`Dispatch` dst),
  rendersize.cpp / .h (diagnostic C), hudeye.cpp (`DlssNoteDraw`'s t14 check), nvg.cpp / .h (the CreateVertexShader hook,
  `ScanPrevCamera`, its line), dxbc.cpp / .h (`ReadsCbRows`), settings.h / .cpp, default_settings.h.
- Built with build.ps1 (no warnings or errors): dxgi.dll 3,025,408 bytes, imports d3d11, USER32, GDI32, KERNEL32 and
  ADVAPI32 only. Not deployed.

## Frame synthesis (2026-12-19; built, not deployed, untested)

User: "So motion smoothing doesn't say disabled, it says not supported. So I would first see if we can support motion
smoothing for steamvr, and if not then go ahead and create frame synthesis". Verdict: SteamVR's Motion Smoothing can't
be had on this setup, by the mod or by a setting, so the mod extrapolates its own frames. Basis: a design (readers on
vr_runtime.cpp's worker, the stamps, the hand-off slots, the AER pair texture, hudeye.cpp, dlss.hlsl MotionCS; SteamVR's
own logs, openvr.h and vrlink's settings), a build spec for milestones 0 (measurement) and 1 (camera warp) only, two
implementers (CORE: fs.*; PLUMBING: the call sites), then a review and fix pass. Settings `FrameSynthesis`,
`FsMaxAheadMs`, `FsRigDepthM`, `FsHudMask`, `FsAerAlignEyes`, `FsDebugView`, `ResubmitHeld`. No game code, game
address or game call is involved: d3d11 and OpenVR only, plus the existing `stereo::` / `taa::` getters.

### Facts: the headset path (2026-12-19)
- **Steam Link, not Quest Link.** `C:\Steam\logs\vrserver.txt`: "Driver 'vrlink' started activation of tracked device
  ... 'VRLINKHMDQUEST3'" and "Using existing HMD vrlink.VRLINKHMDQUEST3" in every session (09:08:57, 09:19:54,
  10:45:42); `vrcompositor.txt`: "Headset is using driver direct mode" (GPU named there: RTX 4090). The mod's line
  `SteamVR: headset driver "oculus", model "Oculus Quest3", 90 Hz; motion smoothing supported no, enabled no; app
  throttling supported yes` (bpvr.log 09:19:56.257): "oculus" is `Prop_TrackingSystemName_String`, which vrlink
  reports. Now also `Prop_RegisteredDeviceType_String` (openvr.h 467): "vrlink/..." Steam Link, "oculus/..." Meta's Link.
  The README's "oculus driver" (Known issues; the 2026-12-16 entry) and this file's 2026-12-16 "Oculus driver" note
  were the same mislabel: any ASW conclusion drawn from them is void.
- **"Not Supported" is the driver's answer.** `IVRCompositor::IsMotionSmoothingSupported` ("supported by the current
  hardware", openvr.h 3847-3853) has no setter. In driver direct mode SteamVR passes
  `VRCompositor_ReprojectionMotion_Enabled / _ForcedOn / _AppThrottled` (0x100 / 0x200 / 0x400) only "for drivers to
  optionally respond to" (openvr.h 2216-2219); IVRSettings `motionSmoothing` / `motionSmoothingOverride` /
  ForceInterleavedReprojectionOn only set those flags; `drivers\vrlink\resources\settings\default.vrsettings` (and its
  schema) has no motion smoothing key. SteamVR 2.19's per-app "Not Supported" is only the new label for this.
  vrcompositor.exe's own Motion Smoothing (NVIDIA optical flow / LiquidVR passes) runs only when the driver offers it;
  Valve documents it for Steam Frame.
- **Other connections swap in the headset maker's synthesis, not SteamVR's.** Quest Link: Meta's ASW (on by default,
  starts on missed frames, half rate). Virtual Desktop: SSW on the headset (the last two frames and poses, no depth, the
  PC at half rate; SteamVR's safe mode currently blocks VD's add-on, vrserver.txt:59). ALVR: none found. Both aim at
  45 fps at 90 Hz; two-view reaches 33-36. Unverified: whether ASW engages for SteamVR frames on the current Link
  runtime, ASW 2.0 depth through SteamVR, the exact half-rate behaviour at 72 Hz (Debug Tool 210 reportedly doesn't
  apply ASW settings against runtime 208).
- **Resubmit hides every late frame.** The worker submits the held slot on every WaitGetPoses pass (vr_runtime.cpp
  RunSession), so SteamVR counts 0 late and 0 reprojected frames: a late-frame-triggered synthesis (ASW Auto, SSW
  Automatic, Motion Smoothing) would never start, and a forced one would extrapolate between submits of the same image.
  `ResubmitHeld` (on = as before) is the A/B switch.
- **The two-view ~69 Hz lock** (bpvr.log 09:33-09:37, 90 Hz): two-view 33-36 fps, each image up exactly 2 compositor
  frames (the "held" bucket 2 in about 97% of samples), 1993-2134 presents / 30 s (66-71 Hz); AER 51-54 fps, 2650-2683
  presents / 30 s (~89 Hz), each pair 3 or 4 frames in turn. Cause unknown; the M0 frame-timings line is there to find
  it. Leading guess: GPU contention (two-view is GPU-bound, its real Present blocks about 3 ms). vrlink's
  `C:\Steam\logs\vrlink_aftm_*.csv`: present to predicted display about 44 ms (matches the 0x44 prediction flag).
- **Consequence:** head rotation is already corrected every headset frame (SteamVR / the Quest, from the submitted
  pose); what steps at the image rate is game-driven motion: stick turn (120 deg/s = 3.5 deg steps at 34 fps), walking,
  hands and gun, NPCs. Synthesis supplies only that. Two-view gets at most one made frame per image (~69 Hz) unless the
  lock is fixed; AER gets 2-3 per pair and an even cadence.

### Design (M1: camera warp)
- **Where:** vr_runtime.cpp's worker (RunSession), its own D3D11 device. Every stereo pass with a held image calls
  `fs::WorkerPass`. `Output` -> `SubmitHeld(compositor, own, image)` (only `tex.handle` differs: same bounds, same pose
  `stamp.head`, same flags) then `fs::AfterSubmit` (Flush). `Held` -> the held slot when the image is new or
  `ResubmitHeld` is on, else nothing.
- **Motion:** every view is B * H (H the raw headset rotation; B the game's part: stick yaw W, seat / vehicle, head-bone
  animation, body turn). B_r = R(eye 1's camAxes) * conj(H_r), the `g_handBasisB` identity (stereo.cpp). The warp
  holds B's motion and the eyes' centre's motion only, never H; the frame goes out with the record's own render pose, so
  the runtime still corrects H.
- **World layer:** backward gather: the rotation-only inverse (exact for any turn, no depth), then the translation's
  surface searched against a half-res nearest depth (Translate, Maths); bilinear over WORLD taps only, renormalised;
  under 0.1 px the source texel exactly (DLAA's sharpness on still areas).
- **Held (the source pixel, exact):** HUD (back-buffer alpha > 0.5/255 with `FsHudMask` 1); the optic (magnified: the
  eyepiece disc x 1.05; holographic: a circle around the dot only, the window's world warps); RIG (aux texel negative =
  wrote velocity, nearer than `FsRigDepthM`; at any depth when seated in a vehicle or in Third Person).
- **Holes:** a world sample whose taps are all held -> the farther of the first WORLD pixels along +- the motion (2 px
  steps, 32 each way); an occluded ray -> from its edge, the far side first: the first WORLD pixel deeper than 1.05 x
  the edge; none found -> the source pixel (unfilled). Outside the rendered rectangle (and above the row trim) ->
  clamped to its edge, counted "out of frame".
- **Timing:** Delta = now - tFirst (the pass where the image was new; `in.now` = perf::Now() right after WaitGetPoses),
  clamped to min(FsMaxAheadMs, interval); per-eye tau clamped to [0, 0.15 s]. A new two-view image (Delta < 0.5 ms,
  no alignment, no debug view) -> Held with no dispatch.
- **AER:** the pair's slot stamp is the right frame's with eye 0 merged from the left frame (PublishEyes). With
  FsAerAlignEyes both eyes' rotation moves by (t_r - t_l) + Delta (the right eye of a pair reuses the left frame's
  rotation: stereo.cpp pairRot / hbPairRot; the design had only the left eye moving), the left eye's position by
  (t_r - t_l) + Delta, the right's by Delta; so every AER pass synthesizes, a new pair's first too.
- **Skip rules** (in order; the held image, counted by reason): flat (`!valid`, `!stereo`, `fsTime` 0); scene
  (kFsFlagScene in r or p); recenter; gap (no p, p not stereo, AER <-> two-view, interval outside [2, 100] ms,
  teleport); vehicle change (the transition flag, or the Seated bit differs); too fast (> 720 deg/s or > 20 m/s); no
  inputs (slot format not 28 R8G8B8A8_UNORM, no aux held, a camera invalid, no depth view); GPU busy (the previous
  synthesis's end timestamp not ready with DONOTFLUSH -> its output again when made from this image, else Held).
- **Not in this build:** M2 (controller poses in the stamp; per-controller capsule ownership, the held weapon on its
  two-hand aim pose, a depth-tested rigid forward splat with a 2x2 footprint), M3 (object motion from t14 at half res,
  two-view only), M4 (content-time pacing, Catmull-Rom, better hole fill, positional head correction, scope parallax,
  worker GPU priority through D3D11On12 or a high-priority D3D12 queue). Rejected: interpolation (NVIDIA optical flow
  FRUC, DLSS Frame Generation): one image interval (29-38 ms) more latency, worst for the hands and gun.

### Interfaces
- **fs.h (CORE):** `Wanted` (kFrameSynthesis != 0 and not failed), `CaptureWanted` (Wanted and `vr::IsConnected`),
  `Disable(why)` (off for the session: C10 + the note). RECORD: `NoteTaaConstants(d, 192)` (aerconst.cpp TaaUpload,
  after its B1 rewrite: thread-local, tagged with the run's `RunJitter::seq`), `AfterTaaDraw(c)` (hudeye.cpp
  `AfterTaaDrawAll`, after `dlss::AfterTaaDraw`, in Draw / DrawIndexed / DrawInstanced / DrawIndexedInstanced).
  PRESENT: `OnPresent(device, stamp, bbW, bbH)` (first in PublishEyes, every Present while connected, flat too),
  `AuxDesc`, `CaptureForPublish`. WORKER: `WorkerShareTest` (SyncOwnSlotsLocked after the device exists, and at each
  WorkerPass), `WorkerPass(WorkerInput, &out)`, `AfterSubmit`, `WorkerShutdown` (before the worker device is released).
- **Threads / devices:** record threads on the GAME device (any deferred context or the immediate one; `g_capMutex`
  only to copy and AddRef the capture objects); the Present thread on the GAME device's immediate context; the worker
  on the WORKER device's immediate context. Shared: atomics (failed, the aux format, the test texture's handle, the
  capture counts) and the keyed-mutex textures. Every D3D call fs makes runs inside `dlss::Guard`; `dlss::InOwnWork()`
  stays the first test in every detour (AfterTaaDraw tests it first).
- **FrameStamp (vr_runtime.h):** `fsTime` (perf::Now at the frame callback; 0 = the no-head stamp), `fsEyeRotTime[2]` /
  `fsEyePosTime[2]` (the callbacks each eye's rotation / position came from), `fsCentre[2][3]` (camPos less the eye's
  own offset turned with the view, after AerPairStep), `fsHeadSeq`, `fsFlags`, `fsTrimTop` (k / H), `fsAuxValid`,
  `fsHaveScopeLeft` / `fsScopeLeft`. Flags: Scene 1, Recenter 2, Vehicle 4 (Seated), Teleport 8 (the position chain broke
  or jumped > 25 m/s), VehicleTransition 16 (Boarding / Leaving), ThirdPerson 32 (`!FirstPersonFeatures()`, review).
  Filled in stereo.cpp UpdateEyesLocked; PublishEyes merges the AER left frame into the pair's stamp (eye 0's camValid /
  camPos / camAxes / camTan / fsCentre / times, the flags OR'd, its optic).
- **Aux slots (vr_runtime.cpp Slots / OwnSlots):** per colour slot an aux texture from `fs::AuxDesc` (AW x AH, R32_FLOAT
  or the R8G8B8A8 bit-cast, BIND_SHADER_RESOURCE, MISC_SHARED_KEYEDMUTEX, legacy GetSharedHandle), made in the colour
  slots' remake (same generation: turning FS on remakes the slots once). Present copies it only inside the colour's
  key-0 window: `AcquireSync(0) || AcquireSync(1)` (self-heal; the slot is Writing, so the worker can't hold it) ->
  CopyResource(aux, capture) -> `ReleaseSync(1)`; `fsAuxValid` = that. Worker: recycle Acquire(1) / Release(0) when
  fsAuxValid; take `heldAux = fsAuxValid && Acquire(1)`; the previous slot's aux released before its colour; teardown
  and generation change likewise; `in.aux` only while heldAux. fs never touches a key. A failure: `fs::Disable`, the
  colour slots stay.
- **Capture (GAME device):** `g_cap` AW x AH in the aux format, UAV | SRV, no misc, one half per eye. Per-frame
  attribution (review): the record threads count each eye's captures; every OnPresent closes a frame. Two-view wants
  both eyes in this frame; AER (published at the pair's right frame) the right eye in this frame and the left in the
  frame before, which must have been the pair's left frame; and the capture objects' current gen. Else nullptr: the
  slot's aux isn't written, `fsAuxValid` false, "no inputs".
- **hudeye.cpp:** `DlssNoteDraw` returns `fs::CaptureWanted() && IsTaaDraw(...)` when DLSS isn't wanted, so the TAA
  draw is found with DLSS off. `IsTaaDraw` needs `taa::CurrentRunJitter` (Hook3's run): the game's AA and "TAA history
  per eye" (the TAA object's shadow vtable) must be on.
- **sharpen:** constant [6] = `fs::Wanted() ? 1 : 0`; sharpen.hlsl then keeps the source alpha (the HUD mask), else 1.
- **vr_runtime.cpp, the rest:** the connect line's registered type; `GetFrameTimings` every 1 s into 30 s sums (only
  frames at least two older than the newest, each once: review), the L2 line after "SteamVR compositor (30 s)";
  `passStart = perf::Now()` after WaitGetPoses; the BPVR_DETAIL "worker:" line counts synthesized frames and passes
  without a submit.

### Maths
- **Conventions:** world / rig right-handed, metres, +X right, +Y forward, +Z up; camPos double (differences in double,
  then float). `Mul(a, b)` applies b first. `R_e = FromBasis(camAxes[e])`: camera-local (x right, y forward, z up) ->
  world. camTan[e] = (hl, hr, vb, vt), up-positive, over the whole eye half (also above a trim); eye-half uv: tx = hl + u
  (hr - hl), ty = vt - v (vt - vb) (scopeview.cpp Project); a camera-local direction d has (tx, ty) = (dx / dy, dz / dy).
  Texture: eye e at x in [e halfW, (e + 1) halfW), rendered rows [k, H), k = round(fsTrimTop H) (AER 0). Aux: EW2 =
  (halfW + 1) / 2, AH = (H + 1) / 2, AW = 2 EW2; texel (ax, ay) of eye e at x = e EW2 + ax covers pixels 2ax..2ax+1 x
  2ay..2ay+1; value = the nearest view depth (m), negative = wrote velocity, 0 = no data; packed byte i = (asuint >> 8i)
  & 255.
- **Per new image r against the previous p:** B_r = Normalize(R_1(r) conj(H_r)), H = `PoseFromOpenVR(stamp.head)`;
  dq = Normalize(B_r conj(B_p)) (w >= 0), angle = 2 atan2(|dq.xyz|, dq.w), omega = axis angle / dtRot with dtRot =
  r.fsEyeRotTime[1] - p.fsEyeRotTime[1]; v = (r.fsCentre[1] - p.fsCentre[1]) / dtPos with dtPos from fsEyePosTime[1];
  interval = dtPos.
- **Per eye:** tauRot_e = align ? (t_pos1 - t_rot_e) + Delta : Delta; tauPos_e = align ? (t_pos1 - t_pos_e) + Delta :
  Delta; each [0, 0.15 s]. dB_e = FromAxisAngle(axis, |omega| tauRot_e); off_e = camPos[e] - fsCentre[e] (treated as 0
  when >= 0.5 m: an unfilled centre); dP_e = v tauPos_e + (dB_e off_e - off_e); M_e = R_e^T dB_e R_e (a target-camera
  direction -> the source camera's; its rows go to the cbuffer); Dp_e = R_e^T dP_e (the target eye in source-camera
  axes); translation on when |Dp| > 1e-4 m. Why: view' = dB B H with H unchanged; the eyes turn about their centre
  (stereo.cpp `pos = anchor + headOffset + Rotate(headRot, eyeLocal)`), so the target eye is C + v tau + dB (P - C).
- **Output pixel (FsSynthCS):** d_t = (lerp(hl, hr, u), 1, lerp(vt, vb, v)); d_s = M d_t (d_s.y < 0.01: out of frame);
  uv_inf = ToUv(d_s). Translation: along X = Dp + lambda d_s the source uv is linear in w = 1 / X.y: uv(w) = uv_inf + w g,
  g = ((Dp.x - Dp.y d_s.x / d_s.y) / (hr - hl), -(Dp.z - Dp.y d_s.z / d_s.y) / (vt - vb)). The march: w from
  1 / max(0.4, Dp.y + 0.4) down to 0 in at most 12 steps about 6 px apart (`kMarchSteps`, `kMarchStepPx`,
  `kMarchNear`), plus a probe at w = 1 / (the depth under the ray) so an edge's last pixels aren't stepped over;
  "behind" = w depth(uv(w)) <= 1 (off the source frame: in front). The first front -> behind step is bisected 4 times:
  a hit when the surface is met within 2% of the bracket, else an edge (the march goes on and may hit something
  farther). No hit: the far end's 3 fixed-point steps (w = 1 / depth), kept when they settle (w z within 2% of 1),
  else OCCLUDED (filled from the edge's far side, along +g). A surface nearer than the march's start: the fixed-point
  steps from there. About 18 depth loads per moving world pixel (the spec's 3 fixed-point steps: 4).
- **Depth(uv):** aux texel (e EW2 + clamp(floor(u halfW / 2)), clamp(floor(v H / 2))), point sampled: |a|, or FAR 1e4 m
  for 0 (no data, the sky) and for rig texels.
- **Capture (FsCaptureCS, right after the TAA draw):** FullRes = TAA floats 20-21, LowRes = 24-25 (cb5, dlss.cpp's
  indices); k = H - FullRes.y; eye pixel (x, y) -> low-res texel min(floor((x + 0.5) Low.x / Full.x), floor((y - k + 0.5)
  Low.y / Full.y), Low - 1); t15.x is linear view depth in metres (dlss.cpp ClipZDecides accepts its conversion only when
  1 m and 1 km fall inside 0..1), valid in (1e-4, 1e30); moving = any |t14.xy| != 0; value = the nearest valid depth of
  the 2x2, negated when moving, 0 when none. Accepted when |FullRes.x - halfW| <= 1, FullRes.y <= H, Low <= Full, all
  >= 16 (else "size"). Eye: AER `rj.eye` when `rj.aer && rj.eyeDetected`; two-view the main view 0 / second view 1 from
  the pair stored at the last two-view Present.
- **Scope disc (CPU, per eye; AER eye 0 from fsScopeLeft):** magnified: C = Project(lens), a = Project(lens + lensRight
  r) - C, b = Project(lens + lensUp r) - C, the inverse of [a b], limit |st|^2 <= 1.05^2; holographic: a circle of
  radius rU = max(4 dotRadius, the reticle's half width) around Project(zero), dotRadius = tan(dotMoa / 60 x 0.5 deg) /
  (hr - hl); off when the projection fails (behind the eye, edge-on).
- **Freeze (debug view 4):** the held colour and depth, its record and motion copied at the start of each 1 s cycle;
  Delta = now - cycleStart (no interval clamp, tau [0, 1.15 s]); the frozen view also turned by G = B_f H_now conj(H_f)
  conj(B_f) (folded into dB), since the output goes out with the current held stamp's pose; head position not
  corrected; tint fraction Delta / 1 s.

### Shaders (shaders/fs.hlsl, cs_5_0, 8x8; build_fs.cmd -> fs_capture_cs.h, fs_capture_packed_cs.h, fs_unpack_cs.h, fs_synth_cs.h, fs_alpha_cs.h)
- FsCaptureCS / FsCapturePackedCS (t0 = the TAA's t14, t1 = its t15; u0 R32_FLOAT, or R8G8B8A8_UNORM holding the float's
  bytes); FsUnpackPackedCS (the packed aux -> the worker's R32_FLOAT, once per image); FsSynthCS (t0 colour, t1 depth, u0
  output, u1 8 outcome counters reduced in groupshared, only on the one counted synthesis a second; z = eye,
  Dispatch((halfW + 7) / 8, (H + 7) / 8, 2)); FsAlphaStatsCS (every 4th pixel of rows >= k, 76 uints). cbuffers 48 /
  16 / 304 / 48 bytes, mirrored in C++ with static_assert.
- The capture is recorded on the TAA draw's own context: CS shader (with class instances), t0-1, u0 (put back with
  initial count -1) and b0 (an ID3D11DeviceContext1 ranged bind) saved and restored; UpdateSubresource of the whole
  48-byte DEFAULT buffer (legal on a deferred context); Dispatch((EW2 + 7) / 8, (AH + 7) / 8, 1).
- Worker objects, made lazily: 2 ping-pong outputs (W x H slot format, UAV | SRV, MISC_SHARED; no-misc fallback,
  logged), a timestamp ring of 4 {disjoint, 2 timestamps}, a counter read-back ring of 2, an SRV cache keyed by
  (texture, generation). The big textures (outputs, unpacked depth, freeze copies) are released while FS is off.

### Diagnostics
- **M0, whatever the setting:** L1 at connect `SteamVR: headset driver "%s" (registered type "%s"), model "%s", %.0f Hz;
  motion smoothing supported %s, enabled %s; app throttling supported %s`. L2 every 30 s `SteamVR frame timings (30 s,
  two-view|AER|flat, N frames)`: app loop, Submit avg / max, WaitGetPoses called and new poses ready after the vsync,
  compositor GPU avg / max, idle CPU, transfer latency avg / max, mis-presented, dropped, frames shown more than once,
  resubmit on / off. C1 / C2 the shared R32_FLOAT test (game side made / FAILED -> bit-cast at once; worker opened
  yes / NO, keyed mutex ok / FAILED -> "R32_FLOAT" or "R8G8B8A8 (bit-cast)"). C9 once per connection per eye, on the
  first stereo held image at least 20 s after the connection's first non-scene stereo pass (read back with DO_NOT_WAIT
  for up to 2 s): `frame synthesis: back-buffer alpha (left|right eye, one two-view|AER image; HUD per eye, SMAA,
  sharpening, alpha kept): 0 / 1 / other %; in the HUD box (its % of the eye; from kHudOffsetX / Y and kHudScale) ...;
  outside ...; non-zero by area (per mille, 4x4, rows top to bottom)`. "alpha kept" = no only with sharpening on and FS
  off. The HUD polarity hypothesis: README History "Changes after the fourth test" and vr_runtime.cpp's ALPHA note (3D
  content composited into menus has alpha 0).
- **FS on:** L3 / L4a / L4b (aux slots made / opened on the worker / FAILED); C3 capture texture; C4 first depth capture
  (two-view / AER, eye, low / full sizes, rows above, t14 / t15 formats and sizes); C5 (Log level 2, 10 s) captures per
  eye and skips (flat, no eye, no constants, size, no bindings, no texture); C6 outputs (shared / "not shared: shared
  creation failed"); C7 first synthesized frame (two-view / AER, ahead ms, turn deg/s, camera m/s); C8 every 5 s
  `frame synthesis (5 s, <mode>|Freeze on one image, two-view|AER)`: new images, synthesized (per image, most), ahead
  avg / max and clamped, skips by reason, GPU ms avg / max (timed) and late, game turn and camera speed avg / max,
  pixel shares on one synthesis a second (rig, HUD, scope, holes and unfilled, out of frame); C10 OFF for the session;
  C11 an unsupported back-buffer format; L5 (Log level 2) `worker: loops, submits (synthesized, passes without a
  submit), frames dropped`.
- **Note `gFsNote`:** "off" / "on: waiting for stereo" / "on: waiting for the depth textures" / "%.2f per image, GPU
  %.2f ms, %d late (5 s)" / "OFF: why" / "back buffer format N not supported".
- **Debug views (`FsDebugView`; any of them also synthesizes new images, Delta 0):** 1 Masks (rig 50% red, HUD green,
  scope blue, hole filled magenta, unfilled white, out of frame 50% yellow), 2 Motion (rg = 0.5 + disp / 64, b = hole),
  3 Ahead tint (rgb x lerp(1, (1, 0.8, 0.55), Delta / FsMaxAheadMs)), 4 Freeze on one image.
- **GPU timing:** D3D11 timestamp queries around every FsSynthCS dispatch, read with DONOTFLUSH and never waited on
  ("late" = the previous one not finished at the next pass). It replaces the design's M0 "dummy 33 Mpx pass".

### Settings (left column, group "Frame synthesis" after Rendering's NearClip; Column::Technical; new keys; Choice names append-only)
- `FrameSynthesis` Choice 0-1 (`kFrameSynthesisNames`: Off / Camera (turn + walk); later "Camera + hands", "Camera + hands
  + objects"), note `gFsNote[96]`; `FsMaxAheadMs` 35 (0-60 ms); `FsRigDepthM` 1.8 (0.3-2.5 m; review: was 1.3);
  `FsHudMask` 1 (Off / Back-buffer alpha); `FsAerAlignEyes` 1; `FsDebugView` 0 (Off / Masks / Motion / Ahead tint /
  Freeze on one image). EntryVisible hides the sub-rows while FrameSynthesis is 0.
- `ResubmitHeld` (Rendering, after RenderPoseLagFrames, Toggle, on): "off: only new images -- for Meta ASW / VD SSW
  tests". With it off a pass without a new image and without a made frame submits nothing.
- default_settings.h: added by hand in the first chunk (`ResubmitHeld=1` after RenderPoseLagFrames; the six FS keys
  after NearClip, `FsRigDepthM=1.8000`); not regenerated; `configs/defaults-2026-12-18` untouched.

### Review fixes (2026-12-19, before any test)
1. **Translation:** the spec's 3 fixed-point steps from the rotation-only uv kept near silhouettes at the background's
   parallax and never found a disocclusion. In a CPU model of the shader steps against ray-traced scenes (crate, pole,
   ground, side wall, near wall; strafe, forward, back, with and without a turn), a 1 m crate strafed past at 7.25 cm had
   473 pixels across the sampled rows more than 2.5 px off, by up to 43 px. Replaced by the near-to-far march (Maths):
   visible pixels within 0.1 px except about a 2 px band at silhouettes, 90-100% of disoccluded pixels found.
2. **Rig hold:** seated (kFsFlagVehicle) or Third Person (kFsFlagThirdPerson) -> Params.x = 1e30 (every moving pixel
   held; no shader change). `FsRigDepthM` 1.3 -> 1.8 m (the own feet are 1.4-1.65 m away looking 60-90 deg down).
3. **CaptureForPublish:** "both eyes within 250 ms" let an eye whose capture was skipped go out with its previous
   frame's depth and rig mask, marked valid (tens of pixels off during a turn); now per-frame attribution (Interfaces).
4. **GetFrameTimings:** only frames at least two older than the newest are summed, each once.

### Open (live)
- Everything: untested in game. M0 first (FS Off), then M1.
- The two-view ~69 Hz lock's cause (L2), and whether a synthesis at normal priority lands in time under the game's GPU
  load (C8 GPU and late, L2 dropped). If it's contention: a high-priority queue for the worker (M4); whether NVIDIA
  honours it with HAGS off (vrserver: HAGS Off) is unverified.
- The HUD mask's polarity (C9): alpha > 0 = HUD is the hypothesis. Wrong = everything held (safe, no warp); then a new
  `FsHudMask` value (append-only).
- The aux format (C1 / C2): legacy-handle sharing of R32_FLOAT is untested; the bit-cast fallback costs one unpack per
  image.
- The capture assumes the TAA rectangle is the eye's rows [k, H) with k = H - FullRes.y (anything else counted as
  "size"). Per-frame attribution assumes frame N's TAA runs are recorded between Present N-1 and N (as the two-view eye
  attribution does); a Present with stamp.skip doesn't call PublishEyes, so its captures merge into the next frame's.
- Holding every moving pixel when seated relies on the game writing velocity for the player's vehicle (unverified).
  Moving NPCs within FsRigDepthM (all of them when seated or in Third Person) and alpha-tested foliage that writes
  velocity are held and shear on turns until M3; unskinned gun parts that write no velocity would warp with the world.
- The march: about 18 depth loads per moving world pixel (C8 GPU must stay under 1 ms; knobs in fs.hlsl); features
  thinner than one step (~6 px) can be missed; surfaces nearer than 0.4 m use the fixed-point steps; about a 2 px stretch
  at silhouettes (the half-res nearest-depth widening).
- `kOutputs` = 2: raise to 3 if SteamVR is seen reading an output late (tearing). MISC_SHARED + UAV outputs may be
  refused by a driver (C6 says which).
- The note can read "on: waiting ..." for up to 5 s after synthesis starts, until the first C8.
- Freeze: a two-view <-> AER switch mid-cycle restarts the cycle; head position isn't compensated.
- Head bob (head bone) and turn start / stop overshoot, bounded by the interval clamp.

### Files
- New: fs.h, fs.cpp, shaders/fs.hlsl, shaders/build_fs.cmd, shaders/fs_capture_cs.h, fs_capture_packed_cs.h,
  fs_unpack_cs.h, fs_synth_cs.h, fs_alpha_cs.h.
- Changed: vr_runtime.h / .cpp, stereo.cpp, hudeye.cpp, aerconst.cpp, sharpen.cpp, shaders/sharpen.hlsl and
  sharpen_ps.h, settings.h / .cpp, default_settings.h, build.ps1 (fs.cpp after dlss.cpp).
- Built with build.ps1 (no warnings or errors): dxgi.dll 3,154,944 bytes, imports d3d11, USER32, GDI32, KERNEL32 and
  ADVAPI32 only. Not deployed.

## Phone watch and hand item browser (2026-12-19; built, not deployed, untested)

User: "Build the phone watch, ideally I'd like to be able to move through the array of hidden meshes and identify them
one by one". The intel INVESTIGATE animation shows a phone. The goal is to find which pooled hand item it is and how the
game shows it, for a later wrist phone on the forearm. Code: `phonewatch.cpp` / `phonewatch.h`, plus small hooks in
`game.cpp` and `hudsrc.cpp`. Data reads and heap writes only: no game call, no write into the image, no inline hook.
The README has the user's session steps.

### Facts used (the 2026-12-19 investigation)

- **Pooled hand props.** bpvr_meshes.txt (2026-12-11, 596-bone skeleton) has 48 links to the animated owner:
  - 25 on Prop_RightHand (hash `53135E44`; bone 408 in that skeleton, 400 in today's 588-bone one);
  - 16 on Prop_LeftHand 104 (`85562B5C`);
  - 1 on bone 409 (`6B3728DA`, an extra right-hand prop bone);
  - the gun on 468 (`08B4DDD5`; 460 in the 588 skeleton), the holstered sidearm on 46, 2 on Hips, 1 on Spine1, 1 on
    Neck.

  The hand-prop entities have vtable `GRB.exe+46A1368` and 2-7 components: mesh `GRB.exe+45E2BD0` + `GRB.exe+468AF20`,
  some also `4645E28` (their own animated owner), `4646950` (clip sampler) and `4646070`. They exist while the hands are
  empty, and between dumps they follow the hands. **Likely** pooled. A per-action spawn like the dropped magazine is
  not ruled out.
- **Layout read** (confirmed by the existing readers):
  - entity component list: `[e+0x90]`, u16 count `+0x9A`;
  - mesh component, 0x60 bytes: `+0x38` handle record, `+0x40` render node, `+0x58` u16 flags, `+0x5A`, `+0x5C`;
  - handle record: `+0x10` mesh resource id, `[rec]` the resource object, `+0x0C` bit 31 loaded, low 24 bits refs;
  - render node: `+0x74` low 3 bits LOD, `+0x84` bit 31 "in range";
  - `468AF20` component `+0x38` (the dump's last qword) points to another prop entity (#1 -> #16, #16 -> #33, #4
    right hand -> #3 left hand). Props are chained in sets or pairs; meaning unknown.
- **The hide is not the known bits.** Every pooled prop's mesh flags `+0x58` are `0x00A1`, the same as the visible
  holstered sidearm. Body pieces are E1 (shown) or E5 (hidden). So neither the game's hide bit 0x02 nor the ADS bit 0x04
  hides them. Render node `+0x84` bit 31 is clear on 24 hand-prop pieces and set on 19, with the same split in all three
  dumps. Every body piece has it set, the hidden E5 ones included.
- **The show / hide slot** is mesh vt+0x1E8 = `GRB.exe+602A30` (dump `0x7ff6174c0000 + 602A30 = 0x7ff617ac2a30`;
  analysis/mesh_component_vt.txt slot 61), (comp, show). It:
  1. calls the resource object's vt+0xD8(show);
  2. when entity `+0x128` != 0 and (`+0xB0` bit 19 clear or `+0x18` != 0), sets `+0xE8 |= 1<<32` on another object;
  3. calls `GRB.exe+61DAE0` (dump `0x7ff6174c0000 + 61DAE0 = 0x7ff617addae0`) with (comp, show ^ 1), the `+0x58` bit
     0x02 setter;
  4. clears `+0x58` bit 0x04 when showing.

  Untested hide candidates: entity `+0x128`, `+0xB0` bit 19, `+0x18`, mesh `+0x5C`, and the `468AF20` component.
- **Prompt and action.** The game's 'INVESTIGATE' is loc id 23713; its interaction id is unknown. Two X-press action
  classes with input id 0x100 are not named yet: `484DB80` (ran 3171 ms) and `4A39718` (1.7-4.7 s, often with `4848008`
  interact / loot). Theater never played in gameplay, so the investigate is likely an action-manager action.
- **Placement** (existing): an attached entity's node is rebuilt from its bone every frame, so a node write never
  holds. Re-pointing the gun's link did nothing. The GUN DRIVE is the proven route.

### The watch (settings `kPhoneWatch`, "PhoneWatch")

- **Arm**: the INVESTIGATE prompt's rising edge, or the "arm now" button.
  - hudsrc.cpp `PhoneWatchPrompts` passes each merged verb, and each listed entry's verb, to `NotePrompt`.
  - `PromptFrame` reads and merges the prompts while `WantsPrompts()` is true (the watch on). Nothing new goes to the
    VR HUD.
  - It needs the owner's attachment handle (the gun link's `+0x18`; a weapon drawn once).
  - A re-arm from the prompt waits at least 3 s after a close. With no X press or new action, it disarms after 60 s.
- **Link scan** (worker threads; MeshListThread's rule): type 2 `[link+0x18]` = the owner's handle, type 1
  `[link+0x10]` = the player's handle, `[link]` = the entity, `[entity+0x10]` = the link. The first scan per owner handle
  covers the whole memory (the browser's inventory). Later arms read only the known link regions (96 MB budget a pass).
- **Objects read every frame**, per prop:
  - entity 0x200 ('e'); link 0x80 ('l');
  - each mesh component 0x60 ('m') with its handle record 0x18 ('r'), render node 0x100 ('n') and resource object
    0x100 ('s');
  - each other component 0x100 ('c').

  Also the player entity 0x200 ('p') and its component list ('L'). An object's own vtable qword never counts, because
  the logging copies swap it.
- **Noise**: 2 s. A dword that changes is excluded. An X press during learning cuts it short ("learning cut short").
- **The window**:
  - It opens on the X press (pad bit 0x4000, the pad the game was given) or a new action class from ACTION WATCH's
    running list that isn't Noise (`4845940`, `4A39150`, `4A39D90`, `4A3A670`).
  - It closes 3 s after the tracked action ends, after 8 s with no tracked action, and at 15 s at most.
  - What it logs:
    - changes of steady int dwords, at most 8 per dword and 400 a window, and up to 100 tagged "(armed, before the
      window)". Float- or double-like changes (the hands' motion) are counted, not logged;
    - new links: the link regions every ~5 ms for 2 s, and the whole memory once at +1 s;
    - new player pieces;
    - each new action object's first 0x300 bytes, every qword resolved to a prop's entity, link or component, or to an
      entity by its handle;
    - every 100 ms, the changed props' node `+0x20` in cm from LeftHand, RightHand, Prop_LeftHand and Prop_RightHand
      (world positions from the frame callback).
  - A MID snapshot is taken at +1.5 s or at the action's end.
- **Slot calls** (RELOAD TRACE machinery):
  - The components of links on prop bones (bone record type low byte 0x02) go on the logging vtable copies via
    `game::PwRtTrace`, a heap vptr swap. Animated owners and clip samplers are left alone.
  - While armed, the first call of each slot per object is logged (300 lines).
  - In the window, every call of a slot that was quiet in the 1.5 s before is logged (8 each, 400 in all).
  - vt+0x1E8 is always logged, with its `GRB.exe` stack and its show argument.
  - The components go back on their own vtables when the watch disarms.
  - The argument is rdx. `RtMakeThunk` now adds `mov r9, [rsp+98h]` (rdx's home slot), using 167 of the 176 bytes,
    after the prolog, so the unwind data is unchanged. `RtSlotHit` takes it as its 4th parameter. The reload trace
    doesn't read it.
- **Score** per prop:
  - Fields that change on more props than max(3, 40% of the watched props) count as shared motion and are left out.
  - Score = 2 x min(int fields, 20) + 3 x min(calls of quiet slots, 10) + 10 x min(show / hide calls, 3) + 10 x
    min(action pointers, 3) + 10 for a new link.
  - The candidate is the top score and never the weapon in the hands.
  - The top 3 get "AFTER" lines: linked or destroyed, pooled or spawned, and whether the best field went back and when.
- **Learnt field**: a flag on the candidate's own objects.
  - Only kinds m, n, e, l and c. Never the handle record or the resource object: every instance of the mesh shares
    them (loaded bit, refcount).
  - 1-4 flipped bits.
  - The aligned qword around the dword must not look like a pointer, before or after. Pointer-like means in
    `GRB.exe`'s image or committed `MEM_PRIVATE` memory.
  - Rank: a mesh or node field of 1-2 bits first, then the entity's 1-2 bits, then any other 1-2 bits, then up to 4
    bits. One that flipped back is preferred.
  - T1 and the browser's method 4 write it on the target prop's matching objects (a 'c' field only on components with
    the same vtable). When nothing qualifies, an earlier learnt field is kept.
- Output: `bpvr_phone_watch.txt` per arm (the BASELINE hex dumps, the MID and AFTER diffs, every line; the previous
  session's is `_prev`). bpvr.log gets at most 8000 lines a session.

### The hand item browser (`kHandItem`, `kHandItemShow`, `kHandItemFront`; live selectors, never saved)

- **Items**: type-2 links on the owner except the weapon in the hands (`LiveGunEntity`).
  - The order: Prop_RightHand, Prop_LeftHand, other prop bones, the rest; then by bone index, mesh id and link address.
  - While an item is selected, newly found links go at the end, so the numbers stay.
  - The row wraps at `gHandItemCount` + 1. Choosing 1 with nothing listed starts the inventory scan.
- **Show methods** (`kHandItemShowNames`, append-only), written every frame while selected:
  1. render node `+0x84` bit 31 set on each mesh;
  2. mesh `+0x58` bits 0x02 and 0x04 cleared (u16);
  3. entity `+0xB0` bit 19 flipped against the game's value;
  4. the learnt field.

  The game's rewrites are counted, and those in the first 1 s are reported once.
- **Bring it in front of me** (game.cpp `PhoneDrivePoint6`, `kDriveFront`): the target is the Head bone's model
  position + rotate(head x conj(Rz(kRootBaseFacing) x refHead), (0, 0.35, -0.05)), with x right, y forward and z up.
  This is the HEAD BASE / `g_headBoneRefRot` neutral; against the bare reference the item sat 35 cm to the left. The
  bone keeps its own rotation.
- `bpvr_hand_items.txt` ("Write hand item list"): every item, then the "OTHER LINKS" (type 1, on the player entity,
  or the weapon), with the entity fields `+0xB0` / `+0xB4` / `+0x128` / `+0x148` / `+0x18`, each mesh's flags, node,
  record and resource, and the methods tried with frames, writes and rewrites.

### The drive and T1-T4

- **The point-6 drive** (game.cpp `PhoneDrivePoint6` / `PhoneDriveCallback` / `PwPutBack`; the GUN DRIVE's pattern):
  - In `HookedPoint` at `P == kLastEditPoint`, after `ApplyPoseEdits` / `GunMagApply` / `AttachApply`, so the gun
    drive, the two-hand grip and the arm IK have already read Prop_*Hand.
  - Only a leaf bone (desc 0), with its hash checked against the live skeleton.
  - The game's local in `[owner+0x1F8]` is saved and written over; the bone's subtree is mirrored into `[owner+0x200]`.
  - At IkFrame's callback, before `RestoreGunBone`: the wanted bones' world positions, then the driven entity's node
    `+0x20` against the target, then the put-back, only where our local is still there. `PwPutBack` also runs on
    IkFrame's early return.
- **T2 / T4** (`kDriveForearm`): the target is forearm + 0.7 x (hand - forearm) + forearm rotation x (0, 0, 0.03), with
  the forearm's rotation. The off side is the left forearm for a right-handed gun.
- **T3**: link `+0x50` (local x, double) + 0.10 m. It first measures the node against its bone for 250 ms without the
  write.
- **T4**: link `+0x20` (hash) and `+0x24` (index) are moved to a spare: a sibling of its bone with the same record type,
  no children, another hash, and the fewest links. The spare is then driven onto the forearm.
- Each test runs 3 s on the watch's candidate, else the selected item, never the weapon in the hands. It ends early if
  the link holds another entity or the item becomes the weapon.

### Write safety

- Each write is a record of address, size, mask, value and original, with where it hangs off: link, entity or component,
  plus an optional `[chkAt] == chkVal`. Every apply and put-back checks the record again:
  - link fields need the set's own link to still hold its entity;
  - entity and component fields need the entity alive (vtable `46A1368` and its `[ent+0x10]` link pointing back,
    type 1 or 2);
  - component fields need the component still listed;
  - node fields need `[comp+0x40]` == the node.
- Writes are refused in `[GRB.exe, image end)` and below 0x10000. A value is put back only where ours is still there.
  The browser's show and a test on the same field both keep the game's value as the original.
- A new player entity or owner: everything is forgotten unwritten, because the objects may be freed.

### Settings

- `PhoneWatch` (Toggle, saved; `PhoneWatch=0` added by hand to default_settings.h, not regenerated).
- Buttons: `PhoneWatchArm`, `PhoneT1`-`PhoneT4`, `WriteHandItems` (`kPhoneBtn*` bits, `ConsumePhoneButtons`).
- `HandItem` (Int, its own wrap), `HandItemShow` (Choice 0-4), `HandItemFront` (Toggle). These are left out of Save.
- Notes: `gPhoneWatchNote`, `gHandItemNote`, `gPhoneTestNote`.
- `EntryVisible`: "arm now" only with the watch on; T1-T4 with the watch on or an item selected; the method rows only
  with an item selected.
- Off: `phonewatch::Wanted()` is a few setting reads; `DriveActive()` and `SlotHookOn()` are one atomic read each.

### Open (live)

- Which action class and prompt id is the intel INVESTIGATE, and which hand holds the phone?
- Is the phone a pooled prop or a per-action spawn? Which bone: Prop_RightHand 400, Prop_LeftHand 104, or a spare
  (105-107 / ~401-403)?
- What keeps the pooled props invisible? Does a data write show one, and does the game hide it again every frame? If the
  hide is a slot call (vt+0x1E8) with no data flip, the route is a latch on the phone's mesh components through the
  vtable copy: forward show, swallow hide.
- Do props honour the link's local offset (T3) or a re-point to a spare bone (T4)? Neither worked for the gun.
- Is the mesh resource id (`[[comp+0x38]+0x10]`) stable across launches, so the phone can be found at load without an
  investigate?
- Does the phone have a separate screen part or material?
- Coop: is prop visibility replicated? Untested, as is all coop.
- If the watch finds no candidate, the fallback is the existing wrist screen anchored to the forearm bone (the "Count
  follows: World" path).

### Files

- New: phonewatch.cpp, phonewatch.h.
- Changed: game.cpp, hudsrc.cpp, settings.h / .cpp, default_settings.h, build.ps1 (phonewatch.cpp after fs.cpp).
- Built with build.ps1: dxgi.dll 3,301,888 bytes. Not deployed.
