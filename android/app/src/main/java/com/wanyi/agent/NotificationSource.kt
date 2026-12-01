package com.wanyi.agent

import android.service.notification.NotificationListenerService
import android.service.notification.StatusBarNotification

/**
 * Reads the phone's notifications and hands them to the agent, which pushes
 * them to the glasses over the Wi-Fi link (docs/phone-notify.md). This is what
 * Android can do and iOS cannot: no ANCS accessory bond, no Bluetooth.
 *
 * <p>The app wires the engine in through {@link #connect}; with no engine
 * (or no link) the service simply does nothing. The mapping into a
 * {@link PhoneNoticeDraft} is deliberately thin: category names, silence and
 * importance are all the C++ side needs, and it does the ANCS mapping and the
 * stable-uid bookkeeping.
 *
 * <p>Enable path: Settings › Apps › Special access › Notification access.
 * The manifest declares the service with the BIND_NOTIFICATION_LISTENER_SERVICE
 * permission; the user's toggle is the actual grant, and without it none of
 * the callbacks below fire.
 */
class NotificationSource : NotificationListenerService() {

    companion object {
        @Volatile
        private var engine: AgentEngine? = null

        /**
         * Every posted (true) or removed (false) notification, for watchers
         * such as the map apps' navigation state. Set by the app.
         */
        @Volatile
        var observer: ((StatusBarNotification, Boolean) -> Unit)? = null

        @Volatile
        private var bound: NotificationSource? = null

        /** Replays the current notifications to [observer] (set after the listener connected). */
        fun rescan() {
            val service = bound ?: return
            try {
                service.activeNotifications?.forEach { observer?.invoke(it, true) }
            } catch (_: SecurityException) {
            }
        }

        /** Called by the app once the agent exists; null on teardown. */
        fun connect(agent: AgentEngine?) {
            engine = agent
        }
    }

    override fun onListenerConnected() {
        bound = this
        // Guidance that started before the listener was bound.
        rescan()
    }

    override fun onListenerDisconnected() {
        bound = null
    }

    override fun onNotificationPosted(sbn: StatusBarNotification) {
        observer?.invoke(sbn, true)
        val agent = engine ?: return
        val draft = toDraft(sbn)
        // The key is stable per notification and lets a later removal find the
        // same uid; the native side allocates and remembers it.
        agent.postNotice(sbn.key, draft)
    }

    override fun onNotificationRemoved(sbn: StatusBarNotification) {
        observer?.invoke(sbn, false)
        engine?.removeNotice(sbn.key)
    }

    private fun toDraft(sbn: StatusBarNotification): PhoneNoticeDraft {
        val notification = sbn.notification ?: return PhoneNoticeDraft().packageName(sbn.packageName)
        val extras = notification.extras

        val title = extras.getCharSequence("android.title")?.toString().orEmpty()
        val text = extras.getCharSequence("android.text")?.toString().orEmpty()
        val subtext = extras.getCharSequence("android.subText")?.toString().orEmpty()

        // minSdk is 26, so every notification has a channel; its importance is
        // the current signal. Notification.sound/vibrate/priority are
        // deprecated and ignored above 26, so reading them would be wrong.
        // The listener's Ranking carries the posting app's channel and
        // importance (NotificationManager only sees this app's own channels).
        val ranking = NotificationListenerService.Ranking()
        val ranked = currentRanking?.getRanking(sbn.key, ranking) == true
        val channel = if (ranked) ranking.channel else null
        val importance = if (ranked) ranking.importance else android.app.NotificationManager.IMPORTANCE_DEFAULT

        // Silent: a group summary or one-alert-only notification, or a channel
        // that neither sounds nor vibrates.
        val silent = (notification.flags and
            (android.app.Notification.FLAG_ONLY_ALERT_ONCE or
                android.app.Notification.FLAG_GROUP_SUMMARY)) != 0 ||
            (importance <= android.app.NotificationManager.IMPORTANCE_LOW &&
                channel?.shouldVibrate() != true)

        // High importance or above is the closest Android analogue of the ANCS
        // "important" flag; it lets the glasses promote a line to an alert.
        val highImportance = importance >= android.app.NotificationManager.IMPORTANCE_HIGH

        return PhoneNoticeDraft()
            .packageName(sbn.packageName)
            .appName(appLabel(sbn.packageName))
            .title(title)
            .text(text)
            .subtext(subtext)
            .category(notification.category.orEmpty())
            .silent(silent)
            .highImportance(highImportance)
    }

    private fun appLabel(packageName: String): String =
        try {
            val info = packageManager.getApplicationInfo(packageName, 0)
            packageManager.getApplicationLabel(info).toString()
        } catch (_: Exception) {
            ""
        }
}
