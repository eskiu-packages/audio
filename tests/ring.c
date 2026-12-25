// native/ring.h: the ring between the app and the output, with and without an output reading.
#include "../native/ring.h"
#include <pthread.h>
#include <stdio.h>

static EskRing ring;
static _Atomic int done;
static int wrong;

static void check(int ok, const char *what) {
    if (!ok) { printf("FAIL %s\n", what); exit(1); }
}

// Frames carry their number: the output must see them in order.
static void *output(void *unused) {
    float out[256], last = 0;
    while (!atomic_load(&done)) {
        ring_read(&ring, out, 128);
        for (int i = 0; i < 128; i++) {
            if (out[i * 2] == 0) continue;
            if (out[i * 2] <= last || out[i * 2] != out[i * 2 + 1]) wrong++;
            last = out[i * 2];
        }
    }
    return unused;
}

int main(void) {
    static float in[4096 * 2], out[4096 * 2];
    for (int i = 0; i < 4096 * 2; i++) in[i] = (float)(i + 1);
    ring_open(&ring, 2000);
    check(ring.capacity == 2048 && ring_write(&ring, in, 4096) == 2048 && ring_queued(&ring) == 2048, "what fits is queued");
    ring_clear(&ring);
    check(ring_queued(&ring) == 0 && ring_write(&ring, in + 200, 2048) == 2048, "a clear with no output reading leaves all the room");
    check(ring_queued(&ring) == 2048, "what is written after a clear stays");
    ring_read(&ring, out, 3000);
    check(out[0] == in[200] && out[2047 * 2] == in[200 + 2047 * 2] && out[2048 * 2] == 0 && ring_queued(&ring) == 0, "and plays, then silence");
    pthread_t thread;
    pthread_create(&thread, NULL, output, NULL);
    float n = 1;
    while (n < 4000000) {
        float block[128];
        for (int i = 0; i < 64; i++) block[i * 2] = block[i * 2 + 1] = n + (float)i;
        n += (float)ring_write(&ring, block, 64);
    }
    atomic_store(&done, 1);
    pthread_join(thread, NULL);
    check(wrong == 0, "every frame once, in order");
    printf("PASS ring\n");
    return 0;
}
