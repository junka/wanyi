package com.wanyi.agent;

/**
 * The phone's maps SDKs for the {@code phone_maps} tool (platform/link/
 * map_service.hpp, docs/phone-tools.md §2b): plan a walking or driving route
 * and hand its geometry back to the glasses.
 *
 * <p>One instance per SDK, passed to {@code AgentEngine.setPhoneMaps(amap,
 * google)}; the C++ side picks by the wearer's region and never runs both
 * (mainland China: AMap; else Google Maps). A provider whose SDK is not linked
 * or has no key reports {@link #available()} false and is never asked; a build
 * with only one still works.
 *
 * <p>Pull-based, like {@link PhoneSensorsProvider}: {@link #submitRoute}
 * starts the SDK query and returns at once; the C++ side polls
 * {@link #takeRouteResult} until it returns true. No callback or extra thread
 * crosses JNI. The C++ adapter calls these on the tool thread; each must be
 * bounded (start the query, or hand back what is already gathered -- never
 * wait on the network).
 */
public interface PhoneMapsProvider {
    /** Whether the SDK is linked and configured (key present). */
    boolean available();

    /**
     * Starts a route query. Returns a non-zero token for a later
     * {@link #takeRouteResult}; 0 when the SDK is unavailable.
     *
     * @param originLat origin latitude, or NaN to start from the current fix
     * @param originLon origin longitude, or NaN to start from the current fix
     * @param destination free text ("星巴克") or "lat,lon"
     * @param driving true for a driving route, false for walking
     */
    long submitRoute(double originLat, double originLon, String destination, boolean driving);

    /** Cancels a pending query by token; ignore an unknown token. */
    void cancelRoute(long token);

    /**
     * Takes a finished route. Returns false while it is still being planned
     * (call again later). On true the token is forgotten.
     *
     * <p>Arrays are fixed-capacity (the link's own cap: at most 128 line
     * points); an overflow is truncated, not an error.
     *
     * @param numbers receives {@code [originLat, originLon, pointCount,
     *                stepCount]} followed by {@code pointCount} pairs of
     *                {@code (lat, lon)} of the route line, in the SDK's datum.
     * @param strings receives {@code [dest, error]} followed by
     *                {@code stepCount} triples {@code {turn, meters, street}}.
     */
    boolean takeRouteResult(long token, double[] numbers, String[] strings);
}
