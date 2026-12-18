// Headless: decompile functions by address and write C to a file.
// scripts\ghidra_headless.bat ghidra SASASR -process CS3E.nds -noanalysis -readOnly
//     -scriptPath scripts\ghidra -postScript Decomp.java <out.c> <addr> [addr...]
// Thumb addresses may be given with or without the low bit.
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import java.io.*;

public class Decomp extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        PrintWriter out = new PrintWriter(new FileWriter(a[0]));
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        for (int i = 1; i < a.length; i++) {
            long v = Long.parseLong(a[i].replace("0x", ""), 16) & ~1L;
            Address ad = toAddr(v);
            Function f = getFunctionContaining(ad);
            if (f == null) f = createFunction(ad, null);
            if (f == null) { out.println("// no function at " + a[i]); continue; }
            DecompileResults r = d.decompileFunction(f, 60, monitor);
            out.println("// ===== " + f.getName() + " @ " + f.getEntryPoint());
            out.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// failed: " + r.getErrorMessage());
        }
        out.close();
    }
}
