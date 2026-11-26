// For each given data address, walks backward (up to 0x4000 bytes) and lists the nearest addresses that code
// references (likely the start of the containing global object), with the referencing functions.
// Args: <outname> <addr>[:<addr>...]   Output: C:/Dev/VR Mod/Breakpoint/analysis/<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class NearestRefs extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:/Dev/VR Mod/Breakpoint/analysis/" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        ReferenceManager rm = currentProgram.getReferenceManager();
        Listing l = currentProgram.getListing();
        for (String s : args[1].split(":")) {
            Address a = toAddr(s);
            pw.println("=== " + a);
            int found = 0;
            for (int back = 0; back <= 0x4000 && found < 4; back++) {
                Address c = a.subtract(back);
                if (!rm.hasReferencesTo(c)) continue;
                found++;
                Map<String, Integer> fns = new TreeMap<>();
                int n = 0;
                for (Reference r : rm.getReferencesTo(c)) {
                    Function f = l.getFunctionContaining(r.getFromAddress());
                    Instruction in = l.getInstructionAt(r.getFromAddress());
                    String key = (f == null ? "?" : f.getName()) + "  " + r.getReferenceType() + "  " + (in == null ? "" : in.toString());
                    fns.merge(key, 1, Integer::sum);
                    n++;
                }
                pw.println(String.format("  %s  (target - 0x%x)  refs=%d", c, back, n));
                int k = 0;
                for (Map.Entry<String, Integer> e : fns.entrySet()) {
                    if (k++ >= 12) { pw.println("      ..."); break; }
                    pw.println("      " + e.getKey() + (e.getValue() > 1 ? "  x" + e.getValue() : ""));
                }
            }
        }
        pw.close();
        println("Wrote " + out);
    }
}
