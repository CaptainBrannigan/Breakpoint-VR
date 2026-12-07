// Lists read-modify-write bit instructions (AND / OR / XOR / BTS / BTR / BTC) on [REG + disp] for the given
// displacements, in executable .rsrc code, grouped by function; functions that touch every displacement are listed
// first. Args: <outname> <disp>[:<disp>...]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// (OPTIC GLASS, 2026-12-07: the optic render node's bit 0 at +0x74 / +0x84, cleared in ADS near the eye.)
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import java.io.*;
import java.util.*;

public class BitWriters extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        String[] disps = args[1].split(":");
        List<String> suffixes = new ArrayList<>();
        for (String d : disps) suffixes.add(String.format(" + 0x%x]", Long.decode(d)));
        Set<String> ops = new HashSet<>(Arrays.asList("AND", "OR", "XOR", "BTS", "BTR", "BTC"));
        Listing l = currentProgram.getListing();
        long base = currentProgram.getImageBase().getOffset();
        Map<String, List<String>> byFunc = new TreeMap<>();
        Map<String, Set<Integer>> hit = new HashMap<>();
        int total = 0;
        for (MemoryBlock b : currentProgram.getMemory().getBlocks()) {
            if (!b.isExecute()) continue;
            for (Instruction in : l.getInstructions(new AddressSet(b.getStart(), b.getEnd()), true)) {
                if (!ops.contains(in.getMnemonicString().toUpperCase())) continue;
                if (in.getNumOperands() < 2) continue;
                String o = in.getDefaultOperandRepresentation(0);
                if (!o.contains("[") || o.contains("RSP") || o.contains("RBP") || o.contains("RIP")) continue;
                int which = -1;
                for (int i = 0; i < suffixes.size(); i++)
                    if (o.endsWith(suffixes.get(i))) which = i;
                if (which < 0) continue;
                Function f = l.getFunctionContaining(in.getAddress());
                String key = f != null ? String.format("GRB.exe+%X %s", f.getEntryPoint().getOffset() - base, f.getName())
                                       : "(no function)";
                byFunc.computeIfAbsent(key, k -> new ArrayList<>()).add(String.format("  GRB.exe+%X  %s", in.getAddress().getOffset() - base, in.toString()));
                hit.computeIfAbsent(key, k -> new HashSet<>()).add(which);
                total++;
            }
        }
        pw.println("bit writers on " + args[1] + ": " + total + " instructions in " + byFunc.size() + " functions");
        pw.println("== functions touching every displacement ==");
        for (Map.Entry<String, List<String>> e : byFunc.entrySet())
            if (hit.get(e.getKey()).size() == suffixes.size()) {
                pw.println(e.getKey());
                for (String s : e.getValue()) pw.println(s);
            }
        pw.println("== the rest ==");
        for (Map.Entry<String, List<String>> e : byFunc.entrySet())
            if (hit.get(e.getKey()).size() != suffixes.size()) {
                pw.println(e.getKey());
                for (String s : e.getValue()) pw.println(s);
            }
        pw.close();
        println("Wrote " + out);
    }
}
