// Lists every direct caller of the given functions (call site, containing function, preceding EDX/ECX immediates).
// Args: <outname> <funcAddr>[:<funcAddr>...]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class CallerList extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:/Dev/VR Mod/Breakpoint/analysis/" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        Listing l = currentProgram.getListing();
        for (String fs : args[1].split(":")) {
            Address fa = toAddr(fs);
            List<String> rows = new ArrayList<>();
            for (Reference r : currentProgram.getReferenceManager().getReferencesTo(fa)) {
                if (!r.getReferenceType().isCall()) continue;
                Function f = l.getFunctionContaining(r.getFromAddress());
                StringBuilder ctx = new StringBuilder();
                Instruction p = l.getInstructionAt(r.getFromAddress());
                for (int k = 0; k < 5 && p != null; k++) { p = p.getPrevious(); if (p == null) break; ctx.insert(0, p.toString() + " ; "); }
                rows.add(r.getFromAddress() + "  " + (f == null ? "?" : f.getName()) + "   " + ctx);
            }
            Collections.sort(rows);
            pw.println("=== " + fa + " callers=" + rows.size());
            for (String s : rows) pw.println("  " + s);
        }
        pw.close();
        println("Wrote " + out);
    }
}
