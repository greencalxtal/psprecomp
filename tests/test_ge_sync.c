/* Original synthetic regression for the interior SIGNAL 08 / END / FINISH /
 * END sequence emitted by T3B's own command writer at 003FC590. The game
 * appends more passes after it. No game assets or external emulator code. */
#include "psprecomp/hle.h"
#include "psprecomp/render.h"
#include "psprecomp/dispatch.h"
#include "psprecomp/interrupt.h"
#include "psprecomp/sched.h"
#include "psprecomp/os.h"
#include "psprecomp/clock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIST 0x08810000u
#define VERTS 0x08820000u
#define CALLBACK 0x08830000u
#define HANDLER 0x08840000u
#define SIGNAL_HANDLER 0x08840010u
#define SIGNAL_REWRITE 0x08840020u
#define FB 0x04000000u
static unsigned failures, words, finish_calls, signal_calls, cases;
static unsigned final_finish;
#define CHECK(c) do { if (!(c)) { failures++; \
    fprintf(stderr, "line %u: %s\n", __LINE__, #c); } } while (0)

static uint32_t call(uint32_t nid, uint32_t a, uint32_t b, uint32_t c) {
    psp_cpu.r[PSP_REG_A0] = a; psp_cpu.r[PSP_REG_A1] = b;
    psp_cpu.r[PSP_REG_A2] = c; psp_cpu.r[PSP_REG_A3] = 0;
    psp_hle_call(nid);
    return psp_cpu.r[PSP_REG_V0];
}
static void cmd(uint32_t word) { psp_write32(LIST + 4 * words++, word); }
static uint32_t pixel(unsigned x) { return psp_read32(FB + (480 + x) * 4) & 0xffffffu; }
static void finish(void) {
    finish_calls++;
    CHECK(psp_arg(0) == 0x77);
    CHECK(pixel(1) == 0xff && pixel(5) == 0xff00 && pixel(9) == 0xff0000);
}
static void signal_handler(void) { signal_calls++; }
/* What each case left behind -- commands run, pixels drawn, the frame, the
 * guest clock, and a value of the case's own -- for the walker's leg to be
 * compared with the inline one (leg 0). */
enum { MAX_RECORDS = 64 };
struct case_record { uint64_t commands, pixels, frame, clock, value; };
static uint64_t case_value, case_t0;
static struct case_record record[2][MAX_RECORDS];
static unsigned records[2], leg;
static uint64_t frame_hash(void) {
    const uint8_t *p = psp_mem_ptr(FB, 480 * 272 * 4);
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 480 * 272 * 4; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}
static void done_case(void) {
    cases++;
    if (records[leg] < MAX_RECORDS)
        record[leg][records[leg]++] = (struct case_record){ psp_ge_command_count(), psp_ge_pixels(), frame_hash(),
                                                            psp_clock_peek() - case_t0, case_value };
    case_value = 0;
    case_t0 = psp_clock_peek();
}
static void vertex(unsigned i, unsigned x, unsigned y, uint32_t color) {
    uint32_t a = VERTS + i * 12;
    psp_write32(a, color);
    psp_write16(a + 4, x); psp_write16(a + 6, y); psp_write16(a + 8, 0);
}
static void barrier(void) {
    cmd(0x0e080000); cmd(0x0c000000); cmd(0x0f000000); cmd(0x0c000000);
}
/* The gate: another thread gets in between two commands of a walk, and a hold
 * keeps the walk from going on. The list jumps to itself, so the walk lasts
 * its whole budget of commands. */
static void walk_loop(void *arg) { (void)arg; psp_ge_replay_list(LIST, 0, 0); }
static void gate(void) {
    psp_ge_reset();
    psp_write32(LIST, 0x10080000);                      /* BASE */
    psp_write32(LIST + 4, 0x08000000 | ((LIST + 4) & 0xffffff));  /* JUMP here */
    psp_os_thread walker;
    CHECK(psp_os_thread_start(&walker, walk_loop, NULL, 1u << 20) == 0);
    while (!psp_ge_command_count()) psp_os_sleep_until_ns(psp_os_mono_ns() + 10000);
    psp_ge_hold();
    const uint64_t held = psp_ge_command_count();
    psp_os_sleep_until_ns(psp_os_mono_ns() + 20000000);
    CHECK(held < 1u << 22);                /* let in before the walk ended */
    CHECK(psp_ge_command_count() == held); /* and nothing ran while held */
    psp_ge_unhold();
    psp_os_thread_join(&walker);
    CHECK(psp_ge_command_count() == 1u << 22);
}
static void setup(void) {
    psp_ge_reset();
    memset(psp_mem_ptr(FB, 480 * 272 * 4), 0, 480 * 272 * 4);
    words = finish_calls = signal_calls = 0;
    for (unsigned i = 0; i < 4; i++) {
        uint32_t color = 0xff000000u | (i < 3 ? 0xffu << (8 * i) : 0xffffffu);
        vertex(2 * i, 4 * i, 0, color);
        vertex(2 * i + 1, 4 * i + 3, 3, color);
    }
    cmd(0x10080000);                         /* BASE */
    cmd(0x9c000000); cmd(0x9d0401e0);        /* FB, stride 480 */
    cmd(0xd2000003);                         /* 8888 */
    cmd(0x1280011c);                         /* 2D color + position */
    cmd(0x01820000);                         /* VADDR */
    cmd(0x04060002);                         /* red rectangle */
    barrier();
    cmd(0x04060002);                         /* green rectangle */
    barrier();
    cmd(0x04060002);                         /* blue rectangle */
    final_finish = words;
    cmd(0x0f000077); cmd(0x0c000000);         /* actual list completion */
    cmd(0x04060002);                         /* must never draw white */
    cmd(0x0f000099); cmd(0x0c000000);
}
static void check_pixels(void) {
    CHECK(pixel(1) == 0xff && pixel(5) == 0xff00 && pixel(9) == 0xff0000);
    CHECK(pixel(13) == 0);
    CHECK(psp_ge_pixels() == 27);
}
static void queued(unsigned streaming, unsigned callbacks) {
    setup();
    int cb = -1;
    if (callbacks) {
        psp_write32(CALLBACK, SIGNAL_HANDLER); psp_write32(CALLBACK + 4, 0);
        psp_write32(CALLBACK + 8, HANDLER); psp_write32(CALLBACK + 12, 0);
        cb = (int)call(0xa4fc06a4, CALLBACK, 0, 0);
        CHECK(cb >= 0);
    }
    uint32_t id = call(0xab49e76a, LIST, streaming ? LIST : 0, (uint32_t)cb);
    if (streaming) {
        /* Release one word at a time, including each half of both pairs.
         * A synchronization boundary must survive every suspension point. */
        for (unsigned i = 1; i <= final_finish; i++) {
            call(0xe0d68148, id, LIST + 4 * i, 0);
            /* Held at its stall, the list peeks DRAWING (geprobe 6 steps 79
             * and 80, fw 6.60). */
            CHECK(call(0x03444eb4, id, 1, 0) == 2);
            CHECK(finish_calls == 0 && signal_calls == 0);
        }
        check_pixels();
        call(0xe0d68148, id, 0, 0);
        /* The final FINISH waits for the drawing before it, so the list is
         * done by the Sync rather than by the release (geprobe 5 step 50). */
        call(0xb287bd61, 0, 0, 0);
    } else call(0xb287bd61, 0, 0, 0);
    /* Done and synced, the id is released: ListSync(peek) reads 80000100
     * (geprobe step 26, fw 6.60). */
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    CHECK(finish_calls == callbacks && signal_calls == 0);
    check_pixels();
    call(0xe0d68148, id, 0, 0);               /* completed list stays complete */
    CHECK(finish_calls == callbacks);
    check_pixels();
    done_case();
}
/* A SIGNAL that suspends (behaviour 1) holds the GE until its handler has
 * returned, so the handler's rewrite of the words behind it is what is drawn;
 * one that continues (2) is not waited for, and the walk has drawn on
 * (geprobe v24 scenes 146, 147, 152 and 153, fw 6.60). */
static uint32_t rewrite_at;
static void rewriting_handler(void) {
    signal_calls++;
    CHECK((psp_arg(0) & 0xffff) == 0x42);
    psp_write32(rewrite_at, 0);              /* NOP: no green rectangle */
}
static void suspending(unsigned behaviour) {
    setup();                                 /* vertices and a clear frame */
    words = 0;
    cmd(0x10080000); cmd(0x9c000000); cmd(0x9d0401e0); cmd(0xd2000003); cmd(0x1280011c);
    cmd(0x01820000);
    cmd(0x04060002);                         /* red rectangle */
    cmd(0x0e000042 | behaviour << 16); cmd(0x0c000000);
    rewrite_at = LIST + 4 * words;
    cmd(0x04060002);                         /* green, unless the handler was in time */
    cmd(0x0f000000); cmd(0x0c000000);
    psp_write32(CALLBACK, SIGNAL_REWRITE); psp_write32(CALLBACK + 4, 0);
    psp_write32(CALLBACK + 8, 0); psp_write32(CALLBACK + 12, 0);
    const int cb = (int)call(0xa4fc06a4, CALLBACK, 0, 0);
    CHECK(cb >= 0);
    const uint32_t id = call(0xab49e76a, LIST, 0, (uint32_t)cb);
    call(0xb287bd61, 0, 0, 0);
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    CHECK(signal_calls == 1);
    CHECK(pixel(1) == 0xff);
    CHECK(pixel(5) == (behaviour == 1 ? 0 : 0xff00));
    call(0x05db22ce, (uint32_t)cb, 0, 0);    /* sceGeUnsetCallback */
    done_case();
}
/* sceGeListEnQueueHead (uOFW's _sceGeListEnQueue with head set; not
 * measured): the list goes in front of every other, paused until
 * sceGeContinue, and only while the list at the front is paused or there is
 * none -- one drawing there, held at its stall here, refuses it with
 * 0x800001FE. The paused list it goes in front of reads QUEUED, and goes on
 * from its pause once the head list is done: the head list draws green
 * where the other then draws red. */
#define HEAD_LIST 0x08811000u
static void head_list(uint32_t at) {
    static const uint32_t words_b[] = {
        0x10080000, 0x9c000000, 0x9d0401e0, 0xd2000003, 0x1280011c,
        0x01820060,                          /* VADDR: vertices 8 and 9 */
        0x04060002,                          /* green rectangle */
        0x0f000000, 0x0c000000,
    };
    for (unsigned i = 0; i < sizeof words_b / sizeof words_b[0]; i++) psp_write32(at + 4 * i, words_b[i]);
}
static void enqueue_head(void) {
    setup();                                 /* vertices and a clear frame */
    vertex(8, 0, 0, 0xff00ff00u); vertex(9, 3, 3, 0xff00ff00u);
    head_list(HEAD_LIST);
    const uint32_t id_b = call(0x1c0d95a6, HEAD_LIST, 0, (uint32_t)-1);
    CHECK(id_b < 0x80000000u);
    CHECK(call(0x03444eb4, id_b, 1, 0) == 4); /* PAUSED, on an idle GE too */
    CHECK(pixel(1) == 0);
    CHECK(call(0x4c06e472, 0, 0, 0) == 0);    /* sceGeContinue */
    call(0xb287bd61, 0, 0, 0);
    CHECK(pixel(1) == 0xff00);
    done_case();

    setup();
    vertex(8, 0, 0, 0xff00ff00u); vertex(9, 3, 3, 0xff00ff00u);
    words = 0;
    cmd(0x10080000); cmd(0x9c000000); cmd(0x9d0401e0); cmd(0xd2000003); cmd(0x1280011c);
    cmd(0x0e030042); cmd(0x0c000000);         /* SIGNAL PAUSE */
    cmd(0x0f000000); cmd(0x0c000000);         /* the pause's FINISH and END */
    cmd(0x01820000);                         /* VADDR: the head list moved it */
    cmd(0x04060002);                         /* red rectangle */
    cmd(0x0f000000); cmd(0x0c000000);
    head_list(HEAD_LIST);
    const uint32_t id_a = call(0xab49e76a, LIST, LIST, (uint32_t)-1);
    CHECK(call(0x1c0d95a6, HEAD_LIST, 0, (uint32_t)-1) == 0x800001feu);
    call(0xe0d68148, id_a, 0, 0);             /* runs to the pause */
    CHECK(call(0x03444eb4, id_a, 1, 0) == 4);
    const uint32_t id_c = call(0x1c0d95a6, HEAD_LIST, 0, (uint32_t)-1);
    CHECK(id_c < 0x80000000u);
    CHECK(call(0x03444eb4, id_c, 1, 0) == 4 && call(0x03444eb4, id_a, 1, 0) == 1);
    CHECK(pixel(1) == 0);
    CHECK(call(0x4c06e472, 0, 0, 0) == 0);
    call(0xb287bd61, 0, 0, 0);
    CHECK(pixel(1) == 0xff);                 /* green, then red over it */
    CHECK(call(0x03444eb4, id_a, 1, 0) == 0x80000100u && call(0x03444eb4, id_c, 1, 0) == 0x80000100u);
    done_case();
}
/* The pool holds 64 lists (uOFW's; not measured). A full one gives up the
 * finished list queued first: a head list's id is below every other, but
 * one that has only just finished is the newest, and a late ListSync still
 * finds it. */
#define POOL 64
#define SHORT_LIST 0x08812000u
static void reuse_oldest(void) {
    psp_ge_reset();
    psp_write32(SHORT_LIST, 0x0f000000); psp_write32(SHORT_LIST + 4, 0x0c000000);
    uint32_t ids[POOL - 1];
    for (unsigned i = 0; i < POOL - 1; i++) {
        ids[i] = call(0xab49e76a, SHORT_LIST, 0, (uint32_t)-1);
        CHECK(ids[i] < 0x80000000u && call(0x03444eb4, ids[i], 0, 0) == 0);
    }
    const uint32_t head = call(0x1c0d95a6, SHORT_LIST, 0, (uint32_t)-1);
    CHECK(head < ids[0] && call(0x4c06e472, 0, 0, 0) == 0);
    CHECK(call(0x03444eb4, head, 0, 0) == 0);
    CHECK(call(0xab49e76a, SHORT_LIST, 0, (uint32_t)-1) < 0x80000000u);
    CHECK(call(0x03444eb4, ids[0], 1, 0) == 0x80000100u);
    CHECK(call(0x03444eb4, head, 1, 0) == 0 && call(0x03444eb4, ids[1], 1, 0) == 0);
    call(0xb287bd61, 0, 0, 0);
    done_case();
}
/* With every list still pending -- each held at its stall -- the 65th is
 * refused with SCE_ERROR_OUT_OF_MEMORY, as uOFW's _sceGeListEnQueue answers
 * an empty free queue. */
#define STALLED_LISTS 0x08814000u
static void pool_full(void) {
    psp_ge_reset();
    for (unsigned i = 0; i < POOL; i++) {
        const uint32_t at = STALLED_LISTS + 16 * i;
        psp_write32(at, 0x0f000000); psp_write32(at + 4, 0x0c000000);
        CHECK(call(0xab49e76a, at, at, (uint32_t)-1) < 0x80000000u);
    }
    const uint32_t at = STALLED_LISTS + 16 * POOL;
    CHECK(call(0xab49e76a, at, at, (uint32_t)-1) == 0x80000022u);
    call(0xb448ec0d, 1, 0, 0);                /* sceGeBreak(1) drops them all */
    psp_ge_reset();
    done_case();
}
/* sceGeGetCmd, sceGeGetMtx and sceGeGetStack, as uOFW reconstructs them
 * (not measured): the last word of each command run; a matrix as the 24-bit
 * floats its upload carried; and the front list's software stack, always
 * empty here. */
#define STATE_LIST 0x08817000u
#define BUF        0x08818000u
static void get_state(void) {
    psp_ge_reset();
    unsigned n = 0;
    psp_write32(STATE_LIST + 4 * n++, 0x10080000);          /* BASE */
    psp_write32(STATE_LIST + 4 * n++, 0xd2000003);          /* 8888 */
    psp_write32(STATE_LIST + 4 * n++, 0x3a000000);          /* WORLD from 0 */
    for (unsigned i = 0; i < 12; i++) psp_write32(STATE_LIST + 4 * n++, 0x3b000000u | (0x3f8000u + i));
    psp_write32(STATE_LIST + 4 * n++, 0x3e000000);          /* PROJ from 0 */
    for (unsigned i = 0; i < 16; i++) psp_write32(STATE_LIST + 4 * n++, 0x3f000000u | (0x400000u + i));
    psp_write32(STATE_LIST + 4 * n++, 0x0f000000); psp_write32(STATE_LIST + 4 * n++, 0x0c000000);
    CHECK(call(0xe66cb92e, (uint32_t)-1, 0, 0) == 0 && call(0xe66cb92e, 0, BUF, 0) == 0);
    const uint32_t id = call(0xab49e76a, STATE_LIST, 0, (uint32_t)-1);
    call(0xb287bd61, 0, 0, 0);
    CHECK(call(0xdc93cfef, 0x10, 0, 0) == 0x10080000u && call(0xdc93cfef, 0xd2, 0, 0) == 0xd2000003u);
    CHECK(call(0xdc93cfef, 0x3b, 0, 0) == 0x3b3f800bu && call(0xdc93cfef, 0x0c, 0, 0) == 0x0c000000u);
    CHECK(call(0xdc93cfef, 0xff, 0, 0) == 0x80000102u);
    CHECK(call(0x57c8945b, 8, BUF, 0) == 0);
    int same = 1;
    for (unsigned i = 0; i < 12; i++) same &= psp_read32(BUF + 4 * i) == 0x3f8000u + i;
    CHECK(same);
    CHECK(call(0x57c8945b, 10, BUF, 0) == 0);
    for (unsigned i = 0; i < 16; i++) same &= psp_read32(BUF + 4 * i) == 0x400000u + i;
    CHECK(same);
    CHECK(call(0x57c8945b, 12, BUF, 0) == 0x80000102u && call(0x57c8945b, (uint32_t)-1, BUF, 0) == 0x80000102u);
    (void)id;
    /* With a list pending, held at its stall: no frame to read. */
    const uint32_t held = call(0xab49e76a, STATE_LIST, STATE_LIST, (uint32_t)-1);
    CHECK(call(0xe66cb92e, (uint32_t)-1, 0, 0) == 0 && call(0xe66cb92e, 0, BUF, 0) == 0x80000102u);
    call(0xb448ec0d, 1, 0, 0);
    (void)held;
    done_case();
}
/* sceGeListDeQueue (uOFW's; not measured): a list behind another, not yet
 * started, leaves the queue and never draws; the running list, a finished
 * one and one paused after it ran answer SCE_ERROR_BUSY; a head list,
 * paused before it ran, can go; an unknown id is SCE_ERROR_INVALID_ID. */
#define HELD_LIST  0x08819000u
#define DRAW_LIST  0x08819100u
static void dequeue(void) {
    setup();                                 /* vertices and a clear frame */
    psp_write32(HELD_LIST, 0x0f000000); psp_write32(HELD_LIST + 4, 0x0c000000);
    static const uint32_t draw[] = {
        0x10080000, 0x9c000000, 0x9d0401e0, 0xd2000003, 0x1280011c,
        0x01820000, 0x04060002,              /* red rectangle */
        0x0f000000, 0x0c000000,
    };
    for (unsigned i = 0; i < sizeof draw / sizeof draw[0]; i++) psp_write32(DRAW_LIST + 4 * i, draw[i]);
    const uint32_t a = call(0xab49e76a, HELD_LIST, HELD_LIST, (uint32_t)-1);
    const uint32_t b = call(0xab49e76a, DRAW_LIST, 0, (uint32_t)-1);
    CHECK(call(0x03444eb4, b, 1, 0) == 1);   /* QUEUED behind the held one */
    CHECK(call(0x5fb86ab0, a, 0, 0) == 0x80000021u);
    CHECK(call(0x5fb86ab0, b, 0, 0) == 0);
    CHECK(call(0x03444eb4, b, 1, 0) == 0x80000100u && call(0x5fb86ab0, b, 0, 0) == 0x80000100u);
    call(0xe0d68148, a, HELD_LIST + 8, 0);   /* the held one runs out */
    call(0xb287bd61, 0, 0, 0);
    CHECK(pixel(1) == 0);                    /* the dequeued one never drew */

    const uint32_t done = call(0xab49e76a, HELD_LIST, 0, (uint32_t)-1);
    CHECK(call(0x03444eb4, done, 0, 0) == 0 && call(0x5fb86ab0, done, 0, 0) == 0x80000021u);
    call(0xb287bd61, 0, 0, 0);
    const uint32_t head = call(0x1c0d95a6, DRAW_LIST, 0, (uint32_t)-1);
    CHECK(call(0x03444eb4, head, 1, 0) == 4 && call(0x5fb86ab0, head, 0, 0) == 0);
    CHECK(call(0xb287bd61, 1, 0, 0) == 0 && pixel(1) == 0);

    words = 0;
    cmd(0x0e030042); cmd(0x0c000000);         /* SIGNAL PAUSE */
    cmd(0x0f000000); cmd(0x0c000000);         /* the pause's FINISH and END */
    cmd(0x0f000000); cmd(0x0c000000);
    const uint32_t p = call(0xab49e76a, LIST, LIST, (uint32_t)-1);
    call(0xe0d68148, p, 0, 0);                /* runs to the pause */
    CHECK(call(0x03444eb4, p, 1, 0) == 4 && call(0x5fb86ab0, p, 0, 0) == 0x80000021u);
    call(0xb448ec0d, 1, 0, 0);
    done_case();
}
/* Handlers that call sceGe from inside the timeline. The suspending SIGNAL's
 * peeks its own list and releases the rest of it with UpdateStallAddr; the
 * FINISH's enqueues another list. With a walker, each of those calls asks it
 * for a walk while the walk that raised the handler is over, and the
 * resumption after the SIGNAL is a walk of its own. */
#define REENTRANT_SIGNAL 0x08840030u
#define REENTRANT_FINISH 0x08840040u
#define PAUSE_SIGNAL     0x08840050u
static uint32_t reentrant_id, reentrant_end, reentrant_peek, reentrant_second;
static void reentrant_signal(void) {
    signal_calls++;
    reentrant_peek = call(0x03444eb4, reentrant_id, 1, 0);
    CHECK(call(0xe0d68148, reentrant_id, reentrant_end, 0) == 0);
}
static void reentrant_finish(void) {
    finish_calls++;
    if (finish_calls == 1) reentrant_second = call(0xab49e76a, DRAW_LIST, 0, (uint32_t)-1);
}
static void reentrant(void) {
    setup();                                 /* vertices and a clear frame */
    static const uint32_t draw[] = {
        0x10080000, 0x9c000000, 0x9d0401e0, 0xd2000003, 0x1280011c,
        0x01820030, 0x04060002,              /* blue rectangle */
        0x0f000000, 0x0c000000,
    };
    for (unsigned i = 0; i < sizeof draw / sizeof draw[0]; i++) psp_write32(DRAW_LIST + 4 * i, draw[i]);
    words = 0;
    cmd(0x10080000); cmd(0x9c000000); cmd(0x9d0401e0); cmd(0xd2000003); cmd(0x1280011c);
    cmd(0x01820000);
    cmd(0x04060002);                         /* red rectangle */
    cmd(0x0e010042); cmd(0x0c000000);         /* SIGNAL that suspends */
    const uint32_t stall = LIST + 4 * words;
    cmd(0x04060002);                         /* green, once the handler releases it */
    cmd(0x0f000000); cmd(0x0c000000);
    reentrant_end = LIST + 4 * words;
    psp_write32(CALLBACK, REENTRANT_SIGNAL); psp_write32(CALLBACK + 4, 0);
    psp_write32(CALLBACK + 8, REENTRANT_FINISH); psp_write32(CALLBACK + 12, 0);
    const int cb = (int)call(0xa4fc06a4, CALLBACK, 0, 0);
    CHECK(cb >= 0);
    reentrant_peek = reentrant_second = 0;
    /* Queued with nothing released, so that the handler knows the id. */
    reentrant_id = call(0xab49e76a, LIST, LIST, (uint32_t)cb);
    CHECK(call(0xe0d68148, reentrant_id, stall, 0) == 0);
    call(0xb287bd61, 0, 0, 0);
    CHECK(signal_calls == 1 && finish_calls == 1);
    CHECK(reentrant_peek == 2);              /* DRAWING, held at its stall */
    CHECK(reentrant_second < 0x80000000u);
    CHECK(pixel(1) == 0xff && pixel(5) == 0xff00 && pixel(9) == 0xff0000);
    CHECK(call(0x03444eb4, reentrant_id, 1, 0) == 0x80000100u);
    call(0x05db22ce, (uint32_t)cb, 0, 0);
    done_case();
}
/* A PAUSE whose own SIGNAL handler calls sceGeContinue: the walk has stopped
 * at the pause's FINISH by then, and the pause never takes hold. */
static void pause_signal(void) { signal_calls++; CHECK(call(0x4c06e472, 0, 0, 0) == 0); }
static void pause_from_handler(void) {
    setup();
    words = 0;
    cmd(0x10080000); cmd(0x9c000000); cmd(0x9d0401e0); cmd(0xd2000003); cmd(0x1280011c);
    cmd(0x01820000);
    cmd(0x04060002);                         /* red rectangle */
    cmd(0x0e030042); cmd(0x0c000000);         /* SIGNAL PAUSE */
    cmd(0x0f000000); cmd(0x0c000000);         /* the pause's FINISH and END */
    cmd(0x04060002);                         /* green rectangle */
    cmd(0x0f000000); cmd(0x0c000000);
    psp_write32(CALLBACK, PAUSE_SIGNAL); psp_write32(CALLBACK + 4, 0);
    psp_write32(CALLBACK + 8, 0); psp_write32(CALLBACK + 12, 0);
    const int cb = (int)call(0xa4fc06a4, CALLBACK, 0, 0);
    CHECK(cb >= 0);
    const uint32_t id = call(0xab49e76a, LIST, 0, (uint32_t)cb);
    call(0xb287bd61, 0, 0, 0);
    CHECK(signal_calls == 1);
    CHECK(pixel(1) == 0xff && pixel(5) == 0xff00);
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    call(0x05db22ce, (uint32_t)cb, 0, 0);
    done_case();
}
/* A thread's own hold does not stop the walk it asks for -- inline, the one
 * it runs itself; with a walker, the one the walker runs for it. */
static void own_hold(void) {
    setup();
    psp_ge_hold();
    const uint32_t id = call(0xab49e76a, LIST, 0, (uint32_t)-1);
    call(0xb287bd61, 0, 0, 0);
    psp_ge_unhold();
    check_pixels();
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    done_case();
}
/* Nor one it waits for: a hold taken after the walk was asked for, then a
 * Sync, which waits for the walker (step 3). */
static void hold_then_wait(void);
/* The walker stopped, walks are inline and it serves none; started again,
 * it does. Each case begins with a reset, which a running walker survives. */
static void stop_restart(void) {
    const uint64_t before = psp_ge_walker_served();
    psp_ge_walker_stop();
    psp_ge_walker_stop();
    CHECK(!psp_ge_walker_running());
    queued(1, 1);
    reentrant();
    CHECK(psp_ge_walker_served() == before);
    CHECK(psp_ge_walker_start() == 0 && psp_ge_walker_start() == 0);
    CHECK(psp_ge_walker_running());
    queued(1, 1);
    reentrant();
    CHECK(psp_ge_walker_served() > before);
    psp_ge_reset();
    CHECK(psp_ge_walker_running());
}
/* ---- the asynchronous walker's waits (docs/ge_walker_cpu1.md, step 3) ----
 *
 * Long lists, so that with a walker the calls return while it still walks:
 * runs of NOPs (0.1 us of GE time each) between the drawing, at LONG_LIST. */
#define LONG_LIST 0x08a00000u
#define LONG_NOPS 200000u
static unsigned long_words;
static void lcmd(uint32_t word) { psp_write32(LONG_LIST + 4 * long_words++, word); }
static void long_header(void) {
    long_words = 0;
    lcmd(0x10080000); lcmd(0x9c000000); lcmd(0x9d0401e0); lcmd(0xd2000003); lcmd(0x1280011c);
    lcmd(0x01820000);                         /* VADDR: red, green, blue, white */
}
static void long_nops(unsigned n) { for (unsigned i = 0; i < n; i++) lcmd(0); }
static void long_finish(void) { lcmd(0x0f000000); lcmd(0x0c000000); }
#define LOOP_LIST 0x08811800u
static void loop_list(void) {
    psp_write32(LOOP_LIST, 0x10080000);                         /* BASE */
    psp_write32(LOOP_LIST + 4, 0x08000000 | ((LOOP_LIST + 4) & 0xffffff));   /* JUMP here */
}
/* The kick wait returns at the window, the list still walking: EnQueue
 * returns at its start plus 11 us of GE time, whatever the walk has left. The
 * list jumps to itself, so its walk is its whole budget of commands; a Sync
 * then waits for it and returns (its list is not done), and sceGeBreak drops
 * it. The clock is the same both ways. */
/* Calls seen to return with the walker still walking: a matter of host
 * timing for each, so only their total is checked (at least one). */
static unsigned async_seen;
static void kick_window(void) {
    psp_ge_reset();
    memset(psp_mem_ptr(FB, 480 * 272 * 4), 0, 480 * 272 * 4);
    loop_list();
    const uint64_t t0 = psp_clock_peek();
    const uint32_t id = call(0xab49e76a, LOOP_LIST, 0, (uint32_t)-1);
    const uint64_t at_return = psp_clock_peek() - t0;
    const uint64_t walked = psp_ge_command_count();
    CHECK(id < 0x80000000u);
    if (psp_ge_walker_running()) async_seen += walked < 1u << 22;   /* returned with the walk under way */
    else CHECK(walked == 1u << 22);
    CHECK(call(0x03444eb4, id, 1, 0) == 2);   /* DRAWING */
    CHECK(call(0xb287bd61, 0, 0, 0) == 0);    /* returns, the list is not done */
    CHECK(psp_ge_command_count() == 2u << 22); /* a budget for the kick, one for the Sync */
    CHECK(call(0x03444eb4, id, 1, 0) == 2);
    CHECK(call(0xb448ec0d, 1, 0, 0) == 0);    /* sceGeBreak(1) */
    call(0xb287bd61, 0, 0, 0);
    case_value = at_return;
    done_case();
}
/* A Sync on a list held at its stall, with the walk of what comes before the
 * stall still under way: it waits for the walk to reach the stall and returns
 * -- the list stays DRAWING -- and does not wait for words never released. */
static void sync_stalled(void) {
    setup();                                  /* vertices and a clear frame */
    long_header();
    lcmd(0x04060002);                         /* red */
    long_nops(LONG_NOPS);
    lcmd(0x04060002);                         /* green */
    const uint32_t stall = LONG_LIST + 4 * long_words;
    lcmd(0x04060002);                         /* blue, behind the stall */
    long_finish();
    const uint32_t id = call(0xab49e76a, LONG_LIST, stall, (uint32_t)-1);
    CHECK(call(0x03444eb4, id, 0, 0) == 2);   /* ListSync(wait): held at its stall */
    CHECK(pixel(1) == 0xff && pixel(5) == 0xff00 && pixel(9) == 0);
    CHECK(call(0xb287bd61, 0, 0, 0) == 0);    /* DrawSync(wait) returns too */
    CHECK(call(0xb287bd61, 1, 0, 0) == 2);
    CHECK(call(0xe0d68148, id, 0, 0) == 0);   /* the rest */
    call(0xb287bd61, 0, 0, 0);
    CHECK(pixel(9) == 0xff0000);
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    done_case();
}
/* Handlers on a long list, delivered at firmware calls as the clock gets to
 * them (psp_ge_tick: held, then run at the next call), while the walker is
 * still ahead or behind: each runs at the same guest time both ways. */
static uint64_t tick_at[4];
static unsigned tick_n;
static void tick_signal(void) { if (tick_n < 4) tick_at[tick_n] = psp_clock_peek(); tick_n++; }
#define TICK_SIGNAL 0x08840060u
static void tick_handlers(void) {
    setup();
    long_header();
    for (unsigned i = 0; i < 3; i++) {
        lcmd(0x04060002);                     /* red, green, blue */
        lcmd(0x0e020040 | i); lcmd(0x0c000000);   /* SIGNAL that does not suspend */
        long_nops(LONG_NOPS / 4);
    }
    long_finish();
    psp_write32(CALLBACK, TICK_SIGNAL); psp_write32(CALLBACK + 4, 0);
    psp_write32(CALLBACK + 8, 0); psp_write32(CALLBACK + 12, 0);
    const int cb = (int)call(0xa4fc06a4, CALLBACK, 0, 0);
    CHECK(cb >= 0);
    tick_n = 0;
    const uint32_t id = call(0xab49e76a, LONG_LIST, 0, (uint32_t)cb);
    unsigned peeks = 0;
    while (call(0x03444eb4, id, 1, 0) != 0 && peeks < 1000000) peeks++;
    CHECK(tick_n == 3);
    CHECK(pixel(1) == 0xff && pixel(5) == 0xff00 && pixel(9) == 0xff0000);
    call(0xb287bd61, 0, 0, 0);
    call(0x05db22ce, (uint32_t)cb, 0, 0);
    if (getenv("GE_SYNC_DEBUG"))
        fprintf(stderr, "tick_handlers leg %u: %u peeks, handlers at %llu %llu %llu (from %llu)\n", leg, peeks,
                (unsigned long long)tick_at[0], (unsigned long long)tick_at[1], (unsigned long long)tick_at[2],
                (unsigned long long)case_t0);
    case_value = peeks ^ (tick_at[0] - case_t0) << 20 ^ (tick_at[1] - case_t0) << 40 ^ (tick_at[2] - case_t0) << 50;
    /* No handler: nothing makes the walk stop for the guest, so the firmware
     * calls' look at the timeline (psp_ge_tick) meets the walker under way,
     * and the list reads done at the same call both ways. */
    const uint32_t id2 = call(0xab49e76a, LONG_LIST, 0, (uint32_t)-1);
    unsigned peeks2 = 0;
    while (call(0x03444eb4, id2, 1, 0) != 0 && peeks2 < 1000000) peeks2++;
    if (getenv("GE_SYNC_DEBUG")) fprintf(stderr, "tick_handlers leg %u: %u peeks without handlers\n", leg, peeks2);
    CHECK(peeks2 > 0 && peeks2 < 1000000);
    call(0xb287bd61, 0, 0, 0);
    case_value ^= (uint64_t)peeks2 << 32;
    done_case();
}
/* sceGeContinue on a paused list with a long tail: the kick wait returns
 * while the tail is walked, and the Sync after it waits for the rest. */
static void continue_long(void) {
    setup();
    long_header();
    lcmd(0x0e030042); lcmd(0x0c000000);       /* SIGNAL PAUSE */
    lcmd(0x0f000000); lcmd(0x0c000000);       /* the pause's FINISH and END */
    long_nops(LONG_NOPS);
    lcmd(0x04060002);                         /* red */
    long_finish();
    const uint32_t id = call(0xab49e76a, LONG_LIST, 0, (uint32_t)-1);
    CHECK(call(0x03444eb4, id, 1, 0) == 4);   /* PAUSED */
    CHECK(call(0x4c06e472, 0, 0, 0) == 0);
    const uint64_t walked = psp_ge_command_count();
    if (psp_ge_walker_running()) async_seen += walked < 12 + LONG_NOPS;   /* the tail under way */
    else CHECK(walked == 12 + LONG_NOPS);
    call(0xb287bd61, 0, 0, 0);
    CHECK(pixel(1) == 0xff);
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    done_case();
}
/* A PAUSE whose own signal handler calls sceGeContinue, its FINISH far behind
 * the SIGNAL: with a walker the handler still finds the walk where the inline
 * one left it (at the pause's FINISH), and the pause never takes hold. */
static void psig_long(void) {
    setup();
    long_header();
    lcmd(0x04060002);                         /* red */
    lcmd(0x0e030042); lcmd(0x0c000000);       /* SIGNAL PAUSE */
    long_nops(LONG_NOPS);
    lcmd(0x0f000000); lcmd(0x0c000000);       /* the pause's FINISH and END */
    lcmd(0x04060002);                         /* green */
    long_finish();
    psp_write32(CALLBACK, PAUSE_SIGNAL); psp_write32(CALLBACK + 4, 0);
    psp_write32(CALLBACK + 8, 0); psp_write32(CALLBACK + 12, 0);
    const int cb = (int)call(0xa4fc06a4, CALLBACK, 0, 0);
    CHECK(cb >= 0);
    const uint32_t id = call(0xab49e76a, LONG_LIST, 0, (uint32_t)cb);
    call(0xb287bd61, 0, 0, 0);
    CHECK(signal_calls == 1);
    CHECK(pixel(1) == 0xff && pixel(5) == 0xff00);
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    call(0x05db22ce, (uint32_t)cb, 0, 0);
    done_case();
}
/* sceGeListDeQueue and sceGeBreak while the walker is inside a list: each
 * waits for the walk to be at rest first -- where the inline walk was when the
 * call came -- so the walk is in no slot the call gives up, and what is drawn
 * is the same both ways. */
static void retire_async(void) {
    setup();
    static const uint32_t draw[] = {
        0x10080000, 0x9c000000, 0x9d0401e0, 0xd2000003, 0x1280011c,
        0x01820018, 0x04060002,              /* green rectangle */
        0x0f000000, 0x0c000000,
    };
    for (unsigned i = 0; i < sizeof draw / sizeof draw[0]; i++) psp_write32(DRAW_LIST + 4 * i, draw[i]);
    long_header();
    lcmd(0x04060002);                         /* red */
    long_nops(LONG_NOPS);
    long_finish();
    const uint32_t a = call(0xab49e76a, LONG_LIST, 0, (uint32_t)-1);
    const uint32_t b = call(0xab49e76a, DRAW_LIST, 0, (uint32_t)-1);
    CHECK(call(0x5fb86ab0, b, 0, 0) == 0);    /* behind a: not started, for the guest */
    CHECK(call(0x03444eb4, b, 1, 0) == 0x80000100u);
    call(0xb287bd61, 0, 0, 0);
    CHECK(call(0x03444eb4, a, 1, 0) == 0x80000100u);
    CHECK(pixel(1) == 0xff);
    const uint64_t drawn = psp_ge_pixels();

    loop_list();
    const uint32_t c = call(0xab49e76a, LOOP_LIST, 0, (uint32_t)-1);
    const uint32_t d = call(0xab49e76a, DRAW_LIST, 0, (uint32_t)-1);
    CHECK(call(0x5fb86ab0, d, 0, 0) == 0);    /* the walk is inside c */
    CHECK(call(0xb448ec0d, 0, 0, 0) == 0);    /* sceGeBreak(0): c */
    CHECK(call(0x03444eb4, c, 1, 0) == 0);
    call(0xb287bd61, 0, 0, 0);
    const uint32_t e = call(0xab49e76a, DRAW_LIST, 0, (uint32_t)-1);
    CHECK(call(0x03444eb4, e, 0, 0) == 0);    /* a fresh list runs after them */
    CHECK(psp_ge_pixels() > drawn);
    call(0xb287bd61, 0, 0, 0);
    done_case();
}
static void hold_then_wait(void) {
    setup();
    long_header();
    lcmd(0x04060002);                         /* red */
    long_nops(LONG_NOPS);
    lcmd(0x04060002);                         /* green */
    long_finish();
    const uint32_t id = call(0xab49e76a, LONG_LIST, 0, (uint32_t)-1);
    psp_ge_hold();
    call(0xb287bd61, 0, 0, 0);
    psp_ge_unhold();
    CHECK(pixel(1) == 0xff && pixel(5) == 0xff00);
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    done_case();
}
/* The GE's register state saved and loaded with the walker parked (W7): a
 * list stalled mid-way, the state saved from the test thread, a second list
 * run over it (its registers and its frame change), the state put back, and
 * the stalled list continued from where it was -- the same command words at
 * the end as inline. */
static uint8_t *saved_state;
static uint64_t command_hash(void) {
    static const uint32_t cmds[] = { 0x04, 0x0c, 0x0f, 0x10, 0x12, 0x18, 0x3a, 0x9c, 0x9d, 0xd2 };
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < sizeof cmds / sizeof cmds[0]; i++)
        h = (h ^ call(0xdc93cfef, cmds[i], 0, 0)) * 0x100000001b3ull;
    return h;
}
static void save_load(void) {
    setup();                                  /* vertices and a clear frame */
    long_header();
    lcmd(0x04060002);                         /* red */
    lcmd(0x3a000000); lcmd(0x3b3f8000);       /* world[0] = 1.0 */
    long_nops(LONG_NOPS);
    const uint32_t stall = LONG_LIST + 4 * long_words;
    lcmd(0x04060002);                         /* red again, behind the stall */
    long_finish();
    if (!saved_state) saved_state = malloc(psp_ge_state_size());
    CHECK(saved_state != NULL);
    const uint32_t id = call(0xab49e76a, LONG_LIST, stall, (uint32_t)-1);
    CHECK(call(0x03444eb4, id, 0, 0) == 2);    /* at its stall: the walk is at rest */
    const int parked = psp_ge_park();
    CHECK(parked == psp_ge_walker_running());
    psp_ge_state_save(saved_state);
    /* What the state holds changes, under the park: a list of its own,
     * replayed as a capture is -- the stalled list is ahead of the queue, so
     * a queued one would wait behind it. */
    static const uint32_t over[] = {
        0x10080000,                          /* BASE */
        0x3a000000, 0x3b400000,               /* world[0] = 2.0 */
        0x9c000000, 0x9d0401e0, 0xd2000003, 0x1280011c, 0x01820018, 0x04060002, 0x0f000000, 0x0c000000,
    };
    for (unsigned i = 0; i < sizeof over / sizeof over[0]; i++) psp_write32(DRAW_LIST + 4 * i, over[i]);
    psp_ge_replay_list(DRAW_LIST, 0, 0);
    CHECK(call(0x57c8945b, 8, BUF, 0) == 0 && psp_read32(BUF) == 0x400000u);
    psp_ge_state_load(saved_state);
    CHECK(call(0x57c8945b, 8, BUF, 0) == 0 && psp_read32(BUF) == 0x3f8000u);
    if (parked) psp_ge_unhold();
    /* The stalled list goes on, and finishes. */
    CHECK(call(0xe0d68148, id, 0, 0) == 0);
    call(0xb287bd61, 0, 0, 0);
    CHECK(call(0x03444eb4, id, 1, 0) == 0x80000100u);
    CHECK(pixel(1) == 0xff);
    case_value = command_hash();
    done_case();
}
static void run_cases(void) {
    case_t0 = psp_clock_peek();
    for (unsigned streaming = 0; streaming < 2; streaming++)
        for (unsigned callbacks = 0; callbacks < 2; callbacks++) queued(streaming, callbacks);
    suspending(1);
    suspending(2);
    enqueue_head();
    reuse_oldest();
    pool_full();
    get_state();
    dequeue();
    reentrant();
    pause_from_handler();
    own_hold();
    hold_then_wait();
    save_load();
    kick_window();
    sync_stalled();
    tick_handlers();
    continue_long();
    psig_long();
    retire_async();
    gate();
    done_case();
    setup();
    psp_ge_replay_list(LIST, 0, 0);
    check_pixels();
    CHECK(finish_calls == 0 && signal_calls == 0);
    done_case();
}
static void environment(const char *key, const char *value) {
#ifdef _WIN32
    _putenv_s(key, value);
#else
    setenv(key, value, 1);
#endif
}
/* The drain parks a walker and leaves the hold to the caller (W5). */
static void drain(void) { if (psp_ge_drain_all()) psp_ge_unhold(); }

static void capture_lifetime(const char *path) {
    setup();
    const uint32_t marker = LIST + 0x800;
    psp_write32(marker, 0x11111111);
    drain();                                /* arm the first frame */
    uint32_t id = call(0xab49e76a, LIST, LIST + 11 * 4, (uint32_t)-1);
    CHECK(pixel(1) == 0xff && pixel(5) == 0); /* stalled after first barrier */
    psp_write32(marker, 0x22222222);
    call(0xe0d68148, id, 0, 0);              /* capture at real completion */
    psp_write32(marker, 0x33333333);          /* caller may reuse memory now */
    drain();                                /* write the completed capture */
    FILE *file = fopen(path, "rb");
    CHECK(file != NULL);
    if (file) {
        uint32_t header[10] = {0}, value = 0;
        CHECK(fread(header, sizeof header, 1, file) == 1);
        CHECK(header[0] == 0x50414347 && header[1] == 2 && header[3] == 1);
        long offset = (long)(sizeof header + header[2] + header[3] * 12 + marker - header[4]);
        CHECK(fseek(file, offset, SEEK_SET) == 0);
        CHECK(fread(&value, sizeof value, 1, file) == 1);
        CHECK(value == 0x22222222);          /* neither interior nor late snapshot */
        fclose(file);
        remove(path);                      /* synthetic test output */
    }
    check_pixels();
    done_case();
}
/* A reset from another thread while the walker is inside a walk: the reset is
 * let in at a command boundary and waits for the request to finish, so it has
 * to wake the walker it made stand aside. */
static void reset_mid_walk(void) {
    psp_ge_reset();
    psp_write32(LIST, 0x10080000);                      /* BASE */
    psp_write32(LIST + 4, 0x08000000 | ((LIST + 4) & 0xffffff));  /* JUMP here */
    psp_os_thread asker;
    CHECK(psp_os_thread_start(&asker, walk_loop, NULL, 1u << 20) == 0);
    while (!psp_ge_command_count()) psp_os_sleep_until_ns(psp_os_mono_ns() + 10000);
    psp_ge_reset();
    psp_os_thread_join(&asker);
}
/* `walker`: every case inline, then again with the walker running, and the
 * two legs compared case by case. */
int main(int argc, char **argv) {
    if (argc > 2) return 2;
    const int walker = argc == 2 && !strcmp(argv[1], "walker");
    if (walker) argc = 1;
    /* The walker leg starts its own; the inline leg must have none, whatever
     * the environment asks (PSPRECOMP_GE_WALKER=1 runs the other tests with one). */
    if (walker) environment("PSPRECOMP_GE_WALKER", "0");
    if (argc == 2) {
        environment("PSPRECOMP_GE_CAPTURE", argv[1]);
        environment("PSPRECOMP_GE_CAPTURE_FRAME", "1");
        environment("PSPRECOMP_GE_CAPTURE_POLLS", "");
        environment("PSPRECOMP_GE_CAPTURE_MINCMDS", "0");
        environment("PSPRECOMP_GE_CAPTURE_MINMEAN", "0");
    }
    if (psp_mem_init()) return 2;
    psp_hle_init(); psp_cpu_reset(); psp_sched_set_threading(0);
    psp_interrupt_reset();
    psp_cpu.r[PSP_REG_SP] = 0x09fff000;
    CHECK(psp_render_select("software") == 0);
    CHECK(psp_interrupt_set_module(0x08800000, 0x08900000, 0) == 0);
    psp_register(HANDLER, finish); psp_register(SIGNAL_HANDLER, signal_handler);
    psp_register(SIGNAL_REWRITE, rewriting_handler);
    psp_register(REENTRANT_SIGNAL, reentrant_signal);
    psp_register(REENTRANT_FINISH, reentrant_finish);
    psp_register(PAUSE_SIGNAL, pause_signal);
    psp_register(TICK_SIGNAL, tick_signal);
    if (argc == 2) capture_lifetime(argv[1]);
    else run_cases();
    if (walker) {
        leg = 1;
        CHECK(!psp_ge_walker_running() && psp_ge_walker_served() == 0);
        CHECK(psp_ge_walker_start() == 0 && psp_ge_walker_running());
        run_cases();
        CHECK(psp_ge_walker_served() > 0);
        CHECK(async_seen > 0);
        CHECK(records[1] == records[0]);
        for (unsigned i = 0; i < records[0] && i < records[1]; i++)
            if (memcmp(&record[0][i], &record[1][i], sizeof record[0][i])) {
                failures++;
                fprintf(stderr, "case %u: inline %llu commands %llu pixels frame %016llx clock %llu value %llx, "
                                "walker %llu %llu %016llx %llu %llx\n", i,
                        (unsigned long long)record[0][i].commands, (unsigned long long)record[0][i].pixels,
                        (unsigned long long)record[0][i].frame, (unsigned long long)record[0][i].clock,
                        (unsigned long long)record[0][i].value, (unsigned long long)record[1][i].commands,
                        (unsigned long long)record[1][i].pixels, (unsigned long long)record[1][i].frame,
                        (unsigned long long)record[1][i].clock, (unsigned long long)record[1][i].value);
            }
        if (getenv("GE_SYNC_DEBUG")) psp_ge_dump_stats(stderr);
        stop_restart();
        reset_mid_walk();
        printf("GE walker: %llu requests served\n", (unsigned long long)psp_ge_walker_served());
        psp_ge_walker_stop();
        CHECK(!psp_ge_walker_running());
    }
    psp_sched_reset(); psp_mem_free();
    printf("GE interior sync: %u cases, %u failures\n", cases, failures);
    return failures ? 1 : 0;
}
