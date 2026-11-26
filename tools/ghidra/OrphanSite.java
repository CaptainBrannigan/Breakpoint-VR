// For code sites that are not inside any function (e.g. a string LEA analysis never reached):
// disassembles from the instruction start (in memory only when run -readOnly), prints the following
// instructions, and lists references INTO the preceding 0x1000 bytes so the real entry can be found.
// Args: <outname> <instrAddr> [...]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class OrphanSite extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        Listing l = currentProgram.getListing();
        ReferenceManager rm = currentProgram.getReferenceManager();
        for (int i = 1; i < args.length; i++) {
            Address a = toAddr(args[i]);
            pw.println("==================================================================");
            pw.println("site " + a);
            Function fb = getFunctionBefore(a);
            if (fb != null) pw.println("function before: " + fb.getName() + " body " + fb.getBody().getMinAddress() + ".." + fb.getBody().getMaxAddress());
            Function fa = getFunctionAfter(a);
            if (fa != null) pw.println("function after:  " + fa.getName());
            if (l.getInstructionAt(a) == null) disassemble(a);
            Instruction in = l.getInstructionAt(a);
            for (int k = 0; k < 40 && in != null; k++) {
                StringBuilder refs = new StringBuilder();
                for (Reference r : in.getReferencesFrom()) refs.append(" ->").append(r.getToAddress());
                pw.println("  " + in.getAddress() + "  " + in + refs);
                in = in.getNext();
            }
            // references into the preceding window
            Address lo = a.subtract(0x1000);
            TreeMap<Address, List<String>> into = new TreeMap<>(Collections.reverseOrder());
            AddressIterator it = rm.getReferenceDestinationIterator(new AddressSet(lo, a), true);
            while (it.hasNext()) {
                Address d = it.next();
                for (Reference r : rm.getReferencesTo(d)) {
                    Function f = l.getFunctionContaining(r.getFromAddress());
                    into.computeIfAbsent(d, x -> new ArrayList<>()).add(
                        (f == null ? "?" : f.getName()) + "@" + r.getFromAddress() + "(" + r.getReferenceType() + ")");
                }
            }
            pw.println("refs into [" + lo + ".." + a + "] (nearest first):");
            int n = 0;
            for (Map.Entry<Address, List<String>> e : into.entrySet()) {
                pw.println("  " + e.getKey() + " <- " + String.join(", ", e.getValue()));
                if (++n >= 25) break;
            }
            // raw 8-byte pointers to the window from data blocks are found separately; note undefined bytes
            Data d = l.getDataContaining(a);
            pw.println("defined data at site: " + (d == null ? "none" : d.toString()));
        }
        pw.close();
        println("Wrote " + out);
    }
}
