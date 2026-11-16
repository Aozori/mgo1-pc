// For every call from game code (0x00100000-0x0017FFFF) into SDK code (>= 0x00180000),
// list callee -> game callers. Each callee is annotated with the strings it references
// (and those of its direct callees), to help identify unnamed SDK functions.
// Writes ghidra/out/game_to_sdk_calls.txt
//@category MGO
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.File;
import java.io.PrintWriter;
import java.util.*;

public class ReportGameToSdkCalls extends GhidraScript {
    static final long GAME_LO = 0x00100000L, GAME_HI = 0x00180000L, SDK_HI = 0x00210000L;

    @Override
    protected void run() throws Exception {
        File out = new File(getSourceFile().getParentFile().getParentFile().getFile(false), "out/game_to_sdk_calls.txt");
        Map<Function, Set<Function>> callers = new TreeMap<>(Comparator.comparing(Function::getEntryPoint));
        Listing listing = currentProgram.getListing();
        FunctionManager fm = currentProgram.getFunctionManager();

        for (Function f : fm.getFunctions(toAddr(GAME_LO), true)) {
            long a = f.getEntryPoint().getOffset();
            if (a >= GAME_HI) break;
            for (Function callee : f.getCalledFunctions(monitor)) {
                long c = callee.getEntryPoint().getOffset();
                if (c >= GAME_HI && c < SDK_HI) {
                    callers.computeIfAbsent(callee, k -> new TreeSet<>(Comparator.comparing(Function::getEntryPoint))).add(f);
                }
            }
        }

        try (PrintWriter w = new PrintWriter(out, "UTF-8")) {
            w.println("# SDK callee <- game callers   [strings referenced by callee / its callees]");
            for (Map.Entry<Function, Set<Function>> e : callers.entrySet()) {
                Function callee = e.getKey();
                w.printf("%s %s  (%d callers)  %s%n", callee.getEntryPoint(), callee.getName(),
                    e.getValue().size(), strings(callee, 1));
                for (Function c : e.getValue()) {
                    w.printf("      <- %s %s%n", c.getEntryPoint(), c.getName());
                }
            }
        }
        println("wrote " + out + " (" + callers.size() + " SDK callees)");
    }

    private String strings(Function f, int depth) throws Exception {
        Set<String> s = new LinkedHashSet<>();
        collect(f, s);
        if (depth > 0) {
            for (Function c : f.getCalledFunctions(monitor)) collect(c, s);
        }
        List<String> l = new ArrayList<>(s);
        if (l.size() > 4) l = l.subList(0, 4);
        return l.isEmpty() ? "" : l.toString();
    }

    private void collect(Function f, Set<String> s) {
        InstructionIterator it = currentProgram.getListing().getInstructions(f.getBody(), true);
        while (it.hasNext()) {
            for (Reference r : it.next().getReferencesFrom()) {
                Data d = getDataAt(r.getToAddress());
                if (d != null && d.hasStringValue()) {
                    String v = String.valueOf(d.getValue()).replace("\n", "\\n");
                    s.add(v.length() > 50 ? v.substring(0, 50) : v);
                }
            }
        }
    }
}
