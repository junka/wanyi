// Host (macOS) tests for the iOS bridge: drives AGTAgent end to end with
// the offline stub backend, and the NSURLSession Claude engine against a
// loopback HTTP server. Run with ctest on a Mac (target apple_bridge_tests).

#import "AGTAgent.h"
#include "workout_link.hpp"

#include "apple_claude_inference.hpp"
#include "apple_model_router.hpp"
#include "link_codec.hpp"
#include "link_endpoint.hpp"
#include "link_rpc.hpp"
#include "pairing_store.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,     \
                         __LINE__, #cond);                                 \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

@interface Recorder : NSObject <AGTAgentDelegate>
@property (nonatomic, strong) NSMutableArray<AGTResponse*>* responses;
@property (nonatomic, strong) NSMutableArray<AGTToolCall*>* approvals;
@property (nonatomic, strong) NSMutableArray<NSString*>* traces;
@property (nonatomic, strong) NSMutableArray<AGTGlassesEvent*>* glasses;
@property (nonatomic) AGTAgentState state;
@property (nonatomic) AGTLinkState linkState;
@end

@implementation Recorder
- (instancetype)init {
    if ((self = [super init])) {
        _responses = [NSMutableArray array];
        _approvals = [NSMutableArray array];
        _traces = [NSMutableArray array];
        _glasses = [NSMutableArray array];
    }
    return self;
}
- (void)agent:(AGTAgent*)agent didChangeLink:(AGTLinkStatus*)status {
    self.linkState = status.state;
}
- (void)agent:(AGTAgent*)agent didReceiveGlassesEvent:(AGTGlassesEvent*)event {
    [self.glasses addObject:event];
}
- (void)agent:(AGTAgent*)agent didPublishResponse:(AGTResponse*)response {
    [self.responses addObject:response];
}
- (void)agent:(AGTAgent*)agent didChangeState:(AGTAgentState)state {
    self.state = state;
}
- (void)agent:(AGTAgent*)agent didRequestApproval:(AGTToolCall*)call {
    [self.approvals addObject:call];
}
- (void)agent:(AGTAgent*)agent didTrace:(NSString*)line {
    [self.traces addObject:line];
}
@end

// Spin the main run loop (delegate callbacks arrive there) until done().
static bool RunUntil(bool (^done)(void), double seconds = 5.0) {
    NSDate* deadline = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while (!done()) {
        if ([deadline timeIntervalSinceNow] < 0) {
            return false;
        }
        [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode
                              beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    }
    return true;
}

static void TestStubConversation() {
    Recorder* recorder = [Recorder new];
    AGTAgentConfiguration* config = [AGTAgentConfiguration new];
    AGTAgent* agent = [[AGTAgent alloc] initWithConfiguration:config];
    agent.delegate = recorder;
    NSError* error = nil;
    CHECK([agent start:&error]);
    CHECK([agent.backendDescription containsString:@"Stub"]);

    const uint32_t first = [agent sendText:@"hello" options:nil error:&error];
    CHECK(first != 0);
    CHECK(RunUntil(^{ return recorder.responses.count >= 1; }));
    CHECK(recorder.responses.firstObject.eventId == first);
    CHECK(!recorder.responses.firstObject.isError);
    CHECK(recorder.responses.firstObject.taskId != 0);
    CHECK(recorder.traces.count > 0);

    // The stub turns "tool:<x>" into an echo tool call; its result is the reply.
    [agent sendText:@"tool:ping" options:nil error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 2; }));
    CHECK([recorder.responses[1].text isEqualToString:@"tool: ping"]);

    // Sensor events are answered by the local rule engine.
    [agent sendSensor:AGTSensorWakeWord value:nil error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 3; }));
    CHECK([recorder.responses[2].text isEqualToString:@"我在，请说"]);

    // A new task suspends the first; both are listed, active first.
    AGTSendOptions* options = [AGTSendOptions new];
    options.route = AGTRouteNewTask;
    [agent sendText:@"second task" options:options error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 4; }));
    CHECK(recorder.responses[3].taskId != recorder.responses[0].taskId);
    __block NSArray<AGTTask*>* tasks = nil;
    [agent fetchTasks:^(NSArray<AGTTask*>* result) { tasks = result; }];
    CHECK(RunUntil(^{ return tasks != nil; }));
    CHECK(tasks.count == 2);
    CHECK(tasks.firstObject.active);
    CHECK(tasks.firstObject.taskId == recorder.responses[3].taskId);
    CHECK(RunUntil(^{ return recorder.state == AGTAgentStateIdle; }));

    // Input validation happens before the core sees anything.
    NSString* tooLong = [@"" stringByPaddingToLength:AGTAgent.maxMessageBytes + 1
                                          withString:@"x"
                                     startingAtIndex:0];
    error = nil;
    CHECK([agent sendText:tooLong options:nil error:&error] == 0);
    CHECK(error.code == 2);
    error = nil;
    CHECK([agent sendText:@"   " options:nil error:&error] == 0);
    CHECK(error.code == 1);

    [agent stop];
    CHECK([agent sendText:@"after stop" options:nil error:&error] == 0);
}

static void TestSensorRules() {
    AGTAgentConfiguration* config = [AGTAgentConfiguration new];
    config.sensorRules.gestureReply = @"wave";
    config.sensorRules.thresholdLimit = 30;
    Recorder* recorder = [Recorder new];
    AGTAgent* agent = [[AGTAgent alloc] initWithConfiguration:config];
    agent.delegate = recorder;
    NSError* error = nil;
    CHECK([agent start:&error]);

    [agent sendSensor:AGTSensorGesture value:nil error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 1; }));
    CHECK([recorder.responses[0].text isEqualToString:@"wave"]);

    // Within the limit: a local reply, no tool.
    [agent sendSensor:AGTSensorThreshold value:@"25" error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 2; }));
    CHECK([recorder.responses[1].text containsString:@"正常"]);

    // Past the limit: sensor_alert runs with the reading and the limit.
    [agent sendSensor:AGTSensorThreshold value:@"31.5" error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 3; }));
    CHECK([recorder.responses[2].text containsString:@"alert:"]);
    CHECK([recorder.responses[2].text containsString:@"31.5"]);

    [agent sendSensor:AGTSensorThreshold value:@"abc" error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 4; }));
    CHECK([recorder.responses[3].text containsString:@"无效"]);

    // Rules change while running; the next event uses them.
    AGTSensorRules* rules = [AGTSensorRules new];
    rules.wakeReply = @"hi";
    rules.thresholdLimit = 10;
    rules.alertAbove = NO;
    [agent updateSensorRules:rules];
    [agent sendSensor:AGTSensorWakeWord value:@"你好" error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 5; }));
    CHECK([recorder.responses[4].text isEqualToString:@"hi"]);
    [agent sendSensor:AGTSensorThreshold value:@"25" error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 6; }));
    CHECK([recorder.responses[5].text containsString:@"正常"]);
    [agent sendSensor:AGTSensorThreshold value:@"5" error:&error];
    CHECK(RunUntil(^{ return recorder.responses.count >= 7; }));
    CHECK([recorder.responses[6].text containsString:@"低于"]);
    [agent stop];
}

static void TestPersistenceAcrossRestart() {
    NSString* path = [NSTemporaryDirectory()
        stringByAppendingPathComponent:[NSString stringWithFormat:@"bridge-%d.db", getpid()]];
    AGTAgentConfiguration* config = [AGTAgentConfiguration new];
    config.databasePath = path;
    uint32_t task_id = 0;
    {
        Recorder* recorder = [Recorder new];
        AGTAgent* agent = [[AGTAgent alloc] initWithConfiguration:config];
        agent.delegate = recorder;
        CHECK([agent start:nil]);
        CHECK(agent.storageWarning == nil);
        [agent sendText:@"remember me" options:nil error:nil];
        CHECK(RunUntil(^{ return recorder.responses.count >= 1; }));
        task_id = recorder.responses.firstObject.taskId;
        [agent stop];
    }
    {
        AGTAgent* agent = [[AGTAgent alloc] initWithConfiguration:config];
        CHECK([agent start:nil]);
        __block NSArray<AGTTask*>* tasks = nil;
        [agent fetchTasks:^(NSArray<AGTTask*>* result) { tasks = result; }];
        CHECK(RunUntil(^{ return tasks != nil; }));
        CHECK(tasks.count == 1 && tasks.firstObject.active &&
              tasks.firstObject.taskId == task_id);
        __block int erased = -1;
        [agent eraseTask:task_id completion:^(BOOL ok) { erased = ok; }];
        CHECK(RunUntil(^{ return erased != -1; }));
        CHECK(erased == 1);
        [agent stop];
    }
    for (NSString* suffix in @[ @"", @"-wal", @"-shm" ]) {
        [[NSFileManager defaultManager]
            removeItemAtPath:[path stringByAppendingString:suffix]
                       error:nil];
    }
}

// One-shot HTTP server on 127.0.0.1 that answers every request with body.
class LoopbackServer {
public:
    explicit LoopbackServer(std::string body) : body_(std::move(body)) {
        fd_ = socket(AF_INET, SOCK_STREAM, 0);
        int yes = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        socklen_t len = sizeof(addr);
        getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        listen(fd_, 4);
        thread_ = std::thread([this] { serve(); });
    }
    ~LoopbackServer() {
        stop_ = true;
        shutdown(fd_, SHUT_RDWR);
        close(fd_);
        thread_.join();
    }
    int port() const { return port_; }
    const std::string& last_request() const { return request_; }

private:
    void serve() {
        while (!stop_) {
            int client = accept(fd_, nullptr, nullptr);
            if (client < 0) {
                return;
            }
            std::string request;
            char buffer[4096];
            // Read headers, then Content-Length bytes of body.
            std::size_t need = std::string::npos;
            while (need == std::string::npos || request.size() < need) {
                ssize_t n = recv(client, buffer, sizeof(buffer), 0);
                if (n <= 0) break;
                request.append(buffer, static_cast<std::size_t>(n));
                const std::size_t end = request.find("\r\n\r\n");
                if (need == std::string::npos && end != std::string::npos) {
                    std::size_t length = 0;
                    const std::size_t at = request.find("ontent-Length: ");
                    if (at != std::string::npos) {
                        length = std::strtoul(request.c_str() + at + 15, nullptr, 10);
                    }
                    need = end + 4 + length;
                }
            }
            request_ = request;
            const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                         "Content-Length: " + std::to_string(body_.size()) +
                                         "\r\nConnection: close\r\n\r\n" + body_;
            send(client, response.data(), response.size(), 0);
            close(client);
        }
    }

    std::string body_;
    std::string request_;
    int fd_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

static agent::PollStatus PollUntilDone(agent::apple::AppleClaudeInferenceEngine& engine,
                                       agent::RequestId id, agent::AgentDecision& decision) {
    for (int i = 0; i < 500; ++i) {
        const agent::PollStatus status = engine.poll(id, decision);
        if (status != agent::PollStatus::pending) {
            return status;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return agent::PollStatus::pending;
}

static void TestAppleClaudeEngine() {
    using namespace agent;
    LoopbackServer server(
        R"({"id":"msg_1","type":"message","role":"assistant","stop_reason":"tool_use",)"
        R"("content":[{"type":"tool_use","id":"toolu_1","name":"echo","input":{"text":"hi"}}]})");
    claude::ClaudeConfig config;
    config.api_key = "test-key";
    config.base_url = "http://127.0.0.1:" + std::to_string(server.port());
    std::atomic<int> wakes{0};
    apple::AppleClaudeInferenceEngine engine(config, [&wakes] { ++wakes; });

    InferenceRequest request;
    request.event.text.assign("echo hi");
    RequestId id = 0;
    CHECK(engine.submit(request, id));
    AgentDecision decision;
    CHECK(PollUntilDone(engine, id, decision) == PollStatus::ready);
    CHECK(decision.kind == DecisionKind::call_tool);
    CHECK(decision.tool_name.equals("echo"));
    CHECK(decision.tool_args.equals("hi"));
    CHECK(decision.continuation != 0);
    CHECK(wakes.load() >= 1);
    const std::string& sent = server.last_request();
    CHECK(sent.find("POST /v1/messages") == 0);
    CHECK(sent.find("x-api-key: test-key") != std::string::npos);
    CHECK(sent.find(std::string("anthropic-version: ") + claude::kAnthropicVersion) !=
          std::string::npos);
    // A finished request id is gone.
    CHECK(engine.poll(id, decision) == PollStatus::failed);

    // A tool step whose recorded turn is unknown must fail the submit.
    InferenceRequest step = request;
    step.steps.count = 1;
    step.steps.items[0].continuation = 999;
    CHECK(!engine.submit(step, id));

    // Transport failure is reported, never a fabricated reply.
    claude::ClaudeConfig dead = config;
    dead.base_url = "http://127.0.0.1:1";
    apple::AppleClaudeInferenceEngine refused(dead);
    CHECK(refused.submit(request, id));
    CHECK(PollUntilDone(refused, id, decision) == PollStatus::failed);
    CHECK(refused.last_error().find("transport") == 0);

    claude::ClaudeConfig keyless = config;
    keyless.api_key.clear();
    apple::AppleClaudeInferenceEngine no_key(keyless);
    CHECK(!no_key.submit(request, id));
    CHECK(no_key.last_error().find("test-key") == std::string::npos);
}

static agent::PollStatus PollRouteUntilDone(agent::apple::AppleModelTaskRouter& router,
                                            agent::RequestId id, agent::TaskRouteDecision& decision) {
    for (int i = 0; i < 500; ++i) {
        const agent::PollStatus status = router.poll(id, decision);
        if (status != agent::PollStatus::pending) {
            return status;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return agent::PollStatus::pending;
}

// The router asks the model and maps its JSON; failures fall back to
// continuing the active task instead of failing the turn.
static void TestAppleTaskRouter() {
    using namespace agent;
    LoopbackServer server(
        R"({"stop_reason":"end_turn","content":[{"type":"text","text":)"
        R"("{\"action\":\"resume\",\"task_id\":3,\"title\":\"\",\"clarification\":\"\"}"}]})");
    claude::RouterConfig config;
    config.api_key = "test-key";
    config.base_url = "http://127.0.0.1:" + std::to_string(server.port());
    apple::AppleModelTaskRouter router(config);

    TaskRouteRequest request;
    request.event.text.assign("back to the trip");
    request.has_active_task = true;
    request.active_task.id = 7;
    request.suspended_tasks.count = 1;
    request.suspended_tasks.items[0].id = 3;
    request.suspended_tasks.items[0].title.assign("trip");

    RequestId id = 0;
    TaskRouteDecision decision;
    CHECK(router.submit(request, id));
    CHECK(PollRouteUntilDone(router, id, decision) == PollStatus::ready);
    CHECK(decision.action == TaskRouteAction::resume_task && decision.task_id == 3);
    CHECK(router.fallbacks() == 0);
    const std::string sent = server.last_request();
    CHECK(sent.find("claude-haiku-5-5") != std::string::npos);
    CHECK(sent.find("json_schema") != std::string::npos);
    CHECK(sent.find("x-api-key: test-key") != std::string::npos);

    // Unreachable server: the turn continues the active task.
    claude::RouterConfig offline = config;
    offline.base_url = "http://127.0.0.1:1";
    apple::AppleModelTaskRouter dead(offline);
    CHECK(dead.submit(request, id));
    CHECK(PollRouteUntilDone(dead, id, decision) == PollStatus::ready);
    CHECK(decision.action == TaskRouteAction::continue_active);
    CHECK(dead.fallbacks() == 1);
    CHECK(dead.last_error().find("transport") != std::string::npos);

    // The first message is routed locally, with no request.
    TaskRouteRequest first;
    first.event.text.assign("hello");
    CHECK(dead.submit(first, id));
    CHECK(dead.poll(id, decision) == PollStatus::ready);
    CHECK(decision.action == TaskRouteAction::new_task);
    CHECK(dead.fallbacks() == 1);
}

// Images sent with a message reach the Claude request as image blocks.
static void TestAgentImages() {
    LoopbackServer server(
        R"({"id":"msg_2","type":"message","role":"assistant","stop_reason":"end_turn",)"
        R"("content":[{"type":"text","text":"a red square"}]})");
    AGTAgentConfiguration* config = [AGTAgentConfiguration new];
    config.apiKey = @"test-key";
    config.baseURL = [NSString stringWithFormat:@"http://127.0.0.1:%d", server.port()];
    Recorder* recorder = [Recorder new];
    AGTAgent* agent = [[AGTAgent alloc] initWithConfiguration:config];
    agent.delegate = recorder;
    NSError* error = nil;
    CHECK([agent start:&error]);
    CHECK(agent.supportsImages);

    const unsigned char jpeg[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x01, 0x02};
    NSData* image = [NSData dataWithBytes:jpeg length:sizeof(jpeg)];
    const uint32_t id = [agent sendText:@"[图片] 这是什么" images:@[ image ] options:nil error:&error];
    CHECK(id != 0);
    CHECK(RunUntil(^{ return recorder.responses.count >= 1; }));
    CHECK([recorder.responses[0].text isEqualToString:@"a red square"]);
    const std::string request = server.last_request();
    CHECK(request.find("\"media_type\":\"image/jpeg\"") != std::string::npos);
    CHECK(request.find([[image base64EncodedStringWithOptions:0] UTF8String]) != std::string::npos);

    // Formats other than JPEG/PNG and too many images are refused up front.
    const unsigned char gif[] = {'G', 'I', 'F', '8', '9', 'a'};
    error = nil;
    CHECK([agent sendText:@"x" images:@[ [NSData dataWithBytes:gif length:sizeof(gif)] ]
                  options:nil error:&error] == 0);
    CHECK(error.code == 6);
    NSMutableArray<NSData*>* many = [NSMutableArray array];
    for (NSUInteger i = 0; i <= AGTAgent.maxImages; ++i) [many addObject:image];
    error = nil;
    CHECK([agent sendText:@"x" images:many options:nil error:&error] == 0);
    CHECK(error.code == 6);
    [agent stop];

    // The stub backend accepts the message but cannot see images.
    AGTAgent* stub = [[AGTAgent alloc] initWithConfiguration:[AGTAgentConfiguration new]];
    CHECK([stub start:&error]);
    CHECK(!stub.supportsImages);
    [stub stop];
}

// An OpenAI-compatible provider (DeepSeek here) answers through the same
// bridge; the key goes in a Bearer header and images are off without vision.
static void TestOpenAIProvider() {
    LoopbackServer server(
        R"({"id":"c1","object":"chat.completion","choices":[{"index":0,"finish_reason":"stop",)"
        R"("message":{"role":"assistant","content":"你好，我是 DeepSeek"}}]})");
    AGTAgentConfiguration* config = [AGTAgentConfiguration new];
    config.api = AGTModelAPIOpenAICompatible;
    config.providerName = @"DeepSeek";
    config.apiKey = @"test-key";
    config.model = @"deepseek-chat";
    config.routerModel = @"deepseek-chat";
    config.baseURL = [NSString stringWithFormat:@"http://127.0.0.1:%d/v1", server.port()];
    Recorder* recorder = [Recorder new];
    AGTAgent* agent = [[AGTAgent alloc] initWithConfiguration:config];
    agent.delegate = recorder;
    NSError* error = nil;
    CHECK([agent start:&error]);
    CHECK([agent.backendDescription isEqualToString:@"DeepSeek (deepseek-chat)"]);
    CHECK(!agent.supportsImages);
    CHECK([agent sendText:@"你好" options:nil error:&error] != 0);
    CHECK(RunUntil(^{ return recorder.responses.count >= 1; }));
    CHECK(recorder.responses.count >= 1 &&
          [recorder.responses[0].text isEqualToString:@"你好，我是 DeepSeek"]);
    const std::string request = server.last_request();
    CHECK(request.find("POST /v1/chat/completions") == 0);
    CHECK(request.find("Bearer test-key") != std::string::npos);
    CHECK(request.find("\"model\":\"deepseek-chat\"") != std::string::npos);
    [agent stop];

    // A local server needs no key.
    AGTAgentConfiguration* local = [AGTAgentConfiguration new];
    local.api = AGTModelAPIOpenAICompatible;
    local.requiresAPIKey = NO;
    local.model = @"qwen2.5";
    local.baseURL = config.baseURL;
    AGTAgent* ollama = [[AGTAgent alloc] initWithConfiguration:local];
    CHECK([ollama start:&error]);
    CHECK([ollama.backendDescription hasSuffix:@"(qwen2.5)"]);
    [ollama stop];
}

// The phone links with glasses (a SoC endpoint in this test): it pairs with
// the code, answers the glasses' inference calls with its own backend, and
// reports what the glasses heard and showed.
static void TestGlassesLink() {
    using namespace agent;
    link::MemoryPairingStore soc_store;
    link::LinkConfig soc_config;
    soc_config.role = link::LinkRole::soc;
    soc_config.device_id = "soc-bridge";
    soc_config.device_name = "测试眼镜";
    soc_config.port = 0;
    soc_config.pairings = &soc_store;
    soc_config.pair_code = "246810";
    link::LinkEndpoint soc(soc_config);
    std::string link_error;
    CHECK(soc.start(link_error));
    link::LinkRemote remote(soc, 5000);

    AGTAgentConfiguration* config = [AGTAgentConfiguration new];
    config.linkEnabled = YES;
    config.linkHost = @"127.0.0.1";
    config.linkPort = soc.status().port;
    config.linkPairCode = @"246810";
    config.deviceId = @"phone-bridge";
    config.deviceName = @"测试手机";
    Recorder* recorder = [Recorder new];
    AGTAgent* agent = [[AGTAgent alloc] initWithConfiguration:config];
    agent.delegate = recorder;
    NSError* error = nil;
    CHECK([agent start:&error]);
    CHECK(agent.linkWarning == nil);
    CHECK(RunUntil(^{ return recorder.linkState == AGTLinkStateConnected; }));
    CHECK([agent.linkStatus.peerName isEqualToString:@"测试眼镜"]);
    CHECK(soc.status().peer_name == "测试手机");

    // What the glasses heard and showed appears on the phone.
    AgentEvent heard;
    heard.id = 7;
    heard.text.assign("导航到公司");
    soc.send(link::soc_event_frame(heard));
    AgentResponse shown;
    shown.event_id = 7;
    shown.task_id = 2;
    shown.text.assign("已开始导航");
    soc.send(link::soc_response_frame(shown));
    CHECK(RunUntil(^{ return recorder.glasses.count >= 2; }));
    CHECK(recorder.glasses.count >= 2 && recorder.glasses[0].kind == AGTGlassesEventInput &&
          [recorder.glasses[0].text isEqualToString:@"导航到公司"] &&
          recorder.glasses[1].kind == AGTGlassesEventReply &&
          [recorder.glasses[1].text isEqualToString:@"已开始导航"] &&
          recorder.glasses[1].taskId == 2);

    // The glasses ask the phone's model (the offline stub here).
    InferenceRequest request;
    request.event.id = 8;
    request.event.text.assign("眼镜你好");
    std::string body;
    link::write_inference_request(body, request);
    std::uint32_t call = 0;
    CHECK(remote.call("infer", body, call));
    __block std::string frame;
    __block std::string call_error;
    __block link::LinkRemote::CallState state = link::LinkRemote::CallState::pending;
    link::LinkRemote* remote_ptr = &remote;
    CHECK(RunUntil(^{
        remote_ptr->pump({});
        state = remote_ptr->take(call, frame, call_error);
        return state != link::LinkRemote::CallState::pending;
    }));
    CHECK(state == link::LinkRemote::CallState::ok);
    CHECK(frame.find("Linux demo: 眼镜你好") != std::string::npos);

    // Input typed on the phone for the glasses.
    CHECK([agent sendTextToGlasses:@"打开相机"]);
    __block bool got_input = false;
    link::LinkEndpoint* soc_ptr = &soc;
    CHECK(RunUntil(^{
        link::LinkMessage message;
        while (soc_ptr->receive(message)) {
            AgentEvent event;
            std::string err;
            got_input = got_input || (message.type == "soc_input" &&
                                      link::read_soc_input(message.json, event, err) &&
                                      event.text.equals("打开相机"));
        }
        return got_input;
    }));

    // "开始跑步" said to the glasses reaches the phone; the phone's workout
    // updates reach the glasses.
    soc.send(link::soc_action_frame("workout", "start"));
    CHECK(RunUntil(^{
        for (AGTGlassesEvent* e in recorder.glasses) {
            if (e.kind == AGTGlassesEventAction && [e.actionKind isEqualToString:@"workout"] &&
                [e.text isEqualToString:@"start"]) return true;
        }
        return false;
    }));
    AGTWorkoutFrame* run = [AGTWorkoutFrame new];
    run.seconds = 312;
    run.meters = 1004.6;
    run.paceSeconds = 305;
    run.heartRate = 152;
    run.heartRateAge = 1;
    run.backdrop = AGTRunBackdropNav;
    CHECK([agent sendWorkoutToGlasses:run]);
    __block link::WorkoutMsg got_run;
    __block bool got_workout = false;
    CHECK(RunUntil(^{
        link::LinkMessage message;
        while (soc_ptr->receive(message)) {
            link::json::Value v;
            std::string err;
            got_workout = got_workout || (message.type == "workout" && link::json::parse(message.json, v, err) &&
                                          link::read_workout(v, got_run));
        }
        return got_workout;
    }));
    CHECK(got_run.meters == 1005 && got_run.hr == 152 && got_run.pace_s == 305 &&
          got_run.view == link::RunBackdrop::nav && got_run.state == link::WorkoutState::run);
    [agent stop];
    CHECK(RunUntil(^{ return soc_ptr->status().state == link::LinkState::listening; }));
    soc.stop();
}

int main() {
    @autoreleasepool {
        TestStubConversation();
        TestSensorRules();
        TestPersistenceAcrossRestart();
        TestAppleClaudeEngine();
        TestAgentImages();
        TestAppleTaskRouter();
        TestOpenAIProvider();
        TestGlassesLink();
    }
    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("apple bridge tests passed\n");
    return 0;
}
