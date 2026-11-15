#pragma once
// fastbt — DHT（BEP5 Kademlia）节点：磁力任务找 peer 用。
// 独立 UDP 线程；get_peers / announce_peer 可从任意线程调用，阻塞到超时为止。

#include "bt_common.h"

namespace fastbt {

struct DhtConfig {
    uint16_t listen_port = 0;  // 0 = 临时端口
    // 空 = 使用内置公共节点（router.bittorrent.com:6881 等）。
    std::vector<PeerAddr> bootstrap;
    int default_timeout_ms = 8000;
};

class DhtNode {
public:
    DhtNode();
    ~DhtNode();

    // 启动 UDP 线程并异步 bootstrap（不阻塞）。
    bool start(const DhtConfig& config, std::string* err);
    void stop();
    bool running() const;
    uint16_t port() const;

    // 迭代查找 infohash 的 peer，最多阻塞 timeout_ms；返回去重后的 peer 列表。
    // 从任意线程调用；未启动返回空。
    std::vector<PeerAddr> get_peers(const Sha1Digest& info_hash, int timeout_ms);

    // 向 DHT 通告本机 peer 端口（best effort；下载器 v1 不主动做种，仅预留）。
    void announce_peer(const Sha1Digest& info_hash, uint16_t peer_port, int timeout_ms);

    // 当前路由表（已知活跃节点）数量，调试/详情用。
    int node_count() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace fastbt
