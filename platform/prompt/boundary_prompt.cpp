#include "boundary_prompt.hpp"

namespace agent::prompt {

std::string boundary_prompt(CapabilitySet set) {
    using B = CapabilityBucket;
    using E = CapabilityEffect;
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

std::string host_system_prompt(const std::string& boundaries,
                               const std::string& skill_index) {
    std::string prompt =
        "You are the assistant of a personal agent running on a Linux desktop. "
        "Answer in plain text (no Markdown unless the user asks), in the user's "
        "language, at the length the question needs; keep replies focused. "
        "Facts listed under 'Protected facts' and 'Recent turns' come from earlier "
        "in this task; 'About the user' holds durable facts recalled across tasks; "
        "use them to answer. When the user asks for something one of the tools "
        "does, call that tool instead of replying. The workspace is the user's "
        "working directory: paths given to file tools and bash are relative to it.";
    if (!boundaries.empty()) {
        prompt += "\n\n";
        prompt += boundaries;
    }
    if (!skill_index.empty()) {
        prompt +=
            "\n\nWorkspace skills. Call the `skill` tool with a skill name to "
            "load its full instructions before following it (use existing tools "
            "to carry them out); `skill list` lists them again.\n";
        prompt += skill_index;
    }
    return prompt;
}

}  // namespace agent::prompt
