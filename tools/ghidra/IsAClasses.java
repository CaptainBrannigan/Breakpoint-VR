// Finds the classes whose IsA(hash) (vtable slot 2, +0x10) answers the given type hashes: locates CMP reg,imm32
// against each hash, resolves the containing function (or the nearest data-referenced entry when the code was never
// made a function), then the vtables referencing that entry (head = slot - 0x10) and their constructors.
// Args: <outname> <hash>[:<hash>...]   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.scalar.Scalar;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class IsAClasses extends GhidraScript {
    private ReferenceManager rm;
    private boolean fromXcode(Reference r) {
        MemoryBlock b = currentProgram.getMemory().getBlock(r.getFromAddress());
        return b != null && b.getName().equals(".xcode");
    }

    private Address entryOf(Address site) {
        Function f = getFunctionContaining(site);
        if (f != null) return f.getEntryPoint();
        for (int back = 0; back < 0x200; back++) {
            Address a = site.subtract(back);
            for (Reference r : rm.getReferencesTo(a)) if (fromXcode(r)) return a;
        }
        return null;
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        PrintWriter pw = new PrintWriter(new FileWriter(out));
        rm = currentProgram.getReferenceManager();
        Set<Long> hashes = new LinkedHashSet<>();
        for (String h : args[1].split(":")) hashes.add(Long.decode(h) & 0xffffffffL);
        Map<Long, List<Address>> sites = new HashMap<>();
        MemoryBlock b = currentProgram.getMemory().getBlock(".rsrc");
        for (Instruction in : currentProgram.getListing().getInstructions(new AddressSet(b.getStart(), b.getEnd()), true)) {
            if (!in.getMnemonicString().equals("CMP") || in.getNumOperands() != 2) continue;
            Object[] o = in.getOpObjects(1);
            if (o.length != 1 || !(o[0] instanceof Scalar)) continue;
            long v = ((Scalar) o[0]).getUnsignedValue() & 0xffffffffL;
            if (hashes.contains(v)) sites.computeIfAbsent(v, x -> new ArrayList<>()).add(in.getAddress());
        }
        for (long h : hashes) {
            pw.println(String.format("=== hash %08x", h));
            for (Address s : sites.getOrDefault(h, Collections.emptyList())) {
                Address e = entryOf(s);
                pw.println("  CMP at " + s + "  entry " + e);
                if (e == null) continue;
                for (Reference r : rm.getReferencesTo(e)) {
                    if (!fromXcode(r)) continue;
                    Address head = r.getFromAddress().subtract(0x10);
                    Set<String> users = new TreeSet<>();
                    for (Reference hr : rm.getReferencesTo(head)) {
                        Function f = getFunctionContaining(hr.getFromAddress());
                        users.add(f == null ? "?@" + hr.getFromAddress() : f.getName() + "(" + f.getBody().getNumAddresses() + ")");
                    }
                    pw.println("     slot " + r.getFromAddress() + " -> vtable head? " + head + (users.isEmpty() ? "  (no refs to head)" : "  used by " + users));
                }
            }
        }
        pw.close();
        println("Wrote " + out);
    }
}
