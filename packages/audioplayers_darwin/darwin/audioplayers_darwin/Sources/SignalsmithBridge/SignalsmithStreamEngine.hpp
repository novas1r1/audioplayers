// Platform-independent core of the iOS/macOS time-stretching player. Pure
// C++17 with no Apple dependency, so its logic can be unit tested anywhere
// (see test/stream_engine_test.cpp); SignalsmithStreamCore.mm wraps it with an
// AVAudioFile reader and a decoder thread.
//
// How it works
// ============
//
// Decoder thread                     Audio thread (render callback)
// --------------                     ------------------------------
// reader ──► chunk ring (SPSC) ──► pull n·rate frames ──► Signalsmith ──► output
//
// - Every chunk carries the seek *generation* it was decoded for, its source
//   frame, and flags for "first chunk after a loop wrap" and end of stream. A
//   seek bumps the requested generation; the renderer drops chunks of older
//   generations, the decoder repositions the reader.
// - The decoder wraps at the loop end itself, so the stretcher sees one
//   continuous stream: loops are gapless and sample-exact.
// - The renderer counts consumed input frames in `T` (the stretcher's input
//   timeline) and records which source frames each run of input came from
//   (`Record`). The audible source frame is the one fed `lag` input frames
//   ago: `lag = inputLatency + rate * outputLatency` while stretching, the
//   pending history replay while bypassing.
// - `history` keeps the most recent input indexed by T, so switching between
//   bypass and stretching never loses or repeats audio.
//
// Threads: control/status methods on any non-audio thread (atomics only),
// `produce` on the decoder thread, `render` on the audio thread (lock- and
// allocation-free).

#ifndef SIGNALSMITH_STREAM_ENGINE_HPP
#define SIGNALSMITH_STREAM_ENGINE_HPP

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "signalsmith-stretch/signalsmith-stretch.h"

namespace ssengine {

constexpr int kChunkFrames = 2048;
constexpr int kChunkCount = 32;     // ~1.5 s of read-ahead at 44.1 kHz
constexpr int kMaxOutBlock = 1024;  // render callbacks are split into blocks of this size
constexpr double kMinRate = 0.1;
constexpr double kMaxRate = 4.0;
constexpr double kMinPitch = 0.25;
constexpr double kMaxPitch = 4.0;
constexpr int kRecordCount = 256;

/// Output frames `outputOffset + k` play source frame
/// `sourceStartFrame + k * sourceFramesPerOutputFrame`. Same layout as the
/// Objective-C `SSRenderSegment`.
struct Segment {
  int32_t outputOffset;
  int32_t outputFrames;
  double sourceStartFrame;
  double sourceFramesPerOutputFrame;
};

struct Chunk {
  std::vector<float> samples;  // planar: channel c at [c * kChunkFrames]
  int frames = 0;
  int64_t sourceStart = 0;
  uint32_t generation = 0;
  bool wrap = false;  // first chunk after the decoder wrapped to the loop start
  bool eos = false;   // end-of-stream marker (frames == 0)
};

/// A run of consumed input: T range [t, t + length) played source frames
/// [source, source + length).
struct Record {
  int64_t t = 0;
  int64_t source = 0;
  int64_t length = 0;
  uint32_t wrapSeq = 0;
};

inline bool isOlderGeneration(uint32_t a, uint32_t b) {
  return static_cast<int32_t>(a - b) < 0;
}

inline int64_t nextPowerOfTwo(int64_t v) {
  int64_t p = 1;
  while (p < v) p <<= 1;
  return p;
}

enum class ProduceResult {
  produced,  // wrote a chunk (audio or end-of-stream marker)
  ringFull,  // renderer has not caught up; try again shortly
  idle,      // end of stream already delivered; nothing to do until a seek
};

class Engine {
 public:
  /// Allocates everything. Call once, before any other method.
  void configure(int channels, double sampleRate, int64_t length) {
    channels_ = std::max(1, channels);
    sampleRate_ = sampleRate;
    length_ = std::max<int64_t>(0, length);

    chunks_.resize(kChunkCount);
    for (auto &ch : chunks_) {
      ch.samples.assign(static_cast<size_t>(channels_) * kChunkFrames, 0.0f);
    }

    // Same preset as the Android JNI wrapper, so both platforms sound alike.
    stretch_.presetDefault(channels_, static_cast<float>(sampleRate));
    inLat_ = stretch_.inputLatency();
    outLat_ = stretch_.outputLatency();

    int maxSeek = seekLength(kMaxRate);
    scratchCapacity_ = 2 * maxSeek + static_cast<int>(kMaxOutBlock * kMaxRate) + 16;
    scratch_.assign(channels_, std::vector<float>(static_cast<size_t>(scratchCapacity_), 0.0f));
    scratchPtrs_.resize(channels_);
    for (int c = 0; c < channels_; ++c) scratchPtrs_[c] = scratch_[c].data();

    int64_t historySize = nextPowerOfTwo(2 * static_cast<int64_t>(maxSeek) +
                                         2 * static_cast<int64_t>(kMaxOutBlock * kMaxRate));
    history_.assign(channels_, std::vector<float>(static_cast<size_t>(historySize), 0.0f));
    historyMask_ = historySize - 1;

    blockPtrs_.resize(channels_);
    outBlockPtrs_.resize(channels_);
  }

  int channels() const { return channels_; }
  double sampleRate() const { return sampleRate_; }
  int64_t length() const { return length_; }
  int inputLatency() const { return inLat_; }
  int outputLatency() const { return outLat_; }

  // MARK: control (non-audio threads)

  void seek(int64_t frame) {
    int64_t clamped = std::max<int64_t>(0, std::min<int64_t>(frame, length_));
    seekTarget_.store(clamped, std::memory_order_relaxed);
    requestedGeneration_.fetch_add(1, std::memory_order_release);
  }

  void setRate(double r) {
    if (!std::isfinite(r)) return;
    rate_.store(std::min(kMaxRate, std::max(kMinRate, r)), std::memory_order_relaxed);
  }

  void setPitch(double p) {
    if (!std::isfinite(p)) return;
    pitch_.store(std::min(kMaxPitch, std::max(kMinPitch, p)), std::memory_order_relaxed);
  }

  /// [start, end); end <= start or a negative start clears the region.
  void setLoop(int64_t start, int64_t end) {
    // Disarm first, then publish start, then end with release: readers load
    // end with acquire, so a valid end always comes with its matching start.
    loopEnd_.store(-1, std::memory_order_release);
    if (start < 0 || end <= start) {
      loopStart_.store(-1, std::memory_order_relaxed);
      return;
    }
    loopStart_.store(start, std::memory_order_relaxed);
    loopEnd_.store(end, std::memory_order_release);
  }

  // MARK: status (non-audio threads)

  int64_t positionFrame() const {
    uint32_t requested = requestedGeneration_.load(std::memory_order_acquire);
    if (ackGeneration_.load(std::memory_order_acquire) != requested) {
      // The render callback has not picked the seek up yet (e.g. paused).
      return seekTarget_.load(std::memory_order_relaxed);
    }
    return position_.load(std::memory_order_relaxed);
  }

  uint64_t loopWrapCount() const { return wrapCount_.load(std::memory_order_relaxed); }

  bool hasEnded() const {
    int64_t requested =
        static_cast<int64_t>(requestedGeneration_.load(std::memory_order_acquire));
    return endedGeneration_.load(std::memory_order_acquire) == requested;
  }

  // MARK: decoder thread

  /// Decodes one chunk. `reader` provides `void seek(int64_t frame)` and
  /// `int read(float *const *dst, int frames)`, which fills `frames` frames
  /// (or fewer at the end; 0 = end of file) into planar `dst`.
  template <class Reader>
  ProduceResult produce(Reader &reader) {
    uint32_t g = requestedGeneration_.load(std::memory_order_acquire);
    if (!decPositioned_ || g != decGen_) {
      decGen_ = g;
      decPos_ = std::max<int64_t>(
          0, std::min<int64_t>(seekTarget_.load(std::memory_order_relaxed), length_));
      reader.seek(decPos_);
      decPositioned_ = true;
      decEosSent_ = false;
      decNextWrap_ = false;
    }
    if (decEosSent_) return ProduceResult::idle;
    uint64_t w = writeIndex_.load(std::memory_order_relaxed);
    if (w - readIndex_.load(std::memory_order_acquire) >= static_cast<uint64_t>(kChunkCount)) {
      return ProduceResult::ringFull;
    }

    Chunk &ch = chunks_[w % kChunkCount];
    for (int attempt = 0; attempt < 2; ++attempt) {
      int64_t ls = 0, le = 0;
      bool loopOn = loopRegion(ls, le) && ls < length_;
      if (loopOn && decPos_ >= le) {
        decPos_ = ls;
        reader.seek(decPos_);
        decNextWrap_ = true;
      }
      int want = kChunkFrames;
      if (loopOn && decPos_ < le) want = static_cast<int>(std::min<int64_t>(want, le - decPos_));

      for (int c = 0; c < channels_; ++c) blockPtrs_[c] = ch.samples.data() + c * kChunkFrames;
      int got = want > 0 ? reader.read(blockPtrs_.data(), want) : 0;
      if (got > 0) {
        ch.frames = got;
        ch.sourceStart = decPos_;
        ch.generation = decGen_;
        ch.wrap = decNextWrap_;
        ch.eos = false;
        writeIndex_.store(w + 1, std::memory_order_release);
        decNextWrap_ = false;
        decPos_ += got;
        return ProduceResult::produced;
      }
      if (loopOn && decPos_ > ls) {
        // The loop end lies past the real end of the file: wrap here instead.
        decPos_ = ls;
        reader.seek(decPos_);
        decNextWrap_ = true;
        continue;
      }
      break;
    }
    ch.frames = 0;
    ch.sourceStart = decPos_;
    ch.generation = decGen_;
    ch.wrap = false;
    ch.eos = true;
    writeIndex_.store(w + 1, std::memory_order_release);
    decEosSent_ = true;
    return ProduceResult::produced;
  }

  // MARK: audio thread

  /// Fills `frames` frames into the planar `out` buffers. Writes up to
  /// `maxSegments` click-mapping segments and returns how many it wrote.
  int render(float *const *out, uint32_t frames, Segment *segments, int maxSegments) {
    int segCount = 0;
    uint32_t done = 0;
    while (done < frames) {
      int n = static_cast<int>(std::min<uint32_t>(kMaxOutBlock, frames - done));
      for (int c = 0; c < channels_; ++c) outBlockPtrs_[c] = out[c] + done;
      int added = renderBlock(outBlockPtrs_, n, static_cast<int>(done), segments + segCount,
                              maxSegments - segCount);
      // Merge a block's first segment into the previous block's last one
      // when they continue each other (the usual case).
      if (added > 0 && segCount > 0) {
        Segment &prev = segments[segCount - 1];
        const Segment &next = segments[segCount];
        double prevEnd = prev.sourceStartFrame + prev.outputFrames * prev.sourceFramesPerOutputFrame;
        if (prev.outputOffset + prev.outputFrames == next.outputOffset &&
            std::fabs(prevEnd - next.sourceStartFrame) < 1.0 &&
            std::fabs(prev.sourceFramesPerOutputFrame - next.sourceFramesPerOutputFrame) < 1e-9) {
          prev.outputFrames += next.outputFrames;
          for (int i = 1; i < added; ++i) segments[segCount + i - 1] = segments[segCount + i];
          --added;
        }
      }
      segCount += added;
      done += static_cast<uint32_t>(n);
    }
    return segCount;
  }

 private:
  int channels_ = 1;
  double sampleRate_ = 0;
  int64_t length_ = 0;

  // Chunk ring (single producer: decoder, single consumer: renderer).
  std::vector<Chunk> chunks_;
  std::atomic<uint64_t> writeIndex_{0};
  std::atomic<uint64_t> readIndex_{0};

  // Control, written by the main thread.
  std::atomic<uint32_t> requestedGeneration_{0};
  std::atomic<int64_t> seekTarget_{0};
  std::atomic<double> rate_{1.0};
  std::atomic<double> pitch_{1.0};
  std::atomic<int64_t> loopStart_{-1};
  std::atomic<int64_t> loopEnd_{-1};

  // Status, written by the renderer.
  std::atomic<int64_t> position_{0};
  std::atomic<uint32_t> ackGeneration_{0};
  std::atomic<uint64_t> wrapCount_{0};
  std::atomic<int64_t> endedGeneration_{-1};

  // ---- decoder only ----
  uint32_t decGen_ = 0;
  int64_t decPos_ = 0;
  bool decPositioned_ = false;
  bool decEosSent_ = false;
  bool decNextWrap_ = false;
  std::vector<float *> blockPtrs_;

  // ---- renderer only ----
  signalsmith::stretch::SignalsmithStretch<float> stretch_;
  int inLat_ = 0;
  int outLat_ = 0;
  uint32_t renderGeneration_ = 0;
  bool seeking_ = true;  // waiting for the first audio of the current generation
  bool active_ = false;  // stretching (false = bypass)
  bool eosSeen_ = false;
  bool ended_ = false;
  int64_t eosT_ = 0;     // T at which the real audio of this generation ended
  int64_t T_ = 0;        // input frames consumed (the stretcher's input timeline)
  double lag_ = 0;       // input frames between T and what is audible
  double rateFrac_ = 0;  // fractional input frames carried between blocks
  double adoptedPitch_ = 1.0;
  int cursor_ = 0;       // read offset inside the chunk at readIndex
  uint32_t wrapSeq_ = 0;
  uint32_t audibleWrapSeq_ = 0;
  int64_t fallbackPosition_ = 0;  // reported until the first record exists

  Record records_[kRecordCount];
  int recordHead_ = 0;  // next slot to write
  int recordCount_ = 0;

  std::vector<std::vector<float>> history_;
  int64_t historyMask_ = 0;

  std::vector<std::vector<float>> scratch_;
  std::vector<float *> scratchPtrs_;
  int scratchCapacity_ = 0;
  std::vector<float *> outBlockPtrs_;

  int seekLength(double r) const { return inLat_ + static_cast<int>(std::ceil(r * outLat_)); }

  void popChunk() {
    uint64_t r = readIndex_.load(std::memory_order_relaxed);
    readIndex_.store(r + 1, std::memory_order_release);
    cursor_ = 0;
  }

  bool loopRegion(int64_t &start, int64_t &end) const {
    end = loopEnd_.load(std::memory_order_acquire);
    start = loopStart_.load(std::memory_order_relaxed);
    return start >= 0 && end > start;
  }

  void writeHistory(float *const *src, int offset, int64_t atT, int frames) {
    for (int c = 0; c < channels_; ++c) {
      float *h = history_[c].data();
      for (int i = 0; i < frames; ++i) h[(atT + i) & historyMask_] = src[c][offset + i];
    }
  }

  void readHistory(int64_t fromT, int frames, float *const *dst, int offset) const {
    for (int c = 0; c < channels_; ++c) {
      const float *h = history_[c].data();
      for (int i = 0; i < frames; ++i) dst[c][offset + i] = h[(fromT + i) & historyMask_];
    }
  }

  void addRecord(int64_t t, int64_t source, int64_t frames, bool startsWrap) {
    if (!startsWrap && recordCount_ > 0) {
      Record &last = records_[(recordHead_ + kRecordCount - 1) % kRecordCount];
      if (last.t + last.length == t && last.source + last.length == source &&
          last.wrapSeq == wrapSeq_) {
        last.length += frames;
        return;
      }
    }
    Record &r = records_[recordHead_];
    r.t = t;
    r.source = source;
    r.length = frames;
    r.wrapSeq = wrapSeq_;
    recordHead_ = (recordHead_ + 1) % kRecordCount;
    if (recordCount_ < kRecordCount) ++recordCount_;
  }

  const Record &recordAt(int i) const {  // 0 = oldest
    return records_[(recordHead_ - recordCount_ + i + 2 * kRecordCount) % kRecordCount];
  }

  /// Source frame (and its wrap sequence) fed at input time `t`.
  int64_t lookup(double t, uint32_t &seqOut) const {
    if (recordCount_ == 0) {
      seqOut = audibleWrapSeq_;
      return fallbackPosition_;
    }
    for (int i = recordCount_ - 1; i >= 0; --i) {
      const Record &r = recordAt(i);
      if (t >= static_cast<double>(r.t)) {
        seqOut = r.wrapSeq;
        double offset = std::min(t - static_cast<double>(r.t), static_cast<double>(r.length));
        return r.source + static_cast<int64_t>(offset);
      }
    }
    const Record &oldest = recordAt(0);
    seqOut = oldest.wrapSeq;
    return oldest.source;
  }

  /// Pulls up to `want` frames of the current generation from the ring into
  /// `dst` at `offset`, logging them in history and records. Drops stale
  /// chunks and, while a loop region is armed, frames at or beyond its end
  /// (read-ahead decoded before the region was set). Sets `eosSeen_` at the end
  /// of the stream.
  int pull(float *const *dst, int offset, int want) {
    int64_t ls = 0, le = 0;
    bool loopOn = loopRegion(ls, le);
    int got = 0;
    while (got < want) {
      uint64_t r = readIndex_.load(std::memory_order_relaxed);
      if (r >= writeIndex_.load(std::memory_order_acquire)) break;
      Chunk &ch = chunks_[r % kChunkCount];
      if (ch.generation != renderGeneration_) {
        if (isOlderGeneration(ch.generation, renderGeneration_)) {
          popChunk();
          continue;
        }
        break;  // decoded for a seek this render pass has not adopted yet
      }
      if (ch.eos) {
        if (!eosSeen_) {
          eosSeen_ = true;
          eosT_ = T_;
        }
        break;  // stays queued until the next seek makes it stale
      }
      int64_t src = ch.sourceStart + cursor_;
      int64_t avail = ch.frames - cursor_;
      if (loopOn) {
        if (src >= le) {
          popChunk();
          continue;
        }
        avail = std::min<int64_t>(avail, le - src);
      }
      int take = static_cast<int>(std::min<int64_t>(avail, want - got));
      bool startsWrap = cursor_ == 0 && ch.wrap;
      if (startsWrap) ++wrapSeq_;
      for (int c = 0; c < channels_; ++c) {
        std::memcpy(dst[c] + offset + got, ch.samples.data() + c * kChunkFrames + cursor_,
                    sizeof(float) * static_cast<size_t>(take));
      }
      writeHistory(dst, offset + got, T_, take);
      addRecord(T_, src, take, startsWrap);
      T_ += take;
      cursor_ += take;
      got += take;
      if (cursor_ >= ch.frames || (loopOn && ch.sourceStart + cursor_ >= le)) popChunk();
    }
    return got;
  }

  /// Frames of the current generation ready to pull (capped at `need`), and
  /// whether the end of the stream follows them.
  int available(int need, bool &eosOut) const {
    eosOut = false;
    int64_t ls = 0, le = 0;
    bool loopOn = loopRegion(ls, le);
    int64_t total = 0;
    uint64_t r = readIndex_.load(std::memory_order_relaxed);
    uint64_t w = writeIndex_.load(std::memory_order_acquire);
    int skipCursor = cursor_;
    for (; r < w && total < need; ++r) {
      const Chunk &ch = chunks_[r % kChunkCount];
      if (ch.generation != renderGeneration_) {
        if (isOlderGeneration(ch.generation, renderGeneration_)) {
          skipCursor = 0;
          continue;
        }
        break;
      }
      if (ch.eos) {
        eosOut = true;
        break;
      }
      int64_t start = ch.sourceStart + skipCursor;
      int64_t frames = ch.frames - skipCursor;
      if (loopOn) {
        frames = start >= le ? 0 : std::min<int64_t>(frames, le - start);
      }
      total += frames;
      skipCursor = 0;
    }
    return static_cast<int>(std::min<int64_t>(total, need));
  }

  /// Drops chunks decoded for an earlier seek generation. Must run while
  /// waiting for post-seek audio: a ring full of stale chunks would otherwise
  /// leave the decoder no room to deliver the new position.
  void dropStale() {
    while (true) {
      uint64_t r = readIndex_.load(std::memory_order_relaxed);
      if (r >= writeIndex_.load(std::memory_order_acquire)) break;
      if (!isOlderGeneration(chunks_[r % kChunkCount].generation, renderGeneration_)) break;
      popChunk();
    }
  }

  void adoptGeneration() {
    uint32_t g = requestedGeneration_.load(std::memory_order_acquire);
    if (g == renderGeneration_) return;
    renderGeneration_ = g;
    seeking_ = true;
    active_ = false;
    eosSeen_ = false;
    ended_ = false;
    lag_ = 0;
    rateFrac_ = 0;
    cursor_ = 0;
    recordCount_ = 0;
    wrapSeq_ = 0;
    audibleWrapSeq_ = 0;
    fallbackPosition_ = seekTarget_.load(std::memory_order_relaxed);
    ackGeneration_.store(g, std::memory_order_release);
  }

  void zeroOutput(float *const *out, int offset, int frames) const {
    for (int c = 0; c < channels_; ++c) {
      std::memset(out[c] + offset, 0, sizeof(float) * static_cast<size_t>(frames));
    }
  }

  void publish(double audibleT) {
    uint32_t seq = 0;
    int64_t pos = lookup(audibleT, seq);
    pos = std::max<int64_t>(0, std::min<int64_t>(pos, length_));
    position_.store(pos, std::memory_order_relaxed);
    if (seq > audibleWrapSeq_) {
      wrapCount_.fetch_add(seq - audibleWrapSeq_, std::memory_order_relaxed);
      audibleWrapSeq_ = seq;
    }
  }

  void markEnded() {
    ended_ = true;
    endedGeneration_.store(static_cast<int64_t>(renderGeneration_), std::memory_order_release);
  }

  /// Maps the block's audible input range [a0, a1) onto source segments.
  int segmentsFor(double a0, double a1, int n, int baseOffset, Segment *segs,
                  int maxSegs) const {
    if (n <= 0 || a1 <= a0 || maxSegs <= 0 || recordCount_ == 0) return 0;
    double step = (a1 - a0) / n;
    int count = 0;
    for (int i = 0; i < recordCount_ && count < maxSegs; ++i) {
      const Record &r = recordAt(i);
      double rStart = static_cast<double>(r.t);
      double rEnd = rStart + static_cast<double>(r.length);
      if (rEnd <= a0 || rStart >= a1) continue;
      double tStart = std::max(rStart, a0);
      double tEnd = std::min(rEnd, a1);
      int kStart = static_cast<int>(std::lround((tStart - a0) / step));
      int kEnd = std::min(static_cast<int>(std::lround((tEnd - a0) / step)), n);
      if (kEnd <= kStart) continue;
      Segment &s = segs[count++];
      s.outputOffset = baseOffset + kStart;
      s.outputFrames = kEnd - kStart;
      s.sourceStartFrame = static_cast<double>(r.source) + (tStart - rStart);
      s.sourceFramesPerOutputFrame = step;
    }
    return count;
  }

  /// Primes the stretcher so its next output starts exactly at the audible
  /// position: replays `lag_` frames of history, then pulls the rest of the
  /// seek length from the ring. Returns false (staying in bypass) when the
  /// stream ends before there is enough input.
  bool activate(double r) {
    int fromHistory = static_cast<int>(std::lround(lag_));
    int need = std::min(std::max(seekLength(r), fromHistory), scratchCapacity_);
    fromHistory = std::min(fromHistory, need);
    float **in = scratchPtrs_.data();
    if (fromHistory > 0) readHistory(T_ - fromHistory, fromHistory, in, 0);
    int got = eosSeen_ ? 0 : pull(in, fromHistory, need - fromHistory);
    int total = fromHistory + got;
    if (total < inLat_) {
      // Too close to the end to prime: drain in bypass instead. The frames
      // just pulled are in history, so bypass replays them from there.
      lag_ = total;
      return false;
    }
    if (total < need) {
      // Stream ended inside the priming window: pad with silence so the
      // stretcher is fully primed; the padding counts as consumed input.
      for (int c = 0; c < channels_; ++c) {
        std::memset(in[c] + total, 0, sizeof(float) * static_cast<size_t>(need - total));
      }
      writeHistory(in, total, T_, need - total);
      T_ += need - total;
      total = need;
    }
    stretch_.setTransposeFactor(static_cast<float>(adoptedPitch_));
    stretch_.outputSeek(in, total);
    lag_ = total;
    active_ = true;
    rateFrac_ = 0;
    return true;
  }

  /// Renders one block of at most kMaxOutBlock frames.
  int renderBlock(std::vector<float *> &outVec, int n, int baseOffset, Segment *segs,
                  int maxSegs) {
    float *const *out = outVec.data();
    adoptGeneration();
    dropStale();
    double r = std::min(kMaxRate, std::max(kMinRate, rate_.load(std::memory_order_relaxed)));
    double p = std::min(kMaxPitch, std::max(kMinPitch, pitch_.load(std::memory_order_relaxed)));
    bool wantActive = std::fabs(r - 1.0) > 1e-6 || std::fabs(p - 1.0) > 1e-6;
    if (p != adoptedPitch_) {
      adoptedPitch_ = p;
      if (active_) stretch_.setTransposeFactor(static_cast<float>(p));
    }

    if (ended_) {
      zeroOutput(out, 0, n);
      return 0;
    }

    if (seeking_) {
      bool eos = false;
      int need = wantActive ? seekLength(r) : n;
      int avail = available(need, eos);
      if (avail == 0 && eos) {
        zeroOutput(out, 0, n);
        publish(static_cast<double>(T_));
        markEnded();
        return 0;
      }
      if (avail < need && !eos) {
        // Still decoding after the seek: silence until enough audio arrived.
        zeroOutput(out, 0, n);
        publish(static_cast<double>(T_));
        return 0;
      }
      seeking_ = false;
      lag_ = 0;
      active_ = false;  // when stretching, the transition below primes it
    }

    if (wantActive && !active_) {
      activate(r);
    } else if (!wantActive && active_) {
      // Back to bypass: replay from history what the stretcher still held, so
      // the audible position continues without a jump.
      active_ = false;
      int64_t maxReplay = historyMask_ + 1 - kMaxOutBlock;
      lag_ = static_cast<double>(std::min<int64_t>(std::llround(lag_), maxReplay));
    }

    double a0 = static_cast<double>(T_) - lag_;

    if (active_) {
      rateFrac_ += n * r;
      int nIn = static_cast<int>(std::floor(rateFrac_));
      rateFrac_ -= nIn;
      nIn = std::min(nIn, scratchCapacity_);
      float **in = scratchPtrs_.data();
      int got = eosSeen_ ? 0 : pull(in, 0, nIn);
      if (got < nIn) {
        if (eosSeen_) {
          // Feed silence to drain the stretcher's tail.
          for (int c = 0; c < channels_; ++c) {
            std::memset(in[c] + got, 0, sizeof(float) * static_cast<size_t>(nIn - got));
          }
          writeHistory(in, got, T_, nIn - got);
          T_ += nIn - got;
        } else if (got == 0) {
          // Decoder underrun: keep the stretcher's state, output silence.
          zeroOutput(out, 0, n);
          publish(a0);
          return 0;
        } else {
          nIn = got;  // short block: a brief tempo wobble instead of a dropout
        }
      }
      stretch_.process(in, nIn, out, n);
      lag_ = inLat_ + r * outLat_;
      if (eosSeen_ && static_cast<double>(T_) - lag_ >= static_cast<double>(eosT_)) markEnded();
    } else {
      int replay = static_cast<int>(std::min<double>(lag_, n));
      if (replay > 0) {
        readHistory(T_ - static_cast<int64_t>(std::llround(lag_)), replay, out, 0);
        lag_ -= replay;
        if (lag_ < 0.5) lag_ = 0;
      }
      int got = (eosSeen_ || replay >= n) ? 0 : pull(out, replay, n - replay);
      int filled = replay + got;
      if (filled < n) zeroOutput(out, filled, n - filled);
      if (filled == 0 && !eosSeen_) {
        publish(a0);  // decoder underrun
        return 0;
      }
      if (eosSeen_ && lag_ == 0) markEnded();
    }

    double a1 = static_cast<double>(T_) - lag_;
    publish(a1);
    return segmentsFor(a0, a1, n, baseOffset, segs, maxSegs);
  }
};

}  // namespace ssengine

#endif  // SIGNALSMITH_STREAM_ENGINE_HPP
