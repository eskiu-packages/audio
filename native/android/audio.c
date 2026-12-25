// <audio/device> on Android: an AAudio stream pulls stereo float frames from a ring the app
// fills (audio_native_write). AAudio (Android 8, API 26) is loaded with dlopen, since apps
// start at API 24; on an older system audio_open fails with a message. The ring (../ring.h)
// takes no lock. When the output goes away (headphones unplugged) the stream is
// opened again on the new default output.
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ring.h"

typedef struct AAudioStreamStruct AAudioStream;
typedef struct AAudioStreamBuilderStruct AAudioStreamBuilder;
typedef int32_t (*DataCallback)(AAudioStream *, void *, void *, int32_t);
typedef void (*ErrorCallback)(AAudioStream *, void *, int32_t);

static struct {
    int32_t (*create_builder)(AAudioStreamBuilder **);
    void (*set_format)(AAudioStreamBuilder *, int32_t);
    void (*set_channels)(AAudioStreamBuilder *, int32_t);
    void (*set_rate)(AAudioStreamBuilder *, int32_t);
    void (*set_performance)(AAudioStreamBuilder *, int32_t);
    void (*set_usage)(AAudioStreamBuilder *, int32_t);
    void (*set_content)(AAudioStreamBuilder *, int32_t);
    void (*set_data_callback)(AAudioStreamBuilder *, DataCallback, void *);
    void (*set_error_callback)(AAudioStreamBuilder *, ErrorCallback, void *);
    int32_t (*open)(AAudioStreamBuilder *, AAudioStream **);
    int32_t (*delete_builder)(AAudioStreamBuilder *);
    int32_t (*start)(AAudioStream *);
    int32_t (*pause)(AAudioStream *);
    int32_t (*stop)(AAudioStream *);
    int32_t (*close)(AAudioStream *);
    const char *(*text)(int32_t);
    int loaded;
} aa;

enum { FORMAT_FLOAT = 2, PERFORMANCE_LOW_LATENCY = 12, USAGE_MEDIA = 1, USAGE_GAME = 14, CONTENT_MUSIC = 2,
       CONTENT_SONIFICATION = 4 };

typedef struct {
    AAudioStream *stream;
    pthread_mutex_t lock;
    int rate;
    int game;
    int running;
    int closed;
    EskRing ring;
} EskAudio;

static char audio_error[256];

const char *audio_native_error(void) { return audio_error; }

static int load(void) {
    if (aa.loaded) return 1;
    void *lib = dlopen("libaaudio.so", RTLD_NOW);
    if (!lib) {
        snprintf(audio_error, sizeof audio_error, "audio: AAudio is not available (Android 8 or later)");
        return 0;
    }
#define SYM(field, name) *(void **)&aa.field = dlsym(lib, name)
    SYM(create_builder, "AAudio_createStreamBuilder");
    SYM(set_format, "AAudioStreamBuilder_setFormat");
    SYM(set_channels, "AAudioStreamBuilder_setChannelCount");
    SYM(set_rate, "AAudioStreamBuilder_setSampleRate");
    SYM(set_performance, "AAudioStreamBuilder_setPerformanceMode");
    SYM(set_usage, "AAudioStreamBuilder_setUsage");
    SYM(set_content, "AAudioStreamBuilder_setContentType");
    SYM(set_data_callback, "AAudioStreamBuilder_setDataCallback");
    SYM(set_error_callback, "AAudioStreamBuilder_setErrorCallback");
    SYM(open, "AAudioStreamBuilder_openStream");
    SYM(delete_builder, "AAudioStreamBuilder_delete");
    SYM(start, "AAudioStream_requestStart");
    SYM(pause, "AAudioStream_requestPause");
    SYM(stop, "AAudioStream_requestStop");
    SYM(close, "AAudioStream_close");
    SYM(text, "AAudio_convertResultToText");
#undef SYM
    if (!aa.create_builder || !aa.open || !aa.set_data_callback || !aa.start || !aa.close) {
        snprintf(audio_error, sizeof audio_error, "audio: AAudio is incomplete on this system");
        return 0;
    }
    aa.loaded = 1;
    return 1;
}

static int32_t pull(AAudioStream *stream, void *user, void *audio, int32_t frames) {
    ring_read(&((EskAudio *)user)->ring, audio, (uint64_t)frames);
    return 0;
}

static void lost(AAudioStream *stream, void *user, int32_t error);

// Opens the stream; the caller holds a->lock.
static int open_stream(EskAudio *a) {
    AAudioStreamBuilder *builder = NULL;
    int32_t result = aa.create_builder(&builder);
    if (result != 0) goto failed;
    aa.set_format(builder, FORMAT_FLOAT);
    aa.set_channels(builder, 2);
    aa.set_rate(builder, a->rate);
    if (aa.set_performance) aa.set_performance(builder, PERFORMANCE_LOW_LATENCY);
    if (aa.set_usage) aa.set_usage(builder, a->game ? USAGE_GAME : USAGE_MEDIA);
    if (aa.set_content) aa.set_content(builder, a->game ? CONTENT_SONIFICATION : CONTENT_MUSIC);
    aa.set_data_callback(builder, pull, a);
    if (aa.set_error_callback) aa.set_error_callback(builder, lost, a);
    result = aa.open(builder, &a->stream);
    aa.delete_builder(builder);
    if (result != 0) goto failed;
    if (a->running) aa.start(a->stream);
    return 1;
failed:
    snprintf(audio_error, sizeof audio_error, "audio: %s", aa.text ? aa.text(result) : "cannot open the output");
    a->stream = NULL;
    return 0;
}

static void *reopen(void *user) {
    EskAudio *a = user;
    pthread_mutex_lock(&a->lock);
    if (!a->closed) {
        if (a->stream) { aa.stop(a->stream); aa.close(a->stream); a->stream = NULL; }
        open_stream(a);
    }
    pthread_mutex_unlock(&a->lock);
    return NULL;
}

// The output went away: AAudio asks for the stream to be closed and opened again on another
// thread than the callback's.
static void lost(AAudioStream *stream, void *user, int32_t error) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, reopen, user) == 0) pthread_detach(thread);
}

// game: the stream is a game's (usage GAME), otherwise media. mix_with_others and ignore_silent
// are iOS's: on Android media always mixes and the ringer does not mute it.
void *audio_native_open(int rate, int buffer_frames, int mix_with_others, int ignore_silent, int game) {
    audio_error[0] = 0;
    if (!load()) return NULL;
    EskAudio *a = calloc(1, sizeof *a);
    pthread_mutex_init(&a->lock, NULL);
    a->rate = rate;
    a->game = game;
    a->running = 1;
    ring_open(&a->ring, buffer_frames);
    pthread_mutex_lock(&a->lock);
    int ok = open_stream(a);
    pthread_mutex_unlock(&a->lock);
    if (!ok) {
        pthread_mutex_destroy(&a->lock);
        free(a->ring.data);
        free(a);
        return NULL;
    }
    return a;
}

int audio_native_write(void *handle, const float *samples, int frames) {
    return ring_write(&((EskAudio *)handle)->ring, samples, frames);
}

int audio_native_queued(void *handle) { return ring_queued(&((EskAudio *)handle)->ring); }

int audio_native_capacity(void *handle) { return (int)((EskAudio *)handle)->ring.capacity; }

void audio_native_pause(void *handle) {
    EskAudio *a = handle;
    pthread_mutex_lock(&a->lock);
    if (a->running && a->stream) aa.pause(a->stream);
    a->running = 0;
    pthread_mutex_unlock(&a->lock);
}

void audio_native_resume(void *handle) {
    EskAudio *a = handle;
    pthread_mutex_lock(&a->lock);
    if (!a->running && a->stream) aa.start(a->stream);
    a->running = 1;
    pthread_mutex_unlock(&a->lock);
}

void audio_native_clear(void *handle) { ring_clear(&((EskAudio *)handle)->ring); }

void audio_native_close(void *handle) {
    EskAudio *a = handle;
    pthread_mutex_lock(&a->lock);
    a->closed = 1;
    if (a->stream) { aa.stop(a->stream); aa.close(a->stream); a->stream = NULL; }
    pthread_mutex_unlock(&a->lock);
    // A reopen thread already waiting sees `closed`; the handle is kept for it rather than
    // freed under it.
    free(a->ring.data);
    a->ring.data = NULL;
}

// Decoding through the NDK's media codecs (libmediandk, loaded with dlopen like AAudio).
typedef struct AMediaExtractor AMediaExtractor;
typedef struct AMediaFormat AMediaFormat;
typedef struct AMediaCodec AMediaCodec;
typedef struct { int32_t offset; int32_t size; int64_t time; uint32_t flags; } CodecBufferInfo;

static struct {
    AMediaExtractor *(*extractor_new)(void);
    int (*set_source)(AMediaExtractor *, const char *);
    size_t (*track_count)(AMediaExtractor *);
    AMediaFormat *(*track_format)(AMediaExtractor *, size_t);
    int (*select_track)(AMediaExtractor *, size_t);
    ssize_t (*read_sample)(AMediaExtractor *, uint8_t *, size_t);
    int64_t (*sample_time)(AMediaExtractor *);
    int (*advance)(AMediaExtractor *);
    int (*extractor_delete)(AMediaExtractor *);
    int (*get_string)(AMediaFormat *, const char *, const char **);
    int (*get_int32)(AMediaFormat *, const char *, int32_t *);
    int (*format_delete)(AMediaFormat *);
    AMediaCodec *(*create_decoder)(const char *);
    int (*configure)(AMediaCodec *, const AMediaFormat *, void *, void *, uint32_t);
    int (*codec_start)(AMediaCodec *);
    int (*codec_stop)(AMediaCodec *);
    int (*codec_delete)(AMediaCodec *);
    ssize_t (*dequeue_input)(AMediaCodec *, int64_t);
    uint8_t *(*input_buffer)(AMediaCodec *, size_t, size_t *);
    int (*queue_input)(AMediaCodec *, size_t, int64_t, size_t, uint64_t, uint32_t);
    ssize_t (*dequeue_output)(AMediaCodec *, CodecBufferInfo *, int64_t);
    uint8_t *(*output_buffer)(AMediaCodec *, size_t, size_t *);
    AMediaFormat *(*output_format)(AMediaCodec *);
    int (*release_output)(AMediaCodec *, size_t, int);
    int loaded;
} md;

static int load_media(void) {
    if (md.loaded) return 1;
    void *lib = dlopen("libmediandk.so", RTLD_NOW);
    if (!lib) { snprintf(audio_error, sizeof audio_error, "audio: the media codecs are not available"); return 0; }
#define SYM(field, name) *(void **)&md.field = dlsym(lib, name)
    SYM(extractor_new, "AMediaExtractor_new");
    SYM(set_source, "AMediaExtractor_setDataSource");
    SYM(track_count, "AMediaExtractor_getTrackCount");
    SYM(track_format, "AMediaExtractor_getTrackFormat");
    SYM(select_track, "AMediaExtractor_selectTrack");
    SYM(read_sample, "AMediaExtractor_readSampleData");
    SYM(sample_time, "AMediaExtractor_getSampleTime");
    SYM(advance, "AMediaExtractor_advance");
    SYM(extractor_delete, "AMediaExtractor_delete");
    SYM(get_string, "AMediaFormat_getString");
    SYM(get_int32, "AMediaFormat_getInt32");
    SYM(format_delete, "AMediaFormat_delete");
    SYM(create_decoder, "AMediaCodec_createDecoderByType");
    SYM(configure, "AMediaCodec_configure");
    SYM(codec_start, "AMediaCodec_start");
    SYM(codec_stop, "AMediaCodec_stop");
    SYM(codec_delete, "AMediaCodec_delete");
    SYM(dequeue_input, "AMediaCodec_dequeueInputBuffer");
    SYM(input_buffer, "AMediaCodec_getInputBuffer");
    SYM(queue_input, "AMediaCodec_queueInputBuffer");
    SYM(dequeue_output, "AMediaCodec_dequeueOutputBuffer");
    SYM(output_buffer, "AMediaCodec_getOutputBuffer");
    SYM(output_format, "AMediaCodec_getOutputFormat");
    SYM(release_output, "AMediaCodec_releaseOutputBuffer");
#undef SYM
    if (!md.extractor_new || !md.create_decoder || !md.dequeue_output || !md.release_output) {
        snprintf(audio_error, sizeof audio_error, "audio: the media codecs are incomplete on this system");
        return 0;
    }
    md.loaded = 1;
    return 1;
}

enum { CODEC_EOS = 4, CODEC_LATER = -1, CODEC_FORMAT_CHANGED = -2, CODEC_BUFFERS_CHANGED = -3, PCM_FLOAT = 4 };
// A codec that gives nothing for this many turns of 5 ms (10 s) is stuck.
enum { CODEC_STUCK = 2000 };

// Decodes a whole file the system reads (MP3, AAC / M4A, Ogg Vorbis, Opus, FLAC, WAV) to
// interleaved float frames, one or two channels, at the file's rate; the caller frees the
// frames. NULL with audio_native_error() set when it cannot.
float *audio_native_decode(const char *path, int64_t *frames, int *channels, int *rate) {
    audio_error[0] = 0;
    if (!load_media()) return NULL;
    AMediaExtractor *ex = md.extractor_new();
    if (md.set_source(ex, path) != 0) {
        md.extractor_delete(ex);
        snprintf(audio_error, sizeof audio_error, "audio: cannot open %s", path);
        return NULL;
    }
    AMediaFormat *format = NULL;
    const char *mime = NULL;
    for (size_t i = 0; i < md.track_count(ex); i++) {
        AMediaFormat *f = md.track_format(ex, i);
        const char *m = NULL;
        if (md.get_string(f, "mime", &m) && m && strncmp(m, "audio/", 6) == 0) {
            md.select_track(ex, i);
            format = f;
            mime = m;
            break;
        }
        md.format_delete(f);
    }
    if (!format) {
        md.extractor_delete(ex);
        snprintf(audio_error, sizeof audio_error, "audio: no audio track in %s", path);
        return NULL;
    }
    int32_t in_rate = 0, in_channels = 0;
    md.get_int32(format, "sample-rate", &in_rate);
    md.get_int32(format, "channel-count", &in_channels);
    AMediaCodec *codec = md.create_decoder(mime);
    if (!codec || md.configure(codec, format, NULL, NULL, 0) != 0 || md.codec_start(codec) != 0) {
        if (codec) md.codec_delete(codec);
        md.format_delete(format);
        md.extractor_delete(ex);
        snprintf(audio_error, sizeof audio_error, "audio: no decoder for %s", mime);
        return NULL;
    }
    md.format_delete(format);
    int out_channels = in_channels > 0 ? in_channels : 2, out_rate = in_rate, encoding = 2;
    int keep = out_channels >= 2 ? 2 : 1;
    uint64_t capacity = 1 << 16, have = 0;
    float *data = malloc(capacity * 2 * sizeof(float));
    int input_done = 0, waited = 0, failed = 0;
    for (;;) {
        if (!input_done) {
            ssize_t in = md.dequeue_input(codec, 5000);
            if (in >= 0) {
                size_t room = 0;
                uint8_t *buffer = md.input_buffer(codec, (size_t)in, &room);
                ssize_t n = md.read_sample(ex, buffer, room);
                if (n < 0) {
                    md.queue_input(codec, (size_t)in, 0, 0, 0, CODEC_EOS);
                    input_done = 1;
                } else {
                    md.queue_input(codec, (size_t)in, 0, (size_t)n, (uint64_t)md.sample_time(ex), 0);
                    md.advance(ex);
                }
                waited = 0;
            } else if (in != CODEC_LATER) { failed = 1; break; }
        }
        CodecBufferInfo info;
        ssize_t out = md.dequeue_output(codec, &info, 5000);
        if (out == CODEC_FORMAT_CHANGED) {
            AMediaFormat *f = md.output_format(codec);
            int32_t v;
            if (md.get_int32(f, "channel-count", &v) && v > 0) out_channels = v;
            if (md.get_int32(f, "sample-rate", &v) && v > 0) out_rate = v;
            if (md.get_int32(f, "pcm-encoding", &v)) encoding = v;
            md.format_delete(f);
            keep = out_channels >= 2 ? 2 : 1;
            continue;
        }
        if (out == CODEC_BUFFERS_CHANGED) continue;
        // Any other negative answer is the codec's error (a damaged file): it gives no more.
        if (out < 0 && (out != CODEC_LATER || ++waited > CODEC_STUCK)) { failed = 1; break; }
        if (out < 0) continue;
        waited = 0;
        size_t size = 0;
        uint8_t *buffer = md.output_buffer(codec, (size_t)out, &size);
        int bytes = encoding == PCM_FLOAT ? 4 : 2;
        uint64_t count = (uint64_t)info.size / (uint64_t)(bytes * out_channels);
        while (have + count > capacity) {
            capacity *= 2;
            data = realloc(data, capacity * 2 * sizeof(float));
        }
        for (uint64_t i = 0; i < count; i++) {
            for (int c = 0; c < keep; c++) {
                uint64_t at = (i * out_channels + c) * bytes + (uint64_t)info.offset;
                float v;
                if (encoding == PCM_FLOAT) memcpy(&v, buffer + at, 4);
                else { int16_t s; memcpy(&s, buffer + at, 2); v = s / 32768.0f; }
                data[(have + i) * keep + c] = v;
            }
        }
        have += count;
        md.release_output(codec, (size_t)out, 0);
        if (info.flags & CODEC_EOS) break;
    }
    md.codec_stop(codec);
    md.codec_delete(codec);
    md.extractor_delete(ex);
    if (failed) {
        free(data);
        snprintf(audio_error, sizeof audio_error, "audio: cannot decode %s", path);
        return NULL;
    }
    *frames = (int64_t)have;
    *channels = keep;
    *rate = out_rate;
    return data;
}
