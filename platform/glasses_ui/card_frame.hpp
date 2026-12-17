#pragma once

// The bounded card frame (docs/app-host.md §6): the wire format a card takes
// when it crosses from an app to the host.
//
// hud_json (hud_ui.cpp) carries geometry and text for the viewer, and it
// deliberately drops pixels -- a debug format, not a display path. This one
// carries everything a card can hold, images and their alpha planes included,
// and both sides live in the same library, so a plugin and the host agree on
// it by construction.
//
// Bounded like the rest of the UI (docs/ui-boundaries.md): a widget's text,
// points and image follow the widget caps, and the whole frame has its own
// cap because a card can hold many images. Over a limit the frame is refused
// with a readable error. That differs from a widget's internal clipping (a
// long text is clipped, a polyline is thinned) on purpose: clipping is a
// rendering detail, an over-limit card is a protocol bug in the app, and a
// silently truncated screen is harder to diagnose than a refused one.

#include "hud_ui.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agent::glasses {

// A card holds at most this many widgets (the host refuses more).
constexpr std::size_t kCardWidgetCap = 256;
// A card's name is a short tag ("nav", "archery"), not a line of text.
constexpr std::size_t kCardNameCap = 64;
// The whole encoded frame, images included. Per-widget caps do not add up to a
// budget (a card can hold many images), so the total is capped too.
constexpr std::size_t kCardFrameCap = 1u << 20;  // 1 MiB

// One card on its layer: what show_card() carries.
struct CardFrame {
    HudLayer layer = HudLayer::app;
    HudCard card;
    // The bytes the last encode took (0 before one); a test hook and what the
    // host logs when it reports a card's size.
    std::size_t encoded_bytes = 0;
};

// Encodes frame into out (replacing it). False with a readable error when the
// card is over a limit. Deterministic: the same card always yields the same
// bytes, so a test can round-trip and compare.
bool encode_card_frame(const CardFrame& frame, std::vector<std::uint8_t>& out, std::string& error);

// Decodes at most size bytes into frame. False with a readable error when the
// header, an offset or a length is out of bounds (a truncated or foreign
// frame), so a host never renders bytes it did not validate.
bool decode_card_frame(const std::uint8_t* data, std::size_t size, CardFrame& frame,
                       std::string& error);

}  // namespace agent::glasses
