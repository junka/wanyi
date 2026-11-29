#pragma once

// The SoC (trimmed Linux) side: asleep until the MCU triggers it.
//
//   off/sleep --trigger--> booting (cold boot or resume) --> active
//   active: powers the CSI receiver (full frames), runs the medium vision
//           model for triggers that need it, dispatches to SocApps, runs the
//           agent core (TieredInferenceEngine: own medium model, the phone,
//           or a cloud model), shows replies through the MCU's display
//   idle for idle_timeout_ms --> sleep (CSI off, MCU notified)

#include "agent/agent_core.hpp"
#include "app_api.hpp"
#include "camera.hpp"
#include "devices.hpp"
#include "ipc.hpp"
#include "linux_adapters.hpp"
#include "models.hpp"
#include "power.hpp"
#include "tiered_inference.hpp"

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace agent::glasses {

enum class SocPower : std::uint8_t { off, booting, active, sleeping };
const char* soc_power_name(SocPower power) noexcept;

struct SocConfig {
    SimTime cold_boot_ms = 900;   // From off (first trigger).
    SimTime resume_ms = 150;      // From suspend to RAM.
    SimTime idle_timeout_ms = 6000;
    SimTime asr_ms = 300;         // Speech recognition after the wake word.
    bool prefer_phone = true;     // Phone before cloud when both are there.
};

// What the SoC can reach beyond itself; all optional.
struct SocBackends {
    ITaskRouter* router = nullptr;      // Semantic routing (the phone's); null: local rules.
    IInferenceEngine* phone = nullptr;
    std::function<bool()> phone_up;
    IInferenceEngine* cloud = nullptr;
    std::function<bool()> cloud_up;
    // Called every tick while awake (pump the phone link).
    std::function<void()> pump;
    // Mirror a frame to the phone (soc_event / soc_response), if linked.
    std::function<void(const std::string& frame)> mirror;
};

struct SocStats {
    std::uint32_t boots = 0;
    std::uint32_t resumes = 0;
    std::uint32_t triggers = 0;
    std::uint32_t scenes = 0;
    SimTime awake_ms = 0;
};

class SocNode : private SocContext {
public:
    SocNode(SocConfig config, MipiCamera& camera, IpcLink& ipc, ISceneModel& scene_model,
            SimLocalLlm& local_llm, Speaker& speaker, PowerMeter& power, SocBackends backends,
            LogSink log);
    ~SocNode() override;

    void add_app(SocApp* app);
    // Must be called once after apps are added (reads the tool catalog).
    bool start(std::string& error);
    void tick(SimTime now);

    // SoC CSI receiver (SoC tap of the MIPI splitter).
    void on_frame(const FramePtr& frame);
    // The user's words after the wake word, buffered by the audio front end.
    void set_utterance(const std::string& text) { utterance_ = text; }
    // Input from the phone (Wi-Fi wake): ask the agent directly.
    void remote_input(const AgentEvent& event);

    SocPower power() const { return power_state_; }
    const SocStats& stats() const { return stats_; }
    const TieredInferenceEngine& inference() const { return *tiered_; }
    AgentState agent_state() const { return core_->state(); }

private:
    class Output;
    struct Pending {
        Trigger trigger;
        SimTime ready_at = 0;  // ASR delay for voice triggers.
    };
    struct SceneJob {
        bool active = false;
        Trigger trigger;
        FramePtr frame;
        SimTime done_at = 0;
    };

    // SocContext
    SimTime now() const override { return now_; }
    void show(const std::string& text) override;
    void speak(const std::string& text) override;
    std::uint32_t ask(const std::string& text, Escalation where) override;
    void keep_awake(SimTime ms) override;
    std::string take_utterance() override;
    bool phone_connected() const override;
    void log(const std::string& text) override;

    void wake(SimTime now, const char* why);
    void set_power(SocPower state);
    void dispatch(const Trigger& trigger, const SceneResult* scene);
    void run_scene();
    bool busy() const;
    void deliver_reply(const AgentResponse& response);

    SocConfig config_;
    MipiCamera& camera_;
    IpcLink& ipc_;
    ISceneModel& scene_model_;
    SimLocalLlm& local_llm_;
    Speaker& speaker_;
    PowerMeter& power_;
    SocBackends backends_;
    LogSink log_;
    std::vector<SocApp*> apps_;

    SimTime now_ = 0;
    SocPower power_state_ = SocPower::off;
    SimTime ready_at_ = 0;
    SimTime active_since_ = 0;
    SimTime last_busy_ = 0;
    SimTime keep_awake_until_ = 0;
    std::deque<FramePtr> frames_;
    std::deque<Pending> triggers_;
    SceneJob scene_job_;
    std::string utterance_;
    SocApp* current_app_ = nullptr;
    struct Asker {
        SocApp* app = nullptr;
        Escalation hint = Escalation::automatic;
    };
    std::map<std::uint32_t, Asker> askers_;
    SocStats stats_;

    std::unique_ptr<Output> output_;
    std::unique_ptr<TieredInferenceEngine> tiered_;
    linux_port::FixedEventQueue events_;
    linux_port::LinuxAgentStore store_;
    linux_port::StubTaskRouter local_router_;
    linux_port::ApproxTokenCounter tokens_;
    linux_port::BoundedExtractiveCompressor compressor_;
    linux_port::DemoToolExecutor tools_;
    linux_port::LoopbackNetworkClient network_;
    linux_port::StaticToolPolicy policy_;
    struct NoRules final : IRuleEngine {
        bool evaluate(const AgentEvent&, AgentDecision&) noexcept override { return false; }
    } rules_;
    std::unique_ptr<AgentCore> core_;
    std::uint32_t next_event_ = 1;
};

}  // namespace agent::glasses
