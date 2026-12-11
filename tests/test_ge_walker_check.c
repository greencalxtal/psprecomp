/* The walker cross-check (docs/ge_walker_cpu1.md 6.2; step 11): a capture is
 * written by this test with the ordinary capture path, then replayed -- every
 * list once inline and once on the walker, from the same GE state -- and the
 * check must report no difference. With PSPRECOMP_GE_CHECK_PERTURB=1 the
 * walker leg is perturbed by one bit, and the check must report exactly one
 * list different: that is how the check is shown to fire.
 *
 * It also replays a capture from a game run:
 *   test_ge_walker_check replay FILE.gcap
 * (no game code is needed: a capture's lists run no handlers).
 *
 * Usage: test_ge_walker_check [normal|perturb] [capture-file]
 *        test_ge_walker_check replay FILE
 */
#include "psprecomp/hle.h"
#include "psprecomp/mem.h"
#include "psprecomp/render.h"
#include "psprecomp/dispatch.h"
#include "psprecomp/interrupt.h"
#include "psprecomp/sched.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIST  0x08810000u
#define VERTS 0x08820000u
#define FB    0x04000000u
#define CAP_MAGIC 0x50414347u

static unsigned failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "line %u: %s\n", __LINE__, #c); } } while (0)

static void env(const char *key, const char *value) {
#ifdef _WIN32
    _putenv_s(key, value);
#else
    setenv(key, value, 1);
#endif
}

static uint32_t call(uint32_t nid, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    psp_cpu.r[PSP_REG_A0] = a; psp_cpu.r[PSP_REG_A1] = b;
    psp_cpu.r[PSP_REG_A2] = c; psp_cpu.r[PSP_REG_A3] = d;
    psp_hle_call(nid);
    return psp_cpu.r[PSP_REG_V0];
}

/* The drain parks a walker and leaves the hold to the caller (W5). */
static void drain(void) { if (psp_ge_drain_all()) psp_ge_unhold(); }

static unsigned words;
static void cmd(uint32_t word) { psp_write32(LIST + 4 * words++, word); }
static void vertex(unsigned i, unsigned x, unsigned y, uint32_t colour) {
    uint32_t a = VERTS + i * 12;
    psp_write32(a, colour);
    psp_write16(a + 4, x); psp_write16(a + 6, y); psp_write16(a + 8, 0);
}
/* A list that changes registers, draws three sprites and finishes: enough of
 * a frame that a replay has state to carry from one list to the next. */
static void build_list(void) {
    words = 0;
    cmd(0x10080000);                         /* BASE */
    cmd(0x9c000000); cmd(0x9d0401e0);        /* FB, stride 480 */
    cmd(0xd2000003);                         /* 8888 */
    cmd(0x1280011c);                         /* 2D colour + position */
    cmd(0x01820000);                         /* VADDR */
    cmd(0x3a000000); cmd(0x3b3f8000);        /* world[0] = 1.0 */
    cmd(0x04060002);                         /* red sprite */
    cmd(0x04060002);                         /* green sprite */
    cmd(0x04060002);                         /* blue sprite */
    cmd(0x0f000000); cmd(0x0c000000);         /* FINISH, END */
}

static int write_capture(const char *path) {
    env("PSPRECOMP_GE_CAPTURE", path);
    env("PSPRECOMP_GE_CAPTURE_FRAME", "1");
    env("PSPRECOMP_GE_CAPTURE_MINCMDS", "3");
    env("PSPRECOMP_GE_CAPTURE_MINMEAN", "0");
    env("PSPRECOMP_GE_CAPTURE_POLLS", "");
    for (unsigned i = 0; i < 3; i++)
        vertex(2 * i, 4 * i, 0, 0xff000000u | (0xffu << (8 * i)));
    vertex(5, 3, 3, 0xffffffffu);
    drain();                                 /* arm the frame */
    build_list();
    CHECK(call(0xab49e76a, LIST, 0, (uint32_t)-1, 0) < 0x80000000u);
    drain();                                 /* write the captured frame */
    return 0;
}

/* One captured list: where its words start, how far the CPU had released
 * them, and the BASE they are relative to (ge.c's ge_cap_list). */
typedef struct { uint32_t list, stall, base; } cap_list;

/* Put a capture's memory and GE state back, then replay its lists in order.
 * The memory regions are the ones the map has (the header names them), and
 * the module image is restored through the module mapping the header names
 * -- in the game it holds the display lists. */
static int replay_capture(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); return -1; }
    uint32_t h[10];
    int bad = fread(h, sizeof h, 1, f) != 1 || h[0] != CAP_MAGIC || h[1] != 2;
    if (!bad && h[2] != psp_ge_state_size()) {
        fprintf(stderr, "capture state is %u bytes, this build's %zu\n", h[2], psp_ge_state_size());
        bad = 1;
    }
    if (!bad && (h[4] != PSP_RAM_BASE || h[5] != PSP_RAM_SIZE || h[6] != PSP_VRAM_BASE || h[7] != PSP_VRAM_SIZE)) {
        fprintf(stderr, "capture memory is not this build's map\n");
        bad = 1;
    }
    uint8_t *state = bad ? NULL : malloc(h[2]);
    cap_list *lists = bad ? NULL : calloc(h[3] ? h[3] : 1, sizeof *lists);
    if (!bad && (!state || !lists)) bad = 1;
    if (!bad) bad = fread(state, h[2], 1, f) != 1
                 || fread(lists, sizeof *lists, h[3], f) != h[3]
                 || fread(psp_mem.ram, PSP_RAM_SIZE, 1, f) != 1
                 || fread(psp_mem.vram, PSP_VRAM_SIZE, 1, f) != 1;
    if (!bad && h[9]) {
        if (psp_mem_map_module(h[8], h[9]) != 0) bad = 1;
        void *m = bad ? NULL : psp_mem_ptr(h[8], h[9]);
        if (!m || fread(m, h[9], 1, f) != 1) bad = 1;
    }
    fclose(f);
    if (bad) { free(state); free(lists); return -1; }
    psp_mem_mark_write(PSP_RAM_BASE, PSP_RAM_SIZE);
    psp_mem_mark_write(PSP_VRAM_BASE, PSP_VRAM_SIZE);
    psp_ge_state_load(state);
    psp_ge_sync_backend();
    for (uint32_t i = 0; i < h[3]; i++)
        psp_ge_replay_list(lists[i].list, lists[i].stall, lists[i].base);
    const uint64_t n = psp_ge_check_walker(NULL);
    (void)n;
    free(state);
    free(lists);
    return 0;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "normal";
    const char *path = argc > 2 ? argv[2] : NULL;
    const int replay = !strcmp(mode, "replay");
    const char *pe = getenv("PSPRECOMP_GE_CHECK_PERTURB");
    const int perturb = !strcmp(mode, "perturb") || (pe && *pe && *pe != '0');
    char temp[512];
    if (!replay && !path) {
        snprintf(temp, sizeof temp, "walker-check-%s.gcap", mode);
        path = temp;
    }
    /* Before psp_ge_init: ge_check caches the switch on its first look, and
     * the perturb switch only matters once the check runs. */
    env("PSPRECOMP_GE_CHECK", "1");
    if (perturb) env("PSPRECOMP_GE_CHECK_PERTURB", "1");

    if (psp_mem_init()) return 2;
    psp_hle_init(); psp_cpu_reset(); psp_sched_set_threading(0);
    psp_interrupt_reset();
    psp_cpu.r[PSP_REG_SP] = 0x09fff000;
    CHECK(psp_render_select("software") == 0);
    CHECK(psp_interrupt_set_module(0x08800000, 0x08900000, 0) == 0);
    psp_ge_init();

    uint64_t expect_bad = 0;
    if (!replay) CHECK(write_capture(path) == 0);
    expect_bad = perturb;
    psp_ge_reset();
    CHECK(psp_ge_walker_start() == 0 && psp_ge_walker_running());
    CHECK(replay_capture(path) == 0);
    uint64_t bad = 0;
    const uint64_t n = psp_ge_check_walker(&bad);
    printf("GE walker check: %llu list(s) compared, %llu different\n",
           (unsigned long long)n, (unsigned long long)bad);
    CHECK(n > 0);
    CHECK(bad == expect_bad);
    /* With no walker there is nothing to compare against: the check stands
     * aside and every list runs once, as the replay ran before it existed. */
    psp_ge_walker_stop();
    CHECK(replay_capture(path) == 0);
    CHECK(psp_ge_check_walker(&bad) == n && bad == expect_bad);
    psp_ge_walker_stop();
    if (!replay) remove(path);
    psp_mem_free();
    printf("GE walker check %s: %u failure(s)\n", mode, failures);
    return failures ? 1 : 0;
}
