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

}  // namespace agent::prompt
