// Lists every reference to the given global(s) with its type (READ/WRITE/DATA...) and containing function,
// writes first. Args: <outname> <addr>[:<addr>...]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class GlobalRefs extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        Listing l = currentProgram.getListing();
        for (String gs : args[1].split(":")) {
            Address g = toAddr(gs);
            List<String> writes = new ArrayList<>(), reads = new ArrayList<>();
            Map<String, Integer> readFuncs = new TreeMap<>();
            for (Reference r : currentProgram.getReferenceManager().getReferencesTo(g)) {
                Function f = l.getFunctionContaining(r.getFromAddress());
                String fn = f == null ? "?" : f.getName() + " size=" + f.getBody().getNumAddresses();
                Instruction in = l.getInstructionAt(r.getFromAddress());
                String line = r.getFromAddress() + " " + r.getReferenceType() + "  " + (in == null ? "" : in.toString()) + "   in " + fn;
                if (r.getReferenceType().isWrite()) writes.add(line);
                else { reads.add(line); readFuncs.merge(fn, 1, Integer::sum); }
            }
            pw.println("=== " + g + "  writes=" + writes.size() + " other=" + reads.size());
            for (String w : writes) pw.println("  W " + w);
            int limit = args.length > 2 ? Integer.parseInt(args[2]) : 40;
            int n = 0;
            for (String r : reads) { if (n++ >= limit) { pw.println("  ... " + (reads.size() - limit) + " more"); break; } pw.println("  R " + r); }
        }
        pw.close();
        println("Wrote " + out);
    }
}
