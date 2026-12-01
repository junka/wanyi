package com.wanyi.agent;

/**
 * Read-only phone data for the {@code phone_lookup} tool (calendar, reminders,
 * contacts, device). The C++ adapter calls these on the tool thread; each
 * must be bounded (read what is there, never wait on the user).
 *
 * <p>Rows are pre-formatted strings so the C++ side does no date or locale
 * work: events are triples {when, title, location}, reminders are pairs
 * {title, due}, contacts are triples {name, org, phone}.
 */
public interface PhoneLookupProvider {
    String[] lookupEvents(int fromDay, int days, boolean upcoming, String text);
    String[] lookupReminders(String text);
    String[] lookupContacts(String name, boolean withPhone);

    /**
     * {model, os, batteryPercent, charging(0/1), lowPower(0/1),
     * freeStorageGb, network, thermal}.
     */
    String[] lookupDevice();
}
