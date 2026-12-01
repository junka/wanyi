package com.wanyi.agent;

/**
 * One notification as Android reports it, before it becomes a link frame.
 * Mirrors {@code agent::link::PhoneNoticeDraft}; JNI reads this by getter.
 *
 * <p>Built by {@link NotificationSource} from a StatusBarNotification:
 * {@code packageName} from the package, {@code category} from
 * {@link android.app.Notification#category}, title/text from the extras,
 * {@code silent} from the sound/vibration fields, {@code highImportance} from
 * the channel importance or the app's priority flag.
 */
public final class PhoneNoticeDraft {
    private String packageName = "";
    private String appName = "";
    private String title = "";
    private String text = "";
    private String subtext = "";
    /** Notification.CATEGORY_* ("call", "msg", "email", "event", "alarm", ...). */
    private String category = "";
    private boolean silent = false;
    private boolean highImportance = false;

    public String getPackageName() { return packageName; }
    public String getAppName() { return appName; }
    public String getTitle() { return title; }
    public String getText() { return text; }
    public String getSubtext() { return subtext; }
    public String getCategory() { return category; }
    public boolean isSilent() { return silent; }
    public boolean isHighImportance() { return highImportance; }

    public PhoneNoticeDraft packageName(String value) { packageName = nonNull(value); return this; }
    public PhoneNoticeDraft appName(String value) { appName = nonNull(value); return this; }
    public PhoneNoticeDraft title(String value) { title = nonNull(value); return this; }
    public PhoneNoticeDraft text(String value) { text = nonNull(value); return this; }
    public PhoneNoticeDraft subtext(String value) { subtext = nonNull(value); return this; }
    public PhoneNoticeDraft category(String value) { category = nonNull(value); return this; }
    public PhoneNoticeDraft silent(boolean value) { silent = value; return this; }
    public PhoneNoticeDraft highImportance(boolean value) { highImportance = value; return this; }

    private static String nonNull(String value) { return value == null ? "" : value; }
}
