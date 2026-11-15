#pragma once
// fastbt — 引擎门面：C API 只依赖这一层。
// 一个 BtEngine 实例内部运行一个网络线程（select 事件循环），
// 可同时管理多个 torrent 任务；所有公有方法线程安全。

#include "bt_common.h"

namespace fastbt {

struct EngineConfig {
    std::string data_dir;  // 元数据/续传状态目录；空表示不持久化
    std::string proxy;     // http://host:port 或空（只用于 tracker；peer 直连）
    std::vector<PeerAddr> dht_bootstrap;  // 空 = 内置公共 DHT 节点
    int listen_port = 0;   // 做种监听端口；0 = 自动。enable_upload=false 时不监听
    int connection_limit = 50;  // 最多 50 个 peer 连接（fd_set 上限 64，留余量）
    int64_t download_limit = 0;  // bytes/s，0 = 不限
    int64_t upload_limit = 0;    // 上传限速 bytes/s，0 = 不限（enable_upload=true 时生效）
    bool enable_upload = false;  // true = 允许上传/做种（默认只下载）
    bool verify_on_add = true;   // 添加时校验已有数据
    bool dht_enabled = true;     // 磁力任务是否用 DHT 找 peer
};

struct TorrentStatus {
    int state = 0;  // 与 fd_bt_state 对应
    int32_t error_code = 0;
    std::string error_msg;
    int64_t total_bytes = 0;
    int64_t done_bytes = 0;       // 已完成（校验通过）字节
    int64_t downloaded_bytes = 0; // 本次会话网络下载字节
    int64_t uploaded_bytes = 0;
    int64_t down_speed = 0;       // bytes/s
    int64_t up_speed = 0;
    int32_t piece_count = 0;
    int32_t piece_done = 0;
    int32_t peers_connected = 0;
    int32_t seeds_connected = 0;
    int32_t tracker_count = 0;
    int32_t tracker_ok = 0;
    std::string info_hash_hex;
    std::string name;
    std::string save_path;
    bool is_magnet = false;  // 磁力任务（元数据阶段 name 可能是 dn 或 infohash 短串）
};

class BtEngine {
public:
    BtEngine();
    ~BtEngine();

    bool start(const EngineConfig& config, std::string* err);
    void shutdown();

    // 返回 torrent id（>=0）；失败返回 -1 并写 *err。
    int add_torrent_file(const std::string& torrent_path_utf8,
                         const std::string& save_dir_utf8, bool start_paused,
                         std::string* err);
    int add_magnet(const std::string& magnet_utf8, const std::string& save_dir_utf8,
                   bool start_paused, std::string* err);

    bool start_torrent(int id, std::string* err);
    bool pause_torrent(int id, std::string* err);
    bool stop_torrent(int id, std::string* err);  // 停止并保留续传数据
    bool remove_torrent(int id, bool delete_files, std::string* err);

    bool get_status(int id, TorrentStatus* out, std::string* err);
    // 任务详情 JSON（文件列表/tracker/节点等）；不存在返回空串。
    std::string info_json(int id);
    // 取原始 .torrent 字节（任务由 torrent 文件添加时），用于持久化。
    bool torrent_file_bytes(int id, std::string* out);

    bool set_limits(int64_t download_bytes_per_sec, int64_t upload_bytes_per_sec,
                    std::string* err);

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace fastbt
