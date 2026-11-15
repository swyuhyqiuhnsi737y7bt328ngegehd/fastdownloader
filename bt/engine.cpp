// fastbt — 引擎实现：单 worker 线程 select() 循环 + 任务状态机 + 分片调度。
// 设计要点：
//  - 所有 socket 归 worker 线程所有；API 线程只改状态/标志并唤醒 worker。
//  - tracker（HTTP/UDP）与 DHT 查询在独立线程阻塞执行，结果回投 worker。
//  - 只有校验通过的 piece 才计入 done_bytes/piece_done，并才会写盘。
#include "bt_engine.h"

#include "bt_dht.h"
#include "bt_peer.h"
#include "bt_sha1.h"
#include "bt_storage.h"
#include "bt_torrent_meta.h"
#include "bt_tracker.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fastbt {
namespace {

// 与 fastbt_api.h 的 fd_bt_state 数值一致（bt_engine.h 用 int）。
constexpr int kStateIdle = 0;
constexpr int kStateMetadata = 1;
constexpr int kStateChecking = 2;
constexpr int kStateDownloading = 3;
constexpr int kStatePaused = 4;
constexpr int kStateCompleted = 5;
constexpr int kStateError = 6;
constexpr int kStateStopped = 7;

// 与 fastbt_api.h 错误码一致（只用到几个）。
constexpr int32_t kErrIo = -4;
constexpr int32_t kErrParse = -5;
constexpr int32_t kErrInternal = -7;

constexpr int kMaxPeerPipeline = 64;          // 每 peer 未完成块上限：高 RTT/WAN 下深管道才能跑满带宽
constexpr int kMaxActivePieces = 40;          // 同时下载分片数上限（按连接数/内存预算动态收缩）
constexpr int kMaxTotalOutstanding = 2048;    // 全局在途块上限（约 32MB），避免几十个 peer 时内存/请求队列失控
constexpr int kMaxEndgameBlocks = 256;        // 尾盘模式触发阈值：剩余未完成块数不高于此值时重复请求
constexpr size_t kPeerHandshakeLen = 68;      // BT 握手固定长度
constexpr size_t kMaxIncomingPending = 128;   // 同时在等待握手的入站连接上限
constexpr size_t kMaxUploadPendingPerPeer = 256;  // 每 peer 排队待上传的块请求上限
constexpr int64_t kMaxCachePieceBytes = 64LL * 1024 * 1024;  // 上传读缓存单片上限
constexpr int64_t kPieceMemoryBudget = 64LL * 1024 * 1024;
constexpr int64_t kRequestTimeoutMs = 15000;  // 块请求超时
constexpr int64_t kMaxPeerBackoffMs = 300000;
constexpr int64_t kTrackerRetryBaseMs = 5000;
constexpr int64_t kTrackerHttpTimeoutMs = 8000;
constexpr int64_t kDhtQueryTimeoutMs = 4000;
constexpr int64_t kDhtQueryIntervalMs = 30000;
constexpr int64_t kSaveIntervalMs = 10000;
constexpr int64_t kMaxMetadataSize = 16LL * 1024 * 1024;
constexpr int64_t kMaxTorrentCacheBody = 64LL * 1024 * 1024;
constexpr int kMaxEffectiveConnections = 56;  // Winsock fd_set 默认 64 上限
constexpr int kMaxTrackerList = 64;
constexpr size_t kMaxKnownPeers = 4096;

// ---------- 小工具 ----------
std::string lower_copy(const std::string& s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool starts_with_ci(const std::string& s, const char* prefix) {
    size_t n = std::strlen(prefix);
    if (s.size() < n) return false;
    return lower_copy(s.substr(0, n)) == lower_copy(std::string(prefix));
}

uint32_t random_u32_engine() {
    static std::mutex mu;
    static std::mt19937_64 rng(static_cast<uint64_t>(now_ms()) ^
                               (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                               GetTickCount64());
    std::lock_guard<std::mutex> lock(mu);
    return static_cast<uint32_t>(rng());
}

std::string random_hex(size_t bytes) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(bytes * 2);
    for (size_t i = 0; i < bytes; ++i) {
        uint32_t v = random_u32_engine();
        out.push_back(kHex[(v >> 8) & 0x0F]);
        out.push_back(kHex[v & 0x0F]);
    }
    return out;
}

std::string path_join(const std::string& base, const std::string& name) {
    if (base.empty()) return name;
    char last = base.back();
    if (last == '\\' || last == '/') return base + name;
    return base + "\\" + name;
}

std::wstring path_join_w(const std::wstring& base, const wchar_t* name) {
    if (base.empty()) return std::wstring(name);
    wchar_t last = base.back();
    if (last == L'\\' || last == L'/') return base + name;
    return base + L"\\" + name;
}

bool ensure_dir(const std::wstring& path) {
    if (path.empty()) return false;
    std::wstring norm = path;
    for (wchar_t& c : norm) {
        if (c == L'/') c = L'\\';
    }
    std::wstring cur;
    size_t i = 0;
    if (norm.size() >= 2 && norm[1] == L':') {
        cur = norm.substr(0, 2);
        i = 2;
        if (i < norm.size() && norm[i] == L'\\') {
            cur.push_back(L'\\');
            ++i;
        }
    }
    while (i <= norm.size()) {
        size_t next = norm.find(L'\\', i);
        std::wstring part = (next == std::wstring::npos) ? norm.substr(i) : norm.substr(i, next - i);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != L'\\') cur.push_back(L'\\');
            cur += part;
            if (!CreateDirectoryW(cur.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
                return false;
            }
        }
        if (next == std::wstring::npos) break;
        i = next + 1;
    }
    return true;
}

bool read_entire_file(const std::wstring& path, std::string* out) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (f == nullptr) return false;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long size = ftell(f);
    if (size < 0 || static_cast<int64_t>(size) > kMaxTorrentCacheBody) {
        fclose(f);
        return false;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    out->resize(static_cast<size_t>(size));
    size_t read = size > 0 ? fread(&(*out)[0], 1, static_cast<size_t>(size), f) : 0;
    fclose(f);
    out->resize(read);
    return read == static_cast<size_t>(size);
}

bool write_entire_file(const std::wstring& path, const std::string& data) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (f == nullptr) return false;
    size_t written = data.empty() ? 0 : fwrite(data.data(), 1, data.size(), f);
    bool ok = (written == data.size());
    ok = (fclose(f) == 0) && ok;
    return ok;
}

bool remove_file_if_exists(const std::wstring& path) {
    if (DeleteFileW(path.c_str())) return true;
    return GetLastError() == ERROR_FILE_NOT_FOUND;
}

// ---------- JSON（只用于自写的续传状态，扁平对象） ----------
std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    static const char* kHex = "0123456789abcdef";
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[c >> 4]);
                    out.push_back(kHex[c & 0x0F]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool json_skip_ws(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    return i < s.size();
}

bool json_parse_string(const std::string& s, size_t& i, std::string* out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out->clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c != '\\') {
            out->push_back(c);
            continue;
        }
        if (i >= s.size()) return false;
        char esc = s[i++];
        switch (esc) {
            case '"': out->push_back('"'); break;
            case '\\': out->push_back('\\'); break;
            case '/': out->push_back('/'); break;
            case 'n': out->push_back('\n'); break;
            case 'r': out->push_back('\r'); break;
            case 't': out->push_back('\t'); break;
            case 'u': {
                if (i + 4 > s.size()) return false;
                int v = 0;
                for (int k = 0; k < 4; ++k) {
                    int d = hex_digit(s[i + static_cast<size_t>(k)]);
                    if (d < 0) return false;
                    v = v * 16 + d;
                }
                i += 4;
                if (v < 0x80) {
                    out->push_back(static_cast<char>(v));
                } else if (v < 0x800) {
                    out->push_back(static_cast<char>(0xC0 | (v >> 6)));
                    out->push_back(static_cast<char>(0x80 | (v & 0x3F)));
                } else {
                    out->push_back(static_cast<char>(0xE0 | (v >> 12)));
                    out->push_back(static_cast<char>(0x80 | ((v >> 6) & 0x3F)));
                    out->push_back(static_cast<char>(0x80 | (v & 0x3F)));
                }
                break;
            }
            default: return false;
        }
    }
    return false;
}

// 找到 "key": 后 value 的起始位置。
bool json_find_value(const std::string& s, const std::string& key, size_t* out) {
    std::string needle = "\"" + key + "\"";
    size_t pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos) {
        size_t i = pos + needle.size();
        if (!json_skip_ws(s, i)) return false;
        if (s[i] == ':') {
            ++i;
            if (!json_skip_ws(s, i)) return false;
            *out = i;
            return true;
        }
        pos += needle.size();
    }
    return false;
}

bool json_get_string(const std::string& s, const std::string& key, std::string* out) {
    size_t i = 0;
    if (!json_find_value(s, key, &i)) return false;
    return json_parse_string(s, i, out);
}

bool json_get_int(const std::string& s, const std::string& key, int64_t* out) {
    size_t i = 0;
    if (!json_find_value(s, key, &i)) return false;
    bool neg = false;
    if (i < s.size() && s[i] == '-') {
        neg = true;
        ++i;
    }
    if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
    int64_t v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        if (v > (INT64_MAX - 9) / 10) return false;
        v = v * 10 + (s[i] - '0');
        ++i;
    }
    *out = neg ? -v : v;
    return true;
}

bool json_get_bool(const std::string& s, const std::string& key, bool* out) {
    size_t i = 0;
    if (!json_find_value(s, key, &i)) return false;
    if (s.compare(i, 4, "true") == 0) {
        *out = true;
        return true;
    }
    if (s.compare(i, 5, "false") == 0) {
        *out = false;
        return true;
    }
    return false;
}

// ---------- 位图 <-> hex ----------
std::string bits_to_hex(const std::vector<bool>& bits, int count) {
    size_t bytes = (static_cast<size_t>(count) + 7) / 8;
    std::string raw(bytes, '\0');
    for (int i = 0; i < count; ++i) {
        if (bits[static_cast<size_t>(i)]) {
            raw[static_cast<size_t>(i / 8)] = static_cast<char>(
                static_cast<uint8_t>(raw[static_cast<size_t>(i / 8)]) | (0x80 >> (i % 8)));
        }
    }
    return hex_encode(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
}

bool bits_from_hex(const std::string& hex, int count, std::vector<bool>* bits) {
    if (count < 0) return false;
    size_t bytes = (static_cast<size_t>(count) + 7) / 8;
    if (hex.size() != bytes * 2) return false;
    std::string raw(bytes, '\0');
    if (bytes > 0 &&
        !hex_decode(hex, reinterpret_cast<uint8_t*>(&raw[0]), bytes)) {
        return false;
    }
    bits->assign(static_cast<size_t>(count), false);
    for (int i = 0; i < count; ++i) {
        uint8_t byte = static_cast<uint8_t>(raw[static_cast<size_t>(i / 8)]);
        if ((byte & (0x80 >> (i % 8))) != 0) (*bits)[static_cast<size_t>(i)] = true;
    }
    return true;
}

std::string peer_addr_string(const PeerAddr& p) {
    uint32_t ip = p.ip;  // 网络字节序
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&ip);
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u:%u", b[0], b[1], b[2], b[3],
                  static_cast<unsigned>(p.port));
    return std::string(buffer);
}

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%' && i + 2 < s.size()) {
            int hi = hex_digit(s[i + 1]);
            int lo = hex_digit(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
            } else {
                out.push_back(c);
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

int base32_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a';
    if (c >= '2' && c <= '7') return c - '2' + 26;
    return -1;
}

bool base32_decode_20(const std::string& in, uint8_t out[20]) {
    if (in.size() != 32) return false;
    uint32_t acc = 0;
    int bits = 0;
    size_t written = 0;
    for (char c : in) {
        int v = base32_value(c);
        if (v < 0) return false;
        acc = (acc << 5) | static_cast<uint32_t>(v);
        bits += 5;
        while (bits >= 8) {
            if (written >= 20) return false;
            out[written++] = static_cast<uint8_t>((acc >> (bits - 8)) & 0xFF);
            bits -= 8;
        }
    }
    return written == 20;
}

struct MagnetInfo {
    bool ok = false;
    std::string err;
    Sha1Digest hash{};
    std::string name;
    std::vector<std::string> trackers;
    int64_t size_hint = 0;
};

MagnetInfo parse_magnet_uri(const std::string& uri) {
    MagnetInfo info;
    if (!starts_with_ci(uri, "magnet:?")) {
        info.err = "not a magnet uri";
        return info;
    }
    bool have_hash = false;
    std::string query = uri.substr(8);
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        std::string part =
            (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        if (!part.empty()) {
            size_t eq = part.find('=');
            std::string key = lower_copy(url_decode(part.substr(0, eq)));
            std::string value = (eq == std::string::npos) ? std::string() : url_decode(part.substr(eq + 1));
            if (key == "xt" || key == "dn" || key == "tr" || key == "xl") {
                if (key == "xt") {
                    if (starts_with_ci(value, "urn:btih:")) {
                        std::string hash_str = value.substr(9);
                        if (hash_str.size() == 40) {
                            have_hash = hex_decode(hash_str, info.hash.data(), 20);
                        } else if (hash_str.size() == 32) {
                            have_hash = base32_decode_20(hash_str, info.hash.data());
                        }
                    }
                } else if (key == "dn") {
                    info.name = value;
                } else if (key == "tr") {
                    if (info.trackers.size() < static_cast<size_t>(kMaxTrackerList)) {
                        info.trackers.push_back(value);
                    }
                } else {
                    info.size_hint = _strtoi64(value.c_str(), nullptr, 10);
                    if (info.size_hint < 0) info.size_hint = 0;
                }
            }
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    if (!have_hash) {
        info.err = "magnet uri missing valid btih infohash";
        return info;
    }
    info.ok = true;
    return info;
}

bool is_http_tracker_url(const std::string& url) {
    return starts_with_ci(url, "http://") || starts_with_ci(url, "https://");
}

bool is_supported_tracker_url(const std::string& url) {
    return is_http_tracker_url(url) || tracker_url_is_udp(url);
}

// ---------- 内部数据结构 ----------
struct RemoveJob {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::string err;
};

struct TrackerJob {
    int torrent_id = 0;
    int tracker_index = 0;
    int event = kTrackerEventNone;
    AnnounceRequest req;
    AnnounceResponse result;
    std::atomic<bool> done{false};
    std::atomic<bool> cancel{false};
    std::thread thread;
};

struct TrackerEntry {
    std::string url;
    bool udp = false;
    bool ok = false;
    bool announcing = false;
    bool started_sent = false;
    int fails = 0;
    int32_t interval = 1800;
    int32_t min_interval = 0;
    int32_t seeds = 0;
    int32_t leechers = 0;
    int next_event = kTrackerEventNone;
    int64_t next_announce_ms = 0;
    std::string last_error;
};

struct MetadataFetch {
    bool active = false;
    int64_t size = 0;          // 0 = 未知（BEP9 ext 握手未带 metadata_size）
    int piece_count = 0;
    std::vector<bool> have;
    std::vector<std::string> pieces;
    int have_count = 0;
    int fails = 0;
    int64_t retry_after_ms = 0;
    std::map<int, int> in_flight;  // metadata piece -> peer uid
    std::vector<int> contributors;
};

struct PieceDownload {
    int index = 0;
    int64_t size = 0;
    int blocks_total = 0;
    int blocks_done = 0;
    int fail_count = 0;
    int cursor = 0;  // 下次找空闲块从这里开始，避免每次请求都从头扫描（大分片/多 peer 时省 CPU）
    std::vector<uint8_t> buf;
    std::vector<int> assigned;  // -1 未分配 / -2 已完成 / >=0 peer uid
    std::vector<int> contributors;
};

struct UploadRequest {
    int index = 0;
    int32_t offset = 0;
    int32_t length = 0;
};

// 做种监听端口上的入站连接：先异步读齐 68 字节握手，再按 infohash 挂到对应任务。
struct IncomingConn {
    SOCKET sock = INVALID_SOCKET;
    std::string buf;
    int64_t created_ms = 0;
};

struct PeerSlot {
    struct Outstanding {
        int index = 0;
        int32_t offset = 0;
        int32_t length = 0;
        int64_t sent_ms = 0;
    };
    std::unique_ptr<Peer> peer;
    int uid = 0;
    bool interested_sent = false;
    bool drop = false;
    std::vector<Outstanding> outstanding;
    std::set<PeerAddr> pex_sent;          // 已推给该 peer 的 added 列表，避免重复推送
    std::set<PeerAddr> pex_dropped_sent;  // 已推给该 peer 的 dropped 列表
    int64_t next_pex_ms = 0;
    // ---- 做种上传状态 ----
    bool inbound = false;         // 入站连接（对端主动连我们）
    bool bitfield_sent = false;   // 是否已向该 peer 发送我们的位图
    bool upload_unchoked = false; // 是否已 unchoke 它（允许它向我们要块）
    std::vector<UploadRequest> upload_pending;
};

struct Torrent {
    int id = 0;
    bool is_magnet = false;
    bool started = false;
    int state = kStateIdle;
    int32_t error_code = 0;
    std::string error_msg;
    Sha1Digest hash{};
    std::string hash_hex;
    std::string save_dir;
    std::string torrent_bytes;
    std::string magnet_name;
    int64_t size_hint = 0;
    std::unique_ptr<TorrentMeta> meta;
    std::unique_ptr<Storage> storage;
    std::vector<bool> have;
    int have_count = 0;
    int64_t done_bytes = 0;
    int64_t total_bytes = 0;
    std::vector<TrackerEntry> trackers;
    MetadataFetch metadata;
    std::vector<std::unique_ptr<PeerSlot>> peers;
    std::map<PeerAddr, int64_t> known_peers;
    std::map<PeerAddr, int> peer_fails;
    std::vector<PieceDownload> active_pieces;
    bool endgame = false;  // 尾盘：剩余分片全部在下载中，允许同一块向多个 peer 重复请求
    std::vector<int> pending_drops;
    std::vector<PeerAddr> pex_dropped;  // 最近失效、待通过 PEX 广播的 peer（有界）
    int64_t downloaded_bytes = 0;
    int64_t down_speed = 0;
    int64_t speed_mark_bytes = 0;
    int64_t speed_mark_ms = 0;
    bool speed_init = false;
    // ---- 上传/做种统计与单片读缓存 ----
    int64_t uploaded_bytes = 0;
    int64_t up_speed = 0;
    int64_t up_mark_bytes = 0;
    int64_t up_mark_ms = 0;
    bool up_speed_init = false;
    int upload_cache_index = -1;
    std::string upload_cache_data;
    bool checked = true;
    std::vector<int> check_claims;
    size_t check_pos = 0;
    bool dirty = false;
    int64_t last_save_ms = 0;
    int64_t next_dht_query_ms = 0;
    int64_t created_ms = 0;
    int64_t completed_ms = 0;
    bool remove_pending = false;
    bool delete_files_on_remove = false;
    std::shared_ptr<RemoveJob> remove_job;
};

struct ResumeData {
    bool valid = false;
    std::string save_dir;
    int64_t downloaded = 0;
    bool is_magnet = false;
    std::string name;
    std::vector<bool> pieces;
};

struct DhtQueryItem {
    int torrent_id = 0;
    Sha1Digest info_hash{};
};

}  // namespace

struct BtEngine::Impl {
    // ---- 配置/生命周期 ----
    EngineConfig cfg;
    std::mutex mu;
    std::atomic<bool> running{false};
    std::atomic<bool> stop{false};
    std::thread worker;
    std::wstring bt_dir;
    bool wsa_started = false;
    SOCKET wake_recv = INVALID_SOCKET;
    SOCKET wake_send = INVALID_SOCKET;
    std::string peer_id;
    // peer 连接代理（SOCKS5/HTTP CONNECT）；tracker_proxy 只对 http(s) 代理保留给 WinHTTP。
    ProxyConfig peer_proxy;
    std::string tracker_proxy;
    int next_id = 1;
    int next_peer_uid = 1;
    std::map<int, std::shared_ptr<Torrent>> torrents;

    // ---- 做种监听 ----
    SOCKET listen_sock = INVALID_SOCKET;
    uint16_t listen_port = 0;
    std::vector<std::shared_ptr<IncomingConn>> incoming;

    // ---- 限速 ----
    double tokens = 0.0;
    int64_t token_ms = 0;
    double up_tokens = 0.0;
    int64_t up_token_ms = 0;

    // ---- DHT ----
    std::unique_ptr<DhtNode> dht_node;
    bool dht_started = false;
    bool dht_start_failed = false;
    std::thread dht_thread;
    std::mutex dht_mu;
    std::condition_variable dht_cv;
    std::deque<DhtQueryItem> dht_queue;
    bool dht_quit = false;

    // ---- tracker 异步任务 ----
    std::vector<std::shared_ptr<TrackerJob>> tracker_jobs;

    // ---- 生命周期 ----
    bool start(const EngineConfig& config, std::string* err);
    void shutdown();
    ~Impl();
    void wake();

    // ---- 任务 API ----
    int add_torrent_file(const std::string& torrent_path_utf8,
                         const std::string& save_dir_utf8, bool start_paused, std::string* err);
    int add_magnet(const std::string& magnet_utf8, const std::string& save_dir_utf8,
                   bool start_paused, std::string* err);
    bool start_torrent(int id, std::string* err);
    bool pause_torrent(int id, std::string* err);
    bool stop_torrent(int id, std::string* err);
    bool remove_torrent(int id, bool delete_files, std::string* err);
    bool get_status(int id, TorrentStatus* out, std::string* err);
    std::string info_json(int id);
    bool torrent_file_bytes(int id, std::string* out);
    bool set_limits(int64_t download_bytes_per_sec, int64_t upload_bytes_per_sec,
                    std::string* err);

    // ---- 内部：worker ----
    void worker_main();
    void reap_tracker_jobs(int64_t now);
    void handle_removes(int64_t now);
    void handle_peers(Torrent& t, int64_t now);
    void handle_peer_event(Torrent& t, PeerSlot& slot, const PeerEvent& ev, int64_t now);
    void enforce_idle_state(Torrent& t);
    void tick_trackers(Torrent& t, int64_t now);
    void maybe_connect(Torrent& t, int64_t now, int* budget);
    void maybe_send_pex(Torrent& t, PeerSlot& slot, int64_t now);
    void maybe_dht_query(Torrent& t, int64_t now);
    void schedule_download(Torrent& t, int64_t now);
    void schedule_metadata(Torrent& t, int64_t now);
    void run_checking(Torrent& t, int64_t now);
    void update_speed(Torrent& t, int64_t now);
    void maybe_save(Torrent& t, int64_t now);
    void refill_tokens(int64_t now);
    int compute_connect_budget() const;

    // ---- 内部：peer/分片 ----
    void add_known_peer(Torrent& t, const PeerAddr& addr);
    bool has_peer_connection(const Torrent& t, const PeerAddr& addr);
    void remove_peer(Torrent& t, size_t index, int64_t now);
    void expire_slot_requests(Torrent& t, PeerSlot& slot, int64_t now);
    void release_assignment(Torrent& t, int piece, int32_t offset, int uid);
    void cancel_block_requests(Torrent& t, int piece, int32_t offset, int except_uid);
    void cancel_piece_requests(Torrent& t, int piece);
    int pick_next_piece(const Torrent& t);
    PieceDownload make_piece_download(const Torrent& t, int index);
    void handle_piece_block(Torrent& t, PeerSlot& slot, const PeerEvent& ev, int64_t now);
    void finish_piece(Torrent& t, int index, int64_t now);
    void init_metadata_fetch(Torrent& t, int64_t size);
    void handle_meta_piece(Torrent& t, PeerSlot& slot, const PeerEvent& ev, int64_t now);
    void finalize_metadata(Torrent& t, int64_t now);
    void on_metadata_complete(Torrent& t, const std::string& info_raw,
                              const std::string& torrent_bytes, int64_t now);
    void set_error(Torrent& t, int32_t code, const std::string& msg);
    void close_all_peers(Torrent& t);
    void clear_active_pieces(Torrent& t);
    int count_connections() const;
    // ---- 做种上传 ----
    void accept_incoming(int64_t now);
    void process_incoming(int64_t now);
    std::shared_ptr<Torrent> find_torrent_by_hash(const Sha1Digest& hash) const;
    void maybe_serve_uploads(Torrent& t, int64_t now);
    bool read_piece_cached(Torrent& t, int index, const uint8_t** data, int64_t* size,
                           std::string* err);
    void refill_upload_tokens(int64_t now);

    // ---- 内部：tracker ----
    void add_tracker(Torrent& t, const std::string& url);
    void spawn_tracker_job(Torrent& t, size_t tracker_index, int event, int64_t now);
    void apply_tracker_result(TrackerJob& job, int64_t now);
    AnnounceRequest make_announce_request(const Torrent& t, const TrackerEntry& tracker,
                                          int event) const;

    // ---- 内部：DHT ----
    void ensure_dht_locked();
    void dht_thread_main();

    // ---- 内部：持久化 ----
    std::wstring torrent_cache_path(const std::string& hash_hex) const;
    std::wstring resume_path(const std::string& hash_hex) const;
    bool persistent() const { return !cfg.data_dir.empty(); }
    void save_cached_torrent(const std::string& hash_hex, const std::string& bytes);
    bool load_cached_torrent(const std::string& hash_hex, std::string* bytes) const;
    void save_resume(Torrent& t, int64_t now);
    bool load_resume(const Torrent& t, ResumeData* out) const;
    void delete_resume_files(const std::string& hash_hex, bool delete_cache);

    // ---- 内部：构造任务 ----
    std::shared_ptr<Torrent> build_torrent(const TorrentMeta& meta,
                                           const std::string& torrent_bytes,
                                           const std::string& save_dir, bool is_magnet,
                                           bool start_paused, std::string* err);
    int insert_torrent(std::shared_ptr<Torrent> t);
    void init_state_after_add(Torrent& t, bool start_paused, bool verify_on_add);
    std::string display_name(const Torrent& t) const;
    static const char* state_name(int state);
};

// ==== PART2 ====
namespace {

bool create_wake_pair(SOCKET* recv_sock, SOCKET* send_sock) {
    SOCKET r = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (r == INVALID_SOCKET) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(r, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(r);
        return false;
    }
    int len = static_cast<int>(sizeof(addr));
    if (getsockname(r, reinterpret_cast<sockaddr*>(&addr), &len) == SOCKET_ERROR) {
        closesocket(r);
        return false;
    }
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        closesocket(r);
        return false;
    }
    if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(r);
        closesocket(s);
        return false;
    }
    u_long nonblock = 1;
    ioctlsocket(r, FIONBIO, &nonblock);
    ioctlsocket(s, FIONBIO, &nonblock);
    *recv_sock = r;
    *send_sock = s;
    return true;
}

}  // namespace

bool parse_proxy_url(const std::string& raw, ProxyConfig* out, std::string* tracker_proxy) {
    if (out == nullptr || tracker_proxy == nullptr) return false;
    out->type = ProxyType::kNone;
    out->addr = PeerAddr{};
    tracker_proxy->clear();
    std::string url = raw;
    size_t begin = url.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return false;
    size_t end = url.find_last_not_of(" \t\r\n");
    url = url.substr(begin, end - begin + 1);
    size_t sep = url.find("://");
    if (sep == std::string::npos) return false;
    std::string scheme = url.substr(0, sep);
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string rest = url.substr(sep + 3);
    size_t at = rest.rfind('@');
    if (at != std::string::npos) rest = rest.substr(at + 1);  // 忽略 user:pass@（暂不支持认证）
    size_t colon = rest.rfind(':');
    if (colon == std::string::npos) return false;
    std::string host = rest.substr(0, colon);
    std::string port_text = rest.substr(colon + 1);
    if (host.empty() || port_text.empty()) return false;
    int port = std::atoi(port_text.c_str());
    if (port <= 0 || port > 65535) return false;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* resolved = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &resolved) != 0 || resolved == nullptr) {
        return false;
    }
    uint32_t ip = reinterpret_cast<sockaddr_in*>(resolved->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(resolved);
    out->addr.ip = ip;
    out->addr.port = static_cast<uint16_t>(port);
    if (scheme == "socks5" || scheme == "socks5h") {
        out->type = ProxyType::kSocks5;
        tracker_proxy->clear();  // WinHTTP 不支持 SOCKS，tracker 走直连
    } else if (scheme == "http" || scheme == "https") {
        out->type = ProxyType::kHttpConnect;
        *tracker_proxy = raw;  // 保留给 tracker 的 WinHTTP 代理
    } else {
        return false;
    }
    return true;
}

BtEngine::Impl::~Impl() { shutdown(); }

void BtEngine::Impl::wake() {
    if (wake_send != INVALID_SOCKET) {
        char c = 1;
        ::send(wake_send, &c, 1, 0);
    }
}

bool BtEngine::Impl::start(const EngineConfig& config, std::string* err) {
    std::lock_guard<std::mutex> lock(mu);
    if (running.load()) {
        if (err != nullptr) *err = "engine already started";
        return false;
    }
    cfg = config;
    if (cfg.connection_limit <= 0) cfg.connection_limit = 50;
    if (cfg.connection_limit > kMaxEffectiveConnections) cfg.connection_limit = kMaxEffectiveConnections;
    if (cfg.download_limit < 0) cfg.download_limit = 0;
    if (cfg.upload_limit < 0) cfg.upload_limit = 0;
    peer_proxy = ProxyConfig{};
    tracker_proxy.clear();
    if (!cfg.proxy.empty()) {
        ProxyConfig parsed;
        std::string tracker;
        if (parse_proxy_url(cfg.proxy, &parsed, &tracker)) {
            peer_proxy = parsed;
            tracker_proxy = std::move(tracker);
        }
    }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (err != nullptr) *err = "WSAStartup failed";
        return false;
    }
    wsa_started = true;
    bt_dir.clear();
    if (!cfg.data_dir.empty()) {
        bt_dir = wide_from_utf8(path_join(cfg.data_dir, "bt"));
        if (!ensure_dir(bt_dir)) {
            bt_dir.clear();
            WSACleanup();
            wsa_started = false;
            if (err != nullptr) *err = "cannot create data directory: " + cfg.data_dir;
            return false;
        }
    }
    peer_id = "-FD0100-" + random_hex(6);  // 8 + 12 = 20 字节
    if (!create_wake_pair(&wake_recv, &wake_send)) {
        if (wake_recv != INVALID_SOCKET) closesocket(wake_recv);
        if (wake_send != INVALID_SOCKET) closesocket(wake_send);
        wake_recv = wake_send = INVALID_SOCKET;
        WSACleanup();
        wsa_started = false;
        if (err != nullptr) *err = "cannot create wake socket";
        return false;
    }
    // 做种需要监听入站连接；下载模式（默认）不监听端口。
    if (!cfg.enable_upload) {
        cfg.listen_port = 0;
    } else {
        SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        bool ok = ls != INVALID_SOCKET;
        if (ok) {
            int reuse = 1;
            setsockopt(ls, SOL_SOCKET, SO_REUSEADDR,
                       reinterpret_cast<const char*>(&reuse), static_cast<int>(sizeof(reuse)));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port = htons(cfg.listen_port > 0 ? static_cast<uint16_t>(cfg.listen_port)
                                                      : static_cast<uint16_t>(0));
            ok = bind(ls, reinterpret_cast<const sockaddr*>(&addr), static_cast<int>(sizeof(addr))) == 0 &&
                 listen(ls, 16) == 0;
            if (ok) {
                int len = static_cast<int>(sizeof(addr));
                if (getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
                    listen_port = ntohs(addr.sin_port);
                    cfg.listen_port = static_cast<int>(listen_port);
                } else {
                    ok = false;
                }
            }
        }
        if (!ok) {
            if (ls != INVALID_SOCKET) closesocket(ls);
            if (wake_recv != INVALID_SOCKET) closesocket(wake_recv);
            if (wake_send != INVALID_SOCKET) closesocket(wake_send);
            wake_recv = wake_send = INVALID_SOCKET;
            WSACleanup();
            wsa_started = false;
            if (err != nullptr) *err = "cannot bind listen port for upload/seeding";
            return false;
        }
        u_long nonblock = 1;
        ioctlsocket(ls, FIONBIO, &nonblock);
        listen_sock = ls;
    }
    torrents.clear();
    tracker_jobs.clear();
    dht_node.reset();
    dht_started = false;
    dht_start_failed = false;
    dht_quit = false;
    dht_queue.clear();
    tokens = 0.0;
    token_ms = 0;
    next_id = 1;
    next_peer_uid = 1;
    stop.store(false);
    running.store(true);
    worker = std::thread([this]() { worker_main(); });
    return true;
}

void BtEngine::Impl::shutdown() {
    stop.store(true);
    wake();
    if (worker.joinable()) worker.join();
    {
        std::lock_guard<std::mutex> lock(dht_mu);
        dht_quit = true;
    }
    dht_cv.notify_all();
    if (dht_node) dht_node->stop();
    if (dht_thread.joinable()) dht_thread.join();
    dht_node.reset();
    dht_started = false;
    dht_quit = false;
    for (auto& job : tracker_jobs) {
        job->cancel.store(true);
    }
    for (auto& job : tracker_jobs) {
        if (job->thread.joinable()) job->thread.join();
    }
    tracker_jobs.clear();
    {
        std::lock_guard<std::mutex> lock(mu);
        torrents.clear();
        tokens = 0.0;
        token_ms = 0;
        up_tokens = 0.0;
        up_token_ms = 0;
    }
    if (listen_sock != INVALID_SOCKET) {
        closesocket(listen_sock);
        listen_sock = INVALID_SOCKET;
    }
    for (auto& inc : incoming) {
        if (inc && inc->sock != INVALID_SOCKET) closesocket(inc->sock);
    }
    incoming.clear();
    listen_port = 0;
    if (wake_recv != INVALID_SOCKET) {
        closesocket(wake_recv);
        wake_recv = INVALID_SOCKET;
    }
    if (wake_send != INVALID_SOCKET) {
        closesocket(wake_send);
        wake_send = INVALID_SOCKET;
    }
    if (wsa_started) {
        WSACleanup();
        wsa_started = false;
    }
    running.store(false);
}

// ---------------- 任务构造 ----------------

void BtEngine::Impl::add_tracker(Torrent& t, const std::string& url_in) {
    std::string url;
    for (char c : url_in) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        url.push_back(c);
    }
    if (url.empty() || t.trackers.size() >= static_cast<size_t>(kMaxTrackerList)) return;
    if (!is_supported_tracker_url(url)) return;
    for (const TrackerEntry& tr : t.trackers) {
        if (tr.url == url) return;
    }
    TrackerEntry entry;
    entry.url = url;
    entry.udp = tracker_url_is_udp(url);
    t.trackers.push_back(std::move(entry));
}

std::shared_ptr<Torrent> BtEngine::Impl::build_torrent(const TorrentMeta& meta_in,
                                                       const std::string& torrent_bytes,
                                                       const std::string& save_dir_in,
                                                       bool is_magnet, bool start_paused,
                                                       std::string* err) {
    bool persist = false;
    bool verify = true;
    bool dht_allowed = true;
    {
        std::lock_guard<std::mutex> lock(mu);
        if (!running.load()) {
            if (err != nullptr) *err = "engine not started";
            return nullptr;
        }
        persist = persistent() && !bt_dir.empty();
        verify = cfg.verify_on_add;
        dht_allowed = cfg.dht_enabled;
    }
    auto t = std::make_shared<Torrent>();
    t->is_magnet = is_magnet;
    t->hash = meta_in.info_hash;
    t->hash_hex = hex_encode(meta_in.info_hash);
    t->torrent_bytes = torrent_bytes;
    t->created_ms = now_ms();
    t->meta = std::make_unique<TorrentMeta>(meta_in);
    t->total_bytes = meta_in.total_size;
    ResumeData resume;
    if (persist) load_resume(*t, &resume);
    std::string save_dir = save_dir_in;
    if (save_dir.empty() && resume.valid) save_dir = resume.save_dir;
    if (save_dir.empty()) {
        if (err != nullptr) *err = "save directory is required";
        return nullptr;
    }
    t->save_dir = save_dir;
    int piece_count = t->meta->piece_count();
    if (piece_count <= 0) {
        if (err != nullptr) *err = "torrent has no pieces";
        return nullptr;
    }
    t->have.assign(static_cast<size_t>(piece_count), false);
    t->storage = std::make_unique<Storage>();
    std::string serr;
    if (!t->storage->open(*t->meta, save_dir, &serr)) {
        if (err != nullptr) *err = "cannot open storage: " + serr;
        return nullptr;
    }
    if (persist) save_cached_torrent(t->hash_hex, torrent_bytes);
    std::vector<bool> claims;
    if (resume.valid && static_cast<int>(resume.pieces.size()) == piece_count) {
        claims = resume.pieces;
    } else if (verify) {
        std::vector<bool> scan;
        t->storage->scan_existing(&scan);
        claims = std::move(scan);
    }
    std::vector<int> claimed;
    if (static_cast<int>(claims.size()) == piece_count) {
        for (int i = 0; i < piece_count; ++i) {
            if (claims[static_cast<size_t>(i)]) claimed.push_back(i);
        }
    }
    if (verify && !claimed.empty()) {
        t->check_claims = claimed;
        t->checked = false;
    } else {
        t->checked = true;
        for (int index : claimed) {
            t->have[static_cast<size_t>(index)] = true;
            ++t->have_count;
            t->done_bytes += t->meta->piece_size(index);
        }
    }
    for (const std::string& url : t->meta->announce_urls) add_tracker(*t, url);
    if (t->trackers.empty() && !is_magnet) {
        if (err != nullptr) *err = "torrent has no usable tracker";
        return nullptr;
    }
    if (t->trackers.empty() && !dht_allowed) {
        if (err != nullptr) *err = "magnet has no trackers and DHT is disabled";
        return nullptr;
    }
    init_state_after_add(*t, start_paused, verify);
    t->dirty = true;
    return t;
}

void BtEngine::Impl::init_state_after_add(Torrent& t, bool start_paused, bool verify_on_add) {
    t.started = !start_paused;
    t.error_code = 0;
    t.error_msg.clear();
    t.known_peers.clear();
    t.peer_fails.clear();
    if (!t.checked && verify_on_add) {
        t.state = kStateChecking;
        return;
    }
    if (t.meta == nullptr) {
        t.state = t.started ? kStateMetadata : kStateIdle;
        return;
    }
    if (t.started) {
        t.state = kStateDownloading;
        for (TrackerEntry& tr : t.trackers) {
            tr.next_event = kTrackerEventStarted;
            tr.next_announce_ms = 0;
        }
    } else {
        t.state = kStateIdle;
    }
}

int BtEngine::Impl::insert_torrent(std::shared_ptr<Torrent> t) {
    std::lock_guard<std::mutex> lock(mu);
    if (!running.load()) return -1;
    int id = next_id++;
    t->id = id;
    if (t->is_magnet && t->meta == nullptr && cfg.dht_enabled) ensure_dht_locked();
    t->last_save_ms = 0;
    torrents[id] = std::move(t);
    wake();
    return id;
}

int BtEngine::Impl::add_torrent_file(const std::string& torrent_path_utf8,
                                     const std::string& save_dir_utf8, bool start_paused,
                                     std::string* err) {
    if (!running.load()) {
        if (err != nullptr) *err = "engine not started";
        return -1;
    }
    std::string bytes;
    if (!read_entire_file(wide_from_utf8(torrent_path_utf8), &bytes)) {
        if (err != nullptr) *err = "cannot read torrent file: " + torrent_path_utf8;
        return -1;
    }
    TorrentMeta meta;
    std::string perr;
    if (!parse_torrent_meta(bytes, meta, &perr)) {
        if (err != nullptr) *err = "invalid torrent file: " + perr;
        return -1;
    }
    auto t = build_torrent(meta, bytes, save_dir_utf8, false, start_paused, err);
    if (!t) return -1;
    return insert_torrent(std::move(t));
}

int BtEngine::Impl::add_magnet(const std::string& magnet_utf8, const std::string& save_dir_utf8,
                               bool start_paused, std::string* err) {
    if (!running.load()) {
        if (err != nullptr) *err = "engine not started";
        return -1;
    }
    MagnetInfo info = parse_magnet_uri(magnet_utf8);
    if (!info.ok) {
        if (err != nullptr) *err = info.err;
        return -1;
    }
    std::string hash_hex = hex_encode(info.hash);
    bool persist = false;
    bool dht_allowed = true;
    {
        std::lock_guard<std::mutex> lock(mu);
        persist = persistent() && !bt_dir.empty();
        dht_allowed = cfg.dht_enabled;
    }
    std::string cached;
    if (persist && load_cached_torrent(hash_hex, &cached)) {
        TorrentMeta meta;
        std::string perr;
        if (parse_torrent_meta(cached, meta, &perr) && meta.info_hash == info.hash) {
            auto t = build_torrent(meta, cached, save_dir_utf8, true, start_paused, err);
            if (!t) return -1;
            t->magnet_name = info.name;
            t->size_hint = info.size_hint;
            for (const std::string& url : info.trackers) add_tracker(*t, url);
            if (t->trackers.empty() && !dht_allowed) {
                if (err != nullptr) *err = "magnet has no trackers and DHT is disabled";
                return -1;
            }
            return insert_torrent(std::move(t));
        }
    }
    auto t = std::make_shared<Torrent>();
    t->is_magnet = true;
    t->hash = info.hash;
    t->hash_hex = hash_hex;
    t->magnet_name = info.name;
    t->size_hint = info.size_hint;
    t->created_ms = now_ms();
    t->save_dir = save_dir_utf8;
    if (t->save_dir.empty() && persist) {
        ResumeData rd;
        if (load_resume(*t, &rd) && rd.valid) t->save_dir = rd.save_dir;
    }
    if (t->save_dir.empty()) {
        if (err != nullptr) *err = "save directory is required";
        return -1;
    }
    for (const std::string& url : info.trackers) add_tracker(*t, url);
    if (t->trackers.empty() && !dht_allowed) {
        if (err != nullptr) *err = "magnet has no trackers and DHT is disabled";
        return -1;
    }
    t->started = !start_paused;
    t->checked = false;
    t->state = t->started ? kStateMetadata : kStateIdle;
    t->next_dht_query_ms = 0;
    t->dirty = true;
    return insert_torrent(std::move(t));
}

// ---------------- 任务控制 ----------------

bool BtEngine::Impl::start_torrent(int id, std::string* err) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = torrents.find(id);
    if (it == torrents.end()) {
        if (err != nullptr) *err = "torrent not found";
        return false;
    }
    Torrent& t = *it->second;
    if (t.state == kStateCompleted) return true;
    if (t.meta != nullptr && t.have_count >= t.meta->piece_count()) {
        t.started = true;
        t.state = kStateCompleted;
        return true;
    }
    if (t.state == kStateDownloading || t.state == kStateMetadata || t.state == kStateChecking) {
        t.started = true;
        return true;
    }
    if (t.trackers.empty() && !t.is_magnet) {
        t.state = kStateError;
        t.error_code = kErrParse;
        t.error_msg = "torrent has no usable tracker";
        if (err != nullptr) *err = t.error_msg;
        return false;
    }
    if (t.trackers.empty() && t.meta == nullptr && cfg.dht_enabled) ensure_dht_locked();
    if (t.trackers.empty() && t.meta == nullptr && !dht_started && !dht_node) {
        t.state = kStateError;
        t.error_code = kErrParse;
        t.error_msg = "magnet has no trackers and DHT is unavailable";
        if (err != nullptr) *err = t.error_msg;
        return false;
    }
    t.started = true;
    t.error_code = 0;
    t.error_msg.clear();
    if (t.meta == nullptr) {
        t.state = kStateMetadata;
        t.next_dht_query_ms = 0;
    } else if (!t.checked) {
        t.state = kStateChecking;
    } else {
        t.state = kStateDownloading;
    }
    for (TrackerEntry& tr : t.trackers) {
        tr.next_event = kTrackerEventStarted;
        tr.next_announce_ms = 0;
    }
    t.dirty = true;
    wake();
    return true;
}

bool BtEngine::Impl::pause_torrent(int id, std::string* err) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = torrents.find(id);
    if (it == torrents.end()) {
        if (err != nullptr) *err = "torrent not found";
        return false;
    }
    Torrent& t = *it->second;
    if (t.state == kStateCompleted) return true;
    t.started = false;
    t.state = kStatePaused;
    for (TrackerEntry& tr : t.trackers) {
        if (tr.started_sent) tr.next_event = kTrackerEventStopped;
    }
    t.dirty = true;
    wake();
    return true;
}

bool BtEngine::Impl::stop_torrent(int id, std::string* err) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = torrents.find(id);
    if (it == torrents.end()) {
        if (err != nullptr) *err = "torrent not found";
        return false;
    }
    Torrent& t = *it->second;
    if (t.state == kStateCompleted) {
        t.started = false;
        t.state = kStateStopped;
        return true;
    }
    t.started = false;
    t.state = kStateStopped;
    for (TrackerEntry& tr : t.trackers) {
        if (tr.started_sent) tr.next_event = kTrackerEventStopped;
    }
    t.dirty = true;
    wake();
    return true;
}

bool BtEngine::Impl::remove_torrent(int id, bool delete_files, std::string* err) {
    std::shared_ptr<RemoveJob> job;
    {
        std::lock_guard<std::mutex> lock(mu);
        auto it = torrents.find(id);
        if (it == torrents.end()) {
            if (err != nullptr) *err = "torrent not found";
            return false;
        }
        if (it->second->remove_pending) {
            if (err != nullptr) *err = "torrent removal already in progress";
            return false;
        }
        it->second->remove_pending = true;
        it->second->delete_files_on_remove = delete_files;
        job = std::make_shared<RemoveJob>();
        it->second->remove_job = job;
        wake();
    }
    std::unique_lock<std::mutex> jl(job->mu);
    job->cv.wait(jl, [&job]() { return job->done; });
    if (!job->ok && err != nullptr) *err = job->err;
    return job->ok;
}

// ---------------- 查询 ----------------

bool BtEngine::Impl::get_status(int id, TorrentStatus* out, std::string* err) {
    if (out == nullptr) {
        if (err != nullptr) *err = "null status";
        return false;
    }
    std::lock_guard<std::mutex> lock(mu);
    auto it = torrents.find(id);
    if (it == torrents.end()) {
        if (err != nullptr) *err = "torrent not found";
        return false;
    }
    const Torrent& t = *it->second;
    *out = TorrentStatus();
    out->state = t.state;
    out->error_code = t.error_code;
    out->error_msg = t.error_msg;
    out->total_bytes = t.meta ? t.total_bytes : t.size_hint;
    out->done_bytes = t.done_bytes;
    out->downloaded_bytes = t.downloaded_bytes;
    out->uploaded_bytes = t.uploaded_bytes;
    out->down_speed = t.down_speed;
    out->up_speed = t.up_speed;
    int piece_count = t.meta ? t.meta->piece_count() : 0;
    out->piece_count = piece_count;
    out->piece_done = t.have_count;
    int connected = 0;
    int seeds = 0;
    for (const auto& slot : t.peers) {
        if (!slot->peer || !slot->peer->socket_valid() || !slot->peer->handshaked()) continue;
        ++connected;
        if (piece_count > 0 && slot->peer->pieces_have() >= piece_count) ++seeds;
    }
    out->peers_connected = connected;
    out->seeds_connected = seeds;
    out->tracker_count = static_cast<int32_t>(t.trackers.size());
    int ok_count = 0;
    for (const TrackerEntry& tr : t.trackers) {
        if (tr.ok) ++ok_count;
    }
    out->tracker_ok = ok_count;
    out->info_hash_hex = t.hash_hex;
    out->name = display_name(t);
    out->save_path = t.save_dir;
    out->is_magnet = t.is_magnet;
    return true;
}

std::string BtEngine::Impl::info_json(int id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = torrents.find(id);
    if (it == torrents.end()) return std::string();
    const Torrent& t = *it->second;
    std::string s = "{";
    s += "\"id\":" + std::to_string(t.id);
    s += ",\"name\":\"" + json_escape(display_name(t)) + "\"";
    s += ",\"info_hash\":\"" + t.hash_hex + "\"";
    s += ",\"state\":" + std::to_string(t.state);
    s += ",\"state_name\":\"" + std::string(state_name(t.state)) + "\"";
    s += ",\"is_magnet\":" + std::string(t.is_magnet ? "true" : "false");
    s += ",\"save_path\":\"" + json_escape(t.save_dir) + "\"";
    s += ",\"total_bytes\":" + std::to_string(t.meta ? t.total_bytes : t.size_hint);
    s += ",\"done_bytes\":" + std::to_string(t.done_bytes);
    s += ",\"downloaded_bytes\":" + std::to_string(t.downloaded_bytes);
    s += ",\"down_speed\":" + std::to_string(t.down_speed);
    s += ",\"uploaded_bytes\":" + std::to_string(t.uploaded_bytes);
    s += ",\"up_speed\":" + std::to_string(t.up_speed);
    double upload_ratio = 0.0;
    if (t.total_bytes > 0) {
        upload_ratio = static_cast<double>(t.uploaded_bytes) / static_cast<double>(t.total_bytes);
    }
    s += ",\"upload_ratio\":" + std::to_string(upload_ratio);
    s += ",\"listen_port\":" + std::to_string(cfg.enable_upload ? listen_port : 0);
    s += ",\"seeding\":" +
         std::string(t.state == kStateCompleted && cfg.enable_upload && t.started ? "true"
                                                                                 : "false");
    s += ",\"error\":\"" + json_escape(t.error_msg) + "\"";
    int piece_count = t.meta ? t.meta->piece_count() : 0;
    s += ",\"piece_count\":" + std::to_string(piece_count);
    s += ",\"piece_done\":" + std::to_string(t.have_count);
    s += ",\"piece_length\":" + std::to_string(t.meta ? t.meta->piece_length : 0);
    s += ",\"files\":[";
    if (t.meta) {
        for (size_t i = 0; i < t.meta->files.size(); ++i) {
            if (i > 0) s += ",";
            const FileEntry& f = t.meta->files[i];
            s += "{\"path\":\"" + json_escape(f.path) + "\",\"length\":" + std::to_string(f.length) +
                 ",\"offset\":" + std::to_string(f.offset) + "}";
        }
    }
    s += "],\"trackers\":[";
    for (size_t i = 0; i < t.trackers.size(); ++i) {
        if (i > 0) s += ",";
        const TrackerEntry& tr = t.trackers[i];
        s += "{\"url\":\"" + json_escape(tr.url) + "\",\"ok\":" +
             std::string(tr.ok ? "true" : "false") + ",\"fails\":" + std::to_string(tr.fails) +
             ",\"seeds\":" + std::to_string(tr.seeds) +
             ",\"leechers\":" + std::to_string(tr.leechers) +
             ",\"interval\":" + std::to_string(tr.interval) +
             ",\"last_error\":\"" + json_escape(tr.last_error) + "\"}";
    }
    s += "],\"peers\":[";
    size_t peer_limit = 0;
    for (const auto& slot : t.peers) {
        if (!slot->peer || !slot->peer->socket_valid()) continue;
        if (peer_limit >= 20) break;
        if (peer_limit > 0) s += ",";
        ++peer_limit;
        bool seed = piece_count > 0 && slot->peer->pieces_have() >= piece_count;
        s += "{\"addr\":\"" + json_escape(peer_addr_string(slot->peer->addr())) +
             "\",\"choked\":" + std::string(slot->peer->choked() ? "true" : "false") +
             ",\"seed\":" + std::string(seed ? "true" : "false") +
             ",\"downloaded\":" + std::to_string(slot->peer->bytes_recv()) + "}";
    }
    s += "]}";
    return s;
}

bool BtEngine::Impl::torrent_file_bytes(int id, std::string* out) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = torrents.find(id);
    if (it == torrents.end() || out == nullptr) return false;
    if (it->second->torrent_bytes.empty()) return false;
    *out = it->second->torrent_bytes;
    return true;
}

bool BtEngine::Impl::set_limits(int64_t download_bytes_per_sec, int64_t upload_bytes_per_sec,
                                std::string* err) {
    std::lock_guard<std::mutex> lock(mu);
    if (!running.load()) {
        if (err != nullptr) *err = "engine not started";
        return false;
    }
    cfg.download_limit = download_bytes_per_sec > 0 ? download_bytes_per_sec : 0;
    cfg.upload_limit = upload_bytes_per_sec > 0 ? upload_bytes_per_sec : 0;
    tokens = 0.0;
    token_ms = 0;
    up_tokens = 0.0;
    up_token_ms = 0;
    return true;
}

std::string BtEngine::Impl::display_name(const Torrent& t) const {
    if (t.meta && !t.meta->name.empty()) return t.meta->name;
    if (!t.magnet_name.empty()) return t.magnet_name;
    if (!t.hash_hex.empty()) return t.hash_hex.substr(0, 16);
    return std::string();
}

const char* BtEngine::Impl::state_name(int state) {
    switch (state) {
        case kStateIdle: return "idle";
        case kStateMetadata: return "metadata";
        case kStateChecking: return "checking";
        case kStateDownloading: return "downloading";
        case kStatePaused: return "paused";
        case kStateCompleted: return "completed";
        case kStateError: return "error";
        case kStateStopped: return "stopped";
        default: return "unknown";
    }
}

// ---------------- 持久化 ----------------

std::wstring BtEngine::Impl::torrent_cache_path(const std::string& hash_hex) const {
    std::wstring name = wide_from_utf8(hash_hex);
    name += L".torrent";
    return path_join_w(bt_dir, name.c_str());
}

std::wstring BtEngine::Impl::resume_path(const std::string& hash_hex) const {
    std::wstring name = wide_from_utf8(hash_hex);
    name += L".json";
    return path_join_w(bt_dir, name.c_str());
}

void BtEngine::Impl::save_cached_torrent(const std::string& hash_hex, const std::string& bytes) {
    if (!persistent() || bt_dir.empty() || bytes.empty()) return;
    write_entire_file(torrent_cache_path(hash_hex), bytes);
}

bool BtEngine::Impl::load_cached_torrent(const std::string& hash_hex, std::string* bytes) const {
    if (!persistent() || bt_dir.empty() || bytes == nullptr) return false;
    return read_entire_file(torrent_cache_path(hash_hex), bytes);
}

void BtEngine::Impl::save_resume(Torrent& t, int64_t now) {
    t.last_save_ms = now;
    t.dirty = false;
    if (!persistent() || bt_dir.empty()) return;
    int piece_count = t.meta ? t.meta->piece_count() : 0;
    std::string pieces_hex;
    if (piece_count > 0) pieces_hex = bits_to_hex(t.have, piece_count);
    std::string json = "{";
    json += "\"version\":1";
    json += ",\"save_dir\":\"" + json_escape(t.save_dir) + "\"";
    json += ",\"is_magnet\":" + std::string(t.is_magnet ? "true" : "false");
    json += ",\"name\":\"" + json_escape(display_name(t)) + "\"";
    json += ",\"downloaded\":" + std::to_string(t.downloaded_bytes);
    json += ",\"piece_count\":" + std::to_string(piece_count);
    json += ",\"pieces\":\"" + pieces_hex + "\"";
    json += ",\"state\":" + std::to_string(t.state);
    json += ",\"complete\":" + std::string(t.state == kStateCompleted ? "true" : "false");
    json += "}";
    write_entire_file(resume_path(t.hash_hex), json);
}

bool BtEngine::Impl::load_resume(const Torrent& t, ResumeData* out) const {
    *out = ResumeData();
    if (!persistent() || bt_dir.empty()) return false;
    std::string text;
    if (!read_entire_file(resume_path(t.hash_hex), &text)) return false;
    bool any = false;
    std::string save_dir;
    if (json_get_string(text, "save_dir", &save_dir)) {
        out->save_dir = save_dir;
        any = true;
    }
    int64_t downloaded = 0;
    if (json_get_int(text, "downloaded", &downloaded) && downloaded >= 0) out->downloaded = downloaded;
    bool magnet = false;
    if (json_get_bool(text, "is_magnet", &magnet)) out->is_magnet = magnet;
    std::string name;
    if (json_get_string(text, "name", &name)) out->name = name;
    int piece_count = t.meta ? t.meta->piece_count() : 0;
    std::string pieces_hex;
    if (piece_count > 0 && json_get_string(text, "pieces", &pieces_hex)) {
        std::vector<bool> bits;
        if (bits_from_hex(pieces_hex, piece_count, &bits)) out->pieces = std::move(bits);
    }
    out->valid = any;
    return out->valid;
}

void BtEngine::Impl::delete_resume_files(const std::string& hash_hex, bool delete_cache) {
    if (!persistent() || bt_dir.empty()) return;
    remove_file_if_exists(resume_path(hash_hex));
    if (delete_cache) remove_file_if_exists(torrent_cache_path(hash_hex));
}

// ---------------- tracker 调度 ----------------

AnnounceRequest BtEngine::Impl::make_announce_request(const Torrent& t,
                                                      const TrackerEntry& /*tracker*/,
                                                      int event) const {
    AnnounceRequest req;
    req.url = std::string();
    req.info_hash = t.hash;
    req.peer_id = peer_id;
    req.port = cfg.listen_port > 0 ? static_cast<uint16_t>(cfg.listen_port) : 0;
    req.uploaded = 0;
    req.downloaded = t.downloaded_bytes;
    req.left = t.meta ? std::max<int64_t>(0, t.total_bytes - t.done_bytes) : 0;
    req.magnet = (t.meta == nullptr);
    req.event = event;
    req.proxy = tracker_proxy;
    req.num_want = 50;
    return req;
}

// ==== PART3 ====
// ---------------- tracker 异步任务 ----------------

void BtEngine::Impl::spawn_tracker_job(Torrent& t, size_t tracker_index, int event, int64_t now) {
    if (tracker_index >= t.trackers.size()) return;
    TrackerEntry& tr = t.trackers[tracker_index];
    auto job = std::make_shared<TrackerJob>();
    job->torrent_id = t.id;
    job->tracker_index = static_cast<int>(tracker_index);
    job->event = event;
    job->req = make_announce_request(t, tr, event);
    job->req.url = tr.url;
    tr.announcing = true;
    tr.next_announce_ms = now + 120000;
    if (event == kTrackerEventStopped) tr.started_sent = false;
    job->thread = std::thread([job]() {
        job->result = tracker_announce(job->req, static_cast<int>(kTrackerHttpTimeoutMs),
                                       &job->cancel);
        job->done.store(true, std::memory_order_release);
    });
    tracker_jobs.push_back(std::move(job));
}

void BtEngine::Impl::tick_trackers(Torrent& t, int64_t now) {
    bool active = (t.state == kStateMetadata || t.state == kStateDownloading);
    for (size_t i = 0; i < t.trackers.size(); ++i) {
        TrackerEntry& tr = t.trackers[i];
        if (tr.announcing) continue;
        if (active) {
            if (tr.next_event == kTrackerEventNone && now < tr.next_announce_ms) continue;
            int event = tr.next_event;
            tr.next_event = kTrackerEventNone;
            if (event == kTrackerEventStarted) tr.started_sent = true;
            spawn_tracker_job(t, i, event, now);
            if (event == kTrackerEventCompleted) tr.next_announce_ms = now + 3600000;
        } else if (tr.next_event == kTrackerEventCompleted) {
            tr.next_event = kTrackerEventNone;
            spawn_tracker_job(t, i, kTrackerEventCompleted, now);
            tr.next_announce_ms = now + 3600000;
        } else if (tr.next_event == kTrackerEventStopped && tr.started_sent) {
            tr.next_event = kTrackerEventNone;
            spawn_tracker_job(t, i, kTrackerEventStopped, now);
        }
    }
}

void BtEngine::Impl::reap_tracker_jobs(int64_t now) {
    for (size_t i = 0; i < tracker_jobs.size();) {
        std::shared_ptr<TrackerJob>& job = tracker_jobs[i];
        if (!job->done.load(std::memory_order_acquire)) {
            ++i;
            continue;
        }
        if (job->thread.joinable()) job->thread.join();
        apply_tracker_result(*job, now);
        tracker_jobs.erase(tracker_jobs.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

void BtEngine::Impl::apply_tracker_result(TrackerJob& job, int64_t now) {
    auto it = torrents.find(job.torrent_id);
    if (it == torrents.end()) return;
    Torrent& t = *it->second;
    if (job.tracker_index < 0 || static_cast<size_t>(job.tracker_index) >= t.trackers.size()) return;
    TrackerEntry& tr = t.trackers[static_cast<size_t>(job.tracker_index)];
    tr.announcing = false;
    if (job.event == kTrackerEventStopped) {
        tr.started_sent = false;
        return;
    }
    if (job.result.ok) {
        tr.ok = true;
        tr.fails = 0;
        tr.interval = job.result.interval > 0 ? job.result.interval : 1800;
        tr.min_interval = job.result.min_interval;
        tr.seeds = job.result.seeds;
        tr.leechers = job.result.leechers;
        int32_t interval = tr.interval;
        if (tr.min_interval > interval) interval = tr.min_interval;
        if (interval < 1) interval = 1;
        tr.next_announce_ms = now + static_cast<int64_t>(interval) * 1000;
        tr.last_error.clear();
        for (const PeerAddr& peer : job.result.peers) add_known_peer(t, peer);
        if (job.event == kTrackerEventCompleted) tr.started_sent = false;
    } else {
        tr.ok = false;
        ++tr.fails;
        tr.last_error = job.result.error;
        int shift = tr.fails > 6 ? 6 : tr.fails - 1;
        if (shift < 0) shift = 0;
        int64_t backoff = kTrackerRetryBaseMs << shift;
        if (backoff > 900000) backoff = 900000;
        tr.next_announce_ms = now + backoff;
    }
}

// ---------------- DHT ----------------

void BtEngine::Impl::ensure_dht_locked() {
    if (dht_node || dht_start_failed || !cfg.dht_enabled) return;
    DhtConfig dcfg;
    dcfg.listen_port = cfg.listen_port > 0 ? static_cast<uint16_t>(cfg.listen_port) : 0;
    dcfg.bootstrap = cfg.dht_bootstrap;
    dcfg.default_timeout_ms = static_cast<int>(kDhtQueryTimeoutMs);
    std::unique_ptr<DhtNode> node(new DhtNode());
    std::string derr;
    if (!node->start(dcfg, &derr)) {
        dht_start_failed = true;
        return;
    }
    dht_node = std::move(node);
    dht_started = true;
    dht_quit = false;
    dht_thread = std::thread([this]() { dht_thread_main(); });
}

void BtEngine::Impl::dht_thread_main() {
    for (;;) {
        DhtQueryItem item;
        {
            std::unique_lock<std::mutex> lock(dht_mu);
            dht_cv.wait(lock, [this]() { return dht_quit || !dht_queue.empty(); });
            if (dht_quit) break;
            item = dht_queue.front();
            dht_queue.pop_front();
        }
        std::vector<PeerAddr> peers;
        if (dht_node) {
            peers = dht_node->get_peers(item.info_hash, static_cast<int>(kDhtQueryTimeoutMs));
        }
        if (peers.empty()) continue;
        std::lock_guard<std::mutex> lock(mu);
        auto it = torrents.find(item.torrent_id);
        if (it == torrents.end()) continue;
        Torrent& t = *it->second;
        if (!t.is_magnet) continue;
        for (const PeerAddr& peer : peers) add_known_peer(t, peer);
    }
}

void BtEngine::Impl::maybe_dht_query(Torrent& t, int64_t now) {
    if (!cfg.dht_enabled || !dht_started || !t.is_magnet) return;
    if (t.state == kStateMetadata) {
        // 元数据阶段一直找 peer
    } else if (t.state == kStateDownloading) {
        if (!t.peers.empty()) return;
    } else {
        return;
    }
    if (now < t.next_dht_query_ms) return;
    t.next_dht_query_ms = now + kDhtQueryIntervalMs;
    {
        std::lock_guard<std::mutex> lock(dht_mu);
        if (dht_queue.size() >= 8) return;
        dht_queue.push_back(DhtQueryItem{t.id, t.hash});
    }
    dht_cv.notify_one();
}

// ---------------- 连接与 peer 管理 ----------------

int BtEngine::Impl::count_connections() const {
    int count = 0;
    for (const auto& kv : torrents) {
        for (const auto& slot : kv.second->peers) {
            if (slot->peer && slot->peer->socket_valid()) ++count;
        }
    }
    return count;
}

int BtEngine::Impl::compute_connect_budget() const {
    int limit = cfg.connection_limit > 0 ? cfg.connection_limit : 32;
    if (limit > kMaxEffectiveConnections) limit = kMaxEffectiveConnections;
    int free_slots = limit - count_connections();
    if (free_slots <= 0) return 0;
    return free_slots > 4 ? 4 : free_slots;
}

void BtEngine::Impl::add_known_peer(Torrent& t, const PeerAddr& addr) {
    if (!addr.valid()) return;
    if (t.known_peers.find(addr) != t.known_peers.end()) return;
    if (t.known_peers.size() >= kMaxKnownPeers) return;
    t.known_peers[addr] = 0;
}

bool BtEngine::Impl::has_peer_connection(const Torrent& t, const PeerAddr& addr) {
    for (const auto& slot : t.peers) {
        if (slot->peer && slot->peer->addr() == addr) return true;
    }
    return false;
}

void BtEngine::Impl::maybe_connect(Torrent& t, int64_t now, int* budget) {
    if (budget == nullptr || *budget <= 0) return;
    std::map<PeerAddr, int64_t>::iterator it = t.known_peers.begin();
    while (it != t.known_peers.end() && *budget > 0) {
        if (it->second > now) {
            ++it;
            continue;
        }
        if (has_peer_connection(t, it->first)) {
            it->second = now + 60000;
            ++it;
            continue;
        }
        auto slot = std::make_unique<PeerSlot>();
        slot->uid = next_peer_uid++;
        slot->peer = std::make_unique<Peer>();
        int piece_count = t.meta ? t.meta->piece_count() : 0;
        slot->peer->configure(t.hash, peer_id, piece_count);
        slot->peer->set_proxy(peer_proxy);
        std::string cerr;
        if (!slot->peer->connect_async(it->first, now, &cerr)) {
            int fails = ++t.peer_fails[it->first];
            int shift = fails > 5 ? 5 : fails;
            int64_t backoff = 5000LL << shift;
            if (backoff > kMaxPeerBackoffMs) backoff = kMaxPeerBackoffMs;
            it->second = now + backoff;
            ++it;
            continue;
        }
        slot->peer->tick(now);
        it->second = now + 120000;
        t.peers.push_back(std::move(slot));
        --(*budget);
        ++it;
    }
}

void BtEngine::Impl::maybe_send_pex(Torrent& t, PeerSlot& slot, int64_t now) {
    if (slot.drop || !slot.peer) return;
    if (!slot.peer->handshaked() || !slot.peer->remote_supports_pex()) return;
    if (now < slot.next_pex_ms) return;
    slot.next_pex_ms = now + 60000;  // 每个 peer 最多每分钟推一轮增量
    const PeerAddr self = slot.peer->addr();
    std::vector<PeerAddr> added;
    for (const auto& kv : t.known_peers) {
        if (kv.first == self) continue;
        if (slot.pex_sent.count(kv.first) != 0) continue;
        if (has_peer_connection(t, kv.first)) {
            slot.pex_sent.insert(kv.first);  // 已连接的没必要再推送
            continue;
        }
        added.push_back(kv.first);
        if (added.size() >= 50) break;
    }
    std::vector<PeerAddr> dropped;
    for (const PeerAddr& addr : t.pex_dropped) {
        if (addr == self) continue;
        if (slot.pex_dropped_sent.count(addr) != 0) continue;
        if (has_peer_connection(t, addr)) continue;
        dropped.push_back(addr);
        slot.pex_dropped_sent.insert(addr);
        if (dropped.size() >= 50) break;
    }
    if (added.empty() && dropped.empty()) return;
    slot.peer->send_pex(added, dropped);
    for (const PeerAddr& addr : added) slot.pex_sent.insert(addr);
    if (t.pex_dropped.size() > 512) t.pex_dropped.erase(t.pex_dropped.begin(), t.pex_dropped.begin() + 256);
}

void BtEngine::Impl::refill_upload_tokens(int64_t now) {
    if (cfg.upload_limit <= 0) {
        up_tokens = 0.0;
        up_token_ms = now;
        return;
    }
    double cap = static_cast<double>(cfg.upload_limit > kBlockSize ? cfg.upload_limit
                                                                  : kBlockSize);
    if (up_token_ms == 0) {
        up_tokens = cap;
        up_token_ms = now;
        return;
    }
    double dt = static_cast<double>(now - up_token_ms) / 1000.0;
    if (dt < 0) dt = 0;
    up_tokens += static_cast<double>(cfg.upload_limit) * dt;
    if (up_tokens > cap) up_tokens = cap;
    up_token_ms = now;
}

std::shared_ptr<Torrent> BtEngine::Impl::find_torrent_by_hash(const Sha1Digest& hash) const {
    for (const auto& kv : torrents) {
        if (kv.second && kv.second->hash == hash) return kv.second;
    }
    return nullptr;
}

void BtEngine::Impl::accept_incoming(int64_t now) {
    if (listen_sock == INVALID_SOCKET) return;
    for (int guard = 0; guard < 64; ++guard) {
        sockaddr_in addr{};
        int len = static_cast<int>(sizeof(addr));
        SOCKET s = accept(listen_sock, reinterpret_cast<sockaddr*>(&addr), &len);
        if (s == INVALID_SOCKET) break;
        if (incoming.size() >= kMaxIncomingPending) {
            // 半开连接太多时丢弃最老的一条，避免资源被握手阶段耗尽。
            if (incoming.front() && incoming.front()->sock != INVALID_SOCKET) {
                closesocket(incoming.front()->sock);
            }
            incoming.erase(incoming.begin());
        }
        u_long nonblock = 1;
        ioctlsocket(s, FIONBIO, &nonblock);
        auto inc = std::make_shared<IncomingConn>();
        inc->sock = s;
        inc->created_ms = now;
        incoming.push_back(std::move(inc));
    }
}

void BtEngine::Impl::process_incoming(int64_t now) {
    for (size_t i = 0; i < incoming.size();) {
        std::shared_ptr<IncomingConn> inc = incoming[i];
        bool remove = false;
        while (!remove && inc->buf.size() < kPeerHandshakeLen) {
            char buffer[512];
            size_t want = kPeerHandshakeLen - inc->buf.size();
            if (want > sizeof(buffer)) want = sizeof(buffer);
            int n = recv(inc->sock, buffer, static_cast<int>(want), 0);
            if (n == 0) {
                remove = true;
                break;
            }
            if (n == SOCKET_ERROR) {
                int code = WSAGetLastError();
                if (code != WSAEWOULDBLOCK) remove = true;
                break;
            }
            inc->buf.append(buffer, static_cast<size_t>(n));
        }
        if (!remove && inc->buf.size() >= kPeerHandshakeLen) {
            Sha1Digest hash{};
            bool valid = static_cast<uint8_t>(inc->buf[0]) == 19 &&
                         std::memcmp(inc->buf.data() + 1, "BitTorrent protocol", 19) == 0;
            if (valid) std::memcpy(hash.data(), inc->buf.data() + 28, 20);
            std::shared_ptr<Torrent> torrent;
            if (valid) torrent = find_torrent_by_hash(hash);
            bool allowed = torrent && cfg.enable_upload &&
                           (torrent->state == kStateCompleted ||
                            torrent->state == kStateDownloading ||
                            torrent->state == kStateChecking);
            if (!allowed) {
                remove = true;
            } else {
                auto slot = std::make_unique<PeerSlot>();
                slot->uid = next_peer_uid++;
                slot->inbound = true;
                slot->peer = std::make_unique<Peer>();
                int piece_count = torrent->meta ? torrent->meta->piece_count() : 0;
                slot->peer->configure(torrent->hash, peer_id, piece_count);
                if (!slot->peer->adopt_socket(inc->sock, now)) {
                    remove = true;
                } else {
                    inc->sock = INVALID_SOCKET;  // 移交 Peer 管理
                    slot->peer->feed_bytes(inc->buf.data(), inc->buf.size());
                    torrent->peers.push_back(std::move(slot));
                    remove = true;
                }
            }
        }
        if (!remove && now - inc->created_ms > 10000) remove = true;  // 10s 内没握手完
        if (remove) {
            if (inc->sock != INVALID_SOCKET) closesocket(inc->sock);
            incoming.erase(incoming.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

bool BtEngine::Impl::read_piece_cached(Torrent& t, int index, const uint8_t** data,
                                       int64_t* size, std::string* err) {
    if (data == nullptr || size == nullptr) return false;
    if (!t.meta || !t.storage) return false;
    if (index < 0 || index >= t.meta->piece_count()) return false;
    if (!t.have[static_cast<size_t>(index)]) return false;
    if (t.upload_cache_index == index && !t.upload_cache_data.empty()) {
        *data = reinterpret_cast<const uint8_t*>(t.upload_cache_data.data());
        *size = static_cast<int64_t>(t.upload_cache_data.size());
        return true;
    }
    int64_t piece_size = t.meta->piece_size(index);
    if (piece_size <= 0 || piece_size > kMaxCachePieceBytes) return false;
    t.upload_cache_data.assign(static_cast<size_t>(piece_size), '\0');
    if (!t.storage->read_piece(index, reinterpret_cast<uint8_t*>(&t.upload_cache_data[0]),
                               piece_size, err)) {
        t.upload_cache_data.clear();
        t.upload_cache_index = -1;
        return false;
    }
    t.upload_cache_index = index;
    *data = reinterpret_cast<const uint8_t*>(t.upload_cache_data.data());
    *size = piece_size;
    return true;
}

void BtEngine::Impl::maybe_serve_uploads(Torrent& t, int64_t now) {
    (void)now;
    if (!cfg.enable_upload || !t.meta || !t.storage) return;
    if (t.state == kStatePaused || t.state == kStateStopped || t.state == kStateError) return;
    bool pending_any = false;
    for (auto& slot_ptr : t.peers) {
        PeerSlot& slot = *slot_ptr;
        if (slot.drop || !slot.peer) continue;
        // 下载途中变成"有数据"的 peer：补发一次位图（握手时可能还没有任何分片）。
        if (!slot.bitfield_sent && slot.peer->handshaked() && t.have_count > 0) {
            slot.peer->send_bitfield(t.have, t.meta->piece_count());
            slot.bitfield_sent = true;
        }
        if (!slot.upload_pending.empty()) pending_any = true;
    }
    if (!pending_any) return;
    for (auto& slot_ptr : t.peers) {
        PeerSlot& slot = *slot_ptr;
        if (slot.drop || !slot.peer || !slot.upload_unchoked) {
            slot.upload_pending.clear();
            continue;
        }
        while (!slot.upload_pending.empty()) {
            const UploadRequest req = slot.upload_pending.front();
            if (cfg.upload_limit > 0 && up_tokens < static_cast<double>(req.length)) break;
            const uint8_t* piece_data = nullptr;
            int64_t piece_size = 0;
            std::string err;
            if (!read_piece_cached(t, req.index, &piece_data, &piece_size, &err)) {
                slot.upload_pending.erase(slot.upload_pending.begin());
                continue;
            }
            if (req.offset < 0 || req.length <= 0 ||
                static_cast<int64_t>(req.offset) + req.length > piece_size) {
                slot.upload_pending.erase(slot.upload_pending.begin());
                continue;
            }
            std::string block(reinterpret_cast<const char*>(piece_data + req.offset),
                              static_cast<size_t>(req.length));
            slot.peer->send_piece(req.index, req.offset, block);
            t.uploaded_bytes += req.length;
            if (cfg.upload_limit > 0) up_tokens -= static_cast<double>(req.length);
            slot.upload_pending.erase(slot.upload_pending.begin());
        }
    }
}

void BtEngine::Impl::close_all_peers(Torrent& t) {
    for (auto& slot : t.peers) {
        if (!slot->peer) continue;
        // 连接中/已连接时 known_peers[addr] 被设成了 now+120s（防止重复拨号）。
        // 暂停/停止会走到这里关闭全部连接；若不清零，恢复后最多要等 2 分钟才重连，
        // 表现为"继续下载后一直 0 peer"。这里立刻允许重新拨号。
        PeerAddr addr = slot->peer->addr();
        if (addr.valid()) {
            auto it = t.known_peers.find(addr);
            if (it != t.known_peers.end()) it->second = 0;
        }
        slot->peer->close();
    }
    t.peers.clear();
}

void BtEngine::Impl::clear_active_pieces(Torrent& t) {
    t.active_pieces.clear();
    t.endgame = false;
}

void BtEngine::Impl::release_assignment(Torrent& t, int piece, int32_t offset, int uid) {
    for (PieceDownload& pd : t.active_pieces) {
        if (pd.index != piece) continue;
        int block = offset / kBlockSize;
        if (block >= 0 && block < pd.blocks_total && pd.assigned[static_cast<size_t>(block)] == uid) {
            pd.assigned[static_cast<size_t>(block)] = -1;
            if (block < pd.cursor) pd.cursor = block;
        }
        return;
    }
}

void BtEngine::Impl::cancel_block_requests(Torrent& t, int piece, int32_t offset,
                                           int except_uid) {
    // 尾盘重复请求：某个块先到之后，把其它 peer 上同一块的请求取消掉，避免继续浪费带宽。
    for (auto& slot_ptr : t.peers) {
        PeerSlot& other = *slot_ptr;
        if (other.uid == except_uid) continue;
        for (size_t i = 0; i < other.outstanding.size();) {
            const PeerSlot::Outstanding& obs = other.outstanding[i];
            if (obs.index == piece && obs.offset == offset) {
                if (other.peer) other.peer->send_cancel(obs.index, obs.offset, obs.length);
                other.outstanding.erase(other.outstanding.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
}

void BtEngine::Impl::cancel_piece_requests(Torrent& t, int piece) {
    for (auto& slot_ptr : t.peers) {
        PeerSlot& other = *slot_ptr;
        for (size_t i = 0; i < other.outstanding.size();) {
            const PeerSlot::Outstanding& obs = other.outstanding[i];
            if (obs.index == piece) {
                if (other.peer) other.peer->send_cancel(obs.index, obs.offset, obs.length);
                other.outstanding.erase(other.outstanding.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
}

void BtEngine::Impl::remove_peer(Torrent& t, size_t index, int64_t now) {
    if (index >= t.peers.size()) return;
    PeerSlot& slot = *t.peers[index];
    PeerAddr addr = slot.peer ? slot.peer->addr() : PeerAddr();
    for (PieceDownload& pd : t.active_pieces) {
        for (size_t b = 0; b < pd.assigned.size(); ++b) {
            if (pd.assigned[b] == slot.uid) pd.assigned[b] = -1;
        }
    }
    for (std::map<int, int>::iterator it = t.metadata.in_flight.begin();
         it != t.metadata.in_flight.end();) {
        if (it->second == slot.uid) {
            it = t.metadata.in_flight.erase(it);
        } else {
            ++it;
        }
    }
    if (addr.valid()) {
        int fails = ++t.peer_fails[addr];
        int shift = fails > 5 ? 5 : fails;
        int64_t backoff = 5000LL << shift;
        if (backoff > kMaxPeerBackoffMs) backoff = kMaxPeerBackoffMs;
        t.known_peers[addr] = now + backoff;
        if (t.pex_dropped.size() < 256) t.pex_dropped.push_back(addr);  // 通过 PEX 告诉别人它失效了
    }
    t.peers.erase(t.peers.begin() + static_cast<std::ptrdiff_t>(index));
}

void BtEngine::Impl::expire_slot_requests(Torrent& t, PeerSlot& slot, int64_t now) {
    for (size_t i = 0; i < slot.outstanding.size();) {
        PeerSlot::Outstanding& obs = slot.outstanding[i];
        if (now - obs.sent_ms > kRequestTimeoutMs) {
            release_assignment(t, obs.index, obs.offset, slot.uid);
            slot.outstanding.erase(slot.outstanding.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

// ---------------- 分片调度 ----------------

PieceDownload BtEngine::Impl::make_piece_download(const Torrent& t, int index) {
    PieceDownload pd;
    pd.index = index;
    pd.size = t.meta->piece_size(index);
    pd.blocks_total = static_cast<int>((pd.size + kBlockSize - 1) / kBlockSize);
    if (pd.blocks_total <= 0) pd.blocks_total = 1;
    pd.buf.assign(static_cast<size_t>(pd.size), 0);
    pd.assigned.assign(static_cast<size_t>(pd.blocks_total), -1);
    return pd;
}

int BtEngine::Impl::pick_next_piece(const Torrent& t) {
    int piece_count = t.meta->piece_count();
    std::set<int> active;
    for (const PieceDownload& pd : t.active_pieces) active.insert(pd.index);
    int first = 0;
    while (first < piece_count &&
           (t.have[static_cast<size_t>(first)] || active.count(first) != 0)) {
        ++first;
    }
    if (first >= piece_count) return -1;

    auto availability = [&](int idx) {
        int avail = 0;
        for (const auto& slot : t.peers) {
            if (slot->drop || !slot->peer) continue;
            if (slot->peer->has_piece(idx)) ++avail;
        }
        return avail;
    };

    // 刚启动时优先最靠前的分片：更快产出可预览的开头数据。
    if (t.have_count < 2 && availability(first) > 0) return first;

    // Rarest-first：优先下载"持有它的 peer 最少"的分片，避免冷门分片最后卡住整单。
    // 超大种子不能每 tick 全量扫描：剩余分片多时按步长采样（最多 256 个候选）。
    int remaining = piece_count - first;
    int sample = remaining < 256 ? remaining : 256;
    int stride = remaining / sample;
    if (stride < 1) stride = 1;
    int best = -1;
    int best_avail = 0;
    int scanned = 0;
    for (int k = 0; k < sample && scanned < 256; ++k) {
        int idx = first + k * stride;
        while (idx < piece_count &&
               (t.have[static_cast<size_t>(idx)] || active.count(idx) != 0)) {
            ++idx;
        }
        if (idx >= piece_count) continue;
        ++scanned;
        int avail = availability(idx);
        if (avail <= 0) continue;
        if (best < 0 || avail > best_avail ||
            (avail == best_avail && idx < best)) {  // 同稀有度时优先靠前的分片
            best = idx;
            best_avail = avail;
        }
    }
    if (best >= 0) return best;

    // 采样窗口内没有 peer 持有：向后找第一个可下载的分片（保证不空转）。
    for (int idx = first; idx < piece_count; ++idx) {
        if (t.have[static_cast<size_t>(idx)] || active.count(idx) != 0) continue;
        if (availability(idx) > 0) return idx;
    }
    return -1;
}

void BtEngine::Impl::handle_piece_block(Torrent& t, PeerSlot& slot, const PeerEvent& ev,
                                        int64_t /*now*/) {
    int32_t length = static_cast<int32_t>(ev.data.size());
    size_t match = slot.outstanding.size();
    for (size_t i = 0; i < slot.outstanding.size(); ++i) {
        const PeerSlot::Outstanding& obs = slot.outstanding[i];
        if (obs.index == ev.index && obs.offset == static_cast<int32_t>(ev.offset) &&
            obs.length == length) {
            match = i;
            break;
        }
    }
    if (match >= slot.outstanding.size()) return;  // 迟到/重复/未请求的块：忽略
    slot.outstanding.erase(slot.outstanding.begin() + static_cast<std::ptrdiff_t>(match));
    PieceDownload* pd = nullptr;
    for (PieceDownload& candidate : t.active_pieces) {
        if (candidate.index == ev.index) {
            pd = &candidate;
            break;
        }
    }
    if (pd == nullptr) return;
    int block = static_cast<int>(ev.offset / kBlockSize);
    if (block < 0 || block >= pd->blocks_total) return;
    if (ev.offset + static_cast<int64_t>(length) > pd->size) return;
    if (length <= 0 || length > kBlockSize) return;
    if (pd->assigned[static_cast<size_t>(block)] == -2) return;  // 尾盘重复块迟到：丢弃
    // 普通模式只接受自己认领的块；endgame 模式允许任意 peer 的重复请求先到先用。
    if (!t.endgame && pd->assigned[static_cast<size_t>(block)] != slot.uid) return;
    std::memcpy(pd->buf.data() + ev.offset, ev.data.data(), static_cast<size_t>(length));
    pd->assigned[static_cast<size_t>(block)] = -2;
    ++pd->blocks_done;
    pd->contributors.push_back(slot.uid);
    t.downloaded_bytes += length;
    cancel_block_requests(t, ev.index, static_cast<int32_t>(ev.offset), slot.uid);
    if (pd->blocks_done >= pd->blocks_total) finish_piece(t, ev.index, now_ms());
}

void BtEngine::Impl::finish_piece(Torrent& t, int index, int64_t now) {
    size_t pos = t.active_pieces.size();
    for (size_t i = 0; i < t.active_pieces.size(); ++i) {
        if (t.active_pieces[i].index == index) {
            pos = i;
            break;
        }
    }
    if (pos >= t.active_pieces.size()) return;
    PieceDownload& pd = t.active_pieces[pos];
    uint8_t digest[kSha1Len];
    Sha1::hash(pd.buf.data(), static_cast<size_t>(pd.size), digest);
    const Sha1Digest& want = t.meta->pieces[static_cast<size_t>(index)];
    if (std::memcmp(digest, want.data(), static_cast<size_t>(kSha1Len)) != 0) {
        ++pd.fail_count;
        for (int uid : pd.contributors) t.pending_drops.push_back(uid);
        pd.contributors.clear();
        cancel_piece_requests(t, index);  // 丢弃该分片所有在途请求，避免旧块继续写回来
        pd.blocks_done = 0;
        pd.assigned.assign(static_cast<size_t>(pd.blocks_total), -1);
        if (pd.size > 0) std::memset(pd.buf.data(), 0, static_cast<size_t>(pd.size));
        if (pd.fail_count >= 8) {
            t.active_pieces.erase(t.active_pieces.begin() + static_cast<std::ptrdiff_t>(pos));
        }
        return;
    }
    std::string werr;
    if (!t.storage->write_piece(index, pd.buf.data(), pd.size, &werr)) {
        set_error(t, kErrIo, "write piece failed: " + werr);
        return;
    }
    cancel_piece_requests(t, index);  // 尾盘重复请求/其它在途块一并取消
    if (!t.have[static_cast<size_t>(index)]) {
        t.have[static_cast<size_t>(index)] = true;
        ++t.have_count;
        t.done_bytes += pd.size;
    }
    if (cfg.enable_upload) {
        for (auto& slot_ptr : t.peers) {
            if (slot_ptr->peer && slot_ptr->bitfield_sent) slot_ptr->peer->send_have(index);
        }
    }
    t.dirty = true;
    t.active_pieces.erase(t.active_pieces.begin() + static_cast<std::ptrdiff_t>(pos));
    if (t.have_count >= t.meta->piece_count()) {
        t.state = kStateCompleted;
        t.completed_ms = now;
        t.down_speed = 0;
        for (TrackerEntry& tr : t.trackers) {
            tr.next_event = kTrackerEventCompleted;
            tr.next_announce_ms = 0;
        }
        save_resume(t, now);
    }
}

void BtEngine::Impl::schedule_download(Torrent& t, int64_t now) {
    if (!t.meta || t.state != kStateDownloading) return;
    int piece_count = t.meta->piece_count();
    int conn_limit = cfg.connection_limit > 0 ? cfg.connection_limit : 32;
    // 活跃分片数动态取值：约每连接 2 片，上限 32；再受 64MB 分片缓冲预算和剩余分片数约束。
    // 原来的固定 8 片在 64KB 小块 + 多 peer 时只有 32 个块可分配，会把高 RTT 下的带宽饿死。
    int max_active = conn_limit * 2;
    if (max_active < 4) max_active = 4;
    if (max_active > kMaxActivePieces) max_active = kMaxActivePieces;
    if (t.meta->piece_length > 0) {
        int64_t by_memory = kPieceMemoryBudget / t.meta->piece_length;
        if (by_memory < 1) by_memory = 1;
        if (by_memory < max_active) max_active = static_cast<int>(by_memory);
    }
    int remaining_pieces = piece_count - t.have_count;
    if (remaining_pieces < max_active) max_active = remaining_pieces;
    if (max_active < 0) max_active = 0;
    while (static_cast<int>(t.active_pieces.size()) < max_active) {
        int index = pick_next_piece(t);
        if (index < 0) break;
        t.active_pieces.push_back(make_piece_download(t, index));
    }
    if (t.active_pieces.empty()) {
        t.endgame = false;
        return;
    }

    // 尾盘（endgame）：剩余分片已经全部在下载中、且剩余块数不多时，同一块向多个 peer
    // 重复请求，谁先返回用谁的并取消其余请求，避免最后几块被慢 peer 拖住。
    bool endgame = false;
    if (remaining_pieces > 0 &&
        static_cast<int>(t.active_pieces.size()) >= remaining_pieces) {
        int left_blocks = 0;
        for (const PieceDownload& pd : t.active_pieces) {
            left_blocks += pd.blocks_total - pd.blocks_done;
        }
        if (left_blocks <= kMaxEndgameBlocks) endgame = true;
    }
    t.endgame = endgame;

    size_t outstanding_total = 0;
    for (const auto& slot_ptr : t.peers) outstanding_total += slot_ptr->outstanding.size();
    for (auto& slot_ptr : t.peers) {
        PeerSlot& slot = *slot_ptr;
        if (slot.drop || !slot.peer) continue;
        if (!slot.peer->handshaked() || slot.peer->choked()) continue;
        if (!slot.interested_sent) {
            slot.peer->send_interest();
            slot.interested_sent = true;
        }
        // 1) 正常请求：只请求还没人认领的块，直到管道填满。
        while (static_cast<int>(slot.outstanding.size()) < kMaxPeerPipeline &&
               outstanding_total < static_cast<size_t>(kMaxTotalOutstanding)) {
            bool issued = false;
            for (PieceDownload& pd : t.active_pieces) {
                if (!slot.peer->has_piece(pd.index)) continue;
                int block = -1;
                if (pd.cursor >= pd.blocks_total) pd.cursor = 0;
                for (int scanned = 0; scanned < pd.blocks_total; ++scanned) {
                    int b = pd.cursor;
                    pd.cursor = (pd.cursor + 1) % pd.blocks_total;
                    if (pd.assigned[static_cast<size_t>(b)] == -1) {
                        block = b;
                        break;
                    }
                }
                if (block < 0) continue;
                int64_t offset = static_cast<int64_t>(block) * kBlockSize;
                int32_t length = static_cast<int32_t>(
                    std::min<int64_t>(static_cast<int64_t>(kBlockSize), pd.size - offset));
                if (length <= 0) continue;
                if (cfg.download_limit > 0) {
                    if (tokens < static_cast<double>(length)) return;
                    tokens -= static_cast<double>(length);
                }
                slot.peer->send_request(pd.index, static_cast<int32_t>(offset), length);
                PeerSlot::Outstanding obs;
                obs.index = pd.index;
                obs.offset = static_cast<int32_t>(offset);
                obs.length = length;
                obs.sent_ms = now;
                slot.outstanding.push_back(obs);
                ++outstanding_total;
                pd.assigned[static_cast<size_t>(block)] = slot.uid;
                issued = true;
                break;
            }
            if (!issued) break;
        }
        // 2) 尾盘重复请求：把已分配但未完成的块再向空闲 peer 要一份。
        if (!endgame) continue;
        while (static_cast<int>(slot.outstanding.size()) < kMaxPeerPipeline &&
               outstanding_total < static_cast<size_t>(kMaxTotalOutstanding)) {
            bool issued = false;
            for (PieceDownload& pd : t.active_pieces) {
                if (!slot.peer->has_piece(pd.index)) continue;
                if (pd.blocks_done >= pd.blocks_total) continue;
                for (int b = 0; b < pd.blocks_total; ++b) {
                    if (pd.assigned[static_cast<size_t>(b)] < 0) continue;  // -1 未分配 / -2 已完成
                    int64_t offset = static_cast<int64_t>(b) * kBlockSize;
                    bool duplicated = false;
                    for (const PeerSlot::Outstanding& obs : slot.outstanding) {
                        if (obs.index == pd.index &&
                            obs.offset == static_cast<int32_t>(offset)) {
                            duplicated = true;
                            break;
                        }
                    }
                    if (duplicated) continue;
                    int32_t length = static_cast<int32_t>(
                        std::min<int64_t>(static_cast<int64_t>(kBlockSize), pd.size - offset));
                    if (length <= 0) continue;
                    if (cfg.download_limit > 0) {
                        if (tokens < static_cast<double>(length)) return;
                        tokens -= static_cast<double>(length);
                    }
                    slot.peer->send_request(pd.index, static_cast<int32_t>(offset), length);
                    PeerSlot::Outstanding obs;
                    obs.index = pd.index;
                    obs.offset = static_cast<int32_t>(offset);
                    obs.length = length;
                    obs.sent_ms = now;
                    slot.outstanding.push_back(obs);
                    ++outstanding_total;
                    issued = true;
                    break;
                }
                if (issued) break;
            }
            if (!issued) break;
        }
    }
}

// ---------------- 磁力元数据（BEP9） ----------------

void BtEngine::Impl::init_metadata_fetch(Torrent& t, int64_t size) {
    MetadataFetch& f = t.metadata;
    if (size > kMaxMetadataSize) return;
    if (f.active) {
        if (f.size == 0 && size > 0) {
            f.size = size;
            f.piece_count = static_cast<int>((size + kBlockSize - 1) / kBlockSize);
            f.have.assign(static_cast<size_t>(f.piece_count), false);
            f.pieces.assign(static_cast<size_t>(f.piece_count), std::string());
        }
        return;
    }
    f = MetadataFetch();
    f.active = true;
    if (size > 0) {
        f.size = size;
        f.piece_count = static_cast<int>((size + kBlockSize - 1) / kBlockSize);
        f.have.assign(static_cast<size_t>(f.piece_count), false);
        f.pieces.assign(static_cast<size_t>(f.piece_count), std::string());
    }
}

void BtEngine::Impl::schedule_metadata(Torrent& t, int64_t now) {
    if (t.meta || t.state != kStateMetadata) return;
    MetadataFetch& f = t.metadata;
    if (!f.active) {
        for (auto& slot : t.peers) {
            if (!slot->peer || slot->drop) continue;
            if (!slot->peer->handshaked() || !slot->peer->ext_handshake_seen()) continue;
            if (slot->peer->ut_metadata_id() == 0) continue;
            init_metadata_fetch(t, slot->peer->metadata_size());
            if (f.active) break;
        }
    }
    if (!f.active || now < f.retry_after_ms) return;
    int in_flight = static_cast<int>(f.in_flight.size());
    for (auto& slot : t.peers) {
        PeerSlot& s = *slot;
        if (s.drop || !s.peer) continue;
        if (!s.peer->handshaked() || !s.peer->ext_handshake_seen()) continue;
        if (s.peer->ut_metadata_id() == 0) continue;
        if (f.size > 0 && s.peer->metadata_size() != 0 && s.peer->metadata_size() != f.size) continue;
        if (f.size == 0) {
            if (in_flight > 0) break;
            s.peer->request_metadata_piece(0);
            f.in_flight[0] = s.uid;
            ++in_flight;
            break;
        }
        while (in_flight < 6) {
            int piece = -1;
            for (int k = 0; k < f.piece_count; ++k) {
                if (!f.have[static_cast<size_t>(k)] &&
                    f.in_flight.find(k) == f.in_flight.end()) {
                    piece = k;
                    break;
                }
            }
            if (piece < 0) break;
            s.peer->request_metadata_piece(piece);
            f.in_flight[piece] = s.uid;
            ++in_flight;
        }
    }
}

void BtEngine::Impl::handle_meta_piece(Torrent& t, PeerSlot& slot, const PeerEvent& ev,
                                       int64_t now) {
    MetadataFetch& f = t.metadata;
    if (!f.active || t.meta) return;
    if (ev.index < 0) return;
    if (f.size == 0) {
        if (ev.index != 0) return;
        int64_t total = ev.total_size;
        if (total <= 0) {
            if (static_cast<int64_t>(ev.data.size()) < kBlockSize) {
                total = static_cast<int64_t>(ev.data.size());
            } else {
                return;
            }
        }
        if (total <= 0 || total > kMaxMetadataSize) {
            f.active = false;
            return;
        }
        f.size = total;
        f.piece_count = static_cast<int>((total + kBlockSize - 1) / kBlockSize);
        f.have.assign(static_cast<size_t>(f.piece_count), false);
        f.pieces.assign(static_cast<size_t>(f.piece_count), std::string());
    }
    if (ev.index >= f.piece_count) return;
    int64_t offset = static_cast<int64_t>(ev.index) * kBlockSize;
    int64_t expect = std::min<int64_t>(kBlockSize, f.size - offset);
    std::map<int, int>::iterator pending = f.in_flight.find(ev.index);
    if (pending != f.in_flight.end() && pending->second != slot.uid) return;  // 别人请求的片段
    if (pending != f.in_flight.end()) f.in_flight.erase(pending);
    if (static_cast<int64_t>(ev.data.size()) != expect) return;
    if (!f.have[static_cast<size_t>(ev.index)]) {
        f.have[static_cast<size_t>(ev.index)] = true;
        f.pieces[static_cast<size_t>(ev.index)] = ev.data;
        ++f.have_count;
        f.contributors.push_back(slot.uid);
    }
    if (f.have_count >= f.piece_count) finalize_metadata(t, now);
}

void BtEngine::Impl::finalize_metadata(Torrent& t, int64_t now) {
    MetadataFetch& f = t.metadata;
    if (!f.active || f.piece_count <= 0) return;
    std::string raw;
    raw.reserve(static_cast<size_t>(f.size));
    for (const std::string& part : f.pieces) raw += part;
    uint8_t digest[kSha1Len];
    Sha1::hash(raw.data(), raw.size(), digest);
    if (std::memcmp(digest, t.hash.data(), static_cast<size_t>(kSha1Len)) != 0) {
        int fails = f.fails + 1;
        int64_t known_size = f.size;
        for (int uid : f.contributors) t.pending_drops.push_back(uid);
        f = MetadataFetch();
        f.active = true;
        f.fails = fails;
        if (known_size > 0 && known_size <= kMaxMetadataSize) {
            f.size = known_size;
            f.piece_count = static_cast<int>((known_size + kBlockSize - 1) / kBlockSize);
            f.have.assign(static_cast<size_t>(f.piece_count), false);
            f.pieces.assign(static_cast<size_t>(f.piece_count), std::string());
        }
        f.retry_after_ms = now + 3000;
        if (fails >= 5) set_error(t, kErrParse, "metadata SHA1 verification failed");
        return;
    }
    std::string torrent_bytes = "d4:info" + raw + "e";
    on_metadata_complete(t, raw, torrent_bytes, now);
}

void BtEngine::Impl::on_metadata_complete(Torrent& t, const std::string& /*info_raw*/,
                                          const std::string& torrent_bytes, int64_t now) {
    TorrentMeta meta;
    std::string perr;
    if (!parse_torrent_meta(torrent_bytes, meta, &perr)) {
        set_error(t, kErrParse, "magnet metadata parse failed: " + perr);
        return;
    }
    if (!(meta.info_hash == t.hash)) {
        set_error(t, kErrParse, "magnet metadata infohash mismatch");
        return;
    }
    if (meta.piece_count() <= 0) {
        set_error(t, kErrParse, "magnet metadata has no pieces");
        return;
    }
    bool persist = persistent() && !bt_dir.empty();
    bool verify = cfg.verify_on_add;
    t.metadata = MetadataFetch();
    t.meta = std::make_unique<TorrentMeta>(std::move(meta));
    t.torrent_bytes = torrent_bytes;
    t.total_bytes = t.meta->total_size;
    int piece_count = t.meta->piece_count();
    t.have.assign(static_cast<size_t>(piece_count), false);
    t.have_count = 0;
    t.done_bytes = 0;
    t.active_pieces.clear();
    t.endgame = false;
    t.speed_init = false;
    for (const std::string& url : t.meta->announce_urls) add_tracker(t, url);
    t.storage = std::make_unique<Storage>();
    std::string serr;
    if (!t.storage->open(*t.meta, t.save_dir, &serr)) {
        set_error(t, kErrIo, "storage open failed: " + serr);
        return;
    }
    for (auto& slot : t.peers) {
        if (slot->peer) slot->peer->adopt_piece_count(piece_count);
    }
    if (persist) save_cached_torrent(t.hash_hex, torrent_bytes);
    ResumeData resume;
    if (persist) load_resume(t, &resume);
    std::vector<int> claimed;
    if (resume.valid && static_cast<int>(resume.pieces.size()) == piece_count) {
        for (int i = 0; i < piece_count; ++i) {
            if (resume.pieces[static_cast<size_t>(i)]) claimed.push_back(i);
        }
    }
    if (verify && !claimed.empty()) {
        t.check_claims = claimed;
        t.checked = false;
    } else {
        t.checked = true;
        for (int index : claimed) {
            t.have[static_cast<size_t>(index)] = true;
            ++t.have_count;
            t.done_bytes += t.meta->piece_size(index);
        }
    }
    if (!t.started) {
        t.state = kStateIdle;
    } else if (!t.checked) {
        t.state = kStateChecking;
    } else {
        t.state = kStateDownloading;
        for (TrackerEntry& tr : t.trackers) {
            tr.next_event = kTrackerEventStarted;
            tr.next_announce_ms = 0;
        }
    }
    t.dirty = true;
    save_resume(t, now);
}

// ---------------- 状态工具 ----------------

void BtEngine::Impl::set_error(Torrent& t, int32_t code, const std::string& msg) {
    t.state = kStateError;
    t.error_code = code;
    t.error_msg = msg;
    t.down_speed = 0;
    t.dirty = true;
}

void BtEngine::Impl::enforce_idle_state(Torrent& t) {
    bool active = (t.state == kStateDownloading || t.state == kStateMetadata ||
                   t.state == kStateChecking);
    // 做种模式：已完成的任务保持 peer 连接，继续上传/保活；暂停/停止时 started=false 会落到下面关闭。
    bool seeding = (t.state == kStateCompleted && cfg.enable_upload && t.started);
    if (active || seeding) {
        if (seeding && !t.active_pieces.empty()) clear_active_pieces(t);
        if (seeding) t.down_speed = 0;
        return;
    }
    if (!t.peers.empty()) close_all_peers(t);
    if (!t.active_pieces.empty()) clear_active_pieces(t);
    t.endgame = false;
    if (!t.metadata.in_flight.empty()) t.metadata.in_flight.clear();
    if (t.state == kStateCompleted || t.state == kStateError) t.down_speed = 0;
}

void BtEngine::Impl::run_checking(Torrent& t, int64_t now) {
    if (!t.meta || !t.storage) {
        t.checked = true;
        t.state = t.started ? kStateDownloading : kStateIdle;
        return;
    }
    int64_t started_at = now_ms();
    int budget = 16;
    while (t.check_pos < t.check_claims.size() && budget > 0) {
        int index = t.check_claims[t.check_pos++];
        --budget;
        if (index < 0 || index >= t.meta->piece_count()) continue;
        std::string verr;
        bool ok = t.storage->verify_piece(index, &verr);
        if (ok && !t.have[static_cast<size_t>(index)]) {
            t.have[static_cast<size_t>(index)] = true;
            ++t.have_count;
            t.done_bytes += t.meta->piece_size(index);
        }
        if (now_ms() - started_at > 60) break;
    }
    if (t.check_pos < t.check_claims.size()) return;
    t.checked = true;
    t.dirty = true;
    save_resume(t, now);
    if (!t.started) {
        t.state = kStateIdle;
    } else if (!t.meta) {
        t.state = kStateMetadata;
    } else {
        t.state = kStateDownloading;
        for (TrackerEntry& tr : t.trackers) {
            tr.next_event = kTrackerEventStarted;
            tr.next_announce_ms = 0;
        }
    }
    if (t.have_count >= t.meta->piece_count()) {
        t.state = kStateCompleted;
        t.completed_ms = now;
        save_resume(t, now);
    }
}

void BtEngine::Impl::update_speed(Torrent& t, int64_t now) {
    if (!t.speed_init) {
        t.speed_init = true;
        t.speed_mark_bytes = t.downloaded_bytes;
        t.speed_mark_ms = now;
    } else {
        int64_t dt = now - t.speed_mark_ms;
        if (dt >= 1000) {
            int64_t delta = t.downloaded_bytes - t.speed_mark_bytes;
            if (delta < 0) delta = 0;
            t.down_speed = delta * 1000 / dt;
            t.speed_mark_bytes = t.downloaded_bytes;
            t.speed_mark_ms = now;
        }
    }
    if (!t.up_speed_init) {
        t.up_speed_init = true;
        t.up_mark_bytes = t.uploaded_bytes;
        t.up_mark_ms = now;
        return;
    }
    int64_t udt = now - t.up_mark_ms;
    if (udt < 1000) return;
    int64_t udelta = t.uploaded_bytes - t.up_mark_bytes;
    if (udelta < 0) udelta = 0;
    t.up_speed = udelta * 1000 / udt;
    t.up_mark_bytes = t.uploaded_bytes;
    t.up_mark_ms = now;
}

void BtEngine::Impl::maybe_save(Torrent& t, int64_t now) {
    if (!persistent() || !t.dirty) return;
    if (now - t.last_save_ms < kSaveIntervalMs) return;
    save_resume(t, now);
}

void BtEngine::Impl::refill_tokens(int64_t now) {
    if (cfg.download_limit <= 0) {
        tokens = 0.0;
        token_ms = now;
        return;
    }
    double cap = static_cast<double>(cfg.download_limit > kBlockSize ? cfg.download_limit
                                                                    : kBlockSize);
    if (token_ms == 0) {
        tokens = cap;
        token_ms = now;
        return;
    }
    double dt = static_cast<double>(now - token_ms) / 1000.0;
    if (dt < 0) dt = 0;
    tokens += static_cast<double>(cfg.download_limit) * dt;
    if (tokens > cap) tokens = cap;
    token_ms = now;
}

// ---------------- peer 事件与 select 循环 ----------------

void BtEngine::Impl::handle_peer_event(Torrent& t, PeerSlot& slot, const PeerEvent& ev,
                                       int64_t now) {
    switch (ev.type) {
        case PeerEventType::kConnected:
            break;
        case PeerEventType::kHandshaken:
            if (!slot.inbound && !slot.interested_sent) {
                slot.peer->send_interest();
                slot.interested_sent = true;
            }
            // 做种：握手完成后尽早把我们的位图发过去，对端才有依据发 request。
            if (cfg.enable_upload && t.meta && !slot.bitfield_sent && t.have_count > 0) {
                slot.peer->send_bitfield(t.have, t.meta->piece_count());
                slot.bitfield_sent = true;
            }
            break;
        case PeerEventType::kExtHandshake:
            if (t.is_magnet && !t.meta && slot.peer->ut_metadata_id() != 0) {
                init_metadata_fetch(t, slot.peer->metadata_size());
            }
            if (slot.peer->remote_supports_pex()) slot.next_pex_ms = 0;  // 尽快推一轮 PEX
            break;
        case PeerEventType::kBitfield:
        case PeerEventType::kHave:
            break;
        case PeerEventType::kChoke:
            for (const PeerSlot::Outstanding& obs : slot.outstanding) {
                release_assignment(t, obs.index, obs.offset, slot.uid);
            }
            slot.outstanding.clear();
            break;
        case PeerEventType::kUnchoke:
            break;
        case PeerEventType::kPiece:
            handle_piece_block(t, slot, ev, now);
            break;
        case PeerEventType::kMetaPiece:
            handle_meta_piece(t, slot, ev, now);
            break;
        case PeerEventType::kMetaReject: {
            std::map<int, int>::iterator it = t.metadata.in_flight.find(ev.index);
            if (it != t.metadata.in_flight.end()) t.metadata.in_flight.erase(it);
            if (t.metadata.active) t.metadata.retry_after_ms = now + 2000;
            break;
        }
        case PeerEventType::kPex: {
            // BEP11：对端告诉我们的新/失效 peer。只做去重与容量保护，不信任其可用性。
            for (const PeerAddr& addr : ev.added_peers) {
                if (!slot.peer) break;
                if (addr == slot.peer->addr()) continue;
                add_known_peer(t, addr);
            }
            for (const PeerAddr& addr : ev.dropped_peers) {
                if (has_peer_connection(t, addr)) continue;
                t.known_peers.erase(addr);
            }
            break;
        }
        case PeerEventType::kInterested:
            if (cfg.enable_upload && t.meta && t.have_count > 0) {
                if (!slot.upload_unchoked) {
                    slot.peer->send_unchoke();
                    slot.upload_unchoked = true;
                }
            } else {
                slot.peer->send_choke();  // 不提供上传时不空占对端等待
            }
            break;
        case PeerEventType::kNotInterested:
            if (slot.upload_unchoked) {
                slot.peer->send_choke();
                slot.upload_unchoked = false;
                slot.upload_pending.clear();
            }
            break;
        case PeerEventType::kRequest:
            if (cfg.enable_upload && slot.upload_unchoked && t.meta &&
                ev.index >= 0 && ev.index < t.meta->piece_count() &&
                t.have[static_cast<size_t>(ev.index)] && ev.offset >= 0 &&
                ev.total_size > 0 &&
                ev.offset + ev.total_size <= t.meta->piece_size(ev.index) &&
                slot.upload_pending.size() < kMaxUploadPendingPerPeer) {
                UploadRequest req;
                req.index = ev.index;
                req.offset = static_cast<int32_t>(ev.offset);
                req.length = static_cast<int32_t>(ev.total_size);
                slot.upload_pending.push_back(req);
            }
            break;
        default:
            break;
    }
}

void BtEngine::Impl::handle_peers(Torrent& t, int64_t now) {
    for (auto& slot_ptr : t.peers) {
        PeerSlot& slot = *slot_ptr;
        if (slot.drop) continue;
        std::vector<PeerEvent> events = slot.peer->take_events();
        for (const PeerEvent& ev : events) {
            if (ev.type == PeerEventType::kError) {
                slot.drop = true;
                break;
            }
            handle_peer_event(t, slot, ev, now);
            if (slot.drop) break;
        }
        if (slot.drop) continue;
        slot.peer->tick(now);
        if (slot.peer->fatal() || !slot.peer->socket_valid()) {
            slot.drop = true;
            continue;
        }
        if (!slot.peer->timeout_error(now).empty()) {
            slot.drop = true;
            continue;
        }
        maybe_send_pex(t, slot, now);
        if (t.state == kStateDownloading) expire_slot_requests(t, slot, now);
    }
    if (!t.pending_drops.empty()) {
        std::set<int> drop_uids(t.pending_drops.begin(), t.pending_drops.end());
        for (auto& slot : t.peers) {
            if (drop_uids.count(slot->uid) != 0) slot->drop = true;
        }
        t.pending_drops.clear();
    }
    for (size_t i = 0; i < t.peers.size();) {
        if (t.peers[i]->drop) {
            remove_peer(t, i, now);
        } else {
            ++i;
        }
    }
}

void BtEngine::Impl::handle_removes(int64_t now) {
    for (auto it = torrents.begin(); it != torrents.end();) {
        Torrent& t = *it->second;
        if (!t.remove_pending) {
            ++it;
            continue;
        }
        close_all_peers(t);
        clear_active_pieces(t);
        std::string derr;
        bool ok = true;
        if (t.delete_files_on_remove && t.storage) {
            ok = t.storage->delete_files(&derr);
        }
        t.storage.reset();
        delete_resume_files(t.hash_hex, t.delete_files_on_remove);
        std::shared_ptr<RemoveJob> job = t.remove_job;
        torrents.erase(it++);
        if (job) {
            {
                std::lock_guard<std::mutex> lock(job->mu);
                job->done = true;
                job->ok = ok;
                job->err = derr;
            }
            job->cv.notify_all();
        }
        (void)now;
    }
}

void BtEngine::Impl::worker_main() {
    std::unique_lock<std::mutex> lock(mu);
    while (!stop.load(std::memory_order_acquire)) {
        int64_t now = now_ms();
        reap_tracker_jobs(now);
        handle_removes(now);
        if (stop.load(std::memory_order_acquire)) break;
        fd_set read_set;
        fd_set write_set;
        FD_ZERO(&read_set);
        FD_ZERO(&write_set);
        SOCKET max_sock = INVALID_SOCKET;
        if (wake_recv != INVALID_SOCKET) {
            FD_SET(wake_recv, &read_set);
            max_sock = wake_recv;
        }
        if (listen_sock != INVALID_SOCKET) {
            FD_SET(listen_sock, &read_set);
            if (max_sock == INVALID_SOCKET || listen_sock > max_sock) max_sock = listen_sock;
        }
        for (auto& kv : torrents) {
            for (auto& slot : kv.second->peers) {
                if (!slot->peer) continue;
                SOCKET s = slot->peer->socket_handle();
                if (s == INVALID_SOCKET) continue;
                if (!slot->peer->connecting()) FD_SET(s, &read_set);
                if (slot->peer->wants_write()) FD_SET(s, &write_set);
                if (max_sock == INVALID_SOCKET || s > max_sock) max_sock = s;
            }
        }
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 100 * 1000;
        int selected = 0;
        lock.unlock();
        if (max_sock != INVALID_SOCKET) {
            selected = select(static_cast<int>(max_sock) + 1, &read_set, &write_set, nullptr, &tv);
        } else {
            sleep_ms(50);
        }
        lock.lock();
        if (stop.load(std::memory_order_acquire)) break;
        now = now_ms();
        if (wake_recv != INVALID_SOCKET && FD_ISSET(wake_recv, &read_set)) {
            char buffer[64];
            for (;;) {
                int n = recv(wake_recv, buffer, static_cast<int>(sizeof(buffer)), 0);
                if (n <= 0) break;
            }
        }
        if (listen_sock != INVALID_SOCKET && FD_ISSET(listen_sock, &read_set)) {
            accept_incoming(now);
        }
        process_incoming(now);
        if (selected > 0) {
            for (auto& kv : torrents) {
                for (auto& slot : kv.second->peers) {
                    if (!slot->peer) continue;
                    SOCKET s = slot->peer->socket_handle();
                    if (s == INVALID_SOCKET) continue;
                    if (FD_ISSET(s, &write_set)) slot->peer->on_writable(now);
                    if (slot->peer->socket_valid() && FD_ISSET(s, &read_set)) {
                        slot->peer->on_readable(now);
                    }
                }
            }
        }
        refill_tokens(now);
        refill_upload_tokens(now);
        int connect_budget = compute_connect_budget();
        for (auto& kv : torrents) {
            Torrent& t = *kv.second;
            if (t.remove_pending) continue;
            handle_peers(t, now);
            enforce_idle_state(t);
            maybe_serve_uploads(t, now);
            if (t.state == kStateChecking) run_checking(t, now);
            tick_trackers(t, now);
            if (t.state == kStateMetadata || t.state == kStateDownloading) {
                if (t.state == kStateMetadata) {
                    schedule_metadata(t, now);
                } else {
                    schedule_download(t, now);
                }
                maybe_dht_query(t, now);
                maybe_connect(t, now, &connect_budget);
            }
            update_speed(t, now);
            maybe_save(t, now);
        }
    }
    lock.unlock();
}

// ==== PART4 ====
// ---------------- BtEngine 门面：全部线程安全地转发到 Impl ----------------

BtEngine::BtEngine() : impl_(new Impl()) {}

BtEngine::~BtEngine() {
    delete impl_;
    impl_ = nullptr;
}

bool BtEngine::start(const EngineConfig& config, std::string* err) {
    return impl_ != nullptr && impl_->start(config, err);
}

void BtEngine::shutdown() {
    if (impl_ != nullptr) impl_->shutdown();
}

int BtEngine::add_torrent_file(const std::string& torrent_path_utf8,
                               const std::string& save_dir_utf8, bool start_paused,
                               std::string* err) {
    if (impl_ == nullptr) {
        if (err != nullptr) *err = "engine not initialized";
        return -1;
    }
    return impl_->add_torrent_file(torrent_path_utf8, save_dir_utf8, start_paused, err);
}

int BtEngine::add_magnet(const std::string& magnet_utf8, const std::string& save_dir_utf8,
                         bool start_paused, std::string* err) {
    if (impl_ == nullptr) {
        if (err != nullptr) *err = "engine not initialized";
        return -1;
    }
    return impl_->add_magnet(magnet_utf8, save_dir_utf8, start_paused, err);
}

bool BtEngine::start_torrent(int id, std::string* err) {
    return impl_ != nullptr && impl_->start_torrent(id, err);
}

bool BtEngine::pause_torrent(int id, std::string* err) {
    return impl_ != nullptr && impl_->pause_torrent(id, err);
}

bool BtEngine::stop_torrent(int id, std::string* err) {
    return impl_ != nullptr && impl_->stop_torrent(id, err);
}

bool BtEngine::remove_torrent(int id, bool delete_files, std::string* err) {
    return impl_ != nullptr && impl_->remove_torrent(id, delete_files, err);
}

bool BtEngine::get_status(int id, TorrentStatus* out, std::string* err) {
    return impl_ != nullptr && impl_->get_status(id, out, err);
}

std::string BtEngine::info_json(int id) {
    return impl_ != nullptr ? impl_->info_json(id) : std::string();
}

bool BtEngine::torrent_file_bytes(int id, std::string* out) {
    return impl_ != nullptr && impl_->torrent_file_bytes(id, out);
}

bool BtEngine::set_limits(int64_t download_bytes_per_sec, int64_t upload_bytes_per_sec,
                          std::string* err) {
    return impl_ != nullptr &&
           impl_->set_limits(download_bytes_per_sec, upload_bytes_per_sec, err);
}

}  // namespace fastbt

