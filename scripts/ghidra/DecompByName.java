// Headless: decompile every function whose (demangled) name contains one of the given substrings.
// scripts\ghidra_headless.bat ghidra SSASRSA -process libssasrsa.so -noanalysis -readOnly
//     -scriptPath scripts\ghidra -postScript DecompByName.java <out.c> <substring> [substring...]
// A substring starting with '=' must match the whole name (e.g. "=SuRenderMesh::SuRenderMesh").
// Used for the official Android release's library (docs/ANDROID_APK_NOTES.md, Forest format).
import ghidra.app.script.GhidraScript;
import ghidra.app.decompiler.*;
import ghidra.program.model.listing.Function;
import java.io.*;
import java.util.*;

public class DecompByName extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        PrintWriter out = new PrintWriter(new FileWriter(a[0]));
        DecompInterface d = new DecompInterface();
        d.openProgram(currentProgram);
        Set<Long> done = new HashSet<>();
        for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
            String n = f.getName(true);
            boolean hit = false;
            for (int i = 1; i < a.length && !hit; i++)
                hit = a[i].startsWith("=") ? n.equals(a[i].substring(1)) : n.contains(a[i]);
            if (!hit || !done.add(f.getEntryPoint().getOffset())) continue;
            DecompileResults r = d.decompileFunction(f, 90, monitor);
            out.println("// ===== " + n + " @ " + f.getEntryPoint());
            out.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// failed: " + r.getErrorMessage());
        }
        out.close();
    }
}
