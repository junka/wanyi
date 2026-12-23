// Objective-C face of the portable agent core for Swift. No C++ types cross
// this header: Swift sees only Foundation types.
//
// Threading: AGTAgent owns one background thread that alone calls
// AgentCore::tick() and every other core method. Public methods may be
// called from any thread; they enqueue work for that thread. Delegate
// callbacks are delivered on the main queue.

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, AGTAgentState) {
    AGTAgentStateIdle,
    AGTAgentStateRouting,
    AGTAgentStateCompressing,
    AGTAgentStateInferring,
    AGTAgentStateNetwork,
    AGTAgentStateRunningTool,
    AGTAgentStateAwaitingApproval,
} NS_SWIFT_NAME(AgentState);

typedef NS_ENUM(NSInteger, AGTRoute) {
    // Let the task router decide (continue the active task by default).
    AGTRouteAutomatic,
    AGTRouteNewTask,
    // Resume AGTSendOptions.taskId.
    AGTRouteResumeTask,
} NS_SWIFT_NAME(AgentRoute);

typedef NS_ENUM(NSInteger, AGTSensor) {
    AGTSensorWakeWord,
    AGTSensorGesture,
    AGTSensorThreshold,
} NS_SWIFT_NAME(AgentSensor);

// How the local rule engine answers sensor events. Rules run on-device
// without the model; they can be changed while the agent runs.
NS_SWIFT_NAME(SensorRules)
@interface AGTSensorRules : NSObject <NSCopying>
// Reply to a wake word (default "我在，请说").
@property (nonatomic, copy) NSString *wakeReply;
// Reply to a gesture (default "收到手势").
@property (nonatomic, copy) NSString *gestureReply;
// A threshold reading past this limit calls sensor_alert; others get a
// short "normal" reply. NaN (the default) alerts on every reading.
@property (nonatomic) double thresholdLimit;
// YES alerts on readings above the limit, NO on readings below it.
@property (nonatomic) BOOL alertAbove;
@end

// The wire protocol of the model provider.
typedef NS_ENUM(NSInteger, AGTModelAPI) {
    // Anthropic Messages API (Claude).
    AGTModelAPIAnthropic,
    // OpenAI-compatible Chat Completions: OpenAI, DeepSeek, Qwen, Kimi,
    // GLM, Ollama, vLLM, ...
    AGTModelAPIOpenAICompatible,
} NS_SWIFT_NAME(ModelAPI);

typedef NS_ENUM(NSInteger, AGTLinkState) {
    AGTLinkStateOff,
    // Looking for glasses on the local network (mDNS).
    AGTLinkStateSearching,
    AGTLinkStateConnecting,
    // The glasses do not know this phone: enter the code they show.
    AGTLinkStatePairingRequired,
    AGTLinkStateConnected,
    AGTLinkStateRetrying,
} NS_SWIFT_NAME(LinkState);

NS_SWIFT_NAME(AgentConfiguration)
@interface AGTAgentConfiguration : NSObject
@property (nonatomic) AGTModelAPI api;
// Display name of the provider, e.g. "DeepSeek" (backendDescription).
@property (nonatomic, copy) NSString *providerName;
// Empty selects the offline stub backend (deterministic, no network),
// unless requiresAPIKey is NO (a local server).
@property (nonatomic, copy) NSString *apiKey;
@property (nonatomic) BOOL requiresAPIKey;
@property (nonatomic, copy) NSString *model;
// Anthropic: the host (https://api.anthropic.com). OpenAI-compatible: up
// to the version path (https://api.deepseek.com/v1).
@property (nonatomic, copy) NSString *baseURL;
// Model that routes each message to a task (continue / resume / new /
// clarify) when a model is configured; default claude-haiku-5-5.
@property (nonatomic, copy) NSString *routerModel;
// OpenAI-compatible only: the model accepts images (Claude always does).
@property (nonatomic) BOOL supportsVision;

// Link with AI glasses (SoC) on the local network: the phone answers their
// routing and model requests and mirrors their conversation.
@property (nonatomic) BOOL linkEnabled;
// Empty finds the glasses by mDNS (_wanyi._tcp).
@property (nonatomic, copy) NSString *linkHost;
@property (nonatomic) uint16_t linkPort;
// One-time code shown by the glasses, for the first connection.
@property (nonatomic, copy) NSString *linkPairCode;
// File holding pairing secrets; nil keeps them in memory.
@property (nonatomic, copy, nullable) NSString *linkStatePath;
// Stable id and name this phone presents to the glasses.
@property (nonatomic, copy) NSString *deviceId;
@property (nonatomic, copy) NSString *deviceName;
// SQLite database file; nil keeps tasks in memory for this run only.
@property (nonatomic, copy, nullable) NSString *databasePath;
// Ask the user before the model copies to the clipboard (default YES).
@property (nonatomic) BOOL confirmClipboard;
// Let the model keep facts with remember_fact/invalidate_fact (default YES).
@property (nonatomic) BOOL memoryTools;
// Maps SDK keys for the phone_maps tool (docs/phone-tools.md §2b). The AMap
// key (高德, mainland China) and the Google Maps key (elsewhere) are each
// optional: a provider with no key reports unavailable and the other is used,
// so a build with one SDK works everywhere. Empty disables that provider.
@property (nonatomic, copy, nullable) NSString *amapKey;
@property (nonatomic, copy, nullable) NSString *googleMapsKey;
// Backend wait limit; 0 picks 90 s for Claude and 2 s for the stub.
@property (nonatomic) uint32_t waitTimeoutMs;
// How long an approval may wait for the user; 0 waits forever.
@property (nonatomic) uint32_t approvalTimeoutMs;
// Sensor rules in effect at start (see updateSensorRules:).
@property (nonatomic, copy) AGTSensorRules *sensorRules;
@end

NS_SWIFT_NAME(AgentSendOptions)
@interface AGTSendOptions : NSObject
@property (nonatomic) AGTRoute route;
@property (nonatomic) uint32_t taskId;
// Keep the text as a protected fact of the task (also archived).
@property (nonatomic) BOOL important;
// Allow exact archival of the text for later recall.
@property (nonatomic) BOOL archive;
// Search the task archive for this text before answering.
@property (nonatomic) BOOL searchArchive;
@end

NS_SWIFT_NAME(AgentResponse)
@interface AGTResponse : NSObject
@property (nonatomic, readonly) uint32_t eventId;
@property (nonatomic, readonly) uint32_t taskId;
@property (nonatomic, readonly) BOOL isError;
@property (nonatomic, readonly) BOOL isApprovalRequest;
// A transient error notice: the turn failed once and is retrying itself.
@property (nonatomic, readonly) BOOL isRetryNotice;
@property (nonatomic, readonly, copy) NSString *text;
@end

NS_SWIFT_NAME(AgentTask)
@interface AGTTask : NSObject
@property (nonatomic, readonly) uint32_t taskId;
@property (nonatomic, readonly, copy) NSString *title;
@property (nonatomic, readonly, copy) NSString *summary;
@property (nonatomic, readonly) BOOL active;
@property (nonatomic, readonly) uint32_t turnCount;
@property (nonatomic, readonly) NSDate *updatedAt;
@end

NS_SWIFT_NAME(AgentToolCall)
@interface AGTToolCall : NSObject
// The event this approval belongs to (the approval_request response's eventId).
@property (nonatomic, readonly) uint32_t eventId;
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly, copy) NSString *arguments;
@end

NS_SWIFT_NAME(LinkStatus)
@interface AGTLinkStatus : NSObject
@property (nonatomic, readonly) AGTLinkState state;
@property (nonatomic, readonly, copy) NSString *peerName;
@property (nonatomic, readonly, copy) NSString *host;
// Why the last attempt failed or the link dropped.
@property (nonatomic, readonly, copy) NSString *detail;
@end

typedef NS_ENUM(NSInteger, AGTGlassesEventKind) {
    // The glasses took an input (their microphone, a sensor, or the phone).
    AGTGlassesEventInput,
    // The glasses showed a reply.
    AGTGlassesEventReply,
    // Battery and state report.
    AGTGlassesEventStatus,
    // Per-app counts of the phone notifications the glasses received over
    // ANCS (docs/phone-notify.md). text: a JSON array of
    // {"id","name","count","shown","filtered"}.
    AGTGlassesEventNotifyStats,
    // Something the wearer asked the glasses to have the phone do
    // (soc_action). actionKind: "pay", "open_link", "workout" (text: start,
    // pause, resume or end), ...; text: its payload.
    AGTGlassesEventAction,
} NS_SWIFT_NAME(GlassesEventKind);

NS_SWIFT_NAME(GlassesEvent)
@interface AGTGlassesEvent : NSObject
@property (nonatomic, readonly) AGTGlassesEventKind kind;
@property (nonatomic, readonly, copy) NSString *text;
@property (nonatomic, readonly) BOOL isError;
// Input only: set for sensor events.
@property (nonatomic, readonly) BOOL isSensor;
@property (nonatomic, readonly) uint32_t eventId;
@property (nonatomic, readonly) uint32_t taskId;
// Status only; -1 when unknown.
@property (nonatomic, readonly) NSInteger battery;
// Action only.
@property (nonatomic, readonly, copy) NSString *actionKind;
@end

typedef NS_ENUM(NSInteger, AGTWorkoutState) {
    AGTWorkoutStateStart,
    AGTWorkoutStateRun,
    AGTWorkoutStatePause,
    AGTWorkoutStateEnd,
} NS_SWIFT_NAME(WorkoutState);

typedef NS_ENUM(NSInteger, AGTRunBackdrop) {
    AGTRunBackdropData,  // the numbers alone
    AGTRunBackdropNav,   // the next turn
    AGTRunBackdropMap,   // the route map, dimmed behind the numbers
} NS_SWIFT_NAME(RunBackdrop);

typedef NS_ENUM(NSInteger, AGTWorkoutSport) {
    AGTWorkoutSportRun,   // pace (min/km) on the glasses
    AGTWorkoutSportRide,  // speed (km/h) on the glasses
} NS_SWIFT_NAME(WorkoutSport);

// One workout update for the glasses' run screen (platform/link/workout_link.hpp).
NS_SWIFT_NAME(WorkoutFrame)
@interface AGTWorkoutFrame : NSObject
@property (nonatomic) AGTWorkoutState state;
@property (nonatomic) NSInteger seconds;       // moving time
@property (nonatomic) double meters;
@property (nonatomic) NSInteger paceSeconds;   // per km, 0 unknown
@property (nonatomic) NSInteger averagePaceSeconds;
@property (nonatomic) NSInteger heartRate;     // bpm, 0 no source
@property (nonatomic) NSInteger heartRateAge;  // seconds since that sample
@property (nonatomic) NSInteger maxHeartRate;  // default 190
@property (nonatomic) AGTRunBackdrop backdrop; // default map
@property (nonatomic) AGTWorkoutSport sport;    // default run
@end

// Turn-by-turn from another maps app (platform/link/nav_link.hpp, nav_guide):
// no route line, so the glasses show the turn card without a map.
NS_SWIFT_NAME(NavGuide)
@interface AGTNavGuide : NSObject
// straight, left, right, slight_left, slight_right, u_turn, arrive
@property (nonatomic, copy) NSString *turn;
@property (nonatomic) NSInteger meters;         // to the next turn, -1 unknown
@property (nonatomic, copy) NSString *street;
@property (nonatomic, copy) NSString *destination;
@property (nonatomic) NSInteger remainingMeters;   // -1 unknown
@property (nonatomic) NSInteger remainingSeconds;  // -1 unknown
@property (nonatomic, copy) NSString *source;   // the maps app, e.g. "amap"
@property (nonatomic) BOOL active;              // NO ends guidance; default YES
@end

@class AGTAgent;

NS_SWIFT_NAME(AgentDelegate)
@protocol AGTAgentDelegate <NSObject>
- (void)agent:(AGTAgent *)agent didPublishResponse:(AGTResponse *)response
    NS_SWIFT_NAME(agent(_:didPublish:));
- (void)agent:(AGTAgent *)agent didChangeState:(AGTAgentState)state
    NS_SWIFT_NAME(agent(_:didChange:));
// The turn is paused until resolveApproval is called (use the call's eventId
// with resolveApprovalForEvent:approved: to answer concurrent turns).
- (void)agent:(AGTAgent *)agent didRequestApproval:(AGTToolCall *)call
    NS_SWIFT_NAME(agent(_:didRequestApproval:));
@optional
// One line per core trace event (observability).
- (void)agent:(AGTAgent *)agent didTrace:(NSString *)line
    NS_SWIFT_NAME(agent(_:didTrace:));
- (void)agent:(AGTAgent *)agent didChangeLink:(AGTLinkStatus *)status
    NS_SWIFT_NAME(agent(_:didChangeLink:));
- (void)agent:(AGTAgent *)agent didReceiveGlassesEvent:(AGTGlassesEvent *)event
    NS_SWIFT_NAME(agent(_:didReceive:));
@end

NS_SWIFT_NAME(Agent)
@interface AGTAgent : NSObject

// Largest UTF-8 byte length of a message (the core's fixed Text capacity).
@property (class, nonatomic, readonly) NSUInteger maxMessageBytes;
// Most images one message may carry, and the largest encoded image.
@property (class, nonatomic, readonly) NSUInteger maxImages;
@property (class, nonatomic, readonly) NSUInteger maxImageBytes;

@property (nonatomic, weak, nullable) id<AGTAgentDelegate> delegate;
// Describes the backend in use, e.g. "Claude (claude-opus-5-5)".
@property (nonatomic, readonly, copy) NSString *backendDescription;
// How messages are routed to tasks, e.g. "模型路由（claude-haiku-5-5）".
@property (nonatomic, readonly, copy) NSString *routerDescription;
// Whether the backend sees images (Claude does, the offline stub does not).
@property (nonatomic, readonly) BOOL supportsImages;
// Set when the database could not be opened and tasks are kept in memory.
@property (nonatomic, readonly, copy, nullable) NSString *storageWarning;
// Set when the glasses link or discovery could not start.
@property (nonatomic, readonly, copy, nullable) NSString *linkWarning;
// Latest glasses link status (Off when the link is disabled).
@property (nonatomic, readonly) AGTLinkStatus *linkStatus;

- (instancetype)initWithConfiguration:(AGTAgentConfiguration *)configuration NS_DESIGNATED_INITIALIZER;
- (instancetype)init NS_UNAVAILABLE;

// Starts the core thread and restores the persisted active task.
- (BOOL)start:(NSError *_Nullable *_Nullable)error;
// Cancels the in-flight turn and joins the core thread. Called by dealloc.
- (void)stop;

// Queues a user message. Returns its event id, or 0 with an error when the
// text is empty, longer than maxMessageBytes, or the queue is full.
- (uint32_t)sendText:(NSString *)text
             options:(nullable AGTSendOptions *)options
               error:(NSError *_Nullable *_Nullable)error
    NS_SWIFT_NAME(send(_:options:)) __attribute__((swift_error(zero_result)));
// Same, with JPEG or PNG images shown to the model alongside this message.
// Images live only in memory for this turn (its tool steps included); the
// task memory keeps the text alone, so later turns do not see them.
- (uint32_t)sendText:(NSString *)text
              images:(nullable NSArray<NSData *> *)images
             options:(nullable AGTSendOptions *)options
               error:(NSError *_Nullable *_Nullable)error
    NS_SWIFT_NAME(send(_:images:options:)) __attribute__((swift_error(zero_result)));
// Queues a sensor event (handled by the local rule engine, no model).
- (uint32_t)sendSensor:(AGTSensor)sensor
                 value:(nullable NSString *)value
                 error:(NSError *_Nullable *_Nullable)error
    NS_SWIFT_NAME(send(sensor:value:)) __attribute__((swift_error(zero_result)));

// Answer the pending approval request.
// Replaces the sensor rules; applies from the next sensor event.
- (void)updateSensorRules:(AGTSensorRules *)rules NS_SWIFT_NAME(update(sensorRules:));

- (void)resolveApproval:(BOOL)approved;
// Answer the approval of one event (AGTToolCall.eventId).
- (void)resolveApprovalForEvent:(uint32_t)eventId approved:(BOOL)approved
    NS_SWIFT_NAME(resolveApproval(eventId:approved:));

// Glasses link (configuration.linkEnabled). Text and sensor input for the
// glasses' own agent, as if spoken to them. NO when not connected.
- (BOOL)sendTextToGlasses:(NSString *)text NS_SWIFT_NAME(sendToGlasses(_:));
- (BOOL)sendSensorToGlasses:(AGTSensor)sensor value:(nullable NSString *)value
    NS_SWIFT_NAME(sendToGlasses(sensor:value:));
// Which phone notifications the glasses show (docs/phone-notify.md): the
// rules as JSON ({"enabled","categories","apps","important","ignore",
// "quiet","burst","im_calls","only_when_worn"}; missing fields keep their
// defaults). NO when not connected or the JSON is malformed.
- (BOOL)sendNotifyRulesToGlasses:(NSString *)rulesJSON NS_SWIFT_NAME(sendNotifyRules(_:));
// A workout update for the run screen (every few seconds while running).
// NO when not connected.
- (BOOL)sendWorkoutToGlasses:(AGTWorkoutFrame *)frame NS_SWIFT_NAME(sendWorkout(_:));
// Turn-by-turn guidance (a guide with active NO ends it). NO when not connected.
- (BOOL)sendNavGuideToGlasses:(AGTNavGuide *)guide NS_SWIFT_NAME(sendNavGuide(_:));
// Pair with the code the glasses show (reconnects at once).
- (void)pairGlassesWithCode:(NSString *)code NS_SWIFT_NAME(pairGlasses(code:));
// Drop the pairing with the connected (or last seen) glasses.
- (void)forgetGlasses;
// Abandon the in-flight turn (it is answered with an error response).
- (void)cancelTurn;
// The active task (first, if any) followed by suspended tasks, newest first.
- (void)fetchTasks:(void (^)(NSArray<AGTTask *> *tasks))completion;
// Delete a task's memory, archive and snapshot (only while idle).
- (void)eraseTask:(uint32_t)taskId completion:(nullable void (^)(BOOL ok))completion;

@end

FOUNDATION_EXPORT NSErrorDomain const AGTAgentErrorDomain;

NS_ASSUME_NONNULL_END
