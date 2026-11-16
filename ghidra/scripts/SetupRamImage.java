// Pre-analysis setup for a raw EE RAM image (from a PCSX2 savestate) loaded at its
// real address. Sets gp, then seeds functions at every jal target found in the image,
// since a raw dump carries no function list.
//@category MGO
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.lang.Register;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import java.math.BigInteger;
import java.util.TreeSet;

public class SetupRamImage extends GhidraScript {
    static final long GP = 0x002809F0L;

    @Override
    protected void run() throws Exception {
        Memory mem = currentProgram.getMemory();
        Register gp = currentProgram.getRegister("gp");
        for (MemoryBlock b : mem.getBlocks()) {
            currentProgram.getProgramContext().setValue(gp, b.getStart(), b.getEnd(), BigInteger.valueOf(GP));
        }
        println("gp = 0x" + Long.toHexString(GP));

        TreeSet<Long> targets = new TreeSet<>();
        for (MemoryBlock b : mem.getBlocks()) {
            if (!b.isInitialized()) continue;
            long lo = b.getStart().getOffset();
            byte[] buf = new byte[(int) b.getSize()];
            int got = b.getBytes(b.getStart(), buf);    // read the whole block at once
            for (int i = 0; i + 4 <= got; i += 4) {
                int w = (buf[i] & 0xFF) | (buf[i + 1] & 0xFF) << 8 | (buf[i + 2] & 0xFF) << 16 | (buf[i + 3] & 0xFF) << 24;
                if ((w >>> 26) != 3) continue;             // jal
                long a = lo + i;
                long t = ((a + 4) & 0xF0000000L) | ((long) (w & 0x03FFFFFF) << 2);
                if (mem.contains(toAddr(t))) targets.add(t);
            }
        }
        int made = 0;
        for (long t : targets) {
            if (monitor.isCancelled()) break;
            Address a = toAddr(t);
            if (getFunctionAt(a) != null) continue;
            if (disassemble(a) && createFunction(a, null) != null) made++;
        }
        println("jal targets: " + targets.size() + ", functions seeded: " + made);
    }
}
