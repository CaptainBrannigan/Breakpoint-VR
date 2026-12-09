// OPTIC TESTS (retired 2026-12-09, user: "strip out the other debug settings for testing this but save them so you can
// just put them back in when we come back to this"). Not built. The optic glass / body culling investigation of
// 2026-12-06..09 -- see the memory note project-breakpoint-optic-culling and src/dll/README.md "Known issues".
// What stayed in the mod: SCOPE GLASS (game.cpp ScopeGlassFrame, setting "Scope glass clears within").
//
// TO PUT BACK: each section below says where it came from (file, what it sat next to). The settings rows go back in
// settings.cpp's kEntries (Weapons column, "Aiming" group, after "ScopeGlassDist"); the frame calls go back in IkFrame
// after FireGateFrame(...): OpticAdsFlagsFrame(entity); OpticGlassTestFrame(gun ent); OpticLodFrame(gun ent).
// Mode 4 of the Optic ADS test also touched (edits, not blocks -- restore by hand):
//   - game.cpp RealAdsHipSpeed(): `(!settings::kShooterStance || settings::kOpticAdsTest == 4)`;
//   - GhSiteAnswer: group 3 answered 1 with kShooterStance && kOpticAdsTest == 4 && RealAdsHipSpeed();
//   - SigRead's `need`: `|| ((kOpticAdsTest == 1 || == 2) && CustomAdsActive()) || (kShooterStance && kOpticAdsTest == 4
//     && RealAdsHipSpeed())`;
//   - MoveSpeedFrame: `!(kShooterStance && gameAds && kOpticAdsTest != 4)` and the ADS multipliers also for
//     `kOpticAdsTest == 4 && gameAds`;
//   - hooks.cpp: the alignment LT hold also when `kOpticAdsTest == 4`.

#if 0
// ==== settings.h (after kCancelAdsCamera; kScopeGlassDist sat between the walk pick and the draw test) ====
// OPTIC ADS TEST (2026-12-06, test): optics only turn see-through in the game's real ADS, which the Shooter Stance's
// lined-up sights never enter (the speed would follow). While they line up (CustomAdsActive): 1 = the 26 unidentified
// GetStance callers (group 4) answered ADS, 2 = those and GRB.exe+2A333E7 (group 2), 3 = the ADS flags held (player
// entity +0xB4 bit 0x200, its animation owner +0xB8 bit 0x800 clear) -- live 20:04-20:05: 1/2 played the ADS sound, nothing
// visible; 3 nothing. 4 = the real ADS (LT held as without the Shooter Stance) with its speed taken back out: the speed
// factor and the locomotion controller told hip, the run level forced at full stick, the ADS multipliers. 0 = off.
inline int kOpticAdsTest = 0;
// OPTIC GLASS TEST (2026-12-06, test): live 20:29-20:30 (OPTIC GLASS WATCH) one object of gun mesh piece 4 ([piece+0xA0])
// clears bit 0 of +0x74 (44524C11 -> 44524C10) and +0x84 (80000001 -> 80000000) on each real ADS. 1 = held clear on
// every gun piece with that pattern while the Shooter Stance's sights line up, 2 = always, 3 = only +0x74 always,
// 4 = only +0x84 always, 5 = rewritten continuously from a thread (the game rewrites it every frame). 6 / 7 = OPTIC LOD
// (game.cpp): the LOD object's +0x134 bit 12, "always the nearest LOD", held on the game thread / from a thread; 8 = only
// the once-a-second LOD log (the pieces' LOD levels), nothing written. 0 = off.
inline int kOpticGlassTest = 0;
// OPTIC LOD WALK (game.cpp OpticLodFrame): which found object the Optic glass test 6 / 7 use; the notes say what each is.
inline int kLodWalkPick = 0;
// OPTIC DRAW TEST (2026-12-09, test): the optic's LOD 0 goes to the renderer as one draw (GRB.exe+4AC4A0), whose packet
// category is 0x80 with the optic node +0x10 bit 22, 0x40 with the LOD object +0x134 bit 25 or the optic piece +0x58
// bit 14, else 0x10 -- a near-camera hide is likely tied to it. Flipped for the optic only: 1 = node +0x10 bit 22,
// 2 = piece +0x58 bit 14, 3 = the mesh's LOD 0 entry +0x5C bit 3 (the pass mask gate). 0 = off (put back).
inline int kOpticDrawTest = 0;
inline char gLodWalkNote[96] = "press: walk from the gun";
inline char gLodPickNote[96] = "none found yet";
// bool ConsumeLodWalkButton(); // OPTIC LOD WALK: "Find the LOD object" (settings.h, before ConsumeRecenterButton)

// ==== settings.cpp ====
std::atomic<bool> g_lodWalkButton{false}; // OPTIC LOD WALK
    {"OpticDrawTest", "Aiming", "Optic draw test", Column::Weapons, Kind::Int, &kOpticDrawTest, 0, 3, 1, 0, "", "1 node, 2 piece, 3 pass"},
    {"OpticAdsTest", "Aiming", "Optic ADS test", Column::Weapons, Kind::Int, &kOpticAdsTest, 0, 4, 1, 0, "",
     "0 off, 1-2 callers, 3 flags, 4 real ADS"},
    {"OpticGlassTest", "Aiming", "Optic glass test", Column::Weapons, Kind::Int, &kOpticGlassTest, 0, 8, 1, 0, "",
     "6 LOD 0, 7 thread, 8 log only"},
    {"LodWalkFind", "Aiming", "Find the LOD object (walk)", Column::Weapons, Kind::Button, nullptr, 0, 0, 0, 0, "", gLodWalkNote},
    {"LodWalkPick", "Aiming", "LOD object candidate", Column::Weapons, Kind::Int, &kLodWalkPick, 0, 15, 1, 0, "", gLodPickNote},
        if (strcmp(e.key, "LodWalkFind") == 0)
            g_lodWalkButton.store(true);
bool ConsumeLodWalkButton() { return g_lodWalkButton.exchange(false); }

// ==== game.cpp GhSiteAnswer (after the group 1 answer) ====
    if (group == 3 && settings::kShooterStance && settings::kOpticAdsTest == 4 && RealAdsHipSpeed())
        return 1; // (OPTIC ADS TEST mode 4: the locomotion speed controller at the hip too)
    // OPTIC ADS TEST (settings::kOpticAdsTest): with the Shooter Stance's lined-up sights, the 26 unidentified callers
    // (group 4) -- and with 2 also GRB.exe+2A32780 (group 2) -- are told ADS, for whatever turns the optic see-through;
    // the stance machinery, the speed factor and the locomotion controller stay at the hip (the speed with them).
    const int opt = settings::kOpticAdsTest;
    if ((opt == 1 || opt == 2) && (group == 4 || (opt == 2 && group == 2)) && CustomAdsActive())
        return 3;

// ==== game.cpp (before FireGateFrame): OPTIC ADS TEST mode 3, OPTIC GLASS TEST, OPTIC LOD + WALK ====
// OPTIC ADS TEST mode 3 (settings::kOpticAdsTest, 2026-12-06; the ADS DETAIL test of 2026-12-02 brought back). On every
// real ADS the player entity's flags +0xB4 gain bit 0x200 (08400030 -> 08400230, with the +0x148 pointer) and ~0.3 s
// before the animation owner (vtable GRB.exe+4645E28) +0xB8 loses bit 0x800 (0xF6D -> 0x76D). Both held while the
// Shooter Stance's sights line up (CustomAdsActive), released after (only when the game is not in its own ADS).
bool CustomAdsActive();
void OpticAdsFlagsFrame(uintptr_t entity)
{
    static uintptr_t cachedEnt = 0, owner = 0, setEnt = 0, setOwner = 0;
    if (!entity)
        return;
    if (entity != cachedEnt)
    {
        cachedEnt = entity;
        owner = 0;
        uintptr_t comps = 0;
        unsigned short count = 0;
        if (Read(entity + 0x90, &comps) && comps && Read(entity + 0x9A, &count))
            for (unsigned i = 0; i < count && i < 128 && !owner; ++i)
            {
                uintptr_t c = 0, vt = 0;
                if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && ReadVt(c, &vt) && vt == Base() + 0x4645E28)
                    owner = c;
            }
    }
    const bool on = settings::kOpticAdsTest == 3 && CustomAdsActive();
    uintptr_t ads = 0;
    Read(entity + 0x148, &ads);
    uint32_t f = 0;
    if (Read(entity + 0xB4, &f))
    {
        if (on)
        {
            if (!(f & 0x200u))
                Write(entity + 0xB4, f | 0x200u);
            if (setEnt != entity)
                BPVR_LOG("optic ADS test: holding player entity %p +0xB4 bit 0x200 (%08X)", reinterpret_cast<void*>(entity), f);
            setEnt = entity;
        }
        else if (setEnt == entity)
        {
            if (!ads && (f & 0x200u))
                Write(entity + 0xB4, f & ~0x200u);
            setEnt = 0;
            BPVR_LOG("optic ADS test: entity bit released");
        }
    }
    uint32_t g = 0;
    if (owner && Read(owner + 0xB8, &g))
    {
        if (on)
        {
            if (g & 0x800u)
                Write(owner + 0xB8, g & ~0x800u);
            if (setOwner != owner)
                BPVR_LOG("optic ADS test: holding animation owner %p +0xB8 bit 0x800 clear (%08X)", reinterpret_cast<void*>(owner), g);
            setOwner = owner;
        }
        else if (setOwner == owner)
        {
            if (!ads && !(g & 0x800u))
                Write(owner + 0xB8, g | 0x800u);
            setOwner = 0;
            BPVR_LOG("optic ADS test: animation owner bit released");
        }
    }
}

// OPTIC GLASS TEST mode 5 (2026-12-07). Live 07:56-07:57 (the watch with the eye distance): the held object is the
// OPTIC's own render node (piece 5 = 181B2D0D45E, its [+0x40] = piece 4's [+0xA0]); its bit clears ~2 frames after the
// game's ADS request when the eye is within ~80 cm of the muzzle, flickering per frame between the eyes (per view, AER)
// at the threshold -- the glass state, evaluated every frame. Holding it on the game thread (modes 1-4) did nothing:
// the game rewrites it each frame. Mode 5: a thread rewrites it continuously, so the render side reads ours (or the
// glass flickers -- either way it is read).
// (08:12 launch: [piece+0x40] / [+0xA0] pointed elsewhere -- 0 objects. The nodes are now found by their pattern, below.)
constexpr int kGlassSpinMax = 8;
std::atomic<uintptr_t> g_glassSpinObj[kGlassSpinMax] = {};
extern std::atomic<uintptr_t> g_lodEntity; // (OPTIC LOD mode 7, below)
void GlassSpinThread()
{
    for (;;)
    {
        if (settings::kOpticGlassTest == 7)
        {
            // (OPTIC LOD mode 7: the gun entity's "always the nearest LOD" bit, continuously)
            const uintptr_t e = g_lodEntity.load(std::memory_order_relaxed);
            if (!e)
            {
                Sleep(50);
                continue;
            }
            {
                uint32_t f = 0;
                if (Read(e + 0x134, &f) && !(f & 0x1000u))
                    Write(e + 0x134, f | 0x1000u);
            }
            std::this_thread::yield();
            continue;
        }
        if (settings::kOpticGlassTest != 5 || !g_glassSpinObj[0].load(std::memory_order_relaxed))
        {
            Sleep(50);
            continue;
        }
        for (int j = 0; j < kGlassSpinMax; ++j)
        {
            const uintptr_t o = g_glassSpinObj[j].load(std::memory_order_relaxed);
            if (!o)
                break;
            uint32_t a = 0, b = 0;
            if (Read(o + 0x74, &a) && (a & 0xFFu) == 0x11u)
                Write(o + 0x74, a & ~1u);
            if (Read(o + 0x84, &b) && b == 0x80000001u)
                Write(o + 0x84, 0x80000000u);
        }
        std::this_thread::yield();
    }
}

// OPTIC GLASS TEST (settings::kOpticGlassTest, 2026-12-06). Live 20:29-20:30 (OPTIC GLASS WATCH): on each real ADS one
// object of gun mesh piece 4 (resource 1579093E580; [piece+0xA0], the same object as [piece+0x40]+0xD0) clears bit 0 of
// +0x74 (44524C11 -> 44524C10) and +0x84 (80000001 -> 80000000), set again after the release; at one hand distance it
// flickered every frame (45.0 s). On each gun: every mesh piece's [+0x40] / [+0xA0] and those two dwords are logged;
// the pieces whose [+0xA0] has the pattern (+0x74 low byte 0x10 / 0x11 -- its upper bytes differ per piece, live 21:41 --,
// +0x84 8000000x) get the bit held clear (at the hip only piece 4's has it set, 21:41:51): 1 while the
// Shooter Stance's sights line up, 2 always, 3 only +0x74 always, 4 only +0x84 always. Released (bit set back) after,
// unless the game is in its own ADS then.
void OpticGlassTestFrame(uintptr_t gunEnt)
{
    static uintptr_t cached = 0;
    static std::vector<uintptr_t> objs;
    static std::vector<uint8_t> cleared; // per object: 1 = we cleared +0x74's bit, 2 = +0x84's
    static bool held = false;
    auto release = [&]() {
        if (!held)
            return;
        held = false;
        const bool gameAds = g_adsWant[0].load(std::memory_order_relaxed) == 1; // (the game's ADS has it clear; its release sets it)
        for (size_t j = 0; j < objs.size() && j < cleared.size(); ++j)
        {
            const uintptr_t o = objs[j];
            uint32_t a = 0, b = 0;
            if (!gameAds && (cleared[j] & 1) && Read(o + 0x74, &a) && (a & 0xFEu) == 0x10u && !(a & 1u))
                Write(o + 0x74, a | 1u);
            if (!gameAds && (cleared[j] & 2) && Read(o + 0x84, &b) && (b & ~1u) == 0x80000000u && !(b & 1u))
                Write(o + 0x84, b | 1u);
            cleared[j] = 0;
        }
        BPVR_LOG("optic glass test: released (%zu objects%s)", objs.size(), gameAds ? ", left to the game's ADS" : "");
    };
    static unsigned long long nextScan = 0;
    const unsigned long long nowMs = GetTickCount64();
    if (gunEnt != cached || (objs.empty() && gunEnt && nowMs >= nextScan))
    {
        for (auto& s : g_glassSpinObj) // (mode 5's thread off the old gun's nodes first)
            s.store(0, std::memory_order_relaxed);
        if (gunEnt != cached)
            release();
        cached = gunEnt;
        objs.clear();
        cleared.clear();
        nextScan = nowMs + 2000;
        // The node by its pattern (08:12: the piece fields that led to it differ per launch): in every gun mesh piece's
        // first 0x200 bytes and in the heap objects those point to (0x200 each), a dword with low byte 0x11 (bit 0 set,
        // the hip) and 0x80000001 16 bytes on: node = that dword - 0x74.
        uintptr_t comps = 0;
        unsigned short count = 0;
        int pieces = 0;
        if (gunEnt && Read(gunEnt + 0x90, &comps) && comps && Read(gunEnt + 0x9A, &count))
            for (unsigned i = 0; i < count && i < 128; ++i)
            {
                uintptr_t c = 0, vt = 0;
                if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt) || vt != Base() + 0x45E2BD0)
                    continue;
                const int piece = pieces++;
                uint64_t q[0x40] = {};
                if (!ReadBytes(c, q, sizeof(q)))
                    continue;
                for (int k = -1; k < 0x40; ++k)
                {
                    const uintptr_t p = k < 0 ? c : static_cast<uintptr_t>(q[k]);
                    if (k >= 0 && (p < 0x10000 || (p & 7) || (p >> 47) || (p >= Base() && p < Base() + 0x8000000)))
                        continue;
                    uint32_t d[0x80] = {};
                    if (!ReadBytes(p, d, sizeof(d)))
                        continue;
                    for (int w = 0; w + 4 < 0x80; ++w)
                    {
                        if ((d[w] & 0xFFu) != 0x11u || d[w + 4] != 0x80000001u || 4 * w < 0x74)
                            continue;
                        const uintptr_t node = p + 4 * static_cast<uintptr_t>(w) - 0x74;
                        if (std::find(objs.begin(), objs.end(), node) != objs.end() || objs.size() >= kGlassSpinMax)
                            continue;
                        objs.push_back(node);
                        cleared.push_back(0);
                        BPVR_LOG("optic glass test: node %p (+0x74 %08X, +0x84 %08X) via gun piece %d (resource id %llX) %s+0x%03X", reinterpret_cast<void*>(node),
                                 d[w], d[w + 4], piece, static_cast<unsigned long long>(MeshResourceId(c)), k < 0 ? "itself " : "", k < 0 ? 0 : k * 8);
                        uint64_t nq[0x20] = {};
                        if (ReadBytes(node, nq, sizeof(nq)))
                            for (int r = 0; r < 0x20; r += 4)
                            {
                                char cell[4][40];
                                for (int m = 0; m < 4; ++m)
                                {
                                    const uint64_t v = nq[r + m];
                                    if (v >= Base() && v < Base() + 0x8000000)
                                        snprintf(cell[m], sizeof(cell[m]), "GRB.exe+%llX", static_cast<unsigned long long>(v - Base()));
                                    else
                                        snprintf(cell[m], sizeof(cell[m]), "%016llX", static_cast<unsigned long long>(v));
                                }
                                BPVR_LOG("optic glass test: node %p +0x%02X: %s %s %s %s", reinterpret_cast<void*>(node), r * 8, cell[0], cell[1], cell[2], cell[3]);
                            }
                    }
                }
            }
        static int emptyLogs = 0;
        if (gunEnt && (!objs.empty() || emptyLogs++ < 5))
            BPVR_LOG("optic glass test: %zu node%s with the bit set in %d gun pieces%s", objs.size(), objs.size() == 1 ? "" : "s", pieces,
                     objs.empty() ? " (looking again in 2 s)" : "");
        for (size_t j = 0; j < objs.size() && j < static_cast<size_t>(kGlassSpinMax); ++j)
            g_glassSpinObj[j].store(objs[j], std::memory_order_relaxed);
        static bool spinStarted = false;
        if (!spinStarted)
        {
            spinStarted = true;
            std::thread(GlassSpinThread).detach();
        }
    }
    const int mode = settings::kOpticGlassTest;
    const bool on = (mode >= 2 && mode <= 5) || (mode == 1 && CustomAdsActive()); // (6 / 7: OpticLodFrame)
    if (!on)
    {
        release();
        return;
    }
    if (!held)
        BPVR_LOG("optic glass test: holding bit 0 clear (mode %d, %zu objects)", mode, objs.size());
    held = true;
    for (size_t j = 0; j < objs.size() && j < cleared.size(); ++j)
    {
        const uintptr_t o = objs[j];
        uint32_t a = 0, b = 0;
        if (mode != 4 && Read(o + 0x74, &a) && (a & 0xFEu) == 0x10u && (a & 1u))
        {
            Write(o + 0x74, a & ~1u);
            cleared[j] |= 1;
        }
        if (mode != 3 && Read(o + 0x84, &b) && (b & ~1u) == 0x80000000u && (b & 1u))
        {
            Write(o + 0x84, b & ~1u);
            cleared[j] |= 2;
        }
    }
}

// OPTIC LOD (settings::kOpticGlassTest 6 / 7, 2026-12-07). Static (analysis/glass_bits.txt, glass_writers.txt,
// lod_caller.txt): the node bit was the mesh's LOD -- the render node (class ctor GRB.exe+4A5650, vtable GRB.exe+25D0540)
// keeps the current LOD in +0x74's low 3 bits and the LOD picked in +0x84's low 29 (bit 31: in range); its vtable slot
// +0x110 = GRB.exe+4AD1C0 picks it from a distance metric = scene renderer +0x1480 (LOD scale) x entity +0x150, or 0
// when the ENTITY's +0x134 bit 12 is set (always the nearest LOD). Its caller GRB.exe+4AE630 walks the entity's mesh
// components (+0x1A8, count +0x130 & 0x3FF; component +0x40 = its node, +0x58 bit 1 = skipped) with the entity as that
// second argument. So the optic's see-through glass in ADS is its LOD 0 model (opaque glass at LOD 1), reached in ADS
// within ~80 cm. 6 = the LOD object's +0x134 bit 12 held on the game thread, 7 = the same from a thread; the object is
// found by the OPTIC LOD WALK below. Logged: +0x134 / +0x150 each second, with the game's ADS.
std::atomic<uintptr_t> g_lodEntity{0};
uintptr_t g_opticLodNode = 0; // OPTIC LOD DETAIL: the gun piece node above LOD 0 at the hip (the optic)
void OpticLodFrame(uintptr_t gunEnt)
{
    // OPTIC LOD WALK (2026-12-07, user: "an object walk from the mod settings, with a text box stating the object and
    // whether it's correct or not"). The LOD walker GRB.exe+4AE630 reads its object's mesh list at +0x1A8 + 8 n, n
    // entries (n = +0x130 & 0x3FF; disassembly 4AE659..4AE673 -- the list does NOT start at +0x1A8), each a mesh
    // component (its node at +0x40). Live 08:29 / 09:05: neither the gun entity nor a +0x1A8-from-0 match was it
    // (the 09:05 "object" was a pointer array: n 128, +0x134 = a pointer's high half). The walk: from the gun entity,
    // its components, the mesh pieces and their render nodes, up to three pointers on (heap objects, 8000 at most),
    // every object whose list holds the gun's mesh pieces. "Find" runs it; "Candidate" steps through them, its note
    // = the object, how it was reached, its vtable and the check (CORRECT = all n entries are the gun's mesh pieces).
    // Optic glass test 6 / 7 hold the picked candidate's +0x134 bit 12 (always the nearest LOD) -- only a CORRECT one.
    struct Cand
    {
        uintptr_t obj;
        uint32_t n;
        int found;
        bool correct;
        char how[96];
    };
    static std::vector<Cand> cands;
    static uintptr_t cached = 0, setOn = 0;
    static int lastPick = -1;
    const int mode = settings::kOpticGlassTest;
    auto releaseBit = [&]() {
        if (!setOn)
            return;
        uint32_t f = 0;
        if (Read(setOn + 0x134, &f) && (f & 0x1000u))
            Write(setOn + 0x134, f & ~0x1000u);
        BPVR_LOG("optic LOD: %p +0x134 bit 12 released", reinterpret_cast<void*>(setOn));
        setOn = 0;
    };
    auto showPick = [&]() {
        const int pick = settings::kLodWalkPick;
        lastPick = pick;
        if (cands.empty())
        {
            snprintf(settings::gLodPickNote, sizeof(settings::gLodPickNote), "none found");
            return;
        }
        if (pick >= static_cast<int>(cands.size()))
        {
            snprintf(settings::gLodPickNote, sizeof(settings::gLodPickNote), "only %zu found", cands.size());
            return;
        }
        const Cand& c = cands[pick];
        uintptr_t vt = 0;
        ReadVt(c.obj, &vt);
        char vts[32];
        if (vt >= Base() && vt < Base() + 0x8000000)
            snprintf(vts, sizeof(vts), "vt +%llX", static_cast<unsigned long long>(vt - Base()));
        else
            snprintf(vts, sizeof(vts), "no vt");
        // (short, the verdict first: the dashboard cuts a long note at the value box, live 09:12)
        snprintf(settings::gLodPickNote, sizeof(settings::gLodPickNote), "%s %d/%u", c.correct ? "CORRECT" : "no", c.found, c.n);
        BPVR_LOG("optic LOD walk: candidate %d = %p (%s), %s, list %u entries, %d of them the gun's mesh pieces -> %s", pick, reinterpret_cast<void*>(c.obj),
                 c.how, vts, c.n, c.found, c.correct ? "CORRECT" : "not it");
    };
    const bool find = settings::ConsumeLodWalkButton();
    if (gunEnt != cached || find)
    {
        g_lodEntity.store(0, std::memory_order_relaxed);
        releaseBit();
        cached = gunEnt;
        cands.clear();
        g_opticLodNode = 0; // (a new gun: its own optic node)
        if (!gunEnt)
            snprintf(settings::gLodWalkNote, sizeof(settings::gLodWalkNote), "no gun in the hands");
        else
        {
            std::vector<uintptr_t> pieces;
            std::vector<std::pair<uintptr_t, std::string>> level, next;
            uintptr_t comps = 0;
            unsigned short count = 0;
            level.push_back({gunEnt, "gun entity"});
            if (Read(gunEnt + 0x90, &comps) && comps && Read(gunEnt + 0x9A, &count))
                for (unsigned i = 0; i < count && i < 128; ++i)
                {
                    uintptr_t c = 0, vt = 0;
                    if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c)
                        continue;
                    char nm[32];
                    snprintf(nm, sizeof(nm), "component [%u]", i);
                    level.push_back({c, nm});
                    if (ReadVt(c, &vt) && vt == Base() + 0x45E2BD0)
                    {
                        pieces.push_back(c);
                        uintptr_t node = 0;
                        if (Read(c + 0x40, &node) && node)
                        {
                            snprintf(nm, sizeof(nm), "component [%u] node", i);
                            level.push_back({node, nm});
                        }
                    }
                }
            auto heap = [&](uintptr_t p) { return p >= 0x10000 && !(p & 7) && !(p >> 47) && !(p >= Base() && p < Base() + 0x8000000); };
            std::unordered_map<uintptr_t, bool> seen;
            int scanned = 0;
            for (int depth = 0; depth <= 3 && scanned < 8000; ++depth)
            {
                next.clear();
                for (const auto& [o, how] : level)
                {
                    if (seen.count(o) || scanned >= 8000)
                        continue;
                    seen[o] = true;
                    ++scanned;
                    uint32_t n = 0;
                    if (Read(o + 0x130, &n) && (n &= 0x3FF) >= 1 && n <= 64)
                    {
                        int found = 0;
                        for (uint32_t k = 0; k < n; ++k)
                        {
                            uintptr_t c = 0;
                            if (Read(o + 0x1A8 + 8 * static_cast<uintptr_t>(n + k), &c) && std::find(pieces.begin(), pieces.end(), c) != pieces.end())
                                ++found;
                        }
                        if (found && cands.size() < 16)
                        {
                            Cand c{o, n, found, found == static_cast<int>(n), {}};
                            snprintf(c.how, sizeof(c.how), "%s", how.c_str());
                            cands.push_back(c);
                        }
                    }
                    if (depth == 3)
                        continue;
                    uint64_t q[0x40] = {};
                    if (!ReadBytes(o, q, sizeof(q)))
                        continue;
                    for (int k = 1; k < 0x40; ++k)
                        if (heap(static_cast<uintptr_t>(q[k])) && !seen.count(static_cast<uintptr_t>(q[k])))
                        {
                            char step[24];
                            snprintf(step, sizeof(step), " +0x%X", k * 8);
                            next.push_back({static_cast<uintptr_t>(q[k]), how.size() < 70 ? how + step : how});
                        }
                }
                level.swap(next);
            }
            // CORRECT ones first.
            std::stable_sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.correct > b.correct; });
            int correct = 0;
            for (const Cand& c : cands)
                correct += c.correct;
            snprintf(settings::gLodWalkNote, sizeof(settings::gLodWalkNote), "%zu found, %d correct (%d objects)", cands.size(), correct, scanned);
            BPVR_LOG("optic LOD walk: gun entity %p, %zu mesh pieces: %zu candidates, %d CORRECT, %d objects looked at", reinterpret_cast<void*>(gunEnt),
                     pieces.size(), cands.size(), correct, scanned);
            for (size_t i = 0; i < cands.size(); ++i)
                BPVR_LOG("optic LOD walk: #%zu %p via %s: list %u, %d mesh pieces%s", i, reinterpret_cast<void*>(cands[i].obj), cands[i].how, cands[i].n,
                         cands[i].found, cands[i].correct ? " CORRECT" : "");
        }
        showPick();
    }
    if (settings::kLodWalkPick != lastPick)
    {
        releaseBit();
        showPick();
    }
    const int pick = settings::kLodWalkPick;
    const uintptr_t lodObj = pick < static_cast<int>(cands.size()) && cands[pick].correct ? cands[pick].obj : 0;
    if (!lodObj)
    {
        g_lodEntity.store(0, std::memory_order_relaxed);
        releaseBit();
        return;
    }
    {
        static unsigned long long nextLog = 0;
        const unsigned long long now = GetTickCount64();
        if (mode >= 6 && now >= nextLog)
        {
            nextLog = now + 1000;
            uint32_t f = 0, n = 0;
            float d = 0.0f;
            Read(lodObj + 0x134, &f);
            Read(lodObj + 0x150, &d);
            // Each mesh piece's LOD now (its node +0x74 low 3 bits; +0x84 low 29 bits = the one picked): did bit 12 put the
            // optic at LOD 0? (live 09:12-09:13: bit 12 held, +0x150 went 0, no visible change)
            char lods[200] = "";
            size_t used = 0;
            if (Read(lodObj + 0x130, &n))
            {
                n &= 0x3FF;
                for (uint32_t k = 0; k < n && k < 32 && used + 16 < sizeof(lods); ++k)
                {
                    uintptr_t c = 0, node = 0;
                    uint16_t lod74 = 0;
                    uint32_t pick84 = 0;
                    if (Read(lodObj + 0x1A8 + 8 * static_cast<uintptr_t>(n + k), &c) && c && Read(c + 0x40, &node) && node && Read(node + 0x74, &lod74) &&
                        Read(node + 0x84, &pick84))
                    {
                        used += static_cast<size_t>(snprintf(lods + used, sizeof(lods) - used, " %llX:%d/%u", static_cast<unsigned long long>(MeshResourceId(c) & 0xFFFF),
                                                             lod74 & 7, pick84 & 0x1FFFFFFFu));
                        // (live 09:20: at the hip only the optic sits above LOD 0 -- remember its node)
                        if ((lod74 & 7) && g_adsWant[0].load(std::memory_order_relaxed) != 1)
                            g_opticLodNode = node;
                    }
                }
            }
            // OPTIC LOD DETAIL (09:20 live: the optic stays LOD 1 at the hip even with bit 12 / +0x150 0, drops to 0 in ADS --
            // something ADS changes caps it). The optic node's mesh resource ([node+0x28]) fields the picker GRB.exe+4AD1C0
            // reads after the distance: LOD count u16 +0x22, flags u16 +0x10C, level map u32 +0x164[7], cap u32 +0x1A0,
            // mask u32 +0x1A8, distances float +0x180[7]; per level the "loaded" test node +0x70[i] <= mesh +0x58[i*0x18]
            // (skipped while true), and the node's per-level pointers +0x30[i]; node +0x80 = the last metric.
            if (const uintptr_t on = g_opticLodNode)
            {
                uintptr_t mesh = 0;
                uint16_t lodCount = 0, flags10c = 0;
                uint32_t cap = 0, mask = 0, map[7] = {}, nodeCnt[7] = {}, meshCnt[7] = {};
                float dist[7] = {}, metric = 0.0f;
                uintptr_t per[7] = {};
                if (Read(on + 0x28, &mesh) && mesh)
                {
                    Read(mesh + 0x22, &lodCount);
                    Read(mesh + 0x10C, &flags10c);
                    Read(mesh + 0x1A0, &cap);
                    Read(mesh + 0x1A8, &mask);
                    ReadBytes(mesh + 0x164, map, sizeof(map));
                    ReadBytes(mesh + 0x180, dist, sizeof(dist));
                    ReadBytes(on + 0x70, nodeCnt, sizeof(nodeCnt));
                    ReadBytes(on + 0x30, per, sizeof(per));
                    Read(on + 0x80, &metric);
                    for (int i = 0; i < 7; ++i)
                        Read(mesh + 0x58 + 0x18 * static_cast<uintptr_t>(i), &meshCnt[i]);
                    char lv[400] = "";
                    size_t u = 0;
                    for (int i = 0; i < 7 && i < (lodCount ? lodCount : 7) && u + 60 < sizeof(lv); ++i)
                        u += static_cast<size_t>(snprintf(lv + u, sizeof(lv) - u, " [%d map %u dist %.3g loaded %u/%u %s]", i, map[i], dist[i], nodeCnt[i], meshCnt[i],
                                                          per[i] ? "ptr" : "-"));
                    BPVR_LOG("optic LOD detail: node %p mesh %p: %u levels, flags +0x10C %04X, cap +0x1A0 %u, mask +0x1A8 %08X, metric +0x80 %g, game ADS %d;%s",
                             reinterpret_cast<void*>(on), reinterpret_cast<void*>(mesh), lodCount, flags10c, cap, mask, metric,
                             g_adsWant[0].load(std::memory_order_relaxed) == 1 ? 1 : 0, lv);
                }
            }
            BPVR_LOG("optic LOD (1 s): %p +0x134 %08X (bit 12 %d), +0x150 %g, game ADS %d, eye %.1f cm behind the muzzle; piece LOD now/picked (resource id low 16 bits):%s",
                     reinterpret_cast<void*>(lodObj), f, (f >> 12) & 1, d, g_adsWant[0].load(std::memory_order_relaxed) == 1 ? 1 : 0, g_eyeBehindCm.load(), lods);
        }
    }
    g_lodEntity.store(mode == 7 ? lodObj : 0, std::memory_order_relaxed);
    if (mode == 6 || mode == 7)
    {
        uint32_t f = 0;
        if (Read(lodObj + 0x134, &f) && !(f & 0x1000u))
            Write(lodObj + 0x134, f | 0x1000u);
        if (setOn != lodObj)
            BPVR_LOG("optic LOD: holding %p +0x134 bit 12 (always the nearest LOD; mode %d)", reinterpret_cast<void*>(lodObj), mode);
        setOn = lodObj;
    }
    else
        releaseBit();
}


// ==== game.cpp ScopeGlassFrame (after "if (!opticMesh) return;"): OPTIC DRAW TEST, PIECE FLAG TRACE, OPTIC LOD TRACE ====
    // OPTIC DRAW TEST (settings::kOpticDrawTest): one bit of the optic's draw flipped and held (see settings.h).
    {
        static int applied = 0;
        static uintptr_t addr = 0;
        static uint32_t bit = 0, origBit = 0;
        static int width = 0;
        static uintptr_t appliedNode = 0;
        auto readv = [&](uint32_t* v) {
            *v = 0;
            if (width == 4)
                return Read(addr, v);
            if (width == 2)
            {
                uint16_t w = 0;
                const bool ok = Read(addr, &w);
                *v = w;
                return ok;
            }
            uint8_t b = 0;
            const bool ok = Read(addr, &b);
            *v = b;
            return ok;
        };
        auto writev = [&](uint32_t v) {
            if (width == 4)
                Write(addr, v);
            else if (width == 2)
                Write(addr, static_cast<uint16_t>(v));
            else
                Write(addr, static_cast<uint8_t>(v));
        };
        const int mode = opticNode ? settings::kOpticDrawTest : 0;
        if (applied && (mode != applied || opticNode != appliedNode))
        {
            uint32_t v = 0;
            if (readv(&v))
                writev((v & ~bit) | origBit);
            BPVR_LOG("optic draw test: mode %d put back (%p bit %08X = %08X)", applied, reinterpret_cast<void*>(addr), bit, origBit);
            applied = 0;
        }
        if (mode && !applied)
        {
            uintptr_t comp = 0;
            Read(opticNode + 0x20, &comp);
            if (mode == 1)
            {
                addr = opticNode + 0x10;
                bit = 1u << 22;
                width = 4;
            }
            else if (mode == 2)
            {
                addr = comp ? comp + 0x58 : 0;
                bit = 1u << 14;
                width = 2;
            }
            else
            {
                addr = opticMesh + 0x5C;
                bit = 0x08;
                width = 1;
            }
            uint32_t v = 0;
            if (addr && readv(&v))
            {
                origBit = v & bit;
                applied = mode;
                appliedNode = opticNode;
                BPVR_LOG("optic draw test: mode %d, %p (%s) = %08X, bit %08X was %s -> flipped (optic node %p, its component %p)", mode, reinterpret_cast<void*>(addr),
                         mode == 1 ? "node +0x10" : mode == 2 ? "piece +0x58" : "mesh LOD 0 +0x5C", v, bit, origBit ? "on" : "off", reinterpret_cast<void*>(opticNode),
                         reinterpret_cast<void*>(comp));
            }
        }
        if (applied)
        {
            uint32_t v = 0;
            const uint32_t want = origBit ? 0u : bit;
            if (readv(&v) && (v & bit) != want)
                writev((v & ~bit) | want);
        }
    }
    // PIECE FLAG TRACE (2026-12-07, user: "I can hold only the glass at lod0, and if I move my hand no closer the body
    // remains. If I move my hand a couple mm closer then the body disappears" -- a sharp cut, not a LOD fade). The LOD
    // walker GRB.exe+4AE630 skips a mesh piece whose +0x58 bit 1 is set (and passes bits 2 / 14 on): every gun mesh
    // piece's +0x58 (u16) and +0x54 (byte) each frame, a line on each change (200 at most), with the eye distance.
    {
        static uintptr_t flagGun = 0;
        static std::vector<std::pair<uintptr_t, uint32_t>> lastFlags; // piece, (+0x54 << 16) | +0x58
        static int flagLines = 0;
        if (flagGun != gunEnt)
        {
            flagGun = gunEnt;
            lastFlags.clear();
            uintptr_t comps = 0;
            unsigned short count = 0;
            if (Read(gunEnt + 0x90, &comps) && comps && Read(gunEnt + 0x9A, &count))
                for (unsigned i = 0; i < count && i < 128; ++i)
                {
                    uintptr_t c = 0, vt = 0;
                    if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && ReadVt(c, &vt) && vt == Base() + 0x45E2BD0)
                        lastFlags.push_back({c, 0xFFFFFFFFu});
                }
        }
        for (auto& [c, was] : lastFlags)
        {
            uint16_t f58 = 0;
            uint8_t f54 = 0;
            if (!Read(c + 0x58, &f58) || !Read(c + 0x54, &f54))
                continue;
            const uint32_t now = (static_cast<uint32_t>(f54) << 16) | f58;
            if (now != was && was != 0xFFFFFFFFu && flagLines < 200)
            {
                ++flagLines;
                BPVR_LOG("piece flag trace: gun piece %llX +0x58 %04X -> %04X, +0x54 %02X -> %02X | eye %.1f cm behind the muzzle, game ADS %d",
                         static_cast<unsigned long long>(MeshResourceId(c)), was & 0xFFFF, f58, (was >> 16) & 0xFF, f54, g_eyeBehindCm.load(), gameAds ? 1 : 0);
            }
            was = now;
        }
    }
    // OPTIC LOD TRACE (2026-12-07; live 09:40: the glass clears, the body still vanishes just after, at a distance that
    // moved out with the setting). Every frame the optic node's LOD state -- +0x74 (low 3 bits = LOD; >> 7 & 0xF = the
    // table mode), +0x84 (low 29 = the level picked, bit 31 in range), +0x80 the metric, +0x78 the transition stamp --
    // and its per-level instances +0x30[0..2] with their flag byte +0x10 (the picker skips one with & 0xD0): a line on
    // each change (300 at most), with the eye distance. Shows whether the body going is the LOD 1 instance fading out.
    if (opticNode)
    {
        struct TraceState
        {
            uint16_t s74;
            uint32_t s84;
            uintptr_t inst[3];
            uint8_t f10[3];
            bool operator!=(const TraceState& o) const
            {
                return s74 != o.s74 || s84 != o.s84 || memcmp(inst, o.inst, sizeof(inst)) || memcmp(f10, o.f10, sizeof(f10));
            }
        };
        static TraceState last{};
        static int lines = 0;
        TraceState t{};
        float metric = 0.0f;
        long long stamp = 0;
        Read(opticNode + 0x74, &t.s74);
        Read(opticNode + 0x84, &t.s84);
        Read(opticNode + 0x80, &metric);
        Read(opticNode + 0x78, &stamp);
        ReadBytes(opticNode + 0x30, t.inst, sizeof(t.inst));
        for (int i = 0; i < 3; ++i)
            if (t.inst[i])
                Read(t.inst[i] + 0x10, &t.f10[i]);
        if (t != last && lines < 300)
        {
            ++lines;
            BPVR_LOG("optic LOD trace: +0x74 %04X (LOD %d, mode %d) +0x84 %08X, metric %.3f, stamp %lld | inst0 %p f %02X | inst1 %p f %02X | inst2 %p f %02X | eye %.1f cm behind the muzzle, game ADS %d",
                     t.s74, t.s74 & 7, (t.s74 >> 7) & 0xF, t.s84, metric, stamp, reinterpret_cast<void*>(t.inst[0]), t.f10[0], reinterpret_cast<void*>(t.inst[1]),
                     t.f10[1], reinterpret_cast<void*>(t.inst[2]), t.f10[2], g_eyeBehindCm.load(), gameAds ? 1 : 0);
        }
        last = t;
    }
#endif
