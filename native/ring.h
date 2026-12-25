// The ring of stereo float frames between the app and the output (native/ios, android and
// windows): one producer (the app's thread: write, clear), one consumer (the output's callback
// or thread: read), so neither takes a lock nor allocates.
#ifndef ESKIU_AUDIO_RING_H
#define ESKIU_AUDIO_RING_H
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    float *data;
    uint64_t capacity;
    _Atomic uint64_t head;   // frames written, ever
    _Atomic uint64_t tail;   // frames played, ever
    _Atomic uint64_t from;   // frames before this one were cleared: they are not played
} EskRing;

static void ring_open(EskRing *r, int frames) {
    uint64_t capacity = 1024;
    while (capacity < (uint64_t)frames) capacity *= 2;
    r->capacity = capacity;
    r->data = (float *)calloc(capacity * 2, sizeof(float));
}

static uint64_t ring_start(EskRing *r) {
    uint64_t from = atomic_load_explicit(&r->from, memory_order_acquire);
    uint64_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    return from > tail ? from : tail;
}

static int ring_queued(EskRing *r) {
    // The start first: the head read after it is never behind it.
    uint64_t start = ring_start(r);
    return (int)(atomic_load_explicit(&r->head, memory_order_acquire) - start);
}

// Queues what fits; how many frames did. The room a clear leaves is there at once, also while
// the output is paused (an output reading at that moment may play a few of the new frames in
// place of the old).
static int ring_write(EskRing *r, const float *samples, int frames) {
    uint64_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint64_t room = r->capacity - (head - ring_start(r));
    uint64_t put = frames <= 0 ? 0 : (uint64_t)frames < room ? (uint64_t)frames : room;
    for (uint64_t i = 0; i < put; i++) {
        uint64_t at = ((head + i) & (r->capacity - 1)) * 2;
        r->data[at] = samples[i * 2];
        r->data[at + 1] = samples[i * 2 + 1];
    }
    atomic_store_explicit(&r->head, head + put, memory_order_release);
    return (int)put;
}

// Drops what is queued now; what is written after it plays.
static void ring_clear(EskRing *r) {
    atomic_store_explicit(&r->from, atomic_load_explicit(&r->head, memory_order_relaxed), memory_order_release);
}

// The next `frames` frames into out, silence for the ones there are not.
static void ring_read(EskRing *r, float *out, uint64_t frames) {
    uint64_t start = ring_start(r);
    uint64_t take = atomic_load_explicit(&r->head, memory_order_acquire) - start;
    if (take > frames) take = frames;
    for (uint64_t i = 0; i < take; i++) {
        uint64_t at = ((start + i) & (r->capacity - 1)) * 2;
        out[i * 2] = r->data[at];
        out[i * 2 + 1] = r->data[at + 1];
    }
    if (take < frames) memset(out + take * 2, 0, (size_t)(frames - take) * 8);
    atomic_store_explicit(&r->tail, start + take, memory_order_release);
}
#endif
