// Given an address inside a vtable, finds the table bounds (contiguous 8-byte pointers into executable code),
// lists every slot with its target function and size, and decompiles each target.
// Args: <outname> <addrInsideVtable> [maxDecompile=60]
// Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.decompiler.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import java.io.*;

public class VtableDump extends GhidraScript {
    private boolean isCodePtr(Address slot) {
        try {
            long v = currentProgram.getMemory().getLong(slot);
            Address t = toAddr(v);
            MemoryBlock b = currentProgram.getMemory().getBlock(t);
            return b != null && b.isExecute() && b.getName().equals(".rsrc");
        } catch (Exception e) { return false; }
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        Address in = toAddr(args[1]);
        int maxDec = args.length > 2 ? Integer.parseInt(args[2]) : 60;
        in = in.subtract(in.getOffset() & 7);
        Address start = in;
        // walk back only while the current slot is not itself a referenced table head
        while (!currentProgram.getReferenceManager().hasReferencesTo(start) && isCodePtr(start.subtract(8)))
            start = start.subtract(8);
        Address end = in;
        while (isCodePtr(end.add(8)) && !currentProgram.getReferenceManager().hasReferencesTo(end.add(8))) end = end.add(8);
        long slots = (end.subtract(start)) / 8 + 1;
        pw.println("vtable " + start + " .. " + end + "  slots=" + slots + "  (given " + args[1] + " = slot " + (in.subtract(start) / 8) + ")");
        pw.print("refs to head:");
        for (Reference r : currentProgram.getReferenceManager().getReferencesTo(start)) {
            Function f = getFunctionContaining(r.getFromAddress());
            pw.print(" " + (f == null ? "?" : f.getName()) + "@" + r.getFromAddress());
        }
        pw.println();
        try {
            long colp = currentProgram.getMemory().getLong(start.subtract(8));
            pw.println("qword before head (RTTI COL?): " + Long.toHexString(colp));
        } catch (Exception e) {}
        DecompInterface di = new DecompInterface();
        di.openProgram(currentProgram);
        Listing l = currentProgram.getListing();
        int dec = 0;
        for (long i = 0; i < slots; i++) {
            Address s = start.add(i * 8);
            Address t = toAddr(currentProgram.getMemory().getLong(s));
            Function f = getFunctionAt(t);
            if (f == null) { disassemble(t); f = createFunction(t, null); }
            pw.println(String.format("slot %3d (+0x%03x) %s -> %s %s", i, i * 8, s, t,
                f == null ? "(no func)" : f.getName() + " size=" + f.getBody().getNumAddresses()));
        }
        for (long i = 0; i < slots && dec < maxDec; i++) {
            Address t = toAddr(currentProgram.getMemory().getLong(start.add(i * 8)));
            Function f = getFunctionAt(t);
            if (f == null) continue;
            pw.println("------------------------------------------------------------------");
            pw.println(String.format("slot %d (+0x%x): %s", i, i * 8, f.getName()));
            DecompileResults r = di.decompileFunction(f, 60, monitor);
            pw.println(r != null && r.decompileCompleted() ? r.getDecompiledFunction().getC() : "DECOMPILE FAILED");
            dec++;
        }
        di.dispose();
        pw.close();
        println("Wrote " + out);
    }
}
