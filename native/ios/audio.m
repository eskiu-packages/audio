// <audio/device> on iOS (a RemoteIO audio unit) and macOS (the default output unit; native/macos
// includes this file): the unit pulls stereo float frames from a ring the app fills
// (audio_native_write). The ring (../ring.h) takes no lock.
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#import <AVFoundation/AVFoundation.h>
#endif
#import <AudioToolbox/AudioToolbox.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "../ring.h"

typedef struct {
    AudioUnit unit;
    int rate, mix_with_others, ignore_silent;
    EskRing ring;
    int running;   // the app wants sound: an interruption stops the unit, not this
    int interrupted;   // stopped by the system, to be started again
    CFTypeRef observers;
} EskAudio;

static char audio_error[256];

static const char *fail(const char *what, OSStatus status) {
    snprintf(audio_error, sizeof audio_error, "%s (OSStatus %d)", what, (int)status);
    return audio_error;
}

const char *audio_native_error(void) { return audio_error; }

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *stamp, UInt32 bus,
                       UInt32 frames, AudioBufferList *io) {
    ring_read(&((EskAudio *)ref)->ring, io->mBuffers[0].mData, frames);
    return noErr;
}

// The session: mix_with_others lets other apps' sound go on; ignore_silent plays with the
// ringer switch on silent (the Playback category) instead of muting (Ambient / SoloAmbient).
// A Mac has no session: its output always mixes.
static void configure_session(int rate, int mix_with_others, int ignore_silent) {
#if !TARGET_OS_IPHONE
    (void)rate;
    (void)mix_with_others;
    (void)ignore_silent;
#else
    AVAudioSession *session = AVAudioSession.sharedInstance;
    AVAudioSessionCategory category = ignore_silent ? AVAudioSessionCategoryPlayback
        : (mix_with_others ? AVAudioSessionCategoryAmbient : AVAudioSessionCategorySoloAmbient);
    AVAudioSessionCategoryOptions options = ignore_silent && mix_with_others ? AVAudioSessionCategoryOptionMixWithOthers : 0;
    [session setCategory:category withOptions:options error:nil];
    [session setPreferredSampleRate:rate error:nil];
    [session setActive:YES error:nil];
#endif
}

// Makes the output unit and starts it when the app wants sound; 0 with audio_error set when it
// cannot.
static int open_unit(EskAudio *a) {
#if TARGET_OS_IPHONE
    AudioComponentDescription desc = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO, kAudioUnitManufacturer_Apple, 0, 0};
#else
    AudioComponentDescription desc = {kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0};
#endif
    AudioComponent component = AudioComponentFindNext(NULL, &desc);
    OSStatus status = component ? AudioComponentInstanceNew(component, &a->unit) : -1;
    if (status != noErr) { a->unit = NULL; fail("audio: no output unit", status); return 0; }
    AudioStreamBasicDescription format = {0};
    format.mSampleRate = a->rate;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    format.mChannelsPerFrame = 2;
    format.mBitsPerChannel = 32;
    format.mBytesPerFrame = 8;
    format.mFramesPerPacket = 1;
    format.mBytesPerPacket = 8;
    status = AudioUnitSetProperty(a->unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof format);
    if (status != noErr) { fail("audio: stream format", status); goto failed; }
    AURenderCallbackStruct callback = {render, a};
    status = AudioUnitSetProperty(a->unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof callback);
    if (status != noErr) { fail("audio: render callback", status); goto failed; }
    status = AudioUnitInitialize(a->unit);
    if (status != noErr) { fail("audio: initialize", status); goto failed; }
    if (a->running) status = AudioOutputUnitStart(a->unit);
    if (status != noErr) { fail("audio: start", status); goto failed; }
    return 1;
failed:
    AudioComponentInstanceDispose(a->unit);
    a->unit = NULL;
    return 0;
}

static void close_unit(EskAudio *a) {
    if (!a->unit) return;
    AudioOutputUnitStop(a->unit);
    AudioUnitUninitialize(a->unit);
    AudioComponentInstanceDispose(a->unit);
    a->unit = NULL;
}

// Starts the unit, made again if it is gone; 0 when it cannot.
static int start_unit(EskAudio *a) {
#if TARGET_OS_IPHONE
    [AVAudioSession.sharedInstance setActive:YES error:nil];
#endif
    if (!a->unit) return open_unit(a);
    AudioOutputUnitStop(a->unit);
    return AudioOutputUnitStart(a->unit) == noErr;
}

// A call, an alarm or Siri takes the output and stops the unit: it starts again when the system
// gives it back (which it may not say: then when the app is active again), unless the app paused
// it. When the media services restart, every unit made before is dead: a new one is made.
static void watch_session(EskAudio *a) {
#if TARGET_OS_IPHONE
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    AVAudioSession *session = AVAudioSession.sharedInstance;
    // Still interrupted when the system refuses to start it, as it may in the background.
    void (^again)(void) = ^{ a->interrupted = a->running && !start_unit(a); };
    id broken = [center addObserverForName:AVAudioSessionInterruptionNotification object:session queue:nil usingBlock:^(NSNotification *note) {
        NSUInteger type = [note.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue];
        if (type == AVAudioSessionInterruptionTypeBegan) a->interrupted = 1; else again();
    }];
    id active = [center addObserverForName:@"UIApplicationDidBecomeActiveNotification" object:nil queue:nil usingBlock:^(NSNotification *note) {
        if (a->interrupted) again();
    }];
    id reset = [center addObserverForName:AVAudioSessionMediaServicesWereResetNotification object:session queue:nil usingBlock:^(NSNotification *note) {
        close_unit(a);
        configure_session(a->rate, a->mix_with_others, a->ignore_silent);
        a->interrupted = !open_unit(a);
    }];
    a->observers = CFBridgingRetain(@[broken, active, reset]);
#else
    (void)a;
#endif
}

// game (the stream's Android usage) has no Apple counterpart.
void *audio_native_open(int rate, int buffer_frames, int mix_with_others, int ignore_silent, int game) {
    (void)game;
    audio_error[0] = 0;
    configure_session(rate, mix_with_others, ignore_silent);
    EskAudio *a = calloc(1, sizeof *a);
    a->rate = rate;
    a->mix_with_others = mix_with_others;
    a->ignore_silent = ignore_silent;
    a->running = 1;
    ring_open(&a->ring, buffer_frames);
    if (!open_unit(a)) {
        free(a->ring.data);
        free(a);
        return NULL;
    }
    watch_session(a);
    return a;
}

int audio_native_write(void *handle, const float *samples, int frames) {
    return ring_write(&((EskAudio *)handle)->ring, samples, frames);
}

int audio_native_queued(void *handle) { return ring_queued(&((EskAudio *)handle)->ring); }

int audio_native_capacity(void *handle) { return (int)((EskAudio *)handle)->ring.capacity; }

void audio_native_pause(void *handle) {
    EskAudio *a = handle;
    if (a->running && a->unit) AudioOutputUnitStop(a->unit);
    a->running = 0;
}

void audio_native_resume(void *handle) {
    EskAudio *a = handle;
    if (a->running && !a->interrupted) return;
    a->running = 1;
    a->interrupted = !start_unit(a);
}

void audio_native_clear(void *handle) { ring_clear(&((EskAudio *)handle)->ring); }

void audio_native_close(void *handle) {
    EskAudio *a = handle;
#if TARGET_OS_IPHONE
    NSArray *observers = CFBridgingRelease(a->observers);
    for (id observer in observers) [NSNotificationCenter.defaultCenter removeObserver:observer];
#endif
    close_unit(a);
    free(a->ring.data);
    free(a);
}

// Decodes a whole file the system reads (MP3, AAC / M4A, CAF, AIFF, WAV, FLAC) to interleaved
// float frames, one or two channels, at the file's rate; the caller frees the frames. NULL
// with audio_native_error() set when it cannot.
float *audio_native_decode(const char *path, int64_t *frames, int *channels, int *rate) {
    audio_error[0] = 0;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    ExtAudioFileRef file = NULL;
    OSStatus status = ExtAudioFileOpenURL(url, &file);
    CFRelease(url);
    if (status != noErr) { fail("audio: cannot open the file", status); return NULL; }
    AudioStreamBasicDescription source;
    UInt32 size = sizeof source;
    ExtAudioFileGetProperty(file, kExtAudioFileProperty_FileDataFormat, &size, &source);
    SInt64 length = 0;
    size = sizeof length;
    ExtAudioFileGetProperty(file, kExtAudioFileProperty_FileLengthFrames, &size, &length);
    int count = source.mChannelsPerFrame >= 2 ? 2 : 1;
    AudioStreamBasicDescription client = {0};
    client.mSampleRate = source.mSampleRate;
    client.mFormatID = kAudioFormatLinearPCM;
    client.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    client.mChannelsPerFrame = count;
    client.mBitsPerChannel = 32;
    client.mBytesPerFrame = 4 * count;
    client.mFramesPerPacket = 1;
    client.mBytesPerPacket = 4 * count;
    status = ExtAudioFileSetProperty(file, kExtAudioFileProperty_ClientDataFormat, sizeof client, &client);
    if (status != noErr) { ExtAudioFileDispose(file); fail("audio: cannot convert the file", status); return NULL; }
    uint64_t capacity = length > 0 ? (uint64_t)length + 4096 : 1 << 20;
    float *data = malloc(capacity * count * sizeof(float));
    uint64_t have = 0;
    for (;;) {
        if (capacity - have < 4096) {
            capacity *= 2;
            data = realloc(data, capacity * count * sizeof(float));
        }
        AudioBufferList list;
        list.mNumberBuffers = 1;
        list.mBuffers[0].mNumberChannels = count;
        list.mBuffers[0].mDataByteSize = (UInt32)((capacity - have) * count * sizeof(float));
        list.mBuffers[0].mData = data + have * count;
        UInt32 read = (UInt32)(capacity - have);
        status = ExtAudioFileRead(file, &read, &list);
        if (status != noErr) { ExtAudioFileDispose(file); free(data); fail("audio: cannot decode the file", status); return NULL; }
        if (read == 0) break;
        have += read;
    }
    ExtAudioFileDispose(file);
    *frames = (int64_t)have;
    *channels = count;
    *rate = (int)source.mSampleRate;
    return data;
}
