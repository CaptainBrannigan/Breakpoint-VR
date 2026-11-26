// Reports how much of the code block is actually disassembled and what the existing functions look like.
// Args: [addr ...] optional sample addresses to describe (instruction / function / nearest function before).
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;

public class CoverageStats extends GhidraScript {
    @Override
    public void run() throws Exception {
        Listing l = currentProgram.getListing();
        MemoryBlock b = currentProgram.getMemory().getBlock(".rsrc");
        AddressSet set = new AddressSet(b.getStart(), b.getEnd());
        long insnBytes = 0, insns = 0;
        InstructionIterator ii = l.getInstructions(set, true);
        while (ii.hasNext()) { Instruction in = ii.next(); insns++; insnBytes += in.getLength(); }
        println(String.format("rsrc size=0x%x instructions=%d bytesCovered=0x%x (%.1f%%)", b.getSize(), insns, insnBytes, 100.0 * insnBytes / b.getSize()));
        long[] hist = new long[6]; // body sizes: 0-1, 2-16, 17-64, 65-256, 257-4096, >4096
        long n = 0;
        FunctionIterator fi = l.getFunctions(set, true);
        while (fi.hasNext()) {
            Function f = fi.next(); n++;
            long s = f.getBody().getNumAddresses();
            hist[s <= 1 ? 0 : s <= 16 ? 1 : s <= 64 ? 2 : s <= 256 ? 3 : s <= 4096 ? 4 : 5]++;
            if (n <= 5) println("sample func " + f.getName() + " @" + f.getEntryPoint() + " body=" + s);
        }
        println("func body hist [<=1, <=16, <=64, <=256, <=4096, >4096]: " + java.util.Arrays.toString(hist));
        for (String a : getScriptArgs()) {
            Address ad = toAddr(a);
            Instruction in = l.getInstructionContaining(ad);
            Function f = l.getFunctionContaining(ad);
            Function before = getFunctionBefore(ad);
            println(a + ": insn=" + (in == null ? "none" : in.getAddress() + " " + in) + " func=" + (f == null ? "none" : f.getName())
                + " funcBefore=" + (before == null ? "none" : before.getName() + " body=" + before.getBody().getNumAddresses()));
        }
    }
}
