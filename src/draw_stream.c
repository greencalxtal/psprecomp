/* The draw stream (S3 V1): records between the guest's list build and the GE
 * walker. The record and the contract are in psprecomp/render.h.
 *
 * One producer, one consumer, no lock: the producer writes a record and then
 * publishes head; the consumer reads head, copies the record, and publishes
 * tail. Release/acquire on the two indices is what makes the record's bytes
 * visible before the index that names it.
 */
#include "psprecomp/render.h"
#include "psprecomp/state.h"

#include <stddef.h>
#include <string.h>

int psp_draw_stream_init(psp_draw_stream *s, psp_draw_record *records, uint32_t capacity) {
    if (!s || !records || capacity < 2 || (capacity & (capacity - 1))) return -1;
    memset(s, 0, sizeof *s);
    s->records = records;
    s->capacity = capacity;
    return 0;
}

int psp_draw_stream_append(psp_draw_stream *s, const psp_draw_record *r) {
    /* head is the producer's own: no other thread writes it. tail is the
     * consumer's, read with acquire so the slot it freed is seen as free. */
    const uint32_t head = __atomic_load_n(&s->head, __ATOMIC_RELAXED);
    const uint32_t tail = __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE);
    if (head - tail >= s->capacity) { __atomic_add_fetch(&s->dropped, 1, __ATOMIC_RELAXED); return 0; }
    psp_draw_record *slot = &s->records[head & (s->capacity - 1)];
    *slot = *r;
    slot->seq = head;
    __atomic_store_n(&s->head, head + 1, __ATOMIC_RELEASE);
    return 1;
}

int psp_draw_stream_consume(psp_draw_stream *s, psp_draw_record *r) {
    /* tail is the consumer's own; head is the producer's, read with acquire
     * so the record published before it is visible. */
    const uint32_t tail = s->tail;
    const uint32_t head = __atomic_load_n(&s->head, __ATOMIC_ACQUIRE);
    if (tail == head) return 0;
    *r = s->records[tail & (s->capacity - 1)];
    __atomic_store_n(&s->tail, tail + 1, __ATOMIC_RELEASE);
    return 1;
}

uint32_t psp_draw_stream_depth(const psp_draw_stream *s) {
    return __atomic_load_n(&s->head, __ATOMIC_ACQUIRE) -
           __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE);
}

uint32_t psp_draw_stream_frame(psp_draw_stream *s) {
    const uint32_t head = __atomic_load_n(&s->head, __ATOMIC_ACQUIRE);
    const uint32_t tail = __atomic_load_n(&s->tail, __ATOMIC_ACQUIRE);
    const uint32_t left = head - tail;
    if (left) __atomic_add_fetch(&s->dropped, left, __ATOMIC_RELAXED);
    __atomic_store_n(&s->tail, head, __ATOMIC_RELEASE);
    return left;
}

void psp_draw_stream_state_keep(psp_draw_stream *s) {
    psp_state_keep("draw_stream", s, sizeof *s);
    if (s->records)
        psp_state_keep("draw_stream_records", s->records,
                       (size_t)s->capacity * sizeof *s->records);
}
