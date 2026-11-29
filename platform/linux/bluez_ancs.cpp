#include "bluez_ancs.hpp"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

namespace agent::linux_bt {
namespace {

constexpr const char* kBluez = "org.bluez";
constexpr const char* kAdapterIface = "org.bluez.Adapter1";
constexpr const char* kDeviceIface = "org.bluez.Device1";
constexpr const char* kServiceIface = "org.bluez.GattService1";
constexpr const char* kCharIface = "org.bluez.GattCharacteristic1";
constexpr const char* kAdvPath = "/com/wanyi/ancs/advertisement0";
constexpr const char* kAgentPath = "/com/wanyi/ancs/agent";
constexpr std::uint16_t kAppearanceEyeglasses = 0x01C0;
constexpr int kCallTimeoutMs = 30000;
constexpr std::uint32_t kDiscoverWaitMs = 4000;

constexpr const char* kIntrospection = R"XML(
<node>
  <interface name="org.bluez.LEAdvertisement1">
    <method name="Release"/>
    <property name="Type" type="s" access="read"/>
    <property name="LocalName" type="s" access="read"/>
    <property name="Appearance" type="q" access="read"/>
    <property name="SolicitUUIDs" type="as" access="read"/>
  </interface>
  <interface name="org.bluez.Agent1">
    <method name="Release"/>
    <method name="RequestPinCode"><arg type="o" direction="in"/><arg type="s" direction="out"/></method>
    <method name="DisplayPinCode"><arg type="o" direction="in"/><arg type="s" direction="in"/></method>
    <method name="RequestPasskey"><arg type="o" direction="in"/><arg type="u" direction="out"/></method>
    <method name="DisplayPasskey"><arg type="o" direction="in"/><arg type="u" direction="in"/><arg type="q" direction="in"/></method>
    <method name="RequestConfirmation"><arg type="o" direction="in"/><arg type="u" direction="in"/></method>
    <method name="RequestAuthorization"><arg type="o" direction="in"/></method>
    <method name="AuthorizeService"><arg type="o" direction="in"/><arg type="s" direction="in"/></method>
    <method name="Cancel"/>
  </interface>
</node>)XML";

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// A D-Bus error's name and message (GDBus puts the remote name in front).
void split_error(GError* error, std::string& name, std::string& message) {
    name.clear();
    message = error != nullptr && error->message != nullptr ? error->message : "";
    if (error == nullptr) return;
    if (gchar* remote = g_dbus_error_get_remote_error(error)) {
        name = remote;
        g_free(remote);
        g_dbus_error_strip_remote_error(error);
        message = error->message != nullptr ? error->message : "";
    }
}

struct Obj {
    bool device = false, service = false, characteristic = false;
    bool connected = false, paired = false, resolved = false;
    std::string uuid;
    std::string parent;  // Device of a service, Service of a characteristic
};

}  // namespace

std::uint8_t parse_bluez_att_error(const std::string& name, const std::string& message) {
    const std::string m = lower(message);
    const std::size_t at = m.find("att error: 0x");
    if (at != std::string::npos) {
        return static_cast<std::uint8_t>(std::strtoul(m.c_str() + at + 13, nullptr, 16) & 0xFF);
    }
    if (m.find("insufficient encryption") != std::string::npos) return link::kAttInsufficientEncryption;
    if (m.find("insufficient authentication") != std::string::npos || m.find("not paired") != std::string::npos ||
        name == "org.bluez.Error.NotPermitted" || name == "org.bluez.Error.NotAuthorized") {
        return link::kAttInsufficientAuthentication;
    }
    return 0;
}

struct BluezAncs::Impl {
    BluezAncs* owner = nullptr;
    BluezAncsConfig config;
    Log log;
    Passkey passkey;
    link::AncsSession* session = nullptr;

    GMainContext* context = nullptr;
    GDBusConnection* bus = nullptr;
    GDBusNodeInfo* node = nullptr;
    std::vector<guint> registrations;
    std::vector<guint> subscriptions;
    std::string adapter_path;

    std::map<std::string, Obj> objects;
    std::string device;
    bool adv_registered = false, adv_wanted = false, adv_pending = false;
    bool discover_pending = false;
    std::uint32_t discover_deadline = 0;
    std::string ns_path, cp_path, ds_path;
    struct Notify {
        int fd = -1;
        GSource* source = nullptr;
    };
    Notify ns_notify, ds_notify;
    bool ns_value_fallback = false, ds_value_fallback = false;
    std::deque<std::function<void()>> deferred;

    void say(const std::string& line) const {
        if (log) log("蓝牙 " + line);
    }

    // ------------------------------------------------------------ objects

    void apply_props(const std::string& path, const char* iface, GVariant* props) {
        Obj& o = objects[path];
        const bool is_device = std::strcmp(iface, kDeviceIface) == 0;
        const bool is_service = std::strcmp(iface, kServiceIface) == 0;
        const bool is_char = std::strcmp(iface, kCharIface) == 0;
        if (!is_device && !is_service && !is_char) return;
        o.device = o.device || is_device;
        o.service = o.service || is_service;
        o.characteristic = o.characteristic || is_char;
        GVariantIter it;
        const gchar* key = nullptr;
        GVariant* value = nullptr;
        g_variant_iter_init(&it, props);
        while (g_variant_iter_next(&it, "{&sv}", &key, &value)) {
            if (std::strcmp(key, "Connected") == 0) o.connected = g_variant_get_boolean(value);
            else if (std::strcmp(key, "Paired") == 0) o.paired = g_variant_get_boolean(value);
            else if (std::strcmp(key, "ServicesResolved") == 0) o.resolved = g_variant_get_boolean(value);
            else if (std::strcmp(key, "UUID") == 0) o.uuid = lower(g_variant_get_string(value, nullptr));
            else if ((std::strcmp(key, "Device") == 0 && is_service) || (std::strcmp(key, "Service") == 0 && is_char)) {
                o.parent = g_variant_get_string(value, nullptr);
            } else if (std::strcmp(key, "Value") == 0 && is_char) {
                on_value(path, value);
            }
            g_variant_unref(value);
        }
    }

    // StartNotify fallback: notifications as "Value" property changes.
    void on_value(const std::string& path, GVariant* value) {
        const bool ns = path == ns_path && ns_value_fallback;
        const bool ds = path == ds_path && ds_value_fallback;
        if ((!ns && !ds) || session == nullptr) return;
        gsize n = 0;
        const auto* bytes = static_cast<const std::uint8_t*>(g_variant_get_fixed_array(value, &n, 1));
        session->on_notify(ns ? link::AncsChar::notification_source : link::AncsChar::data_source, bytes, n);
    }

    bool under_adapter(const std::string& path) const { return path.rfind(adapter_path + "/", 0) == 0; }

    // A device connecting / disconnecting / pairing.
    void device_changed(const std::string& path) {
        const Obj& o = objects[path];
        if (!o.device || !under_adapter(path)) return;
        if (device.empty() && o.connected) {
            device = path;
            say("手机已连接：" + path + (o.paired ? "（已绑定）" : ""));
            if (session != nullptr) session->on_connected(o.paired);
        } else if (path == device && !o.connected) {
            say("手机断开：" + path);
            reset_device();
            if (session != nullptr) session->on_disconnected();
        }
        check_discovery();
    }

    void reset_device() {
        device.clear();
        ns_path.clear();
        cp_path.clear();
        ds_path.clear();
        close_notify(ns_notify);
        close_notify(ds_notify);
        ns_value_fallback = ds_value_fallback = false;
        discover_pending = false;
    }

    void check_discovery() {
        if (!discover_pending || device.empty()) return;
        const Obj& dev = objects[device];
        std::string service;
        if (dev.resolved) {
            for (const auto& kv : objects) {
                if (kv.second.service && kv.second.parent == device && kv.second.uuid == link::kAncsServiceUuid) {
                    service = kv.first;
                }
            }
        }
        std::string ns, cp, ds;
        if (!service.empty()) {
            for (const auto& kv : objects) {
                if (!kv.second.characteristic || kv.second.parent != service) continue;
                if (kv.second.uuid == link::kAncsNotificationSourceUuid) ns = kv.first;
                if (kv.second.uuid == link::kAncsControlPointUuid) cp = kv.first;
                if (kv.second.uuid == link::kAncsDataSourceUuid) ds = kv.first;
            }
        }
        const bool found = !ns.empty() && !cp.empty() && !ds.empty();
        // Unpaired: iOS hides ANCS until the link is encrypted, no point waiting.
        // Paired: it may still come (Service Changed after encryption).
        if (found || (dev.resolved && !dev.paired) || now_ms() >= discover_deadline) {
            discover_pending = false;
            ns_path = ns;
            cp_path = cp;
            ds_path = ds;
            say(found ? "找到 ANCS 服务" : "手机上没有 ANCS（未绑定，或未允许共享通知）");
            if (session != nullptr) session->on_discovered(found);
        }
    }

    void load_objects() {
        GError* error = nullptr;
        GVariant* reply = g_dbus_connection_call_sync(
            bus, kBluez, "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", nullptr,
            G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &error);
        if (reply == nullptr) {
            say(std::string("读取 BlueZ 对象失败：") + (error != nullptr ? error->message : ""));
            g_clear_error(&error);
            return;
        }
        GVariant* objs = g_variant_get_child_value(reply, 0);
        GVariantIter it;
        const gchar* path = nullptr;
        GVariant* ifaces = nullptr;
        g_variant_iter_init(&it, objs);
        while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
            add_interfaces(path, ifaces);
            g_variant_unref(ifaces);
        }
        g_variant_unref(objs);
        g_variant_unref(reply);
    }

    void add_interfaces(const std::string& path, GVariant* ifaces) {
        GVariantIter it;
        const gchar* iface = nullptr;
        GVariant* props = nullptr;
        g_variant_iter_init(&it, ifaces);
        while (g_variant_iter_next(&it, "{&s@a{sv}}", &iface, &props)) {
            apply_props(path, iface, props);
            g_variant_unref(props);
        }
    }

    // ------------------------------------------------------------ signals

    static void on_signal(GDBusConnection*, const gchar*, const gchar* path, const gchar* iface, const gchar* member,
                          GVariant* params, gpointer user) {
        auto* self = static_cast<Impl*>(user);
        if (std::strcmp(member, "InterfacesAdded") == 0) {
            const gchar* obj = nullptr;
            GVariant* ifaces = nullptr;
            g_variant_get(params, "(&o@a{sa{sv}})", &obj, &ifaces);
            self->add_interfaces(obj, ifaces);
            g_variant_unref(ifaces);
            self->device_changed(obj);
            self->check_discovery();
        } else if (std::strcmp(member, "InterfacesRemoved") == 0) {
            const gchar* obj = nullptr;
            GVariant* names = nullptr;
            g_variant_get(params, "(&o@as)", &obj, &names);
            const std::string removed = obj;
            g_variant_unref(names);
            if (removed == self->device) {
                self->objects[removed].connected = false;
                self->device_changed(removed);
            }
            self->objects.erase(removed);
        } else if (std::strcmp(member, "PropertiesChanged") == 0 && std::strcmp(iface, "org.freedesktop.DBus.Properties") == 0) {
            const gchar* changed_iface = nullptr;
            GVariant* changed = nullptr;
            GVariant* invalidated = nullptr;
            g_variant_get(params, "(&s@a{sv}@as)", &changed_iface, &changed, &invalidated);
            if (self->objects.count(path) != 0 || std::strcmp(changed_iface, kDeviceIface) == 0) {
                self->apply_props(path, changed_iface, changed);
                if (std::strcmp(changed_iface, kDeviceIface) == 0) self->device_changed(path);
            }
            g_variant_unref(changed);
            g_variant_unref(invalidated);
        }
    }

    // ------------------------------------------------------ exported objects

    static void on_method(GDBusConnection*, const gchar*, const gchar*, const gchar* iface, const gchar* method,
                          GVariant* params, GDBusMethodInvocation* call, gpointer user) {
        auto* self = static_cast<Impl*>(user);
        if (std::strcmp(iface, "org.bluez.LEAdvertisement1") == 0) {
            self->adv_registered = false;  // Release: BlueZ dropped it
            g_dbus_method_invocation_return_value(call, nullptr);
            return;
        }
        // Agent1: accept pairing; show a numeric-comparison code if any.
        if (std::strcmp(method, "RequestConfirmation") == 0 || std::strcmp(method, "DisplayPasskey") == 0) {
            const gchar* dev = nullptr;
            guint32 code = 0;
            g_variant_get_child(params, 0, "&o", &dev);
            g_variant_get_child(params, 1, "u", &code);
            self->say("配对码 " + std::to_string(code));
            if (self->passkey) self->passkey(code);
            g_dbus_method_invocation_return_value(call, nullptr);
        } else if (std::strcmp(method, "RequestPinCode") == 0) {
            g_dbus_method_invocation_return_value(call, g_variant_new("(s)", "0000"));
        } else if (std::strcmp(method, "RequestPasskey") == 0) {
            g_dbus_method_invocation_return_value(call, g_variant_new("(u)", 0u));
        } else {
            g_dbus_method_invocation_return_value(call, nullptr);  // Release, Authorize*, Cancel, DisplayPinCode
        }
    }

    static GVariant* on_get_property(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* name,
                                     GError**, gpointer user) {
        auto* self = static_cast<Impl*>(user);
        if (std::strcmp(name, "Type") == 0) return g_variant_new_string("peripheral");
        if (std::strcmp(name, "LocalName") == 0) return g_variant_new_string(self->config.name.c_str());
        if (std::strcmp(name, "Appearance") == 0) return g_variant_new_uint16(kAppearanceEyeglasses);
        if (std::strcmp(name, "SolicitUUIDs") == 0) {
            const gchar* uuids[] = {link::kAncsServiceUuid, nullptr};
            return g_variant_new_strv(uuids, 1);
        }
        return nullptr;
    }

    // ------------------------------------------------------------ notify fds

    void close_notify(Notify& n) {
        if (n.source != nullptr) {
            g_source_destroy(n.source);
            g_source_unref(n.source);
            n.source = nullptr;
        }
        if (n.fd >= 0) {
            close(n.fd);
            n.fd = -1;
        }
    }

    struct FdWatch {
        Impl* self;
        link::AncsChar ch;
    };

    static gboolean on_fd(gint fd, GIOCondition cond, gpointer user) {
        auto* w = static_cast<FdWatch*>(user);
        if ((cond & G_IO_IN) != 0) {
            std::uint8_t buf[600];
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n > 0 && w->self->session != nullptr) {
                w->self->session->on_notify(w->ch, buf, static_cast<std::size_t>(n));
            }
            if (n > 0) return G_SOURCE_CONTINUE;
        }
        // Closed: BlueZ dropped the notification socket (link gone).
        Notify& slot = w->ch == link::AncsChar::notification_source ? w->self->ns_notify : w->self->ds_notify;
        if (slot.fd >= 0) close(slot.fd);
        slot.fd = -1;
        if (slot.source != nullptr) g_source_unref(slot.source);
        slot.source = nullptr;
        return G_SOURCE_REMOVE;
    }

    void watch(link::AncsChar ch, int fd) {
        Notify& slot = ch == link::AncsChar::notification_source ? ns_notify : ds_notify;
        close_notify(slot);
        slot.fd = fd;
        slot.source = g_unix_fd_source_new(fd, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR));
        auto* w = new FdWatch{this, ch};
        // GUnixFDSourceFunc through void (*)(): the documented way to set it.
        g_source_set_callback(slot.source, reinterpret_cast<GSourceFunc>(reinterpret_cast<void (*)()>(&on_fd)), w,
                              [](gpointer p) { delete static_cast<FdWatch*>(p); });
        g_source_attach(slot.source, context);
    }
};

// ------------------------------------------------------------------ BluezAncs

BluezAncs::BluezAncs(BluezAncsConfig config, Log log) : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    impl_->config = std::move(config);
    impl_->log = std::move(log);
    impl_->adapter_path = "/org/bluez/" + impl_->config.adapter;
}

BluezAncs::~BluezAncs() {
    Impl& m = *impl_;
    if (m.bus != nullptr) {
        if (m.adv_registered) advertise(false);
        m.close_notify(m.ns_notify);
        m.close_notify(m.ds_notify);
        for (guint id : m.subscriptions) g_dbus_connection_signal_unsubscribe(m.bus, id);
        for (guint id : m.registrations) g_dbus_connection_unregister_object(m.bus, id);
        g_object_unref(m.bus);
    }
    if (m.node != nullptr) g_dbus_node_info_unref(m.node);
    if (m.context != nullptr) {
        g_main_context_pop_thread_default(m.context);
        g_main_context_unref(m.context);
    }
}

std::uint32_t BluezAncs::now_ms() { return static_cast<std::uint32_t>(g_get_monotonic_time() / 1000); }

void BluezAncs::attach(link::AncsSession* session) { impl_->session = session; }
void BluezAncs::set_passkey_handler(Passkey handler) { impl_->passkey = std::move(handler); }
std::string BluezAncs::device() const { return impl_->device; }

bool BluezAncs::open(std::string& error) {
    Impl& m = *impl_;
    m.context = g_main_context_new();
    g_main_context_push_thread_default(m.context);  // replies and signals dispatch on our thread
    GError* err = nullptr;
    m.bus = g_bus_get_sync(m.config.session_bus ? G_BUS_TYPE_SESSION : G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (m.bus == nullptr) {
        error = std::string("D-Bus: ") + (err != nullptr ? err->message : "?");
        g_clear_error(&err);
        return false;
    }
    m.node = g_dbus_node_info_new_for_xml(kIntrospection, &err);
    if (m.node == nullptr) {
        error = err != nullptr ? err->message : "introspection";
        g_clear_error(&err);
        return false;
    }
    static const GDBusInterfaceVTable kVtable = {&Impl::on_method, &Impl::on_get_property, nullptr, {nullptr}};
    const struct {
        const char* path;
        const char* iface;
    } exports[] = {{kAdvPath, "org.bluez.LEAdvertisement1"}, {kAgentPath, "org.bluez.Agent1"}};
    for (const auto& e : exports) {
        GDBusInterfaceInfo* info = g_dbus_node_info_lookup_interface(m.node, e.iface);
        const guint id = g_dbus_connection_register_object(m.bus, e.path, info, &kVtable, &m, nullptr, &err);
        if (id == 0) {
            error = std::string("export ") + e.path + ": " + (err != nullptr ? err->message : "?");
            g_clear_error(&err);
            return false;
        }
        m.registrations.push_back(id);
    }
    for (const char* member : {"InterfacesAdded", "InterfacesRemoved"}) {
        m.subscriptions.push_back(g_dbus_connection_signal_subscribe(
            m.bus, kBluez, "org.freedesktop.DBus.ObjectManager", member, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            &Impl::on_signal, &m, nullptr));
    }
    m.subscriptions.push_back(g_dbus_connection_signal_subscribe(
        m.bus, kBluez, "org.freedesktop.DBus.Properties", "PropertiesChanged", nullptr, nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE, &Impl::on_signal, &m, nullptr));

    // Adapter on and pairable.
    for (const char* prop : {"Powered", "Pairable"}) {
        GVariant* r = g_dbus_connection_call_sync(
            m.bus, kBluez, m.adapter_path.c_str(), "org.freedesktop.DBus.Properties", "Set",
            g_variant_new("(ssv)", kAdapterIface, prop, g_variant_new_boolean(TRUE)), nullptr, G_DBUS_CALL_FLAGS_NONE,
            5000, nullptr, &err);
        if (r == nullptr) {
            error = std::string("adapter ") + m.adapter_path + " " + prop + ": " + (err != nullptr ? err->message : "?");
            g_clear_error(&err);
            return false;
        }
        g_variant_unref(r);
    }
    // The pairing agent (a warning only: another agent may already be the default).
    for (const char* method : {"RegisterAgent", "RequestDefaultAgent"}) {
        GVariant* params = std::strcmp(method, "RegisterAgent") == 0
                               ? g_variant_new("(os)", kAgentPath, m.config.agent_capability.c_str())
                               : g_variant_new("(o)", kAgentPath);
        GVariant* r = g_dbus_connection_call_sync(m.bus, kBluez, "/org/bluez", "org.bluez.AgentManager1", method,
                                                  params, nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &err);
        if (r == nullptr) {
            m.say(std::string(method) + " 失败：" + (err != nullptr ? err->message : "?"));
            g_clear_error(&err);
        } else {
            g_variant_unref(r);
        }
    }
    m.load_objects();
    // A bonded iPhone that is already connected.
    for (const auto& kv : m.objects) {
        if (kv.second.device && kv.second.connected && m.under_adapter(kv.first)) {
            const std::string path = kv.first;
            m.deferred.push_back([&m, path] { m.device_changed(path); });
            break;
        }
    }
    m.say("BlueZ 就绪：" + m.adapter_path);
    return true;
}

void BluezAncs::iterate(int timeout_ms) {
    Impl& m = *impl_;
    while (!m.deferred.empty()) {
        auto f = std::move(m.deferred.front());
        m.deferred.pop_front();
        f();
    }
    bool expired = false;
    GSource* timer = g_timeout_source_new(static_cast<guint>(timeout_ms > 0 ? timeout_ms : 0));
    g_source_set_callback(
        timer, [](gpointer p) -> gboolean {
            *static_cast<bool*>(p) = true;
            return G_SOURCE_REMOVE;
        },
        &expired, nullptr);
    g_source_attach(timer, m.context);
    while (!expired) {
        g_main_context_iteration(m.context, TRUE);
        if (!m.deferred.empty()) break;
    }
    g_source_destroy(timer);
    g_source_unref(timer);
    m.check_discovery();  // the discovery deadline
}

// One async call with its completion on our context.
namespace {

struct Call {
    BluezAncs::Impl* impl;
    std::function<void(GVariant* reply, GUnixFDList* fds, GError* error)> done;
};

void call_done(GObject* source, GAsyncResult* result, gpointer user) {
    auto* c = static_cast<Call*>(user);
    GError* error = nullptr;
    GUnixFDList* fds = nullptr;
    GVariant* reply = g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(source), &fds, result, &error);
    c->done(reply, fds, error);
    if (reply != nullptr) g_variant_unref(reply);
    if (fds != nullptr) g_object_unref(fds);
    g_clear_error(&error);
    delete c;
}

}  // namespace

static void start_call(BluezAncs::Impl& m, const std::string& path, const char* iface, const char* method,
                       GVariant* params, std::function<void(GVariant*, GUnixFDList*, GError*)> done) {
    auto* c = new Call{&m, std::move(done)};
    g_dbus_connection_call_with_unix_fd_list(m.bus, kBluez, path.c_str(), iface, method, params, nullptr,
                                             G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, nullptr, &call_done, c);
}

bool BluezAncs::advertise(bool on) {
    Impl& m = *impl_;
    if (m.bus == nullptr) return false;
    m.adv_wanted = on;
    if (on == m.adv_registered || m.adv_pending) return true;
    m.adv_pending = true;
    const char* method = on ? "RegisterAdvertisement" : "UnregisterAdvertisement";
    GVariant* params = on ? g_variant_new("(oa{sv})", kAdvPath, nullptr) : g_variant_new("(o)", kAdvPath);
    start_call(m, m.adapter_path, "org.bluez.LEAdvertisingManager1", method, params,
               [&m, on](GVariant*, GUnixFDList*, GError* error) {
                   m.adv_pending = false;
                   std::string name, message;
                   split_error(error, name, message);
                   if (error != nullptr && name != "org.bluez.Error.AlreadyExists" &&
                       name != "org.bluez.Error.DoesNotExist") {
                       m.say(std::string(on ? "广播失败：" : "停止广播失败：") + name + " " + message);
                       return;
                   }
                   m.adv_registered = on;
                   m.say(on ? "开始广播（征集 ANCS）" : "停止广播");
                   // The wish changed while the call was in flight.
                   if (m.adv_wanted != m.adv_registered) {
                       m.deferred.push_back([&m] { m.owner->advertise(m.adv_wanted); });
                   }
               });
    return true;
}

bool BluezAncs::pair() {
    Impl& m = *impl_;
    if (m.device.empty()) return false;
    m.say("请求配对");
    start_call(m, m.device, kDeviceIface, "Pair", nullptr, [&m](GVariant*, GUnixFDList*, GError* error) {
        std::string name, message;
        split_error(error, name, message);
        const bool ok = error == nullptr || name == "org.bluez.Error.AlreadyExists";
        m.say(ok ? "配对成功" : "配对失败：" + name + " " + message);
        if (m.session != nullptr) m.session->on_paired(ok);
    });
    return true;
}

bool BluezAncs::discover() {
    Impl& m = *impl_;
    if (m.device.empty()) return false;
    m.discover_pending = true;
    m.discover_deadline = now_ms() + kDiscoverWaitMs;
    m.deferred.push_back([&m] { m.check_discovery(); });
    return true;
}

bool BluezAncs::subscribe(link::AncsChar ch) {
    Impl& m = *impl_;
    const std::string path = ch == link::AncsChar::notification_source ? m.ns_path : m.ds_path;
    if (path.empty()) return false;
    start_call(m, path, kCharIface, "AcquireNotify", g_variant_new("(a{sv})", nullptr),
               [&m, ch, path](GVariant* reply, GUnixFDList* fds, GError* error) {
                   if (error == nullptr && reply != nullptr && fds != nullptr) {
                       gint32 index = 0;
                       guint16 mtu = 0;
                       g_variant_get(reply, "(hq)", &index, &mtu);
                       GError* fd_error = nullptr;
                       const int fd = g_unix_fd_list_get(fds, index, &fd_error);
                       g_clear_error(&fd_error);
                       if (fd >= 0) {
                           m.watch(ch, fd);
                           m.say(std::string("已订阅 ") +
                                 (ch == link::AncsChar::data_source ? "Data Source" : "Notification Source") +
                                 "（MTU " + std::to_string(mtu) + "）");
                           if (m.session != nullptr) m.session->on_subscribed(ch, true, 0);
                           return;
                       }
                   }
                   std::string name, message;
                   split_error(error, name, message);
                   if (name == "org.bluez.Error.NotSupported" || name == "org.freedesktop.DBus.Error.UnknownMethod") {
                       // Older BlueZ: StartNotify and "Value" property changes.
                       start_call(m, path, kCharIface, "StartNotify", nullptr,
                                  [&m, ch](GVariant*, GUnixFDList*, GError* e2) {
                                      std::string n2, m2;
                                      split_error(e2, n2, m2);
                                      if (e2 == nullptr) {
                                          (ch == link::AncsChar::notification_source ? m.ns_value_fallback
                                                                                     : m.ds_value_fallback) = true;
                                      }
                                      if (m.session != nullptr) {
                                          m.session->on_subscribed(ch, e2 == nullptr, parse_bluez_att_error(n2, m2));
                                      }
                                  });
                       return;
                   }
                   m.say("订阅失败：" + name + " " + message);
                   if (m.session != nullptr) m.session->on_subscribed(ch, false, parse_bluez_att_error(name, message));
               });
    return true;
}

bool BluezAncs::write_control(const std::uint8_t* data, std::size_t size) {
    Impl& m = *impl_;
    if (m.cp_path.empty()) return false;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "type", g_variant_new_string("request"));
    GVariant* bytes = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, data, size, 1);
    start_call(m, m.cp_path, kCharIface, "WriteValue", g_variant_new("(@aya{sv})", bytes, &opts),
               [&m](GVariant*, GUnixFDList*, GError* error) {
                   std::string name, message;
                   split_error(error, name, message);
                   if (error != nullptr) m.say("Control Point 写入失败：" + name + " " + message);
                   if (m.session != nullptr) {
                       m.session->on_write_done(error == nullptr, parse_bluez_att_error(name, message));
                   }
               });
    return true;
}

bool BluezAncs::disconnect() {
    Impl& m = *impl_;
    if (m.device.empty()) return true;
    start_call(m, m.device, kDeviceIface, "Disconnect", nullptr, [](GVariant*, GUnixFDList*, GError*) {});
    return true;
}

}  // namespace agent::linux_bt
