package com.wanyi.agent;

/**
 * Bringing an app to the foreground or sending this app to the background for
 * the {@code phone_apps} tool (platform/link/phone_apps.hpp): the phone's
 * equivalent of desktop window management. The C++ adapter calls these on the
 * tool thread; each must be bounded and never wait on the user.
 *
 * <p>Implementations typically start an activity by package/name with
 * {@code Intent.FLAG_ACTIVITY_NEW_TASK} (foreground) and call
 * {@code Activity.moveTaskToBack(true)} (background). A call that needs the UI
 * thread may post and answer at once.
 */
public interface PhoneAppsProvider {
    /**
     * Brings the app named {@code name} (a display name like "微信" or a
     * URL/URI scheme like "weixin://") to the foreground.
     *
     * @return null on success, or a short error (unknown app, refused,
     *         permission missing)
     */
    String openApp(String name);

    /**
     * Sends the agent's app to the background (the home screen).
     *
     * @return null on success, or a short error
     */
    String background();

    /** Display names of apps this provider can open, for {@code list}. */
    String[] listApps();
}
