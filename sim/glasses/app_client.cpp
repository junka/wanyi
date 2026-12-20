// The app's side of the process boundary (docs/app-host.md §12, step 2).
//
// This is the runtime inside the app's own process. It is the mirror of
// app_process.cpp: it reads the host's calls, turns them into the SocApp
// callbacks, and answers the app's SocContext calls with requests back to the
// host. The app itself never sees a socket -- it sees the same SocApp and
// SocContext it sees in-process.
//
// The loop is single-threaded and blocking on purpose: the host sends one call
// and waits for one reply, so the app can be a plain synchronous program with
// no event loop of its own.

#include "app_client.hpp"

#include "app_ipc.hpp"
#include "card_frame.hpp"

#include <cstdio>
#include <set>
#include <cstring>
#include <vector>

namespace agent::glasses {
namespace {

void default_log(const char* text) {
    std::fprintf(stderr, "[app] %s\n", text);
}

// The app's SocContext: every call is a message to the host, and the host's
// answer comes back inline (the host is blocked inside this app's callback, so
// it is serving exactly this channel).
class ClientContext final : public SocContext {
public:
    ClientContext(appipc::Channel& channel, SimTime now) : channel_(channel), now_(now) {}

    void set_grant(const agent::claude::json::Value& hello);
    void revoke(const std::string& cap) {
        caps_.erase(cap);
        if (cap == capability::kCameraFrames) {
            cached_.reset();
            ring_ = nullptr;
        }
    }
    void note_status(appipc::Message& reply) const {
        if (reply.boolean("ok", true)) {
            status_ = CallStatus::ok;
        } else {
            status_ = reply.text("error") == "denied" ? CallStatus::denied : CallStatus::failed;
        }
    }
    bool granted(const char* cap) const override { return caps_.count(cap) != 0; }
    CallStatus last_status() const override { return status_; }

    void set_now(SimTime now) { now_ = now; }
    void set_head(const HeadInput& head) { head_ = head; }
    void set_camera(appipc::SharedRing* ring, std::uint32_t w, std::uint32_t h) {
        ring_ = ring;
        w_ = w;
        h_ = h;
    }

    SimTime now() const override { return now_; }
    HeadInput head_input() const override { return head_; }
    float ambient_light() const override;
    FramePtr camera_frame() const override;
    void show(const std::string& text) override { oneway("show", text); }
    void speak(const std::string& text) override { oneway("speak", text); }
    std::uint32_t ask(const std::string& text, Escalation where) override;
    void keep_awake(SimTime ms) override;
    std::string utterance() const override { return ask_text("utterance"); }
    std::string claim_utterance() override { return ask_text("claim_utterance"); }
    std::string take_utterance() override { return ask_text("claim_utterance"); }
    bool phone_connected() const override { return ask_bool("phone_connected"); }
    bool can_see_locally(VlmTask task) const override { return ask_vision("can_see_locally", task); }
    bool can_see_in_cloud(VlmTask task) const override { return ask_vision("can_see_in_cloud", task); }
    VisionSide vision_side(VlmTask task) const override { return ask_vision_side(task); }
    void log(const std::string& text) override { oneway("log", text); }
    bool hand_off(const std::string& kind, const std::string& payload) override;
    void show_card(HudLayer layer, HudCard card) override;
    void clear_card(HudLayer layer) override;
    const SensorReading* sensor(const std::string& id) const override;
    void release_focus() override;

private:
    void oneway(const char* op, const std::string& text);
    // Sends a capability call by name; records the host's ok/denied ruling in
    // status_ (used by callers that need only the status).
    bool call_op(const std::string& json, appipc::Message& reply) const {
        return call(json, reply);
    }
    std::set<std::string> caps_;
    mutable CallStatus status_ = CallStatus::ok;
    std::string ask_text(const char* op) const;
    bool ask_bool(const char* op) const;
    bool ask_vision(const char* op, VlmTask task) const;
    VisionSide ask_vision_side(VlmTask task) const;
    // Sends a call and waits for its reply. Returns false when the channel is
    // gone (the host is shutting the app down).
    bool call(const std::string& json, appipc::Message& reply) const;

    appipc::Channel& channel_;
    SimTime now_ = 0;
    HeadInput head_;
    appipc::SharedRing* ring_ = nullptr;
    std::uint32_t w_ = 0;
    std::uint32_t h_ = 0;
    mutable FramePtr cached_;
    mutable SimTime cached_at_ = 0;
    mutable SensorReading sensor_snapshot_;
};

void ClientContext::oneway(const char* op, const std::string& text) {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", op);
    appipc::append_member(json, "text", text);
    json += '}';
    appipc::Frame frame;
    frame.type = appipc::MsgType::call;
    frame.flags = appipc::kFlagOneway;
    frame.json = std::move(json);
    std::string error;
    (void)channel_.send(frame, error);
}

bool ClientContext::call(const std::string& json, appipc::Message& reply) const {
    appipc::Frame frame;
    frame.type = appipc::MsgType::call;
    frame.json = json;
    std::string error;
    if (!channel_.send(frame, error)) return false;
    // The host answers within its callback budget; a longer wait means the host
    // is gone, which the next read in the loop will confirm.
    appipc::Frame answer;
    if (!channel_.recv(answer, 5000, error)) return false;
    if (!appipc::parse_message(answer, reply)) return false;
    note_status(reply);
    return true;
}

std::string ClientContext::ask_text(const char* op) const {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", op);
    json += '}';
    appipc::Message reply;
    if (!call(json, reply)) return {};
    return reply.text("text");
}

bool ClientContext::ask_bool(const char* op) const {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", op);
    json += '}';
    appipc::Message reply;
    return call(json, reply) && reply.boolean("ok", true) && reply.boolean("value", false);
}

bool ClientContext::ask_vision(const char* op, VlmTask task) const {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", op);
    appipc::append_number(json, "task", static_cast<double>(static_cast<int>(task)));
    json += '}';
    appipc::Message reply;
    if (!call(json, reply)) return false;
    const bool ok = reply.boolean("ok", true);
    if (!ok) {
        const CallStatus status = reply.text("error") == "denied" ? CallStatus::denied : CallStatus::failed;
        status_ = status;
        return false;
    }
    status_ = CallStatus::ok;
    return reply.boolean("value", false);
}

VisionSide ClientContext::ask_vision_side(VlmTask task) const {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", "vision_side");
    appipc::append_number(json, "task", static_cast<double>(static_cast<int>(task)));
    json += '}';
    appipc::Message reply;
    if (!call(json, reply) || !reply.boolean("ok", true)) return VisionSide::none;
    const int side = static_cast<int>(reply.number("value", 0));
    if (side < 0 || side > static_cast<int>(VisionSide::cloud)) return VisionSide::none;
    return static_cast<VisionSide>(side);
}

std::uint32_t ClientContext::ask(const std::string& text, Escalation where) {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", "ask");
    appipc::append_member(json, "text", text);
    appipc::append_number(json, "escalation", static_cast<double>(where));
    json += '}';
    appipc::Message reply;
    if (!call(json, reply)) return 0;
    if (!reply.boolean("ok", true)) return 0;
    return static_cast<std::uint32_t>(reply.number("id", 0));
}

void ClientContext::keep_awake(SimTime ms) {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", "keep_awake");
    appipc::append_number(json, "ms", static_cast<double>(ms));
    json += '}';
    appipc::Frame frame;
    frame.type = appipc::MsgType::call;
    frame.flags = appipc::kFlagOneway;
    frame.json = std::move(json);
    std::string error;
    (void)channel_.send(frame, error);
}

bool ClientContext::hand_off(const std::string& kind, const std::string& payload) {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", "hand_off");
    appipc::append_member(json, "kind", kind);
    appipc::append_member(json, "payload", payload);
    json += '}';
    appipc::Message reply;
    return call(json, reply) && reply.boolean("ok", true) && reply.boolean("value", false);
}

void ClientContext::show_card(HudLayer layer, HudCard card) {
    // The card crosses as the same bounded CardFrame the in-process host uses,
    // in the message's binary tail. A card that does not encode is a bug in
    // the app; the host refuses it either way, so it is not sent.
    CardFrame frame;
    frame.layer = layer;
    frame.card = std::move(card);
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!encode_card_frame(frame, bytes, error)) return;
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", "show_card");
    appipc::append_number(json, "layer", static_cast<double>(layer));
    json += '}';
    appipc::Frame message;
    message.type = appipc::MsgType::call;
    message.flags = appipc::kFlagOneway;
    message.json = std::move(json);
    message.binary = std::move(bytes);
    std::string send_error;
    (void)channel_.send(message, send_error);
}

void ClientContext::clear_card(HudLayer layer) {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", "clear_card");
    appipc::append_number(json, "layer", static_cast<double>(layer));
    json += '}';
    appipc::Frame frame;
    frame.type = appipc::MsgType::call;
    frame.flags = appipc::kFlagOneway;
    frame.json = std::move(json);
    std::string error;
    (void)channel_.send(frame, error);
}

void ClientContext::release_focus() {
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", "release_focus");
    json += '}';
    appipc::Frame frame;
    frame.type = appipc::MsgType::call;
    frame.flags = appipc::kFlagOneway;
    frame.json = std::move(json);
    std::string error;
    (void)channel_.send(frame, error);
}

const SensorReading* ClientContext::sensor(const std::string& id) const {
    if (!granted(capability::kSensorRead)) {
        status_ = CallStatus::denied;
        return nullptr;
    }
    std::string json = "{\"seq\":0";
    appipc::append_member(json, "op", "sensor");
    appipc::append_member(json, "id", id);
    json += '}';
    appipc::Message reply;
    if (!call(json, reply) || !reply.boolean("ok", true) || !reply.boolean("found", false)) {
        return nullptr;
    }
    sensor_snapshot_ = SensorReading{};
    sensor_snapshot_.id = id;
    sensor_snapshot_.t = static_cast<SimTime>(reply.number("t", 0));
    sensor_snapshot_.count = static_cast<std::uint8_t>(reply.number("count", 0));
    sensor_snapshot_.valid = true;
    return &sensor_snapshot_;
}

void ClientContext::set_grant(const agent::claude::json::Value& hello) {
    caps_.clear();
    const agent::claude::json::Value* caps = hello.get("caps");
    if (caps != nullptr && caps->kind == agent::claude::json::Value::Kind::array) {
        for (const agent::claude::json::Value& v : caps->array) {
            if (v.kind == agent::claude::json::Value::Kind::string) caps_.insert(v.string);
        }
    }
}

FramePtr ClientContext::camera_frame() const {
    if (!granted(capability::kCameraFrames)) return nullptr;
    if (ring_ == nullptr || !ring_->valid()) return nullptr;
    std::size_t size = 0;
    const std::uint8_t* slot = const_cast<appipc::SharedRing*>(ring_)->read(size);
    if (slot == nullptr) return cached_;
    const std::size_t need = static_cast<std::size_t>(w_) * static_cast<std::size_t>(h_) * 3;
    if (size < need) return cached_;
    auto frame = std::make_shared<Frame>();
    frame->width = static_cast<int>(w_);
    frame->height = static_cast<int>(h_);
    frame->t = now_;
    frame->rgb.assign(slot, slot + need);
    cached_ = frame;
    cached_at_ = now_;
    return cached_;
}

float ClientContext::ambient_light() const {
    const FramePtr frame = camera_frame();
    if (!frame || frame->rgb.empty()) return 0.5f;
    const std::vector<std::uint8_t>& rgb = frame->rgb;
    const std::size_t stride = 3 * 17;
    double sum = 0;
    std::size_t n = 0;
    for (std::size_t at = 0; at + 2 < rgb.size(); at += stride) {
        sum += 0.299 * rgb[at] + 0.587 * rgb[at + 1] + 0.114 * rgb[at + 2];
        ++n;
    }
    return n == 0 ? 0.5f : static_cast<float>(sum / (255.0 * static_cast<double>(n)));
}

// Turns the declared interests into the `wants` object of the ready message.
std::string interests_json(const SocApp::Interests& interests) {
    std::string out = ",\"wants\":{\"reasons\":[";
    for (std::size_t i = 0; i < interests.reasons.size(); ++i) {
        if (i > 0) out += ',';
        appipc::append_string_raw(out, reason_name(interests.reasons[i]));
    }
    out += "],\"labels\":[";
    for (std::size_t i = 0; i < interests.labels.size(); ++i) {
        if (i > 0) out += ',';
        appipc::append_string_raw(out, label_name(interests.labels[i]));
    }
    out += "],\"launch_words\":[";
    for (std::size_t i = 0; i < interests.launch_words.size(); ++i) {
        if (i > 0) out += ',';
        appipc::append_string_raw(out, interests.launch_words[i]);
    }
    out += "]}";
    return out;
}

}  // namespace

int run_app_process(SocApp& app, const AppProcessOptions& options) {
    const auto log = options.log != nullptr ? options.log : default_log;
    appipc::Channel channel(options.channel_fd);

    // The hello: the grant, and the ring's geometry. Before it, the app knows
    // nothing about what it may do -- which is the point.
    appipc::Frame hello;
    std::string error;
    if (!channel.recv(hello, -1, error)) {
        log(error.c_str());
        return 1;
    }
    appipc::Message grant;
    if (!appipc::parse_message(hello, grant) || hello.type != appipc::MsgType::hello) {
        log("no hello from the host");
        return 1;
    }
    HeadInput head;

    appipc::SharedRing camera_ring;
    const bool camera = grant.boolean("camera", false);
    if (camera) {
        appipc::SharedRing::Geometry geometry;
        geometry.slot_count = static_cast<std::uint32_t>(grant.number("camera_slots", 2));
        geometry.slot_bytes = static_cast<std::uint32_t>(grant.number("camera_w", 0)) *
                              static_cast<std::uint32_t>(grant.number("camera_h", 0)) * 3;
        // fd 4 is the ring the host dup2'd in (app_client.hpp's fd contract).
        constexpr int kCameraFd = 4;
        if (!camera_ring.attach(kCameraFd, geometry, /*writable=*/false, error)) {
            log(("camera ring: " + error).c_str());
            return 1;
        }
    }

    ClientContext ctx(channel, 0);
    ctx.set_grant(grant.root);
    ctx.set_camera(camera ? &camera_ring : nullptr,
                   static_cast<std::uint32_t>(grant.number("camera_w", 0)),
                   static_cast<std::uint32_t>(grant.number("camera_h", 0)));

    // ready: the app's name and what it wants. The host needs both before it
    // will dispatch anything, and it caches them (a frozen app cannot answer).
    const SocApp::Interests interests = app.describe();
    std::string ready_json = "{\"proto\":1";
    appipc::append_member(ready_json, "name", app.name());
    ready_json += interests_json(interests);
    ready_json += '}';
    appipc::Frame ready;
    ready.type = appipc::MsgType::ready;
    ready.json = std::move(ready_json);
    if (!channel.send(ready, error)) {
        log(("ready: " + error).c_str());
        return 1;
    }

    for (;;) {
        appipc::Frame frame;
        if (!channel.recv(frame, -1, error)) {
            // The host closed the channel: orderly shutdown, whatever it said.
            return 0;
        }
        if (frame.type == appipc::MsgType::bye) return 0;
        appipc::Message message;
        if (!appipc::parse_message(frame, message)) {
            log(message.error.c_str());
            return 1;
        }
        if (frame.type == appipc::MsgType::event) {
            // Out-of-band host events: a runtime revocation. The app sees it
            // through ctx.granted() (the host enforces regardless).
            if (message.text("event") == "grant_changed" && !message.boolean("granted", true)) {
                ctx.revoke(message.text("cap"));
            }
            continue;
        }
        if (frame.type != appipc::MsgType::call) {
            log("unexpected message from the host");
            return 1;
        }
        const std::string op = message.op();
        std::string extra;
        if (op == "tick") {
            ctx.set_now(static_cast<SimTime>(message.number("now", 0)));
            head.yaw_deg = static_cast<float>(message.number("yaw", 0));
            head.pitch_deg = static_cast<float>(message.number("pitch", 0));
            head.rate = static_cast<float>(message.number("rate", 0));
            head.still_ms = static_cast<SimTime>(message.number("still_ms", 0));
            ctx.set_head(head);
            app.on_tick(ctx.now(), ctx);
        } else if (op == "trigger") {
            Trigger trigger;
            trigger.reason = static_cast<TriggerReason>(static_cast<int>(message.number("reason", 0)));
            trigger.label = static_cast<Label>(static_cast<int>(message.number("label", 0)));
            trigger.score = static_cast<std::uint8_t>(message.number("score", 0));
            trigger.set_detail(message.text("detail").c_str());
            SceneResult scene;
            SceneResult* scene_ptr = nullptr;
            if (message.boolean("has_scene", false)) {
                scene.caption = message.text("caption");
                scene.name = message.text("name");
                scene.text = message.text("text");
                scene.confidence = static_cast<std::uint8_t>(message.number("confidence", 0));
                scene.text_x = static_cast<float>(message.number("text_x", 0.5));
                scene.text_y = static_cast<float>(message.number("text_y", 0.5));
                scene_ptr = &scene;
            }
            app.on_trigger(trigger, scene_ptr, ctx);
        } else if (op == "reply") {
            AgentResponse response;
            response.event_id = static_cast<std::uint32_t>(message.number("event_id", 0));
            const std::string text = message.text("text");
            response.text.assign(text.c_str(), text.size());
            response.is_error = message.boolean("is_error", false);
            const auto answered =
                static_cast<Escalation>(static_cast<int>(message.number("answered_by", 0)));
            extra = app.on_reply(response, answered, ctx) ? ",\"handled\":true" : ",\"handled\":false";
        } else if (op == "resume") {
            const auto why = static_cast<ResumeReason>(static_cast<int>(message.number("why", 0)));
            const auto away = static_cast<SimTime>(message.number("away_ms", 0));
            // In-process the app's reader is the host's SocStateReader; here the
            // bytes came across whole, so one over them is the app's reader.
            SocStateReader reader(message.frame.binary.empty() ? nullptr : message.frame.binary.data(),
                                  message.frame.binary.size());
            app.on_resume(why, reader, away);
        } else if (op == "suspend") {
            SocStateWriter writer;
            const bool saved = app.on_suspend(writer);
            extra = saved ? ",\"saved\":true" : ",\"saved\":false";
            if (saved && writer.size() > 0) {
                appipc::Frame answer;
                answer.type = appipc::MsgType::reply;
                answer.json = appipc::reply_payload(message.seq(), true, extra);
                answer.binary.assign(writer.data(), writer.data() + writer.size());
                if (!channel.send(answer, error)) return 1;
                continue;  // already answered
            }
        } else if (op == "wants_utterance") {
            extra = app.wants_utterance(message.text("text")) ? ",\"value\":true" : ",\"value\":false";
        } else {
            log(("unknown op: " + op).c_str());
            return 1;
        }
        appipc::Frame answer;
        answer.type = appipc::MsgType::reply;
        answer.json = appipc::reply_payload(message.seq(), true, extra);
        if (!channel.send(answer, error)) return 0;
    }
}

}  // namespace agent::glasses
