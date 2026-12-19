// Headless: decompile functions and their callees (breadth first) and write C to a file.
// scripts\ghidra_headless.bat ghidra SASASR -process CS3E.nds -noanalysis -readOnly
//     -scriptPath scripts\ghidra -postScript DecompTree.java <out.c> <depth> <lo> <hi> <addr> [addr...]
// Callees are followed only inside [lo, hi) (hex), up to <depth> levels below the given roots.
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import java.io.*;
import java.util.*;

public class DecompTree extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        PrintWriter out = new PrintWriter(new FileWriter(a[0]));
        int depth = Integer.parseInt(a[1]);
        long lo = Long.parseLong(a[2].replace("0x", ""), 16);
        long hi = Long.parseLong(a[3].replace("0x", ""), 16);
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        Set<Address> seen = new HashSet<>();
        List<Function> level = new ArrayList<>();
        for (int i = 4; i < a.length; i++) {
            long v = Long.parseLong(a[i].replace("0x", ""), 16) & ~1L;
            Address ad = toAddr(v);
            Function f = getFunctionContaining(ad);
            if (f == null) f = createFunction(ad, null);
            if (f == null) { out.println("// no function at " + a[i]); continue; }
            if (seen.add(f.getEntryPoint())) level.add(f);
        }
        for (int dl = 0; dl <= depth && !level.isEmpty(); dl++) {
            List<Function> next = new ArrayList<>();
            for (Function f : level) {
                DecompileResults r = d.decompileFunction(f, 60, monitor);
                out.println("// ===== " + f.getName() + " @ " + f.getEntryPoint() + " (depth " + dl + ")");
                out.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// failed: " + r.getErrorMessage());
                for (Function c : f.getCalledFunctions(monitor)) {
                    long o = c.getEntryPoint().getOffset();
                    if (o < lo || o >= hi) continue;
                    if (seen.add(c.getEntryPoint())) next.add(c);
                }
            }
            level = next;
        }
        out.close();
    }
}
