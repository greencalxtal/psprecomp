/* psprecomp — PSP memory map.
 *
 * The Allegrex has no TLB. Addresses are decoded by their top bits into a
 * handful of fixed regions, which makes the recompiled memory path cheap:
 * mask off the segment bits, index a flat host allocation.
 *
 *   0x00010000-0x00013FFF   scratchpad  (16 KB, fast on-chip)
 *   0x04000000-0x041FFFFF   VRAM        (2 MB)
 *   0x08000000-0x09FFFFFF   main RAM    (32 MB on PSP-2000+, 24 MB usable
 *                                        on PSP-1000 where it ends at 0x09FFFFFF
 *                                        but only 0x087FFFFF is user memory)
 *
 * Each region is mirrored at three segment bases, which differ only in cache
 * behaviour — irrelevant to us, so we fold them together:
 *   0x0.......  kernel, cached
 *   0x4.......  uncached mirror
 *   0x8.......  kernel-only, cached
 * We mask with PSP_ADDR_MASK to collapse all three onto one backing store.
 */
#ifndef PSPRECOMP_MEM_H
#define PSPRECOMP_MEM_H

#include <stdint.h>
#include <stdio.h>      /* psp_mem_dump_bad reports to a caller's stream */
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSP_ADDR_MASK       0x3FFFFFFFu  /* collapse the cache-mirror segments */

#define PSP_SCRATCH_BASE    0x00010000u
#define PSP_SCRATCH_SIZE    0x00004000u  /* 16 KB */
#define PSP_VRAM_BASE       0x04000000u
#define PSP_VRAM_SIZE       0x00200000u  /* 2 MB */
#define PSP_RAM_BASE        0x08000000u
#define PSP_RAM_SIZE        0x02000000u  /* 32 MB */

typedef struct {
    uint8_t *ram;        /* PSP_RAM_SIZE bytes */
    uint8_t *vram;       /* PSP_VRAM_SIZE bytes */
    uint8_t *scratch;    /* PSP_SCRATCH_SIZE bytes */
} psp_memory;

extern psp_memory psp_mem;

int  psp_mem_init(void);
void psp_mem_free(void);

/* Map the loaded module's image.
 *
 * A relocatable PRX links at address 0, and the recompiled C has those
 * addresses baked in as literals — `lui $v1, 0x9` becomes `0x00090000`. So the
 * module's own code and data live *outside* the console's RAM window
 * (0x08000000+) and need their own mapping at wherever the module was linked.
 * A statically linked module already sits inside RAM and needs none of this.
 *
 * Call once, before loading segments. Returns 0 on success. */
int psp_mem_map_module(uint32_t base, uint32_t size);

/* Extend the module window, keeping what it holds, to end at `end`: room for
 * the modules the game loads later, beside the executable (docs/MODULES.md).
 * Only before anything holds a pointer into the window. 0, or -1. */
int psp_mem_grow_module(uint32_t end);

/* Where that mapping currently is, for callers that snapshot guest memory.
 * Reports 0 size when the module lives inside the RAM window and needs no
 * mapping of its own. */
void psp_mem_module_region(uint32_t *base, uint32_t *size);

/* Resolve a guest address to a host pointer, or NULL if unmapped.
 * `size` is the access width; a read straddling the end of a region is
 * rejected rather than silently truncated. */
void *psp_mem_ptr(uint32_t addr, uint32_t size);
/* Bytes remaining in the backing region containing addr, or zero if unmapped.
 * Metadata only: no memory read, access observer, or bad-access notification.
 * Host bulk uploads may use this to exclude unbacked padding. */
uint32_t psp_mem_mapped_span(uint32_t addr);

/* Guest-memory write generations, for caches whose contents depend on bytes
 * behind psp_mem_ptr(). Every psp_write* and psp_mem_write_block call marks its
 * destination automatically. A caller that writes through a raw pointer from
 * psp_mem_ptr() must call psp_mem_mark_write() after the write.
 *
 * The global serial changes after every tracked write. A range generation is
 * the newest write touching any 256-byte granule in that range; it may change
 * for a nearby write in the same granule, which causes a harmless conservative
 * cache miss rather than stale data. A range that crosses a region's end or
 * runs into the module image is split by backing, as psp_mem_ptr maps it, and
 * its unmapped parts are skipped; a wholly unmapped range returns zero and
 * marking one does nothing.
 *
 * Both are safe to call from another thread than the one writing (the GE
 * walker does): the serial is read atomically and never tears, and a
 * generation may lag a concurrent write -- what that means per reader is in
 * mem.c's write-generations comment.
 *
 * With PSPRECOMP_MEM_SERIAL32=1 (mem.c reads it once, at startup, and prints
 * which form was taken) the serial itself is 32-bit and the values these
 * functions return are widened per read -- same change-since-snapshot
 * answers, and before the first wrap (epoch 0) the very same numbers as the
 * 64-bit form. Unset, everything above is the 64-bit form, unchanged. */
uint64_t psp_mem_write_serial(void);
uint64_t psp_mem_range_generation(uint32_t addr, uint32_t size);
void     psp_mem_mark_write(uint32_t addr, uint32_t size);

/* Optional serialized write observer for GPU/guest framebuffer coherence.
 * Receives normalized addresses after a tracked write. Must not write memory
 * or call a GPU API. Passing NULL removes it; reset/free also remove it. */
void psp_mem_set_write_observer(void (*observer)(uint32_t addr, uint32_t size));
/* Narrow the write observer to writes overlapping [lo, hi): a backend that
 * only cares about its render targets need not be called for every store the
 * recompiled code makes. Setting an observer resets the range to everything. */
void psp_mem_set_write_observer_range(uint32_t lo, uint32_t hi);

/* Optional VRAM access observer, called before a pointer into VRAM is handed
 * out -- to a guest load or store, a block copy, an instrument, the texture
 * decoder, anything -- while the address range it is told about overlaps
 * [lo, hi). A GPU backend that has left pixels in flight uses it to land them
 * in guest memory before the guest can see or overwrite the bytes; unlike the
 * write observer it may write memory and call the GPU. The range is the
 * only cost on the common path: nothing is called for an access outside it.
 * The observer's own accesses through psp_mem_ptr re-enter it, so it must
 * retire what it is about to land before writing. Passing NULL removes it;
 * reset/free also remove it. */
void psp_mem_set_vram_access_observer(void (*observer)(uint32_t addr, uint32_t size),
                                      uint32_t lo, uint32_t hi);

/* The PSP is little-endian and so is every host we target, so these are plain
 * loads once the address is resolved. Unmapped accesses return 0 / are dropped
 * and bump psp_mem_bad_access — a recompiled game that starts faulting here is
 * telling you the analysis missed something, so it is counted, not ignored. */
extern uint64_t psp_mem_bad_access;

/* A census of the bad accesses, printed at the end of a run.
 *
 * The count alone stopped being an answer once a run could make more than a
 * billion of them: they are all cascade from one wild pointer, and what
 * identifies that pointer is the call site. `$ra` gives it without a TRACE
 * build, because it is a register rather than an instrumented trace. `top`
 * bounds the printed rows; <= 0 means 16. */
void psp_mem_dump_bad(FILE *out, int top);

/* Stop learning after `n` accesses. The counter keeps counting; only the
 * tables stop, so the cost of the census is bounded on a run that faults in a
 * tight loop. Reported when it bites, because a sample read as a census is
 * how you get a confident wrong number. */
void psp_mem_set_bad_sample(uint64_t n);

/* Called at the *first* bad access, and again at the `nth`, with the faulting
 * frame still live. The first is for capturing state the rest of the run
 * destroys; the nth is where a host stops or traps.
 *
 * A hook rather than acting here: the policy belongs to the host, and this
 * file is a leaf -- it includes mem.h, dispatch.h and cpu.h, and the runtime
 * test links it with no scheduler behind it. Pass nth 0 and NULL to disarm. */
void psp_mem_set_bad_hook(uint64_t nth,
                          void (*fn)(uint64_t nth, uint32_t addr,
                                     int write, int width));

void psp_mem_watch_write(uint32_t addr);
/* As above, but only report writes of this exact value. */
void psp_mem_watch_write_value(uint32_t addr, uint32_t val);
int psp_mem_watch_hits(void);
/* The read twin (C3, 13 December 2026): report loads of one address the same
 * way. Shares the arm/budget machinery below; while set, every load takes the
 * slow path so no read escapes, exactly as a write watch does for stores. */
void psp_mem_watch_read(uint32_t addr);
int psp_mem_watch_read_hits(void);
/* Hold or release the watch's report budget. Armed by default; the sceCtrl HLE
 * disarms it at init when PSPRECOMP_WATCHMEM_FROM names a poll and re-arms it
 * there, so a word rewritten every frame from mission start does not spend all
 * 32 reports before the write in question. */
void psp_mem_watch_arm(int armed);

/* The accessors' counters, in a build that counts them (PSPRECOMP_COUNT_MEM):
 * one line per `frames` frames -- loads and stores, split by where they landed
 * (main RAM, the module image, everything else) -- because a total over a run
 * says nothing about a frame's budget. The first call only takes a baseline.
 * Without the flag nothing is printed, so a host may call it in any build. */
void psp_mem_count_report(FILE *out, uint64_t frames);

/* Guest loads and stores. Nearly every one lands in main RAM or in the module
 * image, and there it needs nothing but an offset and, for a store, a new
 * write generation: mem.c answers those first, from a two-window map it keeps
 * current, and hands everything else to the *_slow halves below. They are out
 * of line on purpose. Made inline, every one of WipEout's ~190,000 loads and
 * stores carried both window checks and the generation stamp: the game's code
 * doubled, its preparation took twice as long, and it ran no faster
 * (docs/RENDERER.md). */
uint8_t  psp_read8 (uint32_t addr);
uint16_t psp_read16(uint32_t addr);
uint32_t psp_read32(uint32_t addr);
float    psp_read_f32(uint32_t addr);

void psp_write8 (uint32_t addr, uint8_t  val);
void psp_write16(uint32_t addr, uint16_t val);
void psp_write32(uint32_t addr, uint32_t val);
void psp_write_f32(uint32_t addr, float val);

/* The halves for whatever the map does not hold: any address, the observers,
 * the write watch, and the bad-access count. Call psp_read* and psp_write*
 * instead; these are public so the runtime test can compare the two. */
uint8_t  psp_read8_slow (uint32_t addr);
uint16_t psp_read16_slow(uint32_t addr);
uint32_t psp_read32_slow(uint32_t addr);
float    psp_read_f32_slow(uint32_t addr);

void psp_write8_slow (uint32_t addr, uint8_t  val);
void psp_write16_slow(uint32_t addr, uint16_t val);
void psp_write32_slow(uint32_t addr, uint32_t val);
void psp_write_f32_slow(uint32_t addr, float val);

/* ---- the accessors' fast path, inline (a build option) -------------------
 *
 * With psp_mem_inline fixed by the build (-Dpsp_mem_inline=1), psp_read* and
 * psp_write* above become static inline wrappers: the common case -- a load or
 * store inside the RAM or the module window -- is answered in the caller, and
 * everything else calls the same out-of-line slow half the function would.
 *
 * Off by default, and it stays off on PC unless a build asks for it: there,
 * inlining every accessor doubled WipEout's game code and won nothing (the
 * note above). The A9 is a different CPU, so the pair in src/vita/bench.c
 * measures it on the console. PSPRECOMP_MEM_AB adds a runtime switch for a
 * one-run A/B, since a build-time choice otherwise needs two runs.
 *
 * The state the wrappers read is mem.c's window map, exposed here because
 * that is where the fast path now lives. It is not API: nothing outside
 * mem.c and these wrappers may touch it -- except a host that hands it to
 * another module, which is why the declarations below are not behind the
 * inline flag: on the Vita the phases inline the accessors too, and read the
 * main program's state through pointers given at load (src/vita/stage_start.c).
 */
#ifndef psp_mem_inline
#define psp_mem_inline 0        /* a build may fix it with -Dpsp_mem_inline=1 */
#endif

/* The two windows mem.c's accessors answer from, and the write serial their
 * stores stamp. In the header because an inline store must do exactly what
 * the out-of-line one did, and the two are kept together. */
typedef struct {
    uint8_t  *host;         /* the backing byte of guest address `base` */
    uint64_t *written;      /* write generations, granule 0 at `base` */
    uint32_t  base;         /* masked guest address */
    /* The accessor spans. In the default form they are already reduced:
     * the true span less 3, or 0 when the true span is <= 3 (mem.c's
     * update_windows). A start offset below the span therefore fits a
     * whole access of at most 4 bytes -- every accessor access is that
     * wide, psp_read64/write64 included, as two 32-bit ones -- and a start
     * in the last 3 bytes misses both spans and goes to the slow half,
     * which answers it correctly. With window64 set they are the true
     * spans instead, and psp_mem_window_at tests offset + size <= span in
     * 64 bits, as before S2 step 3.0 (see window64 below). */
    uint32_t  load_span;    /* span a load may start in; 0 for none */
    uint32_t  store_span;   /* the same for a store */
    /* Which test psp_mem_window_at runs. Latched into both windows by
     * mem.c's update_windows from PSPRECOMP_MEM_WINDOW64, read once there:
     * 0 (the default) is the reduced-span 32-bit compare above, 1 is the
     * pre-S2-step-3.0 true-span 64-bit compare. It lives in the windows,
     * not in a separate switch variable, because a Vita phase inlines the
     * accessors and reads these windows through the pointers pw_api hands
     * it (src/vita/stage_start.c); it cannot import another data symbol
     * without new pw_api plumbing, but the windows it already reads carry
     * the choice. T46: both forms in one binary, paired in one run. */
    uint32_t  window64;
    /* Which write serial the stamps take. Latched into both windows by
     * mem.c's update_windows from PSPRECOMP_MEM_SERIAL32, read once there:
     * 0 (the default) stamps the 64-bit atomic serial, generations stored
     * whole; 1 stamps a 32-bit atomic serial (the low word of
     * psp_mem_write_stamp, epoch in its high word) and stores only its low
     * 32 bits in the granule table, widened back to 64 bits per read in
     * mem.c. It lives in the windows for the same reason window64 does: a
     * Vita phase inlines the accessors and reads the windows through
     * pw_api's pointers, and psp_mem_stamp_write needs the choice per
     * store. The correctness argument and its residual wrap risks are in
     * mem.c's write-generations comment. */
    uint32_t  serial32;
} psp_mem_window;

extern psp_mem_window psp_mem_ram_window, psp_mem_module_window;
/* Only through __atomic_*: two threads touch it (mem.c's block comment). */
extern uint64_t psp_mem_write_stamp;
/* The inline accessors' A/B gate (PSPRECOMP_MEM_AB builds): 1 runs the inline
 * fast path. Defined in every build; nothing reads it without the gate. */
extern int psp_mem_inline_ab;

#if psp_mem_inline || defined(PSPRECOMP_MEM_IMPL)

/* One new generation on the granules a store of `size` bytes at `off` touches
 * (at most two, as size <= 256). mem.c's stamp() is this function: the inline
 * store cannot drift from the out-of-line one. The serial is added to
 * atomically because the GE walker on CPU1 reads it from another thread of the
 * 32-bit A9, where a plain read-modify-write could lose an update (mem.c's
 * write-generations comment is the whole story).
 *
 * serial32 (PSPRECOMP_MEM_SERIAL32, latched into the window by mem.c) takes
 * the 32-bit form instead: one 32-bit atomic add on the serial's low word --
 * a 64-bit add on the A9 is an LDREXD/STREXD loop, and the bench prices the
 * 64-bit form at most of a store's extra cost over a load -- with the high
 * word as an epoch, bumped by the writer whose add wraps the low word. The
 * granule stores the low 32 bits only (zero-extended here); mem.c widens it
 * back per read against the current epoch. Every host targeted is
 * little-endian (see the accessors below), so the low word is the first
 * uint32_t of the uint64_t serial and the epoch the second. The readers'
 * side of the argument -- every comparison of a generation is a
 * change-since-a-stored-snapshot test, which widening preserves -- is in
 * mem.c's write-generations comment. Default (serial32 0): the 64-bit add
 * above, unchanged. */
static inline void psp_mem_stamp_write(uint64_t *written, uint32_t off, uint32_t size,
                                       uint64_t *serial, int serial32) {
    uint64_t generation;
    if (serial32) {
        uint32_t *const lo = (uint32_t *)(void *)serial;
        uint32_t g = __atomic_add_fetch(lo, 1, __ATOMIC_RELAXED);
        /* zero is the pristine-memory generation; wrapping the low word is
         * also the epoch's cue to advance, by the writer who wrapped it. */
        if (!g) {
            __atomic_add_fetch(lo + 1, 1, __ATOMIC_RELAXED);
            g = __atomic_add_fetch(lo, 1, __ATOMIC_RELAXED);
        }
        generation = g;
    } else {
        generation = __atomic_add_fetch(serial, 1, __ATOMIC_RELAXED);
        /* zero is the pristine-memory generation */
        if (!generation) generation = __atomic_add_fetch(serial, 1, __ATOMIC_RELAXED);
    }
    /* One store: an access under 256 bytes lands in one granule unless it
     * straddles the boundary, and the readers take the newest of a range. */
    const uint32_t first = off >> 8, last = (off + size - 1u) >> 8;
    written[first] = generation;
    if (last != first) written[last] = generation;
}

/* The window holding all `size` bytes at masked address `a` for a load
 * (store 0) or a store (store 1), or NULL. RAM is checked first: it holds
 * the stacks. mem.c answers from it and so does the inline path.
 *
 * Default (window64 0): the spans are pre-reduced by 3 (see
 * psp_mem_window), so the two-sided test is the one 32-bit unsigned
 * compare `a - base < span`, no 64-bit arithmetic and no per-access add,
 * and `size` is not consulted -- every accessor access is at most 4
 * bytes, which the reduction already accounts for. An access starting in
 * a window's last 3 bytes misses here and the slow half answers it.
 *
 * PSPRECOMP_MEM_WINDOW64=1 (window64 1, a T46 A/B switch latched by
 * mem.c): the pre-S2-step-3.0 form -- true spans and the 64-bit,
 * size-aware `(uint64_t)(a - base) + size <= span`. Both forms classify
 * every in-window access the same way except in a window's last 3 bytes;
 * the slow half answers those either way. */
static inline const psp_mem_window *psp_mem_window_at(uint32_t a, uint32_t size, int store) {
    const psp_mem_window *w = &psp_mem_ram_window;
    if (w->window64 ? (uint64_t)(a - w->base) + size <= (store ? w->store_span : w->load_span)
                    : a - w->base < (store ? w->store_span : w->load_span)) return w;
    w = &psp_mem_module_window;
    if (w->window64 ? (uint64_t)(a - w->base) + size <= (store ? w->store_span : w->load_span)
                    : a - w->base < (store ? w->store_span : w->load_span)) return w;
    return NULL;
}
#endif

#if psp_mem_inline && !defined(PSPRECOMP_MEM_IMPL)

#ifdef PSPRECOMP_MEM_AB
/* A runtime A/B: 1 runs the inline fast path, 0 the out-of-line function.
 * Only a build that asks for it pays the branch; see PW_MEM_AB in the Vita host,
 * and psp_mem_inline_ab's declaration above. */
#endif

#ifdef PSPRECOMP_COUNT_MEM
extern uint64_t psp_mem_count[2][3];
#define PSP_MEM_COUNT(store, w) (psp_mem_count[store][!(w) ? 2 : (w) == &psp_mem_module_window]++)
#else
#define PSP_MEM_COUNT(store, w) ((void)0)
#endif

#ifdef PSPRECOMP_MEM_AB
#define PSP_MEM_AB_READ(fn, addr)       do { if (!psp_mem_inline_ab) return fn(addr); } while (0)
#define PSP_MEM_AB_WRITE(fn, addr, val) do { if (!psp_mem_inline_ab) { fn(addr, val); return; } } while (0)
#else
#define PSP_MEM_AB_READ(fn, addr)       ((void)0)
#define PSP_MEM_AB_WRITE(fn, addr, val) ((void)0)
#endif

/* mem.c's FAST_READ and FAST_WRITE, with the call on the slow path only.
 * fn is the out-of-line name, which no macro has rewritten yet. */
#define PSP_MEM_INLINE_READ(TYPE, fn, slow)                                        \
    static inline TYPE fn##_inline(uint32_t addr) {                                \
        PSP_MEM_AB_READ(fn, addr);                                                 \
        const uint32_t a = addr & PSP_ADDR_MASK;                                    \
        const psp_mem_window *w = psp_mem_window_at(a, (uint32_t)sizeof(TYPE), 0);  \
        PSP_MEM_COUNT(0, w);                                                       \
        if (!w) return slow(addr);                                                  \
        TYPE v;                                                                    \
        memcpy(&v, w->host + (a - w->base), sizeof v);                              \
        return v;                                                                  \
    }
#define PSP_MEM_INLINE_WRITE(TYPE, fn, slow)                                       \
    static inline void fn##_inline(uint32_t addr, TYPE val) {                      \
        PSP_MEM_AB_WRITE(fn, addr, val);                                            \
        const uint32_t a = addr & PSP_ADDR_MASK;                                    \
        const psp_mem_window *w = psp_mem_window_at(a, (uint32_t)sizeof(TYPE), 1);  \
        PSP_MEM_COUNT(1, w);                                                       \
        if (!w) { slow(addr, val); return; }                                        \
        const uint32_t off = a - w->base;                                           \
        uint64_t *const written = w->written;                                       \
        memcpy(w->host + off, &val, sizeof(TYPE));                                  \
        psp_mem_stamp_write(written, off, (uint32_t)sizeof(TYPE), &psp_mem_write_stamp, (int)w->serial32); \
    }

PSP_MEM_INLINE_READ(uint8_t,  psp_read8,  psp_read8_slow)
PSP_MEM_INLINE_READ(uint16_t, psp_read16, psp_read16_slow)
PSP_MEM_INLINE_READ(uint32_t, psp_read32, psp_read32_slow)
PSP_MEM_INLINE_READ(float,    psp_read_f32, psp_read_f32_slow)

PSP_MEM_INLINE_WRITE(uint8_t,  psp_write8,  psp_write8_slow)
PSP_MEM_INLINE_WRITE(uint16_t, psp_write16, psp_write16_slow)
PSP_MEM_INLINE_WRITE(uint32_t, psp_write32, psp_write32_slow)
PSP_MEM_INLINE_WRITE(float,    psp_write_f32, psp_write_f32_slow)

#undef PSP_MEM_INLINE_READ
#undef PSP_MEM_INLINE_WRITE
#undef PSP_MEM_AB_READ
#undef PSP_MEM_AB_WRITE
#undef PSP_MEM_COUNT

/* Everything below sees the inline form. The out-of-line functions keep their
 * names for the A/B arm and for anything that takes their address. */
#define psp_read8(addr)        psp_read8_inline(addr)
#define psp_read16(addr)       psp_read16_inline(addr)
#define psp_read32(addr)       psp_read32_inline(addr)
#define psp_read_f32(addr)     psp_read_f32_inline(addr)
#define psp_write8(addr, val)  psp_write8_inline(addr, val)
#define psp_write16(addr, val) psp_write16_inline(addr, val)
#define psp_write32(addr, val) psp_write32_inline(addr, val)
#define psp_write_f32(addr, val) psp_write_f32_inline(addr, val)

#endif /* psp_mem_inline */

/* A 64-bit value as the guest keeps one: two words, the low word first. */
static inline uint64_t psp_read64(uint32_t addr) {
    return (uint64_t)psp_read32(addr) | ((uint64_t)psp_read32(addr + 4) << 32);
}
static inline void psp_write64(uint32_t addr, uint64_t val) {
    psp_write32(addr, (uint32_t)val);
    psp_write32(addr + 4, (uint32_t)(val >> 32));
}

/* Bulk copy into guest memory — used by the loader to place PRX segments. */
int psp_mem_write_block(uint32_t addr, const void *src, uint32_t len);
int psp_mem_read_block(void *dst, uint32_t addr, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* PSPRECOMP_MEM_H */
