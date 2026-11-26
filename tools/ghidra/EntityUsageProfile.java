// Profiles how callers use the object returned by a getter (e.g. GetLocalPlayer): walks forward from each call
// site tracking registers that hold the result (RAX, then copies, nonvolatile regs survive later calls) and counts
//   - field accesses [obj + d] (read/write, by operand text size)
//   - second-level accesses [[obj + d] + d2]
//   - direct callees invoked with obj in RCX (arg1) or RDX (arg2), or with a field pointer [obj+d] in RCX
//   - virtual calls through obj's vtable (slot displacements)
// Args: <outname> <getterAddr> [maxInsns=40]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.lang.Register;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;
import java.util.regex.*;

public class EntityUsageProfile extends GhidraScript {
    private static final Set<String> VOLATILE = new HashSet<>(Arrays.asList("RAX","RCX","RDX","R8","R9","R10","R11"));
    private static final Pattern MEM = Pattern.compile("\\[([A-Z0-9]+)(?: ([+-]) 0x([0-9a-f]+))?\\]");
    private final Map<String, Integer> fields = new HashMap<>(), second = new HashMap<>(), callees1 = new HashMap<>(),
        callees2 = new HashMap<>(), fieldCallees = new HashMap<>(), vslots = new HashMap<>(), fieldVslots = new HashMap<>();
    private final Map<String, Set<String>> examples = new HashMap<>();

    private static void inc(Map<String, Integer> m, String k) { m.merge(k, 1, Integer::sum); }
    private void ex(String k, Address a) { examples.computeIfAbsent(k, x -> new LinkedHashSet<>()); if (examples.get(k).size() < 3) examples.get(k).add(a.toString()); }

    private static String base(Register r) { return r == null ? null : r.getBaseRegister().getName(); }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        Address getter = toAddr(args[1]);
        int maxInsns = args.length > 2 ? Integer.parseInt(args[2]) : 40;
        Listing l = currentProgram.getListing();
        int sites = 0;
        for (Reference ref : currentProgram.getReferenceManager().getReferencesTo(getter)) {
            if (!ref.getReferenceType().isCall()) continue;
            Instruction call = l.getInstructionAt(ref.getFromAddress());
            if (call == null) continue;
            sites++;
            Set<String> obj = new HashSet<>(Collections.singleton("RAX"));
            Map<String, Long> fieldReg = new HashMap<>();   // reg -> d  (reg = [obj + d])
            Set<String> vptrReg = new HashSet<>();           // reg = [obj]
            Map<String, Long> fieldVptr = new HashMap<>();   // reg = [[obj + d]]
            Instruction in = call.getNext();
            for (int k = 0; k < maxInsns && in != null && !obj.isEmpty() || (k < maxInsns && in != null && !fieldReg.isEmpty()); k++, in = in.getNext()) {
                String m = in.getMnemonicString();
                if (m.equals("RET") || m.equals("JMP")) break;
                int nops = in.getNumOperands();
                String op0 = nops > 0 ? in.getDefaultOperandRepresentation(0) : "";
                String op1 = nops > 1 ? in.getDefaultOperandRepresentation(1) : "";
                if (m.equals("CALL")) {
                    Matcher mm = MEM.matcher(op0);
                    if (op0.startsWith("qword ptr [") && mm.find()) {
                        String r = mm.group(1);
                        long d = mm.group(3) == null ? 0 : Long.parseLong(mm.group(3), 16);
                        if (vptrReg.contains(r)) { String key = String.format("+0x%x", d); inc(vslots, key); ex("v" + key, in.getAddress()); }
                        if (fieldVptr.containsKey(r)) { String key = String.format("[obj+0x%x]->vslot +0x%x", fieldVptr.get(r), d); inc(fieldVslots, key); ex(key, in.getAddress()); }
                    } else {
                        Address[] flows = in.getFlows();
                        String tgt = flows.length > 0 ? nameAt(flows[0]) : op0;
                        if (obj.contains("RCX")) { inc(callees1, tgt); ex("c1" + tgt, in.getAddress()); }
                        if (obj.contains("RDX")) { inc(callees2, tgt); ex("c2" + tgt, in.getAddress()); }
                        if (fieldReg.containsKey("RCX")) { String key = String.format("[obj+0x%x] -> %s", fieldReg.get("RCX"), tgt); inc(fieldCallees, key); ex(key, in.getAddress()); }
                    }
                    for (String v : VOLATILE) { obj.remove(v); fieldReg.remove(v); vptrReg.remove(v); fieldVptr.remove(v); }
                    continue;
                }
                // memory operands
                for (int i = 0; i < nops; i++) {
                    String o = in.getDefaultOperandRepresentation(i);
                    Matcher mm = MEM.matcher(o);
                    if (!mm.find()) continue;
                    String r = mm.group(1);
                    long d = mm.group(3) == null ? 0 : Long.parseLong(mm.group(3), 16);
                    if (mm.group(2) != null && mm.group(2).equals("-")) d = -d;
                    String size = o.contains("ptr") ? o.substring(0, o.indexOf(" ptr")) : "lea";
                    if (obj.contains(r)) {
                        String key = String.format("+0x%03x %s %s", d, size, m.equals("LEA") ? "lea" : (i == 0 ? "W" : "R"));
                        inc(fields, key); ex(key, in.getAddress());
                    }
                    if (fieldReg.containsKey(r)) {
                        String key = String.format("[obj+0x%x]+0x%x %s %s", fieldReg.get(r), d, size, m.equals("LEA") ? "lea" : (i == 0 ? "W" : "R"));
                        inc(second, key); ex(key, in.getAddress());
                    }
                }
                // register dataflow
                if (nops >= 1) {
                    Object[] d0 = in.getOpObjects(0);
                    String dst = (d0.length == 1 && d0[0] instanceof Register && !op0.contains("[")) ? base((Register) d0[0]) : null;
                    if (dst != null && !m.equals("CMP") && !m.equals("TEST") && !m.startsWith("J") && !m.equals("PUSH")) {
                        boolean wasObj = obj.contains(dst);
                        // classify the new value of dst
                        String newKind = null; long newD = 0;
                        if (m.equals("MOV") && nops > 1) {
                            Object[] s0 = in.getOpObjects(1);
                            Matcher mm = MEM.matcher(op1);
                            if (!op1.contains("[") && s0.length == 1 && s0[0] instanceof Register && obj.contains(base((Register) s0[0])) && op0.startsWith("R")) newKind = "obj";
                            else if (op1.startsWith("qword ptr [") && mm.find()) {
                                String r = mm.group(1);
                                long d = mm.group(3) == null ? 0 : Long.parseLong(mm.group(3), 16);
                                if (obj.contains(r)) { if (d == 0) newKind = "vptr"; else { newKind = "field"; newD = d; } }
                                else if (fieldReg.containsKey(r) && d == 0) { newKind = "fvptr"; newD = fieldReg.get(r); }
                            }
                        }
                        obj.remove(dst); fieldReg.remove(dst); vptrReg.remove(dst); fieldVptr.remove(dst);
                        if ("obj".equals(newKind)) obj.add(dst);
                        else if ("vptr".equals(newKind)) vptrReg.add(dst);
                        else if ("field".equals(newKind)) fieldReg.put(dst, newD);
                        else if ("fvptr".equals(newKind)) fieldVptr.put(dst, newD);
                        if (wasObj && newKind == null && m.equals("TEST")) obj.add(dst);
                    }
                }
            }
        }
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        pw.println("getter " + getter + " call sites: " + sites);
        dump(pw, "FIELDS [obj+d]", fields, "", 70);
        dump(pw, "SECOND LEVEL [[obj+d]+d2]", second, "", 70);
        dump(pw, "CALLEES with obj in RCX", callees1, "c1", 50);
        dump(pw, "CALLEES with obj in RDX", callees2, "c2", 25);
        dump(pw, "CALLEES with field [obj+d] in RCX", fieldCallees, "", 50);
        dump(pw, "VIRTUAL SLOTS on obj vtable", vslots, "v", 30);
        dump(pw, "VIRTUAL SLOTS on field objects", fieldVslots, "", 40);
        pw.close();
        println("Wrote " + out + " sites=" + sites);
    }

    private String nameAt(Address a) {
        Function f = getFunctionAt(a);
        return f == null ? a.toString() : f.getName();
    }

    private void dump(PrintWriter pw, String title, Map<String, Integer> m, String exPrefix, int n) {
        pw.println("\n== " + title);
        m.entrySet().stream().sorted((a, b) -> b.getValue() - a.getValue()).limit(n).forEach(e ->
            pw.println(String.format("%5d  %-60s e.g. %s", e.getValue(), e.getKey(),
                String.join(" ", examples.getOrDefault(exPrefix + e.getKey(), Collections.emptySet())))));
    }
}
