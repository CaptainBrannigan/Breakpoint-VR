// For calls to the given input-query functions, records the immediate action id passed in EDX and groups them by
// calling function (with the vtable/data slots that reference that function, to identify its class).
// Args: <outname> <funcAddr>[:<funcAddr>...]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.scalar.Scalar;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class InputQueries extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        Listing l = currentProgram.getListing();
        ReferenceManager rm = currentProgram.getReferenceManager();
        Map<Function, TreeSet<String>> byFunc = new HashMap<>();
        Map<Long, Set<String>> byAction = new TreeMap<>();
        for (String fs : args[1].split(":")) {
            Address fa = toAddr(fs);
            String qn = getFunctionAt(fa) == null ? fs : getFunctionAt(fa).getName();
            for (Reference r : rm.getReferencesTo(fa)) {
                if (!r.getReferenceType().isCall()) continue;
                Instruction in = l.getInstructionAt(r.getFromAddress());
                Long id = null;
                Instruction p = in == null ? null : in.getPrevious();
                for (int k = 0; k < 6 && p != null; k++, p = p.getPrevious()) {
                    if (p.getMnemonicString().equals("CALL")) break;
                    if (p.getNumOperands() == 2 && p.getDefaultOperandRepresentation(0).equals("EDX")) {
                        Object[] o = p.getOpObjects(1);
                        if (p.getMnemonicString().equals("MOV") && o.length == 1 && o[0] instanceof Scalar) id = ((Scalar) o[0]).getUnsignedValue();
                        break;
                    }
                }
                Function f = l.getFunctionContaining(r.getFromAddress());
                if (f == null) continue;
                String tag = (id == null ? "?" : String.format("0x%x", id)) + (qn.endsWith("ca10") ? "" : "v");
                byFunc.computeIfAbsent(f, x -> new TreeSet<>()).add(tag);
                if (id != null) byAction.computeIfAbsent(id, x -> new TreeSet<>()).add(f.getName());
            }
        }
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        List<Map.Entry<Function, TreeSet<String>>> list = new ArrayList<>(byFunc.entrySet());
        list.sort((a, b) -> b.getValue().size() - a.getValue().size());
        pw.println("== functions by number of distinct actions queried (v = value query)");
        for (Map.Entry<Function, TreeSet<String>> e : list) {
            Function f = e.getKey();
            List<String> slots = new ArrayList<>();
            for (Reference r : rm.getReferencesTo(f.getEntryPoint())) {
                MemoryBlock b = currentProgram.getMemory().getBlock(r.getFromAddress());
                if (b != null && b.getName().equals(".xcode")) slots.add(r.getFromAddress().toString());
            }
            pw.println(String.format("%3d  %s @%s size=%d  slots=%s\n      %s", e.getValue().size(), f.getName(), f.getEntryPoint(),
                f.getBody().getNumAddresses(), slots, String.join(" ", e.getValue())));
        }
        pw.println("\n== actions -> functions");
        for (Map.Entry<Long, Set<String>> e : byAction.entrySet())
            pw.println(String.format("0x%03x (%3d fns): %s", e.getKey(), e.getValue().size(),
                String.join(" ", new ArrayList<>(e.getValue()).subList(0, Math.min(8, e.getValue().size())))));
        pw.close();
        println("Wrote " + out + " functions=" + byFunc.size());
    }
}
