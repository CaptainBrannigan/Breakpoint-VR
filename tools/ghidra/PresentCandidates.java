// Finds IDXGISwapChain::Present-shaped virtual calls: CALL qword ptr [REG + 0x40] (vtable slot 8) where, within the
// preceding instructions of the same straight-line run, RCX is loaded from memory and both EDX (SyncInterval)
// and R8D (Flags) are written. Prints the RCX source operand so the swap chain storage can be matched.
// Args: <outname> [disp=0x40]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.lang.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.scalar.Scalar;
import java.io.*;
import java.util.*;

public class PresentCandidates extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        long disp = args.length > 1 ? Long.decode(args[1]) : 0x40;
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        MemoryBlock b = currentProgram.getMemory().getBlock(".rsrc");
        Listing l = currentProgram.getListing();
        InstructionIterator it = l.getInstructions(new AddressSet(b.getStart(), b.getEnd()), true);
        long calls = 0, hits = 0;
        while (it.hasNext()) {
            Instruction in = it.next();
            if (!in.getMnemonicString().equals("CALL")) continue;
            String op = in.getDefaultOperandRepresentation(0);
            // qword ptr [REG + 0x40]
            if (!op.startsWith("qword ptr [") || !op.endsWith(String.format(" + 0x%x]", disp))) continue;
            if (op.contains("RIP") || op.contains("*")) continue;
            calls++;
            boolean edx = false, r8 = false;
            String rcxSrc = null;
            Instruction p = in.getPrevious();
            for (int k = 0; k < 14 && p != null; k++, p = p.getPrevious()) {
                String m = p.getMnemonicString();
                if (m.equals("CALL") || m.equals("RET") || m.startsWith("J")) break;
                String d = p.getNumOperands() > 0 ? p.getDefaultOperandRepresentation(0) : "";
                if (d.equals("EDX") || d.equals("RDX") || d.equals("DL")) edx = true;
                if (d.equals("R8D") || d.equals("R8")) r8 = true;
                if (m.equals("XOR") && p.getNumOperands() > 1) {
                    String s1 = p.getDefaultOperandRepresentation(1);
                    if (d.equals("EDX") && s1.equals("EDX")) edx = true;
                    if (d.equals("R8D") && s1.equals("R8D")) r8 = true;
                }
                if (rcxSrc == null && d.equals("RCX") && m.equals("MOV") && p.getNumOperands() > 1)
                    rcxSrc = p.getDefaultOperandRepresentation(1) + " @" + p.getAddress();
            }
            if (!(edx && r8 && rcxSrc != null && rcxSrc.contains("["))) continue;
            Function f = l.getFunctionContaining(in.getAddress());
            pw.println(String.format("%s  %-40s rcx=%s  in %s", in.getAddress(), op, rcxSrc,
                f == null ? "?" : f.getName() + " size=" + f.getBody().getNumAddresses()));
            hits++;
        }
        pw.close();
        println("Wrote " + out + " calls=" + calls + " candidates=" + hits);
    }
}
