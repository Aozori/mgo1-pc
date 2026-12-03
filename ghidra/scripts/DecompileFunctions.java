// Decompile functions to ghidra/out/decomp/<addr>_<name>.c
// Script args: hex addresses (e.g. 00100950 00100688) or ranges (00172000-00178000:
// every function that starts in there).
//@category MGO
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSet;
import ghidra.program.model.listing.Function;
import java.io.File;
import java.io.PrintWriter;
import java.util.ArrayList;
import java.util.List;

public class DecompileFunctions extends GhidraScript {
    @Override
    protected void run() throws Exception {
        File outDir = new File(getSourceFile().getParentFile().getParentFile().getFile(false), "out/decomp");
        outDir.mkdirs();
        DecompInterface ifc = new DecompInterface();
        ifc.openProgram(currentProgram);
        List<Function> todo = new ArrayList<>();
        for (String arg : getScriptArgs()) {
            int dash = arg.indexOf('-');
            if (dash > 0) {
                AddressSet set = new AddressSet(toAddr(Long.parseLong(arg.substring(0, dash), 16)),
                                                toAddr(Long.parseLong(arg.substring(dash + 1), 16) - 1));
                for (Function f : currentProgram.getFunctionManager().getFunctions(set, true)) todo.add(f);
                continue;
            }
            Address at = toAddr(Long.parseLong(arg, 16));
            Function f = getFunctionContaining(at);
            if (f == null) {                       // only reached through a pointer: define it now
                disassemble(at);
                f = createFunction(at, null);
            }
            if (f == null) println("no function at " + arg);
            else todo.add(f);
        }
        for (Function f : todo) {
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
