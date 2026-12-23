// <audio/device> and the system's decoders on Windows, for eskiu-packages/ui apps.
//
// Output: a WASAPI shared-mode stream (stereo float at the app's rate; Windows converts to the
// device's format) fed by a thread of its own from a ring the app fills (audio_native_write).
// The ring is single producer (the app's thread), single consumer (the output thread), as on
// iOS and Android.
//
// Decoding: Media Foundation's source reader, which reads what Windows has codecs for (MP3,
// AAC / M4A, WMA, FLAC, WAV), to float frames, one or two channels (the front pair of a file
// with more), at the file's rate.
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    float *data;
    uint64_t capacity;
    _Atomic uint64_t head;
    _Atomic uint64_t tail;
    _Atomic int clear;
    _Atomic int paused;
    _Atomic int stop;
    int rate;
    HANDLE thread;
    HANDLE ready;
    int failed;
} EskAudio;

static char audio_error[256];

static void fail(const char *what, HRESULT hr) {
    snprintf(audio_error, sizeof audio_error, "%s (HRESULT 0x%08lx)", what, (unsigned long)hr);
}

const char *audio_native_error(void) { return audio_error; }

// Moves up to `frames` frames from the ring into out; silence for the rest.
static void take(EskAudio *a, float *out, uint32_t frames) {
    uint64_t head = atomic_load_explicit(&a->head, memory_order_acquire);
    uint64_t tail = atomic_load_explicit(&a->tail, memory_order_relaxed);
    if (atomic_exchange_explicit(&a->clear, 0, memory_order_acq_rel)) tail = head;
    uint64_t n = head - tail;
    if (atomic_load_explicit(&a->paused, memory_order_acquire)) n = 0;
    else if (n > frames) n = frames;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t at = ((tail + i) & (a->capacity - 1)) * 2;
        out[i * 2] = a->data[at];
        out[i * 2 + 1] = a->data[at + 1];
    }
    if (n < frames) memset(out + n * 2, 0, (frames - n) * 8);
    atomic_store_explicit(&a->tail, tail + n, memory_order_release);
}

// The output thread: opens the default device, signals `ready`, then fills the device's
// buffer each time it asks until `stop`.
static DWORD WINAPI output_thread(LPVOID arg) {
    EskAudio *a = arg;
    IMMDeviceEnumerator *devices = NULL;
    IMMDevice *device = NULL;
    IAudioClient *client = NULL;
    IAudioRenderClient *render = NULL;
    HANDLE wake = NULL;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int com = SUCCEEDED(hr);
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&devices);
    if (FAILED(hr)) { fail("audio: no device enumerator", hr); goto failed; }
    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(devices, eRender, eConsole, &device);
    if (FAILED(hr)) { fail("audio: no output device", hr); goto failed; }
    hr = IMMDevice_Activate(device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    if (FAILED(hr)) { fail("audio: no audio client", hr); goto failed; }
    WAVEFORMATEX format = {0};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = 2;
    format.nSamplesPerSec = (DWORD)a->rate;
    format.wBitsPerSample = 32;
    format.nBlockAlign = 8;
    format.nAvgBytesPerSec = format.nSamplesPerSec * 8;
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    // 20 ms of buffer in the device (100 ns units); the ring holds the rest
    hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, flags, 200000, 0, &format, NULL);
    if (FAILED(hr)) { fail("audio: the output does not take stereo float", hr); goto failed; }
    wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    IAudioClient_SetEventHandle(client, wake);
    UINT32 frames = 0;
    IAudioClient_GetBufferSize(client, &frames);
    hr = IAudioClient_GetService(client, &IID_IAudioRenderClient, (void **)&render);
    if (FAILED(hr)) { fail("audio: no render client", hr); goto failed; }
    hr = IAudioClient_Start(client);
    if (FAILED(hr)) { fail("audio: start", hr); goto failed; }
    SetEvent(a->ready);
    while (!atomic_load_explicit(&a->stop, memory_order_acquire)) {
        WaitForSingleObject(wake, 200);
        UINT32 padding = 0;
        if (FAILED(IAudioClient_GetCurrentPadding(client, &padding))) break;
        UINT32 room = frames - padding;
        if (room == 0) continue;
        BYTE *out = NULL;
        if (FAILED(IAudioRenderClient_GetBuffer(render, room, &out))) continue;
        take(a, (float *)out, room);
        IAudioRenderClient_ReleaseBuffer(render, room, 0);
    }
    IAudioClient_Stop(client);
    IAudioRenderClient_Release(render);
    IAudioClient_Release(client);
    IMMDevice_Release(device);
    IMMDeviceEnumerator_Release(devices);
    CloseHandle(wake);
    if (com) CoUninitialize();
    return 0;
failed:
    a->failed = 1;
    if (render) IAudioRenderClient_Release(render);
    if (client) IAudioClient_Release(client);
    if (device) IMMDevice_Release(device);
    if (devices) IMMDeviceEnumerator_Release(devices);
    if (wake) CloseHandle(wake);
    if (com) CoUninitialize();
    SetEvent(a->ready);
    return 1;
}

// The options are iOS's and Android's: Windows always mixes, and has no ringer switch.
void *audio_native_open(int rate, int buffer_frames, int mix_with_others, int ignore_silent, int game) {
    (void)mix_with_others;
    (void)ignore_silent;
    (void)game;
    audio_error[0] = 0;
    EskAudio *a = calloc(1, sizeof *a);
    uint64_t capacity = 1024;
    while (capacity < (uint64_t)buffer_frames) capacity *= 2;
    a->capacity = capacity;
    a->data = calloc(capacity * 2, sizeof(float));
    a->rate = rate;
    a->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    a->thread = CreateThread(NULL, 0, output_thread, a, 0, NULL);
    if (!a->thread) {
        fail("audio: no output thread", HRESULT_FROM_WIN32(GetLastError()));
        a->failed = 1;
    } else {
        WaitForSingleObject(a->ready, INFINITE);
    }
    if (a->failed) {
        if (a->thread) {
            WaitForSingleObject(a->thread, INFINITE);
            CloseHandle(a->thread);
        }
        CloseHandle(a->ready);
        free(a->data);
        free(a);
        return NULL;
    }
    return a;
}

int audio_native_write(void *handle, const float *samples, int frames) {
    EskAudio *a = handle;
    uint64_t head = atomic_load_explicit(&a->head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&a->tail, memory_order_acquire);
    uint64_t room = a->capacity - (head - tail);
    uint64_t put = (uint64_t)frames < room ? (uint64_t)frames : room;
    for (uint64_t i = 0; i < put; i++) {
        uint64_t at = ((head + i) & (a->capacity - 1)) * 2;
        a->data[at] = samples[i * 2];
        a->data[at + 1] = samples[i * 2 + 1];
    }
    atomic_store_explicit(&a->head, head + put, memory_order_release);
    return (int)put;
}

int audio_native_queued(void *handle) {
    EskAudio *a = handle;
    if (atomic_load_explicit(&a->clear, memory_order_acquire)) return 0;
    return (int)(atomic_load_explicit(&a->head, memory_order_acquire) - atomic_load_explicit(&a->tail, memory_order_acquire));
}

int audio_native_capacity(void *handle) { return (int)((EskAudio *)handle)->capacity; }

// Paused, the output plays silence and keeps what is queued.
void audio_native_pause(void *handle) { atomic_store_explicit(&((EskAudio *)handle)->paused, 1, memory_order_release); }

void audio_native_resume(void *handle) { atomic_store_explicit(&((EskAudio *)handle)->paused, 0, memory_order_release); }

void audio_native_clear(void *handle) { atomic_store_explicit(&((EskAudio *)handle)->clear, 1, memory_order_release); }

void audio_native_close(void *handle) {
    EskAudio *a = handle;
    atomic_store_explicit(&a->stop, 1, memory_order_release);
    WaitForSingleObject(a->thread, INFINITE);
    CloseHandle(a->thread);
    CloseHandle(a->ready);
    free(a->data);
    free(a);
}

// Decodes a whole file Media Foundation reads to interleaved float frames, one or two
// channels, at the file's rate; the caller frees the frames. NULL with audio_native_error()
// set when it cannot.
float *audio_native_decode(const char *path, int64_t *frames, int *channels, int *rate) {
    audio_error[0] = 0;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int com = SUCCEEDED(hr);
    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        fail("audio: Media Foundation did not start", hr);
        if (com) CoUninitialize();
        return NULL;
    }
    IMFSourceReader *reader = NULL;
    IMFMediaType *want = NULL;
    IMFMediaType *got = NULL;
    float *data = NULL;
    uint64_t have = 0, capacity = 0;
    int count = 0, source_channels = 0;
    UINT32 value = 0;
    int length = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t *wide = length > 0 ? malloc((size_t)length * sizeof(wchar_t)) : NULL;
    if (!wide || !MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, length)) {
        fail("audio: the path is not UTF-8", HRESULT_FROM_WIN32(GetLastError()));
        goto done;
    }
    hr = MFCreateSourceReaderFromURL(wide, NULL, &reader);
    if (FAILED(hr)) { fail("audio: cannot open the file", hr); goto done; }
    IMFSourceReader_SetStreamSelection(reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    IMFSourceReader_SetStreamSelection(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    hr = MFCreateMediaType(&want);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(want, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(want, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_SetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, want);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_GetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &got);
    if (FAILED(hr)) { fail("audio: cannot decode the file to float", hr); goto done; }
    IMFMediaType_GetUINT32(got, &MF_MT_AUDIO_NUM_CHANNELS, &value);
    source_channels = (int)value;
    value = 0;
    IMFMediaType_GetUINT32(got, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &value);
    *rate = (int)value;
    if (source_channels <= 0 || *rate <= 0) { fail("audio: the file has no audio", E_FAIL); goto done; }
    count = source_channels >= 2 ? 2 : 1;
    capacity = 1 << 20;
    data = malloc(capacity * count * sizeof(float));
    for (;;) {
        DWORD flags = 0;
        IMFSample *sample = NULL;
        hr = IMFSourceReader_ReadSample(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, NULL, &sample);
        if (FAILED(hr)) {
            fail("audio: cannot decode the file", hr);
            free(data);
            data = NULL;
            goto done;
        }
        if (sample) {
            IMFMediaBuffer *buffer = NULL;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(sample, &buffer))) {
                BYTE *bytes = NULL;
                DWORD size = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(buffer, &bytes, NULL, &size))) {
                    const float *in = (const float *)bytes;
                    uint64_t n = size / (sizeof(float) * (uint64_t)source_channels);
                    while (capacity - have < n) {
                        capacity *= 2;
                        data = realloc(data, capacity * count * sizeof(float));
                    }
                    for (uint64_t i = 0; i < n; i++)
                        for (int c = 0; c < count; c++) data[(have + i) * count + c] = in[i * source_channels + c];
                    have += n;
                    IMFMediaBuffer_Unlock(buffer);
                }
                IMFMediaBuffer_Release(buffer);
            }
            IMFSample_Release(sample);
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    *frames = (int64_t)have;
    *channels = count;
done:
    if (got) IMFMediaType_Release(got);
    if (want) IMFMediaType_Release(want);
    if (reader) IMFSourceReader_Release(reader);
    free(wide);
    MFShutdown();
    if (com) CoUninitialize();
    return data;
}
