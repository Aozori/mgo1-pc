// Decompile functions to ghidra/out/decomp/<addr>_<name>.c
// Script args: hex addresses (e.g. 00100950 00100688). With no args, decompiles
// every function that references a string from the game-code range.
//@category MGO
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import java.io.File;
import java.io.PrintWriter;

public class DecompileFunctions extends GhidraScript {
    @Override
    protected void run() throws Exception {
        File outDir = new File(getSourceFile().getParentFile().getParentFile().getFile(false), "out/decomp");
        outDir.mkdirs();
        DecompInterface ifc = new DecompInterface();
        ifc.openProgram(currentProgram);
        for (String arg : getScriptArgs()) {
            Function f = getFunctionContaining(toAddr(Long.parseLong(arg, 16)));
            if (f == null) {
                println("no function at " + arg);
                continue;
            }
            DecompileResults r = ifc.decompileFunction(f, 120, monitor);
            String c = r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// failed: " + r.getErrorMessage();
            File out = new File(outDir, f.getEntryPoint() + "_" + f.getName() + ".c");
            try (PrintWriter w = new PrintWriter(out, "UTF-8")) {
                w.println("// " + f.getName() + " @ " + f.getEntryPoint());
                w.print(c);
            }
            println("wrote " + out.getName());
        }
        ifc.dispose();
    }
}
