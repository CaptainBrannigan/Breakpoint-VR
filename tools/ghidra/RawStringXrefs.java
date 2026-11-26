// Finds references to the strings in analysis\strings_all.tsv WITHOUT relying on Ghidra's analysis
// (the protected dump has almost no analyzed references into the string block).
//   1. code: every executable block is byte-scanned for RIP-relative operands. For each offset i, the 4 bytes at i
//      are taken as disp32 and target = addr(i) + 4 + disp32 (operand ends the instruction: LEA/MOV r,[rip+d]).
//      Accepted only if the byte before is a ModRM with mod=00 rm=101 (RIP-relative).
//   2. ptr: every non-executable initialized block (except the huge protector blob) is scanned for 8-byte-aligned
//      absolute pointers equal to a string address (reflection/name tables).
//   3. code->ptr: RIP-relative code refs to those pointer slots (same rule as 1).
// Output: analysis\string_xrefs.tsv  =  strAddr <TAB> kind <TAB> fromAddr <TAB> block <TAB> function <TAB> opbytes <TAB> text
// Also prints executable-block function counts so we know where the real code lives.
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import java.io.*;
import java.util.*;

public class RawStringXrefs extends GhidraScript {
    private final HashMap<Long, String> strings = new HashMap<>();
    private final HashMap<Long, Long> ptrSlots = new HashMap<>(); // slot address -> string address
    private PrintWriter pw;
    private Listing listing;
    private long nCode = 0, nPtr = 0, nCodePtr = 0;

    @Override
    public void run() throws Exception {
        String dir = "C:\\Dev\\VR Mod\\Breakpoint\\analysis\\";
        try (BufferedReader br = new BufferedReader(new InputStreamReader(new FileInputStream(dir + "strings_all.tsv"), "UTF-8"))) {
            String line;
            while ((line = br.readLine()) != null) {
                String[] f = line.split("\t", 6);
                if (f.length < 6) continue;
                String t = f[5];
                if (t.length() > 120) t = t.substring(0, 120);
                strings.put(Long.parseUnsignedLong(f[0], 16), f[2] + ":" + t);
            }
        }
        println("loaded strings: " + strings.size());
        listing = currentProgram.getListing();
        pw = new PrintWriter(new BufferedWriter(new OutputStreamWriter(new FileOutputStream(dir + "string_xrefs.tsv"), "UTF-8"), 1 << 20));

        Memory mem = currentProgram.getMemory();
        // function counts per executable block
        for (MemoryBlock b : mem.getBlocks()) {
            if (!b.isInitialized()) continue;
            int fc = 0;
            FunctionIterator fi = listing.getFunctions(new ghidra.program.model.address.AddressSet(b.getStart(), b.getEnd()), true);
            while (fi.hasNext()) { fi.next(); fc++; }
            println(String.format("block %-8s funcs=%d exec=%b", b.getName(), fc, b.isExecute()));
        }
        // pass 2: absolute pointers in data blocks
        for (MemoryBlock b : mem.getBlocks()) {
            if (!b.isInitialized() || b.isExecute() || b.getSize() > 0x10000000L) continue;
            scanPointers(b);
        }
        println("pointer slots found: " + ptrSlots.size());
        // pass 1+3: RIP-relative scan of every executable block
        for (MemoryBlock b : mem.getBlocks()) {
            if (!b.isInitialized() || !b.isExecute()) continue;
            scanRip(b);
        }
        pw.close();
        println("Wrote " + dir + "string_xrefs.tsv code=" + nCode + " ptr=" + nPtr + " codeToPtr=" + nCodePtr);
    }

    private void scanPointers(MemoryBlock b) throws Exception {
        final int CHUNK = 4 << 20;
        byte[] buf = new byte[CHUNK];
        long base = b.getStart().getOffset();
        for (long off = 0; off < b.getSize(); off += CHUNK) {
            int n = (int) Math.min(CHUNK, b.getSize() - off);
            int got;
            try { got = b.getBytes(b.getStart().add(off), buf, 0, n); } catch (MemoryAccessException e) { continue; }
            for (int i = (int) ((8 - ((base + off) & 7)) & 7); i + 8 <= got; i += 8) {
                long v = le64(buf, i);
                String s = strings.get(v);
                if (s == null) continue;
                long from = base + off + i;
                ptrSlots.put(from, v);
                nPtr++;
                emit(v, "ptr", from, b.getName(), "", s);
            }
        }
    }

    private void scanRip(MemoryBlock b) throws Exception {
        final int CHUNK = 8 << 20;
        final int OV = 16;
        byte[] buf = new byte[CHUNK + OV];
        long base = b.getStart().getOffset();
        for (long off = 0; off < b.getSize(); off += CHUNK) {
            if (monitor.isCancelled()) return;
            int n = (int) Math.min(CHUNK + OV, b.getSize() - off);
            int got;
            try { got = b.getBytes(b.getStart().add(off), buf, 0, n); } catch (MemoryAccessException e) { continue; }
            int lim = Math.min(CHUNK, got - 4);
            for (int i = 2; i < lim; i++) {
                int modrm = buf[i - 1] & 0xff;
                if ((modrm & 0xC7) != 0x05) continue;
                long disp = (long) le32(buf, i);
                long at = base + off + i;
                long target = at + 4 + disp;
                String s = strings.get(target);
                String kind = "code";
                long strAddr = target;
                if (s == null) {
                    Long sa = ptrSlots.get(target);
                    if (sa == null) continue;
                    s = strings.get(sa);
                    strAddr = sa;
                    kind = "code->ptr@" + Long.toHexString(target);
                    nCodePtr++;
                } else nCode++;
                // opcode bytes: up to 3 before ModRM (REX/0F/opcode)
                StringBuilder ob = new StringBuilder();
                for (int k = Math.max(0, i - 4); k < i; k++) ob.append(String.format("%02x", buf[k] & 0xff));
                emit(strAddr, kind, at - 2, b.getName(), ob.toString(), s);
            }
        }
    }

    private void emit(long strAddr, String kind, long from, String block, String ops, String s) {
        Address fa = toAddr(from);
        Function f = listing.getFunctionContaining(fa);
        String fn = f == null ? "?" : f.getName() + "@" + f.getEntryPoint();
        pw.println(Long.toHexString(strAddr) + "\t" + kind + "\t" + Long.toHexString(from) + "\t" + block + "\t" + fn
            + "\t" + ops + "\t" + s.replace('\t', ' '));
    }

    private static int le32(byte[] b, int i) {
        return (b[i] & 0xff) | (b[i + 1] & 0xff) << 8 | (b[i + 2] & 0xff) << 16 | (b[i + 3] & 0xff) << 24;
    }
    private static long le64(byte[] b, int i) {
        return (le32(b, i) & 0xffffffffL) | ((long) le32(b, i + 4) << 32);
    }
}
