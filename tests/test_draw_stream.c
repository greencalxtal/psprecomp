/* The draw stream (S3 step 4): a record appended comes out whole and in
 * order; the ring wraps; a full ring refuses and counts; the frame boundary
 * drops what is left. Every record is synthetic -- no game data, no guest
 * memory.
 */
#include "psprecomp/render.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* same() compares whole records: no padding may hide in one. */
_Static_assert(sizeof(psp_draw_record) == 31 * sizeof(uint32_t),
               "psp_draw_record is 31 words, with no padding");

/* A record with every field distinguishable by n, so a record taken out of
 * order or half copied is seen. */
static psp_draw_record make(uint32_t n) {
    psp_draw_record r;
    memset(&r, 0, sizeof r);
    r.seq = 0xDEAD0000u + n;           /* the stream must overwrite this */
    r.prim = PSP_PRIM_TRIANGLES;
    r.count = 3 + n;
    r.vaddr = 0x08800000u + n * 0x100;
    r.iaddr = 0x08810000u + n * 0x40;
    r.vtype = 0x123456u + n;
    r.stride = 16 + (int)n;
    r.pos_off = 6; r.tex_off = 2; r.col_off = -1; r.norm_off = 4;
    r.w_fmt = (int32_t)(n & 3); r.w_n = (int32_t)(n & 7);
    r.set_stride = 8; r.morph_n = 1;
    r.want_normal = n & 1; r.plain = (n >> 1) & 1;
    r.xs_gen = 1000 + n;
    r.colour = 0x00FF8040u + n;
    r.tex_w = 128 + n; r.tex_h = 64 + n;
    r.tex_scale_u = 1.0f + (float)n; r.tex_offset_u = -0.5f * (float)n;
    r.tex_scale_v = 2.0f - (float)n; r.tex_offset_v = 0.25f * (float)n;
    r.object = 0x0046B000u + n;
    r.prim_first = n * 2; r.prim_count = 1 + n;
    r.material = 0x0010A000u + n * 0x20;
    r.matrix = n % 5;
    r.clip = n & 0x01010105u;
    return r;
}

/* Equal but for seq, which is the stream's number, not the caller's. */
static int same(const psp_draw_record *a, const psp_draw_record *b) {
    psp_draw_record x = *a, y = *b;
    x.seq = y.seq = 0;
    return memcmp(&x, &y, sizeof x) == 0;
}

int main(void) {
    psp_draw_record ring[8], r;
    psp_draw_stream s;

    /* Init refuses a ring it cannot index. */
    CHECK(psp_draw_stream_init(NULL, ring, 8) == -1);
    CHECK(psp_draw_stream_init(&s, NULL, 8) == -1);
    CHECK(psp_draw_stream_init(&s, ring, 0) == -1);
    CHECK(psp_draw_stream_init(&s, ring, 1) == -1);
    CHECK(psp_draw_stream_init(&s, ring, 3) == -1);
    CHECK(psp_draw_stream_init(&s, ring, 8) == 0);
    CHECK(psp_draw_stream_depth(&s) == 0);
    CHECK(psp_draw_stream_consume(&s, &r) == 0);

    /* In order: what went in comes out, with the stream's seq. */
    for (uint32_t i = 0; i < 3; i++) {
        psp_draw_record a = make(i);
        CHECK(psp_draw_stream_append(&s, &a) == 1);
    }
    CHECK(psp_draw_stream_depth(&s) == 3);
    for (uint32_t i = 0; i < 3; i++) {
        psp_draw_record want = make(i);
        CHECK(psp_draw_stream_consume(&s, &r) == 1);
        CHECK(r.seq == i);
        CHECK(same(&r, &want));
    }
    CHECK(psp_draw_stream_depth(&s) == 0);
    CHECK(psp_draw_stream_consume(&s, &r) == 0);

    /* A full ring refuses, counts, and is usable again once taken. */
    psp_draw_record z;
    memset(&z, 0, sizeof z);
    for (uint32_t i = 0; i < 8; i++) CHECK(psp_draw_stream_append(&s, &z) == 1);
    CHECK(s.dropped == 0);
    CHECK(psp_draw_stream_append(&s, &z) == 0);
    CHECK(s.dropped == 1);
    CHECK(psp_draw_stream_depth(&s) == 8);
    for (uint32_t i = 0; i < 8; i++) CHECK(psp_draw_stream_consume(&s, &r) == 1);
    CHECK(psp_draw_stream_append(&s, &z) == 1);
    CHECK(psp_draw_stream_consume(&s, &r) == 1);

    /* The caller's seq is ignored: the stream numbers the record. */
    psp_draw_record bogus = make(7);
    bogus.seq = 0xDEADBEEF;
    CHECK(psp_draw_stream_append(&s, &bogus) == 1);
    CHECK(psp_draw_stream_consume(&s, &r) == 1);
    CHECK(r.seq == 12);

    /* Wrapping: more records than the ring holds, appended and taken as it
     * goes; order holds across every wrap. */
    psp_draw_record small[4];
    psp_draw_stream w;
    CHECK(psp_draw_stream_init(&w, small, 4) == 0);
    uint32_t produced = 0, taken = 0;
    for (int round = 0; round < 5; round++) {
        for (int i = 0; i < 3; i++) {
            psp_draw_record a = make(produced++);
            CHECK(psp_draw_stream_append(&w, &a) == 1);
        }
        for (int i = 0; i < 3; i++) {
            psp_draw_record a, want = make(taken);
            CHECK(psp_draw_stream_consume(&w, &a) == 1);
            CHECK(a.seq == taken);
            CHECK(same(&a, &want));
            taken++;
        }
    }

    /* The frame boundary: what the frame left is dropped and counted, and the
     * next frame starts at the producer's position -- no stale record is
     * taken, none of the next frame's is lost. */
    CHECK(psp_draw_stream_frame(&w) == 0);
    for (int i = 0; i < 2; i++) {
        psp_draw_record a = make(produced++);
        CHECK(psp_draw_stream_append(&w, &a) == 1);
    }
    const uint32_t dropped_before = w.dropped;
    CHECK(psp_draw_stream_frame(&w) == 2);
    CHECK(w.dropped == dropped_before + 2);
    CHECK(psp_draw_stream_depth(&w) == 0);
    CHECK(psp_draw_stream_consume(&w, &r) == 0);
    psp_draw_record next = make(produced++);
    CHECK(psp_draw_stream_append(&w, &next) == 1);
    CHECK(psp_draw_stream_consume(&w, &r) == 1);
    CHECK(r.seq == produced - 1);
    CHECK(same(&r, &next));

    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("draw stream: all checks passed\n");
    return 0;
}
