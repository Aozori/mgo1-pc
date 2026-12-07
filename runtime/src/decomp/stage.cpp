// The stage loader (0x00100C68-0x00102584): the archive's encryption and its table of files,
// starting a stage file's load, the chunks of the file as they're read (header, then
// sections), where sections go and the scheduler that hands their contents to the game. The
// reads are queued to the loader's I/O thread (Stage_IoThread, Stage_InflateSection: they
// block on semaphores, not decompiled yet; compressed sections go through zlib 1.1.3's
// inflate). See docs/DECOMP.md.
#include "mem.h"

namespace decomp {
namespace {

// The cipher: each word XORed with a linear congruential sequence.
constexpr uint32_t CIPHER_STATE = 0x0027CCE4, CIPHER_INC = 0x0027CCE8;
constexpr uint32_t CIPHER_MUL = 0x02E90EDD;

// Archives (two slots, 0x14 bytes each): the first header words (the key's seed, ...), the
// file count (s16 at +8) and the table of files (+0x10: 0x14-byte records, a 16-byte name
// and the file's sector at +0x10). The slot in use is in ARCHIVE_SLOT.
constexpr uint32_t ARCHIVES = 0x0027CCF0, ARCHIVE_SLOT = 0x00239BF0;
constexpr uint32_t TOC_SEMA = 0x0027CCEC;   // (signalled when the table has been read)
uint32_t archive_at(uint32_t slot) { return ARCHIVES + slot * 0x14; }

// The loader's state (the pointer in LOADER), and its work area (the pointer in
// LOADER_WORK) with the I/O thread's read request at +0x40000.
constexpr uint32_t LOADER = 0x0027CD18, LOADER_WORK = 0x0027CCE0;
constexpr uint32_t HEADER_BUF = 0x0027CD1C, HEADER_SIZE = 0x0027CD20;
enum : uint32_t {
    L_SECTOR = 0x00,    // the file's first sector
    L_BUF = 0x04,       // the file's first chunk (its header) is read here, the schedule after it
    L_MODE = 0x08,      // reading: 0 the header next, 1 the rest of the first chunk, 2 a section, 3 idle
    L_PHASE = 0x0C,     // the scheduler (Stage_ScheduleSections): 0 to plan, 2 / 3 loading and
                        // handing out records, 4 a chunk table, 5 done
    L_HDR_SIZE = 0x10,  // the header's bytes (8 per section, and the count)
    L_COUNT = 0x14,     // sections
    L_HDR = 0x18,
    L_LIST = 0x1C,      // the schedule: 12-byte entries {header entry, destination, sector offset}
    L_LOADING = 0x20,   // the schedule entry whose read was queued last
    L_CUR_DEST = 0x24,
    L_QUEUED = 0x28,    // the next entry, its destination ready, read when the current one is done
    L_DEST = 0x2C,      // the destination of the last one (Stage_AllocDest)
    L_PARSE = 0x30,     // the schedule entry whose records are being handed out
    L_INDEX = 0x34,     // its section (Stage_SectionIndex)
    L_POS = 0x38,       // the header's next entry, then the next record in that section
    L_KEY = 0x3C,       // the file's key
    L_CHUNKS = 0x40,    // a chunk table being filled (phase 4)
    L_SAVED_PHASE = 0x44,
};
// The read request (the I/O thread's; Stage_QueueDecompress / Stage_QueueRawRead fill it).
enum : uint32_t {
    R_SECTOR = 0x00,
    R_BUF = 0x04,
    R_DONE = 0x08,    // bytes read so far
    R_WANT = 0x0C,    // bytes still wanted (-1: all)
    R_TOTAL = 0x10,   // bytes in all
    R_THREAD = 0x14,   // the I/O thread (negative once it has exited)
    R_SEMA = 0x18,
    R_KIND = 0x1C,     // 1: compressed, 2: raw, 3: stop
    R_STOPPED = 0x20,
    R_UNPACKED = 0x24,
    R_PROGRESS = 0x28, // compressed: bytes unpacked so far
    R_CALLBACK = 0x2C,
};
// The game's functions these call.
constexpr uint32_t MEMCPY = 0x001EE1A4, MEMSET = 0x001EE358;
constexpr uint32_t CreateSema = 0x001F56A0, DeleteSema = 0x001F56B0, SignalSema = 0x001F56C0;
constexpr uint32_t iSignalSema = 0x001F56D0, FlushCache = 0x001F5920;
constexpr uint32_t JSif_StreamBusy = 0x0017D7B8;
uint32_t io_request(Ctx& ctx) { return ctx.u32(LOADER_WORK) + 0x40000; }
uint64_t sx(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }   // (as a 32-bit load leaves it in a register)
// Up to whole sectors, as the game rounds a signed size.
int32_t up_to_sector(uint32_t x) {
    int32_t t = (int32_t)(x + 0x7FF);
    if (t < 0) t = (int32_t)(x + 0xFFE);
    return (int32_t)((uint32_t)(t >> 11) << 11);
}
constexpr uint32_t ReadCallback_addr = 0x00101810;

// Sections are named by a word: 0x7F00000x for the stage's own data, 0x7E: compressed with
// the size in the low 24 bits.
constexpr uint32_t SECTION_COMPRESSED = 0x7E000000;

// The cipher's state from a 16-bit key.
void Stage_SectionKey(Ctx& ctx, uint32_t p) {
    const uint32_t k = (ctx.u16(p) ^ 0x9385) & 0xFFFF;
    ctx.w32(CIPHER_STATE, k | (k ^ 0x6576) << 16);
    ctx.w32(CIPHER_INC, k * 0x116);
}

// Decrypts n bytes at p (whole words) in place.
void Archive_DecryptWords(Ctx& ctx, uint32_t p, int64_t n64) {
    uint32_t s = ctx.u32(CIPHER_STATE);
    const uint32_t inc = ctx.u32(CIPHER_INC);
    if (n64 > 0) {
        int32_t n = (int32_t)n64;
        do {
            ctx.w32(p, ctx.u32(p) ^ s);
            s = s * CIPHER_MUL + inc;
            n -= 4;
            p += 4;
        } while (n > 0);
    }
    ctx.w32(CIPHER_STATE, s);
}

// The read callback of the archive's first sector: its header goes into the slot in use, the
// table of files after it is decrypted, and once it's all read the waiting thread goes on.
void Archive_TocHeaderCallback(Ctx& ctx, uint32_t req) {
    if (ctx.s32(req + R_DONE) == 0x800) {
        const uint32_t a = archive_at(ctx.u32(ARCHIVE_SLOT));
        const uint32_t hdr = ctx.u32(req + R_BUF) - 0x800;
        const uint32_t seed = ctx.u32(hdr);
        ctx.w32(a, seed);
        ctx.w32(a + 4, ctx.u32(hdr + 4));
        ctx.w32(a + 8, ctx.u32(hdr + 8));
        ctx.w32(CIPHER_INC, seed ^ 0xF0F0);
        ctx.w32(a + 0xC, ctx.u32(hdr + 0xC));
        ctx.w32(CIPHER_STATE, seed);
        Archive_DecryptWords(ctx, a + 4, 0xC);
        ctx.w32(req + R_TOTAL, (uint32_t)ctx.s16(a + 6) << 11);   // (sectors)
    }
    if (ctx.u32(req + R_TOTAL) == ctx.u32(req + R_DONE)) ctx.tail(0x001F6568, {ctx.u32(TOC_SEMA)});   // SignalSema
}

// The sector of the file named name: the archive in use first, then the other one (which
// becomes the one in use when it has the file). -1: in neither; 0: not there, and the other
// archive has no table.
uint32_t Archive_FindFile(Ctx& ctx, uint64_t name) {
    Frame f(ctx, 0x30);
    auto match = [&](uint32_t rec) {
        ctx.set_arg64(1, name);
        return ctx.call(0x001EF644, {rec}) == 0;   // strcmp
    };
    uint32_t a = archive_at(ctx.u32(ARCHIVE_SLOT));
    for (int32_t i = 0; i < ctx.s16(a + 8); i++) {
        const uint32_t rec = ctx.u32(a + 0x10) + i * 0x14;
        if (match(rec)) return ctx.u32(ctx.u32(a + 0x10) + i * 0x14 + 0x10);
    }
    a = archive_at(1 - ctx.u32(ARCHIVE_SLOT));
    if (!ctx.u32(a + 0x10)) return 0;
    for (int32_t i = 0; i < ctx.s16(a + 8); i++) {
        if (!match(ctx.u32(a + 0x10) + i * 0x14)) continue;
        const uint32_t sector = ctx.u32(ctx.u32(a + 0x10) + i * 0x14 + 0x10);
        ctx.w32(ARCHIVE_SLOT, 1 - ctx.u32(ARCHIVE_SLOT));
        return sector;
    }
    return 0xFFFFFFFF;
}

// The section kinds the loader reads into the stage (0x7F000001-0x7F000003, 0x7F010000).
uint32_t Stage_WantSection(int64_t kind) {
    if (kind < 0x7F000001) return 0;
    if (kind > 0x7F000003) return kind == 0x7F010000;
    return 1;
}

// Which of the stage's sections it is: 1 for 0x7F000002, 2 for 0x7F000003, else 0.
uint32_t Stage_SectionIndex(int64_t kind) {
    if (kind == 0x7F000002) return 1;
    return kind == 0x7F000003 ? 2 : 0;
}

// The read of the next section, into req: none left (0) or it's set up (1, mode 2).
// Compressed sections go through the work area (its decompressor).
uint32_t Stage_NextSection(Ctx& ctx, uint32_t st, uint32_t req) {
    const uint32_t cur = ctx.u32(st + L_QUEUED);
    if (!cur) return 0;
    const uint32_t e = ctx.u32(cur);
    if (!e || !ctx.u32(e)) {
        ctx.w32(st + L_LOADING, cur);
        ctx.w32(st + L_QUEUED, 0);
        return 0;
    }
    const uint32_t dest = ctx.u32(st + L_DEST);
    ctx.w32(req + R_WANT, 0xFFFFFFFF);
    ctx.w32(st + L_CUR_DEST, dest);
    ctx.w32(req + R_DONE, 0);
    ctx.w32(req + R_BUF, dest);
    const uint32_t kind = ctx.u32(e + 8);
    if ((kind & 0xFF000000) == SECTION_COMPRESSED) {
        ctx.w32(req + R_TOTAL, kind & 0xFFFFFF);
        const uint32_t io = ctx.u32(LOADER_WORK) + 0x40000;   // (the request: req itself)
        ctx.w32(io + R_KIND, 1);
        ctx.w32(io + R_UNPACKED, ctx.u32(e + 4));
        ctx.w32(io + 0x28, 0);
    } else {
        ctx.w32(req + R_TOTAL, ctx.u32(e + 4));
        ctx.w32(ctx.u32(LOADER_WORK) + 0x40000 + R_KIND, 2);
    }
    ctx.w32(st + L_LOADING, cur);
    ctx.w32(st + L_QUEUED, 0);
    ctx.w32(st + L_MODE, 2);
    return 1;
}

// The read callback of a stage file, after each chunk. The first chunk: the header
// (decrypted with the file's key and the archive's seed) says how many sections there are,
// and how much more of the first chunk to read; then the rest of the header; then sections
// one after another (Stage_NextSection). Returns the section's result in mode 2 only (v0 is
// otherwise left as it was).
void Stage_ReadCallback(Ctx& ctx, uint32_t req) {
    const uint32_t st = ctx.u32(LOADER);
    const int32_t mode = ctx.s32(st + L_MODE);
    if (mode >= 2) {
        if (mode != 2) return;
        const uint32_t more = Stage_NextSection(ctx, st, req);
        ctx.ret(more);
        if (more) return;
        ctx.w32(st + L_MODE, 3);
        ctx.w32(req + R_DONE, ctx.u32(req + R_TOTAL));
        return;
    }
    if (mode == 0) {
        const uint32_t key = ctx.u32(st + L_KEY);
        const uint32_t seed = ctx.u32(archive_at(ctx.u32(ARCHIVE_SLOT)));
        ctx.w32(CIPHER_INC, (key << 7) + key + 0x7A88FB59);
        ctx.w32(CIPHER_STATE, (key << 7) + seed + key + 0xA78925D9);
        Archive_DecryptWords(ctx, ctx.u32(st + L_BUF), 0x800);
        const uint32_t hdr = ctx.u32(st + L_BUF);
        const uint32_t count = ctx.u32(hdr);
        ctx.w32(st + L_HDR, hdr);
        ctx.w32(st + L_COUNT, count);
        const uint32_t size = (count << 3) + 4;
        ctx.w32(st + L_POS, hdr + 4);
        ctx.w32(st + L_HDR_SIZE, size);
        ctx.w32(HEADER_BUF, hdr);
        ctx.w32(HEADER_SIZE, size);
        // The header's size rounded up to whole sectors (a signed division).
        const int32_t x = (int32_t)((count << 3) + 0x803);
        const int32_t y = x < 0 ? (int32_t)((count << 3) + 0x1002) : x;
        const int32_t chunk = (int32_t)((uint32_t)(y >> 11) << 11);
        const int32_t done = ctx.s32(req + R_DONE);
        if (done < chunk) {
            ctx.w32(req + R_WANT, (uint32_t)(chunk - done));
            ctx.w32(st + L_MODE, 1);
            return;
        }
        ctx.w32(st + L_MODE, 1);
    } else if (mode != 1) {
        return;
    }
    // The whole header is in: the rest of it decrypted, sections next.
    const int32_t done = ctx.s32(req + R_DONE);
    if (done >= 0x801) Archive_DecryptWords(ctx, ctx.u32(st + L_BUF) + 0x800, done - 0x800);
    const uint32_t next = ctx.u32(st + L_POS);
    if (ctx.u32(next) == 0x7F000000) ctx.w32(st + L_POS, next + 8);   // (the header's own entry)
    ctx.w32(st + L_QUEUED, 0);
    ctx.w32(st + L_MODE, 3);
    ctx.w32(st + L_LOADING, 0);
    ctx.w32(req + R_DONE, ctx.u32(req + R_TOTAL));
}

// Memory for a section of size bytes: from the top heap (kind 2: TopHeap_AllocAligned) or
// the default pool (tagged 0xFF). With owner, it's registered there (0x00122F48).
uint32_t Stage_AllocSection(Ctx& ctx, uint64_t size, uint64_t owner, uint64_t align, int64_t kind) {
    Frame f(ctx, 0x20);
    uint32_t b;
    if (kind == 2) {
        b = TopHeap_AllocAligned(ctx, (uint32_t)size, (uint32_t)owner, (uint32_t)align);
    } else {
        b = Mem_Alloc(ctx, 0, (int64_t)size, (int64_t)align);
        Mem_SetTag(ctx, b, 0xFF);
    }
    if (owner) {
        ctx.set_arg64(0, owner);
        ctx.set_arg(1, b);
        ctx.call(0x00122F48);
    }
    return b;
}

// Memory for the section entry e (+4: its size) from the default pool, 128-byte aligned;
// the loader's destination (st + L_DEST). Its cache lines are dropped (0x001F5F98).
uint32_t Stage_AllocDest(Ctx& ctx, uint32_t st, uint32_t e) {
    Frame f(ctx, 0x20);
    const uint32_t size = ctx.u32(e + 4);
    const uint32_t b = Mem_Alloc(ctx, -1, (int32_t)size, 0x80);
    ctx.w32(st + L_DEST, b);
    ctx.call(0x001F5F98, {b, b + size});
    return b;
}

// The I/O thread's request: a compressed read of size bytes (whole sectors) from sector (when
// positive: else where the last one ended) into buf, unpacking to unpacked bytes; callback
// after each chunk, want bytes wanted (-1: all). Then the thread is woken (SignalSema).
void Stage_QueueDecompress(Ctx& ctx, uint32_t buf, int64_t sector, uint32_t size, uint32_t unpacked, uint32_t callback,
                           uint32_t want) {
    const uint32_t io = io_request(ctx);
    if (sector > 0) ctx.w32(io + R_SECTOR, (uint32_t)sector);
    ctx.w32(io + R_BUF, buf);
    ctx.w32(io + R_WANT, want);
    ctx.w32(io + R_TOTAL, size);
    ctx.w32(io + R_UNPACKED, unpacked);
    ctx.w32(io + R_CALLBACK, callback);
    ctx.w32(io + R_DONE, 0);
    ctx.w32(io + R_KIND, 1);
    ctx.w32(io + R_PROGRESS, 0);
    ctx.call(SignalSema, {ctx.u32(io + R_SEMA)});
}

// The same for a raw read of size bytes.
void Stage_QueueRawRead(Ctx& ctx, uint32_t buf, int64_t sector, uint32_t size, uint32_t callback, uint32_t want) {
    const uint32_t io = io_request(ctx);
    if (sector > 0) ctx.w32(io + R_SECTOR, (uint32_t)sector);
    ctx.w32(io + R_BUF, buf);
    ctx.w32(io + R_WANT, want);
    ctx.w32(io + R_TOTAL, size);
    ctx.w32(io + R_CALLBACK, callback);
    ctx.w32(io + R_DONE, 0);
    const uint32_t sema = ctx.u32(io + R_SEMA);
    ctx.w32(io + R_KIND, 2);
    ctx.call(SignalSema, {sema});
}

// Queues the read of section e (+4: its size, +8: its kind) from sector into buf:
// compressed sections through the decompressor (returns 1), others as they are (returns 0).
// Both call Stage_ReadCallback after each chunk.
uint32_t Stage_LoadSectionAt(Ctx& ctx, uint64_t sector, uint64_t buf, uint32_t e) {
    Frame f(ctx, 0x10);
    const uint32_t kind = ctx.u32(e + 8);
    if ((kind & 0xFF000000) == SECTION_COMPRESSED) {
        const uint32_t size = (uint32_t)((int32_t)((kind & 0xFFFFFF) + 0x7FF) >> 11 << 11);
        Stage_QueueDecompress(ctx, (uint32_t)buf, (int64_t)sector, size, ctx.u32(e + 4), ReadCallback_addr, 0xFFFFFFFF);
        return 1;
    }
    Stage_QueueRawRead(ctx, (uint32_t)buf, (int64_t)sector, ctx.u32(e + 4), ReadCallback_addr, 0xFFFFFFFF);
    return 0;
}

// The CD stream's completion (an interrupt handler): wakes the I/O thread.
void Stage_ReadDoneIsr(Ctx& ctx) { ctx.call(iSignalSema, {ctx.u32(io_request(ctx) + R_SEMA)}); }

// How far the current read has got: bytes unpacked (compressed), the stream's position (raw:
// JSif), else bytes read.
int64_t Stage_IoProgress(Ctx& ctx) {
    const uint32_t io = io_request(ctx);
    const int32_t kind = ctx.s32(io + R_KIND);
    if (kind == 1) return ctx.s32(io + R_PROGRESS);
    if (kind != 2) return ctx.s32(io + R_DONE);
    ctx.call(0x0017D810, {2});
    return (int64_t)ctx.v0_64();
}

// The loader's work area (0x4F290 bytes: buffers, the request at +0x40000, the I/O thread's
// stack at +0x4B290) and its I/O thread (Stage_IoThread, priority 14).
void Stage_InitWorker(Ctx& ctx, uint64_t work64) {
    Frame f(ctx, 0x10);
    const uint32_t work = (uint32_t)work64;
    ctx.w32(LOADER_WORK, work);
    ctx.w32(work + 0x40000 + R_STOPPED, 0);
    ctx.set_arg64(5, work64);   // (t1: the thread's argument)
    ctx.set_arg(0, 0x0026C628);
    ctx.set_arg(1, 0x001010A0);
    ctx.set_arg(2, 0xE);
    ctx.set_arg(3, work + 0x4B290);
    ctx.set_arg(4, 0x4000);
    ctx.call(0x0017CED0);   // (creates and starts the thread)
    ctx.w32(work + 0x40000 + R_THREAD, ctx.v0());
}

// Tells the I/O thread to stop (kind 3) and wakes it.
void Stage_StopWorker(Ctx& ctx, uint32_t work) {
    ctx.w32(work + 0x40000 + R_KIND, 3);
    ctx.call(SignalSema, {ctx.u32(work + 0x40000 + R_SEMA)});
}

constexpr uint32_t FILE_SECTOR = 0x0027CD24;   // (the stage file's first sector, for sounds)

// Starts loading the stage file name: the loader's state, a buffer for the file (the largest
// free block but the work area's 0x4F310 bytes), the work area and its I/O thread, the file's
// sector and key, then the read of its first sector. Returns the state.
uint32_t Stage_BeginLoad(Ctx& ctx, uint64_t name) {
    Frame f(ctx, 0x60);   // (the semaphore's parameters at its bottom)
    const uint32_t st0 = Mem_Alloc(ctx, -1, 0x48, 0);
    ctx.w32(LOADER, st0);
    ctx.call(MEMSET, {st0, 0, 0x48});
    uint32_t st = ctx.u32(LOADER);
    ctx.w32(st + L_PHASE, 0);
    ctx.w32(st + L_MODE, 0);
    const uint32_t room = Mem_LargestFree(ctx, 0) - 0x4F310;
    st = ctx.u32(LOADER);
    const uint32_t buf = Mem_Alloc(ctx, -1, (int32_t)(room - 0x40), 0x40);
    ctx.w32(st + L_BUF, buf);
    const uint32_t work = Mem_Alloc(ctx, -1, 0x4F290, 0x40);
    ctx.call(MEMSET, {work, 0, 0x4F290});
    ctx.w32(f.at(8), 0);   // initial count
    ctx.w32(f.at(4), 1);   // maximum
    ctx.w32(f.at(0x14), 0);
    ctx.w32(work + 0x40000 + R_SEMA, ctx.call(CreateSema, {f.at(0)}));
    Stage_InitWorker(ctx, sx(work));
    const uint32_t sector = Archive_FindFile(ctx, name);
    st = ctx.u32(LOADER);
    ctx.w32(st + L_SECTOR, sector);
    ctx.w32(FILE_SECTOR, sector);
    ctx.set_arg64(0, name);
    ctx.w32(st + L_KEY, ctx.call(0x00123150));   // Stage_NameHash
    while (ctx.call(JSif_StreamBusy)) {
    }
    ctx.call(FlushCache, {0});
    Stage_QueueRawRead(ctx, buf, (int32_t)sector, room, ReadCallback_addr, 0x800);
    ctx.set_arg64(0, name);
    ctx.call(0x00100B18);   // (does nothing)
    return ctx.u32(LOADER);
}

// The end of a load: the semaphore, the buffer b and the work area freed, the cache flushed.
void Stage_EndLoad(Ctx& ctx, uint64_t b) {
    {
        Frame f(ctx, 0x20);
        ctx.call(DeleteSema, {ctx.u32(io_request(ctx) + R_SEMA)});
    }
    if (b) Mem_Free(ctx, (uint32_t)b);
    if (const uint32_t work = ctx.u32(LOADER_WORK)) Mem_Free(ctx, work);
    ctx.tail(0x00100B20);   // FlushCache(2)
}

// The sector (from the file's first) of sound section id: the sound sections (0x7F000010
// entries) follow the header; 0 when there's none.
int32_t Stage_SoundSector(Ctx& ctx, int64_t id) {
    uint32_t off = 0;   // (bytes)
    uint32_t e = ctx.u32(HEADER_BUF) + 4;
    uint32_t kind = ctx.u32(e);
    if (!kind) return 0;
    const uint32_t hdr_size = ctx.u32(HEADER_SIZE);
    for (;;) {
        if (kind == 0x7F000010) {
            const uint32_t base = off + (uint32_t)up_to_sector(hdr_size);
            for (;;) {
                if (id == (int64_t)(int32_t)kind) {
                    const uint32_t t = base + ctx.u32(e + 4);
                    return ((int32_t)t < 0 ? (int32_t)(t + 0x7FF) : (int32_t)t) >> 11;
                }
                e += 8;
                kind = ctx.u32(e);
                if (kind == 0x7F000000) break;
            }
        } else if ((kind & 0xFF000000) == 0x7F000000 && kind != 0x7F000000) {
            if ((ctx.u32(e + 8) & 0xFF000000) == SECTION_COMPRESSED) {
                e += 8;
                off = ctx.u32(e + 4) + (((ctx.u32(e) & 0xFFFFFF) + 0x7FF) >> 11 << 11);
            } else {
                off += (uint32_t)up_to_sector(ctx.u32(e + 4));
            }
        }
        e += 8;
        kind = ctx.u32(e);
        if (!kind) return 0;
    }
}

// The scheduler, called every frame while a stage loads: it plans the reads (phase 0: which
// sections, where in the file; the code section, 0x7F010000, straight to 0x002DA680), queues
// them one after another, and hands the records of the sections read so far to the game
// (0x00123078; chunk tables, 0x7D records, through 0x00103110). Returns 1 while there's more,
// 0 when it's done.
uint32_t Stage_ScheduleSections(Ctx& ctx, uint32_t st) {
    Frame f(ctx, 0x60);
    uint32_t cur;   // the schedule entry being loaded
    switch (ctx.u32(st + L_PHASE)) {
    case 0: {
        if (ctx.s32(st + L_MODE) < 2) return 1;
        bool code = false;
        const uint32_t hdr_size = ctx.u32(st + L_HDR_SIZE);
        uint32_t n = 0;
        uint32_t w = ctx.u32(st + L_BUF) + hdr_size;
        ctx.w32(st + L_LIST, w);
        int32_t count = ctx.s32(st + L_COUNT);
        uint32_t e = ctx.u32(st + L_HDR) + 4;
        uint32_t off = (uint32_t)up_to_sector(hdr_size);
        for (int32_t i = 0; i < count; i++, e += 8) {
            const uint32_t kind = ctx.u32(e);
            if ((kind & 0xFF000000) != 0x7F000000 || kind == 0x7F000000) continue;
            if (kind == 0x7F010000) {
                ctx.w32(st + L_MODE, 2);
                if (!Stage_LoadSectionAt(ctx, sx(0xFFFFFFFF), 0x002DA680, e)) ctx.w32(1, 0);   // (the game's assert)
                code = true;
            }
            if (Stage_WantSection((int32_t)ctx.u32(e))) {
                ctx.w32(w, e);
                ctx.w32(w + 4, 0);
                ctx.w32(w + 8, (uint32_t)(((int32_t)off < 0 ? (int32_t)(off + 0x7FF) : (int32_t)off) >> 11));
                const uint32_t packed = ctx.u32(e + 8);
                if ((packed & 0xFF000000) == SECTION_COMPRESSED) off += (((packed & 0xFFFFFF) + 0x7FF) >> 11) << 11;
                else off += (uint32_t)up_to_sector(ctx.u32(e + 4));
                w += 0xC;
                n++;
            }
            count = ctx.s32(st + L_COUNT);
        }
        n++;
        ctx.w32(w + 4, 0);
        ctx.w32(w, 0);
        Mem_Shrink(ctx, ctx.u32(st + L_BUF), hdr_size + n * 0xC);
        const uint32_t first = ctx.u32(st + L_LIST);
        ctx.w32(st + L_PHASE, 2);
        const uint32_t e0 = ctx.u32(first);
        ctx.w32(st + L_LOADING, first);
        const uint32_t parse = ctx.u32(e0) == 0x7F010000 ? first + 0xC : first;   // (the code section isn't parsed)
        const uint32_t sec = ctx.u32(parse);
        ctx.w32(st + L_PARSE, parse);
        ctx.w32(st + L_INDEX, Stage_SectionIndex((int32_t)ctx.u32(sec)));
        ctx.w32(st + L_POS, sec + 8);
        if ((ctx.u32(sec + 8) & 0xF0000000) == 0x70000000) ctx.w32(st + L_POS, sec + 0x10);
        cur = ctx.u32(st + L_LOADING);
        if (!code) {
            const uint32_t dest = Stage_AllocDest(ctx, st, ctx.u32(cur));
            ctx.w32(st + L_MODE, 2);
            ctx.w32(cur + 4, dest);
            const uint32_t sector = ctx.u32(st + L_SECTOR) + ctx.u32(cur + 8);
            ctx.w32(st + L_QUEUED, 0);
            Stage_LoadSectionAt(ctx, sx(sector), sx(ctx.u32(st + L_DEST)), ctx.u32(cur));
            cur = ctx.u32(st + L_LOADING);
        }
        goto loading;
    }
    case 2:
        cur = ctx.u32(st + L_LOADING);
        goto loading;
    case 3:
        cur = ctx.u32(st + L_LOADING);
        goto records;
    case 4:
        goto chunks;
    case 5:
        return 0;
    default:
        return 1;
    }

loading:
    // The next section's destination, and its read when the reader is idle.
    if (!cur) return 1;
    if (!ctx.u32(st + L_QUEUED)) {
        const uint32_t next = cur + 0xC;
        const uint32_t ne = ctx.u32(cur + 0xC);
        if (ne) {
            ctx.w32(next + 4, Stage_AllocDest(ctx, st, ne));
            if (ctx.s32(st + L_MODE) != 3) {
                ctx.w32(st + L_QUEUED, next);
            } else {
                ctx.w32(st + L_MODE, 2);
                const uint32_t sector0 = ctx.u32(st + L_SECTOR);
                const uint32_t e2 = ctx.u32(cur + 0xC);
                const uint32_t rel = ctx.u32(next + 8);
                ctx.w32(st + L_LOADING, next);
                ctx.w32(st + L_QUEUED, 0);
                Stage_LoadSectionAt(ctx, sx(sector0 + rel), sx(ctx.u32(st + L_DEST)), e2);
            }
            cur = ctx.u32(st + L_LOADING);
        } else {
            ctx.w32(st + L_QUEUED, next);
            ctx.w32(st + L_PHASE, 3);
            if (ctx.s32(st + L_MODE) == 3) {
                ctx.w32(st + L_LOADING, next);
                cur = next;
            }
        }
    }

records:
    // The records of the sections read so far (of the one being read: as far as it has got).
    for (;;) {
        const uint32_t pe = ctx.u32(st + L_PARSE);
        uint32_t pos = ctx.u32(st + L_POS);
        if (cur < pe) return 1;
        const uint32_t rec = ctx.u32(pos);
        if ((rec & 0xF0000000) == 0x70000000) {
            if ((rec & 0xFF000000) == 0x7D000000) {
                // A chunk table: n chunks of total bytes, filled in phase 4.
                const uint32_t w3 = ctx.u32(pos + 0xC);
                const uint32_t id = rec & 0xFFFFFF;
                const uint32_t idx = ctx.u32(st + L_INDEX);
                const uint32_t n = w3 >> 24;
                const uint32_t tsize = (n << 3) + 0xC;
                const uint32_t total = (w3 & 0xFFFFFF) << 11;
                const uint32_t t = Stage_AllocSection(ctx, sx(tsize), sx(id | 0x60000000), 0x10, (int32_t)idx);
                ctx.call(MEMSET, {t, 0, tsize});
                ctx.w32(t, id);
                ctx.w32(t + 8, n);
                ctx.w32(t + 4, total);
                const uint32_t base = ctx.s32(st + L_INDEX) != 2 ? ctx.u32(pe + 4) + ctx.u32(pos + 4)
                                                                 : Stage_AllocSection(ctx, sx(total), 0, 0x80, 2);
                if (ctx.s32(t + 8) > 0) {
                    int32_t k = 0, c;
                    uint32_t slot = t;
                    do {
                        ctx.w32(slot + 0xC, 0);
                        c = ctx.s32(t + 8);
                        const int32_t per = ctx.s32(t + 4) / c;   // (c > 0: the game traps on 0)
                        const uint32_t p = base + (uint32_t)per * (uint32_t)k;
                        ctx.w32(slot + 0x10, p);
                        if (c >= 2) {
                            ctx.w32(p, 0);
                            c = ctx.s32(t + 8);
                        }
                        k++;
                        slot += 8;
                    } while (k < c);
                }
                const uint32_t phase = ctx.u32(st + L_PHASE);
                ctx.w32(st + L_POS, pos + 0x10);
                ctx.w32(st + L_CHUNKS, t);
                ctx.w32(st + L_SAVED_PHASE, phase);
                ctx.w32(st + L_PHASE, 4);
                return 1;
            }
            pos += 8;
        }
        uint32_t end;
        if (pe == cur) {   // (the section being read: only what's in)
            const int64_t progress = Stage_IoProgress(ctx);
            end = ctx.u32(pos + 0xC);
            if (!((int64_t)(int32_t)end < progress)) return 1;
        } else {
            end = ctx.u32(pos + 0xC);
        }
        uint32_t start = ctx.u32(pos + 4);
        uint32_t src = ctx.u32(pe + 4) + start;
        if (ctx.s32(st + L_INDEX) == 2) {   // (copied out: this section's memory is reused)
            const uint32_t kind = ctx.u32(pos);
            const uint32_t size = end - start;
            const uint32_t b = TopHeap_AllocAligned(ctx, size, kind, (kind >> 24) == 3 ? 0x80 : 0x10);
            ctx.call(MEMCPY, {b, src, size});
            src = b;
            end = ctx.u32(pos + 0xC);
            start = ctx.u32(pos + 4);
        }
        ctx.call(0x00123078, {src, ctx.u32(pos), ctx.u32(st + L_INDEX), end - start});
        pos += 8;
        if (ctx.u32(pos) != 0x7F000000) {
            ctx.w32(st + L_POS, pos);
        } else {   // (the section's end: the next one)
            const uint32_t pe2 = ctx.u32(st + L_PARSE);
            const uint32_t ns = ctx.u32(pe2 + 0xC);
            ctx.w32(st + L_PARSE, pe2 + 0xC);
            if (!ns) {
                ctx.w32(st + L_PHASE, 5);
                Stage_StopWorker(ctx, ctx.u32(LOADER_WORK));
                return 0;
            }
            ctx.w32(st + L_INDEX, Stage_SectionIndex((int32_t)ctx.u32(ns)));
            ctx.w32(st + L_POS, ns + 8);
        }
        cur = ctx.u32(st + L_LOADING);
    }

chunks: {
    // The chunks of a table, each into a free slot, until the table's end (another 0x7D).
    const uint32_t pe = ctx.u32(st + L_PARSE);
    uint32_t pos = ctx.u32(st + L_POS);
    const uint32_t t = ctx.u32(st + L_CHUNKS);
    uint32_t rec = ctx.u32(pos);
    for (;;) {
        if ((rec & 0xFF000000) == 0x7D000000) {
            const uint32_t saved = ctx.u32(st + L_SAVED_PHASE);
            ctx.w32(st + L_CHUNKS, 0);
            ctx.w32(st + L_PHASE, saved);
            ctx.w32(st + L_POS, pos + 8);
            return 1;
        }
        uint32_t end;
        if (pe == ctx.u32(st + L_LOADING)) {
            const int64_t progress = Stage_IoProgress(ctx);
            end = ctx.u32(pos + 0xC);
            if (!((int64_t)(int32_t)end < progress)) {
                ctx.w32(st + L_POS, pos);
                return 1;
            }
            rec = ctx.u32(pos);
        } else {
            end = ctx.u32(pos + 0xC);
        }
        const uint32_t start = ctx.u32(pos + 4);
        const uint32_t src = ctx.u32(pe + 4) + start;
        const int32_t c = ctx.s32(t + 8);
        uint32_t off = 0;
        if (c > 0) {
            for (int32_t k = 0;;) {
                off = (uint32_t)k << 3;
                const bool free_slot = ctx.u32(t + off + 0xC) == 0;
                k++;
                if (free_slot) break;
                if (k >= c) {
                    off = (uint32_t)k << 3;   // (none free: one past the end, as the game does)
                    break;
                }
            }
        }
        const uint32_t slot = t + off + 0xC;
        ctx.w32(slot, rec);
        uint32_t idx = ctx.u32(st + L_INDEX);
        if ((int32_t)idx == 2) {
            ctx.call(MEMCPY, {ctx.u32(slot + 4), src, end - start});
            idx = ctx.u32(st + L_INDEX);
        }
        pos += 8;
        ctx.call(0x00103110, {ctx.u32(slot + 4), idx});
        rec = ctx.u32(pos);
    }
}
}
}  // namespace
}  // namespace decomp

using namespace decomp;

// ---- Entry points (registers in, registers out).

DECOMP(0x00100C68, Stage_SectionKey, RET_NONE) { Stage_SectionKey(ctx, ctx.arg(0)); }
DECOMP(0x00100CA0, Archive_DecryptWords, RET_NONE) { Archive_DecryptWords(ctx, ctx.arg(0), (int64_t)ctx.arg64(1)); }
// (v0: as it was, or SignalSema's.)
DECOMP(0x001012F0, Archive_TocHeaderCallback, RET_V0) { Archive_TocHeaderCallback(ctx, ctx.arg(0)); }
DECOMP(0x00101588, Archive_FindFile, RET_V0) { ctx.ret(Archive_FindFile(ctx, ctx.arg64(0))); }
DECOMP(0x001016C0, Stage_WantSection_maybe, RET_V0) { ctx.ret(Stage_WantSection((int64_t)ctx.arg64(0))); }
DECOMP(0x00101700, Stage_SectionIndex_maybe, RET_V0) { ctx.ret(Stage_SectionIndex((int64_t)ctx.arg64(0))); }
DECOMP(0x00101740, Stage_NextSection, RET_V0) { ctx.ret(Stage_NextSection(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00101810, Stage_ReadCallback, RET_V0) { Stage_ReadCallback(ctx, ctx.arg(0)); }
DECOMP(0x001019C0, Stage_AllocSection_maybe, RET_V0) {
    ctx.ret(Stage_AllocSection(ctx, ctx.arg64(0), ctx.arg64(1), ctx.arg64(2), (int64_t)ctx.arg64(3)));
}
DECOMP(0x00101A38, Stage_AllocDest_maybe, RET_V0) { ctx.ret(Stage_AllocDest(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00101A98, Stage_LoadSectionAt, RET_V0) {
    ctx.ret(Stage_LoadSectionAt(ctx, ctx.arg64(0), ctx.arg64(1), ctx.arg(2)));
}
DECOMP(0x00100CE8, Stage_ReadDoneIsr_maybe, RET_V0V1) { Stage_ReadDoneIsr(ctx); }
DECOMP(0x00101050, Stage_IoProgress_maybe, RET_V0) { ctx.ret64((uint64_t)Stage_IoProgress(ctx)); }
DECOMP(0x001011C0, Stage_QueueDecompress, RET_V0V1) {
    Stage_QueueDecompress(ctx, ctx.arg(0), (int64_t)ctx.arg64(1), ctx.arg(2), ctx.arg(3), ctx.arg(4), ctx.arg(5));
}
DECOMP(0x00101218, Stage_QueueRawRead, RET_V0V1) {
    Stage_QueueRawRead(ctx, ctx.arg(0), (int64_t)ctx.arg64(1), ctx.arg(2), ctx.arg(3), ctx.arg(4));
}
DECOMP(0x00101268, Stage_InitWorker, RET_V0) { Stage_InitWorker(ctx, ctx.arg64(0)); }
DECOMP(0x001012C8, Stage_StopWorker_maybe, RET_V0V1) { Stage_StopWorker(ctx, ctx.arg(0)); }
DECOMP(0x00101B28, Stage_BeginLoad, RET_V0) { ctx.ret(Stage_BeginLoad(ctx, ctx.arg64(0))); }
DECOMP(0x00101C98, Stage_Update_maybe, RET_V0) {
    Frame f(ctx, 0x10);
    const uint64_t v = Stage_ScheduleSections(ctx, ctx.arg(0));
    ctx.ret64(v || ctx.s32(io_request(ctx) + R_THREAD) >= 0 ? (v ? v : 1) : v);
}
DECOMP(0x00101CE0, Stage_EndLoad_maybe, RET_V0V1) { Stage_EndLoad(ctx, ctx.arg(0)); }
DECOMP(0x00101DF8, Stage_SoundSector_maybe, RET_V0) { ctx.ret((uint32_t)Stage_SoundSector(ctx, (int64_t)ctx.arg64(0))); }
DECOMP(0x00101F10, Stage_PlaySound_maybe, RET_V0) {
    const int32_t sector = Stage_SoundSector(ctx, (int64_t)ctx.arg64(0));
    if (sector <= 0) return ctx.ret((uint32_t)sector);
    ctx.tail(0x00180C98, {0x4C000002, (uint32_t)sector + ctx.u32(FILE_SECTOR), 0, 0});   // Snd_Command
}
DECOMP(0x00101F58, Stage_ScheduleSections, RET_V0) { ctx.ret(Stage_ScheduleSections(ctx, ctx.arg(0))); }
