// Unit tests for ssengine::Engine (SignalsmithStreamEngine.hpp): the
// platform-independent core of the iOS/macOS time-stretching player.
// Not a SwiftPM target; build and run with any C++17 compiler:
//
//   clang++ -std=c++17 -O2 -I../../Sources/SignalsmithBridge \
//     -I../../Sources/SignalsmithBridge/vendor stream_engine_test.cpp -o stream_engine_test
//   ./stream_engine_test
//
// MSVC: cl /std:c++17 /O2 /EHsc /I..\..\Sources\SignalsmithBridge
//         /I..\..\Sources\SignalsmithBridge\vendor stream_engine_test.cpp

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "SignalsmithStreamEngine.hpp"

using ssengine::Engine;
using ssengine::ProduceResult;
using ssengine::Segment;

namespace {

int failures = 0;

#define CHECK(cond, ...)                                       \
  do {                                                         \
    if (!(cond)) {                                             \
      ++failures;                                              \
      std::printf("  FAIL %s:%d: %s — ", __FILE__, __LINE__, #cond); \
      std::printf(__VA_ARGS__);                                \
      std::printf("\n");                                       \
    }                                                          \
  } while (0)

constexpr double kSampleRate = 44100;

/// Source whose sample at frame f encodes f (bypass tests compare exactly),
/// or a 441 Hz sine (stretch tests need real signal; 441 Hz repeats every
/// 100 frames, so loops of a multiple of 100 frames splice in phase).
struct TestReader {
  int channels;
  int64_t length;
  bool sine;
  int64_t pos = 0;

  float sample(int c, int64_t f) const {
    if (sine) return 0.5f * static_cast<float>(std::sin(2 * 3.14159265358979323846 * 441 * f / kSampleRate));
    return static_cast<float>(f % 100000) / 100000.0f + 0.25f * c;
  }
  void seek(int64_t f) { pos = f; }
  int read(float *const *dst, int frames) {
    int n = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(frames, length - pos)));
    for (int c = 0; c < channels; ++c)
      for (int i = 0; i < n; ++i) dst[c][i] = sample(c, pos + i);
    pos += n;
    return n;
  }
};

/// Engine plus a synchronous "decoder": fills the ring before every render,
/// as a decoder that always keeps up would.
struct Harness {
  Engine engine;
  TestReader reader;
  std::vector<std::vector<float>> out;
  std::vector<float *> outPtrs;
  Segment segs[8];
  int segCount = 0;

  Harness(int channels, int64_t length, bool sine) : reader{channels, length, sine} {
    engine.configure(channels, kSampleRate, length);
    out.assign(channels, std::vector<float>(4096));
    outPtrs.resize(channels);
    for (int c = 0; c < channels; ++c) outPtrs[c] = out[c].data();
  }

  void fill() {
    for (int i = 0; i < 64; ++i) {
      if (engine.produce(reader) != ProduceResult::produced) break;
    }
  }

  void render(int frames) {
    fill();
    segCount = engine.render(outPtrs.data(), static_cast<uint32_t>(frames), segs, 8);
  }

  bool finite(int frames) const {
    for (auto &ch : out)
      for (int i = 0; i < frames; ++i)
        if (!std::isfinite(ch[i])) return false;
    return true;
  }

  double rms(int frames) const {
    double sum = 0;
    for (int i = 0; i < frames; ++i) sum += out[0][i] * out[0][i];
    return std::sqrt(sum / frames);
  }
};

void testBypassPlaysSourceExactly() {
  std::puts("bypass plays the source sample-exactly and ends");
  Harness h(2, 50000, false);
  int64_t expected = 0;
  bool ok = true;
  for (int block = 0; block < 120 && !h.engine.hasEnded(); ++block) {
    h.render(512);
    for (int i = 0; i < 512 && expected < 50000; ++i, ++expected) {
      for (int c = 0; c < 2; ++c) {
        if (h.out[c][i] != h.reader.sample(c, expected)) ok = false;
      }
    }
    if (expected < 50000) {
      CHECK(h.engine.positionFrame() == expected, "pos %lld expected %lld",
            (long long)h.engine.positionFrame(), (long long)expected);
    }
  }
  CHECK(ok, "output differs from source");
  CHECK(h.engine.hasEnded(), "did not end");
  CHECK(h.engine.positionFrame() == 50000, "end position %lld",
        (long long)h.engine.positionFrame());
}

void testSeekInBypass() {
  std::puts("seek in bypass lands exactly and reports the target at once");
  Harness h(1, 200000, false);
  h.render(512);
  h.engine.seek(123456);
  CHECK(h.engine.positionFrame() == 123456, "pre-render pos %lld",
        (long long)h.engine.positionFrame());
  // The ring is still full of pre-seek read-ahead: the first callback drops it
  // and stays silent while the decoder refills from the new position.
  h.render(512);
  CHECK(h.out[0][0] == 0.0f && h.out[0][511] == 0.0f, "refill block not silent");
  CHECK(h.engine.positionFrame() == 123456, "pos during refill %lld",
        (long long)h.engine.positionFrame());
  h.render(512);
  CHECK(h.out[0][0] == h.reader.sample(0, 123456), "first sample after seek %f",
        h.out[0][0]);
  CHECK(h.engine.positionFrame() == 123456 + 512, "pos %lld",
        (long long)h.engine.positionFrame());
  CHECK(h.segCount == 1 && h.segs[0].sourceStartFrame == 123456 &&
            h.segs[0].sourceFramesPerOutputFrame == 1.0,
        "segment %d %f %f", h.segCount, h.segs[0].sourceStartFrame,
        h.segs[0].sourceFramesPerOutputFrame);
}

void testGaplessLoopInBypass() {
  std::puts("loop region in bypass is gapless and counts wraps");
  Harness h(1, 200000, false);
  h.engine.setLoop(1000, 5000);
  int64_t expected = 0;
  bool ok = true;
  for (int block = 0; block < 40; ++block) {
    h.render(512);
    for (int i = 0; i < 512; ++i) {
      if (h.out[0][i] != h.reader.sample(0, expected)) ok = false;
      ++expected;
      if (expected == 5000) expected = 1000;
    }
  }
  CHECK(ok, "looped output differs from expected sequence");
  // 40*512 = 20480 frames: first pass 5000, then 4000 per pass -> 3 full wraps
  // (at 5000, 9000, 13000, 17000 output frames -> 4 wraps).
  CHECK(h.engine.loopWrapCount() == 4, "wraps %llu", (unsigned long long)h.engine.loopWrapCount());
  int64_t pos = h.engine.positionFrame();
  CHECK(pos >= 1000 && pos < 5000, "pos %lld outside loop", (long long)pos);
}

void testLoopSetWhilePastEnd() {
  std::puts("arming a loop behind the playhead plays on (as on Android)");
  Harness h(1, 400000, false);
  for (int i = 0; i < 40; ++i) h.render(1024);  // ~41k frames in, read-ahead further
  h.engine.setLoop(2000, 8000);
  int64_t expected = 40 * 1024;
  bool ok = true;
  for (int block = 0; block < 40; ++block) {
    h.render(1024);
    for (int i = 0; i < 1024; ++i, ++expected)
      if (h.out[0][i] != h.reader.sample(0, expected)) ok = false;
  }
  CHECK(ok, "output not continuous after arming a loop behind the playhead");
  CHECK(h.engine.loopWrapCount() == 0, "wraps %llu", (unsigned long long)h.engine.loopWrapCount());
}

/// Renders `blocks` bypass blocks of 512 and checks every output sample
/// against the expected source sequence, wrapping [ls, le) when le > 0.
/// Returns false at the first mismatch (a jump, repeat or dropout).
bool playsExactly(Harness &h, int64_t &expected, int blocks, int64_t ls, int64_t le) {
  for (int block = 0; block < blocks; ++block) {
    h.render(512);
    for (int i = 0; i < 512; ++i) {
      if (le > 0 && expected == le) expected = ls;
      if (h.out[0][i] != h.reader.sample(0, expected)) {
        std::printf("  mismatch at block %d frame %d: expected source %lld\n", block, i,
                    (long long)expected);
        return false;
      }
      ++expected;
    }
  }
  return true;
}

void testExtendLoopAfterReadAheadWrapped() {
  std::puts("extending the loop end after the read-ahead wrapped continues to the new end");
  Harness h(1, 400000, false);
  h.engine.setLoop(1000, 20000);
  int64_t expected = 0;
  CHECK(playsExactly(h, expected, 36, 1000, 20000), "before the change");  // to 18432
  h.engine.setLoop(1000, 30000);
  // 18432 -> 30000 -> wrap to 1000 and on: gapless, exact.
  CHECK(playsExactly(h, expected, 40, 1000, 30000), "after extending");
  CHECK(h.engine.loopWrapCount() == 1, "wraps %llu", (unsigned long long)h.engine.loopWrapCount());
}

void testClearLoopAfterReadAheadWrapped() {
  std::puts("clearing the loop after the read-ahead wrapped plays straight on");
  Harness h(1, 400000, false);
  h.engine.setLoop(1000, 20000);
  int64_t expected = 0;
  CHECK(playsExactly(h, expected, 36, 1000, 20000), "before the change");
  h.engine.setLoop(-1, -1);
  CHECK(playsExactly(h, expected, 20, 0, 0), "after clearing");
  CHECK(h.engine.loopWrapCount() == 0, "wraps %llu", (unsigned long long)h.engine.loopWrapCount());
}

void testMoveLoopStartWhilePlaying() {
  std::puts("moving the loop start while playing wraps to the new start, gaplessly");
  Harness h(1, 400000, false);
  h.engine.setLoop(1000, 20000);
  int64_t expected = 0;
  CHECK(playsExactly(h, expected, 20, 1000, 20000), "before the change");  // to 10240
  h.engine.setLoop(5000, 20000);
  CHECK(playsExactly(h, expected, 40, 5000, 20000), "after moving the start");
}

void testExtendLoopWhileStretched() {
  std::puts("extending the loop at rate 0.75 keeps playing forward without a dropout");
  Harness h(1, 400000, true);
  h.engine.setRate(0.75);
  h.engine.setLoop(10000, 30000);
  // Far enough from the old end that the stretcher (~4.6k input frames of
  // latency at 0.75x) has not consumed the wrap yet.
  while (h.engine.positionFrame() < 20000) h.render(512);
  h.engine.setLoop(10000, 60000);
  int64_t prev = h.engine.positionFrame();
  bool forward = true, silent = false;
  for (int i = 0; i < 80; ++i) {  // ~30k source frames at 0.75x
    h.render(512);
    int64_t p = h.engine.positionFrame();
    if (p < prev) forward = false;
    if (h.rms(512) < 0.05) silent = true;
    prev = p;
  }
  CHECK(forward, "position jumped back after extending the loop");
  CHECK(!silent, "silent block after extending the loop");
  CHECK(prev > 30000, "pos %lld did not pass the old loop end", (long long)prev);
  CHECK(h.engine.loopWrapCount() == 0, "wraps %llu", (unsigned long long)h.engine.loopWrapCount());
}

void testShrinkLoopEndInsideTheCurrentChunk() {
  std::puts("pulling the loop end in just ahead of the playhead wraps there, gaplessly");
  Harness h(1, 400000, false);
  h.engine.setLoop(1000, 30000);
  int64_t expected = 0;
  CHECK(playsExactly(h, expected, 21, 1000, 30000), "before the change");  // to 10752
  // Inside the partly played chunk 10240..12288, one block ahead: the decoder
  // needs one callback to deliver the wrapped audio (a new end inside the
  // block being rendered underruns once).
  h.engine.setLoop(1000, 11500);
  CHECK(playsExactly(h, expected, 60, 1000, 11500), "after shrinking");
  CHECK(h.engine.loopWrapCount() >= 2, "wraps %llu", (unsigned long long)h.engine.loopWrapCount());
}

void testLoopChangedAfterTheWrapWasConsumed() {
  std::puts("changing the loop right after a wrap keeps the wrapped audio");
  Harness h(1, 400000, false);
  h.engine.setLoop(1000, 5100);
  int64_t expected = 0;
  CHECK(playsExactly(h, expected, 11, 1000, 5100), "before the change");  // just past the wrap
  h.engine.setLoop(1000, 8000);
  CHECK(playsExactly(h, expected, 40, 1000, 8000), "after the change");
}

void testSeekThenMoveLoop() {
  std::puts("seek into a new section, then move the loop there");
  Harness h(1, 400000, false);
  h.engine.setLoop(10000, 20000);
  for (int i = 0; i < 10; ++i) h.render(512);
  h.engine.seek(30000);
  h.render(512);  // adopts the seek
  h.fill();       // decoder runs with the old loop still armed
  h.engine.setLoop(30000, 40000);
  int64_t minPos = INT64_MAX;
  for (int i = 0; i < 40; ++i) {
    h.render(512);
    minPos = std::min<int64_t>(minPos, h.engine.positionFrame());
  }
  CHECK(minPos >= 30000, "played the old loop region (min pos %lld)", (long long)minPos);
  CHECK(h.engine.positionFrame() < 40000, "pos %lld", (long long)h.engine.positionFrame());
}

void testLoopBehindSeekWithFullRingDoesNotStall() {
  std::puts("arming a loop while the post-seek ring is full does not stall");
  Harness h(1, 400000, false);
  h.render(512);
  h.engine.seek(100000);
  h.segCount = h.engine.render(h.outPtrs.data(), 512, h.segs, 8);  // adopt, no decode
  h.fill();                                                        // ring full from 100000
  h.engine.setLoop(2000, 8000);
  double total = 0;
  for (int i = 0; i < 20; ++i) {
    h.render(512);
    total += h.rms(512);
  }
  CHECK(total > 0, "stuck in silence");
}

void testStretchedHalfSpeed() {
  std::puts("rate 0.5 advances the source at half speed with real output");
  Harness h(2, 44100 * 30, true);
  h.engine.setRate(0.5);
  h.render(1024);  // primes (outputSeek) and renders
  int64_t start = h.engine.positionFrame();
  CHECK(start >= 0 && start < 1024, "start %lld", (long long)start);
  double energy = 0;
  for (int i = 0; i < 200; ++i) {
    h.render(1024);
    CHECK(h.finite(1024), "non-finite output");
    energy += h.rms(1024);
  }
  int64_t pos = h.engine.positionFrame();
  double advanced = static_cast<double>(pos - start);
  CHECK(std::fabs(advanced - 200 * 1024 * 0.5) < 2048, "advanced %f", advanced);
  CHECK(energy / 200 > 0.1, "rms %f", energy / 200);
  CHECK(h.segCount >= 1 && std::fabs(h.segs[0].sourceFramesPerOutputFrame - 0.5) < 0.01,
        "segment step %f", h.segs[0].sourceFramesPerOutputFrame);
}

void testRateChangesKeepPositionContinuous() {
  std::puts("1.0 -> 0.5 -> 1.0 keeps the position continuous");
  Harness h(2, 44100 * 30, true);
  int64_t last = 0;
  auto step = [&](int blocks, double rate) {
    h.engine.setRate(rate);
    for (int i = 0; i < blocks; ++i) {
      h.render(512);
      CHECK(h.finite(512), "non-finite output at rate %f", rate);
      int64_t pos = h.engine.positionFrame();
      CHECK(pos >= last - 1, "position went back %lld -> %lld at rate %f", (long long)last,
            (long long)pos, rate);
      CHECK(pos - last <= 512 * 2, "position jumped %lld -> %lld at rate %f", (long long)last,
            (long long)pos, rate);
      last = pos;
    }
  };
  step(50, 1.0);
  int64_t beforeSlow = last;
  step(100, 0.5);
  CHECK(std::fabs((last - beforeSlow) - 100 * 512 * 0.5) < 4096, "slow advance %lld",
        (long long)(last - beforeSlow));
  int64_t beforeNormal = last;
  step(100, 1.0);
  CHECK(std::fabs((last - beforeNormal) - 100 * 512.0) < 4096, "normal advance %lld",
        (long long)(last - beforeNormal));
}

void testStretchedLoop() {
  std::puts("loop at rate 0.75 stays inside the region and wraps");
  Harness h(2, 44100 * 30, true);
  h.engine.setRate(0.75);
  h.engine.setLoop(44100, 44100 * 2);
  h.engine.seek(44100);
  for (int i = 0; i < 600; ++i) {
    h.render(512);
    CHECK(h.finite(512), "non-finite output");
    int64_t pos = h.engine.positionFrame();
    CHECK(pos >= 44100 && pos <= 44100 * 2, "pos %lld outside loop", (long long)pos);
  }
  // 600*512*0.75 = 230400 source frames over a 44100-frame loop -> 5 wraps.
  CHECK(h.engine.loopWrapCount() == 5, "wraps %llu",
        (unsigned long long)h.engine.loopWrapCount());
}

void testStretchedEnd() {
  std::puts("rate 1.5 drains the tail and ends at the file length");
  Harness h(1, 44100 * 2, true);
  h.engine.setRate(1.5);
  int blocks = 0;
  while (!h.engine.hasEnded() && blocks < 1000) {
    h.render(512);
    ++blocks;
  }
  CHECK(h.engine.hasEnded(), "never ended");
  CHECK(h.engine.positionFrame() == 44100 * 2, "end pos %lld",
        (long long)h.engine.positionFrame());
  double expectedBlocks = 44100 * 2 / 1.5 / 512;
  CHECK(std::fabs(blocks - expectedBlocks) < 15, "blocks %d expected ~%f", blocks,
        expectedBlocks);
  h.engine.seek(0);
  CHECK(!h.engine.hasEnded(), "still ended after seek");
}

void testPitchOnly() {
  std::puts("pitch shift at rate 1.0 keeps real time");
  Harness h(2, 44100 * 10, true);
  h.engine.setPitch(1.5);
  for (int i = 0; i < 100; ++i) {
    h.render(512);
    CHECK(h.finite(512), "non-finite output");
  }
  int64_t pos = h.engine.positionFrame();
  CHECK(std::fabs(pos - 100 * 512.0) < 1024, "pos %lld", (long long)pos);
}

void testSeekWhileStretched() {
  std::puts("seek while stretched reports the target and continues from it");
  Harness h(2, 44100 * 30, true);
  h.engine.setRate(0.5);
  for (int i = 0; i < 20; ++i) h.render(512);
  h.engine.seek(44100 * 10);
  CHECK(h.engine.positionFrame() == 44100 * 10, "pos before render %lld",
        (long long)h.engine.positionFrame());
  h.render(512);
  int64_t pos = h.engine.positionFrame();
  CHECK(pos >= 44100 * 10 && pos < 44100 * 10 + 1024, "pos after seek %lld",
        (long long)pos);
  for (int i = 0; i < 100; ++i) h.render(512);
  pos = h.engine.positionFrame();
  CHECK(std::fabs(pos - (44100 * 10 + 101 * 512 * 0.5)) < 2048, "pos later %lld",
        (long long)pos);
}

void testLargeCallbackIsSplit() {
  std::puts("a 4096-frame callback renders in blocks without gaps");
  Harness h(1, 200000, false);
  h.render(4096);
  bool ok = true;
  for (int i = 0; i < 4096; ++i)
    if (h.out[0][i] != h.reader.sample(0, i)) ok = false;
  CHECK(ok, "split render differs from source");
  CHECK(h.segCount == 1 && h.segs[0].outputFrames == 4096 && h.segs[0].sourceStartFrame == 0,
        "segments %d frames %d", h.segCount, h.segs[0].outputFrames);
}

void testUnderrunIsSilentAndRecovers() {
  std::puts("decoder underrun renders silence without advancing");
  Harness h(1, 200000, false);
  h.render(512);
  int64_t pos = h.engine.positionFrame();
  // Render without filling until the ring runs dry.
  for (int i = 0; i < 200; ++i) {
    h.segCount = h.engine.render(h.outPtrs.data(), 512, h.segs, 8);
  }
  CHECK(h.out[0][0] == 0.0f && h.out[0][511] == 0.0f, "underrun not silent");
  int64_t dry = h.engine.positionFrame();
  CHECK(dry > pos, "never advanced");
  h.render(512);
  CHECK(h.out[0][0] == h.reader.sample(0, dry), "did not resume where it stopped");
}

void testNoGapWhenLeavingAndReturningToNormalSpeed() {
  std::puts("leaving 100 % has no silent gap; returning resumes sample-exactly");
  Harness h(1, 44100 * 30, true);
  for (int i = 0; i < 40; ++i) h.render(512);
  h.engine.setRate(0.8);
  for (int i = 0; i < 40; ++i) {
    h.render(512);
    CHECK(h.rms(512) > 0.2, "quiet block %d after switching to 0.8 (rms %f)", i, h.rms(512));
  }
  h.engine.setRate(1.0);
  // Bypass first replays what the stretcher still held, from the audible
  // position on: the output is the raw source again, contiguous from there.
  h.render(512);
  int64_t pos = h.engine.positionFrame() - 512;
  bool ok = true;
  for (int i = 0; i < 512; ++i)
    if (std::fabs(h.out[0][i] - h.reader.sample(0, pos + i)) > 1e-6f) ok = false;
  CHECK(ok, "bypass output after returning to 1.0 is not the source at %lld", (long long)pos);
  for (int i = 0; i < 20; ++i) {
    int64_t before = h.engine.positionFrame();
    h.render(512);
    bool same = true;
    for (int k = 0; k < 512; ++k)
      if (std::fabs(h.out[0][k] - h.reader.sample(0, before + k)) > 1e-6f) same = false;
    CHECK(same, "bypass block %d not contiguous from %lld", i, (long long)before);
  }
}

void testStretchedLoopIsGapless() {
  std::puts("stretched loop wraps without silent blocks");
  Harness h(1, 44100 * 30, true);
  h.engine.setRate(0.6);
  h.engine.setLoop(10000, 30000);
  h.engine.seek(10000);
  h.render(512);  // refill after seek
  for (int i = 0; i < 400; ++i) {
    h.render(512);
    CHECK(h.rms(512) > 0.2, "quiet block %d (rms %f)", i, h.rms(512));
  }
  CHECK(h.engine.loopWrapCount() >= 5, "wraps %llu", (unsigned long long)h.engine.loopWrapCount());
}

void testSegmentsSplitAtWrap() {
  std::puts("segments split where a loop wrap becomes audible");
  Harness h(1, 200000, false);
  h.engine.setLoop(1000, 1700);
  bool sawSplit = false;
  for (int i = 0; i < 4 && !sawSplit; ++i) {
    h.render(512);
    if (h.segCount == 2) {
      sawSplit = true;
      CHECK(h.segs[1].sourceStartFrame == 1000, "second segment starts at %f",
            h.segs[1].sourceStartFrame);
      CHECK(h.segs[0].sourceStartFrame + h.segs[0].outputFrames == 1700,
            "first segment ends at %f", h.segs[0].sourceStartFrame + h.segs[0].outputFrames);
      CHECK(h.segs[0].outputFrames + h.segs[1].outputFrames == 512, "frames %d + %d",
            h.segs[0].outputFrames, h.segs[1].outputFrames);
    }
  }
  CHECK(sawSplit, "no block split at the wrap");
}

void testSeekToEndEnds() {
  std::puts("seeking to the end reports ended");
  Harness h(2, 100000, true);
  h.engine.setRate(0.5);
  h.render(512);
  h.engine.seek(100000);
  for (int i = 0; i < 5; ++i) h.render(512);
  CHECK(h.engine.hasEnded(), "not ended after seeking to the end");
  CHECK(h.engine.positionFrame() == 100000, "pos %lld", (long long)h.engine.positionFrame());
}

}  // namespace

int main() {
  testNoGapWhenLeavingAndReturningToNormalSpeed();
  testStretchedLoopIsGapless();
  testSegmentsSplitAtWrap();
  testSeekToEndEnds();
  testBypassPlaysSourceExactly();
  testSeekInBypass();
  testGaplessLoopInBypass();
  testLoopSetWhilePastEnd();
  testStretchedHalfSpeed();
  testRateChangesKeepPositionContinuous();
  testStretchedLoop();
  testStretchedEnd();
  testPitchOnly();
  testSeekWhileStretched();
  testLargeCallbackIsSplit();
  testUnderrunIsSilentAndRecovers();
  testExtendLoopAfterReadAheadWrapped();
  testClearLoopAfterReadAheadWrapped();
  testMoveLoopStartWhilePlaying();
  testExtendLoopWhileStretched();
  testShrinkLoopEndInsideTheCurrentChunk();
  testLoopChangedAfterTheWrapWasConsumed();
  testSeekThenMoveLoop();
  testLoopBehindSeekWithFullRingDoesNotStall();
  if (failures == 0) {
    std::puts("ALL PASSED");
    return 0;
  }
  std::printf("%d FAILURE(S)\n", failures);
  return 1;
}
