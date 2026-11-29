#pragma once

// Sample applications, each split into an MCU skill (when to wake the SoC)
// and a SoC app (what to do once awake). Templates for new apps.
//
//   语音助手  wake word -> SoC ASR -> a command about what is in view
//             ("扫一下", "翻译", "读一下") acts on the scene (actions.hpp);
//             "确认" confirms a pending payment; anything else -> agent
// The MCU sees 1 frame per second, so skills debounce over seconds: two
// hits in a row for people and text, a single hit for hazards.
//
//   熟人提醒  person seen twice -> face ID on the SoC -> ask the phone agent
//             (it holds the user's memory) what to remember about them
//   文字翻译  text seen steadily -> OCR -> Chinese is shown; foreign text is
//             translated (SoC VLM when short, else phone / cloud)
//   危险提醒  hazard (detector rule) -> MCU buzzes and shows at once; SoC
//             describes it
//   跌倒求助  IMU fall -> MCU alert; SoC asks the phone agent to notify
//   看一看    touch -> decide_action on the scene: hazard, payment code or
//             link (second tap confirms, the phone carries it out), foreign
//             text -> translate, Chinese -> read out, else the VLM describes

#include "app_api.hpp"

#include <memory>
#include <vector>

namespace agent::glasses {

class GlassesSimulator;

struct PendingAction;

struct SampleApps {
    // A payment / link waiting for the wearer's confirmation, shared by the
    // tap and voice apps (sample_apps.cpp).
    std::shared_ptr<PendingAction> pending;
    std::vector<std::unique_ptr<McuSkill>> skills;
    std::vector<std::unique_ptr<SocApp>> apps;

    static SampleApps create();
    void install(GlassesSimulator& sim);
};

}  // namespace agent::glasses
