// Compiled by android/scripts/check_kotlin.sh (no Compose in this file).
package com.wanyi.agent

/**
 * The message rules the core enforces, mirrored for the UI: the fixed UTF-8
 * byte budget of a core Text, image limits, and the "[图片]" tag that tells the
 * task memory an image was attached (the image itself lives only for the turn).
 *
 * <p>Pure functions so they can be unit-tested without Android. Mirrors
 * AgentSession.composeText / byteCount in ios/App/AgentSession.swift.
 */
object Composer {
    /** Largest UTF-8 byte length of one message: the core's Text capacity minus its NUL. */
    const val MAX_MESSAGE_BYTES = 191

    /** Images one message may carry, matching AndroidAgent.kMaxImages. */
    const val MAX_IMAGES = 4

    /** Encoded image ceiling, matching AndroidAgent.kMaxImageBytes (base64). */
    const val MAX_IMAGE_BYTES = 3700 * 1024

    /** The text the core receives, with an image tag when any are attached. */
    fun composeText(draft: String, imageCount: Int): String {
        val text = draft.trim()
        if (imageCount <= 0) return text
        val tag = if (imageCount == 1) "[图片]" else "[图片×$imageCount]"
        return if (text.isEmpty()) tag else "$tag $text"
    }

    /** UTF-8 length after trimming, which is what the core stores. */
    fun byteCount(text: String): Int = text.trim().toByteArray(Charsets.UTF_8).size

    fun byteCount(draft: String, imageCount: Int): Int =
        byteCount(composeText(draft, imageCount))

    fun tooLong(draft: String, imageCount: Int): Boolean =
        byteCount(draft, imageCount) > MAX_MESSAGE_BYTES

    /**
     * Cuts text to at most [maxBytes] UTF-8 bytes without splitting a
     * character, so a truncated voice transcript is still valid.
     */
    fun truncateUtf8(text: String, maxBytes: Int): String {
        val bytes = text.toByteArray(Charsets.UTF_8)
        if (bytes.size <= maxBytes) return text
        var cut = maxBytes.coerceIn(0, bytes.size)
        // Back off while the next byte is a continuation (10xxxxxx), so the
        // cut lands on a character boundary.
        while (cut > 0 && cut < bytes.size && (bytes[cut].toInt() and 0xC0) == 0x80) {
            cut--
        }
        return String(bytes, 0, cut, Charsets.UTF_8)
    }

    /**
     * The event a voice message sends: "[语音] " plus its transcript, cut to the
     * byte budget. The prefix is reserved first, so truncation never eats it
     * and the model always knows the turn was spoken.
     */
    fun voiceText(transcript: String): String {
        val prefix = "[语音] "
        val prefixBytes = prefix.toByteArray(Charsets.UTF_8).size
        val room = (MAX_MESSAGE_BYTES - prefixBytes).coerceAtLeast(0)
        return prefix + truncateUtf8(transcript, room)
    }

    /** Why a draft cannot be sent, or null when it can. */
    fun rejection(draft: String, imageCount: Int): String? = when {
        imageCount > MAX_IMAGES -> "最多 $MAX_IMAGES 张图片"
        byteCount(draft, imageCount) == 0 -> null
        tooLong(draft, imageCount) ->
            "消息过长（${byteCount(draft, imageCount)}/$MAX_MESSAGE_BYTES 字节）"
        else -> null
    }
}
