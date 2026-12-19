import AudioToolbox
import XCTest

@testable import audioplayers_darwin

#if canImport(SignalsmithBridge)
  import SignalsmithBridge
#endif

/// The stretch engine mixes clicks in the output domain: a beat at source
/// frame p must start at output frame (p - sourceStart) / step, with the
/// click's own shape unstretched.
final class EngineClickMixerTests: XCTestCase {

  private let sampleRate = 44100.0
  private let frames = 4096

  /// 120 bpm, anchored at 0: beats at source frames 0, 22050, 44100, …
  private func config() -> ClickTrackConfig {
    return ClickTrackConfig(
      enabled: true, bpm: 120, anchorMs: 0, offsetMs: 0,
      beatsPerBar: 4, pulsesPerBeat: 1, volume: 1.0)
  }

  /// Mixes into silence and returns the first output frame that is non-zero.
  private func firstClickFrame(sourceStart: Double, step: Double) -> Int? {
    var samples = [Float](repeating: 0, count: frames)
    return samples.withUnsafeMutableBufferPointer { buffer -> Int? in
      var abl = AudioBufferList(
        mNumberBuffers: 1,
        mBuffers: AudioBuffer(
          mNumberChannels: 1,
          mDataByteSize: UInt32(frames * MemoryLayout<Float>.size),
          mData: UnsafeMutableRawPointer(buffer.baseAddress)))
      var segment = SSRenderSegment(
        outputOffset: 0, outputFrames: Int32(frames),
        sourceStartFrame: sourceStart, sourceFramesPerOutputFrame: step)
      let mixer = EngineClickMixer(sampleRate: sampleRate, config: config())
      mixer.mix(into: &abl, frames: frames, segments: &segment, count: 1)
      return buffer.firstIndex { $0 != 0 }
    }
  }

  func testBeatLandsAtItsOutputFrameAtNormalSpeed() {
    // Beat at 22050; segment starts at 22050 - 1000.
    let first = firstClickFrame(sourceStart: 21050, step: 1.0)
    XCTAssertNotNil(first)
    XCTAssertEqual(Double(first ?? -1), 1000, accuracy: 1)
  }

  func testBeatLandsAtItsOutputFrameAtHalfSpeed() {
    // At 0.5x, 1000 source frames take 2000 output frames.
    let first = firstClickFrame(sourceStart: 21050, step: 0.5)
    XCTAssertNotNil(first)
    XCTAssertEqual(Double(first ?? -1), 2000, accuracy: 1)
  }

  func testClickStartedBeforeTheSegmentContinuesAtDoubleSpeed() {
    // Beat at 22050 started 10 output frames (20 source frames) earlier; the
    // tail of the click must still be mixed at the segment start.
    let first = firstClickFrame(sourceStart: 22070, step: 2.0)
    XCTAssertEqual(first, 0)
  }

  func testDisabledConfigLeavesAudioUntouched() {
    var samples = [Float](repeating: 0.25, count: frames)
    samples.withUnsafeMutableBufferPointer { buffer in
      var abl = AudioBufferList(
        mNumberBuffers: 1,
        mBuffers: AudioBuffer(
          mNumberChannels: 1,
          mDataByteSize: UInt32(frames * MemoryLayout<Float>.size),
          mData: UnsafeMutableRawPointer(buffer.baseAddress)))
      var segment = SSRenderSegment(
        outputOffset: 0, outputFrames: Int32(frames),
        sourceStartFrame: 21050, sourceFramesPerOutputFrame: 1)
      let mixer = EngineClickMixer(sampleRate: sampleRate, config: nil)
      mixer.mix(into: &abl, frames: frames, segments: &segment, count: 1)
    }
    XCTAssertTrue(samples.allSatisfy { $0 == 0.25 })
  }
}
