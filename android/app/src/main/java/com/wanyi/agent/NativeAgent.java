package com.wanyi.agent;

/**
 * The JNI surface: one method per entry point in
 * {@code android/AgentBridge/wanyi_agent_jni.cpp}. Names must match the
 * exported {@code Java_com_wanyi_agent_AgentEngine_nativeXxx} symbols exactly;
 * this class is compiled by javac first, then the C++ side is built against
 * the descriptors here, so the two cannot drift silently.
 *
 * <p>Every method is static and takes the native handle. The handle is 0 after
 * {@link #nativeCreate} fails; callers must not use it then.
 */
final class NativeAgent {
    private NativeAgent() {}

    static native long nativeCreate(Configuration configuration, SensorRules rules);
    static native boolean nativeStart(long handle, String[] errorOut);
    static native void nativeStop(long handle);
    static native void nativeDestroy(long handle);

    static native void nativeSetListener(long handle, AgentEngine.Listener listener);

    static native String nativeBackendDescription(long handle);
    static native String nativeRouterDescription(long handle);
    static native boolean nativeSupportsImages(long handle);
    static native String nativeStorageWarning(long handle);
    static native String nativeLinkWarning(long handle);

    /**
     * @param images array of {mediaType, base64} pairs, or null
     * @param errorOut int[1] receiving a {@link AgentEngine.SendError} ordinal
     * @return the event id, or 0
     */
    static native long nativeSend(long handle, String text, Object[] images, int route,
                                  int taskId, boolean important, boolean archive,
                                  boolean searchArchive, int[] errorOut);
    static native long nativeSendSensor(long handle, int sensor, String value, int[] errorOut);
    static native void nativeUpdateSensorRules(long handle, SensorRules rules);
    static native void nativeResolveApproval(long handle, boolean approved);
    static native void nativeResolveApprovalForEvent(long handle, int eventId, boolean approved);
    static native void nativeCancelTurn(long handle);

    static native void nativeFetchTasks(long handle);
    static native void nativeEraseTask(long handle, int taskId);

    static native boolean nativeSendToGlasses(long handle, String text);
    static native boolean nativeSendSensorToGlasses(long handle, int sensor, String value);
    static native boolean nativeSendNotifyRules(long handle, String rulesJson);
    static native boolean nativeSendWorkout(long handle, int state, int seconds, double meters,
                                            int pace, int avgPace, int heartRate,
                                            int heartRateAge, int maxHeartRate, int backdrop,
                                            int sport);
    static native boolean nativeSendNavGuide(long handle, String turn, int meters, String street,
                                             String dest, int remainMeters, int remainSeconds,
                                             String source, boolean active);
    static native int nativePostNotice(long handle, String key, PhoneNoticeDraft draft);
    static native boolean nativeRemoveNotice(long handle, String key);
    static native void nativePairGlasses(long handle, String code);
    static native void nativeForgetGlasses(long handle);
    static native void nativeSetGlassesTarget(long handle, String host, int port);
    static native int[] nativeLinkStatus(long handle);

    static native void nativeSetPhoneSensors(long handle, PhoneSensorsProvider provider);
    static native void nativeSetPhoneLookup(long handle, PhoneLookupProvider provider);
    static native void nativeSetPhoneApps(long handle, PhoneAppsProvider provider);

    /**
     * Installs the maps providers for {@code phone_maps} (one per SDK; either
     * may be null). The C++ side picks by the wearer's region and never runs
     * both, so passing only the region's SDK is fine.
     */
    static native void nativeSetPhoneMaps(long handle, PhoneMapsProvider amap,
                                          PhoneMapsProvider google);

    static {
        System.loadLibrary("wanyi_agent");
    }
}
