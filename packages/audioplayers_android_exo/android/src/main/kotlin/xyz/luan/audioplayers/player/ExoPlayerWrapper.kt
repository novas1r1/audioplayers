package xyz.luan.audioplayers.player

import android.content.Context
import android.net.Uri
import android.os.Build
import android.os.Handler
import android.os.SystemClock
import android.util.Log
import android.util.SparseArray
import androidx.annotation.RequiresApi
import androidx.media3.common.AudioAttributes
import androidx.media3.common.C
import androidx.media3.common.C.TIME_UNSET
import androidx.media3.common.MediaItem
import androidx.media3.common.PlaybackException
import androidx.media3.common.Player
import androidx.media3.common.audio.AudioProcessor
import androidx.media3.common.audio.AudioProcessor.UnhandledAudioFormatException
import androidx.media3.common.audio.BaseAudioProcessor
import androidx.media3.common.audio.ChannelMixingMatrix
import androidx.media3.datasource.ByteArrayDataSource
import androidx.media3.datasource.DataSource
import androidx.media3.exoplayer.DefaultRenderersFactory
import androidx.media3.exoplayer.ExoPlayer
import androidx.media3.exoplayer.PlayerMessage
import androidx.media3.exoplayer.analytics.AnalyticsListener
import androidx.media3.exoplayer.audio.AudioSink
import androidx.media3.exoplayer.audio.DefaultAudioSink
import androidx.media3.exoplayer.source.MediaSource
import androidx.media3.exoplayer.source.ProgressiveMediaSource
import xyz.luan.audioplayers.AudioContextAndroid
import xyz.luan.audioplayers.source.BytesSource
import xyz.luan.audioplayers.source.Source
import xyz.luan.audioplayers.source.UrlSource
import java.nio.ByteBuffer

class ExoPlayerWrapper(
    private val wrappedPlayer: WrappedPlayer,
    appContext: Context,
) : PlayerWrapper {

    companion object {
        private const val TAG = "ExoPlayerWrapper"

        /** How often the stall watchdog samples the engine position while playing. */
        private const val STALL_POLL_MS = 150L

        /**
         * Fast path: the position is frozen AND there is already decoded audio
         * buffered well ahead of it (see [STALL_BUFFERED_AHEAD_MS]). That is the
         * exact signature of the field stall (position 85 594 ms frozen while
         * 92 764 ms was buffered) — the data is ready, the sink just is not
         * consuming it, so there is nothing legitimate to wait for. Recover
         * almost immediately so the audible gap stays well under the ~2 s of
         * silence that earns the bad reviews. A healthy engine advances its
         * position every audio buffer (~5–20 ms), so 450 ms of no movement with
         * data waiting cannot be anything but a stall.
         */
        private const val STALL_THRESHOLD_FAST_MS = 450L

        /**
         * Slow path: the position is frozen but nothing is buffered ahead — this
         * could be a legitimate decode/IO wait, so stay conservative before
         * touching the engine.
         */
        private const val STALL_THRESHOLD_SLOW_MS = 2000L

        /**
         * How far decoded audio must be buffered beyond the frozen position for
         * the fast path to apply.
         */
        private const val STALL_BUFFERED_AHEAD_MS = 700L

        /** Soft recoveries (flush via seek) before escalating to a full re-prepare. */
        private const val STALL_SOFT_RECOVERY_ATTEMPTS = 2

        /** Total recovery attempts before giving up and reporting the player as stopped. */
        private const val STALL_MAX_RECOVERY_ATTEMPTS = 4

        /** Slack at the end of the track where a frozen position is the natural EOS drain. */
        private const val STALL_END_OF_TRACK_SLACK_MS = 250L
    }

    // Position tracking for Signalsmith mode
    // When using Signalsmith, ExoPlayer runs at 1.0x but we need to report adjusted position
    private var signalsmithSpeed: Float = 1.0f
    private var lastSpeedChangePosition: Long = 0  // ExoPlayer position when speed changed
    private var lastSpeedChangeContentPosition: Long = 0  // Actual content position when speed changed
    private var lastSpeedChangeTime: Long = 0  // System time when speed changed

    class ExoPlayerListener(private val wrappedPlayer: WrappedPlayer) : androidx.media3.common.Player.Listener {
        override fun onPlayerError(error: PlaybackException) {
            // A player error leaves ExoPlayer idle: playback HAS stopped. Route
            // through onPlaybackError so Dart learns the player is no longer
            // playing (the error stream alone is ignored by most callers).
            if (error.errorCode == PlaybackException.ERROR_CODE_PARSING_CONTAINER_UNSUPPORTED ||
                error.errorCode == PlaybackException.ERROR_CODE_IO_FILE_NOT_FOUND
            ) {
                wrappedPlayer.onPlaybackError(
                    errorCode = "AndroidAudioError",
                    errorMessage = "Failed to set source. For troubleshooting, see: " +
                        "https://github.com/bluefireteam/audioplayers/blob/main/troubleshooting.md",
                    errorDetails = "${error.errorCodeName}\n${error.message}\n${error.stackTraceToString()}",
                )
                return
            }
            wrappedPlayer.onPlaybackError(
                errorCode = error.errorCodeName,
                errorMessage = error.message,
                errorDetails = error.stackTraceToString(),
            )
        }

        override fun onPlaybackStateChanged(playbackState: Int) {
            when (playbackState) {
                Player.STATE_IDLE -> {} // TODO(gustl22): may can use or leave as no-op
                Player.STATE_BUFFERING -> wrappedPlayer.onBuffering(0)
                Player.STATE_READY -> wrappedPlayer.onPrepared()
                Player.STATE_ENDED -> wrappedPlayer.onCompletion()
            }
        }
    }

    private var player: ExoPlayer

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private var channelMixingAudioProcessor = AdaptiveChannelMixingAudioProcessor()
    
    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private var signalsmithAudioProcessor = SignalsmithAudioProcessor()

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private var clickTrackAudioProcessor = ClickTrackAudioProcessor()

    private lateinit var audioSink: AudioSink
    
    // Track whether Signalsmith is available and should be used for rate changes
    private var useSignalsmithForRate = true

    // Native gapless loop region (RL-73): a PlayerMessage scheduled at the
    // loop-end position wraps the playhead back to the loop start on the
    // engine side, removing the Dart detection + platform-channel latency.
    private var loopRegion: LoopRegion? = null

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private var loopMessage: PlayerMessage? = null

    // ---- Stall watchdog (RL: "audio just stops, play button still says playing") ----
    //
    // Field evidence (Pixel 8a, media3 1.9.0): the engine sat in playWhenReady
    // with its position frozen for minutes while AudioFlinger removed the
    // AudioTrack for underrun once per second ("BUFFER TIMEOUT ... due to
    // underrun") and ExoPlayer flapped READY↔BUFFERING — i.e. the sink's
    // AudioTrack was no longer being fed/played out, but no error was raised,
    // so neither Dart nor the UI ever learned about it. The user's manual fix
    // (seek, then pause/play) is exactly a sink flush + restart. This watchdog
    // automates that: while playing, sample the position every STALL_POLL_MS;
    // if it has not advanced for STALL_THRESHOLD_MS (and we are not at the end
    // of the track), recover — first by a flush-seek to the current position
    // (releases and recreates the AudioTrack, resets every AudioProcessor),
    // then by a full stop/prepare/seek/play — and report diagnostics to Dart.
    private val stallHandler: Handler by lazy { Handler(player.applicationLooper) }
    private var stallWatchdogArmed = false
    private var stallLastPositionMs = Long.MIN_VALUE
    private var stallLastAdvanceElapsedMs = 0L
    private var stallRecoveryAttempts = 0
    private var stallRecoveryInProgress = false

    // Diagnostics counters for the stall report.
    private var audioUnderrunCount = 0
    private var lastAudioSinkError: String? = null
    private var lastPlaybackStateForDiag = Player.STATE_IDLE
    private var playbackStateChangeCount = 0

    private val stallCheck = object : Runnable {
        override fun run() {
            if (!stallWatchdogArmed) return
            try {
                checkForStall()
            } catch (e: Exception) {
                // The watchdog must never take playback down with it.
                Log.w(TAG, "Stall check failed", e)
            }
            if (stallWatchdogArmed) {
                stallHandler.postDelayed(this, STALL_POLL_MS)
            }
        }
    }

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private val analyticsListener = object : AnalyticsListener {
        override fun onAudioUnderrun(
            eventTime: AnalyticsListener.EventTime,
            bufferSize: Int,
            bufferSizeMs: Long,
            elapsedSinceLastFeedMs: Long,
        ) {
            audioUnderrunCount++
            Log.w(TAG, "Audio underrun #$audioUnderrunCount (bufferSize=$bufferSize, bufferSizeMs=$bufferSizeMs, sinceLastFeedMs=$elapsedSinceLastFeedMs)")
        }

        override fun onAudioSinkError(eventTime: AnalyticsListener.EventTime, audioSinkError: Exception) {
            lastAudioSinkError = "${audioSinkError.javaClass.simpleName}: ${audioSinkError.message}"
            Log.w(TAG, "Audio sink error: $lastAudioSinkError")
        }

        override fun onPlaybackStateChanged(eventTime: AnalyticsListener.EventTime, state: Int) {
            lastPlaybackStateForDiag = state
            playbackStateChangeCount++
        }
    }

    private fun armStallWatchdog() {
        // Re-arming while armed must NOT reset the tracking: a stalled engine
        // flaps READY↔BUFFERING and every READY re-enters start() (prepared →
        // focus → start); resetting here would hide exactly the stall we are
        // trying to catch.
        if (stallWatchdogArmed) return
        stallWatchdogArmed = true
        resetStallTracking()
        stallHandler.postDelayed(stallCheck, STALL_POLL_MS)
    }

    private fun disarmStallWatchdog() {
        stallWatchdogArmed = false
        stallHandler.removeCallbacks(stallCheck)
        resetStallTracking()
    }

    private fun resetStallTracking() {
        stallLastPositionMs = Long.MIN_VALUE
        stallLastAdvanceElapsedMs = SystemClock.elapsedRealtime()
    }

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private fun checkForStall() {
        if (stallRecoveryInProgress) return
        if (!player.playWhenReady) {
            resetStallTracking()
            return
        }
        val state = player.playbackState
        if (state == Player.STATE_IDLE || state == Player.STATE_ENDED) {
            resetStallTracking()
            return
        }

        val now = SystemClock.elapsedRealtime()
        val position = player.currentPosition
        if (position != stallLastPositionMs) {
            // Healthy: the engine is moving. A sustained healthy stretch also
            // clears the attempt budget for the next, unrelated stall.
            if (stallLastPositionMs != Long.MIN_VALUE &&
                now - stallLastAdvanceElapsedMs < STALL_THRESHOLD_FAST_MS
            ) {
                stallRecoveryAttempts = 0
            }
            stallLastPositionMs = position
            stallLastAdvanceElapsedMs = now
            return
        }

        // Choose the threshold by whether decoded audio is already waiting: if
        // it is, the stall is real and there is nothing legitimate to wait for,
        // so recover fast; otherwise stay conservative (could be a decode/IO
        // wait). bufferedPosition is in the same media-time space as position.
        val bufferedAheadMs = player.bufferedPosition - position
        val threshold = if (bufferedAheadMs >= STALL_BUFFERED_AHEAD_MS) {
            STALL_THRESHOLD_FAST_MS
        } else {
            STALL_THRESHOLD_SLOW_MS
        }
        val frozenForMs = now - stallLastAdvanceElapsedMs
        if (frozenForMs < threshold) return

        // Frozen at (or past) the end of the track: that is the normal EOS
        // drain, ExoPlayer will report ENDED by itself.
        val duration = player.duration
        if (duration != TIME_UNSET && position >= duration - STALL_END_OF_TRACK_SLACK_MS) {
            resetStallTracking()
            return
        }

        stallRecoveryAttempts++
        val diagnostics = buildStallDiagnostics(position, frozenForMs)
        Log.e(TAG, "Playback stalled (attempt $stallRecoveryAttempts): $diagnostics")

        if (stallRecoveryAttempts > STALL_MAX_RECOVERY_ATTEMPTS) {
            // Give up: stop hammering the engine, tell Dart playback is over.
            disarmStallWatchdog()
            player.pause()
            wrappedPlayer.onStall(diagnostics, recovered = false)
            return
        }

        stallRecoveryInProgress = true
        try {
            val contentPositionMs = getCurrentPosition().toLong().coerceAtLeast(0L)
            if (stallRecoveryAttempts <= STALL_SOFT_RECOVERY_ATTEMPTS) {
                // Soft: a seek flushes the sink — the AudioTrack is released and
                // recreated, every AudioProcessor is flushed — and re-anchors
                // the click grid / Signalsmith tracking like any user seek.
                performSeek(contentPositionMs)
            } else {
                // Hard: rebuild the whole pipeline (renderers, decoder, sink).
                player.stop()
                player.prepare()
                performSeek(contentPositionMs)
            }
            player.play()
            wrappedPlayer.onStall(diagnostics, recovered = true)
        } finally {
            stallRecoveryInProgress = false
            // Give the recovery a full threshold before judging it.
            resetStallTracking()
        }
    }

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private fun buildStallDiagnostics(positionMs: Long, frozenForMs: Long): String {
        return "exoPositionMs=$positionMs frozenForMs=$frozenForMs " +
            "state=${player.playbackState} lastStateEvent=$lastPlaybackStateForDiag " +
            "stateChanges=$playbackStateChangeCount playWhenReady=${player.playWhenReady} " +
            "isPlaying=${player.isPlaying} bufferedMs=${player.bufferedPosition} " +
            "totalBufferedMs=${player.totalBufferedDuration} isLoading=${player.isLoading} " +
            "durationMs=${player.duration} contentPositionMs=${getCurrentPosition()} " +
            "speed=$signalsmithSpeed useSignalsmithForRate=$useSignalsmithForRate " +
            // Processor-level state: distinguishes a Signalsmith stall (sink
            // still feeding it, zero output) from a downstream AudioTrack freeze
            // (sink stopped feeding it). This is the discriminator the plain
            // "signalsmith=true" flag could not give.
            "${signalsmithAudioProcessor.diagnostics()} " +
            "clickTrack=${clickTrackAudioProcessor.isEnabledForDiagnostics()} " +
            "loopRegion=$loopRegion underruns=$audioUnderrunCount " +
            "lastSinkError=$lastAudioSinkError attempts=$stallRecoveryAttempts " +
            "sdk=${Build.VERSION.SDK_INT} device=${Build.MANUFACTURER}/${Build.MODEL}"
    }

    init {
        player = createPlayer(appContext)
    }

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private fun createPlayer(appContext: Context): ExoPlayer {
        val renderersFactory = object : DefaultRenderersFactory(appContext) {
            override fun buildAudioSink(
                context: Context,
                enableFloatOutput: Boolean,
                enableAudioTrackPlaybackParams: Boolean,
            ): AudioSink {
                // Click track first: its frames are pure media time (ExoPlayer
                // runs at 1.0x, all speed change happens in Signalsmith after
                // it), so metronome clicks are placed sample-exactly and
                // independent of playback speed. Then Signalsmith for
                // time-stretching, then channel mixing for balance.
                audioSink = DefaultAudioSink.Builder(appContext)
                    .setAudioProcessors(
                        arrayOf(clickTrackAudioProcessor, signalsmithAudioProcessor, channelMixingAudioProcessor),
                    )
                    .build()
                return audioSink
            }
        }

        return ExoPlayer.Builder(appContext).setRenderersFactory(renderersFactory).build().apply {
            addListener(ExoPlayerListener(wrappedPlayer))
            addAnalyticsListener(analyticsListener)
        }
    }

    override fun getDuration(): Int? {
        if (player.isCurrentMediaItemLive) {
            return null
        }
        return (player.duration.takeUnless { it == TIME_UNSET })?.toInt()
    }

    override fun getCurrentPosition(): Int {
        val exoPosition = player.currentPosition

        // When using Signalsmith, ExoPlayer runs at 1.0x but audio plays at signalsmithSpeed
        // We need to calculate the actual content position
        if (useSignalsmithForRate && signalsmithSpeed != 1.0f) {
            // Calculate how much ExoPlayer has advanced since the last speed change
            val exoAdvance = exoPosition - lastSpeedChangePosition
            // The actual content has advanced at signalsmithSpeed rate
            val contentAdvance = (exoAdvance * signalsmithSpeed).toLong()
            // Return the adjusted content position
            val adjustedPosition = lastSpeedChangeContentPosition + contentAdvance
            return adjustedPosition.toInt()
        }

        return exoPosition.toInt()
    }

    override fun start() {
        // After a playback error (or a failed stall recovery) ExoPlayer is
        // idle; play() alone would be a silent no-op. Re-prepare so the
        // user's next tap on play actually produces sound again.
        if (player.playbackState == Player.STATE_IDLE && player.mediaItemCount > 0) {
            Log.i(TAG, "start() on an idle player: re-preparing")
            player.prepare()
        }
        player.play()
        armStallWatchdog()
    }

    override fun pause() {
        disarmStallWatchdog()
        player.pause()
    }

    override fun stop() {
        disarmStallWatchdog()
        player.pause()
        // Anchor before the seek: the sink flush it triggers arrives later
        // on the playback thread and adopts this position.
        clickTrackAudioProcessor.setPendingAnchor(0)
        player.seekTo(0)
        // Reset position tracking
        lastSpeedChangePosition = 0
        lastSpeedChangeContentPosition = 0
        rescheduleLoopMessage()
    }

    override fun seekTo(position: Int) {
        performSeek(position.toLong())
        wrappedPlayer.onSeekComplete()
    }

    /**
     * Shared seek path for user seeks and native loop wraps. Anchors the
     * click grid before the seek (the sink flush it triggers arrives later on
     * the playback thread and adopts this position), resets the Signalsmith
     * position-tracking anchors, and reschedules the loop-wrap message whose
     * exo-space position depends on those anchors. Deliberately does NOT
     * notify seek completion — callers decide which event the seek surfaces
     * as (seekComplete vs loopWrap).
     */
    private fun performSeek(positionMs: Long) {
        clickTrackAudioProcessor.setPendingAnchor(positionMs)
        player.seekTo(positionMs)

        // The seek position is the new content position
        lastSpeedChangePosition = positionMs
        lastSpeedChangeContentPosition = positionMs
        lastSpeedChangeTime = System.currentTimeMillis()

        rescheduleLoopMessage()
    }

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    override fun release() {
        disarmStallWatchdog()
        loopMessage?.cancel()
        loopMessage = null
        // Drop the region too: WrappedPlayer re-applies it via
        // configAndPrepare on the next source, so keeping it here would only
        // let setSource() schedule a stale message against the old bounds.
        loopRegion = null
        player.stop()
        player.clearMediaItems()
    }

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    override fun dispose() {
        release()
        player.removeAnalyticsListener(analyticsListener)
        player.release()
    }

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    override fun setVolume(leftVolume: Float, rightVolume: Float) {
        // AdaptiveChannelMixingAudioProcessor looks up the matrix by the
        // *source's* channel count at queueInput time. Register an entry for
        // both mono (channelCount = 1) and stereo (channelCount = 2) inputs,
        // otherwise mono sources fall through `matrixByInputChannelCount[1] == null`
        // and play back at full volume regardless of the requested level.
        this.channelMixingAudioProcessor.putChannelMixingMatrix(
            ChannelMixingMatrix(2, 2, floatArrayOf(leftVolume, 0f, 0f, rightVolume)),
        )
        // For mono input, balance has no meaning — average left/right into a
        // single scalar so callers that pass differing left/right volumes
        // still produce a sensible perceived level.
        val monoVolume = (leftVolume + rightVolume) / 2f
        this.channelMixingAudioProcessor.putChannelMixingMatrix(
            ChannelMixingMatrix(1, 1, floatArrayOf(monoVolume)),
        )
    }

    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    override fun setRate(rate: Float) {
        Log.i(TAG, "setRate called: rate=$rate, useSignalsmithForRate=$useSignalsmithForRate")
        if (useSignalsmithForRate) {
            // Capture current position before changing speed for position tracking
            val currentExoPosition = player.currentPosition
            val currentContentPosition = getCurrentPosition().toLong()

            // Use Signalsmith for pitch-preserving time-stretching
            Log.i(TAG, "Using Signalsmith for rate change")
            signalsmithAudioProcessor.setSpeed(rate)
            // Keep ExoPlayer at 1.0x speed - Signalsmith handles the actual tempo change
            player.setPlaybackSpeed(1.0f)

            // Update position tracking for adjusted position calculation
            lastSpeedChangePosition = currentExoPosition
            lastSpeedChangeContentPosition = currentContentPosition
            lastSpeedChangeTime = System.currentTimeMillis()
            signalsmithSpeed = rate

            Log.i(TAG, "Position tracking updated: exoPos=$currentExoPosition, contentPos=$currentContentPosition, speed=$rate")
        } else {
            // Fallback to native speed control (changes pitch along with speed)
            Log.i(TAG, "Using native ExoPlayer speed control")
            signalsmithAudioProcessor.setSpeed(1.0f)
            player.setPlaybackSpeed(rate)
            // Reset Signalsmith tracking
            signalsmithSpeed = 1.0f
        }
        // The anchors (and thus the exo-space loop-end position) changed.
        rescheduleLoopMessage()
    }
    
    /**
     * Set an independent pitch shift, applied via the Signalsmith processor.
     * Time-neutral: does not affect playback speed or position tracking.
     * Note: only takes effect while the Signalsmith processor is enabled
     * (i.e. setPreservePitch(false) would also disable pitch shifting).
     */
    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    override fun setPitchShift(pitchShift: Float) {
        Log.i(TAG, "setPitchShift called: $pitchShift")
        signalsmithAudioProcessor.setPitchScale(pitchShift.toDouble())
    }

    /**
     * Configure (or clear) the in-pipeline metronome click track. Applied
     * atomically; takes effect within one audio buffer, no flush needed.
     */
    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    override fun setClickTrack(config: ClickTrackConfig?) {
        Log.i(TAG, "setClickTrack called: $config")
        clickTrackAudioProcessor.setConfig(config)
    }

    /**
     * Sets (or clears) the native gapless loop region.
     *
     * A media3 [PlayerMessage] is scheduled at the loop-end position and its
     * handler seeks back to the loop start through the same path as a user
     * seek — so the click grid re-anchors via the pending-anchor protocol and
     * the Signalsmith position tracking resets, exactly as the metronome
     * design requires (the RL-54 decision: `REPEAT_MODE_ONE`/
     * `ClippingMediaSource` would bypass both).
     */
    override fun setLoopRegion(region: LoopRegion?) {
        Log.i(TAG, "setLoopRegion called: $region")
        loopRegion = region
        rescheduleLoopMessage()
    }

    /**
     * (Re)schedules the loop-wrap [PlayerMessage].
     *
     * The message position must be expressed in ExoPlayer's position space,
     * not media time: with Signalsmith active, ExoPlayer runs at 1.0x while
     * the audio is stretched, so its internal position advances at playout
     * rate and [getCurrentPosition] synthesizes the media position from the
     * `lastSpeedChange*` anchors. This inverts that mapping for the loop end.
     * Consequently the message must be rescheduled whenever the anchors move:
     * every seek (including each wrap), rate change, stop, and source change.
     *
     * `deleteAfterDelivery(false)` keeps the message armed as a safety net
     * even if a reschedule is ever missed; the wrap handler's own seek
     * cancels and recreates it anyway. Delivery happens on the application
     * looper because ExoPlayer must be called from there.
     */
    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    private fun rescheduleLoopMessage() {
        loopMessage?.cancel()
        loopMessage = null
        val region = loopRegion ?: return

        val exoEndMs = if (useSignalsmithForRate && signalsmithSpeed != 1.0f) {
            lastSpeedChangePosition +
                ((region.endMs - lastSpeedChangeContentPosition) / signalsmithSpeed).toLong()
        } else {
            region.endMs.toLong()
        }

        loopMessage = player
            .createMessage { _, _ -> onLoopBoundaryReached() }
            .setLooper(player.applicationLooper)
            .setPosition(exoEndMs)
            .setDeleteAfterDelivery(false)
            .send()
    }

    private fun onLoopBoundaryReached() {
        val region = loopRegion ?: return
        performSeek(region.startMs.toLong())
        wrappedPlayer.onLoopWrap(region.startMs)
    }

    /**
     * Enable or disable Signalsmith time-stretching for rate changes.
     * When enabled (default), playback rate changes preserve pitch.
     * When disabled, native ExoPlayer speed control is used (pitch changes with speed).
     */
    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    fun setPreservePitch(preservePitch: Boolean) {
        useSignalsmithForRate = preservePitch
        signalsmithAudioProcessor.setEnabled(preservePitch)
    }

    override fun setLooping(looping: Boolean) {
        player.repeatMode = if (looping) {
            Player.REPEAT_MODE_ONE
        } else {
            Player.REPEAT_MODE_OFF
        }
    }

    override fun updateContext(context: AudioContextAndroid) {
        val builder = AudioAttributes.Builder()
        builder.setContentType(context.contentType)
        builder.setUsage(context.usageType)

        player.setAudioAttributes(
            builder.build(),
            false,
        )
    }

    @RequiresApi(Build.VERSION_CODES.M)
    @androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
    override fun setSource(source: Source) {
        player.clearMediaItems()
        // A new item starts at media position 0 — re-anchor the click grid.
        clickTrackAudioProcessor.setPendingAnchor(0)
        // Reset position tracking for new source
        lastSpeedChangePosition = 0
        lastSpeedChangeContentPosition = 0
        signalsmithSpeed = 1.0f

        // Any pending loop message refers to the old timeline; recreate it
        // against the new one (WrappedPlayer re-applies the region via
        // configAndPrepare, but a stale message must not survive until then).
        rescheduleLoopMessage()

        if (source is UrlSource) {
            player.setMediaItem(MediaItem.fromUri(source.url))
        } else if (source is BytesSource) {
            val byteArrayDataSource = ByteArrayDataSource(source.data)
            val factory = DataSource.Factory { byteArrayDataSource; }
            val mediaSource: MediaSource = ProgressiveMediaSource.Factory(factory).createMediaSource(
                MediaItem.fromUri(Uri.EMPTY),
            )
            player.setMediaSource(mediaSource)
        }
    }

    override fun prepare() {
        player.prepare()
    }
}

/**
 * See Implementation of [androidx.media3.common.audio.ChannelMixingAudioProcessor] for reference.
 * See: https://github.com/androidx/media/blob/8ea49025aaf14c7e7d953df8ca2f08a76d9d4275/libraries/common/src/main/java/androidx/media3/common/audio/ChannelMixingAudioProcessor.java
 */
@androidx.annotation.OptIn(androidx.media3.common.util.UnstableApi::class)
class AdaptiveChannelMixingAudioProcessor : BaseAudioProcessor() {
    private val matrixByInputChannelCount: SparseArray<ChannelMixingMatrix?> = SparseArray<ChannelMixingMatrix?>()

    fun putChannelMixingMatrix(matrix: ChannelMixingMatrix) {
        matrixByInputChannelCount.put(matrix.inputChannelCount, matrix)
    }

    @Throws(UnhandledAudioFormatException::class)
    override fun onConfigure(inputAudioFormat: AudioProcessor.AudioFormat): AudioProcessor.AudioFormat {
        if (inputAudioFormat.encoding != C.ENCODING_PCM_16BIT) {
            throw UnhandledAudioFormatException(inputAudioFormat)
        } else {
            // We keep the same format; we're not altering the channel count.
            return inputAudioFormat
        }
    }

    override fun queueInput(inputBuffer: ByteBuffer) {
        val channelMixingMatrix = matrixByInputChannelCount[inputAudioFormat.channelCount]
        if (channelMixingMatrix == null || channelMixingMatrix.isIdentity) {
            // No need to transform, if balance is equalized.
            val outputBuffer = this.replaceOutputBuffer(inputBuffer.remaining())
            if (inputBuffer.hasRemaining()) {
                outputBuffer.put(inputBuffer)
            }
            outputBuffer.flip()
            return
        }

        val outputBuffer = this.replaceOutputBuffer(inputBuffer.remaining())
        val inputChannelCount = channelMixingMatrix.inputChannelCount
        val outputChannelCount = channelMixingMatrix.outputChannelCount
        val outputFrame = FloatArray(outputChannelCount)

        while (inputBuffer.hasRemaining()) {
            var inputValue: Short
            var inputChannelIndex = 0
            while (inputChannelIndex < inputChannelCount) {
                inputValue = inputBuffer.getShort()

                for (outputChannelIndex in 0 until outputChannelCount) {
                    outputFrame[outputChannelIndex] += channelMixingMatrix.getMixingCoefficient(
                        inputChannelIndex,
                        outputChannelIndex,
                    ) * inputValue.toFloat()
                }
                ++inputChannelIndex
            }

            inputChannelIndex = 0
            while (inputChannelIndex < outputChannelCount) {
                inputValue =
                    outputFrame[inputChannelIndex].toInt().coerceIn(-32768, 32767).toShort()
                outputBuffer.put((inputValue.toInt() and 255).toByte())
                outputBuffer.put((inputValue.toInt() shr 8 and 255).toByte())
                outputFrame[inputChannelIndex] = 0.0f
                ++inputChannelIndex
            }
        }
        outputBuffer.flip()
    }
}
