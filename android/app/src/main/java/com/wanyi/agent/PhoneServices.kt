package com.wanyi.agent

import android.content.Context
import androidx.lifecycle.ViewModel
import com.wanyi.agent.nav.NavGuidance
import com.wanyi.agent.nav.NavigationWatch
import com.wanyi.agent.voice.VoiceFiles
import com.wanyi.agent.voice.VoiceHub
import com.wanyi.agent.voice.VoicePlayer
import com.wanyi.agent.voice.VoiceRecorder

/**
 * The phone-side services around the agent: voice (microphone coordination,
 * playback, hold-to-talk), notification rules, runs and glasses discovery.
 * A ViewModel so a configuration change does not cut a recording or a run.
 * Wires itself into [session]'s hooks.
 */
class PhoneServices(
    context: Context,
    private val session: AgentSession,
    private val settings: AppSettings,
) : ViewModel() {
    private val app = context.applicationContext

    val hub = VoiceHub(app)
    val player = VoicePlayer()
    val recorder = VoiceRecorder(app, hub)
    val notify = NotifyStore(app) { json -> session.sendNotifyRules(json) }
    val workout = WorkoutStore(app, session)
    val discovery = GlassesDiscovery(app) { host, port -> session.setGlassesTarget(host, port) }
    /** A map app's spoken turns, as the glasses' turn card. */
    val nav = NavGuidance(app) { g, source, active ->
        session.sendNavGuide(g.turn, g.meters, g.street, "", g.remainMeters, g.remainSeconds, source, active)
    }

    init {
        session.onClearVoice = { player.stop(); VoiceFiles.removeAll(app) }
        session.onGlassesConnected = { notify.sendRules() }
        session.onNotifyStats = { notify.merge(it) }
        session.onWorkoutCommand = { workout.handle(it) }
        // The map app stopped guiding: clear the glasses' turn card.
        NavigationWatch.onChange = { pkg -> if (pkg == null) nav.end() }
        NotificationSource.observer = { sbn, posted ->
            if (posted) NavigationWatch.posted(sbn) else NavigationWatch.removed(sbn)
        }
        NotificationSource.rescan()
        applySettings()
    }

    /** After settings changed or the agent restarted: wake word and discovery. */
    fun applySettings() {
        hub.configure(settings.wakeWordEnabled, settings.wakePhrase) {
            session.sendSensor(AgentEngine.Sensor.WAKE_WORD, settings.wakePhrase)
        }
        if (settings.linkEnabled && settings.linkHost.isBlank()) {
            discovery.start()
            discovery.replay()
        } else {
            discovery.stop()
        }
    }

    fun setForeground(value: Boolean) = hub.setForeground(value)

    override fun onCleared() {
        player.stop()
        hub.wake.stop()
        discovery.stop()
        workout.release()
        NavigationWatch.onChange = null
        super.onCleared()
    }
}
