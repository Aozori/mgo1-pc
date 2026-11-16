// Print the caller tree (up to N levels) for each address given as a script arg.
// Usage: CallersOf.java [depth=3] <hex addr> [more...]   (a first arg of 1-9 sets depth)
// Writes ghidra/out/callers.txt
//@category MGO
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;
import java.io.File;
import java.io.PrintWriter;
import java.util.*;

public class CallersOf extends GhidraScript {
    private PrintWriter w;

    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        int depth = 3, start = 0;
        if (args.length > 0 && args[0].matches("[1-9]")) {
            depth = Integer.parseInt(args[0]);
            start = 1;
        }
        File out = new File(getSourceFile().getParentFile().getParentFile().getFile(false), "out/callers.txt");
        try (PrintWriter pw = new PrintWriter(out, "UTF-8")) {
            w = pw;
            for (int i = start; i < args.length; i++) {
                Function f = getFunctionContaining(toAddr(Long.parseLong(args[i], 16)));
                if (f == null) {
                    w.println(args[i] + ": no function");
                    continue;
                }
                tree(f, 0, depth, new HashSet<>());
                w.println();
            }
        }
        println("wrote " + out);
    }

    private void tree(Function f, int lvl, int max, Set<Function> seen) {
        w.println("  ".repeat(lvl) + f.getEntryPoint() + " " + f.getName() + (lvl > 0 ? "" : "  <== target"));
        if (lvl >= max || !seen.add(f)) return;
        Set<String> nonCall = new TreeSet<>();
        for (Reference r : getReferencesTo(f.getEntryPoint())) {
            if (!r.getReferenceType().isCall()) {
                Function c = getFunctionContaining(r.getFromAddress());
                nonCall.add(r.getReferenceType() + " from " + r.getFromAddress() + (c != null ? " in " + c.getName() : ""));
            }
        }
        for (String s : nonCall) w.println("  ".repeat(lvl + 1) + "[ref] " + s);
        Set<Function> callers = new TreeSet<>(Comparator.comparing(Function::getEntryPoint));
        callers.addAll(f.getCallingFunctions(monitor));
        for (Function c : callers) tree(c, lvl + 1, max, seen);
    }
}
