// Lists every instruction in executable .rsrc code with a scalar operand in [min, max] (unsigned 32-bit compare).
// Args: <outname> <min> <max>   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.scalar.Scalar;
import java.io.*;

public class ScalarSearch extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        long min = Long.decode(args[1]), max = Long.decode(args[2]);
        MemoryBlock b = currentProgram.getMemory().getBlock(".rsrc");
        Listing l = currentProgram.getListing();
        InstructionIterator it = l.getInstructions(new AddressSet(b.getStart(), b.getEnd()), true);
        long hits = 0;
        while (it.hasNext()) {
            Instruction in = it.next();
            for (int op = 0; op < in.getNumOperands(); op++) {
                for (Object o : in.getOpObjects(op)) {
                    if (!(o instanceof Scalar)) continue;
                    long v = ((Scalar) o).getUnsignedValue() & 0xffffffffL;
                    if (v < min || v > max) continue;
                    Function f = l.getFunctionContaining(in.getAddress());
                    pw.println(String.format("%s  %08x  %s  | %s", in.getAddress(), v,
                        f == null ? "?" : f.getName() + "@" + f.getEntryPoint(), in));
                    hits++;
                }
            }
        }
        pw.close();
        println("Wrote " + out + " hits=" + hits);
    }
}
