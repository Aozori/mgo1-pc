// Post-analysis report: every defined string, who references it, plus a
// summary for strings matching interesting patterns (file I/O, network).
// Writes ghidra/out/strings_xrefs.tsv and ghidra/out/summary.txt.
//@category MGO
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.DataIterator;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;
import java.io.File;
import java.io.PrintWriter;
import java.util.*;
import java.util.regex.Pattern;

public class ReportStringXrefs extends GhidraScript {
    static final Pattern INTERESTING = Pattern.compile(
        "(?i)cdrom0|host0|\\.dat|\\.irx|\\.img|\\.ipk|\\.elf|dnas|pppoe|ipversion|"
        + "version 1\\.|smap|dev9|libdbc|connect|socket|login|server|lobby|"
        + "send|recv|udp|tcp|dhcp|dns|error");

    @Override
    protected void run() throws Exception {
        File outDir = new File(getSourceFile().getParentFile().getParentFile().getFile(false), "out");
        String prog = currentProgram.getName();
        if (!prog.equals("MGS3_N.unpacked.elf")) {
            outDir = new File(outDir, prog.replaceAll("\\.[^.]+$", ""));   // e.g. out/ram_after/
        }
        outDir.mkdirs();
        int funcs = currentProgram.getFunctionManager().getFunctionCount();

        Map<String, Integer> funcHits = new TreeMap<>();
        StringBuilder summary = new StringBuilder();
        summary.append("functions: ").append(funcs).append("\n\n");
        int strings = 0, referenced = 0;

        try (PrintWriter tsv = new PrintWriter(new File(outDir, "strings_xrefs.tsv"), "UTF-8")) {
            tsv.println("addr\tstring\treferencing_functions");
            DataIterator it = currentProgram.getListing().getDefinedData(true);
            while (it.hasNext() && !monitor.isCancelled()) {
                Data d = it.next();
                if (!d.hasStringValue()) continue;
                strings++;
                String s = String.valueOf(d.getValue()).replace("\n", "\\n").replace("\t", "\\t");
                Set<String> users = new TreeSet<>();
                for (Reference r : getReferencesTo(d.getAddress())) {
                    Function f = getFunctionContaining(r.getFromAddress());
                    users.add(f == null ? r.getFromAddress().toString() : f.getName() + "@" + f.getEntryPoint());
                }
                if (!users.isEmpty()) referenced++;
                tsv.println(d.getAddress() + "\t" + s + "\t" + String.join(",", users));
                if (INTERESTING.matcher(s).find()) {
                    summary.append(d.getAddress()).append("  \"").append(s).append("\"\n");
                    for (String u : users) {
                        summary.append("      <- ").append(u).append("\n");
                        funcHits.merge(u, 1, Integer::sum);
                    }
                }
            }
        }
        summary.insert(0, "strings: " + strings + " (" + referenced + " referenced)\n");
        summary.append("\nfunctions referencing the most interesting strings:\n");
        funcHits.entrySet().stream()
            .sorted((a, b) -> b.getValue() - a.getValue())
            .limit(40)
            .forEach(e -> summary.append(String.format("  %3d  %s%n", e.getValue(), e.getKey())));
        try (PrintWriter w = new PrintWriter(new File(outDir, "summary.txt"), "UTF-8")) {
            w.print(summary);
        }
        println("wrote " + outDir);
    }
}
