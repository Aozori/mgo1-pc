// Label a stage overlay's header (at 0x002DA680) in a stage/RAM program:
//   +0x00 load address   +0x04 image end   +0x08 zero-fill end   +0x0C -> constructor table
//   +0x10 entry function +0x14 code pointer
//   table: {u32 id, u32 func} pairs, terminated by func == 0 (walked by 0x00104AA8)
// Constructors without a name get "Ovl_Ctor_<id>"; existing names are kept.
// Writes ghidra/out/<program>/overlay_header.txt
//@category MGO
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.SourceType;
import java.io.File;
import java.io.PrintWriter;

public class ApplyOverlayHeader extends GhidraScript {
    static final long BASE = 0x002DA680L;

    private long u32(long a) throws Exception {
        return getInt(toAddr(a)) & 0xFFFFFFFFL;
    }

    /** Define a dword, replacing whatever auto-analysis put there (pointer, undefined, ...). */
    private void dword(long a) {
        try {
            clearListing(toAddr(a), toAddr(a + 3));
            createDWord(toAddr(a));
        } catch (Exception ex) {
            // keep the existing definition; labels and functions still get applied
        }
    }

    private Function fn(long a, String name) throws Exception {
        Address ad = toAddr(a);
        Function f = getFunctionAt(ad);
        if (f == null) {
            disassemble(ad);
            f = createFunction(ad, null);
        }
        if (f != null && name != null && f.getName().startsWith("FUN_")) {
            f.setName(name, SourceType.USER_DEFINED);
        }
        return f;
    }

    @Override
    protected void run() throws Exception {
        if (!currentProgram.getMemory().contains(toAddr(BASE + 0x18)) || u32(BASE) != BASE) {
            println("no overlay header at 0x002DA680 in this program");
            return;
        }
        long imgEnd = u32(BASE + 4), fillEnd = u32(BASE + 8), tbl = u32(BASE + 0xC);
        long entry = u32(BASE + 0x10), p14 = u32(BASE + 0x14);
        String[] lbl = {"Ovl_Hdr_LoadAddr", "Ovl_Hdr_ImageEnd", "Ovl_Hdr_FillEnd", "Ovl_Hdr_Table", "Ovl_Hdr_Entry", "Ovl_Hdr_14"};
        for (int i = 0; i < 6; i++) {
            dword(BASE + 4L * i);
            createLabel(toAddr(BASE + 4L * i), lbl[i], true, SourceType.USER_DEFINED);
        }
        Function e = fn(entry, "Ovl_Entry");
        Function f14 = fn(p14, "Ovl_Func14_maybe");

        String prog = currentProgram.getName().replaceAll("\\.[^.]+$", "");
        File outDir = new File(getSourceFile().getParentFile().getParentFile().getFile(false), "out/" + prog);
        outDir.mkdirs();
        int n = 0;
        try (PrintWriter w = new PrintWriter(new File(outDir, "overlay_header.txt"), "UTF-8")) {
            w.printf("image 0x%08X-0x%08X, zero-fill to 0x%08X%n", BASE, imgEnd, fillEnd);
            w.printf("entry 0x%08X %s, +0x14 0x%08X %s%n", entry, e == null ? "?" : e.getName(), p14, f14 == null ? "?" : f14.getName());
            w.printf("constructor table @0x%08X:%n", tbl);
            while (true) {
                long id = u32(tbl + 8L * n), func = u32(tbl + 8L * n + 4);
                if (func == 0 || n > 4096) break;
                dword(tbl + 8L * n);
                dword(tbl + 8L * n + 4);
                boolean inOvl = func >= BASE && func < imgEnd;
                Function c = fn(func, String.format("Ovl_Ctor_%08X", id));
                w.printf("  [%3d] id 0x%08X -> 0x%08X %-36s %s%n", n, id, func,
                         c == null ? "?" : c.getName(), inOvl ? "" : "(executable)");
                n++;
            }
        }
        println(String.format("overlay header applied: %d table entries, entry 0x%08X", n, entry));
    }
}
