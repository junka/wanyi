// Compiled by android/scripts/check_kotlin.sh (no Compose in this file).
package com.wanyi.agent

import android.content.Context
import android.content.SharedPreferences

/**
 * A model provider the settings offer. Every one except Claude speaks the
 * OpenAI-compatible Chat Completions API; base URLs include the version path.
 * Mirrors ios/App/AgentSettings.swift's ProviderPreset.
 */
data class ProviderPreset(
    val id: String,
    val name: String,
    val useOpenAiApi: Boolean,
    val baseUrl: String,
    val model: String,
    val routerModel: String,
    val vision: Boolean,
    val requiresKey: Boolean,
    val keyHint: String,
    val note: String,
) {
    companion object {
        val all: List<ProviderPreset> = listOf(
            ProviderPreset(
                id = "claude", name = "Claude", useOpenAiApi = false,
                baseUrl = "https://api.anthropic.com", model = "claude-opus-5-5",
                routerModel = "claude-haiku-5-5", vision = true, requiresKey = true,
                keyHint = "sk-ant-…", note = "Anthropic 官方 API。",
            ),
            ProviderPreset(
                id = "openai", name = "OpenAI", useOpenAiApi = true,
                baseUrl = "https://api.openai.com/v1", model = "gpt-5-mini",
                routerModel = "gpt-5-nano", vision = true, requiresKey = true,
                keyHint = "sk-…", note = "OpenAI Chat Completions。",
            ),
            ProviderPreset(
                id = "deepseek", name = "DeepSeek", useOpenAiApi = true,
                baseUrl = "https://api.deepseek.com/v1", model = "deepseek-chat",
                routerModel = "deepseek-chat", vision = false, requiresKey = true,
                keyHint = "sk-…", note = "DeepSeek 开放平台。",
            ),
            ProviderPreset(
                id = "qwen", name = "通义千问", useOpenAiApi = true,
                baseUrl = "https://dashscope.aliyuncs.com/compatible-mode/v1",
                model = "qwen-plus", routerModel = "qwen-plus", vision = false,
                requiresKey = true, keyHint = "sk-…",
                note = "阿里云百炼（DashScope 兼容模式）。识图可改用 qwen-vl-plus 并打开“支持图片”。",
            ),
            ProviderPreset(
                id = "kimi", name = "Kimi", useOpenAiApi = true,
                baseUrl = "https://api.moonshot.cn/v1", model = "moonshot-v1-8k",
                routerModel = "moonshot-v1-8k", vision = false, requiresKey = true,
                keyHint = "sk-…", note = "Moonshot AI 开放平台。",
            ),
            ProviderPreset(
                id = "glm", name = "智谱 GLM", useOpenAiApi = true,
                baseUrl = "https://open.bigmodel.cn/api/paas/v4", model = "glm-4-flash",
                routerModel = "glm-4-flash", vision = false, requiresKey = true,
                keyHint = "API Key", note = "智谱开放平台。",
            ),
            ProviderPreset(
                id = "custom", name = "自定义", useOpenAiApi = true, baseUrl = "",
                model = "", routerModel = "", vision = false, requiresKey = false,
                keyHint = "可留空",
                note = "任意 OpenAI 兼容服务，例如局域网内的 Ollama：http://192.168.1.10:11434/v1。",
            ),
            ProviderPreset(
                id = "stub", name = "离线 Stub", useOpenAiApi = false, baseUrl = "",
                model = "", routerModel = "", vision = false, requiresKey = false,
                keyHint = "", note = "不调用模型，输入 “tool:文字” 可测试工具调用。",
            ),
        )

        fun find(id: String): ProviderPreset = all.firstOrNull { it.id == id } ?: all.last()
    }
}

/** What the user set for one provider; defaults come from its preset. */
data class ProviderProfile(
    val apiKey: String = "",
    val model: String = "",
    val routerModel: String = "",
    val baseUrl: String = "",
    val vision: Boolean = false,
)

/**
 * User settings. Mirrors ios/App/AgentSettings.swift: the provider choice, one
 * profile per provider, and the glasses link.
 *
 * <p>The API keys are stored in SharedPreferences here for the skeleton. A
 * release build must move them to EncryptedSharedPreferences (the Android
 * Keychain equivalent) — noted in android/README.md rather than silently
 * shipping plaintext keys.
 */
class AppSettings(context: Context) {
    private val prefs: SharedPreferences =
        context.getSharedPreferences("wanyi_settings", Context.MODE_PRIVATE)

    var providerId: String
        get() = prefs.getString(KEY_PROVIDER, "stub") ?: "stub"
        set(value) = prefs.edit().putString(KEY_PROVIDER, value).apply()

    var linkEnabled: Boolean
        get() = prefs.getBoolean(KEY_LINK_ENABLED, false)
        set(value) = prefs.edit().putBoolean(KEY_LINK_ENABLED, value).apply()

    var linkHost: String
        get() = prefs.getString(KEY_LINK_HOST, "") ?: ""
        set(value) = prefs.edit().putString(KEY_LINK_HOST, value).apply()

    var linkPort: Int
        get() = prefs.getInt(KEY_LINK_PORT, 47100)
        set(value) = prefs.edit().putInt(KEY_LINK_PORT, value).apply()

    var confirmClipboard: Boolean
        get() = prefs.getBoolean(KEY_CONFIRM_CLIPBOARD, true)
        set(value) = prefs.edit().putBoolean(KEY_CONFIRM_CLIPBOARD, value).apply()

    var memoryTools: Boolean
        get() = prefs.getBoolean(KEY_MEMORY_TOOLS, true)
        set(value) = prefs.edit().putBoolean(KEY_MEMORY_TOOLS, value).apply()

    var showTrace: Boolean
        get() = prefs.getBoolean(KEY_SHOW_TRACE, false)
        set(value) = prefs.edit().putBoolean(KEY_SHOW_TRACE, value).apply()

    // Sensors: the shake trigger and the local rules that answer sensor
    // events. Applied to the running agent at once, without a restart.
    /** The composer shows hold-to-talk instead of the text box. */
    var composerVoiceMode: Boolean
        get() = prefs.getBoolean("composerVoiceMode", false)
        set(value) = prefs.edit().putBoolean("composerVoiceMode", value).apply()

    /** Listen for the wake phrase while the app is in front. */
    var wakeWordEnabled: Boolean
        get() = prefs.getBoolean("wakeWordEnabled", false)
        set(value) = prefs.edit().putBoolean("wakeWordEnabled", value).apply()

    var wakePhrase: String
        get() = prefs.getString("wakePhrase", "你好万一") ?: "你好万一"
        set(value) = prefs.edit().putString("wakePhrase", value).apply()

    var wakeReply: String
        get() = prefs.getString("wakeReply", "我在，请说") ?: "我在，请说"
        set(value) = prefs.edit().putString("wakeReply", value).apply()

    var shakeEnabled: Boolean
        get() = prefs.getBoolean("shakeEnabled", true)
        set(value) = prefs.edit().putBoolean("shakeEnabled", value).apply()

    var gestureReply: String
        get() = prefs.getString("gestureReply", "收到手势") ?: "收到手势"
        set(value) = prefs.edit().putString("gestureReply", value).apply()

    /** Empty alerts on every reading. */
    var thresholdLimit: String
        get() = prefs.getString("thresholdLimit", "") ?: ""
        set(value) = prefs.edit().putString("thresholdLimit", value).apply()

    var alertAbove: Boolean
        get() = prefs.getBoolean("alertAbove", true)
        set(value) = prefs.edit().putBoolean("alertAbove", value).apply()

    fun sensorRules(): SensorRules = SensorRules()
        .wakeReply(wakeReply)
        .gestureReply(gestureReply)
        .thresholdLimit(parseNumber(thresholdLimit) ?: Double.NaN)
        .alertAbove(alertAbove)

    fun profile(providerId: String): ProviderProfile {
        val preset = ProviderPreset.find(providerId)
        val prefix = "profile.$providerId."
        return ProviderProfile(
            apiKey = prefs.getString(prefix + "key", "") ?: "",
            model = prefs.getString(prefix + "model", preset.model) ?: preset.model,
            routerModel = prefs.getString(prefix + "router", preset.routerModel)
                ?: preset.routerModel,
            baseUrl = prefs.getString(prefix + "base", preset.baseUrl) ?: preset.baseUrl,
            vision = prefs.getBoolean(prefix + "vision", preset.vision),
        )
    }

    fun saveProfile(providerId: String, profile: ProviderProfile) {
        val prefix = "profile.$providerId."
        prefs.edit()
            .putString(prefix + "key", profile.apiKey)
            .putString(prefix + "model", profile.model)
            .putString(prefix + "router", profile.routerModel)
            .putString(prefix + "base", profile.baseUrl)
            .putBoolean(prefix + "vision", profile.vision)
            .apply()
    }

    /** Builds the configuration handed to the native agent. */
    fun configuration(context: Context): Configuration {
        val preset = ProviderPreset.find(providerId)
        val profile = profile(providerId)
        return Configuration()
            .providerName(preset.name)
            .apiKey(profile.apiKey)
            .requiresApiKey(preset.requiresKey)
            .model(profile.model)
            .baseUrl(profile.baseUrl)
            .routerModel(profile.routerModel)
            .supportsVision(profile.vision)
            .useOpenAiApi(preset.useOpenAiApi)
            .deviceName(android.os.Build.MODEL)
            .deviceId("android-" + androidId(context))
            .databasePath(context.filesDir.resolve("agent.db").absolutePath)
            .confirmClipboard(confirmClipboard)
            .memoryTools(memoryTools)
            .linkEnabled(linkEnabled)
            .linkHost(linkHost)
            .linkPort(linkPort)
            // Pairing keys survive restarts, as on iOS (glasses-pairings).
            .linkStatePath(context.filesDir.resolve("glasses-pairings").absolutePath)
    }

    private fun androidId(context: Context): String =
        android.provider.Settings.Secure.getString(
            context.contentResolver, android.provider.Settings.Secure.ANDROID_ID,
        ).orEmpty().ifEmpty { "unknown" }

    companion object {
        /** A decimal reading or limit; accepts a comma as the decimal mark. */
        fun parseNumber(text: String): Double? =
            text.trim().replace(',', '.').toDoubleOrNull()?.takeIf { it.isFinite() }

        private const val KEY_PROVIDER = "providerId"
        private const val KEY_LINK_ENABLED = "linkEnabled"
        private const val KEY_LINK_HOST = "linkHost"
        private const val KEY_LINK_PORT = "linkPort"
        private const val KEY_CONFIRM_CLIPBOARD = "confirmClipboard"
        private const val KEY_MEMORY_TOOLS = "memoryTools"
        private const val KEY_SHOW_TRACE = "showTrace"
    }
}
