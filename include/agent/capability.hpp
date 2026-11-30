#pragma once

// The agent's capability boundary as one list (docs/agent-boundaries.md).
//
// Every request the agent can meet lands in one of four buckets, the way a
// todo app sorts what comes in:
//
//   act      do it now: read-only or a reversible change on this device
//   confirm  do it once a person says yes: it overwrites something of theirs
//            or leaves the device (spends, sends, opens)
//   handoff  this surface cannot finish it; it becomes a next step for
//            someone named (the user, the phone, the glasses)
//   refuse   never, on any surface; say so in one line instead of guessing
//
// act and confirm entries are tools. Each states when it is done, so a reply
// can say "done" honestly. handoff and refuse entries are not tools: they go
// into the model's instructions so it routes or declines instead of
// improvising, and the policy denies any call to them.
//
// The tool catalog (ISystemToolExecutor::describe) and the tool policy
// (IToolPolicy) are both built from this list, so what the model sees, what
// the device runs and what needs a yes cannot drift apart.

#include "agent/platform.hpp"
#include "agent/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace agent {

enum class CapabilityBucket : std::uint8_t { act, confirm, handoff, refuse };

// What running a tool changes. Not meaningful for handoff and refuse.
enum class CapabilityEffect : std::uint8_t {
    read,     // changes nothing
    local,    // changes something on this device that the user can undo
    outward,  // leaves the device or cannot be undone: pay, send, call, open
};

struct Capability {
    const char* name;  // tool name (act, confirm) or a short id (handoff, refuse)
    CapabilityBucket bucket;
    CapabilityEffect effect;
    // Tools only: run by the rule engine or an explicit user action, never by
    // a model.
    bool user_only;
    // Tools only: provided by AgentCore itself (remember_fact), not by the
    // executor, so it is left out of the executor's catalog.
    bool builtin;
    const char* what;      // tools: description for the model; others: the kind of request
    const char* arg_hint;  // tools only
    // act/confirm: what "done" means, checked before saying so.
    // handoff: the next step handed over. refuse: what to say instead.
    const char* done;
    // handoff only: who finishes it ("user", "phone", "glasses").
    const char* owner;
};

struct CapabilitySet {
    const Capability* items = nullptr;
    std::size_t count = 0;

    const Capability* find(const char* name) const noexcept;
    bool is_tool(std::size_t i) const noexcept {
        return items[i].bucket == CapabilityBucket::act || items[i].bucket == CapabilityBucket::confirm;
    }
};

template <std::size_t N>
constexpr CapabilitySet capability_set(const Capability (&items)[N]) noexcept {
    return CapabilitySet{items, N};
}

enum class CapabilityError : std::uint8_t {
    none,
    missing_text,         // a name, description, hint, done or owner is empty
    too_long,             // a tool's name, description or hint does not fit the catalog
    duplicate_name,
    outward_needs_confirm,  // a model may not run an outward tool without a yes
    not_a_tool,           // user_only or builtin on a handoff/refuse entry
    too_many_tools,       // more tools than kToolCatalogCapacity
};

struct CapabilityCheck {
    CapabilityError error = CapabilityError::none;
    std::size_t index = 0;  // the offending entry
    bool ok() const noexcept { return error == CapabilityError::none; }
};

const char* capability_error_text(CapabilityError error) noexcept;

// The invariants every surface's list must hold; tests run it on each list.
CapabilityCheck check_capabilities(CapabilitySet set) noexcept;

// The executor's catalog: act and confirm entries in list order, builtins
// left out. False when the list fails check_capabilities.
bool build_tool_catalog(CapabilitySet set, ToolCatalog& catalog) noexcept;

// The policy for a list:
//   not listed, handoff, refuse  -> deny
//   user_only                    -> allow from the rule engine, deny otherwise
//   act                          -> allow
//   confirm                      -> ask (the rule engine is allowed: its
//                                   rules are the user's own settings)
// A setting may move a local tool between act and confirm; an outward tool
// always asks.
class CapabilityPolicy final : public IToolPolicy {
public:
    explicit CapabilityPolicy(CapabilitySet set) noexcept : set_(set) {}

    // Ask before this local tool (or stop asking). False for an unknown or
    // non-tool name, for an outward tool asked not to confirm, and when the
    // override table is full.
    bool set_confirm(const char* name, bool confirm) noexcept;

    ToolVerdict check(const ToolRequest& request, ToolOrigin origin) noexcept override;

private:
    struct Override {
        const Capability* capability = nullptr;
        bool confirm = false;
    };
    CapabilitySet set_;
    std::array<Override, kToolCatalogCapacity> overrides_{};
    std::size_t override_count_ = 0;
};

}  // namespace agent
