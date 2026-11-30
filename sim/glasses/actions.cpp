#include "actions.hpp"

#include "scene_taxonomy.hpp"

#if defined(AGENT_HAVE_ZXING)
#include <ZXing/CreateBarcode.h>
#include <ZXing/ReadBarcode.h>
#include <ZXing/WriteBarcode.h>
#endif

#include <cstring>

namespace agent::glasses {
namespace {

bool starts_with(const std::string& s, const char* prefix) {
    return s.compare(0, std::strlen(prefix), prefix) == 0;
}

bool contains_any(const std::string& text, std::initializer_list<const char*> words) {
    for (const char* w : words) {
        if (text.find(w) != std::string::npos) return true;
    }
    return false;
}

// Decodes one UTF-8 code point; advances i. Invalid bytes count as one.
std::uint32_t next_code_point(const std::string& s, std::size_t& i) {
    const auto c = static_cast<unsigned char>(s[i]);
    int extra = c < 0x80 ? 0 : (c >> 5) == 0x6 ? 1 : (c >> 4) == 0xE ? 2 : (c >> 3) == 0x1E ? 3 : -1;
    if (extra < 0 || i + static_cast<std::size_t>(extra) >= s.size()) {
        ++i;
        return 0xFFFD;
    }
    std::uint32_t cp = extra == 0 ? c : c & (0x3F >> extra);
    for (int k = 1; k <= extra; ++k) {
        cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    }
    i += static_cast<std::size_t>(extra) + 1;
    return cp;
}

}  // namespace

// --- QR codes ----------------------------------------------------------------

QrKind classify_qr(const std::string& text) {
    // Examples of the published payment-code forms; a product would keep
    // this list with the phone app that opens them.
    static const char* const kPayment[] = {
        "wxp://",                           // WeChat Pay personal code
        "https://payapp.weixin.qq.com/",    // WeChat Pay merchant code
        "https://qr.alipay.com/",           // Alipay
        "alipays://",
        "https://qr.95516.com/",            // UnionPay
    };
    for (const char* p : kPayment) {
        if (starts_with(text, p)) return QrKind::payment;
    }
    // Table ordering codes: the glasses' own scheme, or an ordering page for a table.
    if (starts_with(text, "wanyi-menu://")) return QrKind::menu;
    if ((starts_with(text, "http://") || starts_with(text, "https://")) && text.find("table=") != std::string::npos &&
        (text.find("/menu") != std::string::npos || text.find("/order") != std::string::npos)) {
        return QrKind::menu;
    }
    if (starts_with(text, "http://") || starts_with(text, "https://")) return QrKind::link;
    return QrKind::other;
}

std::string describe_qr(const QrCode& code) {
    if (code.kind == QrKind::payment) {
        if (starts_with(code.text, "wxp://") || code.text.find("weixin") != std::string::npos) {
            return "微信收款码";
        }
        if (code.text.find("alipay") != std::string::npos) return "支付宝收款码";
        if (code.text.find("95516") != std::string::npos) return "银联收款码";
        return "收款码";
    }
    if (code.kind == QrKind::menu) return "点菜码";
    if (code.kind == QrKind::link) {
        const std::size_t start = code.text.find("://") + 3;
        const std::size_t end = code.text.find('/', start);
        return code.text.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }
    return code.text.size() > 24 ? code.text.substr(0, 24) + "…" : code.text;
}

#if defined(AGENT_HAVE_ZXING)
bool qr_reader_available() { return true; }

std::vector<QrCode> read_qr(const std::uint8_t* rgb, int width, int height) {
    std::vector<QrCode> codes;
    if (rgb == nullptr || width <= 0 || height <= 0) return codes;
    const ZXing::ImageView image(rgb, width, height, ZXing::ImageFormat::RGB);
    const auto options = ZXing::ReaderOptions().formats(ZXing::BarcodeFormat::QRCode).tryHarder(true);
    for (const ZXing::Barcode& b : ZXing::ReadBarcodes(image, options)) {
        if (!b.isValid()) continue;
        QrCode code;
        code.text = b.text();
        code.kind = classify_qr(code.text);
        codes.push_back(std::move(code));
    }
    return codes;
}

bool render_qr(const std::string& text, int scale, std::vector<std::uint8_t>& luma, int& size) {
    const ZXing::Barcode code =
        ZXing::CreateBarcodeFromText(text, ZXing::CreatorOptions(ZXing::BarcodeFormat::QRCode));
    const ZXing::Image image = ZXing::WriteBarcodeToImage(code, ZXing::WriterOptions().scale(scale));
    if (image.width() <= 0 || image.width() != image.height()) return false;
    size = image.width();
    luma.resize(static_cast<std::size_t>(size) * static_cast<std::size_t>(size));
    for (int y = 0; y < size; ++y) {
        std::memcpy(&luma[static_cast<std::size_t>(y) * static_cast<std::size_t>(size)],
                    image.data(0, y), static_cast<std::size_t>(size));
    }
    return true;
}
#else
bool qr_reader_available() { return false; }
std::vector<QrCode> read_qr(const std::uint8_t*, int, int) { return {}; }
bool render_qr(const std::string&, int, std::vector<std::uint8_t>&, int&) { return false; }
#endif

// --- Text --------------------------------------------------------------------

TextScript text_script(const std::string& utf8) {
    std::size_t cjk = 0;
    std::size_t latin = 0;
    std::size_t kana_hangul = 0;
    for (std::size_t i = 0; i < utf8.size();) {
        const std::uint32_t cp = next_code_point(utf8, i);
        if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF)) {
            ++cjk;
        } else if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0xAC00 && cp <= 0xD7AF) ||
                   (cp >= 0x1100 && cp <= 0x11FF)) {
            ++kana_hangul;
        } else if ((cp | 0x20) >= 'a' && (cp | 0x20) <= 'z') {
            ++latin;
        } else if (cp >= 0x00C0 && cp <= 0x024F) {
            ++latin;  // accented Latin (ä, é, ß)
        }
    }
    if (kana_hangul > 0) return TextScript::foreign;
    if (cjk == 0 && latin >= 3) return TextScript::foreign;  // "Exit", "PLEASE DO NOT TOUCH"
    if (latin >= 6 && latin >= cjk * 2) return TextScript::foreign;
    if (cjk > 0) return latin >= 3 ? TextScript::brand : TextScript::chinese;
    if (latin > 0) return TextScript::brand;  // one or two letters
    return TextScript::none;
}

// --- Actions -----------------------------------------------------------------

const char* action_name(GlassesAction action) {
    switch (action) {
        case GlassesAction::none: return "none";
        case GlassesAction::hazard_alert: return "hazard_alert";
        case GlassesAction::scan_pay: return "scan_pay";
        case GlassesAction::open_link: return "open_link";
        case GlassesAction::translate: return "translate";
        case GlassesAction::read_text: return "read_text";
        case GlassesAction::describe: return "describe";
        case GlassesAction::order_menu: return "order_menu";
    }
    return "none";
}

GlassesAction intent_of(const std::string& u) {
    if (contains_any(u, {"扫码", "扫一下", "扫一扫", "付款", "支付", "付钱", "买单"})) {
        return GlassesAction::scan_pay;
    }
    if (contains_any(u, {"翻译", "什么意思", "translate"})) return GlassesAction::translate;
    if (contains_any(u, {"读一下", "念一下", "写的什么", "写着什么", "上面写"})) {
        return GlassesAction::read_text;
    }
    return GlassesAction::none;
}

ActionDecision decide_action_impl(const SceneResult& scene, const std::string& utterance);

ActionDecision decide_action(const SceneResult& scene, const std::string& utterance) {
    ActionDecision d = decide_action_impl(scene, utterance);
    if (!scene.text.empty() && scene.text_at &&
        (d.action == GlassesAction::translate || d.action == GlassesAction::read_text)) {
        d.anchored = true;
        d.anchor_x = scene.text_x;
        d.anchor_y = scene.text_y;
    }
    return d;
}

ActionDecision decide_action_impl(const SceneResult& scene, const std::string& utterance) {
    ActionDecision d;
    QrCode qr;
    qr.text = scene.qr;
    qr.kind = classify_qr(scene.qr);
    const bool has_qr = !scene.qr.empty();
    const TextScript script = text_script(scene.text);

    const GlassesAction intent = intent_of(utterance);
    if (intent == GlassesAction::scan_pay) {
        if (has_qr) {
            d.action = qr.kind == QrKind::payment ? GlassesAction::scan_pay
                       : qr.kind == QrKind::menu  ? GlassesAction::order_menu
                                                  : GlassesAction::open_link;
            d.payload = scene.qr;
            d.why = "用户要扫码，画面里有" + describe_qr(qr);
        } else {
            d.missing = "没看到二维码，请把码放在正前方";
        }
        return d;
    }
    if (intent == GlassesAction::translate || intent == GlassesAction::read_text) {
        if (scene.text.empty()) {
            return d;  // nothing to read in view: the agent may know what is meant
        }
        // "读一下" on foreign text still needs a translation to be useful.
        d.action = intent == GlassesAction::translate || script == TextScript::foreign
                       ? GlassesAction::translate
                       : GlassesAction::read_text;
        d.payload = scene.text;
        d.why = "用户要求";
        return d;
    }
    if (!utterance.empty()) {
        return d;  // a plain question: the agent answers it
    }

    // A tap: classify the scene (domain -> kind) and act on its kind.
    const ScenePath p = classify_scene(scene);
    if (has_qr && qr.kind == QrKind::menu) {  // a table code: open the menu on the glasses
        d.action = GlassesAction::order_menu;
        d.payload = scene.qr;
        d.why = "二维码：" + describe_qr(qr);
        d.path = p.path();
        return d;
    }
    d = action_for(p, scene);
    d.path = p.path();
    d.refine = p.next != ScenePath::Next::done;
    return d;
}

}  // namespace agent::glasses
