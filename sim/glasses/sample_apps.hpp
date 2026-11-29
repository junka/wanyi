#pragma once

// Sample applications, each split into an MCU skill (when to wake the SoC)
// and a SoC app (what to do once awake). Templates for new apps.
//
//   语音助手  wake word -> SoC ASR -> agent (auto tier)
// The MCU sees 1 frame per second, so skills debounce over seconds: two
// hits in a row for people and text, a single hit for hazards.
//
//   熟人提醒  person seen twice -> face ID on the SoC -> ask the phone agent
//             (it holds the user's memory) what to remember about them
//   文字翻译  text seen steadily -> OCR -> show; foreign text -> translate
//             (the medium model declines, so phone or cloud answers)
//   危险提醒  hazard -> MCU buzzes and shows at once; SoC describes it
//   跌倒求助  IMU fall -> MCU alert; SoC asks the phone agent to notify
//   看一看    touch -> describe the scene with the SoC's own model

#include "app_api.hpp"

#include <memory>
#include <vector>

namespace agent::glasses {

class GlassesSimulator;

struct SampleApps {
    std::vector<std::unique_ptr<McuSkill>> skills;
    std::vector<std::unique_ptr<SocApp>> apps;

    static SampleApps create();
    void install(GlassesSimulator& sim);
};

}  // namespace agent::glasses
