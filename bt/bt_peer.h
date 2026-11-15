#pragma once
// fastbt — peer wire（TCP，下载端）：握手、choke/interest、have/bitfield、
// request/piece/cancel、BEP10 扩展握手、BEP9 ut_metadata 客户端。
// 本层只负责协议编解码与非阻塞收发缓冲；调度、校验、peer 生命周期在 engine。

#include "bt_common.h"

#include <string>
#include <vector>

namespace fastbt {

enum class PeerEventType {
    kConnected,     // TCP connect 完成
    kHandshaken,    // 对端握手通过
    kExtHandshake,  // BEP10 扩展握手
    kBitfield,
    kHave,
    kChoke,
    kUnchoke,
    kInterested,    // 对端对我们感兴趣（做种时据此 unchoke）
    kNotInterested,
    kRequest,       // 对端请求我们上传一个块：index / offset，total_size=长度
    kPiece,         // index + offset + data（块）
    kMetaPiece,     // BEP9 元数据分片：index=片号, data=片段
    kMetaReject,
    kPex,           // BEP11 ut_pex：对端发来新增/失效 peer 列表
    kError,         // 协议/IO 错误（随后应断开）
};

// peer TCP 连接代理：SOCKS5（无认证）或 HTTP CONNECT；kNone = 直连。
// tracker 仍按原逻辑使用 HTTP(S) 代理，二者互不影响。
enum class ProxyType { kNone = 0, kSocks5 = 1, kHttpConnect = 2 };

struct ProxyConfig {
    ProxyType type = ProxyType::kNone;
    PeerAddr addr{};
    bool enabled() const { return type != ProxyType::kNone && addr.valid(); }
};

struct PeerEvent {
    PeerEventType type = PeerEventType::kError;
    int index = -1;
    int64_t offset = 0;
    int64_t total_size = 0;  // BEP9 ut_metadata data 消息里的 total_size（可能为 0）
    std::string data;
    std::string err;
    std::vector<PeerAddr> added_peers;    // BEP11 ut_pex：对端告诉我们的新 peer
    std::vector<PeerAddr> dropped_peers;  // BEP11 ut_pex：对端说已失效的 peer
};

class Peer {
public:
    Peer();
    ~Peer();

    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;

    // 发起非阻塞 connect；必须先 configure()。失败返回 false 并写 *err。
    bool connect_async(const PeerAddr& addr, int64_t now_ms, std::string* err);
    void close();
    bool closed() const { return closed_; }
    bool socket_valid() const { return sock_ != INVALID_SOCKET; }
    bool connecting() const { return connecting_; }
    bool handshaked() const { return handshaked_; }
    bool fatal() const { return fatal_; }
    const std::string& fatal_error() const { return fatal_error_; }

    // connect 前配置：infohash / 本机 peer id（20 字节）/ 分片数。
    void configure(const Sha1Digest& info_hash, const std::string& peer_id, int piece_count);
    // connect 前配置代理；不调用或 kNone 表示直连。必须在 connect_async 前调用。
    void set_proxy(const ProxyConfig& proxy) { proxy_ = proxy; }
    // 做种入站：socket 已 accept 好；调用方随后用 feed_bytes() 喂入对端握手字节。
    bool adopt_socket(SOCKET sock, int64_t now_ms);
    // 把已读到的字节塞进接收缓冲（配合 adopt_socket 处理入站握手）。
    void feed_bytes(const void* data, size_t len);

    SOCKET socket_handle() const { return sock_; }
    bool wants_write() const;

    void on_writable(int64_t now_ms);
    void on_readable(int64_t now_ms);
    // 每 tick 调用：keepalive / 刷新发送缓冲。
    void tick(int64_t now_ms);
    // connect/handshake/读空闲超时检查；非空表示应断开。
    std::string timeout_error(int64_t now_ms) const;

    std::vector<PeerEvent> take_events();

    // 协议动作（只入队，不直接写 socket）。
    void send_interest();
    void send_request(int index, int32_t offset, int32_t length);
    void send_cancel(int index, int32_t offset, int32_t length);
    void send_extension_handshake();
    void request_metadata_piece(int piece);
    void send_metadata_reject(int piece);
    // BEP11 PEX：向对端推送一组新增/失效 peer；对端不支持时静默忽略。
    void send_pex(const std::vector<PeerAddr>& added, const std::vector<PeerAddr>& dropped);
    // 做种上传：位图 / unchoke / 发送分片块 / have 通告。
    void send_bitfield(const std::vector<bool>& have, int piece_count);
    void send_unchoke();
    void send_choke();
    void send_have(int index);
    void send_piece(int index, int32_t offset, const std::string& block);

    // 查询
    const PeerAddr& addr() const { return addr_; }
    std::string remote_id_hex() const;
    bool remote_supports_ext() const { return remote_ext_; }
    bool ext_handshake_seen() const { return ext_handshake_seen_; }
    int ut_metadata_id() const { return remote_ut_metadata_; }  // 0 = 不支持
    int64_t metadata_size() const { return remote_metadata_size_; }
    bool remote_supports_pex() const { return remote_ut_pex_ != 0; }
    int ut_pex_id() const { return remote_ut_pex_; }  // 0 = 不支持
    // 磁力：元数据到手后补设分片数，并消化握手阶段暂存的 bitfield/have。
    void adopt_piece_count(int piece_count);

    bool choked() const { return choked_; }
    bool bitfield_known() const { return bitfield_seen_; }
    bool has_piece(int index) const;
    int pieces_have() const { return pieces_have_; }
    int piece_count() const { return piece_count_; }
    int64_t bytes_recv() const { return bytes_recv_; }
    int64_t bytes_sent() const { return bytes_sent_; }
    int64_t last_recv_ms() const { return last_recv_ms_; }
    int64_t last_send_ms() const { return last_send_ms_; }

private:
    void send_handshake();
    void append_message(uint8_t id, const std::string& payload);
    void append_bytes(const void* data, size_t len);
    void flush_send_buffer();
    bool parse_available(int64_t now_ms);
    void handle_message(uint8_t id, const char* payload, size_t len);
    void handle_extended(const char* payload, size_t len);
    void handle_ext_handshake(const char* payload, size_t len);
    void handle_pex(const char* payload, size_t len);
    void start_proxy_handshake();
    bool pump_proxy();
    void finish_proxy_tunnel();
    void set_fatal(const std::string& err);
    void emit(const PeerEvent& ev) { events_.push_back(ev); }
    void emit_error(const std::string& err);

    SOCKET sock_ = INVALID_SOCKET;
    PeerAddr addr_{};
    ProxyConfig proxy_{};
    int proxy_state_ = 0;  // 0=直连/已完成，1=代理 TCP，2=SOCKS5 greeting，3=SOCKS5 connect，4=HTTP CONNECT
    std::string proxy_buf_;
    Sha1Digest info_hash_{};
    std::string peer_id_;
    int piece_count_ = 0;

    bool connecting_ = false;
    bool handshaked_ = false;
    bool closed_ = false;
    bool fatal_ = false;
    std::string fatal_error_;

    std::string in_;
    size_t in_pos_ = 0;
    std::string out_;
    size_t out_pos_ = 0;

    int64_t created_ms_ = 0;
    int64_t last_recv_ms_ = 0;
    int64_t last_send_ms_ = 0;

    bool we_sent_handshake_ = false;
    bool ext_sent_ = false;
    bool ext_handshake_seen_ = false;
    bool remote_ext_ = false;
    int remote_ut_metadata_ = 0;
    int remote_ut_pex_ = 0;
    int64_t remote_metadata_size_ = 0;
    std::string remote_id_;

    bool choked_ = true;
    bool bitfield_seen_ = false;
    std::vector<uint8_t> pieces_;  // 1 字节/片 0/1
    int pieces_have_ = 0;
    std::string pending_bitfield_;   // 分片数未知时暂存
    std::vector<int> pending_haves_;  // 分片数未知时暂存

    int64_t bytes_recv_ = 0;
    int64_t bytes_sent_ = 0;

    std::vector<PeerEvent> events_;
};

}  // namespace fastbt
