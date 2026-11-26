// Finds calls through the state-flow manager's menu-page holder ([manager + 0x208], vtable GRB.exe+4821D48):
// a load "MOV reg, qword ptr [reg + 0x208]" followed within 8 instructions by "CALL qword ptr [reg + 0x10]" (push a
// page id) or "+ 0x18]" (pop), with the id from the nearest "MOV EDX, imm" within 6 instructions either side.
// Lists each site with its function and the DATA references to that function (vtable slots).
// Args: <outname>   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.scalar.Scalar;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class PagePushSites extends GhidraScript {
    private Long edxImm(Instruction in) {
        String s = in.toString();
        if (!s.startsWith("MOV EDX,")) return null;
        for (Object o : in.getOpObjects(1))
            if (o instanceof Scalar) return ((Scalar) o).getUnsignedValue();
        return null;
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        MemoryBlock b = currentProgram.getMemory().getBlock(".rsrc");
        Listing l = currentProgram.getListing();
        ReferenceManager rm = currentProgram.getReferenceManager();
        InstructionIterator it = l.getInstructions(new AddressSet(b.getStart(), b.getEnd()), true);
        long hits = 0;
        while (it.hasNext()) {
            Instruction in = it.next();
            String s = in.toString();
            if (!s.startsWith("MOV R") || !s.contains("+ 0x208]")) continue;
            // Forward: the call.
            Instruction cur = in;
            String kind = null;
            Address callAt = null;
            Long id = null;
            for (int i = 0; i < 8 && cur != null; i++) {
                cur = cur.getNext();
                if (cur == null) break;
                String c = cur.toString();
                Long imm = edxImm(cur);
                if (imm != null) id = imm;
                if (c.startsWith("CALL qword ptr [R") && c.endsWith("+ 0x10]")) { kind = "push"; callAt = cur.getAddress(); break; }
                if (c.startsWith("CALL qword ptr [R") && c.endsWith("+ 0x18]")) { kind = "pop"; callAt = cur.getAddress(); break; }
                if (c.startsWith("CALL") || c.startsWith("RET") || c.startsWith("JMP")) break;
            }
            if (kind == null) continue;
            // Backward: an id set before the load.
            if (id == null) {
                Instruction p = in;
                for (int i = 0; i < 6 && p != null; i++) {
                    p = p.getPrevious();
                    if (p == null) break;
                    Long imm = edxImm(p);
                    if (imm != null) { id = imm; break; }
                    if (p.toString().startsWith("CALL")) break;
                }
            }
            Function f = l.getFunctionContaining(in.getAddress());
            StringBuilder refs = new StringBuilder();
            if (f != null) {
                int n = 0;
                for (Reference r : rm.getReferencesTo(f.getEntryPoint())) {
                    if (n++ >= 6) { refs.append(" ..."); break; }
                    refs.append(" ").append(r.getFromAddress()).append("(").append(r.getReferenceType().isData() ? "DATA" : "CALL").append(")");
                }
            }
            pw.println(String.format("%s %-4s id %s  in %s  refs:%s", callAt, kind, id == null ? "?" : String.format("0x%x", id),
                f == null ? "?" : f.getName() + "@" + f.getEntryPoint() + " size=" + f.getBody().getNumAddresses(), refs));
            hits++;
        }
        pw.close();
        println("Wrote " + out + " hits=" + hits);
    }
}
