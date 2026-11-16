// Pre-analysis setup for the unpacked MGO executable (MGS3_N.unpacked.elf).
// Values come from the EE startup code; see docs/NOTES.md "Startup code".
//@category MGO
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.lang.Register;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.SourceType;
import java.math.BigInteger;

public class SetupMgoImage extends GhidraScript {
    static final long BSS_START = 0x00278A80L;
    static final long BSS_SIZE = 0x002D6650L - BSS_START;
    static final long GP = 0x002809F0L;

    @Override
    protected void run() throws Exception {
        Memory mem = currentProgram.getMemory();
        Address bss = toAddr(BSS_START);
        if (mem.getBlock(bss) == null) {
            MemoryBlock b = mem.createUninitializedBlock(".bss", bss, BSS_SIZE, false);
            b.setRead(true);
            b.setWrite(true);
            b.setExecute(false);
            println("created .bss " + bss + " size 0x" + Long.toHexString(BSS_SIZE));
        }

        Register gp = currentProgram.getRegister("gp");
        BigInteger gpVal = BigInteger.valueOf(GP);
        for (MemoryBlock b : mem.getBlocks()) {
            currentProgram.getProgramContext().setValue(gp, b.getStart(), b.getEnd(), gpVal);
        }
        println("gp = 0x" + Long.toHexString(GP) + " on all blocks");

        // The 8-byte build header before the entry point is data, not code.
        createDWord(toAddr(0x00100000L));
        createDWord(toAddr(0x00100004L));
        createLabel(toAddr(0x00100000L), "image_header", true, SourceType.USER_DEFINED);

        fn(0x00100024L, "_start");
        fn(0x00100270L, "_thread_exit_handler");
        fn(0x00100608L, "main");
        fn(0x001ED708L, "exit");
        fn(0x001F5920L, "FlushCache");
        fn(0x001FEA10L, "_InitSys_maybe");
        fn(0x001ED620L, "atexit_maybe");
        createLabel(toAddr(0x0027CB40L), "_args", true, SourceType.USER_DEFINED);
        createLabel(toAddr(GP), "_gp", true, SourceType.USER_DEFINED);
    }

    private void fn(long addr, String name) throws Exception {
        Address a = toAddr(addr);
        createLabel(a, name, true, SourceType.USER_DEFINED);
        disassemble(a);
        if (getFunctionAt(a) == null) {
            createFunction(a, name);
        }
    }
}
