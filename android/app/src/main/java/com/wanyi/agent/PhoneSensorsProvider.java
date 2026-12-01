package com.wanyi.agent;

/**
 * What the app knows about the phone for the glasses' prompts (location, the
 * place, motion, altitude, time, battery). The C++ adapter calls
 * {@link #readSnapshot} and reads the arrays; the Kotlin/Java implementation
 * is the app's (FusedLocation + Geocoder + Activity Recognition).
 *
 * <p>This interface is referenced by the JNI layer by name, so it lives in
 * Java next to the other boundary types rather than in Kotlin.
 */
public interface PhoneSensorsProvider {
    /**
     * Fills the snapshot. Must not block on a GPS fix: return the latest
     * known values, or false when nothing is known yet.
     *
     * @param numbers receives {@code [latitude, longitude, accuracy_m,
     *                has_location(0/1), speed_kmh, course_deg,
     *                activity_confidence, has_pressure(0/1), pressure_kpa,
     *                altitude_change_m, battery_percent]}
     * @param strings receives {@code [place, place_category, locality, country,
     *                activity, local_time]}
     * @return true when the arrays were filled
     */
    boolean readSnapshot(double[] numbers, String[] strings);
}
