#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// One stretch of a rendered output block whose frames map linearly onto the
/// source file: output frame `outputOffset + k` plays source frame
/// `sourceStartFrame + k * sourceFramesPerOutputFrame`. A block usually yields
/// one segment; a loop wrap or seek inside the block splits it. Used to place
/// metronome clicks on the audible source timeline.
typedef struct {
  int32_t outputOffset;
  int32_t outputFrames;
  double sourceStartFrame;
  double sourceFramesPerOutputFrame;
} SSRenderSegment;

/// Streaming playback core: decodes a local audio file on a background thread
/// and renders it, time-stretched and pitch-shifted by Signalsmith Stretch,
/// from a real-time audio callback. This is the iOS/macOS analog of the
/// Android ExoPlayer + `SignalsmithAudioProcessor` chain: the source is read at
/// 1.0x and *all* tempo and pitch change happens in the stretcher, so both
/// platforms sound the same.
///
/// Threads:
/// - Control methods and status properties: any thread except the audio thread
///   (in practice the main thread). They only touch atomics.
/// - `-renderToBufferList:...`: the audio thread only. Lock-free and
///   allocation-free.
/// - The decoder thread is internal; it starts in the initializer and stops in
///   `-shutdown` (or on dealloc).
///
/// Behaviour:
/// - At rate 1.0 and pitch 1.0 the stretcher is bypassed: the audio is passed
///   through untouched, with no added latency (as on Android).
/// - Seeks and the switch from bypass to stretching prime the stretcher with
///   `outputSeek`, so playback resumes without a silent gap.
/// - The loop region is gapless and sample-exact: the decoder wraps at the
///   loop end itself, so the stretcher sees one continuous stream.
@interface SignalsmithStreamCore : NSObject

/// Opens `fileURL` (a local file AVAudioFile can read) and starts decoding from
/// frame 0. Fails when the file cannot be opened or has no audio.
- (nullable instancetype)initWithFileURL:(NSURL *)fileURL
                                   error:(NSError *_Nullable *_Nullable)error
    NS_SWIFT_NAME(init(fileURL:));
- (instancetype)init NS_UNAVAILABLE;

/// Deinterleaved float32 format the render callback produces (the file's
/// sample rate and channel count).
@property(nonatomic, readonly) AVAudioFormat *processingFormat;
@property(nonatomic, readonly) double sampleRate;
@property(nonatomic, readonly) int channelCount;
/// Length of the file in frames, as AVAudioFile reports it.
@property(nonatomic, readonly) int64_t lengthFrames;

// MARK: control (non-audio threads)

/// Jumps to `frame` (clamped to the file). Takes effect within one render
/// callback; `positionFrame` reports the target immediately.
- (void)seekToFrame:(int64_t)frame NS_SWIFT_NAME(seek(toFrame:));
/// Tempo multiplier: 1.0 = normal, 0.5 = half speed. Clamped to [0.1, 4].
- (void)setRate:(double)rate NS_SWIFT_NAME(setRate(_:));
/// Pitch as a frequency multiplier: 1.0 = unchanged, 2.0 = +1 octave.
/// Clamped to [0.25, 4].
- (void)setPitch:(double)pitch NS_SWIFT_NAME(setPitch(_:));
/// Arms the loop region [startFrame, endFrame). `endFrame <= startFrame` or a
/// negative start clears it.
- (void)setLoopStartFrame:(int64_t)startFrame
                 endFrame:(int64_t)endFrame NS_SWIFT_NAME(setLoop(startFrame:endFrame:));
/// Stops the decoder thread and waits for it. Idempotent. Call after the audio
/// engine stopped calling `-renderToBufferList:...`.
- (void)shutdown;

// MARK: status (non-audio threads)

/// Source frame currently audible (latency-compensated while stretching).
@property(nonatomic, readonly) int64_t positionFrame;
/// Increments each time a loop wrap becomes audible.
@property(nonatomic, readonly) uint64_t loopWrapCount;
/// True once the current playback position has played to the end of the file
/// (and the stretcher's tail has drained). Cleared by the next seek.
@property(nonatomic, readonly) BOOL hasEnded;

// MARK: audio thread

/// Fills `bufferList` (deinterleaved float32, `channelCount` buffers) with
/// `frames` frames. Writes up to `maxSegments` click-mapping segments and
/// returns how many it wrote. Real-time safe.
- (int)renderToBufferList:(AudioBufferList *)bufferList
                   frames:(uint32_t)frames
                 segments:(SSRenderSegment *)segments
              maxSegments:(int)maxSegments
    NS_SWIFT_NAME(render(bufferList:frames:segments:maxSegments:));

@end

NS_ASSUME_NONNULL_END
