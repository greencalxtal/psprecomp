/* psprecomp — PSP memory map. See include/psprecomp/mem.h. */

#define PSPRECOMP_MEM_IMPL   /* this file is the implementation: no inline wrappers (mem.h) */
#include "psprecomp/mem.h"
#include "psprecomp/dispatch.h"
#include "psprecomp/cpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

psp_memory psp_mem;
uint64_t   psp_mem_bad_access;

/* In a build that counts them (PSPRECOMP_COUNT_MEM): loads and stores through
 * the accessors, by kind and region. Defined up here because psp_mem_init
 * clears it; COUNT_MEM below is its reader. */
#ifdef PSPRECOMP_COUNT_MEM
uint64_t psp_mem_count[2][3];
#endif

static void update_windows(void);

/* A relocatable module can live outside all three fixed memory windows. Keep
 * its backing and write-generation table beside the fixed regions so the
 * cache contract below covers every address psp_mem_ptr can return. */
static uint8_t *g_module;
static uint32_t g_module_base, g_module_size;
static uint64_t *g_module_write;

/* The accessors' window map and write serial (psp_mem_window in mem.h): not
 * static because an inline build reads them from the callers' code, and it
 * must read the very objects this file updates. */
psp_mem_window psp_mem_ram_window, psp_mem_module_window;
uint64_t psp_mem_write_stamp;
/* The inline accessors' A/B gate (mem.h, PSPRECOMP_MEM_AB): 1 runs the inline
 * fast path. It exists in every build so that a host compiled with the gate
 * can flip it; without the gate nothing reads it. */
int psp_mem_inline_ab = 1;

/* ---- write generations ---------------------------------------------------
 *
 * A GPU texture cache cannot use an address as the identity of its contents:
 * games overwrite VRAM in place, both with CPU stores and GE transfers. Keep
 * one timestamp per small guest-memory granule so a cache can ask whether the
 * bytes it decoded have changed since its upload. 256 bytes is fine enough not
 * to tie neighbouring PSP textures together, while the complete RAM + VRAM +
 * scratch tables cost a little over one MiB of zero-filled static storage.
 *
 * With the GE walker on CPU1 the guest thread stamps its stores while the
 * walker reads generations (docs/ge_walker_cpu1.md 2.10), on the Vita's 32-bit
 * A9, where a plain 64-bit load or store is two 32-bit accesses. So every
 * access to psp_mem_write_stamp goes through __atomic_*: a writer adds one, so
 * two writers (the guest and the walker's own GE transfers, do_block_transfer)
 * can never take the same generation -- a read-modify-write in two pieces
 * would let them, and a cache that recorded one of the two would never see
 * the other -- and a reader loads it whole, so a cache never records a serial
 * that no write has reached. Relaxed is enough for that: atomicity, not
 * ordering, is what was missing. The serial is a change token, not a fence: a
 * reader that sees a new serial is not promised that every granule stamped
 * before it is visible yet. Making the stamp a release and the read an
 * acquire would promise that, at a DMB on every guest store; the A/B of
 * ge_walker_cpu1.md 6.5 is what would show it is needed.
 *
 * A stale granule, per reader (a granule read is a plain 64-bit load and can
 * lag the store that wrote it; a generation only ever grows):
 *   - a texture cache (gxm.c gxm_texture, bind_texture and tex_find,
 *     host/render_gl.c): it decodes or binds the old bytes one draw longer.
 *     Visible, safe.
 *   - a target import (gxm.c import): a CPU write to the target is missed and
 *     the target keeps its old pixels until it is written again. A wrong
 *     picture, bounded by the next write.
 *   - the decode memo (hle/ge.c, decode_memo_key): it can serve vertices
 *     decoded before a write. The one that is not safe; its check mode
 *     (PSPRECOMP_GE_MEMO_CHECK) compares the bytes and is how it is caught.
 *   - the present (gxm.c gxm_present): it can show the GPU's copy of a
 *     framebuffer the CPU has since overwritten. One frame.
 * The reverse -- a generation ahead of every write -- needs a 64-bit read
 * torn across the high word: the atomic serial load rules it out for the
 * serial, and for a granule it would take 2^32 writes between the halves.
 *
 * PSPRECOMP_MEM_SERIAL32=1 (S2 step 5's first option; the alternative, a
 * plain guest increment with a lock in the walker's transfers, is not taken:
 * it needs a seqlock retry in every reader for a saving the bench has not
 * separated from the atomic add's, while the 32-bit form keeps the W6
 * guarantee -- two writers, never the same generation -- with one 32-bit
 * atomic add). The serial's low word is then the counter and its high word
 * an epoch bumped by the writer whose add wraps the low word; granules
 * store the low 32 bits only and the readers below widen per read: a
 * stored low is placed in the epoch window ending at the current serial
 * (the largest epoch<<32|low not past it; pristine 0 stays 0). Before the
 * first wrap the epoch is 0 and widening is the identity, so the values
 * are today's exactly; the PC gates (GE_CHECK, the decode-memo check)
 * run in that regime only and prove the equivalence, not the wrap.
 *
 * Why widening keeps every reader right. No production reader does
 * arithmetic on a generation or orders two snapshots against each other;
 * every comparison is change-since-a-stored-snapshot: gxm.c's import and
 * present (range generation <= the serial taken at the last draw/import),
 * its target fast path in bind_texture (> that serial), its texture cache
 * (> the generation at decode), gxm_texture (!= the serial at the last
 * setter call), render_gl.c's texcache_lookup (!= a content generation,
 * == a validated serial), its row refresh (<= / > a content generation),
 * gl_texture (== the bound serial), and the GE decode memo (== the whole
 * key, generations included). A widened granule value lies in
 * (now - 2^32, now] and is never below the true serial that wrote it, and
 * a snapshot taken through these same readers is never above the serial
 * at its read; so a granule rewritten after the snapshot widens to more
 * than the snapshot (an equality reader misses, a > reader fires, a <=
 * reader proceeds) -- the same answer the 64-bit form gives. An untouched
 * granule may drift as epochs pass, which only manufactures a harmless
 * miss. Residual wrap risks, plainly: (a) between a writer's wrap of the
 * low word and its epoch bump, a racing reader can pair the new low word
 * with the old epoch and lag one epoch -- the stale-granule race above,
 * self-correcting at the next read; (b) a granule stamped by a writer
 * racing just ahead of a pair read is understated by one epoch until the
 * next read (epoch 0 excepted, where widening is the identity) -- again
 * an in-flight write lagging, never a false equality once the serial has
 * settled; (c) the widened space itself wraps after 2^64 writes, which
 * no run reaches. At ~130k stores a frame and 10 frames a second the low
 * word wraps in about 55 minutes (fast_memory.md 4), so (a) and (b) are
 * the price; both fail toward a spurious revalidation, not stale data,
 * outside the documented concurrent-write lag. */
enum { WRITE_GRANULE_SHIFT = 8, WRITE_GRANULE = 1 << WRITE_GRANULE_SHIFT };
/* 8 is also what psp_mem_stamp_write (mem.h) shifts the offset by: it indexes
 * these same tables. */
/* The granules that cover a size in bytes. */
#define GRANULES(bytes) (((bytes) + WRITE_GRANULE - 1) / WRITE_GRANULE)
static uint64_t g_ram_write[GRANULES(PSP_RAM_SIZE)];
static uint64_t g_vram_write[GRANULES(PSP_VRAM_SIZE)];
static uint64_t g_scratch_write[GRANULES(PSP_SCRATCH_SIZE)];

/* Whether the module image overlaps each fixed region, set when it is mapped.
 * The module is checked first everywhere, so its part of such a region is
 * stored -- and written -- in the module's backing, not the region's. Both
 * games link theirs at 0, over the scratchpad. */
static int g_module_in_ram, g_module_in_vram, g_module_in_scratch;

static int module_overlaps(uint32_t base, uint32_t size) {
    return g_module_size && g_module_write &&
           g_module_base < (uint64_t)base + size &&
           (uint64_t)g_module_base + g_module_size > base;
}
/* After the module is mapped or grown. */
static void find_module_overlaps(void) {
    g_module_in_ram     = module_overlaps(PSP_RAM_BASE, PSP_RAM_SIZE);
    g_module_in_vram    = module_overlaps(PSP_VRAM_BASE, PSP_VRAM_SIZE);
    g_module_in_scratch = module_overlaps(PSP_SCRATCH_BASE, PSP_SCRATCH_SIZE);
}
static int range_hits_module(uint32_t a, uint64_t end) {
    return a < (uint64_t)g_module_base + g_module_size && end > g_module_base;
}

/* The one table that covers the whole range, or NULL when no single table
 * does: the range crosses a region's end, runs into the module, or is not
 * mapped. Every store from guest code lands in the first case, so this stays
 * a handful of compares and the rest goes to walk_range. */
static uint64_t *write_table(uint32_t addr, uint32_t size, uint32_t *off) {
    const uint32_t a = addr & PSP_ADDR_MASK;
    const uint64_t end = (uint64_t)a + size;
    if (g_module_size && g_module_write && a >= g_module_base &&
        end <= (uint64_t)g_module_base + g_module_size) {
        if (off) *off = a - g_module_base;
        return g_module_write;
    }
    if (a >= PSP_RAM_BASE && end <= (uint64_t)PSP_RAM_BASE + PSP_RAM_SIZE) {
        if (g_module_in_ram && range_hits_module(a, end)) return NULL;
        if (off) *off = a - PSP_RAM_BASE;
        return g_ram_write;
    }
    if (a >= PSP_VRAM_BASE && end <= (uint64_t)PSP_VRAM_BASE + PSP_VRAM_SIZE) {
        if (g_module_in_vram && range_hits_module(a, end)) return NULL;
        if (off) *off = a - PSP_VRAM_BASE;
        return g_vram_write;
    }
    if (a >= PSP_SCRATCH_BASE &&
        end <= (uint64_t)PSP_SCRATCH_BASE + PSP_SCRATCH_SIZE) {
        if (g_module_in_scratch && range_hits_module(a, end)) return NULL;
        if (off) *off = a - PSP_SCRATCH_BASE;
        return g_scratch_write;
    }
    return NULL;
}

/* The backing piece that starts at a: its table and offset, and in *stop the
 * address where that backing ends -- the region's end, or the module's start
 * when the module begins inside it. An unmapped a returns NULL with *stop at
 * the next mapped address above it. Same priority as psp_mem_ptr: module
 * first. */
static uint64_t *backing_piece(uint32_t a, uint32_t *off, uint64_t *stop) {
    static const struct { uint32_t base, size; uint64_t *table; } regions[] = {
        { PSP_SCRATCH_BASE, PSP_SCRATCH_SIZE, g_scratch_write },
        { PSP_VRAM_BASE,    PSP_VRAM_SIZE,    g_vram_write    },
        { PSP_RAM_BASE,     PSP_RAM_SIZE,     g_ram_write     },
    };
    const int module = g_module_size && g_module_write;
    const uint64_t module_end = (uint64_t)g_module_base + g_module_size;
    if (module && a >= g_module_base && a < module_end) {
        *off = a - g_module_base;
        *stop = module_end;
        return g_module_write;
    }
    uint64_t next = UINT64_MAX;
    for (size_t i = 0; i < sizeof regions / sizeof regions[0]; i++) {
        const uint64_t region_end = (uint64_t)regions[i].base + regions[i].size;
        if (a >= regions[i].base && a < region_end) {
            *off = a - regions[i].base;
            *stop = region_end;
            if (module && g_module_base > a && g_module_base < *stop) *stop = g_module_base;
            return regions[i].table;
        }
        if (regions[i].base > a && regions[i].base < next) next = regions[i].base;
    }
    if (module && g_module_base > a && g_module_base < next) next = g_module_base;
    *stop = next;
    return NULL;
}

/* PSPRECOMP_MEM_SERIAL32=1 (the write-generations comment above): take the
 * serial as a 32-bit counter with an epoch in the high word of
 * psp_mem_write_stamp -- every host targeted is little-endian, so the low
 * word is *(uint32_t *)&psp_mem_write_stamp and the epoch the next word --
 * and store only the low 32 bits in the granule tables, widening per read.
 * Read once, at the first stamp or serial read (psp_mem_init reaches both
 * before any access), and latched into the windows by update_windows,
 * whose serial32 field is what an inline phase reads; named in every run
 * like window64's line, so a log says which form it ran. Unset, empty or 0
 * keeps the 64-bit atomic serial: the same increments, the same stamps. */
static int g_serial32, g_serial32_read;
static void serial32_from_env(void) {
    if (g_serial32_read) return;
    g_serial32_read = 1;
    const char *e = getenv("PSPRECOMP_MEM_SERIAL32");
    g_serial32 = e && *e && *e != '0';
    fprintf(stderr, "psprecomp: mem write serial: %s\n",
            g_serial32 ? "32-bit, widened per read (PSPRECOMP_MEM_SERIAL32)"
                       : "64-bit atomic (default)");
}

/* The 32-bit serial widened whole, epoch and low word read as one pair: the
 * epoch is loaded either side of the low word and the pair retried while it
 * moves (a seqlock read of the pair; writers bump the epoch only at a wrap,
 * so the retry is the wrap's own race window). The low word is also
 * returned for the widening in newest_in. A low word of 0 -- the instant
 * between a wrap's add and the skip-zero add -- widens to epoch<<32; no
 * granule ever stores 0 for a write, so no snapshot can equal it wrongly. */
static uint64_t serial32_now(uint32_t *lo_out) {
    uint32_t *const lo = (uint32_t *)(void *)&psp_mem_write_stamp;
    uint32_t epoch, low;
    do {
        epoch = __atomic_load_n(lo + 1, __ATOMIC_RELAXED);
        low = __atomic_load_n(lo, __ATOMIC_RELAXED);
    } while (__atomic_load_n(lo + 1, __ATOMIC_RELAXED) != epoch);
    if (lo_out) *lo_out = low;
    return ((uint64_t)epoch << 32) | low;
}

/* One stored low word widened against the current pair: the newest
 * epoch<<32|stored that is not past now (epoch 0 is the identity, which
 * also covers a granule a racing writer stamped just ahead of the pair
 * read). Pristine memory stores 0 and stays 0. */
static uint64_t serial32_widen(uint32_t stored, uint32_t epoch, uint32_t lo) {
    if (!stored || !epoch) return stored;
    if (stored > lo) epoch--;
    return ((uint64_t)epoch << 32) | stored;
}

static uint64_t next_stamp(void) {
    serial32_from_env();
    if (g_serial32) {
        /* One 32-bit atomic add on the low word (psp_mem_stamp_write's
         * twin in mem.h); the writer whose add wraps it to 0 bumps the
         * epoch, then takes the next low word -- 0 is the pristine
         * generation, as below. The stamp returned is the low word only:
         * granules store no epoch, their readers widen per read. */
        uint32_t *const lo = (uint32_t *)(void *)&psp_mem_write_stamp;
        uint32_t stamp32 = __atomic_add_fetch(lo, 1, __ATOMIC_RELAXED);
        if (!stamp32) {
            __atomic_add_fetch(lo + 1, 1, __ATOMIC_RELAXED);
            stamp32 = __atomic_add_fetch(lo, 1, __ATOMIC_RELAXED);
        }
        return stamp32;
    }
    /* Atomic, not a plain ++: the GE walker on CPU1 may take a generation at
     * the same time as this thread (see the block comment above). */
    uint64_t stamp = __atomic_add_fetch(&psp_mem_write_stamp, 1, __ATOMIC_RELAXED);
    /* Zero is the pristine-memory generation. In practice wrapping a 64-bit
     * write count is unreachable; retaining the invariant still costs one
     * branch and keeps the API honest. psp_mem_stamp_write (mem.h) does the
     * same. */
    if (!stamp) stamp = __atomic_add_fetch(&psp_mem_write_stamp, 1, __ATOMIC_RELAXED);
    return stamp;
}

/* The newest generation among the granules of size bytes at off in table.
 * With the 32-bit serial the entries hold low words only, widened here
 * against one pair read for the whole range, then maximised as widened
 * values -- the maximisation the 64-bit form does on the stored values. */
static uint64_t newest_in(const uint64_t *table, uint32_t off, uint64_t size) {
    const uint32_t first = off >> WRITE_GRANULE_SHIFT;
    const uint32_t last = (uint32_t)(((uint64_t)off + size - 1u) >> WRITE_GRANULE_SHIFT);
    uint64_t newest = 0;
    if (g_serial32) {
        uint32_t lo;
        const uint32_t epoch = (uint32_t)(serial32_now(&lo) >> 32);
        for (uint32_t i = first; i <= last; i++) {
            const uint64_t w = serial32_widen((uint32_t)table[i], epoch, lo);
            if (w > newest) newest = w;
        }
        return newest;
    }
    for (uint32_t i = first; i <= last; i++)
        if (table[i] > newest) newest = table[i];
    return newest;
}

/* Every granule of size bytes at off in table, given one generation (in
 * the 32-bit form, its low word: next_stamp returns exactly that). */
static void stamp_in(uint64_t *table, uint32_t off, uint64_t size, uint64_t stamp) {
    const uint32_t first = off >> WRITE_GRANULE_SHIFT;
    const uint32_t last = (uint32_t)(((uint64_t)off + size - 1u) >> WRITE_GRANULE_SHIFT);
    for (uint32_t i = first; i <= last; i++) table[i] = stamp;
}

#if defined(_MSC_VER)
#  define MEM_NOINLINE __declspec(noinline)
#else
#  define MEM_NOINLINE __attribute__((noinline))
#endif

/* The slow path, for a range write_table cannot answer with one table: split
 * it where its backing changes and visit each mapped piece, skipping the
 * unmapped gaps. With mark set every piece gets one new generation, taken
 * only once a mapped piece is found, and the result is that generation (0 if
 * nothing was mapped); otherwise the result is the newest generation over the
 * pieces. Kept out of line so the fast path stays small. */
static MEM_NOINLINE uint64_t walk_range(uint32_t addr, uint32_t size, int mark) {
    uint64_t at = addr & PSP_ADDR_MASK;
    const uint64_t end = at + size;
    uint64_t result = 0;
    while (at < end) {
        uint32_t off = 0;
        uint64_t stop = 0;
        uint64_t *table = backing_piece((uint32_t)at, &off, &stop);
        if (stop > end) stop = end;
        if (table && mark) {
            if (!result) result = next_stamp();
            stamp_in(table, off, stop - at, result);
        } else if (table) {
            const uint64_t newest = newest_in(table, off, stop - at);
            if (newest > result) result = newest;
        }
        at = stop;
    }
    return result;
}

uint64_t psp_mem_write_serial(void) {
    serial32_from_env();
    if (g_serial32) return serial32_now(NULL);   /* the widened pair, whole */
    /* One atomic load: on the A9 a plain 64-bit read is two, and a caller may
     * record this serial (gxm.c's import does) and compare later generations
     * against it -- a torn value could be ahead of every write. */
    return __atomic_load_n(&psp_mem_write_stamp, __ATOMIC_RELAXED);
}

uint64_t psp_mem_range_generation(uint32_t addr, uint32_t size) {
    serial32_from_env();
    if (!size) return 0;
    uint32_t off = 0;
    uint64_t *table = write_table(addr, size, &off);
    if (!table) return walk_range(addr, size, 0);
    return newest_in(table, off, size);
}

static void (*g_write_observer)(uint32_t, uint32_t);
static uint32_t g_write_watch_lo, g_write_watch_hi = UINT32_MAX;
void psp_mem_set_write_observer(void (*observer)(uint32_t, uint32_t)) {
    g_write_observer = observer;
    g_write_watch_lo = 0;
    g_write_watch_hi = UINT32_MAX;
    update_windows();
}
void psp_mem_set_write_observer_range(uint32_t lo, uint32_t hi) {
    g_write_watch_lo = lo & PSP_ADDR_MASK;
    g_write_watch_hi = hi & PSP_ADDR_MASK;
    update_windows();
}

static void (*g_vram_observer)(uint32_t, uint32_t);
static uint32_t g_vram_watch_lo, g_vram_watch_hi;
void psp_mem_set_vram_access_observer(void (*observer)(uint32_t, uint32_t), uint32_t lo,
                                      uint32_t hi) {
    g_vram_observer = observer;
    g_vram_watch_lo = lo & PSP_ADDR_MASK;
    g_vram_watch_hi = hi & PSP_ADDR_MASK;
}

void psp_mem_mark_write(uint32_t addr, uint32_t size) {
    if (!size) return;
    uint32_t off = 0;
    uint64_t *table = write_table(addr, size, &off);
    if (table) {
        stamp_in(table, off, size, next_stamp());
    } else if (!walk_range(addr, size, 1)) {
        return;   /* nothing of it is mapped */
    }
    if (g_write_observer) {
        const uint32_t a = addr & PSP_ADDR_MASK;
        if (a < g_write_watch_hi && a + size > g_write_watch_lo) g_write_observer(a, size);
    }
}

/* Watch writes to one address. "Which code writes this word" is a question
 * that came up repeatedly and could only be answered by guessing; the write
 * path is the one place that can answer it directly. */
static uint32_t g_wwatch;
static int g_whits;
/* An optional value filter. A hot address is written far more often than it is
 * written *interestingly* -- a matrix element is cleared to zero every frame by
 * the identity load -- so an unfiltered watch spends its report budget on the
 * writes nobody asked about and never reaches the one that matters. */
static uint32_t g_wvalue;
static int g_wfilter;
void psp_mem_watch_write(uint32_t addr) {
    g_wwatch = addr; g_whits = 0; g_wfilter = 0;
    update_windows();
}
void psp_mem_watch_write_value(uint32_t addr, uint32_t val) {
    g_wwatch = addr; g_whits = 0; g_wvalue = val; g_wfilter = 1;
    update_windows();
}
int psp_mem_watch_hits(void) { return g_whits; }

/* Watch reads of one address: the twin question ("does anything read this
 * word back, and who?") that dead-write hunting needs. Same contract as the
 * write watch: while set, update_windows zeroes the load spans so every load
 * takes the slow path and note_read_val sees it; the report budget and the
 * arm flag are shared with the write watch. */
static uint32_t g_rwatch;
static int g_rhits;
void psp_mem_watch_read(uint32_t addr) {
    g_rwatch = addr; g_rhits = 0;
    update_windows();
}
int psp_mem_watch_read_hits(void) { return g_rhits; }

/* Armed by default. The report budget is 32 hits, and a word that is cleared
 * at mission start and rewritten every frame spends all 32 on the clears --
 * the write that matters, minutes later, is never seen. The sceCtrl HLE
 * disarms this at init when PSPRECOMP_WATCHMEM_FROM names a poll and re-arms
 * it when that poll arrives, so the budget starts where the question does. */
static int g_armed = 1;
void psp_mem_watch_arm(int armed) { g_armed = armed; }

/* The value as well as the writer.
 *
 * Naming the function that wrote a word is only half an answer, and reporting
 * the half without the other half is actively misleading: pointed at a matrix
 * element this caught sceGumLoadIdentity zeroing the slot and read as "here is
 * your culprit", when the write that mattered was a different one carrying a
 * different value. A watch that cannot say *what* was written cannot be
 * filtered, and an unfilterable watch on a hot address reports the wrong
 * write. */
static void note_write_val(uint32_t addr, uint32_t width, uint32_t val) {
    if (!g_wwatch || addr + width <= g_wwatch || addr > g_wwatch) return;
    if (!g_armed) return;
    if (g_wfilter && val != g_wvalue) return;
    if (g_whits++ < 32) {
        union { uint32_t u; float f; } c; c.u = val;
        /* The registers too: for a memcpy-like writer the entry arguments
         * are long gone (reused as loop cursors), but survivors like a
         * saved dst/end-marker name the call. Which register matters is
         * specific to the writer; printing all of the plausibly-useful
         * ones beats a second run per hypothesis. */
        fprintf(stderr, "write%u to 0x%08X = 0x%08X (%.4g) from fn 0x%08X\n"
                        "        a0=%08X a1=%08X a2=%08X a3=%08X t0=%08X t1=%08X t2=%08X t3=%08X sp=%08X ra=%08X\n",
                width * 8, addr, val, (double)c.f, psp_trace_last(),
                psp_cpu.r[PSP_REG_A0], psp_cpu.r[PSP_REG_A1],
                psp_cpu.r[PSP_REG_A2], psp_cpu.r[PSP_REG_A3],
                psp_cpu.r[PSP_REG_T0], psp_cpu.r[PSP_REG_T1],
                psp_cpu.r[PSP_REG_T2], psp_cpu.r[PSP_REG_T3],
                psp_cpu.r[PSP_REG_SP], psp_cpu.r[PSP_REG_RA]);
        /* The functions entered before the writer, newest first. "from fn"
         * names the last *entry*, and for a memcpy called through a wrapper
         * that is the memcpy: the registers hold the wrapper's return address,
         * the wrapper's own is on the guest stack, and the function that
         * actually decided the value is two entries back. */
        fprintf(stderr, "        entered before it: 0x%08X <- 0x%08X <- 0x%08X <- 0x%08X\n",
                psp_trace_recent(1), psp_trace_recent(2),
                psp_trace_recent(3), psp_trace_recent(4));
    }
}

/* The read twin of note_write_val: same report shape, "from" is the reader. */
static void note_read_val(uint32_t addr, uint32_t width, uint32_t val) {
    if (!g_rwatch || addr + width <= g_rwatch || addr > g_rwatch) return;
    if (!g_armed) return;
    if (g_rhits++ < 32) {
        union { uint32_t u; float f; } c; c.u = val;
        fprintf(stderr, "read%u from 0x%08X = 0x%08X (%.4g) by fn 0x%08X\n"
                        "        a0=%08X a1=%08X a2=%08X a3=%08X t0=%08X t1=%08X t2=%08X t3=%08X sp=%08X ra=%08X\n",
                width * 8, addr, val, (double)c.f, psp_trace_last(),
                psp_cpu.r[PSP_REG_A0], psp_cpu.r[PSP_REG_A1],
                psp_cpu.r[PSP_REG_A2], psp_cpu.r[PSP_REG_A3],
                psp_cpu.r[PSP_REG_T0], psp_cpu.r[PSP_REG_T1],
                psp_cpu.r[PSP_REG_T2], psp_cpu.r[PSP_REG_T3],
                psp_cpu.r[PSP_REG_SP], psp_cpu.r[PSP_REG_RA]);
        fprintf(stderr, "        entered before it: 0x%08X <- 0x%08X <- 0x%08X <- 0x%08X\n",
                psp_trace_recent(1), psp_trace_recent(2),
                psp_trace_recent(3), psp_trace_recent(4));
    }
}

/* ---- the accessors' window map -------------------------------------------
 *
 * Nearly every guest load and store lands in main RAM or in the module image,
 * and there it needs nothing but an offset and, for a store, a new write
 * generation. psp_read* and psp_write* answer those from these two windows and
 * hand everything else to their *_slow halves: VRAM (its access observer), the
 * scratchpad, unmapped addresses, an access that runs past a window's end, and
 * every store while the write watch or the write observer could be told about
 * it. A window holds only addresses that psp_mem_ptr maps to that one backing,
 * so both halves agree on every byte, and the two windows never overlap. The
 * type and these two objects are psp_mem_window and its externs in mem.h:
 * an inline build reads them from the caller's code. */

/* PSPRECOMP_MEM_WINDOW64=1 (T46): run the window test as it was before S2
 * step 3.0 -- true spans, and the 64-bit size-aware compare
 * (uint64_t)(a - base) + size <= span (mem.h) -- instead of the default
 * reduced spans and the one 32-bit compare. Step 3.0's merged build paired
 * +3.6 ms a heavy frame against the old form on the console (exp 0052)
 * while the bench numbers favour the new compare, so the compare alone
 * needs a same-binary A/B to separate it from the layout/LTO change it
 * landed with. Read once, at the first update_windows -- which
 * psp_mem_init reaches before any access -- and latched into both windows
 * (their window64 field) at every update_windows from then on: that is
 * the state the inline accessors read, in this binary and, on the Vita,
 * in a phase reading the windows through pw_api's pointers. Unset, empty
 * or 0 keeps the current form: same spans, same fast/slow classification
 * at every address. */
static int g_window64, g_window64_read;
static void window64_from_env(void) {
    if (g_window64_read) return;
    g_window64_read = 1;
    const char *e = getenv("PSPRECOMP_MEM_WINDOW64");
    g_window64 = e && *e && *e != '0';
    fprintf(stderr, "psprecomp: mem window compare: %s\n",
            g_window64 ? "64-bit, true spans (PSPRECOMP_MEM_WINDOW64)"
                       : "32-bit, reduced spans (default)");
}

/* The span the accessors test against in the default form: the true span
 * less 3, guarded, so a start offset below it fits a whole access of at
 * most 4 bytes and psp_mem_window_at is one 32-bit compare (mem.h). A true
 * span of 3 or less reduces to 0: nothing takes the fast path, the slow
 * half answers. With PSPRECOMP_MEM_WINDOW64 the true span is kept
 * instead, for the 64-bit compare. */
static uint32_t accessor_span(uint32_t span) {
    return span > 3 ? span - 3 : 0;
}

/* A store a window may take: none while the watch is set, since
 * note_write_val must see every one, and none in a window the write observer
 * could be told about. The observer is called when a < hi && a + size > lo,
 * which no store inside the window can satisfy if it starts at or above hi
 * or ends at or below lo. That end is the TRUE span's, so the overlap test
 * runs on it here, before the reduction the windows store. */
static uint32_t store_span(uint32_t base, uint32_t span) {
    if (g_wwatch) return 0;
    if (g_write_observer && base < g_write_watch_hi &&
        (uint64_t)base + span > g_write_watch_lo)
        return 0;
    return g_window64 ? span : accessor_span(span);
}

/* Bring the windows up to date after the backing, the module image, the
 * write observer or the watch changes. The module window is the whole image,
 * as psp_mem_ptr checks it first. RAM's is all of RAM, unless the module
 * overlaps it: then only the part below the module, so that no window holds an
 * address psp_mem_ptr would give to the other backing, and the two windows
 * never overlap. */
static void update_windows(void) {
    window64_from_env();   /* once; the first call is psp_mem_init's */
    serial32_from_env();
    psp_mem_window *module = &psp_mem_module_window, *ram = &psp_mem_ram_window;
    module->window64 = ram->window64 = (uint32_t)g_window64;
    module->serial32 = ram->serial32 = (uint32_t)g_serial32;
    module->host = g_module;
    module->written = g_module_write;
    module->base = g_module_base;
    const uint32_t module_span = g_module && g_module_write ? g_module_size : 0;
    ram->host = psp_mem.ram;
    ram->written = g_ram_write;
    ram->base = PSP_RAM_BASE;
    const uint32_t ram_span = !psp_mem.ram ? 0
                   : !g_module_in_ram ? PSP_RAM_SIZE
                   : g_module_base > PSP_RAM_BASE ? g_module_base - PSP_RAM_BASE : 0;
    /* The windows hold the reduced spans (accessor_span), or the true
     * ones with PSPRECOMP_MEM_WINDOW64; the observer overlap in store_span
     * still tests the true ones above. */
    module->load_span = g_rwatch ? 0 : g_window64 ? module_span : accessor_span(module_span);
    ram->load_span = g_rwatch ? 0 : g_window64 ? ram_span : accessor_span(ram_span);
    module->store_span = store_span(module->base, module_span);
    ram->store_span = store_span(ram->base, ram_span);
}

/* A census, because "few enough to simply print" stopped being true.
 *
 * Printing the first 32 addresses answered the question while a bad access
 * meant a botched initialiser. It does not survive a run that makes 1.2
 * billion of them: the 32 lines are all cascade from one wild pointer, the
 * count is the only other number, and neither says where it came from.
 *
 * Two tables, and the second is the one that matters. Addresses tell you the
 * shape of the walk -- a stride of 68 through a vertex array reads very
 * differently from one address hit repeatedly. `$ra` tells you the call site,
 * and *it works without a TRACE build*, because unlike psp_trace_last() it is
 * just a register. In the run this was written for, `ra` was the whole
 * diagnosis: one value, 0x0002E2F8, for all 1.2 billion. */
#define BAD_ADDRS 256
#define BAD_SITES 32

typedef struct { uint32_t key; uint64_t count; uint32_t ra, fn, first; int write, width; } bad_slot;
/* One table: its slots, how many are in use, and the accesses that found no
 * slot free. */
typedef struct { bad_slot *slots; int cap, n; uint64_t lost; } bad_census;
static bad_slot   g_bad_addr_slots[BAD_ADDRS], g_bad_site_slots[BAD_SITES];
static bad_census g_bad_addr = { g_bad_addr_slots, BAD_ADDRS, 0, 0 };
static bad_census g_bad_site = { g_bad_site_slots, BAD_SITES, 0, 0 };

/* Populating the tables costs a hash probe per access, and at a billion
 * accesses that is the run's whole budget. Past this many the counter keeps
 * counting and the tables stop learning -- stated in the report, because a
 * distribution over a sample read as a census is exactly the kind of wrong
 * number this codebase keeps a list of. */
static uint64_t g_bad_sample = 1000000;

static void bad_note(bad_census *c, uint32_t key, uint32_t addr, int write, int width) {
    uint32_t h = (key * 2654435761u) % (uint32_t)c->cap;
    for (int i = 0; i < c->cap; i++) {
        bad_slot *s = &c->slots[(h + (uint32_t)i) % (uint32_t)c->cap];
        if (s->count && s->key != key) continue;
        if (!s->count) {
            s->key = key; s->first = addr; s->write = write; s->width = width;
            s->ra = psp_cpu.r[PSP_REG_RA]; s->fn = psp_trace_last();
            c->n++;
        }
        s->count++;
        return;
    }
    c->lost++;
}

static void bad_clear(bad_census *c) {
    memset(c->slots, 0, (size_t)c->cap * sizeof *c->slots);
    c->n = 0;
    c->lost = 0;
}

/* Fire once at the Nth bad access, with the faulting frame still live.
 *
 * The policy -- stop the run, trap for a debugger, do nothing -- is the
 * host's, not this layer's. mem.c is a leaf: it includes mem.h, dispatch.h
 * and cpu.h, and test_runtime links it with no scheduler behind it. Calling
 * psp_sched_stop_all from here would drag the whole HLE in to serve one
 * diagnostic. */
static uint64_t g_bad_at;
static void (*g_bad_hook)(uint64_t nth, uint32_t addr, int write, int width);

void psp_mem_set_bad_hook(uint64_t nth,
                          void (*fn)(uint64_t, uint32_t, int, int)) {
    g_bad_at = nth; g_bad_hook = fn;
}
void psp_mem_set_bad_sample(uint64_t n) { g_bad_sample = n; }

/* Bad accesses were only ever counted, which says an initialiser went wrong
 * without saying which one. The addresses are what identify it, and there are
 * few enough of them (28 in the current run) to simply print. */
static void bad_access(uint32_t addr, int write, int width) {
    /* The first one matters most: everything after it may be cascade from a
     * register that was already wrong. Dump the whole file once. */
    if (psp_mem_bad_access == 0) {
        const char *const *N = psp_reg_names;
        fprintf(stderr, "\n--- first bad access: %s%d at 0x%08X (last fn 0x%08X) ---\n",
                write ? "write" : "read", width * 8, addr, psp_trace_last());
        for (int i = 0; i < 32; i += 4)
            fprintf(stderr, "  %-3s=0x%08X  %-3s=0x%08X  %-3s=0x%08X  %-3s=0x%08X\n",
                    N[i], psp_cpu.r[i], N[i+1], psp_cpu.r[i+1],
                    N[i+2], psp_cpu.r[i+2], N[i+3], psp_cpu.r[i+3]);
        /* The registers say what the access was made from; the trace says how
         * the code got there, which is the half that identifies the caller
         * that supplied the bad pointer. Empty unless built -DPSPRECOMP_TRACE. */
        psp_trace_dump();
    }
    /* Eight, not thirty-two. When these were all the report had, more was
     * better; beside the census they are only a sample of the walk's shape,
     * and thirty-two lines of the same cascade buries the register dump
     * above them. */
    if (psp_mem_bad_access < 8)
        fprintf(stderr, "psprecomp: bad %s%d at 0x%08X (last fn 0x%08X)\n",
                write ? "write" : "read", width * 8, addr, psp_trace_last());

    if (psp_mem_bad_access < g_bad_sample) {
        bad_note(&g_bad_addr, addr, addr, write, width);
        bad_note(&g_bad_site, psp_cpu.r[PSP_REG_RA], addr, write, width);
    }

    psp_mem_bad_access++;
    /* Fires at the first, so a host can capture state that the rest of the
     * run destroys -- the HLE's zero-return ring is sixteen deep and a
     * cascade this size scrolls it away long before the summary prints -- and
     * again at whichever one the host armed, to stop or trap there. */
    if (g_bad_hook && (psp_mem_bad_access == 1 || psp_mem_bad_access == g_bad_at))
        g_bad_hook(psp_mem_bad_access, addr, write, width);
}

static int bad_cmp(const void *a, const void *b) {
    const bad_slot *x = a, *y = b;
    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

static void bad_table(FILE *out, const char *what, const bad_census *c, int top, int by_site) {
    if (!c->n) return;
    bad_slot *s = malloc((size_t)c->cap * sizeof *s);
    if (!s) return;
    memcpy(s, c->slots, (size_t)c->cap * sizeof *s);
    qsort(s, (size_t)c->cap, sizeof *s, bad_cmp);

    fprintf(out, "  %d distinct %s%s:\n", c->n, what, c->n > top ? ", top by count" : "");
    for (int i = 0; i < c->cap && i < top; i++) {
        if (!s[i].count) break;
        if (by_site)
            fprintf(out, "    ra=0x%08X  x%-12llu  (first: %s%d at 0x%08X",
                    s[i].key, (unsigned long long)s[i].count,
                    s[i].write ? "write" : "read", s[i].width * 8, s[i].first);
        else
            fprintf(out, "    0x%08X  x%-12llu  (%s%d",
                    s[i].key, (unsigned long long)s[i].count,
                    s[i].write ? "write" : "read", s[i].width * 8);
        if (s[i].fn) fprintf(out, ", fn 0x%08X", s[i].fn);
        fprintf(out, ")\n");
    }
    if (c->lost) fprintf(out, "    ... and %llu more, past the table's %d slots\n",
                         (unsigned long long)c->lost, c->cap);
    free(s);
}

void psp_mem_dump_bad(FILE *out, int top) {
    if (!psp_mem_bad_access) return;
    if (top <= 0) top = 16;
    if (psp_mem_bad_access > g_bad_sample)
        fprintf(out, "  (tables cover the first %llu of %llu accesses -- a sample, "
                     "not a census; raise PSPRECOMP_BAD_SAMPLE to widen it)\n",
                (unsigned long long)g_bad_sample,
                (unsigned long long)psp_mem_bad_access);
    bad_table(out, "call site", &g_bad_site, top, 1);
    bad_table(out, "address", &g_bad_addr, top, 0);
}

int psp_mem_init(void) {
    g_write_observer = NULL;
    g_vram_observer = NULL;
    psp_mem.ram     = (uint8_t *)calloc(1, PSP_RAM_SIZE);
    psp_mem.vram    = (uint8_t *)calloc(1, PSP_VRAM_SIZE);
    psp_mem.scratch = (uint8_t *)calloc(1, PSP_SCRATCH_SIZE);
    if (!psp_mem.ram || !psp_mem.vram || !psp_mem.scratch) {
        psp_mem_free();
        return -1;
    }
    psp_mem_bad_access = 0;
#ifdef PSPRECOMP_COUNT_MEM
    memset(psp_mem_count, 0, sizeof psp_mem_count);
#endif
    bad_clear(&g_bad_addr);
    bad_clear(&g_bad_site);
    memset(g_ram_write, 0, sizeof g_ram_write);
    memset(g_vram_write, 0, sizeof g_vram_write);
    memset(g_scratch_write, 0, sizeof g_scratch_write);
    /* A host may reuse the runtime in one process. Force any external cache
     * that survived the old allocation to revalidate against the now-pristine
     * page tables rather than taking its global-serial fast path. */
    next_stamp();
    update_windows();
    return 0;
}

void psp_mem_free(void) {
    g_write_observer = NULL;
    g_vram_observer = NULL;
    free(psp_mem.ram);
    free(psp_mem.vram);
    free(psp_mem.scratch);
    free(g_module);
    free(g_module_write);
    psp_mem.ram = psp_mem.vram = psp_mem.scratch = NULL;
    g_module = NULL;
    g_module_write = NULL;
    g_module_base = g_module_size = 0;
    g_module_in_ram = g_module_in_vram = g_module_in_scratch = 0;
    update_windows();
}

int psp_mem_map_module(uint32_t base, uint32_t size) {
    free(g_module);
    free(g_module_write);
    g_module = (uint8_t *)calloc(1, size ? size : 1);
    const size_t pages = GRANULES((size_t)size);
    g_module_write = (uint64_t *)calloc(pages ? pages : 1, sizeof(uint64_t));
    if (!g_module || !g_module_write) {
        free(g_module);
        free(g_module_write);
        g_module = NULL;
        g_module_write = NULL;
        g_module_size = 0;
        g_module_in_ram = g_module_in_vram = g_module_in_scratch = 0;
        update_windows();
        return -1;
    }
    g_module_base = base;
    g_module_size = size;
    find_module_overlaps();
    next_stamp();
    update_windows();
    return 0;
}

int psp_mem_grow_module(uint32_t end) {
    if (!g_module_size || end <= g_module_base) return -1;
    const uint32_t size = end - g_module_base;
    if (size <= g_module_size) return 0;
    uint8_t *mem = (uint8_t *)realloc(g_module, size);
    if (!mem) return -1;
    g_module = mem;
    memset(g_module + g_module_size, 0, size - g_module_size);
    const size_t had = GRANULES((size_t)g_module_size);
    const size_t pages = GRANULES((size_t)size);
    uint64_t *write = (uint64_t *)realloc(g_module_write, pages * sizeof(uint64_t));
    if (!write) {
        update_windows();   /* the image moved */
        return -1;
    }
    g_module_write = write;
    memset(g_module_write + had, 0, (pages - had) * sizeof(uint64_t));
    g_module_size = size;
    find_module_overlaps();
    next_stamp();
    update_windows();
    return 0;
}

/* Where the module image is mapped, for anything that has to snapshot guest
 * memory: this region is checked before RAM and VRAM and is not part of
 * either, so a snapshot that omits it is missing whatever the module holds --
 * for this game, its display lists. */
void psp_mem_module_region(uint32_t *base, uint32_t *size) {
    if (base) *base = g_module_base;
    if (size) *size = g_module_size;
}

uint32_t psp_mem_mapped_span(uint32_t addr) {
    const uint32_t a = addr & PSP_ADDR_MASK;
    if (g_module_size && a >= g_module_base && a - g_module_base < g_module_size)
        return g_module_size - (a - g_module_base);
    if (psp_mem.ram && a >= PSP_RAM_BASE && a - PSP_RAM_BASE < PSP_RAM_SIZE)
        return PSP_RAM_SIZE - (a - PSP_RAM_BASE);
    if (psp_mem.vram && a >= PSP_VRAM_BASE && a - PSP_VRAM_BASE < PSP_VRAM_SIZE)
        return PSP_VRAM_SIZE - (a - PSP_VRAM_BASE);
    if (psp_mem.scratch && a >= PSP_SCRATCH_BASE && a - PSP_SCRATCH_BASE < PSP_SCRATCH_SIZE)
        return PSP_SCRATCH_SIZE - (a - PSP_SCRATCH_BASE);
    return 0;
}

void *psp_mem_ptr(uint32_t addr, uint32_t size) {
    /* Collapse the three cache-behaviour mirrors onto one backing store. */
    const uint32_t a = addr & PSP_ADDR_MASK;

    /* Checked first: a module linked at 0 would otherwise fall through every
     * region test and read as unmapped. */
    if (g_module_size && a >= g_module_base && a < g_module_base + g_module_size) {
        uint32_t off = a - g_module_base;
        if (off + size > g_module_size) return NULL;
        return g_module + off;
    }

    if (a >= PSP_RAM_BASE && a < PSP_RAM_BASE + PSP_RAM_SIZE) {
        uint32_t off = a - PSP_RAM_BASE;
        if (off + size > PSP_RAM_SIZE) return NULL;   /* straddles the end */
        return psp_mem.ram + off;
    }
    if (a >= PSP_VRAM_BASE && a < PSP_VRAM_BASE + PSP_VRAM_SIZE) {
        uint32_t off = a - PSP_VRAM_BASE;
        if (off + size > PSP_VRAM_SIZE) return NULL;
        if (g_vram_observer && a < g_vram_watch_hi && a + size > g_vram_watch_lo)
            g_vram_observer(a, size);
        return psp_mem.vram + off;
    }
    if (a >= PSP_SCRATCH_BASE && a < PSP_SCRATCH_BASE + PSP_SCRATCH_SIZE) {
        uint32_t off = a - PSP_SCRATCH_BASE;
        if (off + size > PSP_SCRATCH_SIZE) return NULL;
        return psp_mem.scratch + off;
    }
    return NULL;
}

/* The accessors' slow halves, for whatever the windows do not hold.
 * Reads of unmapped memory return 0 and are counted. Silently returning 0 is
 * what hardware roughly does, but a recompiled game should never be doing it
 * in a steady state — the counter is how you notice. */
#define READ_BODY(TYPE)                              \
    void *p = psp_mem_ptr(addr, (uint32_t)sizeof(TYPE)); \
    if (!p) { bad_access(addr, 0, (int)sizeof(TYPE)); return 0; }      \
    TYPE v;                                          \
    memcpy(&v, p, sizeof v);                         \
    { uint32_t _v = 0; memcpy(&_v, &v, sizeof(TYPE) > 4 ? 4 : sizeof(TYPE)); \
      note_read_val(addr, (uint32_t)sizeof(TYPE), _v); }                        \
    return v;

MEM_NOINLINE uint8_t  psp_read8_slow (uint32_t addr) { READ_BODY(uint8_t)  }
MEM_NOINLINE uint16_t psp_read16_slow(uint32_t addr) { READ_BODY(uint16_t) }
MEM_NOINLINE uint32_t psp_read32_slow(uint32_t addr) { READ_BODY(uint32_t) }
MEM_NOINLINE float    psp_read_f32_slow(uint32_t addr) { READ_BODY(float)  }

#define WRITE_BODY(TYPE)                             \
    void *p = psp_mem_ptr(addr, (uint32_t)sizeof(TYPE)); \
    if (!p) { bad_access(addr, 1, (int)sizeof(TYPE)); return; }         \
    { uint32_t _v = 0; memcpy(&_v, &val, sizeof(TYPE) > 4 ? 4 : sizeof(TYPE)); \
      note_write_val(addr, (uint32_t)sizeof(TYPE), _v); }                       \
    memcpy(p, &val, sizeof(TYPE));                   \
    psp_mem_mark_write(addr, (uint32_t)sizeof(TYPE));

MEM_NOINLINE void psp_write8_slow (uint32_t addr, uint8_t  val) { WRITE_BODY(uint8_t)  }
MEM_NOINLINE void psp_write16_slow(uint32_t addr, uint16_t val) { WRITE_BODY(uint16_t) }
MEM_NOINLINE void psp_write32_slow(uint32_t addr, uint32_t val) { WRITE_BODY(uint32_t) }
MEM_NOINLINE void psp_write_f32_slow(uint32_t addr, float  val) { WRITE_BODY(float)    }

/* The window holding masked address `a` for a load (store 0) or a store
 * (store 1), or NULL. psp_mem_window_at (mem.h) is the same check for the
 * inline path; this file uses that one too. */

/* What psp_mem_mark_write does for a store of `size` bytes at `off` in a
 * window: one new generation on the granules it touches (at most two, as
 * size <= 256). The inline store (mem.h) runs the same helper. */
static inline void stamp(uint64_t *written, uint32_t off, uint32_t size) {
    psp_mem_stamp_write(written, off, size, &psp_mem_write_stamp, g_serial32);
}

/* PSPRECOMP_COUNT_MEM (a build option): how many loads and stores of the game and
 * the runtime go through here, by where they land. [load, store][RAM, module, slow] */
#ifdef PSPRECOMP_COUNT_MEM
#define COUNT_MEM(store, w) (psp_mem_count[store][!(w) ? 2 : (w) == &psp_mem_module_window]++)
#else
#define COUNT_MEM(store, w) ((void)0)
#endif

/* The counters as a host's periodic report (T31). `frames` is how many frames
 * passed since the previous call; the line is per frame, because a total over a
 * run says nothing about a frame's budget. The first call only takes its
 * baseline -- a window needs two ends -- so a host may call it unconditionally.
 *
 * The third column is not one region: it is whatever the windows did not hold,
 * counted where the window is chosen, before psp_mem_ptr says whether it was
 * VRAM, the scratchpad or an unmapped address. Splitting it would change the
 * array's shape, and every reader of psp_mem_count (ge.c, profile.c) indexes
 * the three columns. Without the flag this prints nothing, so a host can call
 * it in any build. */
void psp_mem_count_report(FILE *out, uint64_t frames) {
#ifdef PSPRECOMP_COUNT_MEM
    static uint64_t last[2][3];
    static int started;
    if (!out) return;
    if (!started) { memcpy(last, psp_mem_count, sizeof last); started = 1; return; }
    const uint64_t n = frames ? frames : 1;
    uint64_t d[2][3];
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < 3; i++) d[s][i] = psp_mem_count[s][i] - last[s][i];
    memcpy(last, psp_mem_count, sizeof last);
    fprintf(out, "mem: %llu loads/frame (RAM %llu, module %llu, slow %llu), "
                 "%llu stores/frame (RAM %llu, module %llu, slow %llu), over %llu frames\n",
            (unsigned long long)((d[0][0] + d[0][1] + d[0][2]) / n),
            (unsigned long long)(d[0][0] / n), (unsigned long long)(d[0][1] / n),
            (unsigned long long)(d[0][2] / n),
            (unsigned long long)((d[1][0] + d[1][1] + d[1][2]) / n),
            (unsigned long long)(d[1][0] / n), (unsigned long long)(d[1][1] / n),
            (unsigned long long)(d[1][2] / n), (unsigned long long)n);
#else
    (void)out; (void)frames;
#endif
}

/* The accessors themselves. Noinline, as the slow halves are: a game's link
 * optimizes its code together with the runtime (compile_game.py), and would
 * otherwise copy these into every load and store again. */
#define FAST_READ(TYPE, slow)                                                 \
    const uint32_t a = addr & PSP_ADDR_MASK;                                  \
    const psp_mem_window *w = psp_mem_window_at(a, (uint32_t)sizeof(TYPE), 0);  \
    COUNT_MEM(0, w);                                                          \
    if (!w) return slow(addr);                                                \
    TYPE v;                                                                   \
    memcpy(&v, w->host + (a - w->base), sizeof v);                            \
    return v;

/* The window's fields are read before the store: they are not written by it,
 * but nothing tells the compiler so. */
#define FAST_WRITE(TYPE, slow)                                                \
    const uint32_t a = addr & PSP_ADDR_MASK;                                  \
    const psp_mem_window *w = psp_mem_window_at(a, (uint32_t)sizeof(TYPE), 1);  \
    COUNT_MEM(1, w);                                                          \
    if (!w) { slow(addr, val); return; }                                      \
    const uint32_t off = a - w->base;                                         \
    uint64_t *const written = w->written;                                     \
    memcpy(w->host + off, &val, sizeof(TYPE));                                \
    stamp(written, off, (uint32_t)sizeof(TYPE));

MEM_NOINLINE uint8_t  psp_read8 (uint32_t addr) { FAST_READ(uint8_t,  psp_read8_slow)  }
MEM_NOINLINE uint16_t psp_read16(uint32_t addr) { FAST_READ(uint16_t, psp_read16_slow) }
MEM_NOINLINE uint32_t psp_read32(uint32_t addr) { FAST_READ(uint32_t, psp_read32_slow) }
MEM_NOINLINE float    psp_read_f32(uint32_t addr) { FAST_READ(float,  psp_read_f32_slow) }

MEM_NOINLINE void psp_write8 (uint32_t addr, uint8_t  val) { FAST_WRITE(uint8_t,  psp_write8_slow)  }
MEM_NOINLINE void psp_write16(uint32_t addr, uint16_t val) { FAST_WRITE(uint16_t, psp_write16_slow) }
MEM_NOINLINE void psp_write32(uint32_t addr, uint32_t val) { FAST_WRITE(uint32_t, psp_write32_slow) }
MEM_NOINLINE void psp_write_f32(uint32_t addr, float  val) { FAST_WRITE(float,    psp_write_f32_slow) }

int psp_mem_write_block(uint32_t addr, const void *src, uint32_t len) {
    void *p = psp_mem_ptr(addr, len);
    if (!p) return -1;
    memcpy(p, src, len);
    psp_mem_mark_write(addr, len);
    return 0;
}

int psp_mem_read_block(void *dst, uint32_t addr, uint32_t len) {
    void *p = psp_mem_ptr(addr, len);
    if (!p) return -1;
    memcpy(dst, p, len);
    return 0;
}
