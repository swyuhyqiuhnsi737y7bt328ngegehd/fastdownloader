// c_api.cpp — fastbt 稳定 C ABI 实现（契约见 bt/fastbt_api.h，门面见 bt/bt_engine.h）。
//
// 实现要点：
//   * 全局单例 fastbt::BtEngine + 一把 std::mutex：所有导出函数串行访问引擎；
//     引擎门面自身线程安全，这里再串行化是为了 init/shutdown 与调用并发时不悬空。
//   * fd_bt_init 负责把 C 配置翻译成 EngineConfig：UTF-8 字符串原样传递、
//     dht_bootstrap "host:port,host:port" 解析成 PeerAddr（域名用 getaddrinfo 解析）、
//     connection_limit 缺省 50、负值按 0/默认处理；enable_upload=1 时监听 listen_port（0=自动）。
//   * 任务注册表：记录成功加入的 id，供 fd_bt_count 与未知 id 判定使用。
//     bt_engine.h 门面没有 count/list 接口，注册表由 C ABI 层维护（id 不会复用）。
//   * 不允许 C++ 异常穿过 C ABI：每个导出函数最外层 try/catch(...) 兜底。
//   * 错误信息 thread_local：fd_bt_get_last_error 只反映调用线程最近一次错误。
//   * 缓冲区语义（get_info_json / get_torrent_file / get_last_error）：
//     buf 为 NULL 或 buf_len 不够时返回“所需大小（含 NUL）”，且不写入缓冲区；
//     空间足够时写入内容 + NUL，返回“写入长度（不含 NUL）”。
//
// 线程模型：Python 侧（GUI/CLI）通常单线程调用；引擎网络线程不会回调 C ABI。
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "bt_common.h"
#include "bt_engine.h"
#include "fastbt_api.h"

namespace {

// ---- 全局状态 ----
std::mutex g_mutex;                              // 保护 g_engine / g_torrent_ids
std::unique_ptr<fastbt::BtEngine> g_engine;      // 已 init 且 start 成功才非空
std::set<int32_t> g_torrent_ids;                 // 已成功加入的任务 id 注册表
thread_local std::string t_last_error;           // 当前线程最近一次错误信息

constexpr int kDefaultConnectionLimit = 32;
constexpr const char* kVersionString = "fastbt 1.0.0 (ABI 1)";

// ---- 小工具 ----
void set_last_error(const std::string& message) { t_last_error = message; }

int32_t fail(int32_t code, const std::string& message) {
    set_last_error(message);
    return code;
}

template <typename Fn>
int32_t api_guard(Fn&& fn) noexcept {
    try {
        return fn();
    } catch (const std::exception& e) {
        set_last_error(std::string("C++ exception: ") + e.what());
        return FD_BT_ERR_INTERNAL;
    } catch (...) {
        set_last_error("C++ exception: unknown");
        return FD_BT_ERR_INTERNAL;
    }
}

std::string trim_copy(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' ||
                           text[begin] == '\r' || text[begin] == '\n')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                           text[end - 1] == '\r' || text[end - 1] == '\n')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

bool parse_port(const std::string& text, uint16_t* out_port) {
    if (text.empty() || text.size() > 5) return false;
    int value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
        value = value * 10 + (ch - '0');
    }
    if (value <= 0 || value > 65535) return false;
    *out_port = static_cast<uint16_t>(value);
    return true;
}

bool ensure_winsock(std::string* error) {
    // Winsock 引用计数：这里只 WSAStartup 一次且不做 WSACleanup，避免和引擎内部的
    // WSA 生命周期互相干扰；进程退出时由系统回收（无实际资源泄漏）。
    static std::once_flag once;
    static int startup_result = 0;
    std::call_once(once, []() {
        WSADATA data{};
        startup_result = WSAStartup(MAKEWORD(2, 2), &data);
    });
    if (startup_result != 0) {
        if (error != nullptr) {
            *error = "WSAStartup 失败, code=" + std::to_string(startup_result);
        }
        return false;
    }
    return true;
}

bool resolve_ipv4_host(const std::string& host, uint16_t port, fastbt::PeerAddr* out) {
    if (host.empty() || port == 0 || out == nullptr) return false;
    in_addr address4{};
    if (InetPtonA(AF_INET, host.c_str(), &address4) == 1) {
        out->ip = address4.s_addr;  // 网络字节序，与 sockaddr_in.sin_addr.s_addr 一致
        out->port = port;
        return true;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || result == nullptr) {
        return false;
    }
    bool resolved = false;
    for (addrinfo* entry = result; entry != nullptr; entry = entry->ai_next) {
        if (entry->ai_family == AF_INET && entry->ai_addr != nullptr &&
            entry->ai_addrlen >= static_cast<int>(sizeof(sockaddr_in))) {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(entry->ai_addr);
            out->ip = sin->sin_addr.s_addr;
            out->port = port;
            resolved = true;
            break;
        }
    }
    freeaddrinfo(result);
    return resolved;
}

// dht_bootstrap: "host:port,host:port"（允许空格/分号分隔）；非法条目忽略，
// 全部无效或为空时返回空 vector = 引擎使用内置公共 DHT 节点。
std::vector<fastbt::PeerAddr> parse_dht_bootstrap(const char* text) {
    std::vector<fastbt::PeerAddr> servers;
    if (text == nullptr) return servers;
    const std::string raw(text);
    size_t start = 0;
    while (start <= raw.size()) {
        size_t end = raw.find_first_of(",;", start);
        if (end == std::string::npos) end = raw.size();
        const std::string item = trim_copy(raw.substr(start, end - start));
        if (!item.empty()) {
            const size_t colon = item.rfind(':');
            if (colon != std::string::npos) {
                const std::string host = trim_copy(item.substr(0, colon));
                uint16_t port = 0;
                fastbt::PeerAddr address;
                if (parse_port(trim_copy(item.substr(colon + 1)), &port) &&
                    resolve_ipv4_host(host, port, &address)) {
                    servers.push_back(address);
                }
            }
        }
        if (end >= raw.size()) break;
        start = end + 1;
    }
    return servers;
}

fastbt::EngineConfig make_engine_config(const fd_bt_config& config) {
    fastbt::EngineConfig out;
    if (config.data_dir != nullptr) out.data_dir = config.data_dir;
    if (config.proxy != nullptr) out.proxy = config.proxy;
    out.dht_bootstrap = parse_dht_bootstrap(config.dht_bootstrap);
    out.listen_port = config.listen_port > 0 ? config.listen_port : 0;  // 0 = 自动端口（仅做种时监听）
    out.connection_limit =
        config.connection_limit > 0 ? config.connection_limit : kDefaultConnectionLimit;
    out.download_limit = config.download_limit > 0 ? config.download_limit : 0;
    out.upload_limit = config.upload_limit > 0 ? config.upload_limit : 0;
    out.enable_upload = config.enable_upload != 0;  // 做种/上传（默认关闭，调用方显式开启）
    out.verify_on_add = config.verify_on_add != 0;
    out.dht_enabled = config.dht_enabled != 0;
    return out;
}

// 把引擎门面的错误文本粗分类成 FD_BT_ERR_*（引擎错误文案可能是中英文）。
int32_t map_engine_error(const std::string& error, int32_t fallback) {
    if (error.empty()) return fallback;
    std::string lower;
    lower.reserve(error.size());
    for (const char ch : error) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    const auto has = [&lower](const char* needle) { return lower.find(needle) != std::string::npos; };
    if (has("not found") || has("no such") || has("missing") || has("不存在") ||
        has("找不到")) {
        return FD_BT_ERR_NOT_FOUND;
    }
    if (has("already") || has("busy") || has("已初始化") || has("重复")) {
        return FD_BT_ERR_BUSY;
    }
    if (has("unsupported") || has("not supported") || has("不支持")) {
        return FD_BT_ERR_UNSUPPORTED;
    }
    if (has("invalid") || has("parse") || has("malformed") || has("corrupt") ||
        has("解析") || has("非法") || has("损坏") || has("格式")) {
        return FD_BT_ERR_PARSE;
    }
    if (has("open") || has("read") || has("write") || has("disk") || has("create") ||
        has("io ") || has("i/o") || has("目录") || has("文件") || has("磁盘") ||
        has("读写")) {
        return FD_BT_ERR_IO;
    }
    return fallback;
}

// 缓冲区输出：返回所需大小（含 NUL）或写入长度（不含 NUL），空间足够时保证 NUL 结尾。
int32_t copy_out_string(const std::string& text, char* buffer, int32_t buffer_len) {
    if (buffer_len < 0) return fail(FD_BT_ERR_INVALID_ARG, "buf_len 不能为负数");
    const size_t required = text.size() + 1;
    if (buffer == nullptr || static_cast<size_t>(buffer_len) < required) {
        return static_cast<int32_t>(required);
    }
    if (!text.empty()) std::memcpy(buffer, text.data(), text.size());
    buffer[text.size()] = '\0';
    return static_cast<int32_t>(text.size());
}

template <size_t N>
void copy_cstr(char (&dest)[N], const std::string& source) {
    const size_t limit = N - 1;
    const size_t count = source.size() < limit ? source.size() : limit;
    if (count > 0) std::memcpy(dest, source.data(), count);
    dest[count] = '\0';
}

void fill_status_locked(int32_t torrent_id, const fastbt::TorrentStatus& status,
                        fd_bt_status* out) {
    std::memset(out, 0, sizeof(*out));
    out->abi_version = FD_BT_ABI_VERSION;
    out->torrent_id = torrent_id;
    int32_t state = status.state;
    if (state < FD_BT_STATE_IDLE || state > FD_BT_STATE_STOPPED) {
        state = FD_BT_STATE_ERROR;
    }
    out->state = state;
    out->error_code = status.error_code;
    out->total_bytes = status.total_bytes;
    out->done_bytes = status.done_bytes;
    out->downloaded_bytes = status.downloaded_bytes;
    out->uploaded_bytes = status.uploaded_bytes;
    out->down_speed = status.down_speed;
    out->up_speed = status.up_speed;
    out->piece_count = status.piece_count;
    out->piece_done = status.piece_done;
    out->peers_connected = status.peers_connected;
    out->seeds_connected = status.seeds_connected;
    out->tracker_count = status.tracker_count;
    out->tracker_ok = status.tracker_ok;
    copy_cstr(out->info_hash_hex, status.info_hash_hex);
    copy_cstr(out->name, status.name);
    copy_cstr(out->save_path, status.save_path);
    copy_cstr(out->error_msg, status.error_msg);
}

// ---- 前置检查（调用方必须已持有 g_mutex）----
int32_t require_engine_locked(const char* action) {
    if (!g_engine) {
        return fail(FD_BT_ERR_NOT_INITIALIZED, std::string(action) + ": 引擎未初始化");
    }
    return FD_BT_OK;
}

int32_t check_torrent_id_locked(const char* action, int32_t torrent_id) {
    if (torrent_id < 0) {
        return fail(FD_BT_ERR_INVALID_ARG,
                    std::string(action) + ": torrent_id 无效: " + std::to_string(torrent_id));
    }
    if (g_torrent_ids.find(torrent_id) == g_torrent_ids.end()) {
        return fail(FD_BT_ERR_NOT_FOUND,
                    std::string(action) + ": 任务不存在: " + std::to_string(torrent_id));
    }
    return FD_BT_OK;
}

int32_t engine_error(const char* action, const std::string& error, int32_t fallback) {
    std::string message(action);
    message += ": ";
    message += error.empty() ? "操作失败" : error;
    return fail(map_engine_error(error, fallback), message);
}

}  // namespace

// ============================ 生命周期 ============================
extern "C" FASTBT_API int32_t fd_bt_abi_version(void) {
    return FD_BT_ABI_VERSION;
}

extern "C" FASTBT_API const char* fd_bt_version(void) {
    return kVersionString;
}

extern "C" FASTBT_API int32_t fd_bt_status_size(void) {
    return static_cast<int32_t>(sizeof(fd_bt_status));
}

extern "C" FASTBT_API int32_t fd_bt_config_size(void) {
    return static_cast<int32_t>(sizeof(fd_bt_config));
}

extern "C" FASTBT_API int32_t fd_bt_init(const fd_bt_config* config) {
    return api_guard([config]() -> int32_t {
        if (config == nullptr) {
            return fail(FD_BT_ERR_INVALID_ARG, "fd_bt_init: config 为空指针");
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_engine) {
            return fail(FD_BT_ERR_BUSY, "fd_bt_init: 引擎已初始化，重复 init");
        }
        std::string winsock_error;
        if (!ensure_winsock(&winsock_error)) {
            return fail(FD_BT_ERR_INTERNAL, "fd_bt_init: " + winsock_error);
        }
        fastbt::EngineConfig engine_config = make_engine_config(*config);
        std::string error;
        std::unique_ptr<fastbt::BtEngine> engine(new fastbt::BtEngine());
        if (!engine->start(engine_config, &error)) {
            return engine_error("fd_bt_init", error, FD_BT_ERR_INTERNAL);
        }
        g_engine = std::move(engine);
        g_torrent_ids.clear();
        return FD_BT_OK;
    });
}

extern "C" FASTBT_API void fd_bt_shutdown(void) {
    // 未初始化时安全空操作；已初始化时先停引擎再销毁，之后允许再次 init。
    try {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_engine) return;
        try {
            g_engine->shutdown();
        } catch (const std::exception& e) {
            set_last_error(std::string("fd_bt_shutdown: ") + e.what());
        } catch (...) {
            set_last_error("fd_bt_shutdown: unknown exception");
        }
        g_engine.reset();
        g_torrent_ids.clear();
    } catch (const std::exception& e) {
        try {
            set_last_error(std::string("fd_bt_shutdown: ") + e.what());
        } catch (...) {
        }
    } catch (...) {
        try {
            set_last_error("fd_bt_shutdown: unknown exception");
        } catch (...) {
        }
    }
}

// ============================ 任务管理 ============================
extern "C" FASTBT_API int32_t fd_bt_add_torrent_file(const char* torrent_path_utf8,
                                                     const char* save_dir_utf8,
                                                     int32_t start_paused,
                                                     int32_t* out_id) {
    return api_guard([=]() -> int32_t {
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_add_torrent_file");
        if (code != FD_BT_OK) return code;
        if (torrent_path_utf8 == nullptr || torrent_path_utf8[0] == '\0') {
            return fail(FD_BT_ERR_INVALID_ARG, "fd_bt_add_torrent_file: torrent_path 为空");
        }
        if (out_id == nullptr) {
            return fail(FD_BT_ERR_INVALID_ARG, "fd_bt_add_torrent_file: out_id 为空指针");
        }
        *out_id = -1;
        const std::string torrent_path(torrent_path_utf8);
        const std::string save_dir(save_dir_utf8 != nullptr ? save_dir_utf8 : "");
        std::string error;
        const int torrent_id = g_engine->add_torrent_file(torrent_path, save_dir,
                                                          start_paused != 0, &error);
        if (torrent_id < 0) {
            return engine_error("fd_bt_add_torrent_file", error, FD_BT_ERR_PARSE);
        }
        g_torrent_ids.insert(torrent_id);
        *out_id = torrent_id;
        return FD_BT_OK;
    });
}

extern "C" FASTBT_API int32_t fd_bt_add_magnet(const char* magnet_utf8,
                                               const char* save_dir_utf8,
                                               int32_t start_paused,
                                               int32_t* out_id) {
    return api_guard([=]() -> int32_t {
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_add_magnet");
        if (code != FD_BT_OK) return code;
        if (magnet_utf8 == nullptr || magnet_utf8[0] == '\0') {
            return fail(FD_BT_ERR_INVALID_ARG, "fd_bt_add_magnet: magnet 为空");
        }
        if (out_id == nullptr) {
            return fail(FD_BT_ERR_INVALID_ARG, "fd_bt_add_magnet: out_id 为空指针");
        }
        *out_id = -1;
        const std::string magnet(magnet_utf8);
        const std::string save_dir(save_dir_utf8 != nullptr ? save_dir_utf8 : "");
        std::string error;
        const int torrent_id = g_engine->add_magnet(magnet, save_dir, start_paused != 0, &error);
        if (torrent_id < 0) {
            return engine_error("fd_bt_add_magnet", error, FD_BT_ERR_PARSE);
        }
        g_torrent_ids.insert(torrent_id);
        *out_id = torrent_id;
        return FD_BT_OK;
    });
}

extern "C" FASTBT_API int32_t fd_bt_start(int32_t torrent_id) {
    return api_guard([torrent_id]() -> int32_t {
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_start");
        if (code != FD_BT_OK) return code;
        code = check_torrent_id_locked("fd_bt_start", torrent_id);
        if (code != FD_BT_OK) return code;
        std::string error;
        if (!g_engine->start_torrent(torrent_id, &error)) {
            return engine_error("fd_bt_start", error, FD_BT_ERR_INTERNAL);
        }
        return FD_BT_OK;
    });
}

extern "C" FASTBT_API int32_t fd_bt_pause(int32_t torrent_id) {
    return api_guard([torrent_id]() -> int32_t {
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_pause");
        if (code != FD_BT_OK) return code;
        code = check_torrent_id_locked("fd_bt_pause", torrent_id);
        if (code != FD_BT_OK) return code;
        std::string error;
        if (!g_engine->pause_torrent(torrent_id, &error)) {
            return engine_error("fd_bt_pause", error, FD_BT_ERR_INTERNAL);
        }
        return FD_BT_OK;
    });
}

extern "C" FASTBT_API int32_t fd_bt_stop(int32_t torrent_id) {
    return api_guard([torrent_id]() -> int32_t {
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_stop");
        if (code != FD_BT_OK) return code;
        code = check_torrent_id_locked("fd_bt_stop", torrent_id);
        if (code != FD_BT_OK) return code;
        std::string error;
        if (!g_engine->stop_torrent(torrent_id, &error)) {
            return engine_error("fd_bt_stop", error, FD_BT_ERR_INTERNAL);
        }
        return FD_BT_OK;
    });
}

extern "C" FASTBT_API int32_t fd_bt_remove(int32_t torrent_id, int32_t delete_files) {
    return api_guard([torrent_id, delete_files]() -> int32_t {
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_remove");
        if (code != FD_BT_OK) return code;
        code = check_torrent_id_locked("fd_bt_remove", torrent_id);
        if (code != FD_BT_OK) return code;
        std::string error;
        if (!g_engine->remove_torrent(torrent_id, delete_files != 0, &error)) {
            return engine_error("fd_bt_remove", error, FD_BT_ERR_INTERNAL);
        }
        g_torrent_ids.erase(torrent_id);
        return FD_BT_OK;
    });
}

// ============================ 查询 ============================
extern "C" FASTBT_API int32_t fd_bt_get_status(int32_t torrent_id, fd_bt_status* out) {
    return api_guard([torrent_id, out]() -> int32_t {
        if (out == nullptr) {
            return fail(FD_BT_ERR_INVALID_ARG, "fd_bt_get_status: out 为空指针");
        }
        std::memset(out, 0, sizeof(*out));
        out->abi_version = FD_BT_ABI_VERSION;
        out->torrent_id = torrent_id;
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_get_status");
        if (code != FD_BT_OK) return code;
        code = check_torrent_id_locked("fd_bt_get_status", torrent_id);
        if (code != FD_BT_OK) return code;
        fastbt::TorrentStatus status;
        std::string error;
        if (!g_engine->get_status(torrent_id, &status, &error)) {
            return engine_error("fd_bt_get_status", error, FD_BT_ERR_NOT_FOUND);
        }
        fill_status_locked(torrent_id, status, out);
        return FD_BT_OK;
    });
}

extern "C" FASTBT_API int32_t fd_bt_get_info_json(int32_t torrent_id, char* buf,
                                                  int32_t buf_len) {
    return api_guard([=]() -> int32_t {
        if (buf_len < 0) {
            return fail(FD_BT_ERR_INVALID_ARG, "fd_bt_get_info_json: buf_len 不能为负数");
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_get_info_json");
        if (code != FD_BT_OK) return code;
        code = check_torrent_id_locked("fd_bt_get_info_json", torrent_id);
        if (code != FD_BT_OK) return code;
        // info_json 对不存在任务返回空串，但 id 已通过注册表校验，空串是合法的“无详情”。
        const std::string json = g_engine->info_json(torrent_id);
        return copy_out_string(json, buf, buf_len);
    });
}

extern "C" FASTBT_API int32_t fd_bt_get_torrent_file(int32_t torrent_id, char* buf,
                                                     int32_t buf_len) {
    return api_guard([=]() -> int32_t {
        if (buf_len < 0) {
            return fail(FD_BT_ERR_INVALID_ARG, "fd_bt_get_torrent_file: buf_len 不能为负数");
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_get_torrent_file");
        if (code != FD_BT_OK) return code;
        code = check_torrent_id_locked("fd_bt_get_torrent_file", torrent_id);
        if (code != FD_BT_OK) return code;
        fastbt::TorrentStatus status;
        std::string status_error;
        if (!g_engine->get_status(torrent_id, &status, &status_error)) {
            return engine_error("fd_bt_get_torrent_file", status_error, FD_BT_ERR_NOT_FOUND);
        }
        std::string bytes;
        if (!g_engine->torrent_file_bytes(torrent_id, &bytes)) {
            if (status.is_magnet) {
                return fail(FD_BT_ERR_UNSUPPORTED,
                            "fd_bt_get_torrent_file: 磁力任务没有原始 .torrent 文件");
            }
            return fail(FD_BT_ERR_IO, "fd_bt_get_torrent_file: 任务的 .torrent 数据不可用");
        }
        return copy_out_string(bytes, buf, buf_len);
    });
}

extern "C" FASTBT_API int32_t fd_bt_count(void) {
    return api_guard([]() -> int32_t {
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_count");
        if (code != FD_BT_OK) return code;
        return static_cast<int32_t>(g_torrent_ids.size());
    });
}

// ============================ 全局设置 ============================
extern "C" FASTBT_API int32_t fd_bt_set_limits(int64_t download_bytes_per_sec,
                                               int64_t upload_bytes_per_sec) {
    return api_guard([=]() -> int32_t {
        std::lock_guard<std::mutex> lock(g_mutex);
        int32_t code = require_engine_locked("fd_bt_set_limits");
        if (code != FD_BT_OK) return code;
        const int64_t down_limit = download_bytes_per_sec > 0 ? download_bytes_per_sec : 0;
        const int64_t up_limit = upload_bytes_per_sec > 0 ? upload_bytes_per_sec : 0;
        std::string error;
        if (!g_engine->set_limits(down_limit, up_limit, &error)) {
            return engine_error("fd_bt_set_limits", error, FD_BT_ERR_INTERNAL);
        }
        return FD_BT_OK;
    });
}

extern "C" FASTBT_API int32_t fd_bt_get_last_error(char* buf, int32_t buf_len) {
    return api_guard([=]() -> int32_t {
        const std::string message = t_last_error;  // 拷贝：写缓冲区期间不会被覆盖
        return copy_out_string(message, buf, buf_len);
    });
}
