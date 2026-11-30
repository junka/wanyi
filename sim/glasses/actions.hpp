#pragma once

// What the glasses do about what they see: the "action" half of a
// vision-language-action loop, decided from reliable signals first and the
// vision-language model last (docs/soc-prompts.md, section 7).
//
//   hazard_alert  the SoC detector's rule (a vehicle close and ahead); never
//                 the VLM: it is too slow (>1 s) and missed a close car in
//                 testing
//   scan_pay      a payment QR code decoded on the SoC; needs a second tap
//                 (or "确认") before anything leaves the glasses, and the
//                 payment itself happens in the phone's payment app
//   open_link     any other QR code; confirmed the same way
//   translate     OCR text in a foreign script (kana, hangul, or a run of
//                 Latin words); short text goes to the SoC VLM's translate
//                 task with the OCR result as a hint
//   read_text     Chinese OCR text: shown and read out
//   describe      nothing specific: the VLM describes the frame
//
// The user's words come first ("扫一下", "翻译", "读一下"), then the scene.

#include "sim_types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace agent::glasses {

// --- QR codes ----------------------------------------------------------------

enum class QrKind : std::uint8_t { payment, link, menu, other };

struct QrCode {
    std::string text;
    QrKind kind = QrKind::other;
};

// Payment codes by their well-known prefixes (WeChat Pay, Alipay, UnionPay);
// other http(s) URLs are links.
QrKind classify_qr(const std::string& text);
// "微信收款码", "支付宝收款码", "银联收款码", "收款码", or the link's host.
std::string describe_qr(const QrCode& code);

// True when built with a QR decoder (zxing-cpp).
bool qr_reader_available();
// Decodes the QR codes in an RGB image; empty without a decoder.
std::vector<QrCode> read_qr(const std::uint8_t* rgb, int width, int height);
// Renders text as a QR code into an 8-bit luma image (for tests and demo
// frames); false without the library.
bool render_qr(const std::string& text, int scale, std::vector<std::uint8_t>& luma, int& size);

// --- Text --------------------------------------------------------------------

enum class TextScript : std::uint8_t { none, chinese, foreign, brand };
// foreign: kana or hangul; Latin text (3+ letters) with no ideographs; or a
// run of Latin (6+ letters, twice the ideographs). chinese: ideographs.
// brand: a short Latin word among Chinese (STORY next to a shop name),
// shown as is rather than translated.
TextScript text_script(const std::string& utf8);

// --- Actions -----------------------------------------------------------------

enum class GlassesAction : std::uint8_t {
    none,          // nothing for the glasses to do; a plain question goes to the agent
    hazard_alert,
    scan_pay,
    open_link,
    translate,
    read_text,
    describe,
    order_menu,    // a restaurant table code: browse the menu and order on the glasses
};
const char* action_name(GlassesAction action);

struct ActionDecision {
    GlassesAction action = GlassesAction::none;
    std::string payload;  // QR text or OCR text
    bool anchored = false;   // translate: where the text is in the image (0..1)
    float anchor_x = 0.5f, anchor_y = 0.5f;
    std::string why;      // short reason for the log
    std::string missing;  // the user asked for something not in view
    // The scene taxonomy's path ("出行 › 近处车辆") and whether the VLM could
    // refine it (the rules were unsure: scene_taxonomy.hpp).
    std::string path;
    bool refine = false;
};

// The user's intent from their words, if it names an action.
GlassesAction intent_of(const std::string& utterance);

// scene: what the SoC saw (detector label, OCR text, decoded QR code).
// utterance: the user's words, empty for a tap.
ActionDecision decide_action(const SceneResult& scene, const std::string& utterance);

}  // namespace agent::glasses
