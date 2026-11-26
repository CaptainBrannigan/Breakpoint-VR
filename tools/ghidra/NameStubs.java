// Enumerates class-name getter stubs: "LEA RAX,[str]; RET" (also "LEA RCX,[str]; JMP x" registration thunks)
// where str is a printable ASCII string. For each: stub, string, and the vtable/data slots that reference it.
// Args: <outname>   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt (tab separated)
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class NameStubs extends GhidraScript {
    private String readStr(Address a) {
        try {
            StringBuilder sb = new StringBuilder();
            Memory m = currentProgram.getMemory();
            for (int i = 0; i < 160; i++) {
                int c = m.getByte(a.add(i)) & 0xff;
                if (c == 0) break;
                if (c < 0x20 || c >= 0x7f) return null;
                sb.append((char) c);
            }
            return sb.length() >= 3 ? sb.toString() : null;
        } catch (Exception e) { return null; }
    }

    @Override
    public void run() throws Exception {
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + getScriptArgs()[0] + ".txt");
        PrintWriter pw = new PrintWriter(new BufferedWriter(new FileWriter(out)));
        MemoryBlock b = currentProgram.getMemory().getBlock(".rsrc");
        Listing l = currentProgram.getListing();
        ReferenceManager rm = currentProgram.getReferenceManager();
        InstructionIterator it = l.getInstructions(new AddressSet(b.getStart(), b.getEnd()), true);
        long n = 0;
        while (it.hasNext()) {
            Instruction in = it.next();
            if (!in.getMnemonicString().equals("LEA")) continue;
            String dst = in.getDefaultOperandRepresentation(0);
            boolean getter = dst.equals("RAX"), reg = dst.equals("RCX");
            if (!getter && !reg) continue;
            Instruction nx = in.getNext();
            if (nx == null) continue;
            String nm = nx.getMnemonicString();
            if (getter && !nm.equals("RET")) continue;
            if (reg && !nm.equals("JMP")) continue;
            Reference[] refs = in.getReferencesFrom();
            if (refs.length == 0) continue;
            String s = readStr(refs[0].getToAddress());
            if (s == null) continue;
            List<String> slots = new ArrayList<>();
            for (Reference r : rm.getReferencesTo(in.getAddress())) {
                MemoryBlock rb = currentProgram.getMemory().getBlock(r.getFromAddress());
                String bn = rb == null ? "?" : rb.getName();
                if (bn.equals(".TGT1") || bn.equals(".pdata")) continue;
                slots.add(r.getFromAddress() + "(" + bn + ")");
            }
            pw.println(in.getAddress() + "\t" + (getter ? "getname" : "regthunk") + "\t" + s + "\t" + String.join(",", slots));
            n++;
        }
        pw.close();
        println("Wrote " + out + " stubs=" + n);
    }
}
