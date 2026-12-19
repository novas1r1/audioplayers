package xyz.luan.audioplayers.player

import android.content.Context
import android.media.AudioManager
import xyz.luan.audioplayers.AudioContextAndroid
import xyz.luan.audioplayers.AudioplayersPlugin
import xyz.luan.audioplayers.EventHandler
import xyz.luan.audioplayers.ReleaseMode
import xyz.luan.audioplayers.source.Source
import kotlin.math.min

class WrappedPlayer internal constructor(
    private val ref: AudioplayersPlugin,
    val eventHandler: EventHandler,
    var context: AudioContextAndroid,
) {
    private var player: PlayerWrapper? = null

    init {
        createPlayer().also {
            player = it
        }
    }
    var source: Source? = null
        set(value) {
            if (field != value) {
                field = value
                prepared = false
                if (value != null) {
                    released = false
                    player?.setSource(value)
                    player?.configAndPrepare()
                } else {
                    released = true
                    playing = false
                    player?.release()
                }
            } else {
                ref.handlePrepared(this, true)
            }
        }

    var volume = 1.0f
        set(value) {
            if (field != value) {
                field = value
                if (!released) {
                    player?.setVolumeAndBalance(value, balance)
                }
            }
        }

    var balance = 0.0f
        set(value) {
            if (field != value) {
                field = value
                if (!released) {
                    player?.setVolumeAndBalance(volume, value)
                }
            }
        }

    var rate = 1.0f
        set(value) {
            if (field != value) {
                field = value
                // Not only while playing: ExoPlayer takes a new rate at any
                // time without starting, and nothing re-applies it on start.
                if (!released) {
                    player?.setRate(value)
                }
            }
        }

    var pitchShift = 1.0f
        set(value) {
            if (field != value) {
                field = value
                if (!released) {
                    player?.setPitchShift(value)
                }
            }
        }

    var clickTrack: ClickTrackConfig? = null
        set(value) {
            if (field != value) {
                field = value
                if (!released) {
                    player?.setClickTrack(value)
                }
            }
        }

    var loopRegion: LoopRegion? = null
        set(value) {
            if (field != value) {
                field = value
                if (!released) {
                    player?.setLoopRegion(value)
                }
            }
        }

    var releaseMode = ReleaseMode.RELEASE
        set(value) {
            if (field != value) {
                field = value
                if (!released) {
                    player?.setLooping(isLooping)
                }
            }
        }

    val isLooping: Boolean
        get() = releaseMode == ReleaseMode.LOOP

    var released = true

    var prepared: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                ref.handlePrepared(this, value)
            }
        }

    var playing = false
    var shouldSeekTo = -1

    /**
     * True while a transient audio-focus loss has paused the engine underneath
     * a [playing] == true state. Cleared when focus is regained (engine
     * restarted) or when Dart itself pauses/resumes.
     */
    private var suspendedByFocusLoss = false

    private val focusManager = FocusManager.create(
        this,
        onGranted = {
            // Check if in playing state, as the focus can also be gained e.g. after a phone call, even if not playing.
            if (playing) {
                player?.start()
                if (suspendedByFocusLoss) {
                    suspendedByFocusLoss = false
                    notifyPlayingChanged(true, "focusGain")
                }
            }
        },
        onLoss = { isTransient ->
            if (isTransient) {
                // Do not check or set playing state, as the state should be recovered after granting focus again.
                player?.pause()
                if (playing) {
                    suspendedByFocusLoss = true
                    notifyPlayingChanged(false, "focusLossTransient")
                }
            } else {
                // Audio focus won't be recovered
                val wasPlaying = playing
                pause()
                if (wasPlaying) {
                    notifyPlayingChanged(false, "focusLoss")
                }
            }
        },
    )

    /**
     * Surfaces an engine-side playing-state change to Dart (see
     * [AudioplayersPlugin.handlePlayingChanged]). Only called for changes Dart
     * did not itself request.
     */
    private fun notifyPlayingChanged(isPlaying: Boolean, reason: String) {
        ref.handlePlayingChanged(this, isPlaying, reason)
    }

    fun updateAudioContext(audioContext: AudioContextAndroid) {
        if (context == audioContext) {
            return
        }
        if (context.audioFocus != AudioManager.AUDIOFOCUS_NONE &&
            audioContext.audioFocus == AudioManager.AUDIOFOCUS_NONE
        ) {
            focusManager.handleStop()
        }
        this.context = audioContext.copy()

        // AudioManager values are set globally
        audioManager.mode = context.audioMode
        audioManager.isSpeakerphoneOn = context.isSpeakerphoneOn

        player?.let { p ->
            p.stop()
            prepared = false
            // Context is only applied, once the player.reset() was called
            p.updateContext(context)
            source?.let {
                p.setSource(it)
                p.configAndPrepare()
            }
        }
    }

    // Getters

    /**
     * Returns the duration of the media in milliseconds, if available.
     */
    fun getDuration(): Int? {
        return if (prepared) player?.getDuration() else null
    }

    /**
     * Returns the current position of the playback in milliseconds, if available.
     */
    fun getCurrentPosition(): Int? {
        return if (prepared) player?.getCurrentPosition() else null
    }

    val applicationContext: Context
        get() = ref.getApplicationContext()

    val audioManager: AudioManager
        get() = ref.getAudioManager()

    /**
     * Playback handling methods
     */
    fun resume() {
        if (released) return
        // Deliberately idempotent: a resume while `playing` is already true
        // must still (re)start the engine. After a transient focus loss the
        // engine is paused underneath `playing == true`; the user tapping play
        // then has to actually produce sound, not be a no-op (which left the
        // UI stuck on "playing" with silence).
        playing = true
        suspendedByFocusLoss = false
        if (prepared) {
            requestFocusAndStart()
        }
    }

    // Try to get audio focus and then start.
    private fun requestFocusAndStart() {
        focusManager.maybeRequestAudioFocus()
    }

    fun stop() {
        focusManager.handleStop()
        if (released) {
            return
        }
        if (releaseMode != ReleaseMode.RELEASE) {
            pause()
            if (prepared) {
                player?.stop()
            }
        } else {
            release()
        }
    }

    fun release() {
        focusManager.handleStop()
        if (released) {
            return
        }
        // Releasing abandons any seek deferred while unprepared; resolve it
        // so the Dart future doesn't dangle.
        resolveDeferredSeek()
        if (playing) {
            player?.stop()
        }

        // Setting source to null will reset released, prepared and playing
        // and also calls player.release()
        source = null
    }

    fun pause() {
        suspendedByFocusLoss = false
        if (playing) {
            playing = false
            if (prepared) {
                player?.pause()
            }
        }
    }

    // seek operations cannot be called until after
    // the player is ready.
    fun seek(position: Int) {
        shouldSeekTo = if (prepared) {
            player?.seekTo(position)
            -1
        } else {
            position
        }
    }

    /**
     * Resolves a seek that was deferred while unprepared ([seek] stores it
     * in [shouldSeekTo]; [onPrepared] normally flushes it). Must be called
     * on every path that abandons the pending seek — a playback/load error
     * or a release — because the Dart `seek()` future waits for the
     * seek-complete event and otherwise dangles until its 30 s timeout,
     * freezing every operation queued behind it (pause, stop, loop wraps).
     */
    private fun resolveDeferredSeek() {
        if (shouldSeekTo >= 0) {
            shouldSeekTo = -1
            ref.handleSeekComplete(this)
        }
    }

    /**
     * Player callbacks
     */
    fun onPrepared() {
        prepared = true
        ref.handleDuration(this)
        if (playing) {
            requestFocusAndStart()
        }
        if (shouldSeekTo >= 0) {
            player?.seekTo(shouldSeekTo)
        }
    }

    fun onCompletion() {
        if (releaseMode != ReleaseMode.LOOP) {
            stop()
        }
        ref.handleComplete(this)
    }

    @Suppress("UNUSED_PARAMETER")
    fun onBuffering(percent: Int) {
        // TODO(luan): expose this as a stream
    }

    fun onSeekComplete() {
        ref.handleSeekComplete(this)
    }

    fun onLoopWrap(positionMs: Int) {
        ref.handleLoopWrap(this, positionMs)
    }

    fun handleLog(message: String) {
        ref.handleLog(this, message)
    }

    fun handleError(errorCode: String?, errorMessage: String?, errorDetails: Any?) {
        // A failed load never reaches onPrepared, so a deferred seek would
        // otherwise wait forever (RL: "song just stops" — one hung seek
        // froze the app's whole seek queue for 30 s and silently halted
        // loop restarts).
        resolveDeferredSeek()
        ref.handleError(this, errorCode, errorMessage, errorDetails)
    }

    /**
     * A fatal engine error (ExoPlayer `onPlayerError`): playback has stopped,
     * the engine is idle. Report the error AND tell Dart the player is no
     * longer playing — the error stream alone is ignored by most callers, so
     * the UI kept showing "playing" over silence. The next `resume()` calls
     * `start()`, which re-prepares an idle ExoPlayer (see ExoPlayerWrapper).
     */
    fun onPlaybackError(errorCode: String?, errorMessage: String?, errorDetails: Any?) {
        val wasPlaying = playing
        playing = false
        suspendedByFocusLoss = false
        handleError(errorCode, errorMessage, errorDetails)
        if (wasPlaying) {
            notifyPlayingChanged(false, "error:$errorCode")
        }
    }

    /**
     * The engine stalled (position frozen while playing) and the wrapper
     * recovered — or gave up. Forwarded to Dart as a log line with a fixed
     * prefix so the app can ship it as a diagnostic report; on a failed
     * recovery the playing state is reported as stopped too.
     */
    fun onStall(diagnostics: String, recovered: Boolean) {
        handleLog("$STALL_LOG_PREFIX recovered=$recovered $diagnostics")
        if (!recovered) {
            val wasPlaying = playing
            playing = false
            suspendedByFocusLoss = false
            if (wasPlaying) {
                notifyPlayingChanged(false, "stall")
            }
        }
    }

    companion object {
        /** Prefix of the `audio.onLog` line that carries stall diagnostics. */
        const val STALL_LOG_PREFIX = "[audioplayers-stall]"
    }

    /**
     * Internal logic. Private methods
     */

    /**
     * Create new player
     */
    private fun createPlayer(): PlayerWrapper {
        return ExoPlayerWrapper(this, ref.getApplicationContext())
    }

    private fun PlayerWrapper.configAndPrepare() {
        setVolumeAndBalance(volume, balance)
        setLooping(isLooping)
        // The time-stretch processor outlives the source, so it would keep the
        // rate of the previous one.
        setRate(rate)
        setPitchShift(pitchShift)
        setClickTrack(clickTrack)
        setLoopRegion(loopRegion)
        prepare()
    }

    private fun PlayerWrapper.setVolumeAndBalance(volume: Float, balance: Float) {
        val leftVolume = min(1f, 1f - balance) * volume
        val rightVolume = min(1f, 1f + balance) * volume
        setVolume(leftVolume, rightVolume)
    }

    fun dispose() {
        release()
        player?.dispose()
        player = null
        eventHandler.dispose()
    }
}
