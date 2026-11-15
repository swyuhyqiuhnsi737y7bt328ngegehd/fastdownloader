// fastbt — peer wire 协议实现（非阻塞 TCP + 消息编解码 + BEP10/BEP9）。
#include "bt_peer.h"

#include "bt_bencode.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace fastbt {
namespace {

constexpr int kHandshakeLen = 68;
constexpr size_t kMaxMessageLen = 1024 * 1024;
constexpr size_t kMaxInBuffer = 4 * 1024 * 1024;
constexpr size_t kMaxOutBuffer = 8 * 1024 * 1024;
constexpr int64_t kConnectTimeoutMs = 15000;
constexpr int64_t kHandshakeTimeoutMs = 25000;
constexpr int64_t kIdleTimeoutMs = 150000;
constexpr int64_t kKeepaliveMs = 110000;
constexpr size_t kRecvChunk = 32768;
constexpr int kMaxPieceBlock = 16384;
// 本端在 BEP10 扩展握手里通告的扩展 ID（对端发消息给我们时使用）。
constexpr int kLocalUtMetadataId = 1;
constexpr int kLocalUtPexId = 2;
constexpr size_t kMaxPexPeers = 50;  // BEP11 建议单条消息最多 50 个 peer
enum ProxyState {
    kProxyNone = 0,
    kProxyTcp = 1,
    kProxySocksGreeting = 2,
    kProxySocksConnect = 3,
    kProxyHttpConnect = 4,
};
constexpr size_t kMaxProxyHandshake = 64 * 1024;

uint32_t be32(const char* p) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(p[0])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(p[3]));
}
void put_be32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>(v & 0xFF));
}

std::string win_socket_error_text(int code) {
    return "socket error " + std::to_string(code);
}

// 解析一个完整 bencode value（允许 dict 之后跟原始数据，返回消耗字节数）。
bool parse_prefix_value(const char* p, size_t n, size_t& off, BValue& out, int depth) {
    if (depth > 32 || off >= n) return false;
    size_t start = off;
    char c = p[off];
    if (c == 'i') {
        ++off;
        size_t begin = off;
        if (off < n && p[off] == '-') ++off;
        size_t digits = off;
        while (off < n && p[off] >= '0' && p[off] <= '9') ++off;
        if (off == digits || off >= n || p[off] != 'e') return false;
        if (off - begin > 19) return false;
        std::string num(p + begin, off - begin);
        out.type = BType::kInt;
        out.int_value = static_cast<int64_t>(std::strtoll(num.c_str(), nullptr, 10));
        ++off;
    } else if (c >= '0' && c <= '9') {
        size_t len = 0;
        while (off < n && p[off] >= '0' && p[off] <= '9') {
            len = len * 10 + static_cast<size_t>(p[off] - '0');
            if (len > kMaxInBuffer) return false;
            ++off;
        }
        if (off >= n || p[off] != ':') return false;
        ++off;
        if (off + len > n) return false;
        out.type = BType::kString;
        out.str.assign(p + off, len);
        off += len;
    } else if (c == 'l') {
        ++off;
        out.type = BType::kList;
        while (true) {
            if (off >= n) return false;
            if (p[off] == 'e') {
                ++off;
                break;
            }
            BValue child;
            if (!parse_prefix_value(p, n, off, child, depth + 1)) return false;
            out.list.push_back(std::move(child));
        }
    } else if (c == 'd') {
        ++off;
        out.type = BType::kDict;
        while (true) {
            if (off >= n) return false;
            if (p[off] == 'e') {
                ++off;
                break;
            }
            BValue key;
            if (!parse_prefix_value(p, n, off, key, depth + 1)) return false;
            if (!key.is_string()) return false;
            BValue value;
            if (!parse_prefix_value(p, n, off, value, depth + 1)) return false;
            out.dict.emplace_back(std::move(key.str), std::move(value));
        }
    } else {
        return false;
    }
    out.raw_begin = start;
    out.raw_end = off;
    return true;
}

}  // namespace

Peer::Peer() = default;

Peer::~Peer() { close(); }

void Peer::configure(const Sha1Digest& info_hash, const std::string& peer_id, int piece_count) {
    info_hash_ = info_hash;
    peer_id_ = peer_id;
    if (peer_id_.size() > 20) peer_id_.resize(20);
    while (peer_id_.size() < 20) peer_id_.push_back('\0');
    piece_count_ = piece_count > 0 ? piece_count : 0;
}

bool Peer::connect_async(const PeerAddr& addr, int64_t now_ms, std::string* err) {
    if (!addr.valid()) {
        if (err != nullptr) *err = "invalid peer address";
        return false;
    }
    if (sock_ != INVALID_SOCKET) {
        if (err != nullptr) *err = "peer already has a socket";
        return false;
    }
    addr_ = addr;
    created_ms_ = now_ms;
    last_recv_ms_ = now_ms;
    last_send_ms_ = now_ms;
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        if (err != nullptr) *err = win_socket_error_text(WSAGetLastError());
        return false;
    }
    u_long nonblock = 1;
    if (ioctlsocket(s, FIONBIO, &nonblock) == SOCKET_ERROR) {
        if (err != nullptr) *err = win_socket_error_text(WSAGetLastError());
        closesocket(s);
        return false;
    }
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
               sizeof(nodelay));
    int rcvbuf = 256 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));
    const bool via_proxy = proxy_.enabled();
    const PeerAddr connect_addr = via_proxy ? proxy_.addr : addr;
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = connect_addr.ip;
    sa.sin_port = htons(connect_addr.port);
    int rc = ::connect(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa));
    if (rc == 0) {
        sock_ = s;
        connecting_ = false;
        if (via_proxy) {
            proxy_state_ = kProxyTcp;
            start_proxy_handshake();
            return true;
        }
        PeerEvent ev;
        ev.type = PeerEventType::kConnected;
        emit(ev);
        send_handshake();
        flush_send_buffer();
        return true;
    }
    int code = WSAGetLastError();
    if (code != WSAEWOULDBLOCK) {
        if (err != nullptr) *err = win_socket_error_text(code);
        closesocket(s);
        return false;
    }
    sock_ = s;
    connecting_ = true;
    proxy_state_ = via_proxy ? kProxyTcp : kProxyNone;
    return true;
}

bool Peer::adopt_socket(SOCKET sock, int64_t now_ms) {
    if (sock == INVALID_SOCKET || sock_ != INVALID_SOCKET) return false;
    sock_ = sock;
    connecting_ = false;
    closed_ = false;
    fatal_ = false;
    created_ms_ = now_ms;
    last_recv_ms_ = now_ms;
    last_send_ms_ = now_ms;
    send_handshake();
    flush_send_buffer();
    return true;
}

void Peer::feed_bytes(const void* data, size_t len) {
    if (sock_ == INVALID_SOCKET || data == nullptr || len == 0) return;
    if (in_.size() + len > kMaxInBuffer) {
        set_fatal("receive buffer overflow");
        return;
    }
    in_.append(static_cast<const char*>(data), len);
}

void Peer::close() {
    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
    closed_ = true;
    connecting_ = false;
    proxy_state_ = kProxyNone;
    proxy_buf_.clear();
    in_.clear();
    in_pos_ = 0;
    out_.clear();
    out_pos_ = 0;
}

bool Peer::wants_write() const {
    if (sock_ == INVALID_SOCKET) return false;
    return connecting_ || out_pos_ < out_.size();
}

void Peer::append_bytes(const void* data, size_t len) {
    if (sock_ == INVALID_SOCKET || len == 0) return;
    out_.append(static_cast<const char*>(data), len);
    if (out_.size() - out_pos_ > kMaxOutBuffer) {
        set_fatal("send buffer overflow");
    }
}

void Peer::append_message(uint8_t id, const std::string& payload) {
    std::string frame;
    frame.reserve(4 + 1 + payload.size());
    put_be32(frame, static_cast<uint32_t>(payload.size() + 1));
    frame.push_back(static_cast<char>(id));
    frame.append(payload);
    append_bytes(frame.data(), frame.size());
}

void Peer::send_handshake() {
    if (sock_ == INVALID_SOCKET || we_sent_handshake_) return;
    std::string hs;
    hs.reserve(kHandshakeLen);
    hs.push_back(static_cast<char>(19));
    hs.append("BitTorrent protocol");
    uint8_t reserved[8] = {0, 0, 0, 0, 0, 0x10, 0, 0};  // BEP10 extension protocol
    hs.append(reinterpret_cast<const char*>(reserved), 8);
    hs.append(reinterpret_cast<const char*>(info_hash_.data()), info_hash_.size());
    hs.append(peer_id_.data(), 20);
    we_sent_handshake_ = true;
    append_bytes(hs.data(), hs.size());
}

void Peer::flush_send_buffer() {
    if (sock_ == INVALID_SOCKET) return;
    while (out_pos_ < out_.size()) {
        size_t remaining = out_.size() - out_pos_;
        int n = ::send(sock_, out_.data() + out_pos_, static_cast<int>(remaining), 0);
        if (n == SOCKET_ERROR) {
            int code = WSAGetLastError();
            if (code == WSAEWOULDBLOCK) break;
            set_fatal("send failed: " + win_socket_error_text(code));
            return;
        }
        if (n <= 0) break;
        out_pos_ += static_cast<size_t>(n);
        bytes_sent_ += n;
        last_send_ms_ = now_ms();
    }
    if (out_pos_ >= out_.size()) {
        out_.clear();
        out_pos_ = 0;
    } else if (out_pos_ > 256 * 1024) {
        out_.erase(0, out_pos_);
        out_pos_ = 0;
    }
}

void Peer::set_fatal(const std::string& err) {
    if (fatal_) return;
    fatal_ = true;
    fatal_error_ = err;
    emit_error(err);
    close();
}

void Peer::emit_error(const std::string& err) {
    PeerEvent ev;
    ev.type = PeerEventType::kError;
    ev.err = err;
    events_.push_back(std::move(ev));
}

void Peer::on_writable(int64_t /*now_ms*/) {
    if (sock_ == INVALID_SOCKET) return;
    if (connecting_) {
        int so_error = 0;
        int len = static_cast<int>(sizeof(so_error));
        if (getsockopt(sock_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &len) ==
            SOCKET_ERROR) {
            set_fatal("getsockopt: " + win_socket_error_text(WSAGetLastError()));
            return;
        }
        if (so_error != 0) {
            set_fatal("connect failed: " + win_socket_error_text(so_error));
            return;
        }
        connecting_ = false;
        if (proxy_.enabled()) {
            start_proxy_handshake();
        } else {
            PeerEvent ev;
            ev.type = PeerEventType::kConnected;
            emit(ev);
            send_handshake();
        }
    }
    flush_send_buffer();
}

void Peer::on_readable(int64_t now_ms) {
    if (sock_ == INVALID_SOCKET) return;
    if (proxy_state_ != kProxyNone) {
        if (!pump_proxy()) return;
        if (proxy_state_ != kProxyNone) return;
    }
    char buffer[kRecvChunk];
    size_t total_read = 0;
    for (;;) {
        int n = ::recv(sock_, buffer, static_cast<int>(sizeof(buffer)), 0);
        if (n == 0) {
            set_fatal("connection closed by peer");
            return;
        }
        if (n == SOCKET_ERROR) {
            int code = WSAGetLastError();
            if (code == WSAEWOULDBLOCK) break;
            set_fatal("recv failed: " + win_socket_error_text(code));
            return;
        }
        bytes_recv_ += n;
        last_recv_ms_ = now_ms;
        in_.append(buffer, static_cast<size_t>(n));
        total_read += static_cast<size_t>(n);
        if (in_.size() > kMaxInBuffer) {
            set_fatal("receive buffer overflow");
            return;
        }
        if (total_read >= 512 * 1024) break;
    }
    if (fatal_) return;
    parse_available(now_ms);
}

bool Peer::parse_available(int64_t /*now_ms*/) {
    if (!handshaked_) {
        size_t available = in_.size() - in_pos_;
        if (available < 1) return true;
        uint8_t pstrlen = static_cast<uint8_t>(in_[in_pos_]);
        if (pstrlen != 19) {
            set_fatal("invalid handshake pstrlen");
            return false;
        }
        if (available < static_cast<size_t>(kHandshakeLen)) return true;
        const char* p = in_.data() + in_pos_;
        if (std::memcmp(p + 1, "BitTorrent protocol", 19) != 0) {
            set_fatal("invalid handshake protocol string");
            return false;
        }
        Sha1Digest remote_hash{};
        std::memcpy(remote_hash.data(), p + 28, 20);
        if (remote_hash != info_hash_) {
            set_fatal("handshake infohash mismatch");
            return false;
        }
        remote_ext_ = (static_cast<uint8_t>(p[25]) & 0x10) != 0;
        remote_id_.assign(p + 48, 20);
        in_pos_ += static_cast<size_t>(kHandshakeLen);
        handshaked_ = true;
        PeerEvent ev;
        ev.type = PeerEventType::kHandshaken;
        emit(ev);
        if (remote_ext_ && !ext_sent_) send_extension_handshake();
    }
    while (true) {
        size_t available = in_.size() - in_pos_;
        if (available < 4) break;
        const char* base = in_.data() + in_pos_;
        uint32_t len = be32(base);
        if (len > kMaxMessageLen) {
            set_fatal("message too large");
            return false;
        }
        if (available < 4 + static_cast<size_t>(len)) break;
        if (len == 0) {
            in_pos_ += 4;  // keepalive
            continue;
        }
        uint8_t id = static_cast<uint8_t>(base[4]);
        handle_message(id, base + 5, static_cast<size_t>(len) - 1);
        in_pos_ += 4 + static_cast<size_t>(len);
        if (fatal_) return false;
    }
    if (in_pos_ > 65536) {
        in_.erase(0, in_pos_);
        in_pos_ = 0;
    }
    return true;
}

void Peer::handle_message(uint8_t id, const char* payload, size_t len) {
    switch (id) {
        case 0: {  // choke
            choked_ = true;
            PeerEvent ev;
            ev.type = PeerEventType::kChoke;
            emit(ev);
            break;
        }
        case 1: {  // unchoke
            choked_ = false;
            PeerEvent ev;
            ev.type = PeerEventType::kUnchoke;
            emit(ev);
            break;
        }
        case 2: {  // interested：做种时据此决定是否 unchoke
            PeerEvent ev;
            ev.type = PeerEventType::kInterested;
            emit(ev);
            break;
        }
        case 3: {  // not interested
            PeerEvent ev;
            ev.type = PeerEventType::kNotInterested;
            emit(ev);
            break;
        }
        case 4: {  // have
            if (len != 4) {
                set_fatal("invalid have message");
                return;
            }
            uint32_t index = be32(payload);
            PeerEvent ev;
            ev.type = PeerEventType::kHave;
            ev.index = static_cast<int>(index);
            if (piece_count_ > 0) {
                if (index >= static_cast<uint32_t>(piece_count_)) {
                    set_fatal("have index out of range");
                    return;
                }
                if (pieces_[index] == 0) {
                    pieces_[index] = 1;
                    ++pieces_have_;
                }
            } else {
                pending_haves_.push_back(static_cast<int>(index));
            }
            emit(ev);
            break;
        }
        case 5: {  // bitfield
            if (bitfield_seen_) {
                set_fatal("duplicate bitfield");
                return;
            }
            if (piece_count_ > 0) {
                size_t expected = (static_cast<size_t>(piece_count_) + 7) / 8;
                if (len != expected) {
                    set_fatal("invalid bitfield length");
                    return;
                }
                if (piece_count_ % 8 != 0) {
                    uint8_t mask = static_cast<uint8_t>(0xFF >> (piece_count_ % 8));
                    if ((static_cast<uint8_t>(payload[expected - 1]) & mask) != 0) {
                        set_fatal("invalid bitfield spare bits");
                        return;
                    }
                }
                // pieces_ 是"每分片 1 字节的 0/1 标记"，长度必须是 piece_count_，
                // 不能按 bitfield 的字节数 expected 分配（否则写入 i=expected..piece_count-1
                // 时会越界，heap 被踩坏，后续 Peer 析构时才以 heap corruption 形式炸出来）。
                pieces_.assign(static_cast<size_t>(piece_count_), 0);
                pieces_have_ = 0;
                for (int i = 0; i < piece_count_; ++i) {
                    if ((static_cast<uint8_t>(payload[i / 8]) & (0x80 >> (i % 8))) != 0) {
                        pieces_[static_cast<size_t>(i)] = 1;
                        ++pieces_have_;
                    }
                }
                bitfield_seen_ = true;
            } else {
                pending_bitfield_.assign(payload, len);
                bitfield_seen_ = true;
            }
            PeerEvent ev;
            ev.type = PeerEventType::kBitfield;
            emit(ev);
            break;
        }
        case 6: {  // request：对端请求我们上传一个块
            if (len < 12) {
                set_fatal("invalid request message");
                return;
            }
            uint32_t index = be32(payload);
            uint32_t offset = be32(payload + 4);
            uint32_t length = be32(payload + 8);
            if (length == 0 || length > static_cast<uint32_t>(kMaxPieceBlock)) return;
            PeerEvent ev;
            ev.type = PeerEventType::kRequest;
            ev.index = static_cast<int>(index);
            ev.offset = static_cast<int64_t>(offset);
            ev.total_size = static_cast<int64_t>(length);
            emit(ev);
            break;
        }
        case 8:  // cancel（上传按整片读，块级 cancel 直接忽略）
            break;
        case 7: {  // piece
            if (len < 8) {
                set_fatal("invalid piece message");
                return;
            }
            uint32_t index = be32(payload);
            uint32_t offset = be32(payload + 4);
            size_t block_len = len - 8;
            if (block_len == 0 || block_len > static_cast<size_t>(kMaxPieceBlock)) {
                set_fatal("invalid piece block length");
                return;
            }
            if (piece_count_ > 0 && index >= static_cast<uint32_t>(piece_count_)) {
                set_fatal("piece index out of range");
                return;
            }
            PeerEvent ev;
            ev.type = PeerEventType::kPiece;
            ev.index = static_cast<int>(index);
            ev.offset = static_cast<int64_t>(offset);
            ev.data.assign(payload + 8, block_len);
            emit(ev);
            break;
        }
        case 20: {  // BEP10 extended
            if (len < 1) {
                set_fatal("invalid extended message");
                return;
            }
            uint8_t ext_id = static_cast<uint8_t>(payload[0]);
            if (ext_id == 0) {
                handle_ext_handshake(payload + 1, len - 1);
            } else if (ext_id == kLocalUtMetadataId) {
                // 对端发来的扩展消息使用"我们在握手里通告的 ID"，不是对端自己的 ID。
                handle_extended(payload + 1, len - 1);
            } else if (ext_id == kLocalUtPexId) {
                handle_pex(payload + 1, len - 1);
            }
            break;
        }
        default:
            break;  // 未知消息按规范忽略
    }
}

void Peer::handle_ext_handshake(const char* payload, size_t len) {
    BValue root;
    std::string err;
    if (!bencode_parse(std::string(payload, len), root, &err) || !root.is_dict()) {
        set_fatal("invalid extension handshake");
        return;
    }
    remote_ut_metadata_ = 0;
    remote_ut_pex_ = 0;
    remote_metadata_size_ = 0;
    if (const BValue* m = root.find("m")) {
        if (m->is_dict()) {
            if (const BValue* ut = m->find("ut_metadata")) {
                if (ut->is_int() && ut->int_value > 0 && ut->int_value < 256) {
                    remote_ut_metadata_ = static_cast<int>(ut->int_value);
                }
            }
            if (const BValue* px = m->find("ut_pex")) {
                if (px->is_int() && px->int_value > 0 && px->int_value < 256) {
                    remote_ut_pex_ = static_cast<int>(px->int_value);
                }
            }
        }
    }
    if (const BValue* ms = root.find("metadata_size")) {
        if (ms->is_int() && ms->int_value > 0 && ms->int_value <= 32 * 1024 * 1024) {
            remote_metadata_size_ = ms->int_value;
        }
    }
    ext_handshake_seen_ = true;
    PeerEvent ev;
    ev.type = PeerEventType::kExtHandshake;
    emit(ev);
}

void Peer::handle_extended(const char* payload, size_t len) {
    size_t off = 0;
    BValue dict;
    if (!parse_prefix_value(payload, len, off, dict, 0) || !dict.is_dict()) {
        set_fatal("invalid ut_metadata message");
        return;
    }
    const BValue* msg_type = dict.find("msg_type");
    const BValue* piece = dict.find("piece");
    const BValue* total_size = dict.find("total_size");
    if (msg_type == nullptr || !msg_type->is_int() || piece == nullptr || !piece->is_int() ||
        piece->int_value < 0 || piece->int_value > 0x7FFFFFFF) {
        return;
    }
    int type = static_cast<int>(msg_type->int_value);
    int piece_index = static_cast<int>(piece->int_value);
    if (type == 1) {  // data：dict 后紧跟原始片段
        PeerEvent ev;
        ev.type = PeerEventType::kMetaPiece;
        ev.index = piece_index;
        if (total_size != nullptr && total_size->is_int() && total_size->int_value > 0) {
            ev.total_size = total_size->int_value;
        }
        ev.data.assign(payload + off, len - off);
        emit(ev);
    } else if (type == 2) {  // reject
        PeerEvent ev;
        ev.type = PeerEventType::kMetaReject;
        ev.index = piece_index;
        emit(ev);
    } else if (type == 0) {  // 对方反向请求元数据：我们是下载端，直接拒绝
        send_metadata_reject(piece_index);
    }
}

void Peer::handle_pex(const char* payload, size_t len) {
    BValue root;
    std::string err;
    if (!bencode_parse(std::string(payload, len), root, &err) || !root.is_dict()) {
        return;  // 非法/不完整 PEX：忽略即可，不因为一个扩展消息踢掉可用连接
    }
    PeerEvent ev;
    ev.type = PeerEventType::kPex;
    auto decode_compact = [](const BValue* value, std::vector<PeerAddr>* out) {
        if (value == nullptr || !value->is_string()) return;
        const std::string& data = value->str;
        size_t count = data.size() / 6;
        if (count > kMaxPexPeers) count = kMaxPexPeers;
        out->reserve(count);
        for (size_t i = 0; i < count; ++i) {
            PeerAddr addr;
            std::memcpy(&addr.ip, data.data() + i * 6, 4);  // 网络字节序
            addr.port = static_cast<uint16_t>(
                (static_cast<uint8_t>(data[i * 6 + 4]) << 8) |
                static_cast<uint8_t>(data[i * 6 + 5]));
            if (addr.valid()) out->push_back(addr);
        }
    };
    decode_compact(root.find("added"), &ev.added_peers);
    decode_compact(root.find("dropped"), &ev.dropped_peers);
    if (!ev.added_peers.empty() || !ev.dropped_peers.empty()) emit(ev);
}

void Peer::send_pex(const std::vector<PeerAddr>& added,
                    const std::vector<PeerAddr>& dropped) {
    if (!handshaked_ || remote_ut_pex_ == 0) return;  // 对端不支持 PEX
    if (added.empty() && dropped.empty()) return;
    auto encode_compact = [](const std::vector<PeerAddr>& peers) {
        std::string out;
        size_t count = peers.size() < kMaxPexPeers ? peers.size() : kMaxPexPeers;
        out.reserve(count * 6);
        for (size_t i = 0; i < count; ++i) {
            if (!peers[i].valid()) continue;
            out.append(reinterpret_cast<const char*>(&peers[i].ip), 4);  // 网络字节序
            out.push_back(static_cast<char>((peers[i].port >> 8) & 0xFF));
            out.push_back(static_cast<char>(peers[i].port & 0xFF));
        }
        return out;
    };
    std::string added_data = encode_compact(added);
    std::string dropped_data = encode_compact(dropped);
    if (added_data.empty() && dropped_data.empty()) return;
    BValue root;
    root.type = BType::kDict;
    if (!added_data.empty()) {
        BValue value;
        value.type = BType::kString;
        value.str = std::move(added_data);
        root.dict.emplace_back("added", std::move(value));
    }
    if (!dropped_data.empty()) {
        BValue value;
        value.type = BType::kString;
        value.str = std::move(dropped_data);
        root.dict.emplace_back("dropped", std::move(value));
    }
    std::string payload;
    payload.push_back(static_cast<char>(remote_ut_pex_));
    payload.append(bencode_encode(root));
    append_message(20, payload);
}

void Peer::tick(int64_t now_ms) {
    if (sock_ == INVALID_SOCKET) return;
    if (handshaked_ && out_pos_ >= out_.size() && now_ms - last_send_ms_ >= kKeepaliveMs) {
        std::string frame;
        put_be32(frame, 0);
        append_bytes(frame.data(), frame.size());
    }
    flush_send_buffer();
}

void Peer::start_proxy_handshake() {
    if (!proxy_.enabled()) {
        proxy_state_ = kProxyNone;
        PeerEvent ev;
        ev.type = PeerEventType::kConnected;
        emit(ev);
        send_handshake();
        flush_send_buffer();
        return;
    }
    if (proxy_.type == ProxyType::kSocks5) {
        proxy_state_ = kProxySocksGreeting;
        const char greeting[3] = {5, 1, 0};  // VER=5, NMETHODS=1, NO AUTH
        append_bytes(greeting, sizeof(greeting));
        flush_send_buffer();
        return;
    }
    proxy_state_ = kProxyHttpConnect;
    in_addr ia{};
    ia.s_addr = addr_.ip;
    char host[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &ia, host, sizeof(host));
    std::string target = std::string(host) + ":" + std::to_string(addr_.port);
    std::string req = "CONNECT " + target + " HTTP/1.1\r\nHost: " + target +
                      "\r\nProxy-Connection: Keep-Alive\r\n\r\n";
    append_bytes(req.data(), req.size());
    flush_send_buffer();
}

bool Peer::pump_proxy() {
    char buffer[1024];
    for (;;) {
        int n = ::recv(sock_, buffer, static_cast<int>(sizeof(buffer)), 0);
        if (n == 0) {
            set_fatal("proxy closed connection during handshake");
            return false;
        }
        if (n == SOCKET_ERROR) {
            int code = WSAGetLastError();
            if (code == WSAEWOULDBLOCK) break;
            set_fatal("proxy recv failed: " + win_socket_error_text(code));
            return false;
        }
        proxy_buf_.append(buffer, static_cast<size_t>(n));
        if (proxy_buf_.size() > kMaxProxyHandshake) {
            set_fatal("proxy handshake response too large");
            return false;
        }
        if (n < static_cast<int>(sizeof(buffer))) break;
    }
    for (;;) {
        if (proxy_state_ == kProxySocksGreeting) {
            if (proxy_buf_.size() < 2) return true;
            if (static_cast<uint8_t>(proxy_buf_[0]) != 5) {
                set_fatal("bad SOCKS5 greeting version");
                return false;
            }
            if (static_cast<uint8_t>(proxy_buf_[1]) != 0) {
                set_fatal("SOCKS5 proxy requires authentication (unsupported)");
                return false;
            }
            proxy_buf_.erase(0, 2);
            std::string req;
            req.push_back(5);  // VER
            req.push_back(1);  // CONNECT
            req.push_back(0);  // RSV
            req.push_back(1);  // ATYP IPv4
            uint32_t ip = addr_.ip;  // 已是网络字节序
            req.append(reinterpret_cast<const char*>(&ip), 4);
            uint16_t port = htons(addr_.port);
            req.append(reinterpret_cast<const char*>(&port), 2);
            append_bytes(req.data(), req.size());
            flush_send_buffer();
            proxy_state_ = kProxySocksConnect;
            continue;
        }
        if (proxy_state_ == kProxySocksConnect) {
            if (proxy_buf_.size() < 4) return true;
            if (static_cast<uint8_t>(proxy_buf_[0]) != 5) {
                set_fatal("bad SOCKS5 connect reply version");
                return false;
            }
            const uint8_t rep = static_cast<uint8_t>(proxy_buf_[1]);
            if (rep != 0) {
                set_fatal("SOCKS5 connect rejected (code " + std::to_string(rep) + ")");
                return false;
            }
            const uint8_t atyp = static_cast<uint8_t>(proxy_buf_[3]);
            size_t need = 0;
            if (atyp == 1) {
                need = 4 + 4 + 2;
            } else if (atyp == 3) {
                if (proxy_buf_.size() < 5) return true;
                need = 4 + 1 + static_cast<uint8_t>(proxy_buf_[4]) + 2;
            } else if (atyp == 4) {
                need = 4 + 16 + 2;
            } else {
                set_fatal("SOCKS5 unsupported reply address type");
                return false;
            }
            if (proxy_buf_.size() < need) return true;
            proxy_buf_.erase(0, need);
            proxy_state_ = kProxyNone;
            finish_proxy_tunnel();
            return true;
        }
        if (proxy_state_ == kProxyHttpConnect) {
            size_t pos = proxy_buf_.find("\r\n\r\n");
            if (pos == std::string::npos) return true;
            std::string head = proxy_buf_.substr(0, pos);
            int status = 0;
            size_t sp = head.find(' ');
            if (sp != std::string::npos) status = std::atoi(head.c_str() + sp + 1);
            if (status != 200) {
                set_fatal("HTTP proxy CONNECT failed (status " + std::to_string(status) + ")");
                return false;
            }
            proxy_buf_.erase(0, pos + 4);
            proxy_state_ = kProxyNone;
            finish_proxy_tunnel();
            return true;
        }
        return true;
    }
}

void Peer::finish_proxy_tunnel() {
    if (!proxy_buf_.empty()) {
        if (in_.size() + proxy_buf_.size() > kMaxInBuffer) {
            set_fatal("receive buffer overflow");
            return;
        }
        in_.append(proxy_buf_);
        proxy_buf_.clear();
    }
    PeerEvent ev;
    ev.type = PeerEventType::kConnected;
    emit(ev);
    send_handshake();
    flush_send_buffer();
}

std::string Peer::timeout_error(int64_t now_ms) const {
    if (sock_ == INVALID_SOCKET || closed_ || fatal_) return std::string();
    if (connecting_ && now_ms - created_ms_ > kConnectTimeoutMs) return "connect timeout";
    if (!handshaked_ && now_ms - created_ms_ > kHandshakeTimeoutMs) return "handshake timeout";
    if (handshaked_ && now_ms - last_recv_ms_ > kIdleTimeoutMs) return "peer idle timeout";
    return std::string();
}

std::vector<PeerEvent> Peer::take_events() {
    std::vector<PeerEvent> out;
    out.swap(events_);
    return out;
}

void Peer::send_interest() {
    if (!handshaked_) return;
    append_message(2, std::string());
}

void Peer::send_request(int index, int32_t offset, int32_t length) {
    if (!handshaked_) return;
    std::string payload;
    put_be32(payload, static_cast<uint32_t>(index));
    put_be32(payload, static_cast<uint32_t>(offset));
    put_be32(payload, static_cast<uint32_t>(length));
    append_message(6, payload);
}

void Peer::send_cancel(int index, int32_t offset, int32_t length) {
    if (!handshaked_) return;
    std::string payload;
    put_be32(payload, static_cast<uint32_t>(index));
    put_be32(payload, static_cast<uint32_t>(offset));
    put_be32(payload, static_cast<uint32_t>(length));
    append_message(8, payload);
}

void Peer::send_bitfield(const std::vector<bool>& have, int piece_count) {
    if (!handshaked_ || piece_count <= 0) return;
    std::string bits(static_cast<size_t>((piece_count + 7) / 8), '\0');
    size_t count = have.size() < static_cast<size_t>(piece_count)
                       ? have.size()
                       : static_cast<size_t>(piece_count);
    for (size_t i = 0; i < count; ++i) {
        if (have[i]) {
            bits[i / 8] = static_cast<char>(static_cast<uint8_t>(bits[i / 8]) |
                                            (0x80 >> (i % 8)));
        }
    }
    append_message(5, bits);
}

void Peer::send_unchoke() {
    if (handshaked_) append_message(1, std::string());
}

void Peer::send_choke() {
    if (handshaked_) append_message(0, std::string());
}

void Peer::send_have(int index) {
    if (!handshaked_ || index < 0) return;
    std::string payload;
    put_be32(payload, static_cast<uint32_t>(index));
    append_message(4, payload);
}

void Peer::send_piece(int index, int32_t offset, const std::string& block) {
    if (!handshaked_ || block.empty()) return;
    std::string payload;
    put_be32(payload, static_cast<uint32_t>(index));
    put_be32(payload, static_cast<uint32_t>(offset));
    payload.append(block);
    append_message(7, payload);
}

void Peer::send_extension_handshake() {
    if (!handshaked_ || ext_sent_) return;
    if (!remote_ext_) return;
    BValue root;
    root.type = BType::kDict;
    BValue m;
    m.type = BType::kDict;
    BValue ut_metadata;
    ut_metadata.type = BType::kInt;
    ut_metadata.int_value = kLocalUtMetadataId;
    m.dict.emplace_back("ut_metadata", std::move(ut_metadata));
    BValue ut_pex;
    ut_pex.type = BType::kInt;
    ut_pex.int_value = kLocalUtPexId;
    m.dict.emplace_back("ut_pex", std::move(ut_pex));
    BValue version;
    version.type = BType::kString;
    version.str = "fastbt/1.0";
    root.dict.emplace_back("m", std::move(m));
    root.dict.emplace_back("v", std::move(version));
    std::string payload;
    payload.push_back('\0');
    payload.append(bencode_encode(root));
    append_message(20, payload);
    ext_sent_ = true;
}

void Peer::request_metadata_piece(int piece) {
    if (!handshaked_ || remote_ut_metadata_ == 0) return;
    std::string dict = "d8:msg_typei0e5:piecei" + std::to_string(piece) + "ee";
    std::string payload;
    payload.push_back(static_cast<char>(remote_ut_metadata_));
    payload.append(dict);
    append_message(20, payload);
}

void Peer::send_metadata_reject(int piece) {
    if (!handshaked_ || remote_ut_metadata_ == 0) return;
    std::string dict = "d8:msg_typei2e5:piecei" + std::to_string(piece) + "ee";
    std::string payload;
    payload.push_back(static_cast<char>(remote_ut_metadata_));
    payload.append(dict);
    append_message(20, payload);
}

std::string Peer::remote_id_hex() const {
    return hex_encode(reinterpret_cast<const uint8_t*>(remote_id_.data()), remote_id_.size());
}

bool Peer::has_piece(int index) const {
    if (!bitfield_seen_ || index < 0 || index >= piece_count_) return false;
    return pieces_[static_cast<size_t>(index)] != 0;
}

void Peer::adopt_piece_count(int piece_count) {
    if (piece_count <= 0) return;
    piece_count_ = piece_count;
    if (!pending_bitfield_.empty()) {
        size_t expected = (static_cast<size_t>(piece_count_) + 7) / 8;
        if (pending_bitfield_.size() == expected) {
            pieces_.assign(static_cast<size_t>(piece_count_), 0);
            pieces_have_ = 0;
            for (int i = 0; i < piece_count_; ++i) {
                if ((static_cast<uint8_t>(pending_bitfield_[static_cast<size_t>(i / 8)]) &
                     (0x80 >> (i % 8))) != 0) {
                    pieces_[static_cast<size_t>(i)] = 1;
                    ++pieces_have_;
                }
            }
        }
        pending_bitfield_.clear();
    } else if (pieces_.empty()) {
        pieces_.assign(static_cast<size_t>(piece_count_), 0);
    }
    for (int index : pending_haves_) {
        if (index >= 0 && index < piece_count_ && pieces_[static_cast<size_t>(index)] == 0) {
            pieces_[static_cast<size_t>(index)] = 1;
            ++pieces_have_;
        }
    }
    pending_haves_.clear();
}

}  // namespace fastbt
