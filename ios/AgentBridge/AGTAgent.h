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

NS_SWIFT_NAME(AgentConfiguration)
@interface AGTAgentConfiguration : NSObject
// Empty selects the offline stub backend (deterministic, no network).
@property (nonatomic, copy) NSString *apiKey;
@property (nonatomic, copy) NSString *model;
@property (nonatomic, copy) NSString *baseURL;
// Model that routes each message to a task (continue / resume / new /
// clarify) when an API key is set; default claude-haiku-5-5.
@property (nonatomic, copy) NSString *routerModel;
// SQLite database file; nil keeps tasks in memory for this run only.
@property (nonatomic, copy, nullable) NSString *databasePath;
// Ask the user before the model copies to the clipboard (default YES).
@property (nonatomic) BOOL confirmClipboard;
// Let the model keep facts with remember_fact/invalidate_fact (default YES).
@property (nonatomic) BOOL memoryTools;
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
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly, copy) NSString *arguments;
@end

@class AGTAgent;

NS_SWIFT_NAME(AgentDelegate)
@protocol AGTAgentDelegate <NSObject>
- (void)agent:(AGTAgent *)agent didPublishResponse:(AGTResponse *)response
    NS_SWIFT_NAME(agent(_:didPublish:));
- (void)agent:(AGTAgent *)agent didChangeState:(AGTAgentState)state
    NS_SWIFT_NAME(agent(_:didChange:));
// The turn is paused until resolveApproval: is called.
- (void)agent:(AGTAgent *)agent didRequestApproval:(AGTToolCall *)call
    NS_SWIFT_NAME(agent(_:didRequestApproval:));
@optional
// One line per core trace event (observability).
- (void)agent:(AGTAgent *)agent didTrace:(NSString *)line
    NS_SWIFT_NAME(agent(_:didTrace:));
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
// Abandon the in-flight turn (it is answered with an error response).
- (void)cancelTurn;
// The active task (first, if any) followed by suspended tasks, newest first.
- (void)fetchTasks:(void (^)(NSArray<AGTTask *> *tasks))completion;
// Delete a task's memory, archive and snapshot (only while idle).
- (void)eraseTask:(uint32_t)taskId completion:(nullable void (^)(BOOL ok))completion;

@end

FOUNDATION_EXPORT NSErrorDomain const AGTAgentErrorDomain;

NS_ASSUME_NONNULL_END
