// For a QueryInterface implementation that sits in vtable slots 7 and 8 (+0x38/+0x40), lists every vtable that uses
// it (head = slot - 0x38), the functions that reference each head (constructors/destructors) and the slot count.
// Args: <outname> <qiFuncAddr>[:<qiFuncAddr>...]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class QiClasses extends GhidraScript {
    private boolean isCodePtr(Address slot) {
        try {
            Address t = toAddr(currentProgram.getMemory().getLong(slot));
            MemoryBlock b = currentProgram.getMemory().getBlock(t);
            return b != null && b.getName().equals(".rsrc");
        } catch (Exception e) { return false; }
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        ReferenceManager rm = currentProgram.getReferenceManager();
        Listing l = currentProgram.getListing();
        for (String qs : args[1].split(":")) {
            Address qi = toAddr(qs);
            TreeSet<Address> heads = new TreeSet<>();
            for (Reference r : rm.getReferencesTo(qi)) {
                Address from = r.getFromAddress();
                MemoryBlock b = currentProgram.getMemory().getBlock(from);
                if (b == null || !b.getName().equals(".xcode")) continue;
                // slot 7 if slot 8 holds the same pointer
                try {
                    if (currentProgram.getMemory().getLong(from.add(8)) == qi.getOffset()) heads.add(from.subtract(0x38));
                } catch (Exception e) {}
            }
            pw.println("=== QI " + qi + "  vtables: " + heads.size());
            for (Address h : heads) {
                int n = 0;
                Address s = h;
                while (isCodePtr(s) && (n == 0 || !rm.hasReferencesTo(s))) { n++; s = s.add(8); }
                Set<String> users = new TreeSet<>();
                for (Reference r : rm.getReferencesTo(h)) {
                    Function f = l.getFunctionContaining(r.getFromAddress());
                    users.add(f == null ? "?@" + r.getFromAddress() : f.getName() + "(" + f.getBody().getNumAddresses() + ")");
                }
                pw.println(String.format("  vtable %s  slots~%d  slot0=%s  used by %s", h, n,
                    Long.toHexString(currentProgram.getMemory().getLong(h)), users));
            }
        }
        pw.close();
        println("Wrote " + out);
    }
}
