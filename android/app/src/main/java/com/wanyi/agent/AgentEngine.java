package com.wanyi.agent;

import java.util.ArrayList;
import java.util.List;

/**
 * The agent's public face for the app. Owns one native agent, mirrors its
 * lifecycle, and turns the JNI callbacks into a plain {@link Listener}.
 *
 * <p>Threading: every public method may be called from any thread. Native
 * callbacks arrive on the core thread and this class re-posts them to the
 * {@link #setMainThreadPoster} hook, which the app sets to
 * {@code Handler(Looper.getMainLooper())::post}. Without a poster they run on
 * the core thread, which is fine for tests but not for UI.
 *
 * <p>The native side owns a heap handle; {@link #close()} releases it. Not
 * closing leaks the core thread and the listener's global reference, so an
 * app should close this in its ViewModel's {@code onCleared}.
 */
public final class AgentEngine implements AutoCloseable {

    public enum State { IDLE, ROUTING, COMPRESSING, INFERRING, NETWORK, RUNNING_TOOL, AWAITING_APPROVAL }

    public enum LinkState { OFF, SEARCHING, CONNECTING, PAIRING_REQUIRED, CONNECTED, RETRYING }

    public enum Route { AUTOMATIC, NEW_TASK, RESUME_TASK }

    public enum Sensor { WAKE_WORD, GESTURE, THRESHOLD }

    /** Why a send was refused; the ordinal matches the native SendError. */
    public enum SendError {
        NONE, NOT_RUNNING, EMPTY_TEXT, TEXT_TOO_LONG, QUEUE_FULL, BAD_IMAGE, TOO_MANY_IMAGES;

        public static SendError fromOrdinal(int value) {
            SendError[] all = values();
            return value >= 0 && value < all.length ? all[value] : NONE;
        }
    }

    /** What the native side reports; implemented by the app's session state. */
    public interface Listener {
        /** @param text the reply; isApprovalRequest marks the pause for a tool. */
        void onResponse(int eventId, long taskId, boolean isError, boolean isApprovalRequest, String text,
                        boolean isRetryNotice);

        void onState(int state);

        /**
         * @param eventId the event this approval belongs to; answer it with
         *                {@link AgentEngine#resolveApprovalForEvent}.
         */
        void onApproval(int eventId, String toolName, String arguments);

        void onTrace(String line);

        void onLink(int state, String peerName, String host, String detail);

        void onGlasses(int kind, String text, boolean isError, int battery, String actionKind);

        void onTasks(int[] taskIds, String[] titles, String[] summaries, boolean[] actives,
                     int[] turnCounts, long[] updatedAt);

        void onErased(boolean ok);
    }

    public interface MainThreadPoster {
        void post(Runnable work);
    }

    private static final int ROUTE_AUTOMATIC = 0;
    private static final int ROUTE_NEW_TASK = 1;
    private static final int ROUTE_RESUME_TASK = 2;

    private long handle;
    private Listener listener;
    private MainThreadPoster poster;
    private Configuration configuration;
    private SensorRules rules;

    private AgentEngine(long handle, Configuration configuration, SensorRules rules) {
        this.handle = handle;
        this.configuration = configuration;
        this.rules = rules;
    }

    /**
     * Builds an agent but does not start it: set the phone providers first
     * (they must exist before the core can serve the glasses), then call
     * {@link #start()}.
     *
     * @return null when the native layer could not read the configuration
     */
    public static AgentEngine create(Configuration configuration, SensorRules rules) {
        Configuration config = configuration == null ? new Configuration() : configuration;
        SensorRules sensorRules = rules == null ? new SensorRules() : rules;
        long handle = NativeAgent.nativeCreate(config, sensorRules);
        if (handle == 0) {
            return null;
        }
        return new AgentEngine(handle, config, sensorRules);
    }

    /**
     * Sets the app's listener. The native layer always calls back into this
     * object, which forwards to the listener through the main-thread poster,
     * so the listener never has to reason about the core thread.
     */
    /** Forwards native callbacks to the app's listener on the poster thread. */
    private final class Forwarder implements Listener {
        private Listener target() {
            return listener;
        }

        private void post(Runnable work) {
            MainThreadPoster sink = poster;
            if (sink != null) {
                sink.post(work);
            } else {
                work.run();
            }
        }

        @Override
        public void onResponse(int eventId, long taskId, boolean isError,
                               boolean isApprovalRequest, String text, boolean isRetryNotice) {
            Listener target = target();
            if (target == null) return;
            post(() -> target.onResponse(eventId, taskId, isError, isApprovalRequest, text,
                isRetryNotice));
        }

        @Override
        public void onState(int state) {
            Listener target = target();
            if (target == null) return;
            post(() -> target.onState(state));
        }

        @Override
        public void onApproval(int eventId, String toolName, String arguments) {
            Listener target = target();
            if (target == null) return;
            post(() -> target.onApproval(eventId, toolName, arguments));
        }

        @Override
        public void onTrace(String line) {
            Listener target = target();
            if (target == null) return;
            post(() -> target.onTrace(line));
        }

        @Override
        public void onLink(int state, String peerName, String host, String detail) {
            Listener target = target();
            if (target == null) return;
            post(() -> target.onLink(state, peerName, host, detail));
        }

        @Override
        public void onGlasses(int kind, String text, boolean isError, int battery,
                              String actionKind) {
            Listener target = target();
            if (target == null) return;
            post(() -> target.onGlasses(kind, text, isError, battery, actionKind));
        }

        @Override
        public void onTasks(int[] taskIds, String[] titles, String[] summaries, boolean[] actives,
                            int[] turnCounts, long[] updatedAt) {
            Listener target = target();
            if (target == null) return;
            post(() -> target.onTasks(taskIds, titles, summaries, actives, turnCounts, updatedAt));
        }

        @Override
        public void onErased(boolean ok) {
            Listener target = target();
            if (target == null) return;
            post(() -> target.onErased(ok));
        }
    }

    /**
     * Sets the app's listener. Native always calls back into {@link Forwarder},
     * which re-posts to the poster, so the listener need not reason about the
     * core thread.
     */
    public void setListener(Listener value) {
        listener = value;
        NativeAgent.nativeSetListener(handle, new Forwarder());
    }

    public void setMainThreadPoster(MainThreadPoster value) {
        poster = value;
    }

    public boolean start() {
        String[] error = new String[1];
        return NativeAgent.nativeStart(handle, error);
    }

    public void stop() {
        NativeAgent.nativeStop(handle);
    }

    @Override
    public void close() {
        if (handle != 0) {
            NativeAgent.nativeDestroy(handle);
            handle = 0;
            listener = null;
        }
    }

    public String backendDescription() { return NativeAgent.nativeBackendDescription(handle); }
    public String routerDescription() { return NativeAgent.nativeRouterDescription(handle); }
    public boolean supportsImages() { return NativeAgent.nativeSupportsImages(handle); }
    public String storageWarning() { return NativeAgent.nativeStorageWarning(handle); }
    public String linkWarning() { return NativeAgent.nativeLinkWarning(handle); }

    /**
     * Queues a user message.
     *
     * @param images encoded images as {mediaType, base64} pairs, or null
     * @param errorOut one-element array receiving the {@link SendError}
     * @return the event id, or 0 on failure
     */
    public long send(String text, List<String[]> images, Route route, int taskId,
                     boolean important, boolean archive, boolean searchArchive,
                     SendError[] errorOut) {
        Object[] payload = images == null ? null : images.toArray();
        int[] code = new int[1];
        long id = NativeAgent.nativeSend(handle, text, payload, routeOrdinal(route), taskId,
                important, archive, searchArchive, code);
        if (errorOut != null && errorOut.length > 0) {
            errorOut[0] = SendError.fromOrdinal(code[0]);
        }
        return id;
    }

    public long sendSensor(Sensor sensor, String value, SendError[] errorOut) {
        int[] code = new int[1];
        long id = NativeAgent.nativeSendSensor(handle, sensor.ordinal(), value, code);
        if (errorOut != null && errorOut.length > 0) {
            errorOut[0] = SendError.fromOrdinal(code[0]);
        }
        return id;
    }

    public void updateSensorRules(SensorRules value) {
        rules = value;
        NativeAgent.nativeUpdateSensorRules(handle, value);
    }

    public void resolveApproval(boolean approved) {
        NativeAgent.nativeResolveApproval(handle, approved);
    }

    /** Answers the approval of one event id (from {@link Listener#onApproval}). */
    public void resolveApprovalForEvent(int eventId, boolean approved) {
        NativeAgent.nativeResolveApprovalForEvent(handle, eventId, approved);
    }

    public void cancelTurn() {
        NativeAgent.nativeCancelTurn(handle);
    }

    public void fetchTasks() {
        NativeAgent.nativeFetchTasks(handle);
    }

    public void eraseTask(int taskId) {
        NativeAgent.nativeEraseTask(handle, taskId);
    }

    // --- glasses ---

    public boolean sendToGlasses(String text) {
        return NativeAgent.nativeSendToGlasses(handle, text);
    }

    public boolean sendSensorToGlasses(Sensor sensor, String value) {
        return NativeAgent.nativeSendSensorToGlasses(handle, sensor.ordinal(), value);
    }

    public boolean sendNotifyRules(String rulesJson) {
        return NativeAgent.nativeSendNotifyRules(handle, rulesJson);
    }

    /**
     * One run or ride frame for the glasses.
     *
     * @param state start 0, run 1, pause 2, end 3
     * @param backdrop data 0, nav 1, map 2
     * @param sport run 0, ride 1 (a ride shows km/h instead of pace)
     */
    public boolean sendWorkout(int state, int seconds, double meters, int pace, int avgPace,
                               int heartRate, int heartRateAge, int maxHeartRate, int backdrop,
                               int sport) {
        return NativeAgent.nativeSendWorkout(handle, state, seconds, meters, pace, avgPace,
                heartRate, heartRateAge, maxHeartRate, backdrop, sport);
    }

    /** A run frame (sport run); see the overload with {@code sport}. */
    public boolean sendWorkout(int state, int seconds, double meters, int pace, int avgPace,
                               int heartRate, int heartRateAge, int maxHeartRate, int backdrop) {
        return sendWorkout(state, seconds, meters, pace, avgPace, heartRate, heartRateAge,
                maxHeartRate, backdrop, 0);
    }

    /**
     * Turn-by-turn from another maps app on the phone, shown as the glasses'
     * turn card (no route map). {@code active=false} ends guidance.
     *
     * @param turn straight, left, right, slight_left, slight_right, u_turn or arrive
     * @param meters to the next turn, -1 unknown
     * @param remainMeters to the destination, -1 unknown
     * @param remainSeconds to the destination, -1 unknown
     * @param source the maps app, e.g. "amap"
     * @return false when the glasses are not connected
     */
    public boolean sendNavGuide(String turn, int meters, String street, String dest,
                                int remainMeters, int remainSeconds, String source,
                                boolean active) {
        return NativeAgent.nativeSendNavGuide(handle, turn, meters, street, dest, remainMeters,
                remainSeconds, source, active);
    }

    /**
     * Pushes a notification the app read itself (NotificationListenerService).
     *
     * @param key the app's stable id for the notification (package/id/tag)
     * @return the uid the glasses were told, or 0 when refused
     */
    public int postNotice(String key, PhoneNoticeDraft draft) {
        return NativeAgent.nativePostNotice(handle, key, draft);
    }

    public boolean removeNotice(String key) {
        return NativeAgent.nativeRemoveNotice(handle, key);
    }

    public void pairGlasses(String code) {
        NativeAgent.nativePairGlasses(handle, code);
    }

    public void forgetGlasses() {
        NativeAgent.nativeForgetGlasses(handle);
    }

    /** An address from NsdManager when no fixed host is configured. */
    public void setGlassesTarget(String host, int port) {
        NativeAgent.nativeSetGlassesTarget(handle, host, port);
    }

    public LinkState linkState() {
        int[] values = NativeAgent.nativeLinkStatus(handle);
        if (values == null || values.length == 0) {
            return LinkState.OFF;
        }
        LinkState[] all = LinkState.values();
        return values[0] >= 0 && values[0] < all.length ? all[values[0]] : LinkState.OFF;
    }

    // --- phone data sources ---

    public void setPhoneSensors(PhoneSensorsProvider provider) {
        NativeAgent.nativeSetPhoneSensors(handle, provider);
    }

    public void setPhoneLookup(PhoneLookupProvider provider) {
        NativeAgent.nativeSetPhoneLookup(handle, provider);
    }

    /** Installs the app foreground/background provider for phone_apps. */
    public void setPhoneApps(PhoneAppsProvider provider) {
        NativeAgent.nativeSetPhoneApps(handle, provider);
    }

    /**
     * Installs the maps providers for the {@code phone_maps} tool: the AMap
     * adapter for mainland China and the Google Maps adapter elsewhere (either
     * may be null). The native side picks by the wearer's position; a route
     * needs the phone's location, which comes from the installed
     * {@link PhoneSensorsProvider}, so set that too.
     */
    public void setPhoneMaps(PhoneMapsProvider amap, PhoneMapsProvider google) {
        NativeAgent.nativeSetPhoneMaps(handle, amap, google);
    }

    // --- called from native (package-private accessors used by JNI) ---

    private static int routeOrdinal(Route route) {
        if (route == null) {
            return ROUTE_AUTOMATIC;
        }
        switch (route) {
            case NEW_TASK: return ROUTE_NEW_TASK;
            case RESUME_TASK: return ROUTE_RESUME_TASK;
            default: return ROUTE_AUTOMATIC;
        }
    }
}
