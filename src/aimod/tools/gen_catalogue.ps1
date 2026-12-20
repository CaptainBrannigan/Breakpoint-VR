# GRB AI Tuner: generates ai_names.h and ai_catalogue.inc (in src\aimod) from the read-only analysis of the game's
# data (the reflection scan of the analysed GRB.exe dump and the unpacked DB container of DataPC_patch_01.forge).
# Nothing here touches the game; it only reads the analysis files and writes the two generated sources.
#
# Usage:
#   & "...\src\aimod\tools\gen_catalogue.ps1" -Analysis <folder> [-Vocabulary] [-Report <file>]
# The catalogue: the AI records, the config roots and the curves (XCurve records) the AI records reference, one hop
# (e.g. the visual detection fill-time curves). Users per record: the config roots that reference it directly or
# through one record they reference.
# <folder> holds: types.txt (TypeInfo + property scan), ai_records.tsv and db_objects.tsv (object index of the DB
# container: index, offset, class hash, 64-bit id, payload bytes, name), dbcontainer.bin (the unpacked container),
# hashnames.txt (CRC32 matches of the binary's own strings).
# -Vocabulary also tries a dictionary of AI words (1-3 word names) against the AI classes' property hashes and lists
# the hits in the report for review; accepted ones go into names_curated.txt by hand (they are only ever used from
# there, so a stray hash collision can't slip in unreviewed).
param(
    [Parameter(Mandatory)][string]$Analysis,
    [switch]$Vocabulary,
    [string]$Report = ""
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$outDir = Split-Path $here -Parent
$curated = Join-Path $here 'names_curated.txt'

$src = @"
using System;
using System.IO;
using System.Linq;
using System.Text;
using System.Collections.Generic;

public static class AiGen {
    static uint[] tab;
    public static uint Crc(string s) {
        if (tab == null) {
            tab = new uint[256];
            for (uint i = 0; i < 256; i++) { uint c = i; for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1; tab[i] = c; }
        }
        uint crc = 0xFFFFFFFFu;
        foreach (char ch in s) crc = tab[(crc ^ (byte)ch) & 0xFF] ^ (crc >> 8);
        return ~crc;
    }

    class Prop { public uint Hash, Kind, EKind, Off, Type, Flags; }
    class TypeRec { public ulong Addr, Parent; public uint Cls, ParentCls; public uint Size; public List<Prop> Props = new List<Prop>(); }
    class Rec { public ulong Id; public uint Cls; public int Pay; public string Name; public long Off; }

    static Dictionary<uint, TypeRec> byCls = new Dictionary<uint, TypeRec>();
    static Dictionary<ulong, TypeRec> byAddr = new Dictionary<ulong, TypeRec>();

    static void LoadTypes(string path) {
        TypeRec cur = null;
        var dup = new HashSet<uint>();
        foreach (var line in File.ReadLines(path)) {
            if (line.StartsWith("T ")) {
                var f = line.Split('\t');
                cur = new TypeRec();
                cur.Addr = Convert.ToUInt64(f[0].Substring(2), 16);
                cur.Size = Convert.ToUInt32(f[2].Substring(5), 16);
                ulong h64 = Convert.ToUInt64(f[5].Substring(4), 16);
                cur.Cls = (uint)(h64 >> 32); cur.ParentCls = (uint)h64;
                cur.Parent = Convert.ToUInt64(f[6].Substring(7), 16);
                byAddr[cur.Addr] = cur;
                if (byCls.ContainsKey(cur.Cls)) dup.Add(cur.Cls); else byCls[cur.Cls] = cur;
            } else if (line.StartsWith("  P ") && cur != null) {
                var f = line.Trim().Split('\t');
                var p = new Prop();
                p.Hash = Convert.ToUInt32(f[0].Substring(2), 16);
                p.Kind = Convert.ToUInt32(f[1].Substring(5), 16);
                p.EKind = Convert.ToUInt32(f[2].Substring(3), 16);
                string off = f[3].Substring(4); int arrow = off.IndexOf("->"); if (arrow >= 0) off = off.Substring(0, arrow);
                p.Off = Convert.ToUInt32(off, 16);
                p.Type = Convert.ToUInt32(f[4].Substring(5), 16);
                p.Flags = Convert.ToUInt32(f[5].Substring(6), 16);
                cur.Props.Add(p);
            }
        }
        foreach (var c in dup) byCls.Remove(c); // ambiguous class hashes (junk scan hits) are never used for names
    }

    static List<Rec> LoadRecs(string tsv) {
        var l = new List<Rec>();
        foreach (var line in File.ReadLines(tsv)) {
            var f = line.Split('\t'); if (f.Length < 6) continue;
            l.Add(new Rec { Off = Convert.ToInt64(f[1].Substring(2), 16), Cls = Convert.ToUInt32(f[2].Substring(2), 16),
                            Id = Convert.ToUInt64(f[3].Substring(2), 16), Pay = int.Parse(f[4]), Name = f[5] });
        }
        return l;
    }

    // Every class reachable from a set: the parent chain and the struct / element types of the properties.
    static void Collect(uint cls, HashSet<uint> classes, HashSet<uint> hashes, int depth) {
        TypeRec t; if (!byCls.TryGetValue(cls, out t)) { hashes.Add(cls); return; }
        if (!classes.Add(cls)) return;
        hashes.Add(cls);
        for (TypeRec p = t; p != null; p = byAddr.ContainsKey(p.Parent) ? byAddr[p.Parent] : null) {
            hashes.Add(p.Cls);
            foreach (var pr in p.Props) {
                hashes.Add(pr.Hash);
                if (pr.Type != 0) hashes.Add(pr.Type);
                // Embedded structs (what the engine expands) and referenced config objects (handles, pointers).
                bool embedded = pr.Kind == 0x13 || pr.Kind == 0x16 || pr.EKind == 0x13 || pr.EKind == 0x16;
                bool referenced = pr.Kind == 0x12 || pr.Kind == 0x14 || pr.Kind == 0x1C || pr.Kind == 0x1E ||
                                  pr.EKind == 0x12 || pr.EKind == 0x14 || pr.EKind == 0x1C || pr.EKind == 0x1E;
                if (pr.Type != 0 && ((embedded && depth < 3) || (referenced && depth < 2)))
                    Collect(pr.Type, classes, hashes, depth + 1);
            }
            if (p.Parent == 0) break;
        }
    }

    static string Esc(string s) { return s.Replace("\\", "\\\\").Replace("\"", "\\\""); }

    static bool Has(string n, string s) { return n.IndexOf(s, StringComparison.OrdinalIgnoreCase) >= 0; }

    // Section / group of one record (first rule that matches). teamOnly: only teammate roots use it; notTeam: other roots
    // use it and no teammate root does (a teammate-looking class then stays out of Teammates).
    static void Classify(Rec r, bool teamOnly, bool notTeam, out string sec, out string grp) {
        string n = r.Name; uint c = r.Cls;
        bool tm = ((Has(n, "Teammate") || Has(n, "TeamMate")) && !Has(n, "NoTargetableByTeammates")) || teamOnly ||
                  ((c == 0x427EB427 || c == 0x5ED84185) && n.StartsWith("TM8_"));
        sec = "Other"; grp = "Other AI records";
        // 2026-12-20: the classes the Behaviour tab needs (FollowFormation, DBFollowSettings, DB_OrderSetting,
        // DBWeaponUsageData): the escort / hired-gun formations are not the teammates'.
        if ((c == 0x427EB427 || c == 0x5ED84185) && !n.StartsWith("TM8_") && !(c == 0x5ED84185 && n == "DBFollowSettings_Wasp")) {
            sec = "Other"; grp = "Escort formations"; return;
        }
        if (c == 0x2A1FF55D || c == 0xBEEE7A84 || c == 0x6B56BDE2 || c == 0x4F762778) {
            if (n.StartsWith("SC_TGT_Teammate")) { sec = "Teammates"; grp = "Config roots"; }
            else if (c == 0x2A1FF55D) { sec = "Enemies"; grp = "Config roots"; }
            else if (c == 0x6B56BDE2) { sec = "Drones and vehicles"; grp = "Config roots"; }
            else if (c == 0x4F762778) { sec = "Animals"; grp = "Config roots"; }
            else { sec = "Other"; grp = "Civilian config roots"; }
            return;
        }
        if (Has(n, "Animal")) { sec = "Animals"; grp = "Animals"; return; }
        if (n.StartsWith("DBDroid") || n.StartsWith("DBAutonomous") || n.StartsWith("DBSensorShapeDroid") || n.StartsWith("DBDriveAI") ||
            (c == 0x1476F64D && (Has(n, "_DC_") || Has(n, "Droid")))) { sec = "Drones and vehicles"; grp = n.StartsWith("DBDriveAI") ? "Vehicle drivers" : "Drones"; return; }
        // The autofollow configs are the escorted allies' (civilians, VIPs), not the teammates'.
        if (c == 0xBD3987FB && Has(n, "Autofollow")) { sec = "Other"; grp = "Escorted allies (autofollow)"; return; }
        if (tm || (!notTeam && (c == 0x35021F9D || c == 0xB75A59BC || c == 0xD0EA61A6 || c == 0xB7986A05 || c == 0xAC40819C || c == 0x24747461 ||
            c == 0x461A62A7 || c == 0xE3DB774B || c == 0x5DEE4E08))) {
            sec = "Teammates";
            if (c == 0x427EB427 || c == 0x5ED84185) grp = "Positioning";
            else if (c == 0x5DEE4E08) grp = "Orders";
            else if (c == 0xBD3987FB || c == 0xAC40819C) grp = "Follow";
            else if (c == 0x35021F9D || c == 0xB75A59BC || c == 0xD0EA61A6 || c == 0xB7986A05) grp = "Orders";
            else if (c == 0x24747461) grp = "Target";
            else if (c == 0xC35EBF27 || c == 0xAD245000 || c == 0x565E1210 || c == 0xC7DF969B || c == 0xBBEE5DCC) grp = "Detection";
            else if (c == 0x97B59592 || c == 0xA3851E73 || c == 0x8AA5B727) grp = "Cover";
            else if (c == 0x4A7250C8 || c == 0x461A62A7) grp = "Revive";
            else if (c == 0x05D37DE6) grp = "Locomotion";
            else if (c == 0x6C925BAA || c == 0x12760668 || c == 0x86BE80D7 || c == 0xF7C92FE4) grp = "Weapon usage";
            else if (c == 0x5BCB9CCE) grp = "Grenades";
            else if (c == 0xE3DB774B) grp = "Sync shot";
            else grp = "General";
            return;
        }
        if (Has(n, "Civilian") || Has(n, "FleeingMan")) { sec = "Other"; grp = "Civilians"; return; }
        switch (c) {
            case 0xA88736F5: case 0x0769A401: sec = "Enemies"; grp = "Aiming"; return;
            case 0xC35EBF27: case 0x565E1210: sec = "Enemies"; grp = "Visual detection"; return;
            case 0xAD245000: case 0xC7DF969B: case 0xF7D7A528: case 0xECAEFB33: case 0xBBEE5DCC: sec = "Enemies"; grp = "Sound detection"; return;
            case 0x98879FE3: case 0x6BCB0738: case 0x1D553548: case 0xA372FA3B: case 0xBD284554: case 0xCA220AFB: case 0x93765495: case 0xCC9535B2:
                sec = "Enemies"; grp = "Perception"; return;
            case 0x73673C19: case 0x61FAFD19: sec = "Enemies"; grp = "Reaction"; return;
            case 0xCF946F3D: sec = "Enemies"; grp = "Confidence"; return;
            case 0xFF09C412: sec = "Enemies"; grp = "Assault"; return;
            case 0x97B59592: case 0xA3851E73: case 0x8AA5B727: case 0x1F544CC2: case 0xEF12DAE5: case 0x0E0F8D37: sec = "Enemies"; grp = "Cover"; return;
            case 0xA5653BBF: case 0x9774B2FC: case 0x3509A586: sec = "Enemies"; grp = "Chase and search"; return;
            case 0x1476F64D: case 0xBA69EBAA: sec = "Enemies"; grp = "Target"; return;
            case 0x05D37DE6: sec = "Enemies"; grp = "Locomotion"; return;
            case 0x5BCB9CCE: case 0xEB8563A6: case 0x31794CAC: sec = "Enemies"; grp = "Grenades"; return;
            case 0x6C925BAA: case 0x12760668: case 0xF7C92FE4: sec = "Enemies"; grp = "Weapon usage"; return;
            case 0x61810935: case 0x4E27AD98: case 0x6E77432E: case 0x131086DD: case 0x5C0AE1B2: case 0xF3A25740: case 0xB086D114:
                sec = "Enemies"; grp = "Fighting behaviour"; return;
            case 0x0EDDF5F8: case 0xEFB394E7: case 0x07BECB9F: case 0x5E26B2FC: case 0x77C0E5D4: case 0xF744A279: case 0x5A26CDFB:
            case 0x5F09E026: case 0x7B15D0D4: case 0x4A7250C8: case 0x9953A17F: case 0xED8FDF10: case 0x3AD6522B: case 0x27BC138A:
            case 0xC6A02506: case 0x88D6E5D7: case 0x9B369E3D: case 0xF0A7EB4E:
                sec = "Enemies"; grp = "General"; return;
        }
    }

    public static string Run(string dir, string outDir, string curated, bool vocab, string report) {
        var log = new StringBuilder();
        if (Crc("Entity") != 0x0984415E) return "CRC32 self-test failed";
        LoadTypes(Path.Combine(dir, "types.txt"));
        var ai = LoadRecs(Path.Combine(dir, "ai_records.tsv"));
        var all = LoadRecs(Path.Combine(dir, "db_objects.tsv"));
        uint[] rootCls = { 0x2A1FF55D, 0xBEEE7A84, 0x6B56BDE2, 0x4F762778 };
        var roots = all.Where(r => rootCls.Contains(r.Cls)).ToList();

        // Catalogue = the AI records plus the config roots, one row per id...
        var cat = new List<Rec>(); var seen = new HashSet<ulong>();
        foreach (var r in ai.Concat(roots)) if (seen.Add(r.Id)) cat.Add(r);
        // 2026-12-20 (Behaviour tab, proposal E4): classes the AI record list doesn't have -- the follow formations
        // (427EB427), follow settings (5ED84185), the teammate order settings (5DEE4E08), weapon usage data (F7C92FE4) and
        // the sensor shapes (sector / sphere / three-sector: A372FA3B, BD284554, CC9535B2). The curves they reference (e.g.
        // the TM8_Overlord_* formation scoring curves) come in with the one-hop curve pass below.
        uint[] extraCls = { 0x427EB427, 0x5ED84185, 0x5DEE4E08, 0xF7C92FE4, 0xA372FA3B, 0xBD284554, 0xCC9535B2 };
        int addedExtra = 0;
        foreach (var r in all) if (extraCls.Contains(r.Cls) && seen.Add(r.Id)) { cat.Add(r); addedExtra++; }
        byte[] bin = File.ReadAllBytes(Path.Combine(dir, "dbcontainer.bin"));
        // (the records a record's payload references: raw 64-bit ids of records in a set)
        Func<Rec, HashSet<ulong>, HashSet<ulong>> refsIn = (r, set) => {
            var refs = new HashSet<ulong>();
            long p = r.Off + 12 + r.Name.Length + 1 + 12;
            for (long o = p; o + 8 <= p + r.Pay && o + 8 <= bin.Length; o++) {
                ulong v = BitConverter.ToUInt64(bin, (int)o);
                if (v != r.Id && set.Contains(v)) refs.Add(v);
            }
            return refs;
        };
        // ... plus the curves (XCurve records) they reference, one hop: e.g. the visual detection configs' fill-time
        // curves (MinimumTimeToFill_*, Teammate_DetectionSpeed), whose points set how fast the detection gauge fills.
        const uint kCurveCls = 0x0165AE97;
        var curveIds = new HashSet<ulong>(all.Where(r => r.Cls == kCurveCls).Select(r => r.Id));
        var allById = new Dictionary<ulong, Rec>(); foreach (var r in all) if (!allById.ContainsKey(r.Id)) allById[r.Id] = r;
        int addedCurves = 0;
        foreach (var r in cat.ToList())
            foreach (var v in refsIn(r, curveIds))
                if (seen.Add(v)) { cat.Add(allById[v]); addedCurves++; }

        // Static users: which roots reference which records (raw 64-bit ids in the root payloads), directly or through one
        // record they reference (a root -> its visual detection config -> that config's curves). Never through another root.
        var idSet = new HashSet<ulong>(cat.Select(r => r.Id));
        var refsOf = new Dictionary<ulong, HashSet<ulong>>();
        foreach (var r in cat) refsOf[r.Id] = refsIn(r, idSet);
        var rootIds = new HashSet<ulong>(roots.Select(r => r.Id));
        var teamUsers = new Dictionary<ulong, int>(); var otherUsers = new Dictionary<ulong, int>();
        foreach (var r in roots) {
            bool team = r.Name.StartsWith("SC_TGT_Teammate");
            HashSet<ulong> direct; if (!refsOf.TryGetValue(r.Id, out direct)) direct = refsIn(r, idSet);
            var refs = new HashSet<ulong>(direct);
            foreach (var d in direct) if (!rootIds.Contains(d)) foreach (var v in refsOf[d]) if (v != r.Id) refs.Add(v);
            foreach (var v in refs) { var d = team ? teamUsers : otherUsers; int n; d.TryGetValue(v, out n); d[v] = n + 1; }
        }
        // Who references each record (for the curves' section and group).
        var refBy = new Dictionary<ulong, List<ulong>>();
        foreach (var kv in refsOf) foreach (var v in kv.Value) { List<ulong> l; if (!refBy.TryGetValue(v, out l)) refBy[v] = l = new List<ulong>(); l.Add(kv.Key); }

        // Hashes of every AI class (record classes, roots, their parents and embedded struct types).
        var classes = new HashSet<uint>(); var aiHashes = new HashSet<uint>();
        foreach (var r in cat) Collect(r.Cls, classes, aiHashes, 0);

        var names = new SortedDictionary<uint, string>(); var source = new Dictionary<uint, string>();
        Action<uint, string, string> add = (h, n, s) => { if (!names.ContainsKey(h)) { names[h] = n; source[h] = s; } };
        // 1. Class names: a record name or its prefix up to an underscore whose CRC32 is the record's class hash.
        foreach (var r in all) {
            if (!aiHashes.Contains(r.Cls)) continue;
            string n = r.Name; int u = n.Length;
            while (u > 0) { string c = n.Substring(0, u); if (Crc(c) == r.Cls) { add(r.Cls, c, "record name"); break; } u = n.LastIndexOf('_', u - 1); if (u <= 0) break; }
        }
        // 2. Curated names (reviewed by hand), kept only if their CRC32 is an AI hash.
        int curN = 0, curBad = 0;
        if (File.Exists(curated)) foreach (var raw in File.ReadLines(curated)) {
            string l = raw.Trim(); if (l.Length == 0 || l.StartsWith("#")) continue;
            uint h = Crc(l); if (aiHashes.Contains(h)) { add(h, l, "curated"); curN++; } else { curBad++; log.AppendLine("curated name with no AI hash: " + l); }
        }
        // 3. The binary's own strings whose CRC32 matched (hashnames.txt), on AI hashes only.
        foreach (var raw in File.ReadLines(Path.Combine(dir, "hashnames.txt"))) {
            var f = raw.Split(' '); if (f.Length < 4) continue;
            uint h = Convert.ToUInt32(f[2], 16); string n = f[3];
            if (Crc(n) == h && aiHashes.Contains(h)) add(h, n, "binary string");
        }

        // Optional dictionary search, report only.
        var vhits = new List<string>();
        if (vocab) {
            string[] W = ("Min Max Time Delay Duration Distance Range Radius Speed Angle Chance Probability Threshold Timer Cooldown Rate Factor Multiplier Modifier Scale Weight Score " +
                "Priority Count Number Amount Value Offset Height Ratio Interval Frequency Limit Percent Bonus Penalty Reaction React Detection Detect Visual Sound Noise Sight Vision " +
                "Hearing Perception Alert Alerted Suspicious Suspicion Investigate Investigation Search Combat Fight Fighting Engage Engagement Attack Assault Charge Flank Retreat " +
                "Regroup Hold Follow Order Orders Move Movement Run Sprint Walk Crouch Prone Stand Cover Peek Shoot Shot Shooting Fire Firing Aim Aiming Target Targeting Enemy " +
                "Player Leader Teammate Squad Team Ally Grenade Revive Heal Health Damage Hit Kill Death Dead Down Downed Position Path Destination Spot Spotted Mark Marked Sync Wait " +
                "Idle Stealth Prudent Aggressive Teleport Lost Last Known Memory Forget Gauge Confidence Courage Panic Fear Suppression Burst Bullet Accuracy Spread Precision Initial " +
                "Start End Close Near Far Long Short Mid Medium Default Base Inner Outer Cone Fov Horizontal Vertical Side Front Back Behind Seconds Meters Sqr Squared Reach Lock " +
                "Lose Stop Slow Fast Reload Weapon Ammo Burst Volley Interrupt Response Answer Emote Order Command Gesture Go To Here There Self Group Member Members Next Current " +
                "Previous Random Global Local World Cancel Enter Exit Leave Arrive Arrival Approach Chase Escape Flee Hide Wake Sleep Fov Field View Direction Dir Look Turn " +
                "Rotation Yaw Pitch Ground Air Vehicle Car Heli Boat Exposure Exposed Visible Visibility Hidden Light Dark Night Day Rain Fog Bush Foliage Vegetation Up").Split(' ').Distinct().ToArray();
            string[] P = { "", "m_", "Is", "Can", "Use", "Has", "b", "f", "m_f", "m_b", "Need", "Should" };
            var hitSet = new HashSet<uint>(aiHashes.Where(h => !names.ContainsKey(h)));
            Action<string> tryName = s => {
                uint h = Crc(s); if (!hitSet.Contains(h)) return;
                // Where the hash lands (class name or hash, kind, offset), for the coherence review.
                var at = new List<string>();
                foreach (var c in classes) { TypeRec t; if (!byCls.TryGetValue(c, out t)) continue;
                    foreach (var pr in t.Props) if (pr.Hash == h) at.Add((names.ContainsKey(c) ? names[c] : c.ToString("X8")) + " k" + pr.Kind.ToString("X2") + " +" + pr.Off.ToString("X")); }
                if (classes.Contains(h)) at.Add("(a class hash)");
                vhits.Add(h.ToString("X8") + "\t" + s + "\t" + string.Join("; ", at));
            };
            foreach (var p in P) foreach (var a in W) { tryName(p + a); foreach (var b in W) tryName(p + a + b); }
            string[] M = { "Min", "Max", "Base", "Default", "Initial", "Close", "Near", "Far", "Long", "Short" };
            foreach (var m in M) foreach (var a in W) foreach (var b in W) { tryName(m + a + b); tryName(a + b + m); tryName(a + m + b); }
        }

        // ai_names.h
        var nh = new StringBuilder();
        nh.AppendLine("#pragma once");
        nh.AppendLine("// GENERATED by tools\\gen_catalogue.ps1 -- do not edit by hand (edit tools\\names_curated.txt and rerun).");
        nh.AppendLine("// CRC32 property / class names of the AI data classes. Only coherent names: a record name whose CRC32 is its class");
        nh.AppendLine("// hash, the game binary's own strings whose CRC32 matched, and names reviewed by hand (names_curated.txt). A field");
        nh.AppendLine("// without an entry is shown as its hash.");
        nh.AppendLine("#include <cstdint>");
        nh.AppendLine("namespace bpai::names {");
        nh.AppendLine("struct Entry { uint32_t hash; const char* name; };");
        nh.AppendLine("inline constexpr Entry kNames[] = {");
        foreach (var kv in names) nh.AppendFormat("    {{0x{0:X8}u, \"{1}\"}}, // {2}\n", kv.Key, Esc(kv.Value), source[kv.Key]);
        nh.AppendLine("};");
        nh.AppendLine("} // namespace bpai::names");
        File.WriteAllText(Path.Combine(outDir, "ai_names.h"), nh.ToString().Replace("\r\n", "\n"));

        // ai_catalogue.inc
        var order = new[] { "Teammates", "Enemies", "Drones and vehicles", "Animals", "Other" };
        var secOf = new Dictionary<ulong, string>(); var grpOf = new Dictionary<ulong, string>();
        foreach (var r in cat) {
            string s, g; int tu, ou; teamUsers.TryGetValue(r.Id, out tu); otherUsers.TryGetValue(r.Id, out ou);
            Classify(r, tu > 0 && ou == 0, tu == 0 && ou > 0, out s, out g); secOf[r.Id] = s; grpOf[r.Id] = g;
        }
        // A curve goes where the records using it are: their section (Enemies first when mixed) and "<their group> curves".
        foreach (var r in cat) {
            List<ulong> users; if (r.Cls != kCurveCls || !refBy.TryGetValue(r.Id, out users)) continue;
            var by = users.Where(u => u != r.Id && secOf.ContainsKey(u) && allById[u].Cls != kCurveCls).Select(u => new { S = secOf[u], G = grpOf[u] }).ToList();
            if (by.Count == 0) continue;
            string s = by.Select(x => x.S).Distinct().Count() == 1 ? by[0].S : by.Any(x => x.S == "Enemies") ? "Enemies" : order.First(o => by.Any(x => x.S == o));
            string g = by.Where(x => x.S == s).GroupBy(x => x.G).OrderByDescending(x => x.Count()).ThenBy(x => x.Key).First().Key;
            secOf[r.Id] = s; grpOf[r.Id] = g + " curves";
        }
        var rows = cat.Select(r => new { R = r, S = secOf[r.Id], G = grpOf[r.Id] })
                      .OrderBy(x => Array.IndexOf(order, x.S)).ThenBy(x => x.G).ThenBy(x => x.R.Name).ToList();
        var ci = new StringBuilder();
        ci.AppendLine("// GENERATED by tools\\gen_catalogue.ps1 -- do not edit by hand.");
        ci.AppendLine("// {64-bit object id, class hash, record name, section, group, teammate roots using it, other roots using it}");
        ci.AppendLine("// The user counts are static: the config roots' references in the shipped DB container (DataPC_patch_01.forge),");
        ci.AppendLine("// directly or through one record they reference. The XCurve rows are the curves the AI records reference (one hop).");
        foreach (var x in rows) {
            int t, o; teamUsers.TryGetValue(x.R.Id, out t); otherUsers.TryGetValue(x.R.Id, out o);
            ci.AppendFormat("{{0x{0:X16}ull, 0x{1:X8}u, \"{2}\", \"{3}\", \"{4}\", {5}, {6}}},\n", x.R.Id, x.R.Cls, Esc(x.R.Name), x.S, x.G, t, o);
        }
        File.WriteAllText(Path.Combine(outDir, "ai_catalogue.inc"), ci.ToString().Replace("\r\n", "\n"));

        if (report.Length > 0) {
            var rp = new StringBuilder();
            rp.AppendLine("names: " + names.Count + " (curated " + curN + ", rejected " + curBad + ")");
            foreach (var kv in names) rp.AppendLine(kv.Key.ToString("X8") + "\t" + kv.Value + "\t" + source[kv.Key]);
            rp.AppendLine("== groups");
            foreach (var g in rows.GroupBy(x => x.S + " / " + x.G)) rp.AppendLine(g.Count() + "\t" + g.Key);
            rp.AppendLine("== shared (static)");
            foreach (var x in rows) { int t, o; teamUsers.TryGetValue(x.R.Id, out t); otherUsers.TryGetValue(x.R.Id, out o); if (t > 0) rp.AppendLine(x.R.Name + "\tteam " + t + "\tother " + o + "\t" + x.S + "/" + x.G); }
            rp.AppendLine("== vocabulary hits (" + vhits.Count + ")");
            foreach (var h in vhits.Distinct()) rp.AppendLine(h);
            rp.Append(log);
            File.WriteAllText(report, rp.ToString());
        }
        return "names " + names.Count + ", catalogue " + rows.Count + " records (" + roots.Count + " roots, " + addedExtra + " Behaviour-tab records, " + addedCurves + " curves one hop away), AI classes " + classes.Count + ", AI hashes " + aiHashes.Count + ", vocabulary hits " + vhits.Count;
    }
}
"@
Add-Type -TypeDefinition $src -Language CSharp
[AiGen]::Run($Analysis, $outDir, $curated, [bool]$Vocabulary, $Report)
