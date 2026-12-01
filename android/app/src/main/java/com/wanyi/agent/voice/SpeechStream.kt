package com.wanyi.agent.voice

import android.content.Context
import android.content.Intent
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.speech.RecognitionListener
import android.speech.RecognizerIntent
import android.speech.SpeechRecognizer
import android.util.Log
import java.io.File
import java.io.RandomAccessFile

internal const val SPEECH_TAG = "WanyiSpeech"

/**
 * The system speech recognizer as a stream of segments, shared by the wake
 * word listener, voice messages and voice calls (the Android counterpart of
 * ios/App/Speech.swift's SpeechStream). Only one stream should run at a time;
 * [VoiceHub] coordinates that.
 *
 * The recognizer owns the microphone and ends a segment on its own after a
 * pause; the stream then starts the next one, so listening is continuous.
 * The audio the recognizer reports through onBufferReceived (16 kHz mono
 * PCM on the engines that report it) is written to a WAV file when asked,
 * which is how a voice message gets its playable clip. An engine that
 * reports no audio still yields transcripts, and an empty recording.
 *
 * Main thread only.
 */
class SpeechStream(private val context: Context) {
    /** The current segment's transcript so far (partial results). */
    var onTranscript: ((String) -> Unit)? = null
    /** A segment ended with this transcript (not called for empty ones). */
    var onSegmentEnd: ((String) -> Unit)? = null
    /** A recognizer error worth showing; the stream keeps retrying. */
    var onError: ((String) -> Unit)? = null

    var isRunning = false
        private set

    private val handler = Handler(Looper.getMainLooper())
    private var recognizer: SpeechRecognizer? = null
    private var listening = false
    private var segmentText = ""
    private var failures = 0
    private var recording: WavWriter? = null
    private var finishing: ((String) -> Unit)? = null
    private var generation = 0
    private var segmentStartedAt = 0L

    // Format check: the bytes per second the engine actually delivers.
    private var audioBytes = 0L
    private var audioSince = 0L

    /**
     * Starts listening; with [recordTo], the recognizer's audio is also
     * written to that WAV file. False when no recognizer is available.
     */
    fun start(recordTo: File? = null): Boolean {
        if (isRunning) return true
        if (!isAvailable(context)) return false
        recognizer = SpeechRecognizer.createSpeechRecognizer(context).also { it.setRecognitionListener(listener) }
        recording = recordTo?.let { WavWriter(it) }
        isRunning = true
        failures = 0
        audioBytes = 0
        audioSince = SystemClock.elapsedRealtime()
        startSegment()
        return true
    }

    /** Ends the current segment without reporting it and starts an empty one. */
    fun restartSegment() {
        if (!isRunning) return
        segmentText = ""
        recognizer?.cancel()
        listening = false
        startSegment()
    }

    /**
     * Closes the current recording and continues into [next] (null stops
     * recording). Returns the closed file and its duration, or null.
     */
    fun rotateRecording(next: File?): Pair<File, Long>? {
        val old = recording
        recording = next?.let { WavWriter(it) }
        return old?.close()?.let { old.file to it }
    }

    /**
     * Stops listening and waits (up to [timeoutMs]) for the final transcript
     * of the current segment, then releases everything.
     */
    fun finish(timeoutMs: Long = 2500, done: (String) -> Unit) {
        if (!isRunning) { done(segmentText); return }
        if (!listening) {
            val text = segmentText
            stop()
            done(text)
            return
        }
        finishing = done
        recognizer?.stopListening()
        val current = generation
        handler.postDelayed({ if (generation == current && finishing != null) completeFinish() }, timeoutMs)
    }

    /** Stops at once; the recording is closed and kept. */
    fun stop() {
        if (!isRunning) return
        isRunning = false
        generation++
        handler.removeCallbacksAndMessages(null)
        finishing?.let { finishing = null; it(segmentText) }
        listening = false
        recognizer?.cancel()
        recognizer?.destroy()
        recognizer = null
        recording?.close()
        recording = null
        segmentText = ""
    }

    private fun completeFinish() {
        val done = finishing ?: return
        finishing = null
        val text = segmentText
        stop()
        done(text)
    }

    private fun startSegment() {
        if (!isRunning) return
        generation++
        segmentText = ""
        val intent = Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH).apply {
            putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM)
            putExtra(RecognizerIntent.EXTRA_LANGUAGE, "zh-CN")
            putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true)
            putExtra(RecognizerIntent.EXTRA_CALLING_PACKAGE, context.packageName)
            putExtra(RecognizerIntent.EXTRA_MAX_RESULTS, 1)
        }
        try {
            recognizer?.startListening(intent)
            listening = true
            segmentStartedAt = SystemClock.elapsedRealtime()
        } catch (e: Exception) {
            Log.w(SPEECH_TAG, "startListening failed", e)
            scheduleRestart()
        }
    }

    private fun segmentEnded(text: String?) {
        listening = false
        if (text != null) segmentText = text
        if (finishing != null) { completeFinish(); return }
        val ended = segmentText
        segmentText = ""
        if (ended.isNotBlank()) {
            failures = 0
            onSegmentEnd?.invoke(ended)
        }
        if (isRunning && !listening) scheduleRestart()
    }

    /** The next segment, backing off so a persistent error does not spin. */
    private fun scheduleRestart() {
        val delay = minOf(5000L, 200L shl minOf(failures, 4))
        val current = generation
        handler.postDelayed({ if (isRunning && generation == current && !listening) startSegment() }, delay)
    }

    private val listener = object : RecognitionListener {
        override fun onReadyForSpeech(params: Bundle?) = Unit
        override fun onBeginningOfSpeech() = Unit
        override fun onRmsChanged(rmsdB: Float) = Unit
        override fun onEndOfSpeech() = Unit
        override fun onEvent(eventType: Int, params: Bundle?) = Unit

        override fun onBufferReceived(buffer: ByteArray?) {
            if (buffer == null) return
            recording?.write(buffer)
            audioBytes += buffer.size
            if (audioBytes in 1..buffer.size.toLong() || audioBytes % (64 * 1024) < buffer.size) {
                val seconds = (SystemClock.elapsedRealtime() - audioSince) / 1000.0
                Log.d(SPEECH_TAG, "audio bytes=$audioBytes in ${"%.1f".format(seconds)}s")
            }
        }

        override fun onPartialResults(partialResults: Bundle?) {
            val text = first(partialResults) ?: return
            if (text != segmentText) {
                segmentText = text
                onTranscript?.invoke(text)
            }
        }

        override fun onResults(results: Bundle?) {
            val text = first(results)
            if (text != null && text != segmentText) onTranscript?.invoke(text)
            segmentEnded(text)
        }

        override fun onError(error: Int) {
            Log.d(SPEECH_TAG, "recognizer error $error")
            // A cancelled segment can report ERROR_CLIENT after the next one
            // started; that late error is not about the new segment.
            if (error == SpeechRecognizer.ERROR_CLIENT && listening &&
                SystemClock.elapsedRealtime() - segmentStartedAt < 500) return
            val benign = error == SpeechRecognizer.ERROR_NO_MATCH ||
                error == SpeechRecognizer.ERROR_SPEECH_TIMEOUT ||
                error == SpeechRecognizer.ERROR_CLIENT
            if (!benign) failures++
            when (error) {
                SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS -> {
                    onError?.invoke("没有麦克风权限")
                    stop()
                    return
                }
                SpeechRecognizer.ERROR_NETWORK, SpeechRecognizer.ERROR_NETWORK_TIMEOUT ->
                    onError?.invoke("语音识别需要网络")
                SpeechRecognizer.ERROR_RECOGNIZER_BUSY -> recognizer?.cancel()
            }
            segmentEnded(null)
        }
    }

    private fun first(bundle: Bundle?): String? =
        bundle?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)?.firstOrNull()?.trim()

    companion object {
        fun isAvailable(context: Context): Boolean = SpeechRecognizer.isRecognitionAvailable(context)

        /** Letters and digits only, so punctuation and spaces do not break a match. */
        fun normalize(text: String): String = text.lowercase().filter { it.isLetterOrDigit() }
    }
}

/**
 * 16 kHz mono 16-bit PCM to a WAV file; the header is completed on close.
 * Thread-confined to the main thread like the stream that feeds it.
 */
class WavWriter(val file: File, private val sampleRate: Int = 16000) {
    private val out = RandomAccessFile(file.also { it.parentFile?.mkdirs() }, "rw").apply {
        setLength(0)
        write(ByteArray(44))
    }
    private var bytes = 0L
    private var closed = false

    fun write(pcm: ByteArray) {
        if (closed) return
        out.write(pcm)
        bytes += pcm.size
    }

    /** Finalizes the file; returns its duration in milliseconds. */
    fun close(): Long {
        if (closed) return bytes * 1000 / (sampleRate * 2)
        closed = true
        normalize()
        out.seek(0)
        out.write(header(bytes))
        out.close()
        return bytes * 1000 / (sampleRate * 2)
    }

    /**
     * The recognizer's audio is quiet (peaks around -20 dBFS): raise the peak
     * to about -3 dBFS, at most 8x, so a voice message plays at a normal level.
     */
    private fun normalize() {
        if (bytes < 2 || bytes > 8L * 1024 * 1024) return
        val pcm = ByteArray(bytes.toInt())
        out.seek(44)
        out.readFully(pcm)
        val samples = java.nio.ByteBuffer.wrap(pcm).order(java.nio.ByteOrder.LITTLE_ENDIAN).asShortBuffer()
        var peak = 1
        for (i in 0 until samples.limit()) peak = maxOf(peak, kotlin.math.abs(samples.get(i).toInt()))
        val gain = minOf(8.0, 23000.0 / peak)
        if (gain <= 1.05) return
        for (i in 0 until samples.limit()) {
            samples.put(i, (samples.get(i) * gain).toInt().coerceIn(-32768, 32767).toShort())
        }
        out.seek(44)
        out.write(pcm)
    }

    private fun header(dataBytes: Long): ByteArray {
        val b = java.nio.ByteBuffer.allocate(44).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        b.put("RIFF".toByteArray()).putInt((36 + dataBytes).toInt()).put("WAVE".toByteArray())
        b.put("fmt ".toByteArray()).putInt(16).putShort(1).putShort(1)
        b.putInt(sampleRate).putInt(sampleRate * 2).putShort(2).putShort(16)
        b.put("data".toByteArray()).putInt(dataBytes.toInt())
        return b.array()
    }
}
