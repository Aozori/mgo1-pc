// Apply names from symbol files in ghidra/ (format: <hex addr> <name> <f|l> [# comment]).
// Script args: file names (default: symbols.txt). Entries outside the program's
// memory are skipped. Functions are created if missing; comments become plate comments.
//@category MGO
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.CodeUnit;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.SourceType;
import java.io.File;
import java.nio.file.Files;

public class ApplySymbols extends GhidraScript {
    @Override
    protected void run() throws Exception {
        File dir = getSourceFile().getParentFile().getParentFile().getFile(false);
        String[] names = getScriptArgs().length > 0 ? getScriptArgs() : new String[] {"symbols.txt"};
        for (String name : names) {
            apply(new File(dir, name));
        }
    }

    private void apply(File f) throws Exception {
        int n = 0, skipped = 0;
        for (String raw : Files.readAllLines(f.toPath())) {
            String comment = null;
            int hash = raw.indexOf('#');
            if (hash >= 0) {
                comment = raw.substring(hash + 1).trim();
                raw = raw.substring(0, hash);
            }
            String[] p = raw.trim().split("\\s+");
            if (p.length < 3) continue;
            Address a = toAddr(Long.parseLong(p[0], 16));
            if (!currentProgram.getMemory().contains(a)) {
                skipped++;
                continue;
            }
            String name = p[1];
            if (p[2].equals("f")) {
                Function fn = getFunctionAt(a);
                if (fn == null) {
                    disassemble(a);
                    fn = createFunction(a, name);
                }
                if (fn != null) fn.setName(name, SourceType.USER_DEFINED);
                else createLabel(a, name, true, SourceType.USER_DEFINED);
            } else {
                createLabel(a, name, true, SourceType.USER_DEFINED);
            }
            if (comment != null && !comment.isEmpty()) {
                currentProgram.getListing().setComment(a, CodeUnit.PLATE_COMMENT, comment);
            }
            n++;
        }
        println("applied " + n + " symbols from " + f.getName() + (skipped > 0 ? " (" + skipped + " outside memory, skipped)" : ""));
    }
}
