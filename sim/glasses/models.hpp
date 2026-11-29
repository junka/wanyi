#pragma once

// The three model tiers on the glasses, as interfaces with simulated
// implementations. Real models plug in behind the same interfaces:
//   ITinyModel   MCU: TFLite Micro / vendor NPU classifier on the thumbnail.
//   ISceneModel  SoC: medium vision model (detection, face ID, OCR, caption).
//   ILocalLlm    SoC: small on-device language model for simple requests.
// Latencies are virtual time; the simulator keeps the core busy that long.

#include "agent/types.hpp"
#include "sim_types.hpp"

#include <random>
#include <string>

namespace agent::glasses {

class ITinyModel {
public:
    virtual ~ITinyModel() = default;
    // Bounded and allocation-free on a real MCU.
    virtual PerceptionResult infer(const Frame& frame) = 0;
    virtual SimTime latency_ms() const = 0;
};

class ISceneModel {
public:
    virtual ~ISceneModel() = default;
    virtual SceneResult analyze(const Frame& frame) = 0;
    virtual SimTime latency_ms() const = 0;
};

class ILocalLlm {
public:
    virtual ~ILocalLlm() = default;
    // Whether this request is within the model's ability (cheap check).
    virtual bool can_answer(const InferenceRequest& request) = 0;
    // With a real on-device model behind the tier, everything it does not
    // decline stays local; the default declines what can_answer rejects.
    virtual bool declines(const InferenceRequest& request) { return !can_answer(request); }
    virtual AgentDecision answer(const InferenceRequest& request) = 0;
    virtual SimTime latency_ms() const = 0;
};

// Reads the scene truth with a detection rate and a false-positive rate.
struct TinyModelConfig {
    double detect_rate = 0.92;
    double false_positive_rate = 0.004;
    SimTime latency_ms = 25;
};

class SimTinyModel final : public ITinyModel {
public:
    SimTinyModel(std::uint32_t seed, TinyModelConfig config = {})
        : config_(config), rng_(seed) {}
    PerceptionResult infer(const Frame& frame) override;
    SimTime latency_ms() const override { return config_.latency_ms; }

private:
    TinyModelConfig config_;
    std::mt19937 rng_;
};

class SimSceneModel final : public ISceneModel {
public:
    explicit SimSceneModel(SimTime latency_ms = 280) : latency_ms_(latency_ms) {}
    SceneResult analyze(const Frame& frame) override;
    SimTime latency_ms() const override { return latency_ms_; }

private:
    SimTime latency_ms_;
};

// Answers greetings, simple commands and questions about the current scene;
// declines translation, explanation, planning and long requests, which go to
// the phone or the cloud.
class SimLocalLlm final : public ILocalLlm {
public:
    explicit SimLocalLlm(SimTime latency_ms = 450) : latency_ms_(latency_ms) {}
    void set_scene(const SceneResult& scene) { scene_ = scene; }
    bool can_answer(const InferenceRequest& request) override;
    // Translation, explanation, planning, writing and long requests.
    bool declines(const InferenceRequest& request) override;
    AgentDecision answer(const InferenceRequest& request) override;
    SimTime latency_ms() const override { return latency_ms_; }

private:
    SimTime latency_ms_;
    SceneResult scene_;
};

}  // namespace agent::glasses
