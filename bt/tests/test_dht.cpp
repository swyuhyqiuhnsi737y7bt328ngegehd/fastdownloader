// fastbt — offline loopback self-test for the DHT node (BEP5).
// Two DhtNode instances talk to each other over 127.0.0.1 UDP (bootstrap,
// find_node, get_peers, announce_peer, tokens). No internet is used: the
// built-in public bootstrap routers are replaced by an unreachable address.
// Build: g++ -std=c++17 -O2 -Wall -Wextra -Ibt bt/tests/test_dht.cpp bt/dht.cpp
//   bt/common.cpp bt/sha1.cpp bt/bencode.cpp -o bt/build_tmp/test_dht.exe -lws2_32

#include "bt_dht.h"

#include <cstdio>
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <thread>
#include <vector>

using fastbt::DhtConfig;
using fastbt::DhtNode;
using fastbt::PeerAddr;
using fastbt::Sha1Digest;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
    }
}

bool wait_until(const std::function<bool()>& predicate, int timeout_ms) {
    const int64_t deadline = fastbt::now_ms() + timeout_ms;
    while (fastbt::now_ms() < deadline) {
        if (predicate()) return true;
        fastbt::sleep_ms(20);
    }
    return predicate();
}

PeerAddr loopback(uint16_t port) {
    PeerAddr addr;
    addr.ip = inet_addr("127.0.0.1");
    addr.port = port;
    return addr;
}

Sha1Digest random_hash() {
    static std::mt19937_64 rng{std::random_device{}()};
    Sha1Digest hash{};
    for (size_t i = 0; i < hash.size(); ++i) {
        hash[i] = static_cast<uint8_t>(rng() & 0xFF);
    }
    if (hash[0] == 0) hash[0] = 1;
    return hash;
}

bool has_peer(const std::vector<PeerAddr>& peers, uint16_t port) {
    const uint32_t loopback_ip = loopback(0).ip;
    for (const auto& p : peers) {
        if (p.port == port && p.ip == loopback_ip) return true;
    }
    return false;
}

int count_peer(const std::vector<PeerAddr>& peers, uint16_t port) {
    const uint32_t loopback_ip = loopback(0).ip;
    int count = 0;
    for (const auto& p : peers) {
        if (p.port == port && p.ip == loopback_ip) ++count;
    }
    return count;
}

// Binds an ephemeral UDP port and reports it; used to force a bind conflict.
bool bind_blocker(SOCKET* out_socket, uint16_t* out_port) {
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;
    if (bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(sock);
        return false;
    }
    sockaddr_in bound{};
    int bound_len = static_cast<int>(sizeof(bound));
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
        closesocket(sock);
        return false;
    }
    *out_socket = sock;
    *out_port = ntohs(bound.sin_port);
    return true;
}

}  // namespace

int main() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    std::printf("=== fastbt DHT loopback self-test ===\n");
    // ---- 1. lifecycle -------------------------------------------------------
    DhtNode node_a;
    DhtConfig cfg_a;
    cfg_a.listen_port = 0;  // ephemeral UDP port
    // Unreachable loopback peer stands in for the public bootstrap routers:
    // keeps the test offline (no DNS) while still exercising the send path.
    cfg_a.bootstrap.push_back(loopback(1));
    std::string err;
    check(node_a.start(cfg_a, &err), "A start() returns true");
    check(node_a.running(), "A running() is true");
    check(node_a.port() != 0, "A port() is a nonzero ephemeral port");
    const uint16_t port_a = node_a.port();
    check(!node_a.start(cfg_a, &err), "A second start() while running is rejected");
    check(!err.empty(), "second start() reports an error message");
    // ---- 2. bootstrap: B finds A over loopback -----------------------------
    DhtNode node_b;
    DhtConfig cfg_b;
    cfg_b.bootstrap.push_back(loopback(port_a));
    check(node_b.start(cfg_b, &err), "B start() returns true");
    check(wait_until([&] { return node_a.node_count() >= 1 && node_b.node_count() >= 1; }, 3000),
          "A and B routing tables populated by loopback bootstrap");
    check(node_a.node_count() >= 1, "A.node_count() >= 1");
    check(node_b.node_count() >= 1, "B.node_count() >= 1");
    // ---- 3. announce_peer -> get_peers -------------------------------------
    const Sha1Digest info_hash = random_hash();
    node_a.announce_peer(info_hash, 6881, 3000);
    std::vector<PeerAddr> peers;
    check(wait_until(
              [&] {
                  peers = node_b.get_peers(info_hash, 1500);
                  return has_peer(peers, 6881);
              },
              6000),
          "B.get_peers() finds the peer A announced (127.0.0.1:6881)");
    check(peers.size() >= 1, "get_peers() result is non-empty");
    // ---- 4. second peer + de-duplication -----------------------------------
    node_a.announce_peer(info_hash, 6882, 3000);
    check(wait_until(
              [&] {
                  peers = node_b.get_peers(info_hash, 1500);
                  return has_peer(peers, 6881) && has_peer(peers, 6882);
              },
              6000),
          "second announced peer (127.0.0.1:6882) is visible");
    node_a.announce_peer(info_hash, 6882, 2000);
    fastbt::sleep_ms(150);
    peers = node_b.get_peers(info_hash, 1500);
    check(count_peer(peers, 6882) == 1, "duplicate announce_peer is de-duplicated");
    // ---- 5. get_peers() from a worker thread -------------------------------
    node_a.announce_peer(info_hash, 6883, 3000);
    std::vector<PeerAddr> threaded_peers;
    std::thread worker([&] { threaded_peers = node_b.get_peers(info_hash, 3000); });
    worker.join();
    check(has_peer(threaded_peers, 6883), "get_peers() from another thread sees 6883");
    check(threaded_peers.size() >= 3, "three distinct announced peers accumulated");
    // ---- 6. unknown infohash -----------------------------------------------
    peers = node_b.get_peers(random_hash(), 1200);
    check(peers.empty(), "unknown infohash yields no peers");
    // ---- 7. stop() semantics ----------------------------------------------
    node_b.stop();
    check(!node_b.running(), "B running() is false after stop()");
    check(node_b.port() == 0, "B port() is 0 after stop()");
    check(node_b.node_count() == 0, "B node_count() is 0 after stop()");
    const int64_t stopped_at = fastbt::now_ms();
    peers = node_b.get_peers(info_hash, 500);
    const int64_t stopped_elapsed = fastbt::now_ms() - stopped_at;
    check(peers.empty(), "get_peers() on a stopped node returns empty");
    check(stopped_elapsed < 300, "get_peers() on a stopped node returns promptly");
    node_b.stop();
    check(true, "second stop() is a safe no-op");
    // ---- 8. stop/start cycle ----------------------------------------------
    check(node_b.start(cfg_b, &err), "B restart after stop() returns true");
    check(node_b.running() && node_b.port() != 0, "B running with a port after restart");
    check(wait_until([&] { return node_b.node_count() >= 1; }, 3000),
          "B routing table repopulates after restart");
    node_b.stop();
    check(!node_b.running(), "B stopped again");
    // ---- 9. bind failure is reported, not silent ---------------------------
    SOCKET blocker = INVALID_SOCKET;
    uint16_t blocked_port = 0;
    if (bind_blocker(&blocker, &blocked_port)) {
        DhtNode node_c;
        DhtConfig cfg_c;
        cfg_c.listen_port = blocked_port;
        cfg_c.bootstrap.push_back(loopback(1));
        std::string c_err;
        const bool started = node_c.start(cfg_c, &c_err);
        check(!started, "start() on an already-bound UDP port fails");
        check(!c_err.empty(), "bind failure reports an error message");
        check(!node_c.running(), "node stays stopped after bind failure");
        closesocket(blocker);
    } else {
        check(false, "could not reserve a UDP port for the bind-conflict test");
    }
    // ---- 10. fresh node: every call is a safe no-op before start() ---------
    {
        DhtNode fresh;
        check(!fresh.running(), "fresh node is not running");
        check(fresh.port() == 0, "fresh node port() is 0");
        check(fresh.node_count() == 0, "fresh node node_count() is 0");
        check(fresh.get_peers(info_hash, 200).empty(), "get_peers() before start() returns empty");
        fresh.announce_peer(info_hash, 1234, 200);
        fresh.stop();
        check(true, "get_peers()/announce_peer()/stop() before start() are safe no-ops");
    }
    // ---- 11. concurrent get_peers() calls for different infohashes ---------
    {
        check(node_b.start(cfg_b, &err), "B restart for concurrency test");
        wait_until([&] { return node_b.node_count() >= 1; }, 2000);
        const Sha1Digest h1 = random_hash();
        const Sha1Digest h2 = random_hash();
        std::vector<PeerAddr> r1;
        std::vector<PeerAddr> r2;
        std::thread t1([&] { r1 = node_b.get_peers(h1, 1500); });
        std::thread t2([&] { r2 = node_b.get_peers(h2, 1500); });
        t1.join();
        t2.join();
        check(r1.empty() && r2.empty(), "concurrent get_peers() for two hashes both return empty");
        check(node_b.running() && node_b.node_count() >= 1, "node healthy after concurrent lookups");
    }
    // ---- 12. stop() while get_peers() is in flight -------------------------
    {
        std::vector<PeerAddr> inflight;
        bool returned = false;
        const int64_t stop_started = fastbt::now_ms();
        std::thread waiter([&] {
            inflight = node_b.get_peers(random_hash(), 5000);
            returned = true;
        });
        fastbt::sleep_ms(100);
        node_b.stop();
        waiter.join();
        const int64_t stop_elapsed = fastbt::now_ms() - stop_started;
        check(returned, "in-flight get_peers() returns after stop()");
        check(inflight.empty(), "in-flight get_peers() returns empty result after stop()");
        check(stop_elapsed < 1500, "stop() while a lookup is in flight does not hang");
        check(!node_b.running(), "B is stopped at the end of the concurrency test");
    }
    // ---- 13. destructor without explicit stop() ----------------------------
    {
        DhtNode node_d;
        DhtConfig cfg_d;
        cfg_d.bootstrap.push_back(loopback(1));
        check(node_d.start(cfg_d, &err), "D start() returns true");
        check(node_d.running(), "D running() is true");
    }
    check(true, "destructor without stop() joins the thread and returns");

    node_a.stop();
    check(!node_a.running(), "A stopped");

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    WSACleanup();
    return g_fail == 0 ? 0 : 1;
}
