#pragma once

// Long-term link secrets, one per paired peer, created by pairing with a
// one-time code and used to authenticate every later connection.

#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace agent::link {

struct PairedPeer {
    std::string id;
    std::string name;
    std::string secret;  // Hex.
};

// Called from the link I/O thread and the owner's thread; implementations
// must be thread-safe.
class IPairingStore {
public:
    virtual ~IPairingStore() = default;
    // Empty when the peer is not paired.
    virtual std::string secret(const std::string& peer_id) = 0;
    virtual bool put(const PairedPeer& peer) = 0;
    virtual bool remove(const std::string& peer_id) = 0;
    virtual std::vector<PairedPeer> list() = 0;
};

class MemoryPairingStore final : public IPairingStore {
public:
    std::string secret(const std::string& peer_id) override;
    bool put(const PairedPeer& peer) override;
    bool remove(const std::string& peer_id) override;
    std::vector<PairedPeer> list() override;

private:
    std::mutex mutex_;
    std::map<std::string, PairedPeer> peers_;
};

// One line per peer (id, secret, name; tab separated) in a file only the
// owner may read (0600), rewritten atomically on every change.
class FilePairingStore final : public IPairingStore {
public:
    explicit FilePairingStore(std::string path);
    std::string secret(const std::string& peer_id) override;
    bool put(const PairedPeer& peer) override;
    bool remove(const std::string& peer_id) override;
    std::vector<PairedPeer> list() override;

private:
    bool save_locked();

    std::mutex mutex_;
    std::string path_;
    std::map<std::string, PairedPeer> peers_;
};

}  // namespace agent::link
