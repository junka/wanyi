#include "link_discovery.hpp"

#include "link_endpoint.hpp"

#if __has_include(<dns_sd.h>)
#define WANYI_HAVE_DNS_SD 1
#include <dns_sd.h>
#include <arpa/inet.h>
#include <sys/select.h>
#endif

#include <atomic>
#include <cstring>
#include <map>
#include <thread>

namespace agent::link {

#if WANYI_HAVE_DNS_SD

bool discovery_available() noexcept { return true; }

namespace {

// Runs DNSServiceProcessResult for every ref whose socket is readable until
// stop is set. refs() is re-read every round so resolves can come and go.
void pump(const std::atomic<bool>& stop, const std::function<std::vector<DNSServiceRef>()>& refs) {
    while (!stop.load()) {
        const std::vector<DNSServiceRef> current = refs();
        fd_set set;
        FD_ZERO(&set);
        int max_fd = -1;
        for (DNSServiceRef ref : current) {
            const int fd = DNSServiceRefSockFD(ref);
            if (fd >= 0) {
                FD_SET(fd, &set);
                max_fd = fd > max_fd ? fd : max_fd;
            }
        }
        timeval timeout{0, 200 * 1000};
        const int rc = select(max_fd + 1, &set, nullptr, nullptr, &timeout);
        if (rc <= 0) {
            continue;
        }
        for (DNSServiceRef ref : current) {
            const int fd = DNSServiceRefSockFD(ref);
            if (fd >= 0 && FD_ISSET(fd, &set)) {
                DNSServiceProcessResult(ref);
            }
        }
    }
}

}  // namespace

struct LinkAdvertiser::Impl {
    DNSServiceRef ref = nullptr;
    std::atomic<bool> stopping{false};
    std::thread thread;
};

LinkAdvertiser::LinkAdvertiser() : impl_(std::make_unique<Impl>()) {}
LinkAdvertiser::~LinkAdvertiser() { stop(); }

bool LinkAdvertiser::start(const std::string& name, std::uint16_t port,
                           const std::string& device_id, std::string& error) {
    if (impl_->ref != nullptr) {
        return true;
    }
    TXTRecordRef txt;
    TXTRecordCreate(&txt, 0, nullptr);
    TXTRecordSetValue(&txt, "id", static_cast<std::uint8_t>(device_id.size()), device_id.data());
    const std::string version = std::to_string(kLinkVersion);
    TXTRecordSetValue(&txt, "v", static_cast<std::uint8_t>(version.size()), version.data());
    const DNSServiceErrorType rc = DNSServiceRegister(
        &impl_->ref, 0, 0, name.c_str(), kServiceType, nullptr, nullptr, htons(port),
        TXTRecordGetLength(&txt), TXTRecordGetBytesPtr(&txt), nullptr, nullptr);
    TXTRecordDeallocate(&txt);
    if (rc != kDNSServiceErr_NoError) {
        impl_->ref = nullptr;
        error = "mDNS 注册失败：" + std::to_string(rc);
        return false;
    }
    impl_->stopping = false;
    DNSServiceRef ref = impl_->ref;
    impl_->thread = std::thread([this, ref] {
        pump(impl_->stopping, [ref] { return std::vector<DNSServiceRef>{ref}; });
    });
    return true;
}

void LinkAdvertiser::stop() {
    if (impl_->ref == nullptr) {
        return;
    }
    impl_->stopping = true;
    if (impl_->thread.joinable()) {
        impl_->thread.join();
    }
    DNSServiceRefDeallocate(impl_->ref);
    impl_->ref = nullptr;
}

struct LinkBrowser::Impl {
    struct Resolving {
        DNSServiceRef ref = nullptr;
        std::string name;
    };

    DNSServiceRef browse = nullptr;
    std::atomic<bool> stopping{false};
    std::thread thread;
    std::function<void()> on_change;

    // Touched only on the browser thread (callbacks run inside pump).
    std::map<std::string, Resolving> resolving;

    mutable std::mutex mutex;
    std::map<std::string, DiscoveredDevice> found;

    void changed() {
        if (on_change) {
            on_change();
        }
    }

    static void DNSSD_API on_resolve(DNSServiceRef, DNSServiceFlags, uint32_t,
                                     DNSServiceErrorType error, const char*, const char* host,
                                     uint16_t port, uint16_t txt_len, const unsigned char* txt,
                                     void* context) {
        auto* entry = static_cast<std::pair<Impl*, std::string>*>(context);
        Impl* self = entry->first;
        if (error != kDNSServiceErr_NoError) {
            return;
        }
        DiscoveredDevice device;
        device.service_name = entry->second;
        device.host = host != nullptr ? host : "";
        device.port = ntohs(port);
        std::uint8_t id_len = 0;
        const void* id = TXTRecordGetValuePtr(txt_len, txt, "id", &id_len);
        if (id != nullptr) {
            device.device_id.assign(static_cast<const char*>(id), id_len);
        }
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->found[device.service_name] = device;
        }
        self->changed();
    }

    static void DNSSD_API on_browse(DNSServiceRef, DNSServiceFlags flags, uint32_t interface,
                                    DNSServiceErrorType error, const char* name,
                                    const char* type, const char* domain, void* context) {
        Impl* self = static_cast<Impl*>(context);
        if (error != kDNSServiceErr_NoError || name == nullptr) {
            return;
        }
        const std::string key = name;
        if (flags & kDNSServiceFlagsAdd) {
            if (self->resolving.count(key) != 0) {
                return;
            }
            // The context outlives the resolve: freed with it in stop/remove.
            auto* context_pair = new std::pair<Impl*, std::string>(self, key);
            DNSServiceRef ref = nullptr;
            if (DNSServiceResolve(&ref, 0, interface, name, type, domain, on_resolve,
                                  context_pair) == kDNSServiceErr_NoError) {
                self->resolving[key] = {ref, key};
                self->contexts[key] = context_pair;
            } else {
                delete context_pair;
            }
        } else {
            self->drop(key);
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                self->found.erase(key);
            }
            self->changed();
        }
    }

    std::map<std::string, std::pair<Impl*, std::string>*> contexts;

    void drop(const std::string& key) {
        auto it = resolving.find(key);
        if (it != resolving.end()) {
            DNSServiceRefDeallocate(it->second.ref);
            resolving.erase(it);
        }
        auto c = contexts.find(key);
        if (c != contexts.end()) {
            delete c->second;
            contexts.erase(c);
        }
    }
};

LinkBrowser::LinkBrowser() : impl_(std::make_unique<Impl>()) {}
LinkBrowser::~LinkBrowser() { stop(); }

bool LinkBrowser::start(std::function<void()> on_change, std::string& error) {
    if (impl_->browse != nullptr) {
        return true;
    }
    impl_->on_change = std::move(on_change);
    const DNSServiceErrorType rc = DNSServiceBrowse(&impl_->browse, 0, 0, kServiceType, nullptr,
                                                    Impl::on_browse, impl_.get());
    if (rc != kDNSServiceErr_NoError) {
        impl_->browse = nullptr;
        error = rc == kDNSServiceErr_PolicyDenied ? "没有本地网络权限"
                                                  : "mDNS 浏览失败：" + std::to_string(rc);
        return false;
    }
    impl_->stopping = false;
    Impl* impl = impl_.get();
    impl_->thread = std::thread([impl] {
        pump(impl->stopping, [impl] {
            std::vector<DNSServiceRef> refs{impl->browse};
            for (const auto& entry : impl->resolving) {
                refs.push_back(entry.second.ref);
            }
            return refs;
        });
    });
    return true;
}

void LinkBrowser::stop() {
    if (impl_->browse == nullptr) {
        return;
    }
    impl_->stopping = true;
    if (impl_->thread.joinable()) {
        impl_->thread.join();
    }
    std::vector<std::string> keys;
    for (const auto& entry : impl_->resolving) {
        keys.push_back(entry.first);
    }
    for (const std::string& key : keys) {
        impl_->drop(key);
    }
    DNSServiceRefDeallocate(impl_->browse);
    impl_->browse = nullptr;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->found.clear();
}

std::vector<DiscoveredDevice> LinkBrowser::devices() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<DiscoveredDevice> out;
    for (const auto& entry : impl_->found) {
        out.push_back(entry.second);
    }
    return out;
}

#else  // !WANYI_HAVE_DNS_SD

bool discovery_available() noexcept { return false; }

struct LinkAdvertiser::Impl {};
LinkAdvertiser::LinkAdvertiser() : impl_(std::make_unique<Impl>()) {}
LinkAdvertiser::~LinkAdvertiser() = default;
bool LinkAdvertiser::start(const std::string&, std::uint16_t, const std::string&,
                           std::string& error) {
    error = "built without mDNS (dns_sd.h)";
    return false;
}
void LinkAdvertiser::stop() {}

struct LinkBrowser::Impl {};
LinkBrowser::LinkBrowser() : impl_(std::make_unique<Impl>()) {}
LinkBrowser::~LinkBrowser() = default;
bool LinkBrowser::start(std::function<void()>, std::string& error) {
    error = "built without mDNS (dns_sd.h)";
    return false;
}
void LinkBrowser::stop() {}
std::vector<DiscoveredDevice> LinkBrowser::devices() const { return {}; }

#endif

}  // namespace agent::link
