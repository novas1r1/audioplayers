import 'package:flutter/foundation.dart';

enum AudioEventType {
  log,
  duration,
  seekComplete,
  complete,
  prepared,
  loopWrap,

  /// The engine's effective playing state changed for a reason no Dart call
  /// requested (audio-focus loss/gain, playback error, failed stall
  /// recovery). Carries [AudioEvent.isPlaying] and
  /// [AudioEvent.playingChangeReason].
  playingChanged,
}

/// Event emitted from the platform implementation.
@immutable
class AudioEvent {
  /// Creates an instance of [AudioEvent].
  ///
  /// The [eventType] argument is required.
  const AudioEvent({
    required this.eventType,
    this.duration,
    this.logMessage,
    this.isPrepared,
    this.loopWrapPosition,
    this.isPlaying,
    this.playingChangeReason,
  });

  /// The type of the event.
  final AudioEventType eventType;

  /// Duration of the audio.
  final Duration? duration;

  /// Log message in the player scope.
  final String? logMessage;

  /// Whether the source is prepared to be played.
  final bool? isPrepared;

  /// Position the playhead wrapped to on a native loop-region wrap.
  ///
  /// Distinct from [AudioEventType.seekComplete] so that native wraps never
  /// satisfy a pending user seek's completion future.
  final Duration? loopWrapPosition;

  /// Whether the engine is playing after an [AudioEventType.playingChanged].
  final bool? isPlaying;

  /// Why the engine changed its playing state (e.g. `focusLoss`,
  /// `focusLossTransient`, `focusGain`, `error:<code>`, `stall`).
  final String? playingChangeReason;

  @override
  bool operator ==(Object other) {
    return identical(this, other) ||
        other is AudioEvent &&
            runtimeType == other.runtimeType &&
            eventType == other.eventType &&
            duration == other.duration &&
            logMessage == other.logMessage &&
            isPrepared == other.isPrepared &&
            loopWrapPosition == other.loopWrapPosition &&
            isPlaying == other.isPlaying &&
            playingChangeReason == other.playingChangeReason;
  }

  @override
  int get hashCode => Object.hash(
        eventType,
        duration,
        logMessage,
        isPrepared,
        loopWrapPosition,
        isPlaying,
        playingChangeReason,
      );

  @override
  String toString() {
    return 'AudioEvent('
        'eventType: $eventType, '
        'duration: $duration, '
        'logMessage: $logMessage, '
        'isPrepared: $isPrepared, '
        'loopWrapPosition: $loopWrapPosition, '
        'isPlaying: $isPlaying, '
        'playingChangeReason: $playingChangeReason'
        ')';
  }
}
