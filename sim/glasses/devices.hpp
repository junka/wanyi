#pragma once

// Output devices and the simulator log. The display panel hangs off the MCU
// (it stays on while the SoC sleeps); the speaker belongs to the SoC.

#include "hud_ui.hpp"
#include "ipc.hpp"
#include "power.hpp"
#include "sim_types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace agent::glasses {

// One log line: virtual time, a tag (MCU, SoC, IPC, 显示, ...) and the text.
using LogSink = std::function<void(SimTime t, const char* tag, const std::string& text)>;

struct ShownLine {
    SimTime t = 0;
    Core source = Core::mcu;
    std::string text;
};

// The color display (hud_ui.hpp): a stack of cards, plus the log of every
// line shown (tests and the text log read it). show() is the old text API:
// it records the line and puts it in the bottom band for a few seconds.
class Display {
public:
    explicit Display(LogSink log) : log_(std::move(log)) {}
    using Observer = std::function<void(const ShownLine&)>;
    void set_observer(Observer observer) { observer_ = std::move(observer); }
    void show(SimTime t, Core source, const std::string& text) {
        record(t, source, text);
        set_card(t, HudLayer::toast, line_card(text));
    }
    // Log a line without changing the screen (a card shows it instead).
    void record(SimTime t, Core source, const std::string& text) {
        lines_.push_back({t, source, text});
        if (observer_) {
            observer_(lines_.back());
        }
        if (log_) {
            log_(t, source == Core::mcu ? "显示·MCU" : "显示·SoC", text);
        }
    }
    void set_card(SimTime t, HudLayer layer, HudCard card) {
        screen_.set(layer, std::move(card), t);
    }
    void clear_card(HudLayer layer) { screen_.clear(layer); }
    // A notification: shown now, or after the one on screen (queued).
    void enqueue_toast(SimTime t, HudCard card) { screen_.enqueue_toast(std::move(card), t); }
    void tick(SimTime t) { screen_.tick(t); }
    const HudScreen& screen() const { return screen_; }
    std::string screen_json() const { return hud_json(screen_.visible()); }
    const std::vector<ShownLine>& lines() const { return lines_; }

private:
    LogSink log_;
    Observer observer_;
    std::vector<ShownLine> lines_;
    HudScreen screen_;
};

// The speaker (TTS output) behind an interface, so a port can plug in a
// real audio path (a codec, an amplifier with its own model) or a silent
// one. The reference Speaker just records and logs what was said; it also
// bills an amplifier burst on the power meter when it is given one.
class ISpeaker {
public:
    virtual ~ISpeaker() = default;
    using Observer = std::function<void(SimTime, const std::string&)>;
    virtual void set_observer(Observer observer) = 0;
    virtual void say(SimTime t, const std::string& text) = 0;
    virtual const std::vector<std::string>& spoken() const = 0;
};

class Speaker final : public ISpeaker {
public:
    explicit Speaker(LogSink log) : log_(std::move(log)) {}
    void set_observer(Observer observer) override { observer_ = std::move(observer); }
    void say(SimTime t, const std::string& text) override;
    const std::vector<std::string>& spoken() const override { return spoken_; }

    // Bill the amplifier while speaking: amp_mw for a time from the text
    // length (speech at ~5.5 characters a second, at least 0.4 s). Without
    // a meter the speaker is free, as before.
    void account_power(PowerMeter* meter, double amp_mw = 0.0);
    void set_amp_mw(double amp_mw) { amp_mw_ = amp_mw; }

private:
    LogSink log_;
    Observer observer_;
    std::vector<std::string> spoken_;
    PowerMeter* power_ = nullptr;
    double amp_mw_ = 0.0;
};

// The speaker's out-of-line methods (devices.cpp).
SimTime utterance_ms(const std::string& text) noexcept;

// A stable handle for the speaker, so the SoC can hold a reference while the
// simulator swaps the implementation (set_speaker) without dangling.
class SpeakerPort final : public ISpeaker {
public:
    explicit SpeakerPort(std::unique_ptr<ISpeaker> speaker) : speaker_(std::move(speaker)) {}
    void set_observer(Observer observer) override { speaker_->set_observer(std::move(observer)); }
    void say(SimTime t, const std::string& text) override { speaker_->say(t, text); }
    const std::vector<std::string>& spoken() const override { return speaker_->spoken(); }
    ISpeaker* get() const { return speaker_.get(); }

private:
    std::unique_ptr<ISpeaker> speaker_;
};

// The haptic motor (a coin or LRA driver hanging off the MCU). The design
// has no such part (docs/bom.md), but the code that buzzes for falls, calls
// and alerts already exists, so it is modelled as a plug-in: a port can
// supply a real driver, and DetachedHaptics makes "no motor fitted" an
// explicit, silent implementation.
class IHaptics {
public:
    virtual ~IHaptics() = default;
    virtual void pulse(SimTime t) = 0;
    virtual std::uint32_t pulses() const = 0;
};

class HapticMotor final : public IHaptics {
public:
    explicit HapticMotor(LogSink log) : log_(std::move(log)) {}
    void pulse(SimTime t) override;
    std::uint32_t pulses() const override { return pulses_; }

private:
    LogSink log_;
    std::uint32_t pulses_ = 0;
};

// No motor fitted: accepts pulses, counts nothing, logs nothing.
class DetachedHaptics final : public IHaptics {
public:
    void pulse(SimTime t) override { (void)t; }
    std::uint32_t pulses() const override { return 0; }
};

// A stable handle like SpeakerPort: the MCU keeps a reference while the
// simulator swaps the motor in or out (set_haptics).
class HapticsPort final : public IHaptics {
public:
    explicit HapticsPort(std::unique_ptr<IHaptics> motor) : motor_(std::move(motor)) {}
    void pulse(SimTime t) override { motor_->pulse(t); }
    std::uint32_t pulses() const override { return motor_->pulses(); }
    IHaptics* get() const { return motor_.get(); }

private:
    std::unique_ptr<IHaptics> motor_;
};

}  // namespace agent::glasses
