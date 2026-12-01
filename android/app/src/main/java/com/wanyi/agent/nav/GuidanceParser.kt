package com.wanyi.agent.nav

/**
 * What a map app's spoken guidance said, in the glasses' nav_guide terms
 * (platform/link/nav_link.hpp): the next turn, the distance to it, the street,
 * and the remaining distance / time when announced.
 */
data class Guidance(
    /** straight, left, right, slight_left, slight_right, u_turn, arrive; empty if not said. */
    val turn: String = "",
    /** Meters to the turn, -1 unknown. */
    val meters: Int = -1,
    val street: String = "",
    val remainMeters: Int = -1,
    val remainSeconds: Int = -1,
    /** The prompt ended the navigation ("本次导航结束"). */
    val ended: Boolean = false,
) {
    val isEmpty: Boolean
        get() = turn.isEmpty() && meters < 0 && street.isEmpty() && remainMeters < 0 && remainSeconds < 0 && !ended
}

/**
 * Turns a transcript of a map app's voice prompt into [Guidance]. The
 * recognizer writes numbers in Chinese characters and no punctuation, e.g.
 * "前方二百米右转进入河南中路" or "全程约三点二公里大约需要十五分钟", so this works
 * on keywords rather than sentence structure. Prompts that carry no guidance
 * (speed warnings, "请注意安全") return an empty result.
 *
 * Pure Kotlin, unit-tested in GuidanceParserTest.
 */
object GuidanceParser {
    private const val NUMBER = "[0-9零〇一二两三四五六七八九十百千万点.]+"

    // Longest phrases first: "右前方" must win over "右".
    private val TURNS = listOf(
        "掉头" to "u_turn", "调头" to "u_turn",
        "左前方" to "slight_left", "右前方" to "slight_right",
        "靠左" to "slight_left", "靠右" to "slight_right",
        "左后方" to "left", "右后方" to "right",
        "左转" to "left", "右转" to "right", "向左" to "left", "向右" to "right",
        "直行" to "straight", "继续" to "straight", "沿当前道路" to "straight", "沿着" to "straight",
    )

    private val ARRIVE = listOf("到达目的地", "到达终点", "已到达", "目的地附近", "目的地就在")
    private val ENDED = listOf("导航结束", "结束导航", "本次导航")

    private val distanceBefore = Regex("($NUMBER)(公里|千米|米)(后|处|左右)?")
    private val remainDistance = Regex("(全程|剩余|还有|距离目的地)(约|大约|还有)?($NUMBER)(公里|千米|米)")
    private val remainTime = Regex("(需要|需|用时|剩余时间|大约)(约|大约)?($NUMBER)(小时|分钟|分)(($NUMBER)(分钟|分))?")
    private val street = Regex("(进入|驶入|上|沿|走)([\\u4e00-\\u9fa5A-Za-z0-9]{2,16}?(路|街|道|大道|巷|桥|隧道|公路|高架|辅路|胡同|广场|环线|段))")

    fun parse(transcript: String): Guidance {
        val text = transcript.replace(Regex("[\\s，。、,.!！?？]"), "")
        if (text.isEmpty()) return Guidance()

        val ended = ENDED.any { text.contains(it) }
        val arrive = ARRIVE.any { text.contains(it) }

        var remainMeters = -1
        var remainSeconds = -1
        remainDistance.find(text)?.let { m ->
            remainMeters = meters(m.groupValues[3], m.groupValues[4])
        }
        remainTime.find(text)?.let { m ->
            val first = number(m.groupValues[3])
            val unit = m.groupValues[4]
            var seconds = if (unit == "小时") first * 3600 else first * 60
            if (unit == "小时" && m.groupValues[6].isNotEmpty()) seconds += number(m.groupValues[6]) * 60
            if (seconds > 0) remainSeconds = seconds.toInt()
        }

        // The distance to the turn: the first "N米/公里" that is not the total.
        val total = remainDistance.find(text)?.range
        val before = distanceBefore.findAll(text).firstOrNull { total == null || it.range.first !in total }
        val turnMeters = before?.let { meters(it.groupValues[1], it.groupValues[2]) } ?: -1

        val turn = when {
            arrive -> "arrive"
            else -> TURNS.firstOrNull { text.contains(it.first) }?.second.orEmpty()
        }
        // "前方路口右转" names the turn without a distance: it is close.
        val metersOut = if (turnMeters < 0 && turn.isNotEmpty() && turn != "straight" &&
            (text.contains("前方路口") || text.contains("马上") || text.contains("即将"))) 0 else turnMeters

        val road = street.find(text)?.groupValues?.get(2).orEmpty()

        return Guidance(
            turn = turn,
            meters = if (turn.isEmpty() && remainMeters >= 0 && turnMeters == remainMeters) -1 else metersOut,
            street = road,
            remainMeters = remainMeters,
            remainSeconds = remainSeconds,
            ended = ended,
        )
    }

    private fun meters(value: String, unit: String): Int {
        val n = number(value)
        return if (unit == "米") n.toInt() else (n * 1000).toInt()
    }

    /** "二百", "两千五百", "三点二", "1.5", "十五" → numbers. */
    fun number(text: String): Double {
        text.toDoubleOrNull()?.let { return it }
        val point = text.indexOfAny(charArrayOf('点', '.'))
        if (point >= 0) {
            val whole = integer(text.substring(0, point))
            val fraction = text.substring(point + 1).map { digit(it) }.filter { it >= 0 }.joinToString("")
            return "$whole.${fraction.ifEmpty { "0" }}".toDouble()
        }
        return integer(text).toDouble()
    }

    private fun integer(text: String): Long {
        if (text.isEmpty()) return 0
        text.toLongOrNull()?.let { return it }
        var total = 0L
        var section = 0L
        var current = 0L
        for (c in text) {
            val d = digit(c)
            when {
                d >= 0 -> current = d.toLong()
                c == '十' -> { section += (if (current == 0L) 1 else current) * 10; current = 0 }
                c == '百' -> { section += current * 100; current = 0 }
                c == '千' -> { section += current * 1000; current = 0 }
                c == '万' -> { total += (section + current) * 10000; section = 0; current = 0 }
            }
        }
        return total + section + current
    }

    private fun digit(c: Char): Int = when (c) {
        '零', '〇' -> 0
        '一' -> 1
        '二', '两' -> 2
        '三' -> 3
        '四' -> 4
        '五' -> 5
        '六' -> 6
        '七' -> 7
        '八' -> 8
        '九' -> 9
        in '0'..'9' -> c - '0'
        else -> -1
    }
}
