// Scans every initialized memory block for ASCII and UTF-16LE strings (min length 5) and writes them all to
// C:\Dev\VR Mod\Breakpoint\analysis\strings_all.tsv, one per line:
//   address <TAB> block <TAB> enc(A/U) <TAB> xrefCount <TAB> referencing functions (up to 5) <TAB> text
// Scans raw bytes rather than Ghidra's defined strings so text in unanalyzed/protector regions is included.
// Script arg (optional): minimum length (default 5).
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class ExportAllStrings extends GhidraScript {
    private PrintWriter pw;
    private ReferenceManager rm;
    private Listing listing;
    private long count = 0, withRefs = 0;

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        int minLen = args.length > 0 ? Integer.parseInt(args[0]) : 5;
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\strings_all.tsv");
        out.getParentFile().mkdirs();
        pw = new PrintWriter(new BufferedWriter(new OutputStreamWriter(new FileOutputStream(out), "UTF-8"), 1 << 20));
        rm = currentProgram.getReferenceManager();
        listing = currentProgram.getListing();

        for (MemoryBlock b : currentProgram.getMemory().getBlocks()) {
            println(String.format("block %-12s %s..%s len=0x%x init=%b perm=%s%s%s",
                b.getName(), b.getStart(), b.getEnd(), b.getSize(), b.isInitialized(),
                b.isRead() ? "R" : "-", b.isWrite() ? "W" : "-", b.isExecute() ? "X" : "-"));
            if (!b.isInitialized()) continue;
            scanBlock(b, minLen);
        }
        pw.close();
        println("Wrote " + out + " strings=" + count + " withXrefs=" + withRefs);
    }

    private static boolean printable(int c) { return (c >= 0x20 && c < 0x7f) || c == 9; }

    private void scanBlock(MemoryBlock b, int minLen) throws Exception {
        final int CHUNK = 4 << 20;
        long size = b.getSize();
        Address start = b.getStart();
        byte[] buf = new byte[CHUNK + 4096];
        StringBuilder asc = new StringBuilder();
        long ascStart = -1;
        StringBuilder uni = new StringBuilder();
        long uniStart = -1;
        // ASCII pass and UTF-16 pass done together over a sliding chunk.
        for (long off = 0; off < size; off += CHUNK) {
            if (monitor.isCancelled()) return;
            int n = (int) Math.min(CHUNK + 1, size - off);
            int got;
            try { got = b.getBytes(start.add(off), buf, 0, n); } catch (MemoryAccessException e) { continue; }
            int lim = (int) Math.min(CHUNK, got);
            for (int i = 0; i < lim; i++) {
                long pos = off + i;
                int c = buf[i] & 0xff;
                // ASCII
                if (printable(c)) {
                    if (ascStart < 0) ascStart = pos;
                    asc.append((char) c);
                } else {
                    if (ascStart >= 0 && asc.length() >= minLen && c == 0) emit(b, ascStart, 'A', asc);
                    asc.setLength(0); ascStart = -1;
                }
            }
            // UTF-16LE, even alignment relative to the block start
            for (int i = (int) (off & 1); i + 1 < got && i < lim; i += 2) {
                long pos = off + i;
                int lo = buf[i] & 0xff, hi = buf[i + 1] & 0xff;
                if (hi == 0 && printable(lo)) {
                    if (uniStart < 0) uniStart = pos;
                    uni.append((char) lo);
                } else {
                    if (uniStart >= 0 && uni.length() >= minLen && lo == 0 && hi == 0) emit(b, uniStart, 'U', uni);
                    uni.setLength(0); uniStart = -1;
                }
            }
        }
    }

    private void emit(MemoryBlock b, long off, char enc, StringBuilder s) {
        Address a = b.getStart().add(off);
        int refs = 0;
        LinkedHashSet<String> funcs = new LinkedHashSet<>();
        ReferenceIterator it = rm.getReferencesTo(a);
        while (it.hasNext()) {
            Reference r = it.next();
            refs++;
            if (funcs.size() < 5) {
                Function f = listing.getFunctionContaining(r.getFromAddress());
                funcs.add((f == null ? "?" : f.getName()) + "@" + r.getFromAddress());
            }
        }
        count++;
        if (refs > 0) withRefs++;
        String text = s.toString().replace('\t', ' ');
        pw.println(a + "\t" + b.getName() + "\t" + enc + "\t" + refs + "\t" + String.join(",", funcs) + "\t" + text);
    }
}
