#import "SignalsmithStreamCore.h"

#include <pthread.h>
#include <pthread/qos.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <thread>

#include "SignalsmithStreamEngine.hpp"

static_assert(sizeof(SSRenderSegment) == sizeof(ssengine::Segment),
              "SSRenderSegment must mirror ssengine::Segment");
static_assert(offsetof(SSRenderSegment, sourceStartFrame) ==
                  offsetof(ssengine::Segment, sourceStartFrame),
              "SSRenderSegment must mirror ssengine::Segment");

namespace {

/// `ssengine::Engine::produce` reader over an AVAudioFile.
struct AVAudioFileReader {
  AVAudioFile *file;
  AVAudioPCMBuffer *buffer;
  int channels;

  void seek(int64_t frame) { file.framePosition = frame; }

  int read(float *const *dst, int frames) {
    buffer.frameLength = 0;
    NSError *error = nil;
    if (![file readIntoBuffer:buffer frameCount:(AVAudioFrameCount)frames error:&error]) {
      return 0;  // read errors end the stream, like a truncated file
    }
    int got = (int)buffer.frameLength;
    float *const *src = buffer.floatChannelData;
    for (int c = 0; c < channels; ++c) {
      std::memcpy(dst[c], src[c], sizeof(float) * (size_t)got);
    }
    return got;
  }
};

void decoderLoop(ssengine::Engine *engine, std::atomic<bool> *stop, AVAudioFile *file,
                 AVAudioPCMBuffer *buffer) {
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
  AVAudioFileReader reader{file, buffer, engine->channels()};
  while (!stop->load(std::memory_order_acquire)) {
    ssengine::ProduceResult result;
    @autoreleasepool {
      result = engine->produce(reader);
    }
    switch (result) {
      case ssengine::ProduceResult::produced:
        break;  // keep filling
      case ssengine::ProduceResult::ringFull:
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        break;
      case ssengine::ProduceResult::idle:
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        break;
    }
  }
}

}  // namespace

@implementation SignalsmithStreamCore {
  std::unique_ptr<ssengine::Engine> _engine;
  std::atomic<bool> _stop;
  std::thread _decoder;
  AVAudioFile *_file;
  AVAudioFormat *_format;
}

- (nullable instancetype)initWithFileURL:(NSURL *)fileURL error:(NSError **)error {
  self = [super init];
  if (!self) return nil;
  _stop.store(false);

  AVAudioFile *file = [[AVAudioFile alloc] initForReading:fileURL error:error];
  if (!file) return nil;
  AVAudioFormat *format = file.processingFormat;
  int channels = (int)format.channelCount;
  // More than 8 channels: the render path uses a fixed stack array, and such
  // files are better served by the AVPlayer fallback anyway.
  if (channels <= 0 || channels > 8 || format.sampleRate <= 0 || file.length <= 0 ||
      format.commonFormat != AVAudioPCMFormatFloat32 || format.isInterleaved) {
    if (error) {
      *error = [NSError
          errorWithDomain:@"SignalsmithStreamCore"
                     code:1
                 userInfo:@{NSLocalizedDescriptionKey : @"Unsupported or empty audio file"}];
    }
    return nil;
  }
  AVAudioPCMBuffer *buffer =
      [[AVAudioPCMBuffer alloc] initWithPCMFormat:format
                                    frameCapacity:(AVAudioFrameCount)ssengine::kChunkFrames];
  if (!buffer) {
    if (error) {
      *error = [NSError
          errorWithDomain:@"SignalsmithStreamCore"
                     code:2
                 userInfo:@{NSLocalizedDescriptionKey : @"Could not allocate the decode buffer"}];
    }
    return nil;
  }

  _file = file;
  _format = format;
  _engine = std::make_unique<ssengine::Engine>();
  _engine->configure(channels, format.sampleRate, file.length);
  _decoder = std::thread(decoderLoop, _engine.get(), &_stop, file, buffer);
  return self;
}

- (void)dealloc {
  [self shutdown];
}

- (AVAudioFormat *)processingFormat {
  return _format;
}

- (double)sampleRate {
  return _engine->sampleRate();
}

- (int)channelCount {
  return _engine->channels();
}

- (int64_t)lengthFrames {
  return _engine->length();
}

- (void)seekToFrame:(int64_t)frame {
  _engine->seek(frame);
}

- (void)setRate:(double)rate {
  _engine->setRate(rate);
}

- (void)setPitch:(double)pitch {
  _engine->setPitch(pitch);
}

- (void)setLoopStartFrame:(int64_t)startFrame endFrame:(int64_t)endFrame {
  _engine->setLoop(startFrame, endFrame);
}

- (void)shutdown {
  _stop.store(true, std::memory_order_release);
  if (_decoder.joinable()) _decoder.join();
}

- (int64_t)positionFrame {
  return _engine->positionFrame();
}

- (uint64_t)loopWrapCount {
  return _engine->loopWrapCount();
}

- (BOOL)hasEnded {
  return _engine->hasEnded();
}

- (int)renderToBufferList:(AudioBufferList *)bufferList
                   frames:(uint32_t)frames
                 segments:(SSRenderSegment *)segments
              maxSegments:(int)maxSegments {
  int channels = _engine->channels();
  // The source node renders in the file's processing format: deinterleaved,
  // one buffer per channel. Anything else is silenced rather than guessed at.
  if ((int)bufferList->mNumberBuffers != channels) {
    for (UInt32 b = 0; b < bufferList->mNumberBuffers; ++b) {
      if (bufferList->mBuffers[b].mData) {
        std::memset(bufferList->mBuffers[b].mData, 0, bufferList->mBuffers[b].mDataByteSize);
      }
    }
    return 0;
  }
  float *out[8];  // init rejects files with more than 8 channels
  for (int c = 0; c < channels; ++c) {
    out[c] = (float *)bufferList->mBuffers[c].mData;
    if (!out[c] || bufferList->mBuffers[c].mDataByteSize < frames * sizeof(float)) return 0;
  }
  return _engine->render(out, frames, reinterpret_cast<ssengine::Segment *>(segments),
                         maxSegments);
}

@end
