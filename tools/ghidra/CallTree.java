// Prints the caller tree of a function (who calls it, who calls those, ...), following direct calls and
// noting DATA references (vtable / delegate slots) as leaves. Optionally decompiles every function in the tree.
// Args: <outname> <addr> [depth=6] [maxPerLevel=10] [decompile=0|1]
// Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.decompiler.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class CallTree extends GhidraScript {
    private PrintWriter pw;
    private ReferenceManager rm;
    private Listing l;
    private int maxPer;
    private final LinkedHashSet<Function> seen = new LinkedHashSet<>();

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        pw = new PrintWriter(new FileWriter(out));
        rm = currentProgram.getReferenceManager();
        l = currentProgram.getListing();
        Function root = l.getFunctionContaining(toAddr(args[1]));
        int depth = args.length > 2 ? Integer.parseInt(args[2]) : 6;
        maxPer = args.length > 3 ? Integer.parseInt(args[3]) : 10;
        boolean dec = args.length > 4 && args[4].equals("1");
        walk(root, 0, depth);
        if (dec) {
            DecompInterface di = new DecompInterface();
            di.openProgram(currentProgram);
            for (Function f : seen) {
                pw.println("==================================================================");
                pw.println(f.getName() + " @ " + f.getEntryPoint() + "  size=" + f.getBody().getNumAddresses());
                DecompileResults r = di.decompileFunction(f, 60, monitor);
                pw.println(r != null && r.decompileCompleted() ? r.getDecompiledFunction().getC() : "DECOMPILE FAILED");
            }
            di.dispose();
        }
        pw.close();
        println("Wrote " + out);
    }

    private void walk(Function f, int lvl, int max) {
        String ind = "  ".repeat(lvl);
        boolean again = !seen.add(f);
        pw.println(ind + f.getName() + " @" + f.getEntryPoint() + " size=" + f.getBody().getNumAddresses() + (again ? "  (seen)" : ""));
        if (again || lvl >= max) return;
        List<Function> callers = new ArrayList<>();
        List<String> data = new ArrayList<>();
        for (Reference r : rm.getReferencesTo(f.getEntryPoint())) {
            Address from = r.getFromAddress();
            if (r.getReferenceType().isCall() || r.getReferenceType().isJump()) {
                Function c = l.getFunctionContaining(from);
                if (c != null && !callers.contains(c)) callers.add(c);
            } else {
                MemoryBlock b = currentProgram.getMemory().getBlock(from);
                String bn = b == null ? "?" : b.getName();
                if (bn.equals(".TGT1") || bn.equals(".pdata")) continue; // unwind tables
                Function c = l.getFunctionContaining(from);
                data.add((c == null ? "" : c.getName() + ":") + from + "(" + bn + ")");
            }
        }
        if (!data.isEmpty()) pw.println(ind + "  data refs: " + String.join(", ", data));
        int n = 0;
        for (Function c : callers) {
            if (n++ >= maxPer) { pw.println(ind + "  ... " + (callers.size() - maxPer) + " more callers"); break; }
            walk(c, lvl + 1, max);
        }
    }
}
