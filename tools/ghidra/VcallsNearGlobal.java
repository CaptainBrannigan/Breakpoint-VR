// For every function that references the given global address, lists its virtual calls CALL [REG + disp]
// for the given displacements. Used to find who invokes a known vtable slot on an object reached via that global.
// Args: <outname> <globalAddr> <disp> [disp...]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class VcallsNearGlobal extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        Set<String> suffixes = new HashSet<>();
        for (int i = 2; i < args.length; i++) suffixes.add(String.format(" + 0x%x]", Long.decode(args[i])));
        Listing l = currentProgram.getListing();
        LinkedHashSet<Function> funcs = new LinkedHashSet<>();
        for (String gs : args[1].split(":")) { // colon-separated list of globals (cmd splits on commas)
            Address g = toAddr(gs);
            int before = funcs.size();
            for (Reference r : currentProgram.getReferenceManager().getReferencesTo(g)) {
                Function f = l.getFunctionContaining(r.getFromAddress());
                if (f != null) funcs.add(f);
            }
            pw.println("functions referencing " + g + ": +" + (funcs.size() - before));
        }
        for (Function f : funcs) {
            List<String> hits = new ArrayList<>();
            for (Instruction in : l.getInstructions(f.getBody(), true)) {
                if (!in.getMnemonicString().equals("CALL")) continue;
                String op = in.getDefaultOperandRepresentation(0);
                if (!op.startsWith("qword ptr [") || op.contains("RIP")) continue;
                for (String s : suffixes) if (op.endsWith(s)) hits.add(in.getAddress() + " " + op);
            }
            if (!hits.isEmpty())
                pw.println(f.getName() + " @" + f.getEntryPoint() + " size=" + f.getBody().getNumAddresses() + "\n    " + String.join("\n    ", hits));
        }
        pw.close();
        println("Wrote " + out);
    }
}
