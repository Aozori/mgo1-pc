// Enumerate libeenet's public API (every function that calls the API entry lock,
// FUN_001bcaa0) and list every reference to each one: calls AND data/pointer refs,
// so calls made through function pointers are found too.
// Writes ghidra/out/net_api_usage.txt
//@category MGO
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;
import java.io.File;
import java.io.PrintWriter;
import java.util.*;

public class ReportNetApiUsage extends GhidraScript {
    @Override
    protected void run() throws Exception {
        String prog = currentProgram.getName().replaceAll("\\.[^.]+$", "");
        File out = new File(getSourceFile().getParentFile().getParentFile().getFile(false), "out/" + (prog.equals("MGS3_N.unpacked") ? "" : prog + "/") + "net_api_usage.txt");
        Function lock = getFunctionAt(toAddr(0x001BCAA0L));
        Set<Function> api = new TreeSet<>(Comparator.comparing(Function::getEntryPoint));
        api.addAll(lock.getCallingFunctions(monitor));
        try (PrintWriter w = new PrintWriter(out, "UTF-8")) {
            w.println("# libeenet API function <- every reference (G = game code 0x100000-0x17FFFF, O = runtime code >= 0x2D6650)");
            for (Function f : api) {
                List<String> refs = new ArrayList<>();
                boolean game = false, ovl = false;
                for (Reference r : getReferencesTo(f.getEntryPoint())) {
                    long from = r.getFromAddress().getOffset();
                    Function c = getFunctionContaining(r.getFromAddress());
                    boolean g = from >= 0x00100000L && from < 0x00180000L;
                    boolean o = from >= 0x002D6650L;
                    game |= g;
                    ovl |= o;
                    refs.add((g ? "G " : o ? "O " : "  ") + r.getReferenceType() + " " + r.getFromAddress()
                        + (c != null ? " in " + c.getName() : ""));
                }
                w.printf("%s%s %s %s%n", game ? "G" : " ", ovl ? "O" : " ", f.getEntryPoint(), f.getName());
                for (String s : refs) w.println("      " + s);
            }
        }
        println("wrote " + out + " (" + api.size() + " API functions)");
    }
}
