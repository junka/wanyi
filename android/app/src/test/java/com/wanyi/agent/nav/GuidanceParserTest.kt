package com.wanyi.agent.nav

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/** Transcripts as the recognizer writes them: Chinese numerals, no punctuation. */
class GuidanceParserTest {
    @Test
    fun numbers() {
        assertEquals(200.0, GuidanceParser.number("二百"), 0.0)
        assertEquals(250.0, GuidanceParser.number("两百五十"), 0.0)
        assertEquals(2500.0, GuidanceParser.number("两千五百"), 0.0)
        assertEquals(15.0, GuidanceParser.number("十五"), 0.0)
        assertEquals(3.2, GuidanceParser.number("三点二"), 1e-9)
        assertEquals(1.5, GuidanceParser.number("1.5"), 1e-9)
        assertEquals(10000.0, GuidanceParser.number("一万"), 0.0)
    }

    @Test
    fun turnWithDistanceAndStreet() {
        val g = GuidanceParser.parse("前方二百米右转进入河南中路")
        assertEquals("right", g.turn)
        assertEquals(200, g.meters)
        assertEquals("河南中路", g.street)
    }

    @Test
    fun digitsAndPunctuation() {
        val g = GuidanceParser.parse("前方 150 米，左转，进入人民大道。")
        assertEquals("left", g.turn)
        assertEquals(150, g.meters)
        assertEquals("人民大道", g.street)
    }

    @Test
    fun slightTurnsWinOverPlainOnes() {
        assertEquals("slight_right", GuidanceParser.parse("向右前方行驶").turn)
        assertEquals("slight_left", GuidanceParser.parse("前方三百米靠左").turn)
    }

    @Test
    fun uTurnAndCloseTurn() {
        assertEquals("u_turn", GuidanceParser.parse("前方掉头").turn)
        val g = GuidanceParser.parse("前方路口右转")
        assertEquals("right", g.turn)
        assertEquals(0, g.meters)
    }

    @Test
    fun kilometers() {
        val g = GuidanceParser.parse("沿当前道路继续骑行一点五公里")
        assertEquals("straight", g.turn)
        assertEquals(1500, g.meters)
    }

    @Test
    fun startAnnouncesTheTotal() {
        val g = GuidanceParser.parse("开始导航全程约三点二公里大约需要十五分钟")
        assertEquals(3200, g.remainMeters)
        assertEquals(900, g.remainSeconds)
        assertEquals(-1, g.meters)
    }

    @Test
    fun hoursAndMinutes() {
        assertEquals(3600 + 20 * 60, GuidanceParser.parse("全程约二十公里需要一小时二十分钟").remainSeconds)
    }

    @Test
    fun arrival() {
        val g = GuidanceParser.parse("已到达目的地附近本次导航结束")
        assertEquals("arrive", g.turn)
        assertTrue(g.ended)
    }

    @Test
    fun noGuidance() {
        assertTrue(GuidanceParser.parse("请注意安全").isEmpty)
        assertTrue(GuidanceParser.parse("").isEmpty)
    }
}
