import AudioToolbox
import Foundation
import os

// The Objective-C++ bridge is a separate module under SwiftPM (`swift test`)
// but folds into the one plugin module under CocoaPods (the real app build).
#if canImport(SignalsmithBridge)
  import SignalsmithBridge
#endif

/// Mixes the metronome click into the stretch engine's output
/// (`StretchEnginePlayer`).
///
/// Unlike the AVPlayer tap path, the clicks are mixed *after* the stretcher, in
/// the output domain: they keep their crisp shape at any speed and are never
/// pitch-shifted. The beat grid still lives in source (media) time — each
/// render segment from `SignalsmithStreamCore` maps output frames to source
/// frames, so a beat at source frame `p` lands on output frame
/// `outputOffset + (p - sourceStart) / step`.
///
/// Threading: `setConfig` (main thread) takes the lock; the audio thread only
/// `trylock`s and keeps the previous config for one more buffer when it is
/// contended — same scheme as `ClickTrackTapContext`.
final class EngineClickMixer {
  private let lockPtr: UnsafeMutablePointer<os_unfair_lock>
  private var pendingConfig: ClickTrackConfig?
  private var pendingGeneration: UInt64 = 0

  // Audio-thread-confined.
  private let sampleRate: Int
  private var adoptedConfig: ClickTrackConfig?
  private var adoptedGeneration: UInt64 = 0
  private var grid: ClickGrid?

  init(sampleRate: Double, config: ClickTrackConfig?) {
    self.sampleRate = Int(sampleRate.rounded())
    lockPtr = UnsafeMutablePointer<os_unfair_lock>.allocate(capacity: 1)
    lockPtr.initialize(to: os_unfair_lock())
    if config != nil {
      pendingConfig = config
      pendingGeneration = 1
    }
  }

  deinit {
    lockPtr.deinitialize(count: 1)
    lockPtr.deallocate()
  }

  /// Swaps the click configuration (nil or disabled = silent). The audio
  /// thread picks it up within one buffer.
  func setConfig(_ config: ClickTrackConfig?) {
    os_unfair_lock_lock(lockPtr)
    pendingConfig = config
    pendingGeneration &+= 1
    os_unfair_lock_unlock(lockPtr)
  }

  /// Adds the clicks for the rendered block to `bufferList` (deinterleaved
  /// float32, one buffer per channel). Real-time safe except for the small
  /// `ClickGrid` rebuild after a config change.
  func mix(
    into bufferList: UnsafeMutablePointer<AudioBufferList>,
    frames: Int,
    segments: UnsafePointer<SSRenderSegment>,
    count: Int
  ) {
    adoptPendingConfigIfPossible()
    guard let cfg = adoptedConfig, cfg.enabled, cfg.bpm > 0, cfg.volume > 0,
          let grid = grid, sampleRate > 0
    else {
      return
    }
    let abl = UnsafeMutableAudioBufferListPointer(bufferList)
    let clickFrames = grid.clickFrames

    for s in 0..<count {
      let segment = segments[s]
      let step = segment.sourceFramesPerOutputFrame
      let outStart = Int(segment.outputOffset)
      let outCount = Int(segment.outputFrames)
      guard step > 0, outCount > 0, outStart >= 0, outStart + outCount <= frames else {
        continue
      }
      let sourceStart = segment.sourceStartFrame
      let sourceEnd = sourceStart + Double(outCount) * step
      // A click occupies `clickFrames` *output* frames, i.e. clickFrames·step
      // source frames. ClickGrid's overlap test assumes clickFrames source
      // frames, so widen the query when playing faster than 1x.
      var queryStart = Int64(sourceStart.rounded(.down))
      if step > 1 {
        queryStart -= Int64((Double(clickFrames) * (step - 1)).rounded(.up))
      }
      let queryEnd = Int64(sourceEnd.rounded(.up))

      grid.forEachPulseOverlapping(queryStart, queryEnd) { pulseStart, freqHz, gain in
        // Output frame (relative to the segment) where this click starts.
        let k0 = Int(((Double(pulseStart) - sourceStart) / step).rounded())
        let iStart = max(0, -k0)
        let iEnd = min(clickFrames, outCount - k0)
        guard iStart < iEnd else { return }
        for i in iStart..<iEnd {
          let value = ClickSynth.sampleFloat(
            i: Int64(i),
            clickFrames: clickFrames,
            freqHz: freqHz,
            gain: gain,
            volume: cfg.volume,
            sampleRate: sampleRate
          )
          if value == 0 { continue }
          let frameIndex = outStart + k0 + i
          for buffer in abl {
            guard let data = buffer.mData?.assumingMemoryBound(to: Float.self),
                  frameIndex < Int(buffer.mDataByteSize) / MemoryLayout<Float>.size
            else { continue }
            data[frameIndex] = min(1.0, max(-1.0, data[frameIndex] + value))
          }
        }
      }
    }
  }

  private func adoptPendingConfigIfPossible() {
    if os_unfair_lock_trylock(lockPtr) {
      let generation = pendingGeneration
      let config = pendingConfig
      os_unfair_lock_unlock(lockPtr)
      if generation != adoptedGeneration {
        adoptedGeneration = generation
        adoptedConfig = config
        grid = nil
      }
    }
    if grid == nil, let cfg = adoptedConfig, cfg.enabled, cfg.bpm > 0 {
      grid = ClickGrid(config: cfg, sampleRate: sampleRate)
    }
  }
}
