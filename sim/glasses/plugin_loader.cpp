#include "plugin_loader.hpp"

#include "glasses_simulator.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <filesystem>

#if !defined(_WIN32)
#include <dirent.h>
#endif

namespace agent::glasses {
namespace {

// Reads one .so's descriptor and registers what it declares. Returns false with
// error set when the file cannot be opened, has no descriptor, or its ABI does
// not match. The handle is kept open (the app's objects live as long as the
// process); it is never dlclose'd, because the simulator may outlive any one
// load and the objects must stay valid.
bool load_one(const std::string& path, GlassesSimulator& sim, std::vector<LoadedPlugin>& into,
              std::string& error) {
    void* handle = ::dlopen(path.c_str(), RTLD_LOCAL | RTLD_NOW);
    if (handle == nullptr) {
        error = "cannot open " + path + ": " + ::dlerror();
        return false;
    }
    using DescriptorFn = const WanyiAppDescriptor* (*)();
    auto fn = reinterpret_cast<DescriptorFn>(::dlsym(handle, "wanyi_app_descriptor"));
    if (fn == nullptr) {
        error = path + ": no wanyi_app_descriptor (" + ::dlerror() + ")";
        ::dlclose(handle);
        return false;
    }
    const WanyiAppDescriptor* d = fn();
    if (d == nullptr) {
        error = path + ": descriptor is null";
        ::dlclose(handle);
        return false;
    }
    if (d->abi_version != kGlassesAppAbi) {
        error = path + ": ABI " + std::to_string(d->abi_version) + ", host is " +
                std::to_string(kGlassesAppAbi);
        ::dlclose(handle);
        return false;
    }
    if (d->create_app == nullptr && d->create_skill == nullptr) {
        error = path + ": descriptor declares neither an app nor a skill";
        ::dlclose(handle);
        return false;
    }

    LoadedPlugin rec;
    rec.path = path;
    rec.name = d->name != nullptr ? d->name : "(unnamed)";
    rec.handle = handle;
    if (d->create_app != nullptr) {
        rec.app = d->create_app();
        if (rec.app == nullptr) {
            error = path + ": create_app returned null";
            ::dlclose(handle);
            return false;
        }
        sim.add_app(rec.app);
    }
    if (d->create_skill != nullptr) {
        rec.skill = d->create_skill();
        if (rec.skill == nullptr) {
            error = path + ": create_skill returned null";
            ::dlclose(handle);
            return false;
        }
        sim.add_skill(rec.skill);
    }
    into.push_back(std::move(rec));
    return true;
}

}  // namespace

bool load_plugin(const std::string& path, GlassesSimulator& sim, std::vector<LoadedPlugin>& into,
                 std::string& error) {
    return load_one(path, sim, into, error);
}

std::size_t load_plugins_dir(const std::string& dir, GlassesSimulator& sim,
                             std::vector<LoadedPlugin>& into, std::string& error) {
    std::vector<std::string> sos;
#if !defined(_WIN32)
    if (DIR* d = ::opendir(dir.c_str()); d != nullptr) {
        while (struct dirent* e = ::readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0) {
                sos.push_back(dir + "/" + name);
            }
        }
        ::closedir(d);
    } else {
        error = "cannot open directory " + dir;
        return 0;
    }
#else
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        if (e.path().extension() == ".so") sos.push_back(e.path().string());
    }
#endif
    std::sort(sos.begin(), sos.end());  // deterministic load order
    std::size_t loaded = 0;
    std::string failures;
    for (const std::string& so : sos) {
        std::string one_error;
        if (load_one(so, sim, into, one_error)) {
            ++loaded;
        } else {
            failures += (failures.empty() ? "" : "; ") + one_error;
        }
    }
    if (!failures.empty()) error = failures;
    return loaded;
}

}  // namespace agent::glasses