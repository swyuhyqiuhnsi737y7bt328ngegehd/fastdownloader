// fastbt — DHT node (BEP5 / Kademlia) used by magnet tasks to find peers.
//
// Threading model:
//   * one dedicated UDP thread owns the socket: select() + recvfrom() loop.
//   * get_peers()/announce_peer() enqueue a LookupOp and block on a condition
//     variable until the UDP thread finishes it or the caller times out.
//   * the UDP thread also answers incoming KRPC queries, maintains the routing
//     table, and runs bootstrap / refresh. All shared state is guarded by mu_.
//
// The routing table is a bounded vector (<= 200) sorted by XOR distance to our
// own id; the logical K=8 buckets are approximated by only ever querying the
// K closest candidates of a lookup (alpha parallel requests, standard Kademlia).

#include "bt_dht.h"

#include "bt_bencode.h"
#include "bt_sha1.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__has_include)
#  if __has_include(<mstcpip.h>)
#    include <mstcpip.h>
#  endif
#endif

namespace fastbt {
namespace {
// ---- tunables ---------------------------------------------------------------
constexpr int kK = 8;                              // Kademlia k
constexpr int kAlpha = 3;                          // parallel requests per lookup
constexpr int kMaxRoutingNodes = 200;              // routing table hard cap
constexpr int kMaxCandidates = 64;                 // candidate nodes per lookup
constexpr int kMaxQueriesPerOp = 64;               // safety cap per lookup
constexpr size_t kMaxPacketBytes = 4096;
constexpr int64_t kNodeStaleMs = 15LL * 60 * 1000;    // 15 min
constexpr int64_t kQueryTimeoutMs = 1200;             // per-candidate timeout
constexpr int64_t kAnnounceWaitMs = 1000;             // wait for announce replies
constexpr int64_t kRefreshMs = 2LL * 60 * 1000;       // bucket refresh interval
constexpr int64_t kBootstrapRetryMs = 15LL * 1000;    // bootstrap retry interval
constexpr int64_t kMaintenanceMs = 15LL * 1000;       // prune interval
constexpr int64_t kResolveRetryMs = 60LL * 1000;      // DNS retry interval
constexpr int64_t kTokenRotateMs = 5LL * 60 * 1000;
constexpr int64_t kPeerStoreTtlMs = 30LL * 60 * 1000;
constexpr int kPeerStoreMaxHashes = 1024;
constexpr int kPeerStoreMaxPeers = 64;
constexpr int kDefaultLookupTimeoutMs = 8000;
constexpr int kSocketTickMs = 30;
constexpr size_t kTokenLen = 8;
constexpr size_t kSecretLen = 8;

struct BuiltinBootstrap { const char* host; uint16_t port; };
const BuiltinBootstrap kBuiltinBootstrap[] = {
    {"dht.transmissionbt.com", 6881},
    {"router.bittorrent.com", 6881},
    {"router.utorrent.com", 6881},
    {"dht.libtorrent.org", 25401},
};

// ---- bencode value helpers (KRPC keys are added in lexicographic order) -----
BValue bstr(const std::string& s) { BValue v; v.type = BType::kString; v.str = s; return v; }
BValue bstr(const char* s) { BValue v; v.type = BType::kString; v.str = s; return v; }
BValue bint(int64_t x) { BValue v; v.type = BType::kInt; v.int_value = x; return v; }
BValue blist() { BValue v; v.type = BType::kList; return v; }
BValue bdict() { BValue v; v.type = BType::kDict; return v; }
void dict_add(BValue& d, const char* key, BValue v) { d.dict.emplace_back(key, std::move(v)); }
void dict_add(BValue& d, const char* key, int64_t v) { d.dict.emplace_back(key, bint(v)); }

std::string digest_bytes(const Sha1Digest& d) { return std::string(reinterpret_cast<const char*>(d.data()), d.size()); }
bool digest_is_zero(const Sha1Digest& d) {
    for (uint8_t b : d) { if (b != 0) return false; }
    return true;
}
// Compares XOR distance(a,target) with XOR distance(b,target); -1/0/1.
int xor_cmp(const Sha1Digest& a, const Sha1Digest& b, const Sha1Digest& target) {
    for (int i = 0; i < kSha1Len; ++i) {
        const uint8_t x = static_cast<uint8_t>(a[i] ^ target[i]);
        const uint8_t y = static_cast<uint8_t>(b[i] ^ target[i]);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

// ---- compact codecs (BEP5): node info = 26 bytes, peer info = 6 bytes ------
std::string encode_compact_nodes(const std::vector<std::pair<Sha1Digest, PeerAddr>>& nodes) {
    std::string out;
    out.reserve(nodes.size() * 26);
    for (const auto& n : nodes) {
        out.append(digest_bytes(n.first));
        const uint32_t ip = n.second.ip;  // already network byte order
        out.append(reinterpret_cast<const char*>(&ip), 4);
        const uint16_t port_be = htons(n.second.port);
        out.append(reinterpret_cast<const char*>(&port_be), 2);
    }
    return out;
}
void decode_compact_nodes(const std::string& data,
                          std::vector<std::pair<Sha1Digest, PeerAddr>>* out) {
    const size_t kEntry = static_cast<size_t>(kSha1Len) + 6;
    for (size_t i = 0; i + kEntry <= data.size(); i += kEntry) {
        std::pair<Sha1Digest, PeerAddr> n;
        std::memcpy(n.first.data(), data.data() + i, kSha1Len);
        std::memcpy(&n.second.ip, data.data() + i + kSha1Len, 4);
        uint16_t port_be = 0;
        std::memcpy(&port_be, data.data() + i + kSha1Len + 4, 2);
        n.second.port = ntohs(port_be);
        if (digest_is_zero(n.first) || !n.second.valid()) continue;
        out->push_back(n);
    }
}
std::string encode_compact_peer(const PeerAddr& peer) {
    std::string out;
    const uint32_t ip = peer.ip;
    out.append(reinterpret_cast<const char*>(&ip), 4);
    const uint16_t port_be = htons(peer.port);
    out.append(reinterpret_cast<const char*>(&port_be), 2);
    return out;
}
bool decode_compact_peer(const std::string& data, PeerAddr* out) {
    if (data.size() != 6) return false;
    std::memcpy(&out->ip, data.data(), 4);
    uint16_t port_be = 0;
    std::memcpy(&port_be, data.data() + 4, 2);
    out->port = ntohs(port_be);
    return out->valid();
}
bool add_peer_unique(std::vector<PeerAddr>* peers, const PeerAddr& peer) {
    if (!peer.valid()) return false;
    for (const auto& p : *peers) { if (p == peer) return false; }
    peers->push_back(peer);
    return true;
}
bool digest_arg(const BValue& args, const char* key, Sha1Digest* out) {
    const BValue* v = args.find(key);
    if (v == nullptr || !v->is_string() || v->str.size() != static_cast<size_t>(kSha1Len)) return false;
    std::memcpy(out->data(), v->str.data(), kSha1Len);
    return true;
}

std::string krpc_query_packet(const char* method, const std::string& tid, BValue args) {
    BValue msg = bdict();
    dict_add(msg, "a", std::move(args));
    dict_add(msg, "q", bstr(method));
    dict_add(msg, "t", bstr(tid));
    dict_add(msg, "y", bstr("q"));
    return bencode_encode(msg);
}
std::string krpc_reply_packet(const std::string& tid, BValue reply) {
    BValue msg = bdict();
    dict_add(msg, "r", std::move(reply));
    dict_add(msg, "t", bstr(tid));
    dict_add(msg, "y", bstr("r"));
    return bencode_encode(msg);
}
std::string krpc_error_packet(const std::string& tid, int64_t code, const char* text) {
    BValue err = blist();
    err.list.push_back(bint(code));
    err.list.push_back(bstr(text));
    BValue msg = bdict();
    dict_add(msg, "e", std::move(err));
    dict_add(msg, "t", bstr(tid));
    dict_add(msg, "y", bstr("e"));
    return bencode_encode(msg);
}

// ---- internal data types ----------------------------------------------------
struct NodeInfo {
    Sha1Digest id{};
    PeerAddr addr{};
    int64_t last_seen = 0;
};

struct Candidate {
    Sha1Digest id{};
    PeerAddr addr{};
    bool has_id = false;
    int state = 0;  // 0 = not queried, 1 = in flight, 2 = answered, 3 = failed
    int64_t sent_at = 0;
    std::string tid;
};

struct TokenEntry {
    PeerAddr addr{};
    Sha1Digest id{};
    std::string token;
};

enum class OpPhase { kLookup = 0, kAnnounceWait = 1 };

struct LookupOp {
    bool is_announce = false;
    OpPhase phase = OpPhase::kLookup;
    Sha1Digest info_hash{};
    uint16_t peer_port = 0;
    int64_t deadline = 0;
    int64_t settle_until = 0;
    bool done = false;
    std::vector<Candidate> candidates;
    std::vector<PeerAddr> peers;
    std::vector<TokenEntry> tokens;
    std::vector<std::string> probe_tids;
    int queries_sent = 0;
    int announce_sent = 0;
    int announce_replies = 0;
    int64_t last_progress = 0;
};

struct PendingQuery {
    std::weak_ptr<LookupOp> op;
    PeerAddr addr{};
    bool announce_probe = false;
    int64_t sent_at = 0;
};

struct PeerEntry {
    std::vector<PeerAddr> peers;
    std::vector<int64_t> times;
    int64_t last_touch = 0;
};

}  // namespace

// ============================ DhtNode::Impl =================================
struct DhtNode::Impl {
    DhtConfig config_;
    SOCKET sock_ = INVALID_SOCKET;
    bool winsock_started_ = false;
    std::thread thread_;
    std::atomic<bool> running_{false};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    Sha1Digest self_id_{};
    std::atomic<uint16_t> port_{0};
    std::vector<uint8_t> secret_;
    std::vector<uint8_t> prev_secret_;
    int64_t secret_rotated_ = 0;
    std::vector<NodeInfo> nodes_;  // sorted by XOR distance to self_id_
    std::vector<PeerAddr> bootstrap_addrs_;
    std::map<Sha1Digest, PeerEntry> peer_store_;
    std::vector<std::shared_ptr<LookupOp>> ops_;
    std::unordered_map<std::string, PendingQuery> pending_;
    uint64_t next_tx_ = 0;
    std::mt19937_64 rng_;
    int64_t last_bootstrap_ = 0;
    int64_t last_resolve_ = 0;
    int64_t last_refresh_ = 0;
    int64_t last_maintenance_ = 0;
    // ---- ctor / dtor --------------------------------------------------------
    Impl() {
        std::random_device rd;
        std::seed_seq seq{rd(), rd(), static_cast<unsigned int>(static_cast<uint64_t>(now_ms())),
                          static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this))};
        rng_.seed(seq);
        self_id_ = random_id();
        secret_ = random_bytes(kSecretLen);
        secret_rotated_ = now_ms();
    }
    ~Impl() { stop(); }

    // ---- lifecycle ----------------------------------------------------------
    bool start(const DhtConfig& config, std::string* err) {
        std::lock_guard<std::mutex> lk(mu_);
        if (running_.load()) {
            if (err != nullptr) *err = "DHT node already running";
            return false;
        }
        config_ = config;
        if (config_.default_timeout_ms <= 0) config_.default_timeout_ms = kDefaultLookupTimeoutMs;
        nodes_.clear();
        peer_store_.clear();
        ops_.clear();
        pending_.clear();
        bootstrap_addrs_ = config_.bootstrap;
        last_bootstrap_ = 0;
        last_resolve_ = 0;
        last_refresh_ = 0;
        last_maintenance_ = 0;
        if (!open_socket(err)) return false;
        running_.store(true);
        try {
            thread_ = std::thread([this]() { thread_main(); });
        } catch (...) {  // start() must never throw: report thread failure instead
            running_.store(false);
            close_socket();
            if (err != nullptr) *err = "failed to create DHT UDP thread";
            return false;
        }
        return true;
    }
    void stop() {
        running_.store(false);
        if (thread_.joinable()) thread_.join();
        {
            std::lock_guard<std::mutex> lk(mu_);
            pending_.clear();
            for (auto& op : ops_) op->done = true;
            ops_.clear();
            nodes_.clear();
            peer_store_.clear();
            bootstrap_addrs_.clear();
            cv_.notify_all();
        }
        close_socket();
    }
    bool running() const { return running_.load(); }
    uint16_t port() const { return port_.load(); }
    int node_count() const {
        if (!running_.load()) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        return static_cast<int>(nodes_.size());
    }
    // ---- socket -------------------------------------------------------------
    bool open_socket(std::string* err) {
        WSADATA wsa{};
        int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (rc != 0) {
            if (err != nullptr) *err = "WSAStartup failed (" + std::to_string(rc) + ")";
            return false;
        }
        winsock_started_ = true;
        sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock_ == INVALID_SOCKET) {
            if (err != nullptr) *err = "socket() failed (" + std::to_string(WSAGetLastError()) + ")";
            close_socket();
            return false;
        }
        int rcvbuf = 512 * 1024;
        setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf),
                   sizeof(rcvbuf));
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons(config_.listen_port);
        if (bind(sock_, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            if (err != nullptr) {
                *err = "DHT bind failed on port " + std::to_string(config_.listen_port) + " (" +
                       std::to_string(code) + ")";
            }
            close_socket();
            return false;
        }
        sockaddr_in bound{};
        int bound_len = static_cast<int>(sizeof(bound));
        if (getsockname(sock_, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0) { port_.store(ntohs(bound.sin_port)); }
        u_long nonblocking = 1;
        ioctlsocket(sock_, FIONBIO, &nonblocking);
#ifdef SIO_UDP_CONNRESET
        {
            BOOL off = FALSE;
            DWORD bytes = 0;
            WSAIoctl(sock_, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &bytes, nullptr,
                     nullptr);
        }
#endif
        return true;
    }
    void close_socket() {
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
        if (winsock_started_) {
            WSACleanup();
            winsock_started_ = false;
        }
        port_.store(0);
    }
    bool send_raw(const std::string& data, const PeerAddr& to) {
        if (sock_ == INVALID_SOCKET || data.empty() || !to.valid()) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = to.ip;
        addr.sin_port = htons(to.port);
        const int n = sendto(sock_, data.data(), static_cast<int>(data.size()), 0,
                             reinterpret_cast<const sockaddr*>(&addr),
                             static_cast<int>(sizeof(addr)));
        return n == static_cast<int>(data.size());
    }
    void send_response(const PeerAddr& to, const std::string& tid, BValue reply) { send_raw(krpc_reply_packet(tid, std::move(reply)), to); }
    void send_error(const PeerAddr& to, const std::string& tid, int64_t code, const char* text) { send_raw(krpc_error_packet(tid, code, text), to); }
    // ---- outbound KRPC queries ---------------------------------------------
    bool send_find_node(const PeerAddr& to, const Sha1Digest& target) {
        const std::string tid = std::to_string(++next_tx_);
        BValue args = bdict();
        dict_add(args, "id", bstr(digest_bytes(self_id_)));
        dict_add(args, "target", bstr(digest_bytes(target)));
        return send_raw(krpc_query_packet("find_node", tid, std::move(args)), to);
    }
    std::string send_get_peers(const std::shared_ptr<LookupOp>& op, const PeerAddr& to,
                               const Sha1Digest& hash) {
        const std::string tid = std::to_string(++next_tx_);
        BValue args = bdict();
        dict_add(args, "id", bstr(digest_bytes(self_id_)));
        dict_add(args, "info_hash", bstr(digest_bytes(hash)));
        BValue want = blist();
        want.list.push_back(bstr("n4"));
        dict_add(args, "want", std::move(want));
        if (!send_raw(krpc_query_packet("get_peers", tid, std::move(args)), to)) { return std::string(); }
        PendingQuery p;
        p.op = op;
        p.addr = to;
        p.sent_at = now_ms();
        pending_[tid] = std::move(p);
        return tid;
    }
    std::string send_announce(const std::shared_ptr<LookupOp>& op, const PeerAddr& to,
                              const Sha1Digest& hash, uint16_t port, const std::string& token) {
        const std::string tid = std::to_string(++next_tx_);
        BValue args = bdict();
        dict_add(args, "id", bstr(digest_bytes(self_id_)));
        dict_add(args, "implied_port", static_cast<int64_t>(0));
        dict_add(args, "info_hash", bstr(digest_bytes(hash)));
        dict_add(args, "port", static_cast<int64_t>(port));
        dict_add(args, "token", bstr(token));
        if (!send_raw(krpc_query_packet("announce_peer", tid, std::move(args)), to)) { return std::string(); }
        PendingQuery p;
        p.op = op;
        p.addr = to;
        p.announce_probe = true;
        p.sent_at = now_ms();
        pending_[tid] = std::move(p);
        return tid;
    }
    // ---- routing table ------------------------------------------------------
    void add_node(const Sha1Digest& id, const PeerAddr& addr, int64_t now) {
        if (!addr.valid() || digest_is_zero(id) || id == self_id_) return;
        for (auto& n : nodes_) {
            if (n.id == id) {
                n.addr = addr;
                n.last_seen = now;
                return;
            }
        }
        for (auto& n : nodes_) {
            if (n.addr == addr) {
                n.id = id;  // bootstrap peer we only knew by address
                n.last_seen = now;
                return;
            }
        }
        NodeInfo info;
        info.id = id;
        info.addr = addr;
        info.last_seen = now;
        if (static_cast<int>(nodes_.size()) >= kMaxRoutingNodes) {
            // nodes_ is sorted by distance to self: the back is the farthest.
            if (xor_cmp(id, nodes_.back().id, self_id_) >= 0) return;
            nodes_.pop_back();
        }
        const auto pos = std::lower_bound(
            nodes_.begin(), nodes_.end(), id,
            [this](const NodeInfo& n, const Sha1Digest& key) {
                return xor_cmp(n.id, key, self_id_) < 0;
            });
        nodes_.insert(pos, info);
    }
    std::vector<NodeInfo> closest_nodes_locked(const Sha1Digest& target, int count) const {
        std::vector<NodeInfo> out = nodes_;
        std::sort(out.begin(), out.end(), [&target](const NodeInfo& a, const NodeInfo& b) { return xor_cmp(a.id, b.id, target) < 0; });
        if (static_cast<int>(out.size()) > count) out.resize(static_cast<size_t>(count));
        return out;
    }
    void prune_nodes(int64_t now) {
        nodes_.erase(std::remove_if(nodes_.begin(), nodes_.end(),
                                    [now](const NodeInfo& n) {
                                        return now - n.last_seen > kNodeStaleMs;
                                    }),
                     nodes_.end());
    }
    // ---- tokens: SHA1(secret || ip)[0..8] ----------------------------------
    std::string make_token_with(const std::vector<uint8_t>& secret, uint32_t ip) const {
        if (secret.size() != kSecretLen) return std::string();
        uint8_t buf[kSecretLen + 4];
        std::memcpy(buf, secret.data(), kSecretLen);
        std::memcpy(buf + kSecretLen, &ip, 4);
        uint8_t hash[kSha1Len];
        Sha1::hash(buf, sizeof(buf), hash);
        return std::string(reinterpret_cast<const char*>(hash), kTokenLen);
    }
    std::string make_token(uint32_t ip) const { return make_token_with(secret_, ip); }
    bool verify_token(uint32_t ip, const std::string& token) const {
        if (token.size() != kTokenLen) return false;
        if (token == make_token_with(secret_, ip)) return true;
        if (!prev_secret_.empty() && token == make_token_with(prev_secret_, ip)) return true;
        return false;
    }
    void rotate_secret(int64_t now) {
        prev_secret_ = secret_;
        secret_ = random_bytes(kSecretLen);
        secret_rotated_ = now;
    }

    // ---- announced-peer store (we answer get_peers from it) ----------------
    void store_peer(const Sha1Digest& hash, const PeerAddr& peer, int64_t now) {
        if (!peer.valid()) return;
        auto it = peer_store_.find(hash);
        if (it == peer_store_.end()) {
            if (static_cast<int>(peer_store_.size()) >= kPeerStoreMaxHashes) {
                auto victim = peer_store_.begin();
                for (auto i = peer_store_.begin(); i != peer_store_.end(); ++i) {
                    if (i->second.last_touch < victim->second.last_touch) victim = i;
                }
                peer_store_.erase(victim);
            }
            PeerEntry entry;
            entry.last_touch = now;
            it = peer_store_.emplace(hash, std::move(entry)).first;
        }
        PeerEntry& entry = it->second;
        entry.last_touch = now;
        for (size_t i = 0; i < entry.peers.size(); ++i) {
            if (entry.peers[i] == peer) {
                entry.times[i] = now;
                return;
            }
        }
        entry.peers.push_back(peer);
        entry.times.push_back(now);
        if (static_cast<int>(entry.peers.size()) > kPeerStoreMaxPeers) {
            entry.peers.erase(entry.peers.begin());
            entry.times.erase(entry.times.begin());
        }
    }
    std::vector<PeerAddr> local_peers_locked(const Sha1Digest& hash, int64_t now) const {
        std::vector<PeerAddr> out;
        const auto it = peer_store_.find(hash);
        if (it == peer_store_.end()) return out;
        for (size_t i = 0; i < it->second.peers.size(); ++i) {
            if (now - it->second.times[i] <= kPeerStoreTtlMs) out.push_back(it->second.peers[i]);
        }
        return out;
    }
    void prune_peer_store(int64_t now) {
        for (auto it = peer_store_.begin(); it != peer_store_.end();) {
            PeerEntry& entry = it->second;
            size_t w = 0;
            for (size_t i = 0; i < entry.peers.size(); ++i) {
                if (now - entry.times[i] <= kPeerStoreTtlMs) {
                    entry.peers[w] = entry.peers[i];
                    entry.times[w] = entry.times[i];
                    ++w;
                }
            }
            entry.peers.resize(w);
            entry.times.resize(w);
            if (entry.peers.empty()) { it = peer_store_.erase(it); } else {
                ++it;
            }
        }
    }

    // ---- random helpers -----------------------------------------------------
    std::vector<uint8_t> random_bytes(size_t n) {
        std::vector<uint8_t> out(n);
        for (size_t i = 0; i < n; i += 8) {
            const uint64_t r = rng_();
            const size_t chunk = std::min<size_t>(8, n - i);
            std::memcpy(out.data() + i, &r, chunk);
        }
        return out;
    }
    Sha1Digest random_id() {
        Sha1Digest id{};
        for (int i = 0; i < kSha1Len; i += 8) {
            const uint64_t r = rng_();
            const int chunk = std::min<int>(8, kSha1Len - i);
            std::memcpy(id.data() + i, &r, static_cast<size_t>(chunk));
        }
        if (digest_is_zero(id)) id[0] = 1;
        return id;
    }

    // ---- KRPC dispatch ------------------------------------------------------
    void handle_packet(const std::string& data, const PeerAddr& from, int64_t now) {
        if (data.empty() || data.size() > kMaxPacketBytes) return;
        BValue msg;
        std::string parse_err;
        if (!bencode_parse(data, msg, &parse_err) || !msg.is_dict()) return;
        const BValue* y = msg.find("y");
        if (y == nullptr || !y->is_string()) return;
        if (y->str == "q") { handle_query(msg, from, now); } else if (y->str == "r" || y->str == "e") {
            handle_reply(msg, from, now);
        }
    }
    void handle_query(const BValue& msg, const PeerAddr& from, int64_t now) {
        const BValue* tid_v = msg.find("t");
        if (tid_v == nullptr || !tid_v->is_string()) return;
        const std::string tid = tid_v->str;
        const BValue* q = msg.find("q");
        if (q == nullptr || !q->is_string()) {
            send_error(from, tid, 202, "Protocol Error");
            return;
        }
        const BValue* args = msg.find("a");
        if (args == nullptr || !args->is_dict()) {
            send_error(from, tid, 202, "Protocol Error");
            return;
        }
        Sha1Digest peer_id{};
        if (digest_arg(*args, "id", &peer_id)) add_node(peer_id, from, now);

        BValue reply = bdict();
        dict_add(reply, "id", bstr(digest_bytes(self_id_)));

        if (q->str == "ping") {
            send_response(from, tid, std::move(reply));
            return;
        }
        if (q->str == "find_node") {
            Sha1Digest target = self_id_;
            digest_arg(*args, "target", &target);
            std::vector<NodeInfo> closest = closest_nodes_locked(target, kK + 1);
            std::vector<std::pair<Sha1Digest, PeerAddr>> compact;
            for (const auto& n : closest) {
                if (n.addr == from) continue;
                compact.emplace_back(n.id, n.addr);
                if (static_cast<int>(compact.size()) >= kK) break;
            }
            dict_add(reply, "nodes", bstr(encode_compact_nodes(compact)));
            send_response(from, tid, std::move(reply));
            return;
        }
        if (q->str == "get_peers") {
            Sha1Digest info_hash{};
            if (!digest_arg(*args, "info_hash", &info_hash)) {
                send_error(from, tid, 203, "Protocol Error");
                return;
            }
            std::vector<NodeInfo> closest = closest_nodes_locked(info_hash, kK + 1);
            std::vector<std::pair<Sha1Digest, PeerAddr>> compact;
            for (const auto& n : closest) {
                if (n.addr == from) continue;
                compact.emplace_back(n.id, n.addr);
                if (static_cast<int>(compact.size()) >= kK) break;
            }
            dict_add(reply, "nodes", bstr(encode_compact_nodes(compact)));
            dict_add(reply, "token", bstr(make_token(from.ip)));
            const std::vector<PeerAddr> peers = local_peers_locked(info_hash, now);
            if (!peers.empty()) {
                BValue values = blist();
                for (const auto& p : peers) values.list.push_back(bstr(encode_compact_peer(p)));
                dict_add(reply, "values", std::move(values));
            }
            send_response(from, tid, std::move(reply));
            return;
        }
        if (q->str == "announce_peer") {
            Sha1Digest info_hash{};
            if (!digest_arg(*args, "info_hash", &info_hash)) {
                send_error(from, tid, 203, "Protocol Error");
                return;
            }
            const BValue* token_v = args->find("token");
            const std::string token = (token_v != nullptr && token_v->is_string())
                                          ? token_v->str
                                          : std::string();
            if (!verify_token(from.ip, token)) {
                send_error(from, tid, 203, "Bad Token");
                return;
            }
            uint16_t peer_port = from.port;
            if (args->int_or("implied_port", 0) == 0) {
                const int64_t advertised = args->int_or("port", 0);
                if (advertised > 0 && advertised <= 65535) { peer_port = static_cast<uint16_t>(advertised); }
            }
            PeerAddr peer;
            peer.ip = from.ip;
            peer.port = peer_port;
            store_peer(info_hash, peer, now);
            send_response(from, tid, std::move(reply));
            return;
        }
        send_error(from, tid, 204, "Method Unknown");
    }
    void handle_reply(const BValue& msg, const PeerAddr& from, int64_t now) {
        const BValue* y = msg.find("y");
        const bool is_error = (y != nullptr && y->is_string() && y->str == "e");
        // Learn the responder id first: even unsolicited/expired replies are
        // useful for routing table maintenance.
        Sha1Digest responder_id{};
        bool has_id = false;
        if (!is_error) {
            const BValue* r = msg.find("r");
            if (r != nullptr && r->is_dict() && digest_arg(*r, "id", &responder_id)) {
                has_id = true;
                add_node(responder_id, from, now);
            }
        }
        const BValue* tid_v = msg.find("t");
        if (tid_v == nullptr || !tid_v->is_string()) return;
        auto it = pending_.find(tid_v->str);
        if (it == pending_.end()) return;
        const PendingQuery pending = it->second;
        pending_.erase(it);
        auto op = pending.op.lock();
        if (!op || op->done) return;
        if (pending.announce_probe) {
            if (op->phase == OpPhase::kAnnounceWait) ++op->announce_replies;
            op->last_progress = now;
            return;
        }
        const int ci = find_candidate_index(op, pending.addr);
        if (ci >= 0) {
            Candidate& c = op->candidates[static_cast<size_t>(ci)];
            c.state = is_error ? 3 : 2;
            if (has_id) {
                c.id = responder_id;
                c.has_id = true;
            }
        }
        if (is_error) {
            op->last_progress = now;
            return;
        }
        const BValue* r = msg.find("r");
        if (r == nullptr || !r->is_dict()) return;
        const BValue* nodes_v = r->find("nodes");
        if (nodes_v != nullptr && nodes_v->is_string()) { add_candidates_from_nodes(op, nodes_v->str, now); }
        const BValue* values_v = r->find("values");
        if (values_v != nullptr && values_v->is_list()) {
            for (const auto& v : values_v->list) {
                if (!v.is_string()) continue;
                PeerAddr peer;
                if (decode_compact_peer(v.str, &peer) && add_peer_unique(&op->peers, peer)) { op->last_progress = now; }
            }
        }
        const BValue* token_v = r->find("token");
        if (token_v != nullptr && token_v->is_string() && op->is_announce) {
            TokenEntry entry;
            entry.addr = from;
            entry.id = responder_id;
            entry.token = token_v->str;
            op->tokens.push_back(std::move(entry));
            op->last_progress = now;
        }
    }
    // ---- lookups ------------------------------------------------------------
    void sort_candidates(const std::shared_ptr<LookupOp>& op) {
        std::sort(op->candidates.begin(), op->candidates.end(),
                  [&op](const Candidate& a, const Candidate& b) {
                      if (a.has_id != b.has_id) return a.has_id;
                      return xor_cmp(a.id, b.id, op->info_hash) < 0;
                  });
    }
    int find_candidate_index(const std::shared_ptr<LookupOp>& op, const PeerAddr& addr) const {
        for (size_t i = 0; i < op->candidates.size(); ++i) {
            if (op->candidates[i].addr == addr) return static_cast<int>(i);
        }
        return -1;
    }
    void add_candidates_from_nodes(const std::shared_ptr<LookupOp>& op, const std::string& compact,
                                   int64_t now) {
        std::vector<std::pair<Sha1Digest, PeerAddr>> decoded;
        decode_compact_nodes(compact, &decoded);
        bool changed = false;
        for (const auto& entry : decoded) {
            if (entry.first == self_id_) continue;
            bool duplicate = false;
            for (auto& c : op->candidates) {
                if (c.addr == entry.second) {
                    duplicate = true;
                    if (!c.has_id) {
                        c.id = entry.first;
                        c.has_id = true;
                        changed = true;
                    }
                    break;
                }
                if (c.has_id && c.id == entry.first) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) continue;
            Candidate c;
            c.id = entry.first;
            c.addr = entry.second;
            c.has_id = true;
            c.state = 0;
            op->candidates.push_back(std::move(c));
            changed = true;
        }
        if (!changed) return;
        sort_candidates(op);
        if (static_cast<int>(op->candidates.size()) > kMaxCandidates) { op->candidates.resize(static_cast<size_t>(kMaxCandidates)); }
        op->last_progress = now;
    }
    void finish_lookup(const std::shared_ptr<LookupOp>& op, int64_t now) {
        for (auto& c : op->candidates) {
            if (c.state == 1) {
                pending_.erase(c.tid);
                c.state = 3;
            }
        }
        // A node also knows peers it was told about; include them in results.
        for (const auto& p : local_peers_locked(op->info_hash, now)) { add_peer_unique(&op->peers, p); }
        if (!op->is_announce) {
            op->done = true;
            return;
        }
        op->phase = OpPhase::kAnnounceWait;
        op->settle_until = now + kAnnounceWaitMs;
        int sent = 0;
        std::vector<PeerAddr> used;
        for (const auto& token_entry : op->tokens) {
            if (sent >= kK) break;
            bool duplicate = false;
            for (const auto& addr : used) {
                if (addr == token_entry.addr) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) continue;
            const std::string tid =
                send_announce(op, token_entry.addr, op->info_hash, op->peer_port, token_entry.token);
            if (tid.empty()) continue;
            used.push_back(token_entry.addr);
            op->probe_tids.push_back(tid);
            ++sent;
        }
        op->announce_sent = sent;
        if (sent == 0) op->done = true;
    }
    void lookup_step(const std::shared_ptr<LookupOp>& op, int64_t now) {
        if (now >= op->deadline) {
            finish_lookup(op, now);
            return;
        }
        if (op->candidates.empty()) {
            for (const auto& n : closest_nodes_locked(op->info_hash, kK)) {
                Candidate c;
                c.id = n.id;
                c.addr = n.addr;
                c.has_id = true;
                op->candidates.push_back(std::move(c));
            }
            if (op->candidates.empty()) {
                // Cold start: ask the bootstrap routers directly.
                for (const auto& addr : bootstrap_addrs_) {
                    if (static_cast<int>(op->candidates.size()) >= kK) break;
                    Candidate c;
                    c.addr = addr;
                    c.has_id = false;
                    op->candidates.push_back(std::move(c));
                }
            }
            sort_candidates(op);
            if (op->candidates.empty()) return;  // bootstrap not resolved yet
        }

        int inflight = 0;
        for (auto& c : op->candidates) {
            if (c.state == 1 && now - c.sent_at > kQueryTimeoutMs) {
                pending_.erase(c.tid);
                c.state = 3;  // timed out
            }
            if (c.state == 1) ++inflight;
        }

        sort_candidates(op);
        const int window = std::min<int>(kK, static_cast<int>(op->candidates.size()));
        int unqueried = 0;
        for (int i = 0; i < window; ++i) {
            if (op->candidates[static_cast<size_t>(i)].state == 0) ++unqueried;
        }

        while (inflight < kAlpha && unqueried > 0 && op->queries_sent < kMaxQueriesPerOp) {
            int pick = -1;
            for (int i = 0; i < window; ++i) {
                if (op->candidates[static_cast<size_t>(i)].state == 0) {
                    pick = i;
                    break;
                }
            }
            if (pick < 0) break;
            Candidate& c = op->candidates[static_cast<size_t>(pick)];
            ++op->queries_sent;
            --unqueried;
            const std::string tid = send_get_peers(op, c.addr, op->info_hash);
            if (tid.empty()) {
                c.state = 3;
                continue;
            }
            c.state = 1;
            c.sent_at = now;
            c.tid = tid;
            ++inflight;
            op->last_progress = now;
        }

        const bool exhausted = (unqueried == 0) || (op->queries_sent >= kMaxQueriesPerOp);
        if (inflight == 0 && exhausted) finish_lookup(op, now);
    }
    void step_op(const std::shared_ptr<LookupOp>& op, int64_t now) {
        if (op->phase == OpPhase::kLookup) lookup_step(op, now);
        if (op->phase == OpPhase::kAnnounceWait) {
            if (op->announce_replies >= op->announce_sent || now >= op->settle_until) {
                for (const auto& tid : op->probe_tids) pending_.erase(tid);
                op->probe_tids.clear();
                op->done = true;
            }
        }
    }
    void drive_ops(int64_t now) {
        if (ops_.empty()) return;
        std::vector<std::shared_ptr<LookupOp>> keep;
        keep.reserve(ops_.size());
        bool any_done = false;
        for (auto& op : ops_) {
            if (!op->done) step_op(op, now);
            if (op->done) { any_done = true; } else {
                keep.push_back(op);
            }
        }
        ops_.swap(keep);
        if (any_done) cv_.notify_all();
    }
    std::vector<PeerAddr> run_lookup(const Sha1Digest& info_hash, int timeout_ms, bool announce,
                                     uint16_t peer_port) {
        std::vector<PeerAddr> result;
        if (!running_.load()) return result;
        int timeout = timeout_ms;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_.load()) return result;
            if (timeout <= 0) timeout = config_.default_timeout_ms;
        }
        if (timeout < 100) timeout = 100;
        auto op = std::make_shared<LookupOp>();
        op->is_announce = announce;
        op->info_hash = info_hash;
        op->peer_port = peer_port;
        op->deadline = now_ms() + timeout;
        op->last_progress = now_ms();
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_.load()) return result;
            ops_.push_back(op);
        }
        const int wait_ms = timeout + (announce ? 1500 : 1000);
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(wait_ms),
                         [this, &op]() { return op->done || !running_.load(); });
            if (announce) return result;
            result = op->peers;
            for (const auto& p : local_peers_locked(info_hash, now_ms())) { add_peer_unique(&result, p); }
        }
        return result;
    }
    // ---- periodic maintenance ----------------------------------------------
    void resolve_builtin_bootstrap() {
        for (const auto& entry : kBuiltinBootstrap) {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            hints.ai_protocol = IPPROTO_UDP;
            char port_text[16];
            std::snprintf(port_text, sizeof(port_text), "%u", static_cast<unsigned int>(entry.port));
            addrinfo* resolved = nullptr;
            if (getaddrinfo(entry.host, port_text, &hints, &resolved) != 0) continue;
            for (addrinfo* it = resolved; it != nullptr; it = it->ai_next) {
                if (it->ai_family != AF_INET || it->ai_addr == nullptr) continue;
                const sockaddr_in* sa = reinterpret_cast<const sockaddr_in*>(it->ai_addr);
                PeerAddr addr;
                addr.ip = sa->sin_addr.s_addr;
                addr.port = ntohs(sa->sin_port);
                if (!addr.valid()) continue;
                bool known = false;
                for (const auto& existing : bootstrap_addrs_) {
                    if (existing == addr) {
                        known = true;
                        break;
                    }
                }
                if (!known) bootstrap_addrs_.push_back(addr);
            }
            if (resolved != nullptr) freeaddrinfo(resolved);
        }
    }
    void bootstrap_step(int64_t now) {
        if (bootstrap_addrs_.empty() && config_.bootstrap.empty() &&
            (last_resolve_ == 0 || now - last_resolve_ >= kResolveRetryMs)) {
            last_resolve_ = now;
            resolve_builtin_bootstrap();
        }
        if (bootstrap_addrs_.empty()) return;
        const bool table_healthy = static_cast<int>(nodes_.size()) >= 4;
        if (last_bootstrap_ != 0) {
            const int64_t gap = now - last_bootstrap_;
            if (gap < kBootstrapRetryMs) return;
            if (table_healthy && gap < kRefreshMs) return;
        }
        last_bootstrap_ = now;
        int sent = 0;
        for (const auto& addr : bootstrap_addrs_) {
            if (sent >= 8) break;
            send_find_node(addr, self_id_);  // BEP5: bootstrap with our own id
            ++sent;
        }
    }
    void refresh_step(int64_t now) {
        (void)now;
        if (nodes_.empty()) return;
        const Sha1Digest target = random_id();
        int sent = 0;
        for (const auto& n : closest_nodes_locked(target, 4)) {
            if (sent >= 4) break;
            send_find_node(n.addr, target);
            ++sent;
        }
    }
    void periodic(int64_t now) {
        if (secret_.empty()) {
            secret_ = random_bytes(kSecretLen);
            prev_secret_.clear();
            secret_rotated_ = now;
        } else if (now - secret_rotated_ >= kTokenRotateMs) {
            rotate_secret(now);
        }
        if (last_maintenance_ == 0 || now - last_maintenance_ >= kMaintenanceMs) {
            last_maintenance_ = now;
            prune_nodes(now);
            prune_peer_store(now);
        }
        if (last_refresh_ == 0 || now - last_refresh_ >= kRefreshMs) {
            last_refresh_ = now;
            refresh_step(now);
        }
        bootstrap_step(now);
    }

    // ---- UDP thread ---------------------------------------------------------
    void thread_main() {
        std::vector<char> buffer(kMaxPacketBytes);
        std::string packet;
        while (running_.load()) {
            fd_set read_set;
            FD_ZERO(&read_set);
            FD_SET(sock_, &read_set);
            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = kSocketTickMs * 1000;
            // nfds is ignored on Windows.
            const int ready = select(0, &read_set, nullptr, nullptr, &timeout);
            int64_t now = now_ms();
            if (ready > 0 && FD_ISSET(sock_, &read_set)) {
                for (int i = 0; i < 64; ++i) {
                    sockaddr_in from{};
                    int from_len = static_cast<int>(sizeof(from));
                    const int received =
                        recvfrom(sock_, buffer.data(), static_cast<int>(buffer.size()), 0,
                                 reinterpret_cast<sockaddr*>(&from), &from_len);
                    if (received == SOCKET_ERROR) {
                        const int code = WSAGetLastError();
                        if (code == WSAEWOULDBLOCK) break;
                        // ICMP unreachable / oversized datagram etc.: drop it.
                        if (code == WSAECONNRESET || code == WSAEMSGSIZE ||
                            code == WSAENETRESET) {
                            continue;
                        }
                        continue;
                    }
                    if (received <= 0) continue;
                    PeerAddr src;
                    src.ip = from.sin_addr.s_addr;
                    src.port = ntohs(from.sin_port);
                    if (!src.valid()) continue;
                    packet.assign(buffer.data(), static_cast<size_t>(received));
                    std::lock_guard<std::mutex> lk(mu_);
                    handle_packet(packet, src, now);
                }
            }
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_.load()) break;
            now = now_ms();
            drive_ops(now);
            periodic(now);
        }
    }
};

// ==================== DhtNode (frozen interface, bt_dht.h) =================
DhtNode::DhtNode() : impl_(new Impl()) {}
DhtNode::~DhtNode() {
    if (impl_ != nullptr) {
        impl_->stop();
        delete impl_;
        impl_ = nullptr;
    }
}

bool DhtNode::start(const DhtConfig& config, std::string* err) {
    if (impl_ == nullptr) return false;
    return impl_->start(config, err);
}

void DhtNode::stop() { if (impl_ != nullptr) impl_->stop(); }

bool DhtNode::running() const { return impl_ != nullptr && impl_->running(); }

uint16_t DhtNode::port() const { return impl_ != nullptr ? impl_->port() : 0; }

std::vector<PeerAddr> DhtNode::get_peers(const Sha1Digest& info_hash, int timeout_ms) {
    if (impl_ == nullptr) return {};
    return impl_->run_lookup(info_hash, timeout_ms, false, 0);
}

void DhtNode::announce_peer(const Sha1Digest& info_hash, uint16_t peer_port, int timeout_ms) {
    if (impl_ == nullptr) return;
    impl_->run_lookup(info_hash, timeout_ms, true, peer_port);
}

int DhtNode::node_count() const { return impl_ != nullptr ? impl_->node_count() : 0; }

}  // namespace fastbt
