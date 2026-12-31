// vk_rva_table.h -- one build of the VR mod for both GRB.exe (DX11) and GRB_vulkan.exe (Vulkan); the host is chosen at run time.
// GENERATED 2026-12-30 by analysis\vulkan\addr\tools\make_header.ps1 from tools\addr_info.tsv (evidence per entry there and in
// addr\sites.tsv / analysis\vulkan\address_translation.md). Builds: GRB.exe TimeDateStamp 0x64FF3174, SizeOfImage 0x2038E000;
// GRB_vulkan.exe 0x64FF3734, 0x1FBFB000 (linked 24.5 minutes later from the same source revision).
// The mod keeps writing DX11 RVAs (GRB.exe+X, the names FUNCTION_MAP.md uses) as keys. HostRva / HostAddr translate a key for
// the running exe; CanonRva turns an RVA observed in the running exe back into the DX11 key (RVA-keyed tables, persisted keys).
// Nothing here writes anywhere: the only game memory read is the exe's own PE header (Host()).
// C++17, header-only. Needs Base() (game.cpp) and NoteUnmappedRva() (to be added to game.cpp; see the report).
#pragma once
#include <cstddef>
#include <cstdint>

namespace bpvr::game {

uintptr_t Base(); // game.cpp: GetModuleHandleW(nullptr), cached
void NoteUnmappedRva(uintptr_t dx11Rva); // game.cpp: logs once per key that has no Vulkan counterpart

enum class HostBuild : uint8_t
{
    Unknown = 0, // neither analysed build: HostRva is the identity and VerifyBuild fails, exactly as today
    Dx11 = 1,
    Vulkan = 2
};

struct HostIdentity
{
    uint32_t timeDateStamp, sizeOfImage; // FileHeader.TimeDateStamp (e_lfanew + 8), OptionalHeader.SizeOfImage (e_lfanew + 0x50)
    HostBuild build;
    const char* name;
};
inline constexpr HostIdentity kHostIdentities[] = {
    {0x64FF3174u, 0x2038E000u, HostBuild::Dx11, "GRB.exe"},
    {0x64FF3734u, 0x1FBFB000u, HostBuild::Vulkan, "GRB_vulkan.exe"},
};

// The running exe, from its own PE header, read once (thread-safe static).
inline HostBuild Host()
{
    static const HostBuild host = [] {
        const auto* b = reinterpret_cast<const unsigned char*>(Base());
        const int32_t lfanew = *reinterpret_cast<const int32_t*>(b + 0x3C);
        const uint32_t stamp = *reinterpret_cast<const uint32_t*>(b + lfanew + 8);
        const uint32_t size = *reinterpret_cast<const uint32_t*>(b + lfanew + 0x50);
        for (const HostIdentity& id : kHostIdentities)
            if (id.timeDateStamp == stamp && id.sizeOfImage == size)
                return id.build;
        return HostBuild::Unknown;
    }();
    return host;
}
inline bool IsVulkanHost() { return Host() == HostBuild::Vulkan; }
inline const char* HostName() { return IsVulkanHost() ? "GRB_vulkan.exe" : Host() == HostBuild::Dx11 ? "GRB.exe" : "unknown build"; }

struct RvaPair
{
    uint32_t dx11, vk;
};
// 258 entries, sorted by the DX11 RVA. Comment: section, what it is, where the mod uses it (file:line in Files-vulkan\src\dll).
inline constexpr RvaPair kVkRva[] = {
    {0x00082460u, 0x00080310u}, // code   return-false stub (xor al,al; ret): the frame-callback object's slot +0x10 | game:99 game.h:25 stereo:7530
    {0x00214140u, 0x002115E0u}, // code   CreateObject(owner, placement, typeInfo) -- CreateView | game:95 game:213 game.h:21
    {0x002597C2u, 0x00256B32u}, // code   headlight crash site: cmp [rcx],eax in the dword compare GRB.exe+2597C0 | stereo:6834
    {0x004CB1F0u, 0x004E2DD0u}, // code   scene renderer per-view prepare / first init(sceneRenderer, 1) | stereo:6784
    {0x00603FD0u, 0x00645DC0u}, // code   AddView(output, view) -- BODY CHANGED (view-array push inlined) | game:96 game:218 game.h:22
    {0x0060C200u, 0x00616D70u}, // code   CreateOutput(mgr, isWindow, w, h, format) -- BODY CHANGED (GRB.exe+5F22C0 inlined) | stereo:803 stereo:808 stereo:899 stereo:1012 +1
    {0x00611C10u, 0x00657180u}, // code   view type info getter (mov rax,[rip+X]; ret) | game:94 game:210 game.h:20
    {0x0061F750u, 0x00670FB0u}, // code   Output SetRect / SetOutputSize(output, float rect[4]) | game:100 game:37472 game.h:26
    {0x0061FE80u, 0x006713C0u}, // code   View SetCamera(view, &handle) | game:97 game:223 game.h:23
    {0x00623F00u, 0x006798E0u}, // code   View UpdateMatrices(view) | game:98 game:228 game.h:24
    {0x006C83F0u, 0x00707360u}, // code   render path R slot 5 (+0x28): the view's size R+0x598 / +0x59C (featurebank.cpp counter) | master working tree only
    {0x006C8E50u, 0x00707D70u}, // code   render path R slot 21 (+0xA8)(R, scene renderer, ..): a view's set-up start, the froxel Ensure inside (featurebank.cpp BankSlot21) | master working tree only
    {0x006E2F50u, 0x0071AC40u}, // code   render path R slot 9 (+0x48): the view / output / scene renderer (featurebank.cpp counter) | master working tree only
    {0x006E84CBu, 0x0071E056u}, // code   headlight null-skip: return address of the call to GRB.exe+2597C0 in the projected-light code | stereo:6838 stereo:6841
    {0x00714530u, 0x00755DE0u}, // code   render path R slot 6 (+0x30): the serial per-view loop (dead in the job graph; featurebank.cpp counter) | master working tree only
    {0x0071458Cu, 0x00755E3Cu}, // code   return address of R slot 21 in R slot 6's serial loop (featurebank.cpp log) | master working tree only
    {0x00717B80u, 0x00759070u}, // code   render path R slot 17 (+0x88): the per-view job chain (featurebank.cpp counter) | master working tree only
    {0x0071CD4Bu, 0x0075D6A1u}, // code   return address of R slot 21 in RenderStartTask GRB.exe+71CCF0 / vk+75D670 (featurebank.cpp log) | master working tree only
    {0x0076C611u, 0x002DD9C1u}, // code   return address after the engine's per-frame GetClientRect (hooks.cpp filter) | hooks:1089 hooks:1098 hooks:1135
    {0x00A9FF70u, 0x00ABFCD0u}, // code   GetGlobalBoneTransform core(pose, bone, pos[4], rot[4]) | game:102 game:37454 game.h:103
    {0x00AE00D0u, 0x00B00020u}, // code   animation graph variable read(input, hash, &out) | game:16456 game:16457
    {0x00AE1DD0u, 0x00B01D20u}, // code   bone reference: world position(ref, float[4]) | game:15420 game:15485 game:15492 game:15666
    {0x00AE1F40u, 0x00B01E90u}, // code   bone reference: world rotation(ref, float[4]) | game:15420 game:15666
    {0x00AE2EB0u, 0x00B02E00u}, // code   GetGlobalPose(instance) | game:103 game:1047 game.h:115
    {0x00AE8800u, 0x00B08750u}, // code   bone reference valid(ref) | game:15433
    {0x00AF649Bu, 0x00B1650Bu}, // code   return address of call [rax+20h] in the int-variable input wrapper GRB.exe+AF6460 / vk+B164D0 (game.cpp ghyield OnPush: a hip push came through the wrappers) | master working tree only
    {0x00AF65FCu, 0x00B1666Cu}, // code   return address of call [rax+30h] in the flag input wrapper GRB.exe+AF65C0 / vk+B16630 (ghyield OnPush) | master working tree only
    {0x010E3B00u, 0x011049D0u}, // code   2D sound play(desc) | reloadlearn:224 reloadlearn:226 reloadlearn:501 reloadlearn:554
    {0x011BB510u, 0x011DC0B0u}, // code   SetHidden(entity, hidden) | game:93 game:107 game:114 game:32629 +3
    {0x011BB590u, 0x011DC130u}, // code   SetParentHidden(entity, hidden) | game:93 game:108 game:114 game:32629 +3
    {0x01248270u, 0x01268D20u}, // code   QueueGameAction(mgr, id, -2) | game:29497 game:29506
    {0x0124CA45u, 0x0126D4F5u}, // code   asker watch: instruction address (mov eax,[rax]) in GRB.exe+124CA10 | game:34009
    {0x01F0FEDDu, 0x01F3009Du}, // code   GetStance call site -- a JMP (tail call, E9) in both builds, never a return address | game:16669 game:16671 game:16676 game:16693 +5
    {0x020AA220u, 0x020CA450u}, // code   one-argument getter (entity -> object) | game:16823
    {0x020E4FC0u, 0x021051F0u}, // code   dialogue camera service vtable slot 0x420/8 (expected function) | game:14304
    {0x02147170u, 0x021673D0u}, // code   weapon data getter(item) | hudsrc:87 hudsrc:3028
    {0x0214A890u, 0x0216AAF0u}, // code   magazine capacity getter(item, slot) | hudsrc:86 hudsrc:2994
    {0x0224C081u, 0x0226C201u}, // code   GetStance call site | game:16669 game:16671 game:16676 game:16693 +5
    {0x022CD5A0u, 0x022ED6B0u}, // code   the LB launcher action 4A274C8's end, function start (called from its slot +0xE8 GRB.exe+34BC3F0 / vk+34DC120; ghyield) | master working tree only
    {0x022DEAA0u, 0x022FEBB0u}, // code   action class 4846330's end (its slot +0xE8), function start (ghyield: its hip push only undoes its own ADS start) | master working tree only
    {0x022E48E0u, 0x023049F0u}, // code   hold-prop event 0x45 callback (return-address range start) | phonewatch:99 phonewatch:5342
    {0x022E4A01u, 0x02304B11u}, // code   hold-prop event callback end + 1 (range end, inclusive compare) | phonewatch:99 phonewatch:5342
    {0x02332120u, 0x02352230u}, // code   interact fork (action vtable slot +0x130, expected function) | game:3556 game:3561
    {0x0239B6DBu, 0x023BB7FBu}, // code   interact look-dir return address (MASTER WORKING TREE ONLY, game.cpp InteractLookDirHook) | master working tree only
    {0x0239B6E8u, 0x023BB808u}, // code   interact look-pos return address (MASTER WORKING TREE ONLY, game.cpp InteractLookPosHook) | master working tree only
    {0x0295B480u, 0x0297B2B0u}, // code   one-argument getter (driver -> entity) | game:16822
    {0x029CCEC2u, 0x029ECD22u}, // code   GetStance call site | game:16669 game:16671 game:16676 game:16693 +5
    {0x029D2040u, 0x029F1EA0u}, // code   locomotion: move direction(ctrl, ctrl+0xC0) | game:16458
    {0x029D4B60u, 0x029F49C0u}, // code   GetStance(drv) | game:16461 game:16677 game:16694 game:16714
    {0x029D4C10u, 0x029F4A70u}, // code   locomotion: animation speed(ctrl) | game:16460
    {0x029D4CB0u, 0x029F4B10u}, // code   GetStance call site | game:16669 game:16670 game:16676 game:16693 +5
    {0x029D5C30u, 0x029F5A90u}, // code   locomotion: mode(ctrl) | game:16462
    {0x029D5C40u, 0x029F5AA0u}, // code   GetStance call site | game:16669 game:16670 game:16676 game:16693 +5
    {0x029E1EC0u, 0x02A01D20u}, // code   locomotion: desired speed(ctrl, v, dir) | game:16459
    {0x029E1F38u, 0x02A01D98u}, // code   GetStance call site | game:16669 game:16671 game:16676 game:16693 +5
    {0x029E209Eu, 0x02A01EFEu}, // code   GetStance call site | game:16669 game:16671 game:16676 game:16693 +5
    {0x029EDAF0u, 0x02A0D950u}, // code   GetStance call site | game:16669 game:16671 game:16676 game:16693 +5
    {0x02A1E058u, 0x02A3DEB8u}, // code   GetStance call site (SetStance) | game:16669 game:16670 game:16676 game:16693 +5
    {0x02A2430Du, 0x02A4416Du}, // code   GetStance call site | game:16669 game:16670 game:16676 game:16693 +5
    {0x02A333E7u, 0x02A53247u}, // code   GetStance call site | game:16669 game:16670 game:16676 game:16693 +5
    {0x02A3B120u, 0x02A5AF80u}, // code   the character animation driver's stance push, function start (ghyield: its own hip pushes = the game's stance; compared with FunctionStart(caller)) | master working tree only
    {0x02A3B1DDu, 0x02A5B03Du}, // code   GetStance call site | game:16669 game:16670 game:16676 game:16693 +5
    {0x02A3B238u, 0x02A5B098u}, // code   GetStance call site | game:16669 game:16670 game:16676 game:16693 +5
    {0x02A3D1D2u, 0x02A5D032u}, // code   GetStance call site | game:16669 game:16671 game:16676 game:16693 +5
    {0x02A62559u, 0x02A823B9u}, // code   GetStance call site | game:16669 game:16671 game:16676 game:16693 +5
    {0x02FFCCE5u, 0x0301CCB5u}, // code   GetStance call site | game:16669 game:16672 game:16676 game:16693 +5
    {0x031CE28Cu, 0x031EE16Cu}, // code   GetStance call site | game:16669 game:16672 game:16676 game:16693 +5
    {0x0345F670u, 0x0347F300u}, // code   HUD marker update (marker widget slot 53) -- BODY CHANGED (frame 0xE0 -> 0x100) | aermark:67 aermark:263 aermark:272
    {0x0348B64Eu, 0x034AB38Eu}, // code   GetStance call site | game:16669 game:16672 game:16676 game:16693 +5
    {0x034905A0u, 0x034B02E0u}, // code   cover state vtable slot 5 (expected function) | game:14994
    {0x034E9E90u, 0x03509CD0u}, // code   return after the shoulder toggle C call (cover exit) | game:13873
    {0x034E9E97u, 0x03509CD7u}, // code   return after the shoulder restore A call (cover exit) | game:13887
    {0x035042E3u, 0x035240E3u}, // code   GetStance call site | game:16669 game:16672 game:16676 game:16693 +5
    {0x03504BA0u, 0x035249A0u}, // code   GetStance call site | game:16669 game:16672 game:16676 game:16693 +5
    {0x03505249u, 0x03525049u}, // code   GetStance call site | game:16669 game:16672 game:16676 game:16693 +5
    {0x03507068u, 0x03526E68u}, // code   GetStance call site | game:16669 game:16672 game:16676 game:16693 +5
    {0x035072CAu, 0x035270CAu}, // code   GetStance call site | game:16669 game:16672 game:16676 game:16693 +5
    {0x03535DF5u, 0x03555BF5u}, // code   GetStance call site | game:16669 game:16673 game:16676 game:16693 +5
    {0x0353B5B6u, 0x0355B3B6u}, // code   GetStance call site | game:16669 game:16673 game:16676 game:16693 +5
    {0x035418F2u, 0x035615A2u}, // code   GetStance call site | game:16669 game:16673 game:16676 game:16693 +5
    {0x035472C0u, 0x03566F00u}, // code   player shot provider (log label only) | game:12272
    {0x0354E6F5u, 0x0356E335u}, // code   GetStance call site | game:16669 game:16673 game:16676 game:16693 +5
    {0x0354F21Au, 0x0356EE5Au}, // code   GetStance call site | game:16669 game:16673 game:16676 game:16693 +5
    {0x035799A0u, 0x035997E0u}, // code   GetStance call site | game:16669 game:16673 game:16676 game:16693 +5
    {0x0357B5F5u, 0x0359B435u}, // code   GetStance call site | game:16669 game:16673 game:16676 game:16693 +5
    {0x035A8CD3u, 0x035C8B13u}, // code   GetStance call site (movement speed factor) | game:16669 game:16670 game:16676 game:16693 +5
    {0x035DA7B3u, 0x035FA5F3u}, // code   GetStance call site | game:16669 game:16673 game:16676 game:16693 +5
    {0x035F34A6u, 0x036132E6u}, // code   shoulder restore A: mov [rcx+0x18DC],eax (guard-page RIP filter) | game:13887
    {0x035F34D2u, 0x03613312u}, // code   shoulder restore A: epilogue add rsp,20h (resume RIP) | game:13889
    {0x035F3F89u, 0x03613DC9u}, // code   GetStance call site | game:16669 game:16674 game:16676 game:16693 +5
    {0x035FBD11u, 0x0361BB51u}, // code   shoulder setter B: mov [rcx+0x18DC],edx (guard-page RIP filter) | game:13854
    {0x035FBD4Cu, 0x0361BB8Cu}, // code   shoulder setter B: epilogue add rsp,20h (resume RIP) | game:13857
    {0x03603EE0u, 0x03623D20u}, // code   shoulder toggle C(state) -- called | game:15088
    {0x03603F07u, 0x03623D47u}, // code   shoulder toggle C: mov [rcx+0x18DC],eax (guard-page RIP filter) | game:13873
    {0x03613D3Fu, 0x03633B7Fu}, // code   GetStance call site | game:16669 game:16674 game:16676 game:16693 +5
    {0x036148BAu, 0x036346FAu}, // code   GetStance call site | game:16669 game:16674 game:16676 game:16693 +5
    {0x03614945u, 0x03634785u}, // code   GetStance call site | game:16669 game:16674 game:16676 game:16693 +5
    {0x036197D0u, 0x03639610u}, // code   the aim push, function start (driver vtable slot +0x220; ghyield excludes its pushes by FunctionStart) | master working tree only
    {0x03716C80u, 0x03733F80u}, // code   depth-range-blur pass adder (effect vtable slot 8, expected) -- BODY CHANGED | postfx:151
    {0x04526E58u, 0x04544E60u}, // rodata import slot: GetClientRect (protector's original IAT copy) | hooks:1088 hooks:1117 hooks:1129
    {0x0454DFF0u, 0x04569BB0u}, // rodata north axis constant (direction -> heading; logged) | hudsrc:85 hudsrc:4692
    {0x04569920u, 0x04585490u}, // rodata float 30000.0: the stick filter timers' clock ticks a second (moveinertia g_ticksPerS) | master working tree only
    {0x045806B8u, 0x0459C4D0u}, // rodata window / off-screen output class vtable (render backend class: different layout, 0x960 -> 0x9D8 bytes) | stereo:807 stereo:868 stereo:1055 stereo:1072 +4
    {0x0458EF20u, 0x045AA1E0u}, // rodata IK vtable | game:1373
    {0x045D0790u, 0x045EB208u}, // rodata DoF helper 1 vtable (DoF object +0x1B0) | postfx:37 postfx:78
    {0x045D3508u, 0x045EDD08u}, // rodata dynamic-resolution sub vtable (S+0x138) | dlss:129 dlss:1695
    {0x045D3568u, 0x045EDD68u}, // rodata AA block vtable (post-FX X+0x980) | dlss:132 dlss:1687 stereo:975
    {0x045D7C98u, 0x045F38D8u}, // rodata dynamic-resolution settings vtable (S) | dlss:128 dlss:1694
    {0x045D9E40u, 0x045F52F0u}, // rodata post-FX block vtable (main output +0x40) | dlss:131 dlss:1686 stereo:974
    {0x045E1108u, 0x045FC118u}, // rodata TAA cb helper 2 vtable (TAA object +0x470) | taa:44 taa:648
    {0x045E2BD0u, 0x04601660u}, // rodata mesh piece component vtable | game:2576 game:3677 game:3750 game:5333 +30
    {0x045EA6C8u, 0x04605DF0u}, // rodata DoF helper 2 vtable (DoF object +0x210) | postfx:38 postfx:79
    {0x045EE930u, 0x0460BDD0u}, // rodata render path R class vtable (26 slots; R = [[renderer global]+0x10]; featurebank.cpp copies it) | master working tree only
    {0x04645E28u, 0x04663100u}, // rodata animation owner component vtable | game:5826 game:5849 game:7048 game:15364 +6
    {0x04646620u, 0x046638F8u}, // rodata component vtable 4646620 | game:11273
    {0x04646950u, 0x04663C28u}, // rodata clip component vtable | game:18628 game:26664 phonewatch:80 phonewatch:548 +2
    {0x04654960u, 0x04671B98u}, // rodata component vtable 4654960 | game:7048
    {0x0468AF20u, 0x046A80E8u}, // rodata pair component vtable | phonewatch:80 phonewatch:510 phonewatch:548 phonewatch:1304 +3
    {0x046A1368u, 0x046BE540u}, // rodata player entity vtable | game:195 game:5300 game:7023 game:7069 +19
    {0x046BAA80u, 0x046D7C60u}, // rodata input manager vtable | game:29497 game:29522 game:29621 game:29806 +3
    {0x046CAE48u, 0x046E8008u}, // rodata audio event vtable | reloadlearn:221 reloadlearn:430
    {0x046CAF10u, 0x046E80D0u}, // rodata sound B vtable | reloadlearn:221 reloadlearn:430
    {0x046CAFD8u, 0x046E8198u}, // rodata sound C vtable | reloadlearn:221 reloadlearn:430
    {0x047FD4F0u, 0x0481A0C0u}, // rodata options object vtable | game:27654 game:27662
    {0x0480DDC0u, 0x0482A990u}, // rodata dialogue camera service vtable | game:14290 game:14301
    {0x0481BDE0u, 0x048389D0u}, // rodata StateFlowMercenaryBackMenu vtable | game:35315 game:35323
    {0x0481E2F8u, 0x0483AEE8u}, // rodata StateFlowBackMenu vtable | game:35315 game:35322 game:35329
    {0x04845940u, 0x048624D8u}, // rodata action class: base on-foot action | game:3279 game:3300 game:3324 game:3488 +5
    {0x04847B50u, 0x048646E8u}, // rodata action class: short pickup / loot | game:3279 game:3298 game:3324 game:3488
    {0x04848008u, 0x04864BA0u}, // rodata action class: interact / loot | game:3279 game:3297 game:3324 game:3488
    {0x0484B208u, 0x04867DA0u}, // rodata action class: prone (2) | game:3279 game:3282 game:3324 game:3488 +2
    {0x0484B350u, 0x04867EE8u}, // rodata action class: going prone | game:3279 game:3281 game:3324 game:3488 +2
    {0x0484B490u, 0x04868028u}, // rodata action class: prone (3) | game:3279 game:3283 game:3324 game:3488 +2
    {0x0484E0F8u, 0x0486AC90u}, // rodata action class: reload (reload action vtable) | game:3279 game:3304 game:3324 game:3488 +10
    {0x0484E860u, 0x0486B3F8u}, // rodata action class: holster | game:3279 game:3305 game:3324 game:3488 +2
    {0x0484F2A8u, 0x0486BE40u}, // rodata action class: draw | game:3279 game:3306 game:3324 game:3488 +2
    {0x0484FDD0u, 0x0486C968u}, // rodata action class: LB item use (2) | game:3279 game:3295 game:3324 game:3488
    {0x04867588u, 0x04884128u}, // rodata blend node vtable (log label) | game:32958
    {0x04876A80u, 0x04893680u}, // rodata HUD manager vtable | hudsrc:63 hudsrc:1935 hudsrc:5697
    {0x0487E3A0u, 0x0489AFA0u}, // rodata input binding tree node vtable | game:29724
    {0x04886730u, 0x048A3338u}, // rodata weapon stat object vtable | weaponfeel:479
    {0x048869C0u, 0x048A35C8u}, // rodata weapon stat object vtable 2 | weaponfeel:479
    {0x0488D230u, 0x048A9E00u}, // rodata weapon stat object vtable 3 | weaponfeel:479
    {0x048CE330u, 0x048EAEE0u}, // rodata action manager vtable | game:3329 game:3947 game:4225 game:5972
    {0x048CF320u, 0x048EBED0u}, // rodata fire action vtable | game:12846 game:12854 game:12855 game:12941 +1
    {0x048DC478u, 0x048F8FE0u}, // rodata list property value vtable | hudsrc:467 hudsrc:1969
    {0x048E6120u, 0x04902C80u}, // rodata vehicle data vtable | game:6230 game:6343 game:6393
    {0x048E6580u, 0x049030E0u}, // rodata vehicle data sub vtable | game:6230 game:6343 game:6393
    {0x04995F80u, 0x049B1240u}, // rodata action class: LB item use / throw (counted) | game:3279 game:3296 game:3324 game:3488 +3
    {0x0499B578u, 0x049B6800u}, // rodata fire action vtable | game:12846 game:12854 game:12855 game:12941 +1
    {0x049A54F8u, 0x049C0778u}, // rodata action class: directional reaction A (hit / stagger; pushes the hip in its start GRB.exe+31C9190 = vk+31E9070) -- ghyield's log key | master working tree only
    {0x049A5708u, 0x049C0988u}, // rodata action class: directional reaction B (pushes the hip in its start GRB.exe+31C9800 = vk+31E96E0) -- ghyield's log key | master working tree only
    {0x049A5988u, 0x049C0C08u}, // rodata action class: directional reaction C (pushes the hip in its update GRB.exe+31CE200 = vk+31EE0E0) -- ghyield's log key | master working tree only
    {0x049B6DE0u, 0x049D2030u}, // rodata action class: NVG flip | game:30593 game:30745
    {0x049BAA38u, 0x049D5C88u}, // rodata fire action vtable | game:12846 game:12854 game:12855 game:12941 +1
    {0x049C2D08u, 0x049DDF38u}, // rodata agent class: motorbike | game:6229 game:6300 game:29788
    {0x049C4058u, 0x049DF288u}, // rodata agent class: non-land vehicle | game:6229 game:6300 game:29788
    {0x049C50A0u, 0x049E02D0u}, // rodata agent class: land vehicle | game:6229 game:6300 game:29788
    {0x04A0C7B8u, 0x04A27A08u}, // rodata 3D marker widget vtable (61 slots) | aermark:66 aermark:261 aermark:289 aermark:323 +1
    {0x04A107A8u, 0x04A2B9F8u}, // rodata 3D marker widget subclass vtable (61 slots) | aermark:66 aermark:261 aermark:289 aermark:323 +1
    {0x04A1AC88u, 0x04A35ED0u}, // rodata fire action vtable | game:12846 game:12854 game:12855 game:12941 +1
    {0x04A1F858u, 0x04A3AAA0u}, // rodata cover group vtable | game:14389 game:14517 game:14518
    {0x04A1F8C8u, 0x04A3AB10u}, // rodata cover group vtable | game:14389 game:14517 game:14518
    {0x04A1F938u, 0x04A3AB80u}, // rodata cover group vtable | game:14389 game:14517 game:14518
    {0x04A1FAE0u, 0x04A3AD28u}, // rodata cover state vtable | game:14406 game:14412 game:14454 game:14560 +2
    {0x04A1FB50u, 0x04A3AD98u}, // rodata cover group vtable | game:14389 game:14517 game:14518
    {0x04A1FBC0u, 0x04A3AE08u}, // rodata cover group vtable | game:14389 game:14517 game:14518
    {0x04A1FC30u, 0x04A3AE78u}, // rodata cover group vtable / near-cover state vtable | game:14389 game:14517 game:14518 game:14560 +2
    {0x04A27250u, 0x04A42490u}, // rodata action class: LB item use / throw (sibling) | game:3279 game:3285 game:3324 game:3488 +2
    {0x04A274C8u, 0x04A42708u}, // rodata action class: LB item use (launcher / bandage / syringe) | game:3279 game:3294 game:3324 game:3488 +5
    {0x04A280A0u, 0x04A432E0u}, // rodata action class: LB item use / throw | game:3279 game:3284 game:3324 game:3488 +3
    {0x04A2BA68u, 0x04A46CD8u}, // rodata focus module vtable | game:30829 game:30889 game:30906 game:30991
    {0x04A2C198u, 0x04A47408u}, // rodata the move node's stick filter class at node+0x140 (moveinertia kFilterVt) | master working tree only
    {0x04A2C1F8u, 0x04A47468u}, // rodata HBT node class MotionMatchingMove: the player's on-foot move (game.cpp moveinertia kNodeVt[0]) | master working tree only
    {0x04A2CAC0u, 0x04A47D30u}, // rodata HBT node class MotionMatchingMove, variant (only slot +0x138 differs; moveinertia kNodeVt[1]) | master working tree only
    {0x04A2D570u, 0x04A487E0u}, // rodata player handler vtable (shot delegate) | game:12543 game:15118
    {0x04A2E4E8u, 0x04A49758u}, // rodata cover group vtable | game:14389 game:14517 game:14518
    {0x04A2E558u, 0x04A497C8u}, // rodata cover group vtable | game:14389 game:14517 game:14518
    {0x04A303B8u, 0x04A4B5F0u}, // rodata cover controller vtable | game:14560 game:14942
    {0x04A328E8u, 0x04A4DB20u}, // rodata fire action vtable | game:12846 game:12854 game:12855 game:12941 +1
    {0x04A32F18u, 0x04A4E150u}, // rodata action class: jump / vault | game:3279 game:3280 game:3324 game:3488 +2
    {0x04A38CA8u, 0x04A53ED8u}, // rodata reload action vtable 2 | game:15305 game:15318 game:15824 game:17412
    {0x04A39150u, 0x04A54380u}, // rodata action class: turning | game:3279 game:3301 game:3324 game:3488 +5
    {0x04A39938u, 0x04A54B68u}, // rodata action class: crouch / stand | game:3279 game:3307 game:3324 game:3488 +2
    {0x04A39D90u, 0x04A54FC0u}, // rodata action class: walking start / stop | game:3279 game:3302 game:3324 game:3488 +4
    {0x04A3A428u, 0x04A55658u}, // rodata action class: weapon pickup | game:3279 game:3299 game:3324 game:3488
    {0x04A3A670u, 0x04A558A0u}, // rodata action class: attachment switch | game:3279 game:3303 game:3324 game:3488 +7
    {0x04A3D968u, 0x04A58B08u}, // rodata firing interface vtable | game:12808 hudsrc:88 hudsrc:3059
    {0x04A4EEF0u, 0x04A6A090u}, // rodata aim interface vtable (base) | game:12559
    {0x04A52AC8u, 0x04A6DC68u}, // rodata aim interface vtable (player) | game:12559
    {0x04A57B40u, 0x04A72CC0u}, // rodata post-process owner vtable | postfx:166 postfx:237
    {0x04A57D70u, 0x04A72EF0u}, // rodata TAA cb helper vtable (TAA object +0x2E0) | taa:43 taa:647
    {0x04A57D78u, 0x04A72EF8u}, // rodata TAA class vtable (10 slots) | taa:42 taa:734 taa:792 taa:912
    {0x04A580B0u, 0x04A73318u}, // rodata depth-range-blur effect vtable | postfx:122 postfx:150 postfx:231
    {0x04A581D0u, 0x04A73458u}, // rodata DoF effect vtable | postfx:36 postfx:67 postfx:324
    {0x050AF4A0u, 0x050CD488u}, // data   RGBA8 format object pointer -- the object holds DXGI 28 in DX11, VkFormat 37 in Vulkan | stereo:806 stereo:1016 stereo:1550
    {0x052668E8u, 0x052849F0u}, // data   dynamic-resolution scale float (TAA c) | aerconst:463 dlss:126 dlss:1942 dlss:2458 +3
    {0x055BAD98u, 0x055D8A38u}, // data   HUD compass heading | hudsrc:84 hudsrc:4691 hudsrc:5106
    {0x059651C8u, 0x0597F638u}, // data   UI input device global | game:27509 game:30222 game:35475 hudsrc:472 +1
    {0x05968418u, 0x05983848u}, // data   null handle sentinel | game:15407 game:15464 game:15507 game:30829 +3
    {0x0597FB20u, 0x0620C3B0u}, // data   frame-callback static object | game.h:19 stereo:7517 stereo:7537
    {0x05991BF8u, 0x0621E378u}, // data   dynamic-resolution live object S | dlss:127 dlss:1694
    {0x05991C00u, 0x0621E368u}, // data   render settings records / dyn-res record table T | dlss:130 dlss:1706 game:37569 game.h:352
    {0x059A2850u, 0x0621EF60u}, // data   virtual-texture stats object | readback:70 readback:1147
    {0x059A6E48u, 0x0622EFB8u}, // data   VT: most tiles ever queued (dword) | readback:69 readback:1132
    {0x059A6E4Cu, 0x0622EFBCu}, // data   VT: tiles queued by the last update (dword) | readback:68 readback:1131
    {0x059A6E50u, 0x0622EFC0u}, // data   VT: requests read back by the last update (dword) | readback:66 readback:1131
    {0x059A6E54u, 0x0622EFC4u}, // data   VT: atlas entries (dword) | readback:67 readback:1131
    {0x059B8158u, 0x06233AE8u}, // data   ocean renderer holder static (4 qwords): [ ] = S, the per-view ocean targets (featurebank.cpp owner S) | master working tree only
    {0x059B8312u, 0x062BE328u}, // data   deferred-present byte (prof.cpp log) | prof:61 prof:915 [medium]
    {0x059B8318u, 0x06233C90u}, // data   output manager global | stereo:804 stereo:853 stereo:1020 stereo:1362 +4
    {0x059B8340u, 0x062BE330u}, // data   main window output global | dlss:1684 game:136 game.h:18 stereo:718 +5
    {0x05A30808u, 0x062BCF18u}, // data   display settings global | game:37570 game:37613 game.h:353
    {0x05A4F290u, 0x062DBB30u}, // data   particle object (static, in the image): +0x18 = the low-res particle holder P (featurebank.cpp owner P) | master working tree only
    {0x05A4F6F1u, 0x062DBFC0u}, // data   VT table reset byte (terrain refresh; the mod WRITES it) | readback:72 readback:783 readback:789 readback:801 +2
    {0x05A4FE08u, 0x062DC3F8u}, // data   renderer global | prof:55 prof:224
    {0x05A52388u, 0x062DECD8u}, // data   Phoenix (UI movie) manager global | game:14134 game:14218 game:33052 hudcap:79 +1
    {0x05A59130u, 0x062E5A70u}, // data   engine update global (theater read) | game:35501
    {0x05A59138u, 0x062E5A78u}, // data   engine ready global (theater read) | game:35501
    {0x05A59170u, 0x062E5AB0u}, // data   engine object global (theater read) | game:35501
    {0x05A61578u, 0x062EE0A8u}, // data   camera system global | aermark:75 aermark:150 game:135 game.h:15 +5
    {0x05A65B68u, 0x062F24B0u}, // data   camera manager global | aermark:75 aermark:145 game:135 game:32839 +2
    {0x05A65B78u, 0x062F24C0u}, // data   default view global | aermark:75 aermark:157
    {0x05A65B90u, 0x062F24D0u}, // data   dialogue camera service global | game:14290 game:14299
    {0x05A67238u, 0x062F3B60u}, // data   input action manager global | game:3508 game:29497 game:29520 game:29621 +7
    {0x05A673A0u, 0x062F3E70u}, // data   loc manager global | hudsrc:470 hudsrc:973 hudsrc:1110
    {0x05A67D90u, 0x062F46D8u}, // data   audio listener component global | audiolistener:29 audiolistener:97
    {0x05A67F38u, 0x062F4890u}, // data   cinematic manager global | game:35468 game:35543
    {0x05A68000u, 0x062F4920u}, // data   cutscene object global | game:35607
    {0x05B144A8u, 0x063A0D98u}, // data   weapon descriptor block, first qword | weaponfeel:74 weaponfeel:75 weaponfeel:237 weaponfeel:263 +1
    {0x05B14540u, 0x063A0E30u}, // data   weapon stat descriptor: recoil x | weaponfeel:70 weaponfeel:753 weaponfeel:774
    {0x05B14548u, 0x063A0E38u}, // data   weapon stat descriptor: recoil right | weaponfeel:70 weaponfeel:753 weaponfeel:774
    {0x05B14550u, 0x063A0E40u}, // data   weapon stat descriptor: recoil left | weaponfeel:70 weaponfeel:753 weaponfeel:774
    {0x05B14558u, 0x063A0E48u}, // data   weapon stat descriptor: recoil vertical | weaponfeel:70 weaponfeel:753 weaponfeel:774
    {0x05B145B0u, 0x063A0EA0u}, // data   weapon stat descriptor: zoom rate | weaponfeel:70 weaponfeel:753 weaponfeel:774
    {0x05B145C0u, 0x063A0EB0u}, // data   weapon stat descriptor: aim time | weaponfeel:70 weaponfeel:753 weaponfeel:774
    {0x05B145C8u, 0x063A0EB8u}, // data   weapon stat descriptor: aim time base | weaponfeel:70 weaponfeel:753 weaponfeel:774
    {0x05B14758u, 0x063A1048u}, // data   weapon descriptor block, last qword | weaponfeel:74 weaponfeel:75
    {0x05B544C8u, 0x063E0DE8u}, // data   options global | game:27654 game:27660
    {0x05B54A38u, 0x063E1348u}, // data   state-flow manager global | game:35363 game:35397 game.h:383
    {0x05B59838u, 0x063E62C8u}, // data   flags base global | game:25223 game:32808
    {0x05B5D628u, 0x063E9FB0u}, // data   HUD / blackboard manager global | game:12410 game:12451 game:33111 game:33301 +8
    {0x05B5D6F8u, 0x063E9EB8u}, // data   action tag db global | hudsrc:469 hudsrc:1550 hudsrc:2775
    {0x05B5D700u, 0x063E9EB0u}, // data   HUD marker manager global | aermark:63 aermark:297 aermark:366 hudsrc:61 +2
    {0x05B5D8A0u, 0x063EA120u}, // data   gameplay camera snapshot (position float4, right, forward, up) | hudsrc:78 hudsrc:3605 hudsrc:4690
    {0x05B5D8C0u, 0x063EA0E0u}, // data   camera forward copy | game:25344
    {0x05B5E918u, 0x063EB158u}, // data   posture stat descriptor: prone | game:16765 game:16883
    {0x05B5E920u, 0x063EB160u}, // data   posture stat descriptor: crouch | game:16765 game:16883
    {0x05B5E928u, 0x063EB168u}, // data   posture stat descriptor: stand | game:16765 game:16883
    {0x05B5E930u, 0x063EB170u}, // data   posture stat descriptor: sprint | game:16765 game:16883
    {0x05B5E938u, 0x063EB178u}, // data   stat descriptor: move speed-up (the movement step's spring; game.cpp MOVE INERTIA: SPRING) | master working tree only
    {0x05B5E940u, 0x063EB180u}, // data   stat descriptor: move slow-down (MOVE INERTIA: SPRING) | master working tree only
    {0x05B5E990u, 0x063EB1D0u}, // data   posture stat descriptor: ADS | game:16765 game:16883
    {0x05B5F4E8u, 0x063EBEF8u}, // data   player manager global | game:135 game:193 game:5630 game:18319 +1
    {0x05B5F5F0u, 0x063EBFF8u}, // data   cutscene: player-side object global (+0x36A) | game:35609
    {0x05B5FB00u, 0x063EC400u}, // data   player look copy (float3) | game:32929
    {0x05B615D0u, 0x063EDE30u}, // data   prompt hint table global | hudsrc:468 hudsrc:1169
    {0x05B66A70u, 0x063F3350u}, // data   cover node table global | game:14560 game:14592 game:14911 game:14942
};
// The same pairs sorted by the Vulkan RVA (CanonRva).
inline constexpr RvaPair kVkRvaByVk[] = {
    {0x00082460u, 0x00080310u}, {0x00214140u, 0x002115E0u}, {0x002597C2u, 0x00256B32u}, {0x0076C611u, 0x002DD9C1u},
    {0x004CB1F0u, 0x004E2DD0u}, {0x0060C200u, 0x00616D70u}, {0x00603FD0u, 0x00645DC0u}, {0x00611C10u, 0x00657180u},
    {0x0061F750u, 0x00670FB0u}, {0x0061FE80u, 0x006713C0u}, {0x00623F00u, 0x006798E0u}, {0x006C83F0u, 0x00707360u},
    {0x006C8E50u, 0x00707D70u}, {0x006E2F50u, 0x0071AC40u}, {0x006E84CBu, 0x0071E056u}, {0x00714530u, 0x00755DE0u},
    {0x0071458Cu, 0x00755E3Cu}, {0x00717B80u, 0x00759070u}, {0x0071CD4Bu, 0x0075D6A1u}, {0x00A9FF70u, 0x00ABFCD0u},
    {0x00AE00D0u, 0x00B00020u}, {0x00AE1DD0u, 0x00B01D20u}, {0x00AE1F40u, 0x00B01E90u}, {0x00AE2EB0u, 0x00B02E00u},
    {0x00AE8800u, 0x00B08750u}, {0x00AF649Bu, 0x00B1650Bu}, {0x00AF65FCu, 0x00B1666Cu}, {0x010E3B00u, 0x011049D0u},
    {0x011BB510u, 0x011DC0B0u}, {0x011BB590u, 0x011DC130u}, {0x01248270u, 0x01268D20u}, {0x0124CA45u, 0x0126D4F5u},
    {0x01F0FEDDu, 0x01F3009Du}, {0x020AA220u, 0x020CA450u}, {0x020E4FC0u, 0x021051F0u}, {0x02147170u, 0x021673D0u},
    {0x0214A890u, 0x0216AAF0u}, {0x0224C081u, 0x0226C201u}, {0x022CD5A0u, 0x022ED6B0u}, {0x022DEAA0u, 0x022FEBB0u},
    {0x022E48E0u, 0x023049F0u}, {0x022E4A01u, 0x02304B11u}, {0x02332120u, 0x02352230u}, {0x0239B6DBu, 0x023BB7FBu},
    {0x0239B6E8u, 0x023BB808u}, {0x0295B480u, 0x0297B2B0u}, {0x029CCEC2u, 0x029ECD22u}, {0x029D2040u, 0x029F1EA0u},
    {0x029D4B60u, 0x029F49C0u}, {0x029D4C10u, 0x029F4A70u}, {0x029D4CB0u, 0x029F4B10u}, {0x029D5C30u, 0x029F5A90u},
    {0x029D5C40u, 0x029F5AA0u}, {0x029E1EC0u, 0x02A01D20u}, {0x029E1F38u, 0x02A01D98u}, {0x029E209Eu, 0x02A01EFEu},
    {0x029EDAF0u, 0x02A0D950u}, {0x02A1E058u, 0x02A3DEB8u}, {0x02A2430Du, 0x02A4416Du}, {0x02A333E7u, 0x02A53247u},
    {0x02A3B120u, 0x02A5AF80u}, {0x02A3B1DDu, 0x02A5B03Du}, {0x02A3B238u, 0x02A5B098u}, {0x02A3D1D2u, 0x02A5D032u},
    {0x02A62559u, 0x02A823B9u}, {0x02FFCCE5u, 0x0301CCB5u}, {0x031CE28Cu, 0x031EE16Cu}, {0x0345F670u, 0x0347F300u},
    {0x0348B64Eu, 0x034AB38Eu}, {0x034905A0u, 0x034B02E0u}, {0x034E9E90u, 0x03509CD0u}, {0x034E9E97u, 0x03509CD7u},
    {0x035042E3u, 0x035240E3u}, {0x03504BA0u, 0x035249A0u}, {0x03505249u, 0x03525049u}, {0x03507068u, 0x03526E68u},
    {0x035072CAu, 0x035270CAu}, {0x03535DF5u, 0x03555BF5u}, {0x0353B5B6u, 0x0355B3B6u}, {0x035418F2u, 0x035615A2u},
    {0x035472C0u, 0x03566F00u}, {0x0354E6F5u, 0x0356E335u}, {0x0354F21Au, 0x0356EE5Au}, {0x035799A0u, 0x035997E0u},
    {0x0357B5F5u, 0x0359B435u}, {0x035A8CD3u, 0x035C8B13u}, {0x035DA7B3u, 0x035FA5F3u}, {0x035F34A6u, 0x036132E6u},
    {0x035F34D2u, 0x03613312u}, {0x035F3F89u, 0x03613DC9u}, {0x035FBD11u, 0x0361BB51u}, {0x035FBD4Cu, 0x0361BB8Cu},
    {0x03603EE0u, 0x03623D20u}, {0x03603F07u, 0x03623D47u}, {0x03613D3Fu, 0x03633B7Fu}, {0x036148BAu, 0x036346FAu},
    {0x03614945u, 0x03634785u}, {0x036197D0u, 0x03639610u}, {0x03716C80u, 0x03733F80u}, {0x04526E58u, 0x04544E60u},
    {0x0454DFF0u, 0x04569BB0u}, {0x04569920u, 0x04585490u}, {0x045806B8u, 0x0459C4D0u}, {0x0458EF20u, 0x045AA1E0u},
    {0x045D0790u, 0x045EB208u}, {0x045D3508u, 0x045EDD08u}, {0x045D3568u, 0x045EDD68u}, {0x045D7C98u, 0x045F38D8u},
    {0x045D9E40u, 0x045F52F0u}, {0x045E1108u, 0x045FC118u}, {0x045E2BD0u, 0x04601660u}, {0x045EA6C8u, 0x04605DF0u},
    {0x045EE930u, 0x0460BDD0u}, {0x04645E28u, 0x04663100u}, {0x04646620u, 0x046638F8u}, {0x04646950u, 0x04663C28u},
    {0x04654960u, 0x04671B98u}, {0x0468AF20u, 0x046A80E8u}, {0x046A1368u, 0x046BE540u}, {0x046BAA80u, 0x046D7C60u},
    {0x046CAE48u, 0x046E8008u}, {0x046CAF10u, 0x046E80D0u}, {0x046CAFD8u, 0x046E8198u}, {0x047FD4F0u, 0x0481A0C0u},
    {0x0480DDC0u, 0x0482A990u}, {0x0481BDE0u, 0x048389D0u}, {0x0481E2F8u, 0x0483AEE8u}, {0x04845940u, 0x048624D8u},
    {0x04847B50u, 0x048646E8u}, {0x04848008u, 0x04864BA0u}, {0x0484B208u, 0x04867DA0u}, {0x0484B350u, 0x04867EE8u},
    {0x0484B490u, 0x04868028u}, {0x0484E0F8u, 0x0486AC90u}, {0x0484E860u, 0x0486B3F8u}, {0x0484F2A8u, 0x0486BE40u},
    {0x0484FDD0u, 0x0486C968u}, {0x04867588u, 0x04884128u}, {0x04876A80u, 0x04893680u}, {0x0487E3A0u, 0x0489AFA0u},
    {0x04886730u, 0x048A3338u}, {0x048869C0u, 0x048A35C8u}, {0x0488D230u, 0x048A9E00u}, {0x048CE330u, 0x048EAEE0u},
    {0x048CF320u, 0x048EBED0u}, {0x048DC478u, 0x048F8FE0u}, {0x048E6120u, 0x04902C80u}, {0x048E6580u, 0x049030E0u},
    {0x04995F80u, 0x049B1240u}, {0x0499B578u, 0x049B6800u}, {0x049A54F8u, 0x049C0778u}, {0x049A5708u, 0x049C0988u},
    {0x049A5988u, 0x049C0C08u}, {0x049B6DE0u, 0x049D2030u}, {0x049BAA38u, 0x049D5C88u}, {0x049C2D08u, 0x049DDF38u},
    {0x049C4058u, 0x049DF288u}, {0x049C50A0u, 0x049E02D0u}, {0x04A0C7B8u, 0x04A27A08u}, {0x04A107A8u, 0x04A2B9F8u},
    {0x04A1AC88u, 0x04A35ED0u}, {0x04A1F858u, 0x04A3AAA0u}, {0x04A1F8C8u, 0x04A3AB10u}, {0x04A1F938u, 0x04A3AB80u},
    {0x04A1FAE0u, 0x04A3AD28u}, {0x04A1FB50u, 0x04A3AD98u}, {0x04A1FBC0u, 0x04A3AE08u}, {0x04A1FC30u, 0x04A3AE78u},
    {0x04A27250u, 0x04A42490u}, {0x04A274C8u, 0x04A42708u}, {0x04A280A0u, 0x04A432E0u}, {0x04A2BA68u, 0x04A46CD8u},
    {0x04A2C198u, 0x04A47408u}, {0x04A2C1F8u, 0x04A47468u}, {0x04A2CAC0u, 0x04A47D30u}, {0x04A2D570u, 0x04A487E0u},
    {0x04A2E4E8u, 0x04A49758u}, {0x04A2E558u, 0x04A497C8u}, {0x04A303B8u, 0x04A4B5F0u}, {0x04A328E8u, 0x04A4DB20u},
    {0x04A32F18u, 0x04A4E150u}, {0x04A38CA8u, 0x04A53ED8u}, {0x04A39150u, 0x04A54380u}, {0x04A39938u, 0x04A54B68u},
    {0x04A39D90u, 0x04A54FC0u}, {0x04A3A428u, 0x04A55658u}, {0x04A3A670u, 0x04A558A0u}, {0x04A3D968u, 0x04A58B08u},
    {0x04A4EEF0u, 0x04A6A090u}, {0x04A52AC8u, 0x04A6DC68u}, {0x04A57B40u, 0x04A72CC0u}, {0x04A57D70u, 0x04A72EF0u},
    {0x04A57D78u, 0x04A72EF8u}, {0x04A580B0u, 0x04A73318u}, {0x04A581D0u, 0x04A73458u}, {0x050AF4A0u, 0x050CD488u},
    {0x052668E8u, 0x052849F0u}, {0x055BAD98u, 0x055D8A38u}, {0x059651C8u, 0x0597F638u}, {0x05968418u, 0x05983848u},
    {0x0597FB20u, 0x0620C3B0u}, {0x05991C00u, 0x0621E368u}, {0x05991BF8u, 0x0621E378u}, {0x059A2850u, 0x0621EF60u},
    {0x059A6E48u, 0x0622EFB8u}, {0x059A6E4Cu, 0x0622EFBCu}, {0x059A6E50u, 0x0622EFC0u}, {0x059A6E54u, 0x0622EFC4u},
    {0x059B8158u, 0x06233AE8u}, {0x059B8318u, 0x06233C90u}, {0x05A30808u, 0x062BCF18u}, {0x059B8312u, 0x062BE328u},
    {0x059B8340u, 0x062BE330u}, {0x05A4F290u, 0x062DBB30u}, {0x05A4F6F1u, 0x062DBFC0u}, {0x05A4FE08u, 0x062DC3F8u},
    {0x05A52388u, 0x062DECD8u}, {0x05A59130u, 0x062E5A70u}, {0x05A59138u, 0x062E5A78u}, {0x05A59170u, 0x062E5AB0u},
    {0x05A61578u, 0x062EE0A8u}, {0x05A65B68u, 0x062F24B0u}, {0x05A65B78u, 0x062F24C0u}, {0x05A65B90u, 0x062F24D0u},
    {0x05A67238u, 0x062F3B60u}, {0x05A673A0u, 0x062F3E70u}, {0x05A67D90u, 0x062F46D8u}, {0x05A67F38u, 0x062F4890u},
    {0x05A68000u, 0x062F4920u}, {0x05B144A8u, 0x063A0D98u}, {0x05B14540u, 0x063A0E30u}, {0x05B14548u, 0x063A0E38u},
    {0x05B14550u, 0x063A0E40u}, {0x05B14558u, 0x063A0E48u}, {0x05B145B0u, 0x063A0EA0u}, {0x05B145C0u, 0x063A0EB0u},
    {0x05B145C8u, 0x063A0EB8u}, {0x05B14758u, 0x063A1048u}, {0x05B544C8u, 0x063E0DE8u}, {0x05B54A38u, 0x063E1348u},
    {0x05B59838u, 0x063E62C8u}, {0x05B5D700u, 0x063E9EB0u}, {0x05B5D6F8u, 0x063E9EB8u}, {0x05B5D628u, 0x063E9FB0u},
    {0x05B5D8C0u, 0x063EA0E0u}, {0x05B5D8A0u, 0x063EA120u}, {0x05B5E918u, 0x063EB158u}, {0x05B5E920u, 0x063EB160u},
    {0x05B5E928u, 0x063EB168u}, {0x05B5E930u, 0x063EB170u}, {0x05B5E938u, 0x063EB178u}, {0x05B5E940u, 0x063EB180u},
    {0x05B5E990u, 0x063EB1D0u}, {0x05B5F4E8u, 0x063EBEF8u}, {0x05B5F5F0u, 0x063EBFF8u}, {0x05B5FB00u, 0x063EC400u},
    {0x05B615D0u, 0x063EDE30u}, {0x05B66A70u, 0x063F3350u},
};
inline constexpr size_t kVkRvaCount = sizeof(kVkRva) / sizeof(kVkRva[0]);
static_assert(sizeof(kVkRvaByVk) == sizeof(kVkRva), "both orders hold the same pairs");
constexpr bool VkRvaTablesSorted()
{
    for (size_t i = 1; i < kVkRvaCount; ++i)
        if (kVkRva[i - 1].dx11 >= kVkRva[i].dx11 || kVkRvaByVk[i - 1].vk >= kVkRvaByVk[i].vk)
            return false;
    return true;
}
static_assert(VkRvaTablesSorted(), "kVkRva must be strictly sorted by dx11 and kVkRvaByVk by vk");

// The Vulkan RVA of a DX11 key, 0 when the table has none.
inline uint32_t VulkanRvaOf(uintptr_t dx11Rva)
{
    size_t lo = 0, hi = kVkRvaCount;
    while (lo < hi)
    {
        const size_t mid = (lo + hi) / 2;
        if (kVkRva[mid].dx11 < dx11Rva)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < kVkRvaCount && kVkRva[lo].dx11 == dx11Rva ? kVkRva[lo].vk : 0u;
}
// A DX11 key -> the running exe's RVA: the identity in GRB.exe (and in an unknown build), the table in GRB_vulkan.exe; 0 (logged
// once) for a key without a Vulkan counterpart.
inline uintptr_t HostRva(uintptr_t dx11Rva)
{
    if (Host() != HostBuild::Vulkan)
        return dx11Rva;
    const uint32_t vk = VulkanRvaOf(dx11Rva);
    if (!vk)
        NoteUnmappedRva(dx11Rva);
    return vk;
}
// A DX11 key -> an address in the running exe; 0 when unmapped (every guarded Read / ReadBytes of 0 fails, no compare matches a
// real pointer).
inline uintptr_t HostAddr(uintptr_t dx11Rva)
{
    const uintptr_t r = HostRva(dx11Rva);
    return r ? Base() + r : 0;
}
// An RVA observed in the running exe -> the DX11 key: the identity in GRB.exe; in GRB_vulkan.exe the table's DX11 RVA, or the
// Vulkan RVA with bit 31 set when it has no entry (never equal to a DX11 key: both images are below 0x20400000).
inline uint32_t CanonRva(uintptr_t hostRva)
{
    if (Host() != HostBuild::Vulkan)
        return static_cast<uint32_t>(hostRva);
    size_t lo = 0, hi = kVkRvaCount;
    while (lo < hi)
    {
        const size_t mid = (lo + hi) / 2;
        if (kVkRvaByVk[mid].vk < hostRva)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < kVkRvaCount && kVkRvaByVk[lo].vk == hostRva)
        return kVkRvaByVk[lo].dx11;
    return static_cast<uint32_t>(hostRva) | 0x80000000u;
}

// Per-build values that are not addresses: section bounds, render-backend class offsets, an object's content.
struct HostLayoutData
{
    uint32_t rodata[2];       // read-only data (vtables): [start, end)
    uint32_t rw[2][2];        // the two writable data sections game.cpp's global search walks (DX11 .arch / .sbss; Vulkan .edata / .sdata)
    const char* rwName;       // the first one's section name (readback.cpp InArchSection)
    uint32_t outSize;         // the window / off-screen output object (render-backend class): allocation size
    uint32_t outListed;       // its "listed" byte (slot 9 sets it; stereo.cpp logs)
    uint32_t outHwnd;         // its HWND (DX11 qword, Vulkan dword) -- not read by the mod today
    uint32_t windowSet;       // slot-12 target set of a window output (prof.cpp)
    uint32_t offscreenSet;    // slot-12 target set of an off-screen output (prof.cpp; stereo.cpp: entry 0 +0x20, made +0x80, count +0x84)
    uint32_t rgba8Format;     // [[RGBA8 format global]] u32: DXGI_FORMAT_R8G8B8A8_UNORM 28 / VK_FORMAT_R8G8B8A8_UNORM 37
    uint32_t sizeOfImage;     // for VerifyBuild's log
};
inline constexpr HostLayoutData kLayoutDx11 = {{0x4526000u, 0x5083000u}, {{0x5083000u, 0x5D09000u}, {0x6151000u, 0x6192000u}}, ".arch",
                                                0x960u, 0x958u, 0x7E8u, 0x7F8u, 0x898u, 28u, 0x2038E000u};
inline constexpr HostLayoutData kLayoutVulkan = {{0x4544000u, 0x50A1000u}, {{0x50A1000u, 0x6595000u}, {0x69DF000u, 0x6A20000u}}, ".edata",
                                                  0x9D8u, 0x9A4u, 0x9A0u, 0x838u, 0x8E8u, 37u, 0x1FBFB000u};
inline const HostLayoutData& HostLayout() { return IsVulkanHost() ? kLayoutVulkan : kLayoutDx11; }

// VerifyBuild for GRB_vulkan.exe: the first 8 bytes of each engine function the mod calls or checks, at HOST (Vulkan) RVAs, read
// from GRB_vulkan.exe on disk (code is plain on disk). Same shape as game.cpp's Signature. The DX11 "window-size read"
// (GRB.exe+76C5F0) has no twin: the Vulkan per-frame window-size function vk+2DD970 (it holds the GetClientRect call) stands in.
struct BuildSignature
{
    const char* name;
    uintptr_t rva;
    unsigned char bytes[8];
};
inline constexpr BuildSignature kVerifyBuildVk[] = {
    {"view type info", 0x657180, {0x48, 0x8B, 0x05, 0x51, 0xA8, 0xB1, 0x04, 0xC3}},        // GRB.exe+611C10 (RIP displacement differs)
    {"create object", 0x2115E0, {0x40, 0x53, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x50}},         // GRB.exe+214140
    {"AddView", 0x645DC0, {0x40, 0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B}},               // GRB.exe+603FD0 (body changed)
    {"SetCamera", 0x6713C0, {0x40, 0x53, 0x55, 0x56, 0x48, 0x83, 0xEC, 0x20}},             // GRB.exe+61FE80
    {"UpdateMatrices", 0x6798E0, {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48}},        // GRB.exe+623F00
    {"return-false stub", 0x80310, {0x32, 0xC0, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC}},      // GRB.exe+82460
    {"output SetRect", 0x670FB0, {0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83}},        // GRB.exe+61F750
    {"window-size (per frame)", 0x2DD970, {0x40, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00}}, // analogue of GRB.exe+2BAD80 / 76C5F0
    {"GetGlobalBoneTransform core", 0xABFCD0, {0x4C, 0x8B, 0xDC, 0x55, 0x56, 0x57, 0x48, 0x81}}, // GRB.exe+A9FF70
    {"GetGlobalPose", 0xB02E00, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74}},         // GRB.exe+AE2EB0
    {"SetHidden", 0x11DC0B0, {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x4C, 0x8B}},            // GRB.exe+11BB510
    {"SetParentHidden", 0x11DC130, {0x4C, 0x8B, 0x89, 0xB0, 0x00, 0x00, 0x00, 0x49}},      // GRB.exe+11BB590
};

// reloadlearn.cpp kPlay2DBytes for GRB_vulkan.exe (vk+11049D0): bytes 17..20 are the security cookie's RIP displacement.
inline constexpr unsigned char kPlay2DBytesVk[32] = {0x40, 0x55, 0x48, 0x8D, 0x6C, 0x24, 0xB0, 0x48, 0x81, 0xEC, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8B,
                                                     0x05, 0x03, 0xF5, 0x7A, 0x04, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x45, 0x40, 0x33, 0xD2, 0x33, 0xC0};
// game.cpp kSetHiddenBytes / kParentBytes (32) and stereo.cpp kCreateOutputBytes (16): identical in GRB_vulkan.exe, no second copy.

} // namespace bpvr::game
