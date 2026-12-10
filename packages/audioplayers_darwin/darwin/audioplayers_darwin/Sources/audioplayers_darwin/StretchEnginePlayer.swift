import AVFoundation
import Foundation

#if canImport(SignalsmithBridge)
  import SignalsmithBridge
#endif

/// Plays a local audio file through `AVAudioEngine`, with tempo and pitch
/// changed by Signalsmith Stretch (`SignalsmithStreamCore`) instead of
/// AVPlayer's time-pitch algorithm — the same stretcher the Android
/// ExoPlayer path uses, so slowed-down music sounds the same on both
/// platforms.
///
/// Graph: `AVAudioSourceNode` (renders the core, then mixes clicks) →
/// main mixer (volume, sample-rate conversion) → output.
///
/// A main-thread timer polls the core while playing (~20 ms) for audible
/// loop wraps and the end of the track. On iOS the player also reacts to
/// audio-session interruptions, lost routes and engine configuration changes,
/// reporting each change Dart did not ask for through `onPlayingChanged`.
@MainActor
final class StretchEnginePlayer {
  /// Called when a loop wrap became audible.
  var onLoopWrap: (() -> Void)?
  /// Called once when playback reached the end of the file.
  var onEnded: (() -> Void)?
  /// Playing state changed for a reason Dart did not request
  /// (`isPlaying`, reason).
  var onPlayingChanged: ((Bool, String) -> Void)?
  var onLog: ((String) -> Void)?

  let durationMs: Int

  private let core: SignalsmithStreamCore
  private let format: AVAudioFormat
  private let clickMixer: EngineClickMixer
  private let sampleRate: Double
  // Replaced after a media-services reset (Apple requires a new engine and
  // new nodes then); the core and its playback state survive.
  private var engine = AVAudioEngine()
  private var sourceNode: AVAudioSourceNode
  private var engineConfigObserver: NSObjectProtocol?
  private var volume: Float

  /// Whether playback should be running (the engine itself may have been
  /// stopped by the system; the poll timer restarts it).
  private(set) var isPlaying = false
  private var pollTimer: Timer?
  private var lastWrapCount: UInt64 = 0
  private var endReported = false
  private var lastRestartAttempt = Date.distantPast
  private var engineStoppedSince: Date?
  private var interruptedWhilePlaying = false
  private var observers: [NSObjectProtocol] = []
  private var disposed = false

  init(fileURL: URL, clickTrack: ClickTrackConfig?, rate: Double, pitch: Double, volume: Double)
    throws
  {
    let core = try SignalsmithStreamCore(fileURL: fileURL)
    self.core = core
    self.format = core.processingFormat
    self.sampleRate = core.sampleRate
    self.durationMs = Int((Double(core.lengthFrames) * 1000.0 / core.sampleRate).rounded())
    let clickMixer = EngineClickMixer(sampleRate: core.sampleRate, config: clickTrack)
    self.clickMixer = clickMixer
    self.sourceNode = AVAudioSourceNode(
      format: core.processingFormat,
      renderBlock: StretchEnginePlayer.makeRenderBlock(core: core, clickMixer: clickMixer)
    )

    self.volume = Float(volume)

    core.setRate(rate)
    core.setPitch(pitch)

    wireEngine()
    registerObservers()
  }

  /// Attaches the source node to the current engine and observes the
  /// engine's configuration changes.
  private func wireEngine() {
    engine.attach(sourceNode)
    engine.connect(sourceNode, to: engine.mainMixerNode, format: format)
    engine.mainMixerNode.outputVolume = volume
    engine.prepare()
    engineConfigObserver = NotificationCenter.default.addObserver(
      forName: .AVAudioEngineConfigurationChange, object: engine, queue: .main
    ) { [weak self] _ in
      Task { @MainActor in
        self?.lastRestartAttempt = .distantPast
        self?.restartIfNeeded(reason: "configuration change")
      }
    }
  }

  /// Media services were reset: the old engine is dead. Builds a new engine
  /// and source node around the same core and resumes if playing.
  private func rebuildEngine() {
    guard !disposed else { return }
    if let observer = engineConfigObserver {
      NotificationCenter.default.removeObserver(observer)
      engineConfigObserver = nil
    }
    engine.stop()
    engine = AVAudioEngine()
    sourceNode = AVAudioSourceNode(
      format: format,
      renderBlock: StretchEnginePlayer.makeRenderBlock(core: core, clickMixer: clickMixer)
    )
    wireEngine()
    guard isPlaying else { return }
    do {
      try startEngine()
      onLog?("StretchEnginePlayer: engine rebuilt after a media services reset")
    } catch {
      onLog?("StretchEnginePlayer: engine rebuild failed: \(error)")
      isPlaying = false
      stopPolling()
      onPlayingChanged?(false, "error:engine")
    }
  }

  /// Built outside the main actor: the block runs on the real-time audio
  /// thread and must not inherit main-actor isolation.
  nonisolated private static func makeRenderBlock(
    core: SignalsmithStreamCore,
    clickMixer: EngineClickMixer
  ) -> AVAudioSourceNodeRenderBlock {
    let scratch = SegmentScratch(capacity: 16)
    return { _, _, frameCount, bufferList in
      let count = core.render(
        bufferList: bufferList,
        frames: frameCount,
        segments: scratch.segments,
        maxSegments: Int32(scratch.capacity)
      )
      if count > 0 {
        clickMixer.mix(
          into: bufferList,
          frames: Int(frameCount),
          segments: scratch.segments,
          count: Int(count)
        )
      }
      return noErr
    }
  }

  // MARK: transport

  func play() throws {
    guard !disposed else { return }
    try startEngine()
    isPlaying = true
    interruptedWhilePlaying = false
    startPolling()
  }

  func pause() {
    isPlaying = false
    interruptedWhilePlaying = false
    stopPolling()
    engine.pause()
  }

  func seek(toMs ms: Int) {
    core.seek(toFrame: frames(fromMs: ms))
    endReported = false
  }

  var positionMs: Int {
    return ms(fromFrames: core.positionFrame)
  }

  func setRate(_ rate: Double) {
    core.setRate(rate)
  }

  func setPitch(_ pitch: Double) {
    core.setPitch(pitch)
  }

  func setVolume(_ volume: Double) {
    self.volume = Float(volume)
    engine.mainMixerNode.outputVolume = self.volume
  }

  func setClickTrack(_ config: ClickTrackConfig?) {
    clickMixer.setConfig(config)
  }

  /// Arms the gapless loop region (media-time ms), or clears it with nil.
  func setLoopRegion(startMs: Int?, endMs: Int?) {
    if let startMs = startMs, let endMs = endMs, endMs > startMs {
      core.setLoop(startFrame: frames(fromMs: startMs), endFrame: frames(fromMs: endMs))
    } else {
      core.setLoop(startFrame: -1, endFrame: -1)
    }
  }

  /// Stops the engine and the decoder. The player is unusable afterwards.
  func dispose() {
    guard !disposed else { return }
    disposed = true
    isPlaying = false
    stopPolling()
    for observer in observers {
      NotificationCenter.default.removeObserver(observer)
    }
    observers = []
    if let observer = engineConfigObserver {
      NotificationCenter.default.removeObserver(observer)
      engineConfigObserver = nil
    }
    // stop() returns once no render callback is running any more, so the
    // core can be shut down safely afterwards.
    engine.stop()
    engine.detach(sourceNode)
    core.shutdown()
  }

  // MARK: engine

  private func startEngine() throws {
    if engine.isRunning {
      return
    }
    do {
      try engine.start()
    } catch {
      #if os(iOS)
        // The session may have been deactivated (e.g. by another app); one
        // activation attempt, then retry.
        try AVAudioSession.sharedInstance().setActive(true)
        try engine.start()
      #else
        throw error
      #endif
    }
  }

  /// Reconnects and restarts after the engine stopped underneath us (config
  /// change, media services reset). Throttled to one attempt per second.
  private func restartIfNeeded(reason: String) {
    guard isPlaying, !engine.isRunning, !disposed else { return }
    let now = Date()
    guard now.timeIntervalSince(lastRestartAttempt) >= 1.0 else { return }
    lastRestartAttempt = now
    engine.connect(sourceNode, to: engine.mainMixerNode, format: format)
    engine.prepare()
    do {
      try startEngine()
      onLog?("StretchEnginePlayer: engine restarted (\(reason))")
    } catch {
      onLog?("StretchEnginePlayer: engine restart failed (\(reason)): \(error)")
      isPlaying = false
      stopPolling()
      onPlayingChanged?(false, "error:engine")
    }
  }

  // MARK: polling

  private func startPolling() {
    guard pollTimer == nil else { return }
    let timer = Timer(timeInterval: 0.02, repeats: true) { [weak self] _ in
      Task { @MainActor in
        self?.poll()
      }
    }
    RunLoop.main.add(timer, forMode: .common)
    pollTimer = timer
  }

  private func stopPolling() {
    pollTimer?.invalidate()
    pollTimer = nil
  }

  private func poll() {
    guard !disposed else { return }
    let wraps = core.loopWrapCount
    if wraps != lastWrapCount {
      lastWrapCount = wraps
      onLoopWrap?()
    }
    if core.hasEnded {
      if !endReported, isPlaying {
        endReported = true
        onEnded?()
      }
    } else {
      endReported = false
    }
    // Watchdog for an engine the system stopped without a notification we
    // handle. Waits 0.5 s so an interruption notification (which stops the
    // engine first) gets handled as an interruption, not as a failure.
    if isPlaying && !engine.isRunning {
      let since = engineStoppedSince ?? Date()
      engineStoppedSince = since
      if Date().timeIntervalSince(since) >= 0.5 {
        restartIfNeeded(reason: "watchdog")
      }
    } else {
      engineStoppedSince = nil
    }
  }

  // MARK: system events

  private func registerObservers() {
    #if os(iOS)
      let center = NotificationCenter.default
      let session = AVAudioSession.sharedInstance()
      observers.append(
        center.addObserver(
          forName: AVAudioSession.interruptionNotification, object: session, queue: .main
        ) { [weak self] notification in
          let info = notification.userInfo
          let typeRaw = info?[AVAudioSessionInterruptionTypeKey] as? UInt
          let optionsRaw = info?[AVAudioSessionInterruptionOptionKey] as? UInt
          Task { @MainActor in
            self?.handleInterruption(typeRaw: typeRaw, optionsRaw: optionsRaw)
          }
        })
      observers.append(
        center.addObserver(
          forName: AVAudioSession.routeChangeNotification, object: session, queue: .main
        ) { [weak self] notification in
          let reasonRaw = notification.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt
          Task { @MainActor in
            self?.handleRouteChange(reasonRaw: reasonRaw)
          }
        })
      observers.append(
        center.addObserver(
          forName: AVAudioSession.mediaServicesWereResetNotification, object: session,
          queue: .main
        ) { [weak self] _ in
          Task { @MainActor in
            self?.rebuildEngine()
          }
        })
    #endif
  }

  #if os(iOS)
    private func handleInterruption(typeRaw: UInt?, optionsRaw: UInt?) {
      guard let typeRaw = typeRaw,
            let type = AVAudioSession.InterruptionType(rawValue: typeRaw)
      else { return }
      switch type {
      case .began:
        guard isPlaying else { return }
        // The system already stopped the engine; mirror that.
        pause()
        interruptedWhilePlaying = true
        onPlayingChanged?(false, "interruption")
      case .ended:
        guard interruptedWhilePlaying else { return }
        interruptedWhilePlaying = false
        let options = AVAudioSession.InterruptionOptions(rawValue: optionsRaw ?? 0)
        guard options.contains(.shouldResume) else { return }
        do {
          try play()
          onPlayingChanged?(true, "interruptionEnded")
        } catch {
          onLog?("StretchEnginePlayer: resume after interruption failed: \(error)")
        }
      @unknown default:
        break
      }
    }

    private func handleRouteChange(reasonRaw: UInt?) {
      guard let reasonRaw = reasonRaw,
            let reason = AVAudioSession.RouteChangeReason(rawValue: reasonRaw),
            reason == .oldDeviceUnavailable, isPlaying
      else { return }
      // Headphones unplugged / Bluetooth gone: pause rather than suddenly
      // playing out of the speaker (Apple's guideline, and what AVPlayer does).
      pause()
      onPlayingChanged?(false, "routeLost")
    }
  #endif

  // MARK: helpers

  private func frames(fromMs ms: Int) -> Int64 {
    return Int64((Double(ms) * sampleRate / 1000.0).rounded())
  }

  private func ms(fromFrames frames: Int64) -> Int {
    return Int((Double(frames) * 1000.0 / sampleRate).rounded())
  }
}

/// Segment buffer shared with the render block, which keeps it alive for as
/// long as the source node may call it.
private final class SegmentScratch {
  let capacity: Int
  let segments: UnsafeMutablePointer<SSRenderSegment>

  init(capacity: Int) {
    self.capacity = capacity
    segments = UnsafeMutablePointer<SSRenderSegment>.allocate(capacity: capacity)
    segments.initialize(
      repeating: SSRenderSegment(
        outputOffset: 0, outputFrames: 0, sourceStartFrame: 0, sourceFramesPerOutputFrame: 0),
      count: capacity)
  }

  deinit {
    segments.deinitialize(count: capacity)
    segments.deallocate()
  }
}
