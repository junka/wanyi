package com.wanyi.agent

import android.content.ComponentName
import android.content.Context
import android.provider.Settings
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import org.json.JSONArray
import org.json.JSONObject

/** How a phone notification shows on the glasses (docs/phone-notify.md). */
enum class NotifyLevel(val id: String, val label: String) {
    OFF("off", "关闭"),
    QUIET("quiet", "只计数"),
    SHOW("show", "显示"),
    ALERT("alert", "显示并振动"),
    RING("ring", "来电式提醒");

    companion object {
        fun of(id: String?): NotifyLevel? = entries.firstOrNull { it.id == id }
    }
}

/**
 * The filter rules the glasses apply to phone notifications. Same JSON as
 * platform/link/notify_filter.hpp (write_notify_rules / read_notify_rules)
 * and ios/App/NotifySettings.swift's NotifyRules.
 */
data class NotifyRules(
    val enabled: Boolean = true,
    val categories: Map<String, NotifyLevel> = DEFAULT_CATEGORIES,
    val apps: Map<String, NotifyLevel> = emptyMap(),
    val important: List<String> = listOf("紧急", "验证码", "取件码"),
    val ignore: List<String> = listOf("退订", "【广告】"),
    val quietEnabled: Boolean = false,
    val quietFrom: String = "23:00",
    val quietTo: String = "07:00",
    val quietCalls: Boolean = true,
    val burstMax: Int = 3,
    val burstWindowSeconds: Int = 60,
    val imCalls: Boolean = true,
    val onlyWhenWorn: Boolean = true,
) {
    fun json(): String = JSONObject().apply {
        put("enabled", enabled)
        put("categories", JSONObject().apply { categories.toSortedMap().forEach { (k, v) -> put(k, v.id) } })
        put("apps", JSONObject().apply { apps.toSortedMap().forEach { (k, v) -> put(k, v.id) } })
        put("important", JSONArray(important))
        put("ignore", JSONArray(ignore))
        put("quiet", JSONObject().apply {
            put("enabled", quietEnabled); put("from", quietFrom); put("to", quietTo); put("calls", quietCalls)
        })
        put("burst", JSONObject().apply { put("max", burstMax); put("window_s", burstWindowSeconds) })
        put("im_calls", imCalls)
        put("only_when_worn", onlyWhenWorn)
    }.toString()

    companion object {
        /** Notification categories, in the order the settings list them. */
        val CATEGORY_ORDER = listOf(
            "incoming_call" to "来电", "missed_call" to "未接来电", "voicemail" to "语音留言",
            "social" to "消息（短信、微信等）", "schedule" to "日程、提醒、闹钟", "email" to "邮件",
            "business_finance" to "金融、支付", "health_fitness" to "健康运动", "location" to "位置",
            "news" to "新闻", "entertainment" to "娱乐", "other" to "其他",
        )
        val DEFAULT_CATEGORIES = mapOf(
            "other" to NotifyLevel.SHOW, "incoming_call" to NotifyLevel.RING, "missed_call" to NotifyLevel.SHOW,
            "voicemail" to NotifyLevel.SHOW, "social" to NotifyLevel.SHOW, "schedule" to NotifyLevel.ALERT,
            "email" to NotifyLevel.QUIET, "news" to NotifyLevel.OFF, "health_fitness" to NotifyLevel.QUIET,
            "business_finance" to NotifyLevel.SHOW, "location" to NotifyLevel.QUIET,
            "entertainment" to NotifyLevel.OFF,
        )

        fun parse(text: String): NotifyRules? = try {
            val o = JSONObject(text)
            val quiet = o.optJSONObject("quiet") ?: JSONObject()
            val burst = o.optJSONObject("burst") ?: JSONObject()
            val d = NotifyRules()
            NotifyRules(
                enabled = o.optBoolean("enabled", d.enabled),
                categories = levels(o.optJSONObject("categories")) ?: d.categories,
                apps = levels(o.optJSONObject("apps")) ?: emptyMap(),
                important = strings(o.optJSONArray("important")) ?: d.important,
                ignore = strings(o.optJSONArray("ignore")) ?: d.ignore,
                quietEnabled = quiet.optBoolean("enabled", d.quietEnabled),
                quietFrom = quiet.optString("from", d.quietFrom),
                quietTo = quiet.optString("to", d.quietTo),
                quietCalls = quiet.optBoolean("calls", d.quietCalls),
                burstMax = burst.optInt("max", d.burstMax),
                burstWindowSeconds = burst.optInt("window_s", d.burstWindowSeconds),
                imCalls = o.optBoolean("im_calls", d.imCalls),
                onlyWhenWorn = o.optBoolean("only_when_worn", d.onlyWhenWorn),
            )
        } catch (_: Exception) {
            null
        }

        private fun levels(o: JSONObject?): Map<String, NotifyLevel>? = o?.let {
            it.keys().asSequence().mapNotNull { k -> NotifyLevel.of(it.optString(k))?.let { v -> k to v } }.toMap()
        }

        private fun strings(a: JSONArray?): List<String>? = a?.let { (0 until it.length()).map(it::optString) }
    }
}

/** One app's counts, as the glasses reported them. */
data class NotifyAppStat(val id: String, val name: String, val count: Int, val shown: Int, val filtered: Int) {
    val label: String get() = name.ifEmpty { id }
}

/**
 * The rules (saved on the phone, sent to the glasses on every connect and
 * change) and the latest per-app counts from the glasses.
 */
class NotifyStore(private val context: Context, private val send: (String) -> Unit) {
    private val prefs = context.getSharedPreferences("wanyi_notify", Context.MODE_PRIVATE)

    var rules by mutableStateOf(prefs.getString(RULES, null)?.let(NotifyRules::parse) ?: NotifyRules())
        private set
    var stats by mutableStateOf(prefs.getString(STATS, null)?.let(::parseStats) ?: emptyList())
        private set

    fun update(change: (NotifyRules) -> NotifyRules) {
        val next = change(rules)
        if (next == rules) return
        rules = next
        prefs.edit().putString(RULES, next.json()).apply()
        sendRules()
    }

    fun sendRules() = send(rules.json())

    fun level(app: String): NotifyLevel? = rules.apps[app]

    fun setLevel(level: NotifyLevel?, app: String) = update {
        it.copy(apps = if (level == null) it.apps - app else it.apps + (app to level))
    }

    /**
     * The glasses' counts since they started; apps they no longer report keep
     * their last numbers, so a restart of the glasses keeps the list.
     */
    fun merge(statsJson: String) {
        val rows = parseStats(statsJson) ?: return
        val byId = stats.associateBy { it.id }.toMutableMap()
        rows.forEach { byId[it.id] = it }
        stats = byId.values.sortedByDescending { it.count }
        prefs.edit().putString(STATS, JSONArray(stats.map {
            JSONObject().put("id", it.id).put("name", it.name).put("count", it.count)
                .put("shown", it.shown).put("filtered", it.filtered)
        }).toString()).apply()
    }

    /** The user turned on notification access for NotificationSource. */
    fun listenerEnabled(): Boolean {
        val flat = Settings.Secure.getString(context.contentResolver, "enabled_notification_listeners").orEmpty()
        val me = ComponentName(context, NotificationSource::class.java)
        return flat.split(':').any { ComponentName.unflattenFromString(it) == me }
    }

    private fun parseStats(text: String): List<NotifyAppStat>? = try {
        val a = JSONArray(text)
        (0 until a.length()).map {
            val o = a.getJSONObject(it)
            NotifyAppStat(o.optString("id"), o.optString("name"), o.optInt("count"), o.optInt("shown"),
                o.optInt("filtered"))
        }
    } catch (_: Exception) {
        null
    }

    private companion object {
        const val RULES = "rules"
        const val STATS = "stats"
    }
}
