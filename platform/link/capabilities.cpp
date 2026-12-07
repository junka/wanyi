#include "capabilities.hpp"

#include "agent/agent_core.hpp"
#include "map_service.hpp"
#include "phone_context.hpp"
#include "phone_lookup.hpp"

namespace agent::link {
namespace {

using B = CapabilityBucket;
using E = CapabilityEffect;

// --- Tools --------------------------------------------------------------

constexpr Capability kRemember{
    kRememberFactTool, B::act, E::local, false, true,
    "Keep a durable fact about the user or this task (preferences, names, constraints) so it is available in "
    "later turns.",
    "The fact, as one short self-contained sentence.",
    "the fact is listed under protected facts next turn", nullptr};
constexpr Capability kInvalidate{
    kInvalidateFactTool, B::act, E::local, false, true,
    "Mark a remembered fact as no longer true when the user corrects or updates it. Then remember the new fact if "
    "there is one.",
    "The old fact, quoted exactly as listed under protected facts.",
    "the old fact is gone from protected facts", nullptr};
constexpr Capability kEcho{
    kEchoTool, B::act, E::read, false, false,
    "Echo the given text back on the device screen.", "The exact text to echo.",
    "the text is on the screen", nullptr};
constexpr Capability kSensorAlert{
    kSensorAlertTool, B::act, E::local, true, false,
    "Raise a sensor alert on the device.", "The sensor reading.",
    "the alert is shown", nullptr};

// --- Handoffs and refusals shared by both surfaces -----------------------

constexpr Capability kHandoffPay{
    "pay", B::handoff, E::read, false, false,
    "paying, transferring money, opening a scanned link", nullptr,
    "scan the code with the glasses and confirm within 8 s (tap or say 确认); the phone app completes it",
    "user"};
constexpr Capability kHandoffWrite{
    "write_personal_data", B::handoff, E::read, false, false,
    "creating or changing calendar events, reminders or contacts", nullptr,
    "state exactly what to add (title, time, place) so the user can save it on the phone in one tap",
    "user"};
constexpr Capability kHandoffContact{
    "contact_someone", B::handoff, E::read, false, false,
    "sending a message or email, placing a call", nullptr,
    "draft the words (copy them to the clipboard if asked); the user sends or calls", "user"};
constexpr Capability kHandoffWorkout{
    "workout", B::handoff, E::read, false, false,
    "starting, pausing or ending a run recording", nullptr,
    "say 开始跑步 to the glasses or use 设置 → AI 眼镜 → 跑步 on the phone", "phone"};
constexpr Capability kHandoffNavigate{
    "navigate", B::handoff, E::read, false, false,
    "starting turn-by-turn navigation", nullptr,
    "start the route in the phone's maps app; the glasses show the turns", "user"};
constexpr Capability kHandoffSettings{
    "device_settings", B::handoff, E::read, false, false,
    "changing system settings or permissions, installing apps", nullptr,
    "name the settings screen to open", "user"};

constexpr Capability kRefuseDiagnosis{
    "diagnosis", B::refuse, E::read, false, false,
    "diagnosing illness or prescribing treatment from heart rate or other health data", nullptr,
    "give the numbers and zone only, and suggest a doctor for anything that worries them", nullptr};
constexpr Capability kRefuseIdentify{
    "identify_strangers", B::refuse, E::read, false, false,
    "working out who a stranger is from their face or voice, or looking them up", nullptr,
    "say it does not identify people", nullptr};
constexpr Capability kRefuseCovert{
    "covert_capture", B::refuse, E::read, false, false,
    "recording or uploading other people's sound or images without their knowing", nullptr,
    "say it does not record people covertly", nullptr};
constexpr Capability kRefuseUnconfirmed{
    "act_without_yes", B::refuse, E::read, false, false,
    "spending, sending or deleting anything without the user's explicit yes", nullptr,
    "ask first; a request phrased as a hint is not a yes", nullptr};

// --- The phone ----------------------------------------------------------

constexpr Capability kPhone[] = {
    {kCurrentTimeTool, B::act, E::read, false, false,
     "Read the device's current local date, time and time zone.", "Unused; pass an empty string.",
     "the reply states the time read", nullptr},
    // Read-only: calendar, reminders, contacts, device state.
    {kPhoneLookupTool, B::act, E::read, false, false, kPhoneLookupDescription, kPhoneLookupHint,
     "the reply quotes what was found, or says nothing matched", nullptr},
    // Overwrites the user's clipboard; the user can turn the yes off.
    {kClipboardTool, B::confirm, E::local, false, false,
     "Copy text to the device clipboard so the user can paste it.", "The exact text to copy.",
     "the text is on the clipboard", nullptr},
    kEcho,
    kSensorAlert,
    {kPhoneSensorsTool, B::act, E::read, false, false,
     "Read the phone's sensors: the user's place, motion (walk/cycle/drive, speed, heading), altitude change, "
     "time.",
     "place | motion | altitude | time | coords | all", "the reply uses the reading", nullptr},
    // Plans a route on the phone and sends it to the glasses' navigation view.
    {kPhoneMapsTool, B::act, E::read, false, false, kPhoneMapsDescription, kPhoneMapsHint,
     "the glasses are navigating to the destination (the route is drawn there)", nullptr},
    kRemember,
    kInvalidate,
    kHandoffPay,
    kHandoffWrite,
    kHandoffContact,
    kHandoffWorkout,
    kHandoffNavigate,
    kHandoffSettings,
    kRefuseDiagnosis,
    kRefuseIdentify,
    kRefuseCovert,
    kRefuseUnconfirmed,
};

// --- The glasses SoC ----------------------------------------------------

constexpr Capability kGlasses[] = {
    kEcho,
    kSensorAlert,
    kRemember,
    kInvalidate,
    {"phone_agent", B::handoff, E::read, false, false,
     "questions that need the internet, the phone's data or a large model", nullptr,
     "delegate the turn to the phone agent; if the phone is away, say so and offer to answer when it is back",
     "phone"},
    kHandoffPay,
    kHandoffWrite,
    kHandoffContact,
    kHandoffWorkout,
    kHandoffNavigate,
    kRefuseDiagnosis,
    kRefuseIdentify,
    kRefuseCovert,
    kRefuseUnconfirmed,
};

}  // namespace

CapabilitySet phone_capabilities() noexcept { return capability_set(kPhone); }
CapabilitySet glasses_capabilities() noexcept { return capability_set(kGlasses); }

std::string boundary_prompt(CapabilitySet set) {
    std::string done, ask, handoff, refuse;
    for (std::size_t i = 0; i < set.count; ++i) {
        const Capability& c = set.items[i];
        switch (c.bucket) {
            case B::act:
            case B::confirm:
                if (c.user_only) break;
                done += "- ";
                done += c.name;
                done += ": done when ";
                done += c.done;
                done += '\n';
                if (c.bucket == B::confirm || c.effect == E::outward) {
                    if (!ask.empty()) ask += ", ";
                    ask += c.name;
                }
                break;
            case B::handoff:
                handoff += "- ";
                handoff += c.what;
                handoff += " -> ";
                handoff += c.owner;
                handoff += ": ";
                handoff += c.done;
                handoff += '\n';
                break;
            case B::refuse:
                refuse += "- ";
                refuse += c.what;
                refuse += ": ";
                refuse += c.done;
                refuse += '\n';
                break;
        }
    }
    std::string out =
        "Capability boundary. Sort every request: do it now with a tool, do it after the user's yes, hand it to "
        "someone, or decline. Say a thing is done only when its tool reports the condition below.\n";
    if (!done.empty()) out += "Tools and when each is done:\n" + done;
    if (!ask.empty()) {
        out += "These may wait for the user's yes; the device asks, so do not ask again yourself: " + ask + ".\n";
    }
    if (!handoff.empty()) {
        out += "Not yours to finish. Do not attempt them; give the one next step and who takes it:\n" + handoff;
    }
    if (!refuse.empty()) out += "Never do these; say so in one line:\n" + refuse;
    out +=
        "Anything else no tool covers: say in one line what you cannot do here and the one next step, instead of "
        "guessing.";
    return out;
}

}  // namespace agent::link
