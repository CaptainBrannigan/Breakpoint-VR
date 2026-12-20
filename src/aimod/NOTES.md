# GRB AI Tuner: technical notes

Working name "GRB AI Tuner" (`bpai`). A separate mod from Breakpoint VR (`src\dll`, dxgi.dll): its own DLL, settings,
log and its own menus (an in-game overlay for flat screens and a SteamVR dashboard tab). Sections 1-10 cover the
engine (core), section 11 the menus. Addresses are `GRB.exe+RVA` of the analysed
build (SizeOfImage 0x2038E000); Ghidra address = 0x7ff6174c0000 + RVA.

## Hard rules (from the VR mod's experience with the anti-tamper layer)

- Nothing is ever written into GRB.exe's image (code, read-only or writable sections), no inline hooks, no debugger, no
  call into a GRB.exe function. The game's lookup functions are *mirrored* as data reads, never called.
- The only write to game data in the whole mod is `mem::WriteHeap`: 1-8 bytes into a committed `MEM_PRIVATE` `PAGE_READWRITE` page
  (both ends checked; `MEM_IMAGE` is therefore impossible), exception-guarded. That is the same kind of write as
  Ubisoft's live tuning (LGE: GRB.exe+22FA00 -> +230730 -> +201A00, a plain `*field = value`).
- Every read is page-checked first (`VirtualQuery`: committed, readable, no guard / no-access page; GRB.exe's own pages
  through a per-page "seen readable" bitmap forgotten every 5 s) and then copied under an exception guard: an unreadable
  page is a plain false, never a first-chance exception for the protection's or the VR mod's vectored handlers. Every
  object is validated before every use.
- Master switch off (the default) = zero writes. Every changed value's original is kept per address and written back on
  master off / reset / stop -- only after the record's field path resolves to that same address again (a moved array
  or sub-object is left to the game) and only if the field still holds the mod's value. Nothing at process exit (the
  values go with the game's memory; work under the loader lock there could only do harm).
- The menus (section 11) change three kinds of function pointers, never in GRB.exe: the swap chain class's `Present`
  table entry (dxgi.dll's read-only data) and the `GetDeviceState` / `GetDeviceData` entries of dinput8.dll's two
  device tables (both checked to lie in a loaded module that isn't the exe), and the game window's WndProc (a window
  attribute, `SetWindowLongPtr`). No code anywhere is patched by this mod, no MinHook. Each goes back on Stop when
  still ours -- and a table entry only when nobody hooked our function's code since (`mem::CodeLooksHooked`: a jump at
  its start; e.g. Breakpoint VR read our Present entry after us and MinHooked it): then the entry stays and passes
  straight through, or the other hook would be cut out.

## Files

| File | Role |
|---|---|
| `proxy.cpp`, `proxy_stubs.asm`, `version.def`, `proxy_exports.inc` | Loader: the version.dll proxy, the plain entry points, DllMain |
| `engine.cpp`, `bpai_api.h` | Engine thread, discovery, apply / restore, scales, the Behaviour rows' gather (section 12), dump, the API for the menus |
| `behaviour.cpp/.h` | The Behaviour tab's rows, shipped profiles, value / effect texts, formation shapes and squad clusters (data only; 2026-12-20) |
| `db.cpp/.h` | DB records by 64-bit id (Judy reader), object validation, object -> id, TypeInfo by class hash, handles |
| `reflect.cpp/.h` | TypeInfo property walk, field addresses, kinds, field paths, value read / convert, flattening |
| `catalogue.cpp/.h`, `ai_catalogue.inc`, `ai_names.h` | The exposed records (generated) and the CRC32 names (generated) |
| `settings.cpp/.h` | `bpai_settings.ini` |
| `mem.cpp/.h`, `log.cpp/.h` | Guarded memory access, image sections; `bpai.log` |
| `tools\gen_catalogue.ps1`, `tools\names_curated.txt` | Generator for the catalogue and the names |
| `tools\gen_proxy.ps1` | Generator for the proxy exports |
| `ui.cpp/.h` | The in-game overlay's thread: hook installation order, hotkey, pointer, controller, the menu image hand-off |
| `ui_menu.cpp/.h`, `ui_canvas.h`, `ui_source.cpp/.h` | The menu: model + GDI renderer (shared by both hosts), the canvas, the data interface |
| `overlay.cpp/.h`, `shaders\overlay.hlsl` (+ `_vs.h` / `_ps.h`) | Present hook (swap chain table entry), the D3D11 draw over the back buffer |
| `input.cpp/.h` | Game window subclass, DirectInput device table hooks, the input event queue |
| `vr_tab.cpp/.h` | The SteamVR dashboard tab "AI Tuner" |
| `tests\build_tests.ps1` | Offline tests: engine pieces, engine passes (`engine_tests.cpp`), menu preview, overlay + input on real D3D11 / DirectInput, coexistence with MinHook, proxy smoke test |
| `build.ps1` | Build: shaders (fxc), `build\version.dll`; fails on any warning; checks imports (never version.dll, never d3d11 / dxgi / dinput8 / XInput / openvr_api) |

## 1. Loader

**Choice: `version.dll`.** GRB.exe's import table (`dumpbin /imports`) lists: advapi32, amd_ags_x64, bcrypt, bink2w64,
crypt32, d3d11, d3d9, dinput8, dxgi, gdi32, hid, imm32, iphlpapi, kernel32, msvcrt, ncrypt, ole32, oleaut32,
oo2core_7_win64, oo2net_7_win64, pdh, rpcrt4, setupapi, shell32, shlwapi, uplay_r1_loader64, user32, version,
windowscodecs, winmm, ws2_32, xinput1_3, WTSAPI32, steam_api64. Excluded:
- KnownDLLs (always loaded from System32, a local copy is ignored): advapi32, gdi32, imm32, kernel32, msvcrt, ole32,
  oleaut32, rpcrt4, setupapi, shell32, shlwapi, user32, ws2_32.
- Used by community loaders: dinput8 (Fox7 Plugin Loader, Priler's GRB Tweaks). Used by our VR mod: dxgi. Typical
  ReShade / Special K names: dxgi, d3d11, d3d9. Shipped in the game folder: xinput1_3, the Oodle / Bink / AGS / Uplay /
  Steam DLLs.
- version.dll: 17 small, documented exports (2 already forwarded to KERNEL32 by Windows itself), GRB.exe imports three
  of them (GetFileVersionInfoSizeA, GetFileVersionInfoA, VerQueryValueA). winmm (~180 exports) was the fallback.

**Forwarding.** `tools\gen_proxy.ps1` reads the real `%SystemRoot%\System32\version.dll` exports and writes:
- `version.def`: every export by name and the same ordinal; VerLanguageNameA/W as `KERNEL32.VerLanguageNameX`
  forwarders (as Windows does; KERNEL32 is a KnownDLL, so no loop back to us).
- `proxy_stubs.asm`: one jump stub per other export: `mov rax,[table+i*8]; test; jz slow; jmp rax`. The slow path saves
  rcx/rdx/r8/r9, calls `bpai_resolve_export(i)` (proxy.cpp: `LoadLibraryW(System32\version.dll)` + `GetProcAddress`,
  stored in the table), restores and jumps. Signature-agnostic (even the undocumented GetFileVersionInfoByHandle), and
  nothing is loaded under the loader lock (the first call happens after DllMain).
- Every other module in the process that imports version.dll binds to this one too; the stubs serve them all.

**Start.** DllMain: `DisableThreadLibraryCalls`, pins the module (`GET_MODULE_HANDLE_EX_FLAG_PIN`: an unload with the
engine running or values changed can't happen), `api::Start()` = create the engine thread only. All work runs on that
thread after the loader lock is released. `DLL_PROCESS_DETACH`: nothing at all. At process exit the changed values die
with the game's memory, and a restore there would run under the loader lock after the other threads were killed
mid-operation (an orphaned heap lock ends the process before the other DLLs' detach, e.g. the VR mod's) against game
data that may already be freed (a freed LFH block still validates). A FreeLibrary detach can't happen (pinned).

**Host check.** The engine runs only in `GRB.exe`; any other process that loads version.dll from the game folder gets
the plain proxy, and not even a log line (its bpai.log would push the game's session log out). One engine per process:
a named mutex `Local\GRB_AI_Tuner_<pid>`; a second copy (state `Duplicate`) stays passive.

**Other loaders.** The same DLL can be renamed and loaded by anything that calls `LoadLibrary`: e.g. `bpai.asi` for an
ASI loader, or a Fox7 / S0A plugin (untested: their plugin contract is not documented here). Loading it starts the
engine (DllMain). Plain exports for loaders that want an entry point (`__stdcall`, no arguments):
- `int BpaiStart()` -- starts the engine if not running (idempotent), returns 1
- `void BpaiStop()` -- stops the worker, saves settings, puts every original back
- `const char* BpaiVersion()` -- "0.4.0"
The VR mod could load it the same way later (`LoadLibraryW(L"bpai.dll")`), but the two mods are deliberately separate.

**Build check** (`db::VerifyBuild`, retried every 2 s for up to 10 min while the protection unpacks the code; a wrong
SizeOfImage fails at once): SizeOfImage 0x2038E000, first 8 bytes of GRB.exe+223480 (DB lookup), +10DE60 (Judy get),
+222680 (handle lookup), +22FA00 (LGE field writer), +1F8D330 (DBSoldierConfig TypeInfo getter, `48 8B 05 rel32 C3`),
and the Judy tables at +455EA18 / +455EB38. Failed = state `WrongBuild`: nothing is ever written. A page that isn't
readable yet (the protection unpacking) is simply "not yet": the reads are page-checked, so the retries raise no
exceptions.

## 2. DB records by 64-bit id (db.cpp)

The game's lookup `GRB.exe+223480(table = GRB.exe+5968470, id)` (71 callers; takes the lock GRB.exe+50A5FF8):
1. `GRB.exe+223010`: a short list at table+0x18, u16 count at table+0x22, 16-byte `{id, object}` entries.
2. `GRB.exe+222680(GRB.exe+50A5F40, id)`: the handle registry; Judy id map at +0x100 -> handle record -> `[handle]`.
3. `GRB.exe+10DE60([table], id)` -> `[slot]` = the object.
The mod reads the same three structures without the lock and in the same order (`db::FindObject`).

**The id maps are Judy arrays** (JudyL, 64-bit keys, 16-byte JPs: `{u64 addr|tag, u56 DcdPop0, u8 type}`).
`db::JudyGetSlot` is a read-only port of GRB.exe+10DE60 (decompiled 2026-12-17: `analysis\wf5_cfgfac.txt`,
`wf7_judy.txt`, `wf7_judy_dis.txt`):

| Root tag (low 3 bits) | Meaning |
|---|---|
| 0 / null | empty |
| 1 | root leaf: `[pop0][keys u64...][values]`, values at qword `T_W[pop0]` (GRB+455EB39) |
| 3 | JPM: the top JP at `(root & ~7) + 8` |

| JP type | Node | Notes |
|---|---|---|
| 0x08-0x0E | null JP | not found |
| 0x0F-0x15 | BranchL, states 2..7, root | `{u8 n, u8 digits[7]}`, JPs at +8; linear search |
| 0x16-0x1C | BranchB | 8 sub-expanses `{u32 bitmap, u64 jps}`; index = popcount(bitmap & (bit-1)) |
| 0x1D-0x23 | BranchU | 256 JPs, index = digit |
| 0x24-0x2A | Leaf1..Leaf7 | pop0 = DcdPop & 0xFF; keys packed little-endian (N bytes each); values at qword `T_N[pop0]` |
| 0x2B | LeafB1 | 4 sub-expanses `{u64 bitmap, values}` on the low byte |
| 0x2C-0x32 | Immediate, 1 key | key = DcdPop (56 bits); the value is the JP's first word (slot = the JP) |
| 0x33-0x38 / 0x39-0x3A / 0x3B | Immediate 1-byte x2..7 / 2-byte x2..3 / 3-byte x2 | keys in the JP's second word, values at `addr + 8*i` |

State s = the digit is key byte s-1; DCD check for s <= 6: `(DcdPop ^ key) & (0x00FFFFFFFFFFFFFF & ~((1 << 8s) - 1))`.
The value-offset tables `T_1..T_7, T_W` are copied once from GRB.exe+455EA18 (0x200 bytes, read-only data).
Branch descents are bounded (24), counts are bounded, every node read is page-checked.

**Object -> id** (`db::ObjectId`, a port of GRB.exe+2225C0): the short list in reverse; else `flags = u32 [obj+8]`, if
bit 30 and `index = flags & 0xFFFFF` != 0: handle record = `[[GRB.exe+50A6028] + ((index-1) >> 14) * 16] + ((index-1) &
0x3FFF) * 0x18`, id at +0x10 (and the record's +0 must be the object); else the Judy object -> id map at table+8.

**Handle records** (0x18 bytes): `+0 object, +8 u32 count, +0xC u32 flags (bit 31 = loaded, low 24 bits = count), +0x10
id`. Kind 0x1C members point to one; `GRB.exe+5968418` is the "none" record.

**Validation** (`db::Inspect` / `db::Validate`), before every use:
1. object: 8-aligned heap pointer outside the image, readable;
2. vtable `[obj]` in a read-only, non-executable section of GRB.exe;
3. vtable slot 5 (`[vt+0x28]`) in an executable section, its bytes `48 8B 05 rel32 C3` (TypeInfo pointer in a global in
   a writable data section) or `48 8D 05 rel32 C3` (the TypeInfo itself);
4. TypeInfo in a writable data section of GRB.exe, prop count <= 4096, class hash `[ti+0x2C]` == the catalogue's;
5. `ObjectId(obj)` == the id (or undeterminable: then logged as "not cross-checked").
Before each write pass the record is re-checked: same vtable, and `FindObject(id)` still gives the same object. A record
that moved or went away has its tracked values dropped; they are written back on the old object only when it is provably
still that record (vtable, class and object -> id all unchanged), and only for fields inside the object itself (offset +
size within the class's TypeInfo size): the old object's pointers (array data, indirect sub-objects) aren't followed.

**TypeInfo by class hash** (`db::TypeByHash`): the Judy map at `[GRB.exe+50A6080]` (class / struct hash -> TypeInfo;
GRB.exe+224730 uses it for struct sizes). Used for embedded structs.

## 3. Reflection (reflect.cpp)

Layout (the LGE walker GRB.exe+22FA00 uses it the same way; `analysis\wf5_lge2.txt`, `wf7_kinds.txt`):
- TypeInfo: +0x00 property array (0x38-byte entries), +0x28 u64 `(own hash << 32) | parent hash`, +0x30 size, +0x48 parent
  TypeInfo, +0x50 type id, +0x54/+0x56 IsA range, +0x58 factory, +0xC0 u16 property count.
- Property: q0 (+0): low 32 = member type hash, bits 32-46 = fixed array count, bit 47 = 0x60-byte elements (kinds
  0x12-0x16, 0x1C, 0x1E), bits 48-53 kind, bits 55-60 element kind. q1 (+8): offset = `(q1 >> 18) & 0x3FFFF`, bit 17 =
  indirect (`[obj + off + 8] + ((q1 >> 36) & 0x3FFF)`). +0x18 setter, +0x30 flags (`& 0x10` or bit 11: set through a
  setter, no direct address -> read-only here), +0x34 property hash (CRC32 of the name).
- Kinds and sizes (GRB.exe+50A5EA0, u16 per kind): 0 bool 1, 1-3 one byte, 4-5 two, 6-7 four, 8-9 eight, 0x0A float,
  0x0B vec2 8, 0x0C vec3 12, 0x0D vec4 16, 0x0E quat 16, 0x0F 3x3 36, 0x10 4x4 64, 0x11 u64 hash, 0x12/0x1E counted ref,
  0x13/0x16 embedded struct (size `[TypeByHash(type)+0x30]`), 0x14/0x15 object pointer, 0x17 fixed array, 0x18 array
  `{data, u32 count}` (16 bytes), 0x19 enum (4), 0x1A/0x1B 8, 0x1C handle pointer, 0x1D dynamic array `{data, u32 count
  << 16 | flags}` (12 bytes). Signedness of the small ints is inferred from the LGE text parsers (kind 6 parses '-';
  shown as 1/3 u8, 2 i8, 4 i16, 5 u16, 6 i32, 7 u32, 8 i64, 9 u64).
- Editable: bool, the ints, enum (raw int), float, vector / matrix components (floats), and those as array elements.
  Read-only rows: references, handles (shown with the target record's name), setter-only fields, unknown kinds.
- Field paths: `HASH`, `HASH[i]`, `HASH[i].HASH` (8 hex digits per hash, max 8 segments). Since 2026-12-20 also `HASH[i][j]`
  (component j of vector element i: a hash-0 segment) and paths through object pointers the record OWNS (kind 0x14 /
  0x15 with property flag 0x200, e.g. `EB8BCAEE.6A713068`, `DEAFFA31[2].E435F207`): the sub-object is typed by its
  vtable (`db::InspectType`, no id lookup) and the pointer is read on every resolve, so a restore re-resolves through it
  (a replaced sub-object = "moved", never written). `reflect::ArrayCount` gives an array's length for `[*]` patterns.
  `Enumerate` lists owned sub-objects' fields and vector elements' components (All fields, the dump). Flattening: arrays show the
  first 64 elements, struct nesting 3 levels, 4096 rows per record. Rows are sorted by offset (base class first).

## 4. Catalogue and names (generated)

`tools\gen_catalogue.ps1 -Analysis <wf5 folder>` reads the reflection scan of the analysed dump (`types.txt`), the DB
container index (`ai_records.tsv`, `db_objects.tsv`) and the unpacked container (`dbcontainer.bin`, from
DataPC_patch_01.forge entry DBContainerEntry_0X104634F921), and writes:
- `ai_catalogue.inc`: 2,496 records (2026-12-20; 2,256 before) = the 1,685 AI records + 468 config roots + 226 records of the
  classes the Behaviour tab needs (FollowFormation 427EB427, DBFollowSettings 5ED84185, DB_OrderSetting 5DEE4E08,
  DBWeaponUsageData F7C92FE4, sensor shapes A372FA3B / BD284554 / CC9535B2; TM8_* in Teammates / "Positioning", the
  escort ones in Other / "Escort formations") + the curves one hop away (117, incl. the TM8_Overlord_* scoring curves). The
  0.3.0 rows are unchanged (verified by regenerating). Before: 2,256 records = the 1,685 AI records + 468 config roots (DBSoldierConfig 0x2A1FF55D and the
  civilian 0xBEEE7A84 / drone 0x6B56BDE2 / animal 0x4F762778 roots) + 103 curves (XCurve 0x0165AE97) the catalogued
  records reference, one hop (126 XCurves in all with the 23 that were AI records already). Sections: Teammates 129,
  Enemies 1,139, Drones and vehicles 602, Animals 30, Other 356. Grouping rules are in the generator (`Classify`):
  teammate records by name, the order / leader / follow / sync shot classes (unless only other roots use them: then
  they stay out of Teammates), and any record only teammate roots reference; the autofollow configs
  (DBAIFollowConfig_Autofollow*, 0 teammate / 1-22 other users: escorted civilians, VIPs) go to Other / "Escorted allies
  (autofollow)"; enemies by class (aiming, visual / sound detection, perception, reaction, confidence, assault, cover,
  chase and search, target, locomotion, grenades, weapon usage, fighting behaviour, general, config roots). A curve goes
  where the records using it are: their section (Enemies first when mixed) and "<their group> curves" (e.g. Enemies /
  Visual detection curves: the TimeToFill curves; Teammates / Detection curves: Teammate_DetectionSpeed).
- Static users: each root's payload is scanned for the 64-bit ids of catalogued records, and so is the payload of every
  (non-root) record it references (one hop: root -> its visual detection config -> that config's curves) -> per record
  the number of teammate roots (`SC_TGT_Teammate*`, 7) and other roots using it. In the shipped data the teammates have their own
  `_Teammate` records for follow, detection (visual, sound, detector, sound threat, signal), cover, bush, revive,
  locomotion, weapon usage, grenades, target (DBTeammateTargetConfig), health, cheat, toxic gas, usability, camo. They
  SHARE with enemies: DBNpcPerceptionConfig_Default, DBAIReactionConfig_NoReactionPack, DBAITeamsConfig_NoSoloTeam and the
  "No..." disable configs (NoAssault, NoChase, NoApproach, NoInvestigation, NoConfidence, NoStaticDefend, NoVantage,
  NoRetrench, NoSyncShot mark, NoCall, NoAbility, NoEscape, NoHostage, NoItem, NoTurret, NoLoot) plus
  DBNpcFidgetConfig_Default and DBNpcVehicleUsageConfig_Default. Teammates reference no DBSoldierAimingModifierConfig.
  Through one hop also shared: the DBSensorShapeTeamMemberDeath_* perception records (7 / 292) and the
  XCurve_OpticalCamo_VisibilityThreshold_Default curve. The fill-time curves are not shared: Teammate_DetectionSpeed is
  used by the teammates only (7 / 0), the enemy TimeToFill curves by others only (0 / 22-205; the *_Global ones also by
  drone, turret and civilian visual configs).
- Live users: at every discovery the loaded roots' handle members (single handles and handle arrays) are read
  (`ReadHandle` -> id -> record), and those records' own handles one hop further (never through another root). Each
  side's count is max(live, static), so "shared" errs on the safe side.
- `ai_names.h`: 434 `{CRC32, name}` entries for hashes that occur in the AI classes (record classes, their parents,
  embedded struct types, referenced types): class names = a record name or its `_`-prefix whose CRC32 is the record's
  class hash; the game binary's own strings whose CRC32 matched (`hashnames.txt`); and `tools\names_curated.txt`
  (reviewed by hand: the prior analysis' coherent matches and the `-Vocabulary` search hits whose class and neighbours fit
  -- e.g. MaxTargetingRange in DBAITargetConfig, ReviveDistance / CanRevive in DBSoldierRevivalConfig,
  m_fDistance / m_fHeightMax / m_fMarkedBonus / m_fSpreadOffset in DBTeammateOrderManagerSettings). A curated name is
  only used if its CRC32 is an AI hash. Rejected as incoherent: e.g. "MaxSoundDecreasePrecision" (DBAIReactionConfig
  +0x20), "EndSight", "ViewYawLong". Anything else is shown as its hash. Curve names (2026-12-17, a CRC32 search over
  curve vocabulary, all coherent with their place): XCurvePoint (EFF1719C, the point struct, 0x20 bytes),
  previousTangent / nextTangent (E770E959 / 4B41D04B: vec2 +0xC / +0x14 next to `pos` +4, interpolation enum +0),
  isXClamped (E0FAD3BA +0x2C) + minX / maxX (31C09F82 / 234B7BED +0x1C / +0x20), isYClamped (2C50D324 +0x2D) + minY / maxY
  (46C7AF14 / 544C4B7B +0x24 / +0x28) -- the container serialises each bool right before its pair; MinTimeToFill /
  MaxTimeToFill (689BCFFE / 28D4B788: the visual detection config's first two curve-handle arrays, +0x3C / +0x48,
  7 handles each). Still unnamed: the points array (17E626E4, dynamic array of XCurvePoint at +0x10) and the config's
  other two slots FB51F03E / D22F0D26 (+0x54 / +0x60; the shipped data fills them with the *_OutOfScreen curves) and
  the single handles E16A24F0 (+0x70: Scaling_AIDetectionSpeed) / E27C747F (+0x78: OpticalCamo_VisibilityThreshold).

### The visual detection data (from the shipped container, 2026-12-17)

- DBSoldierVisualDetectionConfig (0xC35EBF27, parent 0x5A3932E6, shared with the drone / civilian / autonomous visual
  configs): SuspiciousThreshold[7] / AlertedThreshold[7] (every enemy: 7 x 101 both, i.e. gates rather than speeds;
  teammates 7 x 50 / 7 x 101), CloseRange, and the curve slots above.
- XCurve points as serialised (`key index, header, XCurvePoint hash, pos.x, pos.y, 2 bools, previousTangent, nextTangent,
  interpolation`): MinimumTimeToFill_Idle_GXPU (0, 0.45) (25, 1.5) (60, 2.5) (180, 2.5); MaximumTimeToFill_Idle_GXPU
  0.75 .. 8; Teammate_DetectionSpeed a single point y = 0.1. The tangents are absolute control points (key (25, 1.5):
  previous (21.55, 1.33), next (29.83, 1.74)); every curve has isXClamped = isYClamped = false, min 0 / max 1. x looks
  like the distance in metres, y like seconds (the names say time to fill). Scaling y of the points, both tangent
  handles and minY / maxY multiplies the whole curve, whatever the interpolation (Bezier control points scale with it).

### Curve scales

The detection speed scales (Target::Curves) divide the curves' y: the side's unshared visual detection configs' four
fill-time slots -> handles -> catalogued XCurve records; a curve the other side's configs also point at, or shared by
the users' count, is skipped. Leaves per curve: `17E626E4[i].80D9E6AC[1]` (pos.y), `17E626E4[i].E770E959[1]`,
`17E626E4[i].4B41D04B[1]` (the tangents' y) for every point (max 64), plus `46C7AF14` / `544C4B7B` (minY / maxY). The
thresholds are no longer a scale (single values only).

## 5. Apply engine (engine.cpp)

- **Worker thread**: settings (+ scale normalisation + safe start, below) -> build check -> wait for the id tables
  (`[GRB.exe+5968470]` non-zero, tag 1 or 3) -> 3 s -> first discovery -> loop every ~1 s (woken at once by menu
  changes): rediscovery every 30 s while records are missing (else every 120 s, or when a record moved), every scale's
  targets (master on or off: the menus show the counts), the apply pass, the safe-start marker check, debounced
  settings save, a requested dump.
- **Discovery** runs without the engine lock (reads only), then swaps the record table in under the lock. Logged: found /
  total per section, id-checked, rejected, roots -> references, and (first pass) the first 40 missing records.
- **Overrides** `{record id, field path, value}`: resolved each pass on the live record (`reflect::Resolve`), converted
  per kind (`DoubleToRaw`: ints rounded and range-checked, NaN / inf refused). An override wins over a scale on the same
  field. States per override: applied, master switch off, record not loaded, record moved, field / path errors,
  read-only, value out of range, write refused.
- **Scales** (table `kScales`; float fields / float arrays, or curves; shared records and curves skipped). Labels say
  "(experimental)" where the effect is our guess rather than what the game's own names say:

| Key | Records | Fields (CRC32 names) | Op |
|---|---|---|---|
| TeammateDetectionSpeed | Teammates, DBSoldierVisualDetectionConfig (0xC35EBF27) -> its curves | the y of Teammate_DetectionSpeed (all 28 fill-time handles; y 0.1) | divide |
| TeammateTargetingRange | DBTeammateTargetConfig (0x24747461) | MaxTargetingRange 0x8B8E8A9C (+0x5C, from DBAITargetConfig) | multiply |
| TeammateTeleportDistance (experimental) | DBAIFollowConfig_Teammate only | TeleportDistance 0x0CCD405F (+0x28; 15.0 in the data) | multiply |
| EnemyDetectionSpeed | Enemies, DBSoldierVisualDetectionConfig -> their curves | the y of the MinTimeToFill / MaxTimeToFill (+ out-of-screen) curves | divide |
| EnemyCloseDetectionRange (experimental) | Enemies, DBSoldierVisualDetectionConfig | CloseRange 0x3446C27D (+0xE8) | multiply |
| EnemyAimTime (experimental) | Enemies, DBSoldierAimingModifierConfig (0xA88736F5) | InitialTimeMin 0x23A37A00, InitialTimeMax 0x1FAE4559 (Rifleman 0 / 1, Heavy 1 / 2; the unnamed +0x20 / +0x24 pair repeats them and is not scaled) | multiply |

  Not made a scale (fields unnamed, meaning unknown until the dump / tests): the order timings (DBLeaderOrderSettings_*
  first floats, DBTeammateOrderManagerSettings), DBAIReactionConfig +0x20/+0x24, the gauge thresholds (single values
  only now). They are all reachable as single overrides. Every scale leaf comes from resolving its field path, the
  same resolution a restore repeats. All six scales' leaves are gathered every pass (set or not): an address claimed by
  a teammate record and an enemy record (memory the game shares between them) is skipped (logged once).
- **Originals** per address `{record, object, kind, size, path, original, written, intent, fights, gaveUp}`. Each pass:
  a field that no longer holds the mod's value was written by the game (a reload, LGE): a different value becomes the
  new original, then the mod's value is applied again; if the game rewrites it 3 times within 30 s the mod gives up:
  `gaveUp`, the game's value stays, and every pass takes the game's current value as both original and written (a
  restore then writes nothing; the menus show "the game keeps resetting it (not applied)", `fi.changed` false, the
  status line counts it apart). It tries again only when the user's *intent* changes (an override's raw value, or a
  scale's factor / direction -- never a target derived from the original). A field no longer wanted is put back if it
  still holds the mod's value. A read that fails for a still-wanted field keeps its entry (a passing failure must not
  lose the original). A write `WriteHeap` refuses (the page no longer a writable heap page) drops the entry only when
  nothing of the mod's is at the address: a fresh entry, or one whose current value is its original. An entry whose
  earlier mod value is still in the game (`cur == written != original`: the user asked for another value, or a carried
  original, below) is kept with its original, so the marker stays and master off / Reset / Stop still put it back; the
  new value is tried again every pass. The override's state then reads "write refused ...: the value set before is
  still in the game" (a failure this pass is shown before "applied").
- **Shared memory**: when an address already has an entry for another field (another record, path, object or kind),
  the old field is resolved again: still here = the same memory reached from two records -> while it holds the old
  entry's value, the old entry's original is carried over (else the mod's own value would become the "original");
  moved = the memory belongs to the new field and holds the game's value.
- **Master switch off / Reset / Stop**: put back every value still holding the mod's value, each only after its record
  validates and its field path resolves to the same address and kind again ("the field moved: left to the game"
  otherwise). Nothing at process exit.
- **Safe start** (`bpai_session.lock` in the game folder; rule since 2026-12-17, replacing the old 2-minute timer, which
  missed a crash more than 2 minutes after the values went in -- e.g. when the affected AI spawns later -- and then the
  value came back at every start): the file exists for as long as any mod value is in the game. Armed by any write
  (`ArmMarkerLocked` right before the pass's first `WriteHeap`, so the file is there before the value is), with no time
  limit. `g_markerArmed` is set only after the file was written: a file that can't be written (the folder not
  writable, the name taken by a folder) logs an error (the first time, then at most once a minute) and is tried once
  per apply pass plus once by `CheckMarkerLocked` at the end of every pass while values are in the game, until it is
  written ("written (after N failed tries)"); a file removed from outside while armed is written again the same way.
  Deleted only when
  - nothing of the mod's is left in the game: master switch off, `ResetAll`, Stop (all via `RestoreAllLocked`), and the
    pass check `CheckMarkerLocked` (end of every engine pass, and after `ClearOverride` / `ClearAllOverrides`) when no
    tracked entry is "in the game" (`InGameCountLocked`: not given up and `written != original` -- a value the game
    keeps resetting, or an override equal to the game's value, isn't one);
  - the game window closes normally: `WM_DESTROY` of the top-level game window in input.cpp's WndProc subclass ->
    `api::NoteCleanExit()` (under the engine lock: disarm, note the time, one log line). A crash never sends
    `WM_DESTROY` (the process just ends). Guard against a window the game re-creates mid-session: `input::Subclass`
    calls `api::NoteGameWindow()` every time it takes a game window; with a clean-close note pending and values in the
    game the marker is written again at once ("the game made a new window after its window closed ... written
    again"), and the note is cleared either way. If the menu never takes a new window (its Present hook or the subclass
    failed, or the game draws elsewhere) and the engine still runs with values in the game `kRearmAfterCloseMs` (10 s)
    after the note, `CheckMarkerLocked` writes it ("the game still runs 10 s after its window closed ... (a new
    window?)"); any write after the note re-arms at once. While a note is pending the pass's retry above stays off (no
    marker is the point).
  Found at the next start (`LoadSettingsLocked`): deleted, the master switch is forced off and saved, the values kept,
  `SafeStartNote()` set for the Main page (cleared when the switch is turned on); with the switch already off it is
  only removed (a log note). So after a crash while AI Tuner values are in the game, the next start has the master
  switch off with the values kept, except for the edges below. Known edges (README "If the game crashes" lists the
  same, in plain words):
  - a crash that destroys the game window first looks like a clean close: a crash after the window closed (late in a
    normal quit), or a crash handler that destroys the game window before the process ends;
  - a normal quit whose process lives on more than 10 s after its window closed gets the marker back (a needless safe
    start; the log line above says so);
  - a re-created window: from the old window's `WM_DESTROY` until the menu takes the new one (the game's own
    re-creation time, the first Present on the new swap chain, then up to one overlay-thread poll, ~33 ms) -- or 10 s
    when the menu never takes it -- there is no marker, so a crash in that gap looks like a clean close;
  - ending the game from outside (Task Manager) while values are in counts as a crash (on purpose);
  - untested in the game: that Breakpoint's normal quit destroys its window (`bpai.log`: "safe start: the game window
    closed normally" at quit). If it doesn't, every start after a session with values in is a safe start (the switch
    off, the Main page note) although the game didn't crash -- needless, on the safe side, not a crash each time.
- **Logging**: `set <record>.<field> old -> new (override | scale X)`, `restored ... (reason)`, `changed by the game`,
  `record moved / went away`, at most 24 change lines per pass.

## 6. Settings file (settings.cpp)

`bpai_settings.ini` next to GRB.exe, rewritten atomically (temp + rename), at most every 0.5 s while the engine runs:
`[General] Enabled, Hotkey (Ctrl/Shift/Alt + F1-F24, letters, digits, Insert, Home..., 0xNN), LogLevel, VrTab, MenuScale
(0.5-2), MenuGamepad, BlockGameInput`;
`[Scales] <key>=<value>` (1 = absent); `[Overrides] 0x<id>:<path>=<value> ; <record>.<field names>`. Unknown lines are
ignored (and noted in the log). At load the engine normalises `[Scales]` (`settings::NormalizeScales` with the scales'
limits): keys matched in any case and stored under the scale's own key, values clamped to the slider range, unknown
keys, non-numbers and 1 dropped; each change is a log line.

## 7. Dump (`bpai_configs.txt`)

`api::RequestDump()` (on the engine thread) or `api::WriteDump()`. Per found record: section / group, name, id, class
(name and hash), address, vtable RVA, users (teammate / other, live or static), SHARED, id cross-check; per field:
offset (or `@address` through a pointer, `(setter)`), name or hash path, kind, value, `mod: original x (source)` when the
mod changed it (`mod: the game keeps resetting it` when given up), and the field path in `[...]` for overrides. Then every record not found. A dump of everything is a few
MB; reading happens without the engine lock on a snapshot.

## 8. API for the menus (`bpai_api.h`)

Thread-safe (one SRW lock). State and `StatusText()`, `ChangeCounter()` (redraw when it changes), master switch and
`SafeStartNote()`, `NoteCleanExit()` (the game window's `WM_DESTROY`, from input.cpp on the window's thread: the
safe-start marker removed, section 5), `NoteGameWindow()` (input.cpp's `Subclass` took a game window, on the overlay
thread: after a clean-close note with values in the game the marker is written again at once, section 5),
catalogue (`RecordCount/GetRecord/FindRecord`, sections), fields of a record (`GetFields`, `ReadField`), overrides (set /
clear / clear all / list with states), scales (`ScaleCount/GetScale/SetScale`), `ResetAll`, dump (`RequestDump`,
`DumpNote`, `WriteDump`), menu settings (hotkey, log level, VR tab, menu scale, controller, input blocking), names (`NameOfHash`, `PathLabel`), and (2026-12-20) the Behaviour tab: rows with their values / effect texts / counts (`GetBehaviourRow`), `SetBehaviourValue`, profiles (names, active, cycle, copy, rename, reset / delete) and the next-profile key. `GetFields`
reads game memory (a few ms for a big record): call it when a record is opened, not every frame.

## 9. Known limits and open questions

- **Meaning of most fields is unverified.** Names are CRC32 matches; the scales' effects need in-game A/B tests (see the
  test plan below). The dump's values (e.g. 7 x 50 / 7 x 101 thresholds) are the starting point. Open: whether the game
  reads the fill-time curves live (the XCurve object holds only its points and range, no cached table) or caches them
  per NPC at spawn; which gauge stage each of the 7 slots is; what x is (distance in metres is the likely reading).
- **SteamVR tab vs the VR mod's shutdown.** openvr_api changes the init token only after its cleanup, so a shutdown in
  progress can't be seen from outside. The tab therefore takes Breakpoint VR's session lock (section 11). The VR mod
  has it since 2026-12-17 (src\dll\vr_runtime.cpp "OPENVR SESSION LOCK"): `CreateMutexW(nullptr, FALSE,
  L"Local\\BPVR_OpenVR_<pid>")` made before its first `VR_InitInternal2` (`SessionLockHandle`, on the first
  `SessionLock`), held around `VR_InitInternal2` and around both `VR_ShutdownInternal` calls (`LockedShutdown`: the
  early one after a failed IVRSystem / IVRCompositor, and the one at the end of `RunSession`). Its wait is bounded
  (2 s, then it goes ahead without the lock and logs "SteamVR session lock: not taken within 2 s"), so the lock is no
  hard guarantee: a tab batch held longer than 2 s could still overlap the VR mod's `VR_InitInternal2` /
  `VR_ShutdownInternal`. The tab therefore keeps its batches to a few SteamVR calls: the overlay's events are queued
  inside a batch and the menu handles them after it is released (a click there can run `RestoreAllLocked`, a settings
  save...), and the menu is drawn with no batch held. What remains is a SteamVR call inside a batch that itself stalls
  for more than 2 s (a hung vrserver); the VR mod's log line above would show it. (src\dll vr_runtime.cpp's own
  comment says "can never overlap"; with the bounded wait that holds only for batches under 2 s.) The VR mod
  holds it around `VR_ShutdownInternal` only, not its own teardown (its dashboard / HUD overlays): that teardown
  doesn't touch the tab's overlays, which end with the session in `VR_ShutdownInternal`. With an older Breakpoint VR
  build (no mutex) the tab still works with short checked batches (a re-probe through openvr_api's own lock right
  before each) and a call already in flight when the VR mod's shutdown starts remains possible: the log and the
  Options page say so ("quit the game before you quit SteamVR").
- **Change notifications.** For some objects LGE calls a property-changed callback after writing (the per-kind writers
  GRB.exe+201A00 and siblings: `[holder+0x10](holder - offset, hash, 1)`); the mod can't (no calls into the game). Values the game derives
  or caches when a record loads, or when an NPC spawns, may only take effect for newly spawned AI.
- **Co-op**: AI is host-simulated (AI migration / sync strings); a client's changes do nothing to it. AI teammates are
  solo-only.
- **Lock-free reads**: the game's id maps are read without its lock; a node freed mid-walk can only give a wrong or no
  object, which validation rejects. There is a tiny window between the last validation and a write; DB records are
  long-lived data, the same assumption LGE relies on (it writes under the DB lock).
- **Records not found**: some catalogued records may never load (mission-specific, PvP, `[DoNotUse]`); the first pass
  logs them and the dump lists them all.
- **Fox7 / S0A plugin loading**: untested; the DLL needs nothing but `LoadLibrary`.

## 10. Tests

`tests\build_tests.ps1` builds and runs everything offline (exit 0 = all passed):
- `aimod_tests.exe` (132 checks; +2 for the profile sections of the settings round trip, 2026-12-20): synthetic Judy tries with every node family and the game's own offset tables, root
  leaf, BranchL/B/U, Leaf3/4/7, LeafB1, immediates, DCD mismatches; reflection on synthetic TypeInfos and objects incl.
  the vtable-slot-5 getter pattern, parent chain, fixed / dynamic arrays, vectors, setter-only fields; path parsing;
  value conversion; the write guard refusing image, read-only and low addresses; page-checked reads (a no-access image
  page and a heap guard page read as false with a vectored handler counting zero exceptions); `CodeLooksHooked`;
  `NormalizeScales`; settings round trip; catalogue, names, the curves' sections / users, autofollow out of Teammates.
- `engine_tests.exe` (163 checks; 2026-12-20 `TestBehaviour`: umbrella x row on the fill-time curves, an override winning over a row, a row winning over the old slider, a profile switch putting back what the new profile does not change and re-applying, master off, "Game default" never edited, copy / rename / delete / reset of profiles, `HASH[i][j]` paths): engine.cpp with `BPAI_TESTS` (a test interface `bpai::enginetest`; db test lookups for
  objects by id and TypeInfos by hash) on synthetic records from the real catalogue: an override on an array element
  whose buffer the game replaces is never written through the old address (on the next pass nor on master off); a value
  the game resets 3 times is given up, reported as such, its later game value becomes the original and master off
  writes nothing, a new user value tries again; two records sharing a buffer keep the game's original when the other
  record's value takes the address over; the detection speed scales divide / multiply every y of the fill-time curves
  (points, tangents, minY / maxY; x untouched), and a curve the enemy config starts using too is let go and put back;
  the safe-start marker (not armed with the master switch off; armed by a write, with its text, and kept pass after pass
  with no time limit; gone on `NoteCleanExit`, not back within 10 s, back 10 s after it while the value is still in the
  game, at once on a write after it, and at once on `NoteGameWindow` after it (the pending note cleared; nothing without
  a pending note, nothing with no value in); removed from outside: written again by the next pass; its name taken by a
  folder: not armed, tried again every pass and on `NoteGameWindow`, written once the folder is gone with no new write;
  nothing back 10 s after a clean close with no value in; gone on master off, Reset all, a value given up and a value
  cleared; no marker for an override equal to the game's value) and a leftover marker turning the switch off at load
  (values kept) with the `[Scales]` normalised; refused writes (the config page made read-only with `VirtualProtect`):
  a new value refused where the mod's earlier one is in the game keeps the entry and its original, the marker stays,
  the override reads "write refused ...: the value set before is still in the game", it goes in once writable, and
  master off / Reset all put the game's value back after a refused pass; a refused fresh write tracks nothing and
  leaves no marker.
- `ui_preview.exe` (54 checks; 2026-12-20: the Behaviour page with the real rows and presets -- a row's Right step, "My profile" made from "Game default", the effect text, the cluster slots text, the profile row cycling, page indices shifted by the new tab): the menu with a fake `ui::Source` (the real catalogue's records, made-up fields): every
  page drawn to `build\tests\preview_*.bmp` / `.png` (flat 1200 x 760 and the VR tab's 1800 x 1140), and driven by
  mouse (master switch, tabs, the All fields picker), keyboard (focus walk, Left / Right steps, Delete reset, typed value
  + Enter, a typed non-number then Set setting nothing, Ctrl+Tab, page digits, the two-click Reset all, the hotkey
  capture with modifiers, Esc) and controller navigation (`Navigate`), each effect checked on the fake; the tab's own
  on / off switch can't be reached from the VR host; the safe-start note.
- `overlay_test.exe` (77 checks) on this machine's real D3D11 / DXGI / DirectInput: a "game" swap chain whose Present
  table entry an earlier hook owns; Install chains to it; no menu = untouched frame; the menu image and the pointer land
  at the right pixels (also with a back buffer 2x the client); the game's render target, viewport and blend state are
  the same afterwards; suppressed / hidden draw nothing; Uninstall restores the earlier entry. A subclassed window: the
  Ctrl+F10 key-down is taken (a repeat gives no second event, F10 without Ctrl passes), capturing + blocking queues
  mouse / buttons / wheel / keys / text and keeps them from the window (key releases pass), capturing without blocking
  passes them on. The clean-close note (a counting stub for `api::NoteCleanExit`): once for the top-level window of a
  subclassed child when it is destroyed, none for an earlier game window still subclassed, none for a child destroyed
  inside its top-level window (then one for that top-level window), one for a top-level game window subclassed after a
  child whose top-level window still exists (none for that older one), none for a window never subclassed. The
  new-window note (a counting stub for `api::NoteGameWindow`): one per window `Subclass` takes, none for a destroyed
  window (not taken).
  DirectInput: both device tables hooked, a mouse and a keyboard read (state and buffered) through them, blocked state
  reads come back empty, the tables and the window proc go back on Uninstall.
- `coexist_test.exe vr-first` / `vr-last` (23 / 20 checks): the overlay's table entry together with a MinHook hook on
  Present placed the way Breakpoint VR places it (hooks.cpp `InstallPresent`), in both orders: each Present runs the
  "VR" detour once, the menu draw once and the real Present once; with the VR mod first the overlay sees the hooked code
  (`PresentCodeHooked`, what the UI thread waits for) and the VR detour sees the menu already in the image. After
  `Uninstall` the "VR" detour still runs every frame in both orders (vr-last: the entry stays on our hooked function)
  and the menu no longer draws.
- `proxy_smoke.exe`: loads build\version.dll in a non-game process: forwarded exports agree with System32, the KERNEL32
  forward works, `BpaiVersion` 0.4.0, the engine stays passive and logs nothing.

Not covered offline: the SteamVR tab (needs SteamVR initialised by the VR mod in the process), the controller (needs a
pad), and everything in the game itself.

In game (not yet run):
1. Start solo; `bpai.log`: "build check OK", "records: N of 2153 found", "menu: ... subclassed", "menu: DirectInput: 2
   device table(s) hooked", "menu: Present: table entry -> ..." and "in-game menu: the game's frames reach the overlay".
2. Ctrl+F10: the menu over the game, "in-game menu: first drawn into the back buffer"; the pointer follows the mouse,
   the camera doesn't turn, clicks don't fire; Esc closes. Options shows "ready".
3. Main: Write AI configs; check DBAIFollowConfig_Teammate TeleportDistance 15 on the Teammates page; in
   bpai_configs.txt check MinimumTimeToFill_Idle_GXPU's points (`17E626E4[i].pos`: (0, 0.45) (25, 1.5) ...) and the
   Fighter config's MinTimeToFill handles pointing at it. The slider notes should read "N curve(s) of M config(s)".
4. Master on, Enemy detection speed 0.5 -> "set MinimumTimeToFill_Idle_GXPU.17E626E4[0].pos[1] 0.45 -> 0.9 (scale
   EnemyDetectionSpeed)" lines; A/B: crouch in the open at ~25 m and time the detection gauge at 1 and at 0.5 (fresh AI:
   fast travel or a new area). Master off -> "restore (master switch off): N of N put back".
5. All fields: pick a teammate record, a value, type a number, Set; Changes lists it "applied". Type "1e-", click Set:
   nothing set, the box shows the error.
6. With Breakpoint VR and SteamVR: the flat menu stays hidden, the dashboard shows the "AI Tuner" tab, laser clicks work;
   the log says the tab's calls are made under Breakpoint VR's SteamVR session lock. Turn the tab off from the flat menu
   (Ctrl+F10 works again while SteamVR runs). Quit SteamVR while the game runs: the tab goes ("its SteamVR session
   ended"), no error; the VR mod's log has no "SteamVR session lock: not taken within 2 s".
7. Quit and restart: settings kept. With values on, quit the game normally: `bpai.log` ends with "safe start: the game
   window closed normally: bpai_session.lock removed", the file is gone, and the next start has the switch on. Then with
   values on, end GRB.exe in Task Manager (a stand-in for a crash), any time after the values went in: restart: "safe
   start" in the log, the Main page note, the switch off, the values kept. Also check a display-mode change in the
   game's options (a re-created window?): if "the game window closed normally" shows up mid-session, "the game made a
   new window after its window closed ... written again" should follow at once (with "menu: game window ...
   subclassed"), or "the game still runs 10 s after its window closed" 10 s later if the menu didn't take the new
   window.

## 11. Menus (in-game overlay + SteamVR tab)

### Threads and start

`ui::Start()` runs from the engine thread right after the settings are loaded (GRB.exe only, one engine per process),
before the build check, so the menus show the status even on a wrong build. Two threads:
- the **overlay thread** (`ui.cpp`): finds the game window, installs the hooks, runs the flat menu;
- the **SteamVR tab thread** (`vr_tab.cpp`): its own `ui::Menu` and canvas.
Each thread owns its `Menu` (not thread-safe by design); both reach the engine only through `ui::ApiSource()` (the
thread-safe `bpai::api`). `ui::Stop()` (from `api::Stop`, i.e. `BpaiStop`) ends both, then restores the hooks where
they are still ours. At process exit nothing is done for the UI.

### The menu (`ui_menu.cpp`, `ui_canvas.h`, `ui_source.h`)

- Immediate mode: every `Draw` lays the current page out again from the engine's state and records the clickable items
  (`Item`: rect, the part inside its scroll pane, help line, activate / adjust(+-1, +-2) / drag(0..1) / reset). Design
  units 1200 x 760, the `Canvas` (a 32-bit top-down DIB section, GDI, Segoe UI) scales them: flat = the window's
  height / 1080 x Menu size (capped to fit the window, 0.3-3), VR tab = 1.5.
- Pages: Main, Behaviour (2026-12-20, section 12), Teammates, Enemies, All fields, Changes (single values + sliders off 1), Options. Every key of
  `bpai_settings.ini` is reachable: Enabled (title bar + Main), Hotkey (presets + capture), LogLevel, VrTab,
  MenuScale, MenuGamepad, BlockGameInput (Options), [Scales] (Main / Teammates / Enemies / Changes), [Overrides]
  (Teammates / Enemies / All fields / Changes).
- Teammates / Enemies: groups (catalogue order; teammate Follow, Orders, Detection, Detection curves, Target, Revive,
  Sync shot open at first) -> records (found only, unless "show not loaded"; tags SHARED, and on the Teammates page "not
  used by teammates" when only other roots use it; the help and the open record say "used by N teammate / M other config
  root(s)", live or from the game's data) -> the record's editable value fields whose every path hash has a CRC32 name
  (`NameOfHash`); an XCurve record gets a note pointing at All fields for its points. Steps: floats 1-2-5 of 5 % / 25 %
  of the game's value (0.1 / 1 when 0); ints 1 and 1-2-5 of 25 % (min 2); bools a toggle. Each change = `SetOverride`
  (a single value).
- All fields: section < >, groups / records (left), every `FieldInfo` row (middle; read-only rows dim, references show
  their target), the editor (right): pending value with steps, x0.5 / 0.9 / 1.1 / 2, game / 0 / 1, typed entry (flat:
  WM_CHAR digits . - + e, ',' -> '.'), Set (`SetOverride`), Clear (`ClearOverride`). A typed text that doesn't parse sets
  `textError` (shown in red in the box, Set reads "Set (not a number)" and sets nothing) until a new value is typed or
  picked -- a click on Set first ends the typing in `MouseDown`, so the Set handler checks the error, not just the text.
- Main: the safe-start note (when set) above the master switch; the memory-only / persistence / crash notes; the sliders
  with "(experimental)" in the label where the effect is our guess.
- Data refresh: records every 3 s or 0.7 s after `ChangeCounter` moved; a record's fields when opened, then every
  1.5 s or 0.3 s after a change (`GetFields` is a few ms); unused field caches dropped after 30 s. `NeedsRedraw`:
  input, 500 ms, or the counter moved.
- Two-click confirm for Reset all and Clear all single values (4 s). Messages (5 s) and the hovered / focused item's
  help in the footer.
- Stale items: an action marks the item list stale; the next input event lays the page out again first (on the last
  canvas), so two clicks between draws never act on the same captured value.
- Keyboard / controller: a focus walk over the focusable items in draw order (scrolls the pane to show it); slider and
  field rows take Left / Right (Ctrl = big) and Delete (reset), their own -/+ buttons are mouse-only.
- Sliders are logarithmic (1 in the middle of 0.25-4), snapped to the step. The host keeps the menu's size while a
  slider / scroll bar is held (`Dragging`), so the Menu size slider doesn't move under the pointer.

### In-game overlay: Present (`overlay.cpp`, `shaders\overlay.hlsl`)

- Install order (ui.cpp): the game window up for 5 s (`EnumWindows`: largest visible top-level window of the process,
  >= 640 x 360) -> DirectInput tables -> `overlay::Prepare`: a throwaway `D3D11CreateDeviceAndSwapChain` (d3d11.dll as
  the game loaded it, `GetProcAddress`: no import) on a hidden 64 x 64 window gives the swap chain class's table; it must
  lie in a loaded module that isn't GRB.exe. -> With a dxgi.dll that isn't System32's (Breakpoint VR's proxy), wait up
  to 60 s until the Present code the table points at starts with a jump (E9 / EB / FF 25 / 48 B8 .. FF E0: the VR mod's
  MinHook in place) -> `overlay::Install`: `VirtualProtect` the 8-byte entry, store the current target, swap in
  `PresentHook` (`InterlockedExchangePointer`), restore the protection.
- Chaining: game -> table -> `PresentHook` (our draw) -> the previous target (the VR mod's hooked code, the Steam /
  Ubisoft overlays' hooks, the real Present). If the VR mod reads the table after us it MinHooks `PresentHook` itself:
  then its detour runs first and its trampoline runs us. Both orders are tested (`coexist_test`). Our draw needs no
  hook order: it only runs when the VR mod is not rendering in VR.
- Per Present (`DXGI_PRESENT_TEST` skipped): note the output window and buffer size; nothing else unless a menu image is
  shown and SteamVR isn't active. Then: the device from the swap chain (not D3D11: logged once, nothing drawn); our
  objects made once per device (VS / PS from fxc headers, a 48-byte dynamic CB, linear clamp sampler, alpha blend with
  RGB write mask (the back buffer's alpha untouched), no cull / no scissor, depth off, a 32 x 32 BGRA arrow); the menu
  image uploaded to a dynamic B8G8R8A8 texture only when its sequence number changed; a render target view on
  `GetBuffer(0)` made and released each frame (no reference kept across frames, so `ResizeBuffers` never fails).
- State: everything the draw touches is saved and put back (imgui's DX11 list: scissors, viewports, rasterizer, blend +
  factor + mask, depth-stencil + ref, PS SRV 0 / sampler 0, VS / PS / GS / HS / DS with class instances, VS / PS CB 0,
  topology, input layout; plus the render targets + DSV (restored with only as many slots as were bound) and the
  predicate). Vertex / index buffers aren't touched (no input layout, `SV_VertexID`).
- Two draws, 4-vertex triangle strips (`Draw(4, 0)`; not 6 vertices: Breakpoint VR's hudeye treats 6-vertex draws into
  the back buffer as its final composite): the menu at 97 % opacity, the pointer with its own alpha. The client rect ->
  buffer mapping is a plain scale (the VR mod's render scale makes the buffer 2x the window).
- Output encoding by the back buffer format: UNORM as is; `_SRGB` -> linearised (the view encodes again); FP16 ->
  scRGB at 200 nits; R10G10B10A2 on an output whose `DXGI_OUTPUT_DESC1.ColorSpace` is G2084 / P2020 -> HDR10 PQ at
  200 nits (re-checked every 5 s).
- `Uninstall` puts the entry back only if it is still ours and our function's code isn't hooked (`CodeLooksHooked`;
  else ours stays and passes through, e.g. Breakpoint VR read our entry after the 60 s wait ran out and MinHooked
  `PresentHook`: restoring dxgi's Present would cut its detour out of every frame), waits up to 200 ms for a Present
  in flight; the GPU objects are left (the module is pinned). The DirectInput entries the same way.

### In-game overlay: input (`input.cpp`) and the overlay thread (`ui.cpp`)

- WndProc subclass of the swap chain's window (and its top-level window when it is a child): the previous proc is a
  window property (`bpai_wndproc`), removed at `WM_NCDESTROY`. The hotkey's key-down (exact Ctrl / Shift / Alt from
  `GetKeyState`, repeats ignored) is always taken (event `Hotkey`), its `WM_SYSKEYUP` too (a plain F10 would enter the
  window menu). While capturing: key-downs (not Alt+F4), WM_CHAR, mouse moves / buttons / wheel and WM_INPUT mouse data
  become events; with blocking they don't reach the game's proc (WM_INPUT goes to `DefWindowProc` for clean-up); key
  releases always pass. `WM_DESTROY` of the top-level game window (the subclassed window, or its top-level window when
  that one is subclassed too: a child alone may be re-created inside it) calls `api::NoteCleanExit()` before passing the
  message on (the safe start, section 5). `Subclass` sets the top-level window afresh each time (none for a top-level
  window), so an older game window never counts, and calls `api::NoteGameWindow()` each time it takes a window (the
  engine re-arms the marker at once when that follows a clean-close note with values in the game: a re-created window).
- DirectInput (the game reads the mouse through it, FUNCTION_MAP.md): System32's dinput8.dll is loaded (kept), a
  throwaway SysMouse device of `IDirectInput8A` and of `IDirectInput8W` gives the two device tables; slots 9
  (`GetDeviceState`) and 10 (`GetDeviceData`) point at templates that call the original first. The device type comes
  from `GetDeviceInfo` (slot 15), cached per device (16 entries). Mouse (`DIMOUSESTATE` / `2`, or buffered
  `DIMOFS_*`): while capturing, movement / wheel / button changes become events; with blocking the state is zeroed and
  buffered items are dropped except button releases. Keyboard (256-byte state or buffered DIK items): the hotkey is
  detected from it too (VK -> DIK by `MapVirtualKey(MAPVK_VK_TO_VSC_EX)`); with blocking the state is zeroed and
  buffered presses dropped (releases kept). Other devices (pads) untouched.
- The overlay thread polls every 8 ms open / 33 ms closed (woken by input). Hotkey sources: window, DirectInput, and
  `GetAsyncKeyState` when a window of the process is in front; toggles closer than 300 ms are one; all three are off
  while a value is typed or a key is captured (those keys are the menu's). Opens only when the Present hook is in, a
  frame was seen and the AI Tuner tab is not in the SteamVR dashboard (`vrtab::TabShown`; with SteamVR running but the
  tab off or not made, the flat menu is the menu, drawn into the game image); closes when that changes, or when no frame
  was drawn 3 s after opening. Capture (and blocking) only while the menu was drawn in the last 500 ms and the game is
  in front.
- Pointer: window positions when they come (except the client centre while relative motion arrives: a game that
  re-centres the cursor); otherwise DirectInput deltas (raw input deltas only when DirectInput reported none for
  300 ms), x max(1, height / 1080). Buttons and the wheel: one source at a time (the first to report, until quiet for
  3 s), so a click seen by two sources counts once. Our arrow is drawn unless the system cursor is showing and moving.
- Controller (Options, off by default; XInput 1.4 / 1.3 / 9.1.0 loaded on first use): D-pad / left stick move and adjust
  (repeat after 400 ms, every 90 ms), triggers big steps, A / B / X / LB / RB / Start / Back, right stick scrolls. The
  game still sees the pad. (Breakpoint VR's XInput hook only acts while SteamVR runs, when this menu is off.)
- Image hand-off: the canvas is compared with the last image sent; only a different image (or placement) is copied
  to the overlay (SRW lock; the render thread uploads it under the shared lock).

### SteamVR tab (`vr_tab.cpp`)

- Never loads or initialises OpenVR: `GetModuleHandle("openvr_api.dll")` (Breakpoint VR loads it), then about once a
  second `VR_GetGenericInterface(IVRSystem_Version)` -- null until the VR mod's `VR_InitInternal2` -- decides "SteamVR
  active". The flat menu is hidden only while the tab is actually in the dashboard (`TabShown`).
- Every IVROverlay call is made inside a `Batch`: SteamVR's client (`vrclient_x64.dll`) held loaded; Breakpoint VR's
  session lock `Local\BPVR_OpenVR_<pid>` held (only opened here, never created; opened right after the "active" check,
  since the VR mod makes it before its first `VR_Init`; waited for at most 50 ms, else the pass is skipped: the VR mod
  is starting or ending its session; abandoned = the tab is not used again this process); then, right before the
  calls, the session re-checked: the token is still the tab's and `VR_GetGenericInterface(IVRSystem)` -- which takes
  openvr_api's own lock, so it waits while `VR_ShutdownInternal` runs and gives null after it -- still answers. A
  failed check drops the handles without any call (the overlays died with that session). With the VR mod's lock this
  keeps the tab's calls out of its init / shutdown as long as a batch is shorter than 2 s: the VR mod waits at most
  2 s for the lock, then goes ahead without it and logs that (section 9). So inside a batch only SteamVR calls are
  made, a few short ones: (1) `PollNextOverlayEvent` into a queue (up to 64) + `IsOverlayVisible`;
  the menu's `MouseMove` / `MouseDown` / `MouseUp` / `Wheel` / `MouseLeave` run on the queued events after the batch is
  released (a click can run `SetEnabled(false)` / `ResetAll` -> `RestoreAllLocked`, a settings save); (2) after the
  menu was drawn and converted with no batch held, `SetOverlayRaw` only when the image changed. Log lines and notes
  about a batch's result (made, not made, removed, abandoned) are written after it. Poll 15 ms visible, 250 ms hidden or
  without a tab. With an older Breakpoint VR build (no mutex) the same batches run without it: a shutdown that starts
  during a batch can't be seen (openvr_api changes the token only after its cleanup), so batches are short and few.
- Active and the setting on: `CreateDashboardOverlay("bpai.aituner", "AI Tuner")`, 2.5 m wide, mouse input with the mouse
  scale 1800 x 1140, discrete scroll events, a 256 x 256 thumbnail (drawn once at thread start). Errors: retried every
  30 s. The log and the Options page say whether the calls are made under the VR mod's lock ("isn't there -- an older
  Breakpoint VR build without it?" otherwise, with "quit the game before you quit SteamVR").
- Setting off (only from the flat menu: the tab's own switch is disabled, it would take away the menu it is in) or
  Stop: `DestroyOverlay` in a batch (skipped while the VR mod's lock is busy, tried again next pass).
- Not shared with the VR mod: its dashboard's overlay mutex is internal to dxgi.dll, so IVROverlay calls from the two
  mods aren't serialised against each other (vrclient's IPC client is expected to be thread-safe). The session lock
  only orders the tab's calls against the VR mod's `VR_InitInternal2` / `VR_ShutdownInternal` (section 9).

## 12. The Behaviour tab (2026-12-20)

The user, 2026-12-20: "Build it as a separate tab, and ensure that the settings are very human readable. The actual
settings themselves are a bit difficult to parse what they are targeting. It would be good to make these as profiles that
can be swapped between, so snipers can still go to the default assault behavior. For teammates, if we can create squad
clusters, so we can tune individual behavior. Like designate 2 teammates as assaulters and make them stick together as they
assault, that sort of thing." It builds the proposal's menu (PROPOSAL-2026-12-20.md section 3; engine work E1-E5).

### Rows (behaviour.cpp)

`behaviour::Row`: key (the ini key inside a profile), label (game terms), heading, parent (umbrella key), type, op
(Mul / Div / MulX), range / step / default, experimental, description, details (the records and fields: shown only in
the hover / focus help and the log), an effect format (four doubles: new / game value of two bases) and its targets.
`behaviour::Target`: class hash, catalogue section (Teammates / Enemies / any), names (`A|B|Prefix*|!Excluded`), up to two
handle hops (`via[0]` props on the record -> records, `via[1]` on those -> records), the leaves (field path patterns with
`[*]`, or a curve's y / x) and `k` (Distance: metres written = value x k; Switch: the raw value written).

| Heading | Row (key) | Records -> fields | Op | Conf. |
|---|---|---|---|---|
| Enemies - Perception | EnemyPerception | umbrella over the four below | | |
| | EnemySightRange | enemy DBSoldierDetectorConfig 27ABB862 / 6659F264 -> DBSensorShapeCustom 101FFA55 -> XCurve: y | Mul | B |
| | EnemyDetectionSpeed | enemy DBSoldierVisualDetectionConfig fill-time slots -> XCurve: y | Div | A/B |
| | EnemyHearingRange | enemy DBSoldierSoundDetectionConfig 0ECB7703 / 4BC060BA / 2E793430 | Mul | C (exp.) |
| | EnemyCloseAwareness | enemy visual CloseRange 3446C27D; 6thRange spheres 8CC2FC8B (shared 7 / 233: skipped) | Mul | C (exp.) |
| | EnemyFieldOfView (no umbrella) | the sight curves: x (points, tangents), capped at 180 | MulX | B |
| Enemies - Reaction & aim | EnemyReaction | umbrella | | |
| | EnemyAimSpeed | DBSoldierAimingModifierConfig 23A37A00 / 1FAE4559 / 2C5C3B41 / 10510418 | Div | B (exp.) |
| | EnemyReactionSpeed | DBAIChaseConfig MinLatencyDuration / MaxLatencyDuration | Div | A names (exp.) |
| | EnemyEngagementRange | enemy DBWeaponUsageData FiringRangeMax / CE6561E5 | Mul | A names |
| | EnemyAccuracy | XCurve TGT_SpreadDist_Fight / _Idle: y | Div | C (exp.) |
| Enemies - Aggression | EnemyAggression | umbrella | | |
| | EnemyGrenades | enemy DBSoldierGrenadeConfig MinCombatDuration | Div | A name |
| | EnemyAssaultEagerness | DBAIAssaultConfig ArchetypeScore / AssaultCloseRange | Mul | C (exp.) |
| | EnemyChaseDistance | DBAIChaseConfig 86E780B5 / D71E3BE8 | Mul | C (exp.) |
| | EnemyNoAssault / EnemyNoChase / EnemyNoGrenades | CanAssault + CanAutoAssault / CanChase / CanUseGrenade = 0 | Switch | A |
| Teammates - Positioning | SquadSpread | umbrella | | |
| | FollowSpacing | TM8_FollowFormation_Idle_* / Default / Stealth_* / Regroup / InLine / Vanish*: 3B9AE62E[*][0..1], A403BFE9; Stealth ToLeader curve 8D4259DA: x | Mul | B |
| | CombatSpacing | TM8_FollowFormation_Fight_* / Hold_Fight: same; Fight ToLeader curves 8D4259DA: x | Mul | B |
| | HurryBackDistance | TM8_DBFollowSettings_* except _Assault: DEAFFA31[*].E435F207 / .B6514DD1 (owned bands) | Mul | B/C |
| | CoverSearchRadius | DBCoverSearch_*_Teammate 6A713068; every DBLeaderOrderSettings EB8BCAEE.6A713068 / 10460B80.6A713068 (owned) | Mul | B/C |
| | ReturnDistance | DBLeaderOrderSettings_Prudent_* / Regroup* / Retreat* 4040BA46 / 1B80E43D; DBAIFollowConfig_Teammate TeleportDistance | Mul | B |
| | FormationShape | choice; writes 3B9AE62E[0..2] of Idle_* / Default / Stealth_* / Fight_* (below) | base | A (slots) |
| Teammates - Squad clusters | Cluster1-3, ClusterA-C Place / Distance, ClusterGap | feed FormationShape = 5 | | |
| Teammates - Firepower | TeammateFirepower | umbrella | | |
| | TeammateEngagementRange | DBTeammateTargetConfig MaxTargetingRange; WeaponUsageData_NPCTeamMate* FiringRangeMax / CE6561E5 | Mul | A |
| | TeammateSpottingSpeed | DBSoldierVisualDetectionConfig_Teammate fill-time slots -> Teammate_DetectionSpeed: y | Div | A/B |
| | TeammateGrenades | DBSoldierGrenadeConfig_Teammates / _Thatcher MinCombatDuration | Div | A |
| | ShootWhileFollowing | DBLeaderOrderSettings_Prudent_Fight (both) 73C00586 / AFAD18A0 / BCF9155B | Mul | C (exp.) |
| Teammates - Revive | ReviveDistance / ReviveDelay / TeammatesNoRevive | DBSoldierRevivalConfig_Teammate ReviveDistance; Teammates_Revive_Delay y; CanRevive = 0 | Mul / Switch | A / B |
| Cleared hot | ClearedHotReturn (m, game 500) | DBLeaderOrderSettings_Assault_Fight / _NoFight 4040BA46 = X, 1B80E43D = 1.5 X | Distance | B |
| | ClearedHotHurryBack (m, game 500) | TM8_DBFollowSettings_Assault DEAFFA31[2] = 0.75 X .. X, [3] = 1.2 X .. 1.6 X | Distance | B/C |
| | ClearedHotRadius (m, game 40) | TM8_FollowFormation_Assault A403BFE9 | Distance | B |
| | ClearedHotEndDistance (m, game 120) | DB_OrderSetting_Assault 736A03A4[*].m_fDistance (owned conditions; only the distance condition has it) | Distance | C (exp.) |
| | ClearedHotCoverNearYou | Assault_* EB8BCAEE.AF07CCE0 = 1 (enum; game 2) | Switch | C (exp.) |
| | ClearedHotCalm | Assault_* E3CB79F7 = 2 (ESoldierAlertState; game 6) | Switch | C (exp.) |

Correction from the static analysis (below): 4040BA46 / 1B80E43D are not a soft movement leash. +0xE8 is read by the
distance check GRB+27AE170 / +27AE440, which teleports a teammate near its leader (+27A4620) when it is farther than
that. +0xE4 is read live by GRB+276D3A0 (squared). The rows are labelled "brought back to you" accordingly.

### Engine (engine.cpp, `GatherBehaviourLocked`)

- Each pass: overrides first (`want`), then the Behaviour rows, then the old group sliders (`want.count` = skip). A row's
  leaves come from `TargetRecords` (base records by class / section / names; hops via `HandleTargets`; minus shared
  records and, for hops, any record the other side reaches the same way) and `TargetLeaves` (`[*]` expanded with
  `reflect::ArrayCount`; curves: points' pos / previousTangent / nextTangent [1] or [0], minY / maxY for y). Factor and
  Distance rows take float leaves only.
- E1: a leaf belongs to the first row reaching it (`claimed`). Factor: `Desired{isScale, factor = umbrella x row, divide,
  clampMax}`. Distance: raw = value x k (nothing at the game's value). Switch: raw = k while on.
- E2: y multiply / divide and the x-axis op (MulX, `clampMax` 180 for the field of view).
- E3: owned-pointer hops are in `reflect::Resolve` (section 3); the restore path re-resolves (`RestoreOne`,
  `StillResolves`), and `ForgetRecordLocked` never writes through an old record's pointers (outside the object).
- Formation shape (absolute writes, existing elements only): `behaviour::ShapeSlots` gives 3 vec2 (Wedge, Line abreast,
  File, Tight, or the squad clusters). The slots `3B9AE62E[i][j]` (i < min(3, count): nothing allocated) of the shape's
  formations become the BASE of the spacing rows' factor (`Desired.hasBase / base`; `ScaledRaw` uses it instead of the
  original); slots no spacing row takes are written as they are. The original stays the game's value, so a restore
  puts the game's slots back.
- Intents (`Written.intentHasBase / intentBase / intentClamp`): a changed factor, base or cap counts as the user asking
  for something new (the given-up state resets), as before.
- Counts per row (`g_behStats`: records, values, active, skipped shared) for the menus; with the master switch off they
  are refreshed every 5 s without writing. Logs: one summary line per row whose setting changes (`behaviour (profile
  "X"): <label> = <value>: N value(s) in M record(s)`), the pass's `set <record>.<field> old -> new (behaviour <key>)`
  lines (24 a pass at Normal, all of them at Everything), `restored ...`, `behaviour profile: "A" -> "B"`.

### Profiles (settings.cpp, engine API)

- `settings::Data`: `activeProfile`, `profileHotkey` ("None" = off), `profiles` (the user's saved ones). Shipped presets
  (`behaviour::Presets`): Game default (empty), Close support, Overwatch / snipers, Hardcore enemies. A saved profile with
  a preset's name is the edited preset (`ResetProfile` deletes it); "Game default" is never edited (the first change makes
  "My profile" and puts it in effect).
- Ini: `[Behaviour] Profile=, ProfileHotkey=` and `[Profile: <name>]` with one `Key=value ; label` line per row in the
  tab's order, grouped by heading comments (`settings::ProfileLine` layout from the engine). At load: keys matched to the
  rows in any case, values clamped, unknown keys kept; a missing active profile falls back to Game default (logged).
- A profile switch changes `activeProfile` only: the next pass's `want` no longer has the old profile's leaves, and the
  pass's "no longer set" restore puts them back. ResetAll also puts "Game default" in effect (saved profiles kept).
- The next-profile key (ui.cpp): polled with `GetAsyncKeyState` while a window of the game is in front and the menu isn't
  taking text / a key (the game still sees the key); `CycleProfile(+1)`; with the menu closed a 560 x 64 note is handed to
  the overlay for 2.5 s (`overlay::ShowMenu`, no pointer, no input capture), with it open `Menu::Notify`.

### Squad clusters: what the game allows (static analysis 2026-12-20, read-only Ghidra; files analysis\cluster_*)

RVA = Ghidra address - 0x7ff6174c0000. Confidence A unless noted.

- Teammate manager singleton `[GRB+0x5B5F190]` (writable data): +0x358 the current order object (order+0xB0 = handle ->
  the DBLeaderOrderSettings in use), +0x600 DBTeammateManagerSettings_default (= `[GRB+0x5B5F1D0]`), +0x4A0 teammate
  entries (stride 0x20, u16 count +0x4AA; +0x08 an entity reference resolved through a virtual registry call, not a plain
  pointer), +0x4B8 leader entries (stride 0x18), +0x634 state index (5 = none), +0x128 + i x 8 a per-teammate handle to
  class EF2BC10A (gear, not behaviour).
- GRB+2763250 returns the current order's leader settings (else settings+0x1A0); ~40 teammate behaviour functions call it
  live. One current order per manager: no per-teammate order or leader settings.
- GRB+27AD630 (each manager update) picks the follow settings (+0x28/+0x40) and formation (+0x68/+0x70) of the current
  leader settings (indoor variants by GRB+29EEE20; DBTeammateManagerSettings +0x1D8[state] / +0x18[state] override when
  +0x634 != 5 -- per manager STATE, not per teammate) and sets the leader follow component's group channel 0 (GRB+2A19870
  follow settings when different, GRB+2A197B0 formation every time). Channels 1/2/4/6 are the escort / hired-gun groups.
- Formation slot = join order: GRB+2A10620 (add follower) sets follower+0x1C = the follower count. GRB+2A1EC70 copies
  `formation.3B9AE62E[follower+0x1C]` into follower+0x60 (and the 4 DEAFFA31 bands into follower+0x1A0) when a follower
  joins, when the follow-settings handle changes (an order change) and when the leader's mode changes. GRB+29B7620 uses
  follower+0x60 while index < slot count, else the group's point list (why Assault, 0 slots, has no formation). Formation
  +0x74 / +0x78 are read live (GRB+2A370D0, +2A37310). Caveat (C): with the leader mode comp+0x4F0 != 0xB the offset comes
  from the per-mode table 3281BAD4 (empty in every TM8 formation) and the cached offset is not refreshed: the in-game test
  shows whether slots apply in normal play.
- Handle reference counts: +0x8 (GRB+213A80 acquire; release frees at 0 with +0xC at 0, GRB+215F30) and +0xC low 24 bits
  (GRB+214810 acquire; release GRB+22CE60 queues an unload at 0 unless flag bit 26). Setters: interlocked increment of the
  new, exchange, decrement of the old. A plain 8-byte swap leaks one ref on the old record and under-counts the new one:
  a later release by the owner could unload a record still in use. Our own increments / decrements would race the game's
  LOCKed operations. So repointing handles is NOT done.

Verdict, as built:
- Provably safe (heap data writes only) and built: the formation slot positions of the shared TM8_FollowFormation records
  (Formation shape / Squad clusters): slot i = the i-th teammate to join. Applied by the game at the next order / state
  change.
- Plausible, not built (needs more reverse engineering, no proof yet): writing one teammate's cached offset
  (follower+0x60) directly -- the walk from the player entity to its follow component (type 0x4C, IsA 0x62ECE9B0; the
  game's component lookup GRB+278C390 would have to be mirrored as data reads) is not done; the game overwrites it only on
  the events above. Repointing DB handle members (e.g. Assault.5346EEA6 -> Fight_Outdoor): see the ref counts.
- Impossible without hooks or game calls: a different order / DBLeaderOrderSettings / DBFollowSettings / FollowFormation
  per teammate (one per manager / leader group channel, rewritten every update); choosing slots by teammate identity.
- Teammate names: not found statically (leads: M+0x4A0[i]+8 low dword = teammate index; the SC_TGT_Teammate_<Name> roots).
  The cluster rows say "1st / 2nd / 3rd teammate to join your squad".

### Menu (ui_menu.cpp)

Page 1 "Behaviour" (pane kPaneBehaviour; the other pages moved one up: keys 1-7). Profile row (< >), Copy / Rename (flat:
`textName` typing of any printable character, Enter renames, Esc / click elsewhere cancels) / Reset to preset or Delete
(two clicks), the next-profile key (presets, "Set by key press" through the hotkey capture with `captureProfile`; never
the menu's own key). Then per heading: umbrella rows full width, their rows indented 28 units; Factor / Distance =
`SliderRow` (log scale, the reset button at 1 or the game's metres; label width 410), Switch = `ToggleRow` ("OFF = as the
game"), Choice = `ChoiceRow`; the second line is the effect text, the right side the counts; help = description +
"Details: ..." + counts. The SteamVR tab draws the same page (no rename / key capture there). The Main page notes the
profile in effect; StatusText includes it.
