#include "agent/capability.hpp"

#include <cstring>

namespace agent {
namespace {

bool empty(const char* s) noexcept { return s == nullptr || s[0] == '\0'; }

}  // namespace

const Capability* CapabilitySet::find(const char* name) const noexcept {
    if (name == nullptr) {
        return nullptr;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (items[i].name != nullptr && std::strcmp(items[i].name, name) == 0) {
            return &items[i];
        }
    }
    return nullptr;
}

const char* capability_error_text(CapabilityError error) noexcept {
    switch (error) {
        case CapabilityError::none: return "ok";
        case CapabilityError::missing_text: return "missing name, description, hint, done or owner";
        case CapabilityError::too_long: return "tool text does not fit the catalog";
        case CapabilityError::duplicate_name: return "duplicate name";
        case CapabilityError::outward_needs_confirm: return "an outward tool must confirm or be user_only";
        case CapabilityError::not_a_tool: return "user_only/builtin on a handoff or refuse entry";
        case CapabilityError::too_many_tools: return "more tools than the catalog holds";
    }
    return "unknown";
}

CapabilityCheck check_capabilities(CapabilitySet set) noexcept {
    std::size_t tools = 0;
    for (std::size_t i = 0; i < set.count; ++i) {
        const Capability& c = set.items[i];
        const auto fail = [i](CapabilityError e) { return CapabilityCheck{e, i}; };
        if (empty(c.name) || empty(c.what) || empty(c.done)) {
            return fail(CapabilityError::missing_text);
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (std::strcmp(set.items[j].name, c.name) == 0) {
                return fail(CapabilityError::duplicate_name);
            }
        }
        if (set.is_tool(i)) {
            if (empty(c.arg_hint)) {
                return fail(CapabilityError::missing_text);
            }
            ToolDescriptor probe;
            if (!probe.name.assign(c.name) || !probe.description.assign(c.what) ||
                !probe.arg_hint.assign(c.arg_hint)) {
                return fail(CapabilityError::too_long);
            }
            if (c.effect == CapabilityEffect::outward && c.bucket != CapabilityBucket::confirm && !c.user_only) {
                return fail(CapabilityError::outward_needs_confirm);
            }
            ++tools;
        } else {
            if (c.user_only || c.builtin) {
                return fail(CapabilityError::not_a_tool);
            }
            if (c.bucket == CapabilityBucket::handoff && empty(c.owner)) {
                return fail(CapabilityError::missing_text);
            }
        }
        if (tools > kToolCatalogCapacity) {
            return fail(CapabilityError::too_many_tools);
        }
    }
    return CapabilityCheck{};
}

bool build_tool_catalog(CapabilitySet set, ToolCatalog& catalog) noexcept {
    catalog = ToolCatalog{};
    if (!check_capabilities(set).ok()) {
        return false;
    }
    for (std::size_t i = 0; i < set.count; ++i) {
        const Capability& c = set.items[i];
        if (!set.is_tool(i) || c.builtin) {
            continue;
        }
        ToolDescriptor& tool = catalog.items[catalog.count++];
        tool.name.assign(c.name);
        tool.description.assign(c.what);
        tool.arg_hint.assign(c.arg_hint);
        tool.user_only = c.user_only;
    }
    return true;
}

bool CapabilityPolicy::set_confirm(const char* name, bool confirm) noexcept {
    const Capability* c = set_.find(name);
    if (c == nullptr || (c->bucket != CapabilityBucket::act && c->bucket != CapabilityBucket::confirm)) {
        return false;
    }
    if (c->effect == CapabilityEffect::outward && !confirm) {
        return false;
    }
    for (std::size_t i = 0; i < override_count_; ++i) {
        if (overrides_[i].capability == c) {
            overrides_[i].confirm = confirm;
            return true;
        }
    }
    if (override_count_ == overrides_.size()) {
        return false;
    }
    overrides_[override_count_++] = Override{c, confirm};
    return true;
}

ToolVerdict CapabilityPolicy::check(const ToolRequest& request, ToolOrigin origin) noexcept {
    const Capability* c = set_.find(request.name.c_str());
    if (c == nullptr || (c->bucket != CapabilityBucket::act && c->bucket != CapabilityBucket::confirm)) {
        return ToolVerdict::deny;
    }
    if (c->user_only) {
        return origin == ToolOrigin::rule ? ToolVerdict::allow : ToolVerdict::deny;
    }
    if (origin == ToolOrigin::rule) {
        return ToolVerdict::allow;
    }
    bool confirm = c->bucket == CapabilityBucket::confirm;
    for (std::size_t i = 0; i < override_count_; ++i) {
        if (overrides_[i].capability == c) {
            confirm = overrides_[i].confirm;
        }
    }
    if (c->effect == CapabilityEffect::outward) {
        confirm = true;
    }
    return confirm ? ToolVerdict::ask : ToolVerdict::allow;
}

}  // namespace agent
