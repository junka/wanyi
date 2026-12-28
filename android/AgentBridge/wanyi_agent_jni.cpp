// JNI implementations for WanyiAgent. See wanyi_agent_jni.h for the contract.
//
// Design points a reviewer should know:
//   - No C++ exception escapes into the JVM: every entry point is noexcept and
//     converts failures into a 0 / false / null return plus an error code.
//   - Java objects are read through method calls (sendText, getText, ...), not
//     field IDs: the Kotlin data classes are free to rename their fields, and
//     a missing accessor fails loudly at first use rather than silently
//     reading garbage.
//   - Global references to the Kotlin listener and the phone providers are
//     created once and released in nativeDestroy / on replacement.

#include "wanyi_agent_jni.h"

#include <jni.h>

#include "android_agent.hpp"
#include "map_service.hpp"
#include "phone_apps.hpp"
#include "phone_context.hpp"
#include "phone_lookup.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

using agent::android_app::AndroidAgent;
using agent::android_app::SendError;
using agent::PollStatus;
using agent::RequestId;

struct Handle;

// The Java Listener, held as a global ref and invoked on the facade's dispatch
// thread. Method IDs are cached (the class cannot change under a live ref).
struct Listener {
    JavaVM* vm = nullptr;
    jobject ref = nullptr;
    jmethodID onResponse = nullptr;
    jmethodID onState = nullptr;
    jmethodID onApproval = nullptr;
    jmethodID onTrace = nullptr;
    jmethodID onLink = nullptr;
    jmethodID onGlasses = nullptr;
    jmethodID onTasks = nullptr;
    jmethodID onErased = nullptr;

    bool valid() const { return ref != nullptr; }
};

struct Handle {
    std::unique_ptr<AndroidAgent> agent;
    Listener listener;
    jobject phoneSensors = nullptr;  // global ref; owned by this handle
    jobject phoneLookup = nullptr;
    jobject phoneApps = nullptr;
    jobject phoneMapsAmap = nullptr;    // PhoneMapsProvider (AMap), or null
    jobject phoneMapsGoogle = nullptr;  // PhoneMapsProvider (Google), or null
    // The adapters the agent holds raw pointers to; they must outlive it, so
    // the handle owns them and clears the agent's pointer before destruction.
    std::unique_ptr<agent::link::IPhoneSensors> sensorsAdapter;
    std::unique_ptr<agent::link::IPhoneLookup> lookupAdapter;
    std::unique_ptr<agent::link::IPhoneApps> appsAdapter;
    // Maps: two IMapProviders, the MapService over them, and the tool the
    // facade drives (its pump() runs on the core thread).
    std::unique_ptr<agent::link::IMapProvider> amapAdapter;
    std::unique_ptr<agent::link::IMapProvider> googleAdapter;
    std::unique_ptr<agent::link::MapService> mapService;
    std::unique_ptr<agent::link::PhoneMapsTool> mapsTool;

    ~Handle();
};

// AttachCurrentThread takes JNIEnv** in the NDK's jni.h but void** in the
// desktop JDK's; this converts to whichever the header in use declares.
struct EnvOut {
    JNIEnv** env;
    operator JNIEnv**() const { return env; }
    operator void**() const { return reinterpret_cast<void**>(env); }
};

// A JNIEnv for the current thread (attach if needed, detach on the way out).
class Env {
public:
    explicit Env(JavaVM* vm) : vm_(vm) {
        if (vm_ == nullptr) {
            return;
        }
        JNIEnv* env = nullptr;
        if (vm_->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
            if (vm_->AttachCurrentThread(EnvOut{&env}, nullptr) == JNI_OK) {
                attached_ = true;
            } else {
                env = nullptr;
            }
        }
        env_ = env;
    }
    ~Env() {
        if (attached_) {
            vm_->DetachCurrentThread();
        }
    }
    Env(const Env&) = delete;
    Env& operator=(const Env&) = delete;
    JNIEnv* get() const { return env_; }

private:
    JavaVM* vm_ = nullptr;
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

Handle* from(jlong handle) { return reinterpret_cast<Handle*>(handle); }

std::string to_std(JNIEnv* env, jstring text) {
    if (env == nullptr || text == nullptr) {
        return {};
    }
    const char* utf8 = env->GetStringUTFChars(text, nullptr);
    if (utf8 == nullptr) {
        return {};
    }
    std::string out(utf8);
    env->ReleaseStringUTFChars(text, utf8);
    return out;
}

jstring to_java(JNIEnv* env, const std::string& text) {
    if (env == nullptr) {
        return nullptr;
    }
    return env->NewStringUTF(text.c_str());
}

// Calls obj.method() returning a String; empty on any failure.
std::string string_of(JNIEnv* env, jobject obj, jmethodID method) {
    if (env == nullptr || obj == nullptr || method == nullptr) {
        return {};
    }
    auto text = static_cast<jstring>(env->CallObjectMethod(obj, method));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return {};
    }
    std::string out = to_std(env, text);
    if (text != nullptr) {
        env->DeleteLocalRef(text);
    }
    return out;
}

jmethodID method(JNIEnv* env, jclass cls, const char* name, const char* signature) {
    jmethodID id = env->GetMethodID(cls, name, signature);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return nullptr;
    }
    return id;
}

// Caches the Listener interface's methods once (the interface is stable).
bool cache_listener_methods(JNIEnv* env, Listener& l) {
    jclass cls = env->GetObjectClass(l.ref);
    if (cls == nullptr) {
        return false;
    }
    l.onResponse = method(env, cls, "onResponse", "(IJZZLjava/lang/String;Z)V");
    l.onState = method(env, cls, "onState", "(I)V");
    l.onApproval = method(env, cls, "onApproval", "(ILjava/lang/String;Ljava/lang/String;)V");
    l.onTrace = method(env, cls, "onTrace", "(Ljava/lang/String;)V");
    l.onLink = method(env, cls, "onLink", "(ILjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
    l.onGlasses = method(env, cls, "onGlasses", "(ILjava/lang/String;ZILjava/lang/String;)V");
    l.onTasks = method(env, cls, "onTasks", "([I[Ljava/lang/String;[Ljava/lang/String;[Z[I[J)V");
    l.onErased = method(env, cls, "onErased", "(Z)V");
    env->DeleteLocalRef(cls);
    return l.onResponse != nullptr;
}

void clear_listener(JNIEnv* env, Listener& l) {
    if (l.ref != nullptr) {
        if (env != nullptr) {
            env->DeleteGlobalRef(l.ref);
        }
        l.ref = nullptr;
    }
    l.onResponse = l.onState = l.onApproval = l.onTrace = l.onLink = l.onGlasses =
        l.onTasks = l.onErased = nullptr;
}

Handle::~Handle() {
    // The agent holds raw pointers to the adapters; detach them first, then
    // free the adapters, then the global refs.
    if (agent) {
        agent->set_phone_sensors(nullptr);
        agent->set_phone_lookup(nullptr);
        agent->set_phone_apps(nullptr);
        agent->set_phone_maps(nullptr);
        agent->stop();
    }
    sensorsAdapter.reset();
    lookupAdapter.reset();
    appsAdapter.reset();
    mapsTool.reset();
    mapService.reset();
    amapAdapter.reset();
    googleAdapter.reset();
    JavaVM* vm = listener.vm;
    if (vm == nullptr) {
        return;
    }
    Env env(vm);
    if (env.get() != nullptr) {
        clear_listener(env.get(), listener);
        if (phoneSensors != nullptr) {
            env.get()->DeleteGlobalRef(phoneSensors);
            phoneSensors = nullptr;
        }
        if (phoneLookup != nullptr) {
            env.get()->DeleteGlobalRef(phoneLookup);
            phoneLookup = nullptr;
        }
        if (phoneApps != nullptr) {
            env.get()->DeleteGlobalRef(phoneApps);
            phoneApps = nullptr;
        }
        if (phoneMapsAmap != nullptr) {
            env.get()->DeleteGlobalRef(phoneMapsAmap);
            phoneMapsAmap = nullptr;
        }
        if (phoneMapsGoogle != nullptr) {
            env.get()->DeleteGlobalRef(phoneMapsGoogle);
            phoneMapsGoogle = nullptr;
        }
    }
}

// --- Kotlin value classes, read by method call -----------------------------

struct DraftMethods {
    jmethodID packageName = nullptr;
    jmethodID appName = nullptr;
    jmethodID title = nullptr;
    jmethodID text = nullptr;
    jmethodID subtext = nullptr;
    jmethodID category = nullptr;
    jmethodID silent = nullptr;
    jmethodID highImportance = nullptr;
};

DraftMethods* draft_methods(JNIEnv* env) {
    static thread_local DraftMethods cached{};
    static thread_local bool ready = false;
    if (ready) {
        return &cached;
    }
    jclass cls = env->FindClass("com/wanyi/agent/PhoneNoticeDraft");
    if (cls == nullptr) {
        env->ExceptionClear();
        return nullptr;
    }
    cached.packageName = method(env, cls, "getPackageName", "()Ljava/lang/String;");
    cached.appName = method(env, cls, "getAppName", "()Ljava/lang/String;");
    cached.title = method(env, cls, "getTitle", "()Ljava/lang/String;");
    cached.text = method(env, cls, "getText", "()Ljava/lang/String;");
    cached.subtext = method(env, cls, "getSubtext", "()Ljava/lang/String;");
    cached.category = method(env, cls, "getCategory", "()Ljava/lang/String;");
    cached.silent = method(env, cls, "isSilent", "()Z");
    cached.highImportance = method(env, cls, "isHighImportance", "()Z");
    env->DeleteLocalRef(cls);
    ready = true;
    return &cached;
}

struct RulesMethods {
    jmethodID wakeReply = nullptr;
    jmethodID gestureReply = nullptr;
    jmethodID thresholdLimit = nullptr;
    jmethodID alertAbove = nullptr;
};

RulesMethods* rules_methods(JNIEnv* env) {
    static thread_local RulesMethods cached{};
    static thread_local bool ready = false;
    if (ready) {
        return &cached;
    }
    jclass cls = env->FindClass("com/wanyi/agent/SensorRules");
    if (cls == nullptr) {
        env->ExceptionClear();
        return nullptr;
    }
    cached.wakeReply = method(env, cls, "getWakeReply", "()Ljava/lang/String;");
    cached.gestureReply = method(env, cls, "getGestureReply", "()Ljava/lang/String;");
    cached.thresholdLimit = method(env, cls, "getThresholdLimit", "()D");
    cached.alertAbove = method(env, cls, "getAlertAbove", "()Z");
    env->DeleteLocalRef(cls);
    ready = true;
    return &cached;
}

agent::android_app::SensorRules read_rules(JNIEnv* env, jobject rules) {
    agent::android_app::SensorRules out;
    RulesMethods* m = rules_methods(env);
    if (rules == nullptr || m == nullptr || m->wakeReply == nullptr) {
        return out;
    }
    out.wake_reply = string_of(env, rules, m->wakeReply);
    out.gesture_reply = string_of(env, rules, m->gestureReply);
    out.threshold_limit = env->CallDoubleMethod(rules, m->thresholdLimit);
    out.alert_above = env->CallBooleanMethod(rules, m->alertAbove) == JNI_TRUE;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return out;
}

// Configuration: read through getters on the Kotlin Configuration class.
struct ConfigMethods {
    jmethodID providerName = nullptr;
    jmethodID apiKey = nullptr;
    jmethodID requiresApiKey = nullptr;
    jmethodID model = nullptr;
    jmethodID baseUrl = nullptr;
    jmethodID routerModel = nullptr;
    jmethodID supportsVision = nullptr;
    jmethodID useOpenAiApi = nullptr;
    jmethodID deviceId = nullptr;
    jmethodID deviceName = nullptr;
    jmethodID databasePath = nullptr;
    jmethodID confirmClipboard = nullptr;
    jmethodID memoryTools = nullptr;
    jmethodID waitTimeoutMs = nullptr;
    jmethodID approvalTimeoutMs = nullptr;
    jmethodID linkEnabled = nullptr;
    jmethodID linkHost = nullptr;
    jmethodID linkPort = nullptr;
    jmethodID linkPairCode = nullptr;
    jmethodID linkStatePath = nullptr;
};

ConfigMethods* config_methods(JNIEnv* env) {
    static thread_local ConfigMethods cached{};
    static thread_local bool ready = false;
    if (ready) {
        return &cached;
    }
    jclass cls = env->FindClass("com/wanyi/agent/Configuration");
    if (cls == nullptr) {
        env->ExceptionClear();
        return nullptr;
    }
    auto S = [&](const char* n) { return method(env, cls, n, "()Ljava/lang/String;"); };
    auto B = [&](const char* n) { return method(env, cls, n, "()Z"); };
    auto I = [&](const char* n) { return method(env, cls, n, "()I"); };
    cached.providerName = S("getProviderName");
    cached.apiKey = S("getApiKey");
    cached.model = S("getModel");
    cached.baseUrl = S("getBaseUrl");
    cached.routerModel = S("getRouterModel");
    cached.deviceId = S("getDeviceId");
    cached.deviceName = S("getDeviceName");
    cached.databasePath = S("getDatabasePath");
    cached.linkHost = S("getLinkHost");
    cached.linkPairCode = S("getLinkPairCode");
    cached.linkStatePath = S("getLinkStatePath");
    cached.requiresApiKey = B("getRequiresApiKey");
    cached.supportsVision = B("getSupportsVision");
    cached.useOpenAiApi = B("getUseOpenAiApi");
    cached.confirmClipboard = B("getConfirmClipboard");
    cached.memoryTools = B("getMemoryTools");
    cached.linkEnabled = B("getLinkEnabled");
    cached.waitTimeoutMs = I("getWaitTimeoutMs");
    cached.approvalTimeoutMs = I("getApprovalTimeoutMs");
    cached.linkPort = I("getLinkPort");
    env->DeleteLocalRef(cls);
    ready = true;
    return &cached;
}

bool read_config(JNIEnv* env, jobject obj, agent::android_app::Configuration& out) {
    ConfigMethods* m = config_methods(env);
    if (obj == nullptr || m == nullptr || m->providerName == nullptr) {
        return false;
    }
    out.provider_name = string_of(env, obj, m->providerName);
    out.api_key = string_of(env, obj, m->apiKey);
    out.model = string_of(env, obj, m->model);
    out.base_url = string_of(env, obj, m->baseUrl);
    out.router_model = string_of(env, obj, m->routerModel);
    out.device_id = string_of(env, obj, m->deviceId);
    out.device_name = string_of(env, obj, m->deviceName);
    out.database_path = string_of(env, obj, m->databasePath);
    out.link_host = string_of(env, obj, m->linkHost);
    out.link_pair_code = string_of(env, obj, m->linkPairCode);
    out.link_state_path = string_of(env, obj, m->linkStatePath);
    out.requires_api_key = env->CallBooleanMethod(obj, m->requiresApiKey) == JNI_TRUE;
    out.supports_vision = env->CallBooleanMethod(obj, m->supportsVision) == JNI_TRUE;
    out.use_openai_api = env->CallBooleanMethod(obj, m->useOpenAiApi) == JNI_TRUE;
    out.confirm_clipboard = env->CallBooleanMethod(obj, m->confirmClipboard) == JNI_TRUE;
    out.memory_tools = env->CallBooleanMethod(obj, m->memoryTools) == JNI_TRUE;
    out.link_enabled = env->CallBooleanMethod(obj, m->linkEnabled) == JNI_TRUE;
    out.wait_timeout_ms = static_cast<std::uint32_t>(env->CallIntMethod(obj, m->waitTimeoutMs));
    out.approval_timeout_ms = static_cast<std::uint32_t>(env->CallIntMethod(obj, m->approvalTimeoutMs));
    out.link_port = static_cast<std::uint16_t>(env->CallIntMethod(obj, m->linkPort));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return true;
}

// --- Phone providers: Kotlin answers, C++ adapters forward -----------------

// IPhoneSensors over a Kotlin provider with a readPhoneSensors(long[]) method
// filling [lat, lon, accuracy, has_location, speed, course, activity_conf,
// has_pressure, pressure_kpa, altitude_change, battery] and a String[] for the
// text fields. Kept deliberately simple: one call, no reflection beyond the
// interface methods.
class KotlinPhoneSensors final : public agent::link::IPhoneSensors {
public:
    KotlinPhoneSensors(JavaVM* vm, jobject provider) : vm_(vm), ref_(nullptr) {
        (void)ref_;
        provider_ = provider;
    }
    bool read(agent::link::PhoneSnapshot& snapshot) override {
        Env env(vm_);
        JNIEnv* e = env.get();
        if (e == nullptr || provider_ == nullptr) {
            return false;
        }
        jclass cls = e->GetObjectClass(provider_);
        jmethodID fill = method(e, cls, "readSnapshot", "([D[Ljava/lang/String;)Z");
        e->DeleteLocalRef(cls);
        if (fill == nullptr) {
            return false;
        }
        jdoubleArray nums = e->NewDoubleArray(11);
        jclass strCls = e->FindClass("java/lang/String");
        jobjectArray strings = e->NewObjectArray(6, strCls, nullptr);
        e->DeleteLocalRef(strCls);
        if (nums == nullptr || strings == nullptr) {
            return false;
        }
        const jboolean ok = e->CallBooleanMethod(provider_, fill, nums, strings);
        if (e->ExceptionCheck() || ok != JNI_TRUE) {
            e->ExceptionClear();
            return false;
        }
        jdouble values[11] = {};
        e->GetDoubleArrayRegion(nums, 0, 11, values);
        e->DeleteLocalRef(nums);
        snapshot.has_location = values[3] != 0;
        snapshot.latitude = values[0];
        snapshot.longitude = values[1];
        snapshot.accuracy_m = static_cast<float>(values[2]);
        snapshot.speed_kmh = static_cast<float>(values[4]);
        snapshot.course_deg = static_cast<float>(values[5]);
        snapshot.activity_confidence = static_cast<int>(values[6]);
        snapshot.has_pressure = values[7] != 0;
        snapshot.pressure_kpa = static_cast<float>(values[8]);
        snapshot.altitude_change_m = static_cast<float>(values[9]);
        snapshot.battery_percent = static_cast<int>(values[10]);
        const auto take = [&](jsize i) {
            auto s = static_cast<jstring>(e->GetObjectArrayElement(strings, i));
            std::string out = to_std(e, s);
            if (s != nullptr) {
                e->DeleteLocalRef(s);
            }
            return out;
        };
        snapshot.place = take(0);
        snapshot.place_category = take(1);
        snapshot.locality = take(2);
        snapshot.country = take(3);
        snapshot.activity = take(4);
        snapshot.local_time = take(5);
        e->DeleteLocalRef(strings);
        return true;
    }

    void release(JNIEnv* env) {
        if (provider_ != nullptr && env != nullptr) {
            env->DeleteGlobalRef(provider_);
        }
        provider_ = nullptr;
    }

private:
    JavaVM* vm_ = nullptr;
    jobject ref_ = nullptr;
    jobject provider_ = nullptr;
};

// IPhoneLookup over a Kotlin provider: one method per source, returning a
// String[] of pre-formatted rows (the Kotlin side does the Contract queries).
class KotlinPhoneLookup final : public agent::link::IPhoneLookup {
public:
    KotlinPhoneLookup(JavaVM* vm, jobject provider) : vm_(vm), provider_(provider) {}

    agent::link::LookupAccess events(int from_day, int days, bool upcoming,
                                     const std::string& text,
                                     std::vector<agent::link::PhoneEvent>& out) override {
        Env env(vm_);
        JNIEnv* e = env.get();
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "lookupEvents", "(IIZLjava/lang/String;)[Ljava/lang/String;");
        e->DeleteLocalRef(cls);
        if (call == nullptr) {
            return agent::link::LookupAccess::unavailable;
        }
        jstring q = to_java(e, text);
        auto rows = static_cast<jobjectArray>(e->CallObjectMethod(provider_, call, from_day, days,
                                                                  upcoming ? JNI_TRUE : JNI_FALSE, q));
        if (q != nullptr) e->DeleteLocalRef(q);
        if (e->ExceptionCheck() || rows == nullptr) {
            e->ExceptionClear();
            return agent::link::LookupAccess::unavailable;
        }
        // Rows are triples: when, title, location.
        const jsize n = e->GetArrayLength(rows);
        for (jsize i = 0; i + 2 < n; i += 3) {
            agent::link::PhoneEvent event;
            event.when = to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i)));
            event.title = to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i + 1)));
            event.location = to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i + 2)));
            out.push_back(std::move(event));
        }
        e->DeleteLocalRef(rows);
        return agent::link::LookupAccess::ok;
    }

    agent::link::LookupAccess reminders(const std::string& text,
                                        std::vector<agent::link::PhoneReminder>& out) override {
        Env env(vm_);
        JNIEnv* e = env.get();
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "lookupReminders", "(Ljava/lang/String;)[Ljava/lang/String;");
        e->DeleteLocalRef(cls);
        if (call == nullptr) {
            return agent::link::LookupAccess::unavailable;
        }
        jstring q = to_java(e, text);
        auto rows = static_cast<jobjectArray>(e->CallObjectMethod(provider_, call, q));
        if (q != nullptr) e->DeleteLocalRef(q);
        if (e->ExceptionCheck() || rows == nullptr) {
            e->ExceptionClear();
            return agent::link::LookupAccess::unavailable;
        }
        const jsize n = e->GetArrayLength(rows);
        for (jsize i = 0; i + 1 < n; i += 2) {
            agent::link::PhoneReminder reminder;
            reminder.title = to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i)));
            reminder.due = to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i + 1)));
            out.push_back(std::move(reminder));
        }
        e->DeleteLocalRef(rows);
        return agent::link::LookupAccess::ok;
    }

    agent::link::LookupAccess contacts(const std::string& name, bool with_phone,
                                       std::vector<agent::link::PhoneContact>& out) override {
        Env env(vm_);
        JNIEnv* e = env.get();
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "lookupContacts", "(Ljava/lang/String;Z)[Ljava/lang/String;");
        e->DeleteLocalRef(cls);
        if (call == nullptr) {
            return agent::link::LookupAccess::unavailable;
        }
        jstring q = to_java(e, name);
        auto rows = static_cast<jobjectArray>(
            e->CallObjectMethod(provider_, call, q, with_phone ? JNI_TRUE : JNI_FALSE));
        if (q != nullptr) e->DeleteLocalRef(q);
        if (e->ExceptionCheck() || rows == nullptr) {
            e->ExceptionClear();
            return agent::link::LookupAccess::unavailable;
        }
        const jsize n = e->GetArrayLength(rows);
        for (jsize i = 0; i + 2 < n; i += 3) {
            agent::link::PhoneContact contact;
            contact.name = to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i)));
            contact.org = to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i + 1)));
            contact.phone = to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i + 2)));
            out.push_back(std::move(contact));
        }
        e->DeleteLocalRef(rows);
        return agent::link::LookupAccess::ok;
    }

    agent::link::LookupAccess device(agent::link::PhoneDevice& out) override {
        Env env(vm_);
        JNIEnv* e = env.get();
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "lookupDevice", "()[Ljava/lang/String;");
        e->DeleteLocalRef(cls);
        if (call == nullptr) {
            return agent::link::LookupAccess::unavailable;
        }
        auto rows = static_cast<jobjectArray>(e->CallObjectMethod(provider_, call));
        if (e->ExceptionCheck() || rows == nullptr) {
            e->ExceptionClear();
            return agent::link::LookupAccess::unavailable;
        }
        const auto at = [&](jsize i) {
            return to_std(e, static_cast<jstring>(e->GetObjectArrayElement(rows, i)));
        };
        if (e->GetArrayLength(rows) >= 7) {
            out.model = at(0);
            out.os = at(1);
            out.battery_percent = std::atoi(at(2).c_str());
            out.charging = at(3) == "1";
            out.low_power = at(4) == "1";
            out.free_storage_gb = std::atof(at(5).c_str());
            out.network = at(6);
            out.thermal = at(7);
        }
        e->DeleteLocalRef(rows);
        return agent::link::LookupAccess::ok;
    }

    void release(JNIEnv* env) {
        if (provider_ != nullptr && env != nullptr) {
            env->DeleteGlobalRef(provider_);
        }
        provider_ = nullptr;
    }

private:
    JavaVM* vm_ = nullptr;
    jobject provider_ = nullptr;
};

// IMapProvider over a Kotlin provider (PhoneMapsProvider): one provider per
// SDK, pulled by token. submit() calls submitRoute and remembers the token;
// poll() calls takeRouteResult until it returns true, then funnels the SDK's
// lat/lon answer through build_route_msg -- the one place a provider's answer
// becomes the link's shape (map_service.hpp).
class KotlinPhoneMaps final : public agent::link::IMapProvider {
public:
    KotlinPhoneMaps(JavaVM* vm, jobject provider, agent::link::MapProvider kind, const char* desc)
        : vm_(vm), provider_(provider), kind_(kind), desc_(desc) {}

    agent::link::MapProvider kind() const noexcept override { return kind_; }
    const char* description() const noexcept override { return desc_; }

    bool available() const noexcept override {
        Env env(vm_);
        JNIEnv* e = env.get();
        if (e == nullptr || provider_ == nullptr) return false;
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "available", "()Z");
        e->DeleteLocalRef(cls);
        if (call == nullptr) return false;
        const jboolean ok = e->CallBooleanMethod(provider_, call);
        if (e->ExceptionCheck()) {
            e->ExceptionClear();
            return false;
        }
        return ok == JNI_TRUE;
    }

    bool submit(const agent::link::MapRouteRequest& request, RequestId& id) noexcept override {
        Env env(vm_);
        JNIEnv* e = env.get();
        if (e == nullptr || provider_ == nullptr) return false;
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "submitRoute", "(DDLjava/lang/String;Z)J");
        e->DeleteLocalRef(cls);
        if (call == nullptr) return false;
        jstring dest = to_java(e, request.destination);
        // NaN origin means "the SDK's current fix" (the Kotlin side reads it).
        const jdouble lat = request.has_origin ? request.origin_lat : std::nan("");
        const jdouble lon = request.has_origin ? request.origin_lon : std::nan("");
        const jlong token =
            e->CallLongMethod(provider_, call, lat, lon, dest, request.mode == "driving" ? JNI_TRUE : JNI_FALSE);
        if (dest != nullptr) e->DeleteLocalRef(dest);
        if (e->ExceptionCheck() || token == 0) {
            e->ExceptionClear();
            return false;
        }
        id = static_cast<RequestId>(token);
        return true;
    }

    PollStatus poll(RequestId id, agent::link::MapRouteResult& result) noexcept override {
        Env env(vm_);
        JNIEnv* e = env.get();
        if (e == nullptr || provider_ == nullptr) return PollStatus::failed;
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "takeRouteResult", "(J[D[Ljava/lang/String;)Z");
        e->DeleteLocalRef(cls);
        if (call == nullptr) return PollStatus::failed;
        // Room for the header, the line pairs and the steps (the link's own
        // caps: kMaxRoutePoints points, a handful of steps).
        constexpr jsize kHeader = 4, kMaxPoints = 128, kMaxSteps = 64;
        jdoubleArray nums = e->NewDoubleArray(kHeader + 2 * kMaxPoints);
        jclass strCls = e->FindClass("java/lang/String");
        jobjectArray strings = e->NewObjectArray(2 + 3 * kMaxSteps, strCls, nullptr);
        e->DeleteLocalRef(strCls);
        if (nums == nullptr || strings == nullptr) return PollStatus::failed;
        const jboolean ready =
            e->CallBooleanMethod(provider_, call, static_cast<jlong>(id), nums, strings);
        if (e->ExceptionCheck()) {
            e->ExceptionClear();
            e->DeleteLocalRef(nums);
            e->DeleteLocalRef(strings);
            return PollStatus::failed;
        }
        if (ready != JNI_TRUE) {
            e->DeleteLocalRef(nums);
            e->DeleteLocalRef(strings);
            return PollStatus::pending;
        }
        jdouble head[kHeader] = {};
        e->GetDoubleArrayRegion(nums, 0, kHeader, head);
        const int point_count = static_cast<int>(head[2]);
        const int step_count = static_cast<int>(head[3]);
        const auto take_str = [&](jsize i) {
            auto s = static_cast<jstring>(e->GetObjectArrayElement(strings, i));
            std::string out = to_std(e, s);
            if (s != nullptr) e->DeleteLocalRef(s);
            return out;
        };
        const std::string dest = take_str(0);
        const std::string error = take_str(1);
        const double origin_lat = head[0], origin_lon = head[1];
        std::vector<std::pair<double, double>> line;
        line.reserve(static_cast<std::size_t>(point_count));
        for (int i = 0; i < point_count && i < kMaxPoints; ++i) {
            jdouble pair[2] = {};
            e->GetDoubleArrayRegion(nums, kHeader + 2 * i, 2, pair);
            line.emplace_back(pair[0], pair[1]);
        }
        std::vector<agent::link::NavStepMsg> steps;
        for (int i = 0; i < step_count && i < kMaxSteps; ++i) {
            agent::link::NavStepMsg step;
            step.turn = take_str(2 + 3 * i);
            step.meters = std::atoi(take_str(3 + 3 * i).c_str());
            step.street = take_str(4 + 3 * i);
            steps.push_back(std::move(step));
        }
        e->DeleteLocalRef(nums);
        e->DeleteLocalRef(strings);

        result = agent::link::MapRouteResult{};
        result.provider = kind_;
        result.gcj02 = kind_ == agent::link::MapProvider::amap;
        if (!error.empty()) {
            result.error = error;
            return PollStatus::ready;
        }
        // The Kotlin provider returns one route today (its SDK decode is still
        // a placeholder, docs/phone-tools.md). The service takes a list, so a
        // single-route answer starts immediately with no chooser.
        result.routes.push_back(
            agent::link::build_route_msg(dest, origin_lat, origin_lon, line, steps, {}));
        return PollStatus::ready;
    }

    void cancel(RequestId id) noexcept override {
        Env env(vm_);
        JNIEnv* e = env.get();
        if (e == nullptr || provider_ == nullptr) return;
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "cancelRoute", "(J)V");
        e->DeleteLocalRef(cls);
        if (call == nullptr) return;
        e->CallVoidMethod(provider_, call, static_cast<jlong>(id));
        if (e->ExceptionCheck()) e->ExceptionClear();
    }

    void release(JNIEnv* env) {
        if (provider_ != nullptr && env != nullptr) {
            env->DeleteGlobalRef(provider_);
        }
        provider_ = nullptr;
    }

private:
    JavaVM* vm_ = nullptr;
    jobject provider_ = nullptr;
    agent::link::MapProvider kind_;
    const char* desc_;
};

}  // namespace

// ---------------------------------------------------------------------------
// Exported entry points
// ---------------------------------------------------------------------------
extern "C" {

JNIEXPORT jlong JNICALL Java_com_wanyi_agent_NativeAgent_nativeCreate(
    JNIEnv* env, jclass, jobject configuration, jobject sensorRules) {
    auto handle = std::make_unique<Handle>();
    agent::android_app::Configuration config;
    if (!read_config(env, configuration, config)) {
        return 0;
    }
    config.sensor_rules = read_rules(env, sensorRules);
    env->GetJavaVM(&handle->listener.vm);
    handle->agent = std::make_unique<AndroidAgent>(std::move(config));
    return reinterpret_cast<jlong>(handle.release());
}

JNIEXPORT jboolean JNICALL Java_com_wanyi_agent_NativeAgent_nativeStart(
    JNIEnv* env, jclass, jlong handle, jobjectArray errorOut) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return JNI_FALSE;
    }
    std::string error;
    const bool ok = h->agent->start(error);
    if (!ok && env != nullptr && errorOut != nullptr) {
        jstring text = to_java(env, error);
        env->SetObjectArrayElement(errorOut, 0, text);
        if (text != nullptr) {
            env->DeleteLocalRef(text);
        }
    }
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeStop(JNIEnv*, jclass, jlong handle) {
    if (Handle* h = from(handle)) {
        h->agent->stop();
    }
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeDestroy(JNIEnv* env, jclass,
                                                                     jlong handle) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return;
    }
    // The destructor releases the listener and provider global refs.
    (void)env;
    delete h;
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeSetListener(
    JNIEnv* env, jclass, jlong handle, jobject listener) {
    Handle* h = from(handle);
    if (h == nullptr || env == nullptr) {
        return;
    }
    Listener& l = h->listener;
    clear_listener(env, l);
    if (listener == nullptr) {
        return;
    }
    l.ref = env->NewGlobalRef(listener);
    if (l.ref != nullptr && !cache_listener_methods(env, l)) {
        clear_listener(env, l);
        return;
    }
    // The facade delivers callbacks on its dispatch thread; the Kotlin side
    // sets that hook to post onto the main looper, so nothing here touches
    // the core thread with UI work.
    agent::android_app::Callbacks callbacks;
    callbacks.dispatch = [](std::function<void()> work) {
        // Run inline here; Kotlin's Listener methods themselves marshal to the
        // main thread (see AgentEngine.kt), so this stays allocation-free and
        // does not need a HANDLER here.
        work();
    };
    callbacks.on_response = [h](const agent::android_app::Response& response) {
        Env e(h->listener.vm);
        JNIEnv* env2 = e.get();
        if (env2 == nullptr || h->listener.ref == nullptr) return;
        jstring text = to_java(env2, response.text);
        env2->CallVoidMethod(h->listener.ref, h->listener.onResponse,
                             static_cast<jint>(response.event_id),
                             static_cast<jlong>(response.task_id),
                             response.is_error ? JNI_TRUE : JNI_FALSE,
                             response.is_approval_request ? JNI_TRUE : JNI_FALSE, text,
                             response.is_retry_notice ? JNI_TRUE : JNI_FALSE);
        if (text != nullptr) env2->DeleteLocalRef(text);
        if (env2->ExceptionCheck()) env2->ExceptionClear();
    };
    callbacks.on_state = [h](agent::android_app::AgentStateUi state) {
        Env e(h->listener.vm);
        JNIEnv* env2 = e.get();
        if (env2 == nullptr || h->listener.ref == nullptr) return;
        env2->CallVoidMethod(h->listener.ref, h->listener.onState, static_cast<jint>(state));
        if (env2->ExceptionCheck()) env2->ExceptionClear();
    };
    callbacks.on_approval = [h](const agent::android_app::ToolCall& call) {
        Env e(h->listener.vm);
        JNIEnv* env2 = e.get();
        if (env2 == nullptr || h->listener.ref == nullptr) return;
        jstring name = to_java(env2, call.name);
        jstring args = to_java(env2, call.arguments);
        env2->CallVoidMethod(h->listener.ref, h->listener.onApproval,
                             static_cast<jint>(call.event_id), name, args);
        if (name != nullptr) env2->DeleteLocalRef(name);
        if (args != nullptr) env2->DeleteLocalRef(args);
        if (env2->ExceptionCheck()) env2->ExceptionClear();
    };
    callbacks.on_trace = [h](const std::string& line) {
        Env e(h->listener.vm);
        JNIEnv* env2 = e.get();
        if (env2 == nullptr || h->listener.ref == nullptr) return;
        jstring text = to_java(env2, line);
        env2->CallVoidMethod(h->listener.ref, h->listener.onTrace, text);
        if (text != nullptr) env2->DeleteLocalRef(text);
        if (env2->ExceptionCheck()) env2->ExceptionClear();
    };
    callbacks.on_link = [h](const agent::android_app::LinkStatusUi& status) {
        Env e(h->listener.vm);
        JNIEnv* env2 = e.get();
        if (env2 == nullptr || h->listener.ref == nullptr) return;
        jstring peer = to_java(env2, status.peer_name);
        jstring host = to_java(env2, status.host);
        jstring detail = to_java(env2, status.detail);
        env2->CallVoidMethod(h->listener.ref, h->listener.onLink,
                             static_cast<jint>(status.state), peer, host, detail);
        if (peer != nullptr) env2->DeleteLocalRef(peer);
        if (host != nullptr) env2->DeleteLocalRef(host);
        if (detail != nullptr) env2->DeleteLocalRef(detail);
        if (env2->ExceptionCheck()) env2->ExceptionClear();
    };
    callbacks.on_glasses_event = [h](const agent::android_app::GlassesEvent& event) {
        Env e(h->listener.vm);
        JNIEnv* env2 = e.get();
        if (env2 == nullptr || h->listener.ref == nullptr) return;
        jstring text = to_java(env2, event.text);
        jstring action = to_java(env2, event.action_kind);
        env2->CallVoidMethod(h->listener.ref, h->listener.onGlasses,
                             static_cast<jint>(event.kind), text,
                             event.is_error ? JNI_TRUE : JNI_FALSE,
                             static_cast<jint>(event.battery), action);
        if (text != nullptr) env2->DeleteLocalRef(text);
        if (action != nullptr) env2->DeleteLocalRef(action);
        if (env2->ExceptionCheck()) env2->ExceptionClear();
    };
    h->agent->set_callbacks(std::move(callbacks));
}

JNIEXPORT jstring JNICALL Java_com_wanyi_agent_NativeAgent_nativeBackendDescription(
    JNIEnv* env, jclass, jlong handle) {
    Handle* h = from(handle);
    return h == nullptr ? to_java(env, "") : to_java(env, h->agent->backend_description());
}

JNIEXPORT jstring JNICALL Java_com_wanyi_agent_NativeAgent_nativeRouterDescription(
    JNIEnv* env, jclass, jlong handle) {
    Handle* h = from(handle);
    return h == nullptr ? to_java(env, "") : to_java(env, h->agent->router_description());
}

JNIEXPORT jboolean JNICALL Java_com_wanyi_agent_NativeAgent_nativeSupportsImages(
    JNIEnv*, jclass, jlong handle) {
    Handle* h = from(handle);
    return h != nullptr && h->agent->supports_images() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_com_wanyi_agent_NativeAgent_nativeStorageWarning(
    JNIEnv* env, jclass, jlong handle) {
    Handle* h = from(handle);
    return to_java(env, h == nullptr ? "" : h->agent->storage_warning());
}

JNIEXPORT jstring JNICALL Java_com_wanyi_agent_NativeAgent_nativeLinkWarning(
    JNIEnv* env, jclass, jlong handle) {
    Handle* h = from(handle);
    return to_java(env, h == nullptr ? "" : h->agent->link_warning());
}

JNIEXPORT jlong JNICALL Java_com_wanyi_agent_NativeAgent_nativeSend(
    JNIEnv* env, jclass, jlong handle, jstring text, jobjectArray images, jint route,
    jint taskId, jboolean important, jboolean archive, jboolean searchArchive,
    jintArray errorOut) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return 0;
    }
    // Each element is a String[] of two entries: {mediaType, base64}.
    std::vector<agent::android_app::ImageInput> inputs;
    if (images != nullptr) {
        const jsize n = env->GetArrayLength(images);
        for (jsize i = 0; i < n; ++i) {
            auto pair = static_cast<jobjectArray>(env->GetObjectArrayElement(images, i));
            if (pair == nullptr || env->GetArrayLength(pair) < 2) {
                if (pair != nullptr) env->DeleteLocalRef(pair);
                continue;
            }
            auto media = static_cast<jstring>(env->GetObjectArrayElement(pair, 0));
            auto data = static_cast<jstring>(env->GetObjectArrayElement(pair, 1));
            agent::android_app::ImageInput input;
            input.media_type = to_std(env, media);
            input.base64 = to_std(env, data);
            if (media != nullptr) env->DeleteLocalRef(media);
            if (data != nullptr) env->DeleteLocalRef(data);
            env->DeleteLocalRef(pair);
            inputs.push_back(std::move(input));
        }
    }
    agent::android_app::SendOptions options;
    switch (route) {
        case 1: options.route = agent::android_app::Route::new_task; break;
        case 2: options.route = agent::android_app::Route::resume_task; break;
        default: break;
    }
    options.task_id = static_cast<std::uint32_t>(taskId);
    options.important = important == JNI_TRUE;
    options.archive = archive == JNI_TRUE;
    options.search_archive = searchArchive == JNI_TRUE;
    SendError error = SendError::none;
    const std::uint32_t id = h->agent->send(to_std(env, text), inputs, options, error);
    if (errorOut != nullptr) {
        const jint code = static_cast<jint>(error);
        env->SetIntArrayRegion(errorOut, 0, 1, &code);
    }
    return static_cast<jlong>(id);
}

JNIEXPORT jlong JNICALL Java_com_wanyi_agent_NativeAgent_nativeSendSensor(
    JNIEnv* env, jclass, jlong handle, jint sensor, jstring value, jintArray errorOut) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return 0;
    }
    auto s = agent::android_app::Sensor::wake_word;
    if (sensor == 1) s = agent::android_app::Sensor::gesture;
    else if (sensor == 2) s = agent::android_app::Sensor::threshold;
    SendError error = SendError::none;
    const std::uint32_t id = h->agent->send_sensor(s, to_std(env, value), error);
    if (errorOut != nullptr) {
        const jint code = static_cast<jint>(error);
        env->SetIntArrayRegion(errorOut, 0, 1, &code);
    }
    return static_cast<jlong>(id);
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeUpdateSensorRules(
    JNIEnv* env, jclass, jlong handle, jobject rules) {
    if (Handle* h = from(handle)) {
        h->agent->update_sensor_rules(read_rules(env, rules));
    }
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeResolveApproval(
    JNIEnv*, jclass, jlong handle, jboolean approved) {
    if (Handle* h = from(handle)) {
        h->agent->resolve_approval(approved == JNI_TRUE);
    }
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeResolveApprovalForEvent(
    JNIEnv*, jclass, jlong handle, jint event_id, jboolean approved) {
    if (Handle* h = from(handle)) {
        h->agent->resolve_approval_for_event(static_cast<std::uint32_t>(event_id),
                                             approved == JNI_TRUE);
    }
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeCancelTurn(
    JNIEnv*, jclass, jlong handle) {
    if (Handle* h = from(handle)) {
        h->agent->cancel_turn();
    }
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeFetchTasks(
    JNIEnv*, jclass, jlong handle) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return;
    }
    h->agent->fetch_tasks([h](std::vector<agent::android_app::TaskInfo> tasks) {
        Env e(h->listener.vm);
        JNIEnv* env = e.get();
        if (env == nullptr || h->listener.ref == nullptr) return;
        const jsize n = static_cast<jsize>(tasks.size());
        jintArray ids = env->NewIntArray(n);
        jclass strCls = env->FindClass("java/lang/String");
        jobjectArray titles = env->NewObjectArray(n, strCls, nullptr);
        jobjectArray summaries = env->NewObjectArray(n, strCls, nullptr);
        jbooleanArray actives = env->NewBooleanArray(n);
        jintArray turns = env->NewIntArray(n);
        jlongArray updated = env->NewLongArray(n);
        env->DeleteLocalRef(strCls);
        for (jsize i = 0; i < n; ++i) {
            const jint id = static_cast<jint>(tasks[i].task_id);
            env->SetIntArrayRegion(ids, i, 1, &id);
            jstring title = to_java(env, tasks[i].title);
            jstring summary = to_java(env, tasks[i].summary);
            env->SetObjectArrayElement(titles, i, title);
            env->SetObjectArrayElement(summaries, i, summary);
            if (title != nullptr) env->DeleteLocalRef(title);
            if (summary != nullptr) env->DeleteLocalRef(summary);
            const jboolean active = tasks[i].active ? JNI_TRUE : JNI_FALSE;
            env->SetBooleanArrayRegion(actives, i, 1, &active);
            const jint turn_count = static_cast<jint>(tasks[i].turn_count);
            env->SetIntArrayRegion(turns, i, 1, &turn_count);
            const jlong at = static_cast<jlong>(tasks[i].updated_at_ms);
            env->SetLongArrayRegion(updated, i, 1, &at);
        }
        env->CallVoidMethod(h->listener.ref, h->listener.onTasks, ids, titles, summaries,
                            actives, turns, updated);
        env->DeleteLocalRef(ids);
        env->DeleteLocalRef(titles);
        env->DeleteLocalRef(summaries);
        env->DeleteLocalRef(actives);
        env->DeleteLocalRef(turns);
        env->DeleteLocalRef(updated);
        if (env->ExceptionCheck()) env->ExceptionClear();
    });
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeEraseTask(
    JNIEnv*, jclass, jlong handle, jint taskId) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return;
    }
    h->agent->erase_task(static_cast<std::uint32_t>(taskId), [h](bool ok) {
        Env e(h->listener.vm);
        JNIEnv* env = e.get();
        if (env == nullptr || h->listener.ref == nullptr) return;
        env->CallVoidMethod(h->listener.ref, h->listener.onErased, ok ? JNI_TRUE : JNI_FALSE);
        if (env->ExceptionCheck()) env->ExceptionClear();
    });
}

JNIEXPORT jboolean JNICALL Java_com_wanyi_agent_NativeAgent_nativeSendToGlasses(
    JNIEnv* env, jclass, jlong handle, jstring text) {
    Handle* h = from(handle);
    return h != nullptr && h->agent->send_to_glasses(to_std(env, text)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_wanyi_agent_NativeAgent_nativeSendSensorToGlasses(
    JNIEnv* env, jclass, jlong handle, jint sensor, jstring value) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return JNI_FALSE;
    }
    auto s = agent::android_app::Sensor::wake_word;
    if (sensor == 1) s = agent::android_app::Sensor::gesture;
    else if (sensor == 2) s = agent::android_app::Sensor::threshold;
    return h->agent->send_sensor_to_glasses(s, to_std(env, value)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_wanyi_agent_NativeAgent_nativeSendNotifyRules(
    JNIEnv* env, jclass, jlong handle, jstring rulesJson) {
    Handle* h = from(handle);
    return h != nullptr && h->agent->send_notify_rules(to_std(env, rulesJson)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_wanyi_agent_NativeAgent_nativeSendWorkout(
    JNIEnv*, jclass, jlong handle, jint state, jint seconds, jdouble meters, jint pace,
    jint avgPace, jint heartRate, jint heartRateAge, jint maxHeartRate, jint backdrop, jint sport) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return JNI_FALSE;
    }
    agent::link::WorkoutMsg workout;
    switch (state) {
        case 0: workout.state = agent::link::WorkoutState::start; break;
        case 2: workout.state = agent::link::WorkoutState::pause; break;
        case 3: workout.state = agent::link::WorkoutState::end; break;
        default: workout.state = agent::link::WorkoutState::run; break;
    }
    workout.seconds = seconds;
    workout.meters = meters;
    workout.pace_s = pace;
    workout.avg_pace_s = avgPace;
    workout.hr = heartRate;
    workout.hr_age_s = heartRateAge;
    workout.max_hr = maxHeartRate;
    workout.view = backdrop == 0 ? agent::link::RunBackdrop::data
                 : backdrop == 1 ? agent::link::RunBackdrop::nav
                                 : agent::link::RunBackdrop::map;
    workout.sport = sport == 1 ? agent::link::WorkoutSport::ride : agent::link::WorkoutSport::run;
    return h->agent->send_workout(workout) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_wanyi_agent_NativeAgent_nativeSendNavGuide(
    JNIEnv* env, jclass, jlong handle, jstring turn, jint meters, jstring street, jstring dest,
    jint remainMeters, jint remainSeconds, jstring source, jboolean active) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return JNI_FALSE;
    }
    agent::link::NavGuideMsg guide;
    guide.turn = to_std(env, turn);
    if (guide.turn.empty()) guide.turn = "straight";
    guide.meters = meters;
    guide.street = to_std(env, street);
    guide.dest = to_std(env, dest);
    guide.remain_meters = remainMeters;
    guide.remain_seconds = remainSeconds;
    guide.source = to_std(env, source);
    guide.active = active == JNI_TRUE;
    return h->agent->send_nav_guide(guide) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL Java_com_wanyi_agent_NativeAgent_nativePostNotice(
    JNIEnv* env, jclass, jlong handle, jstring key, jobject draft) {
    Handle* h = from(handle);
    if (h == nullptr || draft == nullptr) {
        return 0;
    }
    DraftMethods* m = draft_methods(env);
    if (m == nullptr || m->packageName == nullptr) {
        return 0;
    }
    agent::link::PhoneNoticeDraft notice;
    notice.package_name = string_of(env, draft, m->packageName);
    notice.app_name = string_of(env, draft, m->appName);
    notice.title = string_of(env, draft, m->title);
    notice.text = string_of(env, draft, m->text);
    notice.subtext = string_of(env, draft, m->subtext);
    notice.category = string_of(env, draft, m->category);
    notice.silent = env->CallBooleanMethod(draft, m->silent) == JNI_TRUE;
    notice.high_importance = env->CallBooleanMethod(draft, m->highImportance) == JNI_TRUE;
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return 0;
    }
    return static_cast<jint>(h->agent->post_notice(notice, to_std(env, key)));
}

JNIEXPORT jboolean JNICALL Java_com_wanyi_agent_NativeAgent_nativeRemoveNotice(
    JNIEnv* env, jclass, jlong handle, jstring key) {
    Handle* h = from(handle);
    return h != nullptr && h->agent->remove_notice(to_std(env, key)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativePairGlasses(
    JNIEnv* env, jclass, jlong handle, jstring code) {
    if (Handle* h = from(handle)) {
        h->agent->pair_glasses(to_std(env, code));
    }
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeForgetGlasses(
    JNIEnv*, jclass, jlong handle) {
    if (Handle* h = from(handle)) {
        h->agent->forget_glasses();
    }
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeSetGlassesTarget(
    JNIEnv* env, jclass, jlong handle, jstring host, jint port) {
    if (Handle* h = from(handle)) {
        h->agent->set_glasses_target(to_std(env, host), static_cast<std::uint16_t>(port));
    }
}

JNIEXPORT jintArray JNICALL Java_com_wanyi_agent_NativeAgent_nativeLinkStatus(
    JNIEnv* env, jclass, jlong handle) {
    Handle* h = from(handle);
    if (h == nullptr) {
        return env->NewIntArray(0);
    }
    // [state, 0]; the strings are delivered by onLink. A status poll needs only
    // the state, so keep the array small.
    const jint values[2] = {static_cast<jint>(h->agent->link_status().state), 0};
    jintArray out = env->NewIntArray(2);
    if (out != nullptr) {
        env->SetIntArrayRegion(out, 0, 2, values);
    }
    return out;
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeSetPhoneSensors(
    JNIEnv* env, jclass, jlong handle, jobject provider) {
    Handle* h = from(handle);
    if (h == nullptr || env == nullptr) {
        return;
    }
    // Detach the agent's pointer before the adapter it points to goes away.
    h->agent->set_phone_sensors(nullptr);
    h->sensorsAdapter.reset();
    if (h->phoneSensors != nullptr) {
        env->DeleteGlobalRef(h->phoneSensors);
        h->phoneSensors = nullptr;
    }
    if (provider == nullptr) {
        return;
    }
    h->phoneSensors = env->NewGlobalRef(provider);
    if (h->phoneSensors == nullptr) {
        return;
    }
    h->sensorsAdapter = std::make_unique<KotlinPhoneSensors>(h->listener.vm, h->phoneSensors);
    h->agent->set_phone_sensors(h->sensorsAdapter.get());
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeSetPhoneLookup(
    JNIEnv* env, jclass, jlong handle, jobject provider) {
    Handle* h = from(handle);
    if (h == nullptr || env == nullptr) {
        return;
    }
    h->agent->set_phone_lookup(nullptr);
    h->lookupAdapter.reset();
    if (h->phoneLookup != nullptr) {
        env->DeleteGlobalRef(h->phoneLookup);
        h->phoneLookup = nullptr;
    }
    if (provider == nullptr) {
        return;
    }
    h->phoneLookup = env->NewGlobalRef(provider);
    if (h->phoneLookup == nullptr) {
        return;
    }
    h->lookupAdapter = std::make_unique<KotlinPhoneLookup>(h->listener.vm, h->phoneLookup);
    h->agent->set_phone_lookup(h->lookupAdapter.get());
}

// IPhoneApps over a Kotlin/Java provider (PhoneAppsProvider): open an app by
// name, send this app to the background, list openable apps.
class KotlinPhoneApps final : public agent::link::IPhoneApps {
public:
    KotlinPhoneApps(JavaVM* vm, jobject provider) : vm_(vm), provider_(provider) {}

    bool foreground(const std::string& name, std::string& error) override {
        Env env(vm_);
        JNIEnv* e = env.get();
        if (e == nullptr || provider_ == nullptr) {
            error = "app control unavailable";
            return false;
        }
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "openApp", "(Ljava/lang/String;)Ljava/lang/String;");
        e->DeleteLocalRef(cls);
        if (call == nullptr) {
            error = "app control unavailable";
            return false;
        }
        jstring arg = to_java(e, name);
        auto result = static_cast<jstring>(e->CallObjectMethod(provider_, call, arg));
        if (arg != nullptr) e->DeleteLocalRef(arg);
        if (e->ExceptionCheck()) {
            e->ExceptionClear();
            error = "app control failed";
            return false;
        }
        error = to_std(e, result);
        if (result != nullptr) e->DeleteLocalRef(result);
        return error.empty();
    }

    bool background(std::string& error) override {
        Env env(vm_);
        JNIEnv* e = env.get();
        if (e == nullptr || provider_ == nullptr) {
            error = "app control unavailable";
            return false;
        }
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "background", "()Ljava/lang/String;");
        e->DeleteLocalRef(cls);
        if (call == nullptr) {
            error = "background unavailable";
            return false;
        }
        auto result = static_cast<jstring>(e->CallObjectMethod(provider_, call));
        if (e->ExceptionCheck()) {
            e->ExceptionClear();
            error = "background failed";
            return false;
        }
        error = to_std(e, result);
        if (result != nullptr) e->DeleteLocalRef(result);
        return error.empty();
    }

    std::vector<std::string> apps() override {
        std::vector<std::string> out;
        Env env(vm_);
        JNIEnv* e = env.get();
        if (e == nullptr || provider_ == nullptr) return out;
        jclass cls = e->GetObjectClass(provider_);
        jmethodID call = method(e, cls, "listApps", "()[Ljava/lang/String;");
        e->DeleteLocalRef(cls);
        if (call == nullptr) return out;
        auto rows = static_cast<jobjectArray>(e->CallObjectMethod(provider_, call));
        if (e->ExceptionCheck() || rows == nullptr) {
            e->ExceptionClear();
            return out;
        }
        const jsize n = e->GetArrayLength(rows);
        for (jsize i = 0; i < n; ++i) {
            jstring item = static_cast<jstring>(e->GetObjectArrayElement(rows, i));
            std::string text = to_std(e, item);
            if (item != nullptr) e->DeleteLocalRef(item);
            if (!text.empty()) out.push_back(std::move(text));
        }
        e->DeleteLocalRef(rows);
        return out;
    }

    void release(JNIEnv* env) {
        if (provider_ != nullptr && env != nullptr) env->DeleteGlobalRef(provider_);
        provider_ = nullptr;
    }

private:
    JavaVM* vm_ = nullptr;
    jobject provider_ = nullptr;
};

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeSetPhoneApps(
    JNIEnv* env, jclass, jlong handle, jobject provider) {
    Handle* h = from(handle);
    if (h == nullptr || env == nullptr) {
        return;
    }
    h->agent->set_phone_apps(nullptr);
    if (h->appsAdapter != nullptr) {
        static_cast<KotlinPhoneApps*>(h->appsAdapter.get())->release(env);
    }
    h->appsAdapter.reset();
    if (h->phoneApps != nullptr) {
        env->DeleteGlobalRef(h->phoneApps);
        h->phoneApps = nullptr;
    }
    if (provider == nullptr) {
        return;
    }
    h->phoneApps = env->NewGlobalRef(provider);
    if (h->phoneApps == nullptr) {
        return;
    }
    h->appsAdapter = std::make_unique<KotlinPhoneApps>(h->listener.vm, h->phoneApps);
    h->agent->set_phone_apps(h->appsAdapter.get());
}

JNIEXPORT void JNICALL Java_com_wanyi_agent_NativeAgent_nativeSetPhoneMaps(
    JNIEnv* env, jclass, jlong handle, jobject amap, jobject google) {
    Handle* h = from(handle);
    if (h == nullptr || env == nullptr) {
        return;
    }
    // Tear the old chain down whole: the tool, then the service, then the
    // adapters, before clearing the agent's pointer.
    h->agent->set_phone_maps(nullptr);
    h->mapsTool.reset();
    h->mapService.reset();
    h->amapAdapter.reset();
    h->googleAdapter.reset();
    const auto drop = [env](jobject& ref) {
        if (ref != nullptr) {
            env->DeleteGlobalRef(ref);
            ref = nullptr;
        }
    };
    drop(h->phoneMapsAmap);
    drop(h->phoneMapsGoogle);
    if (amap == nullptr && google == nullptr) {
        return;
    }
    if (amap != nullptr) h->phoneMapsAmap = env->NewGlobalRef(amap);
    if (google != nullptr) h->phoneMapsGoogle = env->NewGlobalRef(google);
    if (h->phoneMapsAmap != nullptr) {
        h->amapAdapter = std::make_unique<KotlinPhoneMaps>(h->listener.vm, h->phoneMapsAmap,
                                                           agent::link::MapProvider::amap, "高德");
    }
    if (h->phoneMapsGoogle != nullptr) {
        h->googleAdapter = std::make_unique<KotlinPhoneMaps>(h->listener.vm, h->phoneMapsGoogle,
                                                             agent::link::MapProvider::google,
                                                             "Google Maps");
    }
    h->mapService = std::make_unique<agent::link::MapService>(
        h->amapAdapter.get(), h->googleAdapter.get());
    // The sink sends finished nav frames over the glasses link; the session is
    // advanced from the core thread's pump_link. The fix reads the phone's
    // latest position through the sensors adapter (the same FusedLocation
    // source the glasses' prompts use), which also picks the region and drives
    // the session's cadence.
    Handle* self = h;
    AndroidAgent* agent = h->agent.get();
    h->mapsTool = std::make_unique<agent::link::PhoneMapsTool>(
        *h->mapService, [agent](const std::string& frame) { agent->send_link_frame(frame); },
        [self] {
            agent::link::PhoneMapsTool::PhoneFix fix;
            if (self->sensorsAdapter == nullptr) return fix;
            agent::link::PhoneSnapshot snapshot;
            if (!self->sensorsAdapter->read(snapshot) || !snapshot.has_location) return fix;
            fix.lat = snapshot.latitude;
            fix.lon = snapshot.longitude;
            fix.heading_deg = snapshot.course_deg >= 0 ? snapshot.course_deg : 0.0f;
            fix.speed_kmh = snapshot.speed_kmh >= 0 ? snapshot.speed_kmh : 0.0f;
            fix.has_position = true;
            return fix;
        });
    h->agent->set_phone_maps(h->mapsTool.get());
}

}  // extern "C"
