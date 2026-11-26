// Decompiles every function whose entry point lies in [start, end), with callers/callees.
// Args: <outname> <start> <end>   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.decompiler.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class DecompileRange extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        Address s = toAddr(args[1]), e = toAddr(args[2]);
        DecompInterface di = new DecompInterface();
        di.openProgram(currentProgram);
        ReferenceManager rm = currentProgram.getReferenceManager();
        Listing l = currentProgram.getListing();
        FunctionIterator it = currentProgram.getFunctionManager().getFunctions(new AddressSet(s, e.subtract(1)), true);
        while (it.hasNext()) {
            Function f = it.next();
            pw.println("==================================================================");
            pw.println(f.getName() + " @ " + f.getEntryPoint() + "  size=" + f.getBody().getNumAddresses());
            Set<String> callers = new TreeSet<>();
            for (Reference r : rm.getReferencesTo(f.getEntryPoint())) {
                Function c = l.getFunctionContaining(r.getFromAddress());
                callers.add((c == null ? "?" : c.getName()) + "@" + r.getFromAddress() + "(" + r.getReferenceType() + ")");
            }
            pw.println("callers (" + callers.size() + "): " + String.join(", ", callers));
            DecompileResults res = di.decompileFunction(f, 60, monitor);
            pw.println(res != null && res.decompileCompleted() ? res.getDecompiledFunction().getC() : "DECOMPILE FAILED");
        }
        di.dispose();
        pw.close();
        println("Wrote " + out);
    }
}
