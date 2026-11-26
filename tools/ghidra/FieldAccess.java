// Lists instructions in [start,end) with a memory operand [REG + disp] for any of the given displacements,
// marking writes (operand 0 of MOV/MOVSS/MOVAPS/... ) vs reads. Args: <outname> <start> <end> <disp>[:<disp>...]
// Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import java.io.*;
import java.util.*;

public class FieldAccess extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        Address s = toAddr(args[1]), e = toAddr(args[2]);
        List<String> suffixes = new ArrayList<>();
        for (String d : args[3].split(":")) suffixes.add(String.format(" + 0x%x]", Long.decode(d)));
        Listing l = currentProgram.getListing();
        for (Instruction in : l.getInstructions(new AddressSet(s, e.subtract(1)), true)) {
            int n = in.getNumOperands();
            for (int i = 0; i < n; i++) {
                String o = in.getDefaultOperandRepresentation(i);
                if (!o.contains("[") || o.contains("RIP") || o.contains("RSP") || o.contains("RBP")) continue;
                boolean hit = false;
                for (String sfx : suffixes) if (o.endsWith(sfx)) hit = true;
                if (!hit) continue;
                String m = in.getMnemonicString();
                boolean w = i == 0 && !m.equals("CMP") && !m.equals("TEST") && !m.equals("CALL") && !m.equals("PUSH");
                Function f = l.getFunctionContaining(in.getAddress());
                pw.println(in.getAddress() + "  " + (m.equals("LEA") ? "lea" : (w ? "W " : "R ")) + "  " + in + "   in " +
                    (f == null ? "?" : f.getName() + " size=" + f.getBody().getNumAddresses()));
            }
        }
        pw.close();
        println("Wrote " + out);
    }
}
