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
/// Threading: `setConfig` (main thread) builds the grid and takes the lock;
/// the audio thread only `trylock`s and keeps the previous config for one more
/// buffer when it is contended. Neither building nor freeing a grid happens on
/// the audio thread: the grid it replaces is parked in `retiredGrid` and
/// released by the next `setConfig`.
final class EngineClickMixer {
  private let lockPtr: UnsafeMutablePointer<os_unfair_lock>
  private let sampleRate: Int
  // Guarded by the lock.
  private var pendingConfig: ClickTrackConfig?
  private var pendingGrid: ClickGrid?
  private var pendingGeneration: UInt64 = 0
  private var retiredGrid: ClickGrid?

  // Audio-thread-confined.
  private var adoptedConfig: ClickTrackConfig?
  private var adoptedGeneration: UInt64 = 0
  private var grid: ClickGrid?

  init(sampleRate: Double, config: ClickTrackConfig?) {
    self.sampleRate = Int(sampleRate.rounded())
    lockPtr = UnsafeMutablePointer<os_unfair_lock>.allocate(capacity: 1)
    lockPtr.initialize(to: os_unfair_lock())
    if config != nil {
      pendingConfig = config
      pendingGrid = EngineClickMixer.makeGrid(config, sampleRate: self.sampleRate)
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
    let newGrid = EngineClickMixer.makeGrid(config, sampleRate: sampleRate)
    os_unfair_lock_lock(lockPtr)
    let retired = retiredGrid
    retiredGrid = nil
    pendingConfig = config
    pendingGrid = newGrid
    pendingGeneration &+= 1
    os_unfair_lock_unlock(lockPtr)
    _ = retired  // released here, on the calling (non-audio) thread
  }

  private static func makeGrid(_ config: ClickTrackConfig?, sampleRate: Int) -> ClickGrid? {
    guard let cfg = config, cfg.enabled, cfg.bpm > 0, sampleRate > 0 else { return nil }
    return ClickGrid(config: cfg, sampleRate: sampleRate)
  }

  /// Adds the clicks for the rendered block to `bufferList` (deinterleaved
  /// float32, one buffer per channel). Real-time safe: no allocation, no
  /// blocking lock.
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
    guard os_unfair_lock_trylock(lockPtr) else { return }
    if pendingGeneration != adoptedGeneration {
      adoptedGeneration = pendingGeneration
      adoptedConfig = pendingConfig
      // Park the old grid for the main thread to free (setConfig empties the
      // slot before every new generation, so nothing is released here).
      retiredGrid = grid
      grid = pendingGrid
    }
    os_unfair_lock_unlock(lockPtr)
  }
}
