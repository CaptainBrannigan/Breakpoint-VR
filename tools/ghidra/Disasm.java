// Prints the disassembly of <count> instructions starting at <addr>.
// Args: <outname> <addr> [count=40]   Output: C:/Dev/VR Mod/Breakpoint/analysis/<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import java.io.*;

public class Disasm extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        PrintWriter pw = new PrintWriter(new FileWriter("C:/Dev/VR Mod/Breakpoint/analysis/" + a[0] + ".txt"));
        int count = a.length > 2 ? Integer.parseInt(a[2]) : 40;
        Instruction in = getInstructionAt(toAddr(a[1]));
        if (in == null) { disassemble(toAddr(a[1])); in = getInstructionAt(toAddr(a[1])); }
        for (int i = 0; i < count && in != null; i++, in = in.getNext()) pw.println(in.getAddress() + "  " + in);
        pw.close();
        println("Wrote " + a[0]);
    }
}
