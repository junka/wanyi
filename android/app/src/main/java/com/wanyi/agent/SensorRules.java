package com.wanyi.agent;

/**
 * How the local rule engine answers sensor events; mirrors
 * {@code agent::android_app::SensorRules}. JNI reads this by getter.
 */
public final class SensorRules {
    private String wakeReply = "我在，请说";
    private String gestureReply = "收到手势";
    /** A reading past this limit alerts; NaN alerts on every reading. */
    private double thresholdLimit = Double.NaN;
    private boolean alertAbove = true;

    public String getWakeReply() { return wakeReply; }
    public String getGestureReply() { return gestureReply; }
    public double getThresholdLimit() { return thresholdLimit; }
    public boolean getAlertAbove() { return alertAbove; }

    public SensorRules wakeReply(String value) { wakeReply = nonNull(value); return this; }
    public SensorRules gestureReply(String value) { gestureReply = nonNull(value); return this; }
    public SensorRules thresholdLimit(double value) { thresholdLimit = value; return this; }
    public SensorRules alertAbove(boolean value) { alertAbove = value; return this; }

    private static String nonNull(String value) { return value == null ? "" : value; }
}
