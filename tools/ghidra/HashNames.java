// Collects the 32-bit type hashes passed in EDX to a hash-lookup function (e.g. GetComponentByHash) and tries to
// name them: CRC32 / FNV-1a32 (as-is and lowercase, with/without "Component" suffix) of every string in
// analysis\strings_all.tsv plus a built-in list of known Anvil class names.
// Args: <outname> <lookupFuncAddr>   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.scalar.Scalar;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.zip.CRC32;

public class HashNames extends GhidraScript {
    private static final String[] KNOWN = {
        "Entity","EntityGroup","World","Human","Character","CharacterAI","PlayerDataItem","WeaponComponent","BipedComponent",
        "Visual","Skeleton","SkeletonComponent","AnimationComponent","PhysicComponent","RigidBody","CameraComponent",
        "SoundComponent","LightComponent","Weapon","WeaponSettings","Inventory","InventoryItem","InventoryComponent","Health",
        "HealthComponent","HitReactionComponent","Damage","DamageComponent","LocomotionComponent","NavigationComponent",
        "AIComponent","PlayerComponent","PlayerController","Controller","InputComponent","AimComponent","ShooterComponent",
        "FirearmComponent","Gun","GunComponent","Projectile","ProjectileComponent","Bullet","Grenade","Vehicle",
        "VehicleComponent","Drone","DroneComponent","Ghost","Player","LocalPlayer","GR_Player","GRPlayer","Avatar",
        "AvatarComponent","Soldier","Nomad","Pawn","Actor","ActorComponent","Component","TagComponent","CollisionComponent",
        "TriggerComponent","GameplayCamera","CameraController","FirstPersonCamera","ThirdPersonCamera","Biped","Animal",
        "CharacterController","CharacterControllerComponent","HumanStates","HumanStatesComponent","Fighter","FighterComponent",
        "Equipment","EquipmentComponent","Firearm","RangedWeapon","WeaponHolder","WeaponHolderComponent","Loadout",
        "LoadoutComponent","Stance","StanceComponent","Cover","CoverComponent","Stamina","StaminaComponent","Interaction",
        "InteractionComponent","Faction","FactionComponent","Perception","PerceptionComponent","Squad","SquadComponent",
        "Animator","AnimatorComponent","Ragdoll","RagdollComponent","Mover","MoverComponent","Motion","MotionComponent",
        "Transform","TransformComponent","Scope","ScopeComponent","Aim","Aiming","AimingComponent","Recoil","RecoilComponent",
        "Ammo","AmmoComponent","Magazine","Reload","Shoot","Fire","FireComponent","Trigger","Muzzle","Sight","Binoculars",
        "Parachute","Swim","Climb","Vault","Crouch","Prone","Sprint","Melee","MeleeComponent","Takedown","Health_Component"
    };
    private final Map<Long, String> names = new HashMap<>();

    private static long crc(String s) { CRC32 c = new CRC32(); c.update(s.getBytes(StandardCharsets.UTF_8)); return c.getValue(); }
    private static long fnv(String s) { long h = 0x811c9dc5L; for (byte b : s.getBytes(StandardCharsets.UTF_8)) { h ^= (b & 0xff); h = (h * 0x01000193L) & 0xffffffffL; } return h; }

    private void add(String s) {
        for (String v : new String[] { s, s.toLowerCase(), s + "Component", (s + "Component").toLowerCase() }) {
            names.putIfAbsent(crc(v), "crc32(\"" + v + "\")");
            names.putIfAbsent(fnv(v), "fnv1a(\"" + v + "\")");
        }
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        for (String k : KNOWN) add(k);
        try (BufferedReader br = new BufferedReader(new InputStreamReader(new FileInputStream("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\strings_all.tsv"), "UTF-8"))) {
            String line;
            while ((line = br.readLine()) != null) {
                String[] f = line.split("\t", 6);
                if (f.length == 6 && f[5].length() <= 64) add(f[5]);
            }
        }
        Address fn = toAddr(args[1]);
        Listing l = currentProgram.getListing();
        Map<Long, Integer> counts = new TreeMap<>();
        Map<Long, String> ex = new HashMap<>();
        for (Reference r : currentProgram.getReferenceManager().getReferencesTo(fn)) {
            if (!r.getReferenceType().isCall()) continue;
            Instruction in = l.getInstructionAt(r.getFromAddress());
            Instruction p = in == null ? null : in.getPrevious();
            for (int k = 0; k < 8 && p != null; k++, p = p.getPrevious()) {
                if (p.getMnemonicString().equals("CALL")) break;
                if (p.getMnemonicString().equals("MOV") && p.getNumOperands() == 2 && p.getDefaultOperandRepresentation(0).equals("EDX")) {
                    Object[] o = p.getOpObjects(1);
                    if (o.length == 1 && o[0] instanceof Scalar) {
                        long h = ((Scalar) o[0]).getUnsignedValue() & 0xffffffffL;
                        counts.merge(h, 1, Integer::sum);
                        ex.putIfAbsent(h, r.getFromAddress().toString());
                    }
                    break;
                }
            }
        }
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        pw.println("dictionary hashes: " + names.size() + "   distinct lookup hashes: " + counts.size());
        int named = 0;
        List<Map.Entry<Long, Integer>> list = new ArrayList<>(counts.entrySet());
        list.sort((a, b) -> b.getValue() - a.getValue());
        for (Map.Entry<Long, Integer> e : list) {
            String n = names.get(e.getKey());
            if (n != null) named++;
            pw.println(String.format("%08x  uses=%4d  %s  e.g. %s", e.getKey(), e.getValue(), n == null ? "" : n, ex.get(e.getKey())));
        }
        pw.println("named: " + named);
        pw.close();
        println("Wrote " + out + " distinct=" + counts.size() + " named=" + named);
    }
}
