// Runs on the JVM without Android: verifies the message rules the core
// enforces. Compiled and run by android/scripts/check_kotlin.sh.
package com.wanyi.agent

/** A tiny assertion harness, so this needs no JUnit and no Android. */
object ComposerCheck {
    private var failures = 0

    private fun check(condition: Boolean, message: String) {
        if (!condition) {
            System.err.println("FAIL: $message")
            failures++
        }
    }

    @JvmStatic
    fun main(args: Array<String>) {
        // Trimming and the image tag.
        check(Composer.composeText("  hi  ", 0) == "hi", "plain text is trimmed")
        check(Composer.composeText("hi", 1) == "[图片] hi", "one image is tagged")
        check(Composer.composeText("", 2) == "[图片×2]", "an empty draft becomes just the tag")
        check(Composer.composeText("  ", 3) == "[图片×3]", "whitespace-only becomes the tag")

        // Byte counting is UTF-8, not characters.
        check(Composer.byteCount("abc") == 3, "ASCII is one byte per character")
        check(Composer.byteCount("你好") == 6, "each Chinese character is three bytes")
        check(Composer.byteCount("  hi  ") == 2, "counts after trimming")

        // The core's Text holds 191 bytes.
        check(!Composer.tooLong("a".repeat(191), 0), "191 bytes fits")
        check(Composer.tooLong("a".repeat(192), 0), "192 bytes does not")
        check(Composer.byteCount(Composer.composeText("x".repeat(183), 1)) >
                0, "tag plus 183 bytes is counted, not guessed")
        check(Composer.tooLong("x".repeat(186), 1),
            "the image tag counts toward the byte budget")

        // Truncation lands on a character boundary.
        val text = "你".repeat(100)  // 300 bytes
        val cut = Composer.truncateUtf8(text, 191)
        check(cut.toByteArray(Charsets.UTF_8).size <= 191, "the cut fits the budget")
        check(cut.toByteArray(Charsets.UTF_8).size % 3 == 0, "the cut is whole characters")
        check(!cut.contains('�'), "the cut does not split a character")
        check(Composer.truncateUtf8("abc", 10) == "abc", "short text is unchanged")
        check(Composer.truncateUtf8("abc", 0) == "", "a zero budget yields empty")

        // A voice message carries its transcript, cut like any other text.
        check(Composer.voiceText("你好") == "[语音] 你好", "voice text is prefixed")
        val longVoice = Composer.voiceText("说".repeat(200))
        check(longVoice.toByteArray(Charsets.UTF_8).size <= Composer.MAX_MESSAGE_BYTES,
            "a long transcript is cut to the budget")
        check(longVoice.startsWith("[语音] "), "the prefix survives truncation")

        // Rejections.
        check(Composer.rejection("", 0) == null, "an empty draft is not a rejection")
        check(Composer.rejection("hi", 0) == null, "ordinary text is accepted")
        check(Composer.rejection("a".repeat(200), 0)?.contains("过长") == true,
            "an over-long draft is rejected with a reason")
        check(Composer.rejection("hi", Composer.MAX_IMAGES + 1)?.contains("最多") == true,
            "too many images are rejected")

        if (failures != 0) {
            System.err.println("$failures composer check(s) failed")
            kotlin.system.exitProcess(1)
        }
        println("composer checks passed")
    }
}
