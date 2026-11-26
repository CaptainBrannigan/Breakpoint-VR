// Dumps qwords at given addresses (as captured in the dump) and annotates each: pointer into the image
// (block, function name, or ASCII string), small ints, floats. Follows image pointers one level (0x60 bytes).
// Args: <outname> <addr>[:len] ...   (len hex, default 0x80)   Output: C:\Dev\VR Mod\Breakpoint\analysis\<outname>.txt
// @category Breakpoint
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import java.io.*;

public class MemDump extends GhidraScript {
    private PrintWriter pw;

    private String str(Address a) {
        try {
            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < 100; i++) {
                int c = currentProgram.getMemory().getByte(a.add(i)) & 0xff;
                if (c == 0) break;
                if (c < 0x20 || c >= 0x7f) return null;
                sb.append((char) c);
            }
            return sb.length() >= 3 ? sb.toString() : null;
        } catch (Exception e) { return null; }
    }

    private String annotate(long v) {
        Memory m = currentProgram.getMemory();
        Address t;
        try { t = toAddr(v); } catch (Exception e) { return ""; }
        MemoryBlock b = m.getBlock(t);
        if (b != null) {
            Function f = getFunctionAt(t);
            if (f != null) return "-> " + b.getName() + " func " + f.getName();
            String s = str(t);
            if (s != null) return "-> " + b.getName() + " \"" + s + "\"";
            return "-> " + b.getName();
        }
        int lo = (int) v, hi = (int) (v >>> 32);
        float flo = Float.intBitsToFloat(lo), fhi = Float.intBitsToFloat(hi);
        return String.format("  [%d, %d]  [%.4g, %.4g]", lo, hi, flo, fhi);
    }

    private void dump(Address a, int len, String ind, int depth) throws Exception {
        for (int off = 0; off < len; off += 8) {
            long v;
            try { v = currentProgram.getMemory().getLong(a.add(off)); } catch (Exception e) { pw.println(ind + "unreadable"); return; }
            String ann = annotate(v);
            pw.println(String.format("%s+0x%03x  %016x  %s", ind, off, v, ann));
            if (depth > 0 && ann.startsWith("-> ") && !ann.contains("func") && !ann.contains("\"")) {
                try {
                    Address t = toAddr(v);
                    if (currentProgram.getMemory().getBlock(t).isInitialized()) dump(t, 0x60, ind + "      ", depth - 1);
                } catch (Exception e) {}
            }
        }
    }

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        File out = new File("C:\\Dev\\VR Mod\\Breakpoint\\analysis\\" + args[0] + ".txt");
        pw = new PrintWriter(new FileWriter(out));
        for (int i = 1; i < args.length; i++) {
            String[] p = args[i].split(":");
            Address a = toAddr(p[0]);
            int len = p.length > 1 ? Integer.decode(p[1]) : 0x80;
            pw.println("=== " + a + " (" + currentProgram.getMemory().getBlock(a).getName() + ")");
            dump(a, len, "  ", 1);
        }
        pw.close();
        println("Wrote " + out);
    }
}
