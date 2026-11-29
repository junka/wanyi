#include "pairing_store.hpp"

#include <sys/stat.h>

#include <cstdio>
#include <fstream>
#include <sstream>

namespace agent::link {

std::string MemoryPairingStore::secret(const std::string& peer_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = peers_.find(peer_id);
    return it == peers_.end() ? std::string() : it->second.secret;
}

bool MemoryPairingStore::put(const PairedPeer& peer) {
    std::lock_guard<std::mutex> lock(mutex_);
    peers_[peer.id] = peer;
    return true;
}

bool MemoryPairingStore::remove(const std::string& peer_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    peers_.erase(peer_id);
    return true;
}

std::vector<PairedPeer> MemoryPairingStore::list() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PairedPeer> out;
    for (const auto& entry : peers_) {
        out.push_back(entry.second);
    }
    return out;
}

FilePairingStore::FilePairingStore(std::string path) : path_(std::move(path)) {
    std::ifstream in(path_);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        PairedPeer peer;
        if (std::getline(fields, peer.id, '\t') && std::getline(fields, peer.secret, '\t')) {
            std::getline(fields, peer.name);
            if (!peer.id.empty() && !peer.secret.empty()) {
                peers_[peer.id] = peer;
            }
        }
    }
}

bool FilePairingStore::save_locked() {
    const std::string tmp = path_ + ".tmp";
    {
        std::FILE* file = std::fopen(tmp.c_str(), "w");
        if (file == nullptr) {
            return false;
        }
        ::chmod(tmp.c_str(), 0600);
        for (const auto& entry : peers_) {
            const PairedPeer& peer = entry.second;
            std::fprintf(file, "%s\t%s\t%s\n", peer.id.c_str(), peer.secret.c_str(),
                         peer.name.c_str());
        }
        if (std::fclose(file) != 0) {
            return false;
        }
    }
    return std::rename(tmp.c_str(), path_.c_str()) == 0;
}

std::string FilePairingStore::secret(const std::string& peer_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = peers_.find(peer_id);
    return it == peers_.end() ? std::string() : it->second.secret;
}

bool FilePairingStore::put(const PairedPeer& peer) {
    std::lock_guard<std::mutex> lock(mutex_);
    PairedPeer clean = peer;
    // Names come from the peer; keep the file format intact.
    for (char& c : clean.name) {
        if (c == '\t' || c == '\n' || c == '\r') {
            c = ' ';
        }
    }
    peers_[clean.id] = clean;
    return save_locked();
}

bool FilePairingStore::remove(const std::string& peer_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (peers_.erase(peer_id) == 0) {
        return true;
    }
    return save_locked();
}

std::vector<PairedPeer> FilePairingStore::list() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PairedPeer> out;
    for (const auto& entry : peers_) {
        out.push_back(entry.second);
    }
    return out;
}

}  // namespace agent::link
