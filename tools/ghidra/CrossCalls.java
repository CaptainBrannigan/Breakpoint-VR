// Lists direct calls from functions inside [fromStart,fromEnd) to targets inside [toStart,toEnd).
// Args: <outname> <fromStart> <fromEnd> <toStart> <toEnd>   Output: C:/Dev/VR Mod/Breakpoint/analysis/<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class CrossCalls extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        File out = new File("C:/Dev/VR Mod/Breakpoint/analysis/" + a[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        Address fs = toAddr(a[1]), fe = toAddr(a[2]), ts = toAddr(a[3]), te = toAddr(a[4]);
        Listing l = currentProgram.getListing();
        Map<String, TreeSet<String>> byTarget = new TreeMap<>();
        for (Instruction in : l.getInstructions(new AddressSet(fs, fe.subtract(1)), true)) {
            if (!in.getFlowType().isCall()) continue;
            for (Address t : in.getFlows()) {
                if (t.compareTo(ts) < 0 || t.compareTo(te) >= 0) continue;
                Function tf = getFunctionAt(t);
                Function cf = l.getFunctionContaining(in.getAddress());
                String key = (tf == null ? t.toString() : tf.getName());
                byTarget.computeIfAbsent(key, k -> new TreeSet<>()).add((cf == null ? "?" : cf.getName()) + "@" + in.getAddress());
            }
        }
        for (Map.Entry<String, TreeSet<String>> e : byTarget.entrySet()) {
            pw.println(e.getKey() + "  (" + e.getValue().size() + ")");
            int n = 0;
            for (String s : e.getValue()) { if (n++ > 12) { pw.println("    ..."); break; } pw.println("    " + s); }
        }
        pw.close();
        println("Wrote " + out);
    }
}
