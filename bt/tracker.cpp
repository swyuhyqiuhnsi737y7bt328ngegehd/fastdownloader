// fastbt — tracker announce：HTTP(S)（WinHTTP GET）与 UDP（BEP15）。
// 阻塞式实现；engine 用独立线程调度，本文件不做线程/状态管理。
#include "bt_tracker.h"

#include "bt_bencode.h"

#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <set>
#include <string>

namespace fastbt {
namespace {

constexpr size_t kMaxTrackerBody = 4u * 1024u * 1024u;  // tracker 响应上限
constexpr uint64_t kBep15ProtocolId = 0x41727101980ULL;

// ---------- 小工具 ----------
std::string lower_copy(const std::string& s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string trim_copy(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

std::string win_error_text(DWORD code) {
    std::string out = "win32 error " + std::to_string(static_cast<unsigned long>(code));
    wchar_t* buf = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                 FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    if (n > 0 && buf != nullptr) {
        std::string text = trim_copy(utf8_from_wide(buf));
        if (!text.empty()) out += ": " + text;
    }
    if (buf != nullptr) LocalFree(buf);
    return out;
}

uint32_t random_u32() {
    static std::mutex mu;
    static std::mt19937_64 rng(static_cast<uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count()) ^
        (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^ GetTickCount64());
    std::lock_guard<std::mutex> lock(mu);
    return static_cast<uint32_t>(rng());
}

std::string pct_encode(const uint8_t* data, size_t len) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(len * 3);
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = data[i];
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

const char* event_name(int event) {
    switch (event) {
        case kTrackerEventCompleted: return "completed";
        case kTrackerEventStarted: return "started";
        case kTrackerEventStopped: return "stopped";
        default: return nullptr;
    }
}

// ---------- URL ----------
struct ParsedUrl {
    std::string scheme;
    std::string host;
    uint16_t port = 0;
    std::string path = "/";
    bool ok = false;
};

bool parse_url(const std::string& url, ParsedUrl* out) {
    size_t pos = url.find("://");
    if (pos == std::string::npos || pos == 0) return false;
    out->scheme = lower_copy(url.substr(0, pos));
    std::string rest = url.substr(pos + 3);
    size_t slash = rest.find('/');
    std::string hostport = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    out->path = (slash == std::string::npos) ? std::string("/") : rest.substr(slash);
    size_t at = hostport.rfind('@');
    if (at != std::string::npos) hostport = hostport.substr(at + 1);
    if (hostport.empty() || hostport.find(']') != std::string::npos) return false;  // 不支持 IPv6
    size_t colon = hostport.rfind(':');
    if (colon != std::string::npos) {
        out->host = hostport.substr(0, colon);
        int p = std::atoi(hostport.c_str() + colon + 1);
        if (p <= 0 || p > 65535) return false;
        out->port = static_cast<uint16_t>(p);
    } else {
        out->host = hostport;
    }
    if (out->host.empty()) return false;
    out->ok = true;
    return true;
}

// 把相对 Location 解析成绝对 URL；失败返回空。
std::string resolve_redirect(const std::string& base_url, const std::string& location) {
    std::string loc = trim_copy(location);
    if (loc.empty()) return std::string();
    std::string lower = lower_copy(loc);
    if (lower.compare(0, 7, "http://") == 0 || lower.compare(0, 8, "https://") == 0) return loc;
    ParsedUrl base;
    if (!parse_url(base_url, &base)) return std::string();
    if (loc[0] == '/') {
        std::string out = base.scheme + "://" + base.host;
        bool default_port = (base.scheme == "http" && base.port == 80) ||
                            (base.scheme == "https" && base.port == 443);
        if (base.port != 0 && !default_port) out += ":" + std::to_string(base.port);
        return out + loc;
    }
    return std::string();
}

std::string build_http_announce_url(const AnnounceRequest& req, const std::string& base) {
    std::string url = base;
    std::string sep = (url.find('?') == std::string::npos) ? "?" : "&";
    std::string query;
    query.reserve(256);
    query += "info_hash=" + pct_encode(req.info_hash.data(), req.info_hash.size());
    query += "&peer_id=" +
             pct_encode(reinterpret_cast<const uint8_t*>(req.peer_id.data()), req.peer_id.size());
    query += "&port=" + std::to_string(static_cast<unsigned>(req.port));
    query += "&uploaded=" + std::to_string(req.uploaded);
    query += "&downloaded=" + std::to_string(req.downloaded);
    query += "&left=" + std::to_string(req.magnet ? 0 : req.left);
    query += "&compact=1&no_peer_id=1";
    query += "&numwant=" + std::to_string(req.num_want);
    if (const char* ev = event_name(req.event)) query += std::string("&event=") + ev;
    return url + sep + query;
}

// ---------- HTTP ----------
struct HttpResponse {
    bool transport_ok = false;  // 连接/读写成功（与 HTTP 状态无关）
    DWORD status = 0;
    std::string body;
    std::string location;
    std::string error;
};

struct WinHttpHandle {
    HINTERNET h = nullptr;
    ~WinHttpHandle() {
        if (h != nullptr) WinHttpCloseHandle(h);
    }
    void reset(HINTERNET next) {
        if (h != nullptr) WinHttpCloseHandle(h);
        h = next;
    }
};

std::wstring proxy_name_of(const std::string& proxy) {
    std::string p = trim_copy(proxy);
    size_t pos = p.find("://");
    if (pos != std::string::npos) p = p.substr(pos + 3);
    size_t slash = p.find('/');
    if (slash != std::string::npos) p = p.substr(0, slash);
    return wide_from_utf8(p);
}

bool read_http_body(HINTERNET request, std::string* body, std::string* err) {
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request, &avail)) {
            *err = "WinHttpQueryDataAvailable: " + win_error_text(GetLastError());
            return false;
        }
        if (avail == 0) return true;
        if (body->size() + avail > kMaxTrackerBody) {
            *err = "tracker response too large";
            return false;
        }
        size_t old = body->size();
        body->resize(old + avail);
        DWORD got = 0;
        if (!WinHttpReadData(request, &(*body)[old], avail, &got)) {
            *err = "WinHttpReadData: " + win_error_text(GetLastError());
            body->resize(old);
            return false;
        }
        body->resize(old + got);
        if (got == 0) return true;
    }
}

HttpResponse http_get_once(const std::string& url, const std::string& proxy, int timeout_ms,
                           const std::atomic<bool>* cancel) {
    HttpResponse out;
    ParsedUrl u;
    bool https = false;
    if (!parse_url(url, &u) || (u.scheme != "http" && u.scheme != "https")) {
        out.error = "invalid http(s) tracker url";
        return out;
    }
    https = (u.scheme == "https");
    if (u.port == 0) u.port = https ? 443 : 80;
    if (cancel != nullptr && cancel->load()) {
        out.error = "cancelled";
        return out;
    }

    WinHttpHandle session;
    std::wstring proxy_name = proxy_name_of(proxy);
    DWORD access = proxy_name.empty() ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_NAMED_PROXY;
    session.h = WinHttpOpen(L"fastbt/1.0", access,
                            proxy_name.empty() ? WINHTTP_NO_PROXY_NAME : proxy_name.c_str(),
                            WINHTTP_NO_PROXY_BYPASS, 0);
    if (session.h == nullptr) {
        out.error = "WinHttpOpen: " + win_error_text(GetLastError());
        return out;
    }
    int recv_timeout = timeout_ms > 0 ? timeout_ms : 10000;
    WinHttpSetTimeouts(session.h, 3000, 5000, 5000, recv_timeout);

    std::wstring whost = wide_from_utf8(u.host);
    std::wstring wpath = wide_from_utf8(u.path);
    WinHttpHandle conn;
    conn.h = WinHttpConnect(session.h, whost.c_str(), u.port, 0);
    if (conn.h == nullptr) {
        out.error = "WinHttpConnect: " + win_error_text(GetLastError());
        return out;
    }
    WinHttpHandle request;
    DWORD flags = WINHTTP_FLAG_ESCAPE_DISABLE | (https ? WINHTTP_FLAG_SECURE : 0);
    request.h = WinHttpOpenRequest(conn.h, L"GET", wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (request.h == nullptr) {
        out.error = "WinHttpOpenRequest: " + win_error_text(GetLastError());
        return out;
    }
    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0,
                           0, 0)) {
        out.error = "WinHttpSendRequest: " + win_error_text(GetLastError());
        return out;
    }
    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        out.error = "WinHttpReceiveResponse: " + win_error_text(GetLastError());
        return out;
    }

    DWORD status = 0;
    DWORD status_size = static_cast<DWORD>(sizeof(status));
    if (!WinHttpQueryHeaders(request.h,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                             WINHTTP_NO_HEADER_INDEX)) {
        out.error = "WinHttpQueryHeaders: " + win_error_text(GetLastError());
        return out;
    }
    out.status = status;

    bool redirect = (status == 301 || status == 302 || status == 303 || status == 307 || status == 308);
    if (redirect) {
        wchar_t loc[4096];
        DWORD loc_size = static_cast<DWORD>(sizeof(loc));
        if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, loc,
                                &loc_size, WINHTTP_NO_HEADER_INDEX)) {
            out.location = trim_copy(utf8_from_wide(loc));
        }
        out.transport_ok = true;
        return out;
    }
    if (status != 200) {
        out.error = "HTTP status " + std::to_string(static_cast<unsigned long>(status));
        return out;
    }
    std::string err;
    if (!read_http_body(request.h, &out.body, &err)) {
        out.error = err;
        return out;
    }
    out.transport_ok = true;
    return out;
}

// ---------- bencode 响应解析 ----------
bool add_compact_peers(const std::string& data, std::set<PeerAddr>* out, std::string* err) {
    if (data.size() % 6 != 0) {
        *err = "compact peers length not multiple of 6";
        return false;
    }
    for (size_t i = 0; i + 6 <= data.size(); i += 6) {
        PeerAddr p;
        std::memcpy(&p.ip, data.data() + i, 4);  // 网络字节序
        p.port = static_cast<uint16_t>((static_cast<uint8_t>(data[i + 4]) << 8) |
                                       static_cast<uint8_t>(data[i + 5]));
        if (p.valid()) out->insert(p);
    }
    return true;
}

bool add_dict_peers(const BValue& list, std::set<PeerAddr>* out) {
    for (const BValue& item : list.list) {
        if (!item.is_dict()) continue;
        const BValue* ip_val = item.find("ip");
        const BValue* port_val = item.find("port");
        if (ip_val == nullptr || port_val == nullptr || !port_val->is_int()) continue;
        int64_t port = port_val->int_value;
        if (port <= 0 || port > 65535) continue;
        PeerAddr p;
        if (ip_val->is_string()) {
            in_addr addr{};
            if (inet_pton(AF_INET, ip_val->str.c_str(), &addr) != 1) continue;
            p.ip = addr.s_addr;
        } else if (ip_val->is_int()) {
            p.ip = htonl(static_cast<uint32_t>(ip_val->int_value));
        } else {
            continue;
        }
        p.port = static_cast<uint16_t>(port);
        if (p.valid()) out->insert(p);
    }
    return true;
}

void parse_announce_dict(const BValue& root, AnnounceResponse* res) {
    if (!root.is_dict()) {
        res->error = "tracker response is not a dict";
        return;
    }
    const BValue* failure = root.find("failure reason");
    if (failure != nullptr && failure->is_string() && !failure->str.empty()) {
        res->error = "tracker failure: " + failure->str;
        return;
    }
    int64_t interval = root.int_or("interval", 1800);
    if (interval <= 0) interval = 1800;
    if (interval > 604800) interval = 604800;
    int64_t min_interval = root.int_or("min interval", 0);
    if (min_interval < 0) min_interval = 0;
    if (min_interval > 604800) min_interval = 604800;
    res->interval = static_cast<int32_t>(interval);
    res->min_interval = static_cast<int32_t>(min_interval);
    int64_t complete = root.int_or("complete", 0);
    int64_t incomplete = root.int_or("incomplete", 0);
    res->seeds = complete > 0 ? static_cast<int32_t>(std::min<int64_t>(complete, 0x7FFFFFFF)) : 0;
    res->leechers = incomplete > 0 ? static_cast<int32_t>(std::min<int64_t>(incomplete, 0x7FFFFFFF)) : 0;

    std::set<PeerAddr> peers;
    std::string err;
    const BValue* peers_val = root.find("peers");
    if (peers_val != nullptr) {
        if (peers_val->is_string()) {
            if (!add_compact_peers(peers_val->str, &peers, &err)) {
                res->error = err;
                return;
            }
        } else if (peers_val->is_list()) {
            add_dict_peers(*peers_val, &peers);
        }
    }
    res->peers.assign(peers.begin(), peers.end());
    res->ok = true;
}

void parse_http_announce_response(const std::string& body, AnnounceResponse* res) {
    BValue root;
    std::string err;
    if (!bencode_parse(body, root, &err)) {
        res->error = "invalid bencode response: " + err;
        return;
    }
    parse_announce_dict(root, res);
}

// ---------- UDP BEP15 ----------
void put_u16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}
void put_u32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}
void put_u64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (56 - 8 * i));
}
uint16_t get_u16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
uint32_t get_u32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
uint64_t get_u64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

bool resolve_udp_ipv4(const std::string& host, uint16_t port, sockaddr_in* out, std::string* err) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    addrinfo* result = nullptr;
    std::string port_text = std::to_string(static_cast<unsigned>(port));
    int rc = getaddrinfo(host.c_str(), port_text.c_str(), &hints, &result);
    if (rc != 0 || result == nullptr) {
        *err = "cannot resolve udp tracker host " + host;
        if (result != nullptr) freeaddrinfo(result);
        return false;
    }
    std::memcpy(out, result->ai_addr, sizeof(sockaddr_in));
    freeaddrinfo(result);
    return true;
}

void close_socket(SOCKET* s) {
    if (*s != INVALID_SOCKET) {
        closesocket(*s);
        *s = INVALID_SOCKET;
    }
}

// 等待一个 UDP 响应：返回 >0 字节数；-1 超时；-2 cancelled；-3 socket 错误。
int udp_recv_wait(SOCKET s, uint8_t* buf, int len, int64_t deadline,
                  const std::atomic<bool>* cancel, std::string* err) {
    for (;;) {
        if (cancel != nullptr && cancel->load()) {
            *err = "cancelled";
            return -2;
        }
        int64_t remain = deadline - now_ms();
        if (remain <= 0) return -1;
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(s, &read_set);
        timeval tv{};
        int64_t slice = std::min<int64_t>(remain, 250);
        tv.tv_sec = static_cast<long>(slice / 1000);
        tv.tv_usec = static_cast<long>((slice % 1000) * 1000);
        int rc = select(static_cast<int>(s) + 1, &read_set, nullptr, nullptr, &tv);
        if (rc == SOCKET_ERROR) {
            *err = "select: " + win_error_text(GetLastError());
            return -3;
        }
        if (rc == 0) continue;
        int n = recvfrom(s, reinterpret_cast<char*>(buf), len, 0, nullptr, nullptr);
        if (n == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) continue;
            *err = "recvfrom: " + win_error_text(static_cast<DWORD>(e));
            return -3;
        }
        return n;
    }
}

}  // namespace

bool tracker_url_is_udp(const std::string& url) {
    ParsedUrl u;
    return parse_url(url, &u) && u.scheme == "udp";
}

AnnounceResponse tracker_announce_http(const AnnounceRequest& req, int timeout_ms,
                                       const std::atomic<bool>* cancel) {
    AnnounceResponse res;
    if (req.peer_id.size() != 20) {
        res.error = "peer_id must be 20 bytes";
        return res;
    }
    std::string current = build_http_announce_url(req, req.url);
    std::string last_error;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (cancel != nullptr && cancel->load()) {
            res.error = "cancelled";
            return res;
        }
        if (attempt > 0) {
            // 退避 1s/2s，期间响应取消。
            int wait_total = 1000 << (attempt - 1);
            for (int waited = 0; waited < wait_total; waited += 100) {
                if (cancel != nullptr && cancel->load()) {
                    res.error = "cancelled";
                    return res;
                }
                sleep_ms(100);
            }
        }
        std::string url = current;
        HttpResponse response;
        for (int hop = 0; hop < 4; ++hop) {
            response = http_get_once(url, req.proxy, timeout_ms, cancel);
            if (!response.error.empty() || !(response.status == 301 || response.status == 302 ||
                                             response.status == 303 || response.status == 307 ||
                                             response.status == 308)) {
                break;
            }
            std::string next = resolve_redirect(url, response.location);
            if (next.empty()) {
                response.error = "tracker redirect without usable Location";
                break;
            }
            url = next;
        }
        if (!response.error.empty()) {
            last_error = response.error;
            if (response.error == "cancelled") {
                res.error = "cancelled";
                return res;
            }
            continue;
        }
        parse_http_announce_response(response.body, &res);
        if (res.ok) return res;
        last_error = res.error;
        // tracker 明确返回 failure reason 属于业务失败，不重试网络层。
        if (res.error.compare(0, 16, "tracker failure:") == 0) return res;
        res = AnnounceResponse();
    }
    res.ok = false;
    res.error = last_error.empty() ? "tracker announce failed" : last_error;
    return res;
}

AnnounceResponse tracker_announce_udp(const AnnounceRequest& req, int timeout_ms,
                                      const std::atomic<bool>* cancel) {
    AnnounceResponse res;
    if (req.peer_id.size() != 20) {
        res.error = "peer_id must be 20 bytes";
        return res;
    }
    ParsedUrl u;
    if (!parse_url(req.url, &u) || u.scheme != "udp") {
        res.error = "invalid udp tracker url";
        return res;
    }
    if (u.port == 0) {
        res.error = "udp tracker url missing port";
        return res;
    }
    sockaddr_in addr{};
    std::string err;
    if (!resolve_udp_ipv4(u.host, u.port, &addr, &err)) {
        res.error = err;
        return res;
    }
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        res.error = "socket: " + win_error_text(GetLastError());
        return res;
    }
    int64_t overall_deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 8000);
    uint8_t buffer[4096];
    uint64_t connection_id = 0;
    bool connected = false;
    std::string last_error;

    for (int attempt = 0; attempt < 3 && !connected; ++attempt) {
        if (cancel != nullptr && cancel->load()) {
            res.error = "cancelled";
            close_socket(&sock);
            return res;
        }
        uint32_t tx = random_u32();
        uint8_t packet[16];
        put_u64(packet, kBep15ProtocolId);
        put_u32(packet + 8, 0);  // action: connect
        put_u32(packet + 12, tx);
        if (sendto(sock, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
                   reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            last_error = "sendto connect: " + win_error_text(GetLastError());
            continue;
        }
        int64_t deadline = std::min<int64_t>(overall_deadline, now_ms() + (3000LL << attempt));
        int n = udp_recv_wait(sock, buffer, static_cast<int>(sizeof(buffer)), deadline, cancel, &err);
        if (n == -2) {
            res.error = err;
            close_socket(&sock);
            return res;
        }
        if (n >= 16 && get_u32(buffer) == 0 && get_u32(buffer + 4) == tx) {
            connection_id = get_u64(buffer + 8);
            connected = true;
        } else if (n >= 8 && get_u32(buffer) == 3 && get_u32(buffer + 4) == tx) {
            res.error = "udp tracker error: " + std::string(reinterpret_cast<char*>(buffer + 8),
                                                           static_cast<size_t>(n - 8));
            close_socket(&sock);
            return res;
        } else if (n > 0) {
            last_error = "unexpected udp connect response";
        } else {
            last_error = "udp connect timeout";
        }
    }
    if (!connected) {
        close_socket(&sock);
        res.error = last_error.empty() ? "udp connect failed" : last_error;
        return res;
    }

    for (int attempt = 0; attempt < 3; ++attempt) {
        if (cancel != nullptr && cancel->load()) {
            res.error = "cancelled";
            close_socket(&sock);
            return res;
        }
        uint32_t tx = random_u32();
        uint8_t packet[98];
        std::memset(packet, 0, sizeof(packet));
        put_u64(packet, connection_id);
        put_u32(packet + 8, 1);  // action: announce
        put_u32(packet + 12, tx);
        std::memcpy(packet + 16, req.info_hash.data(), req.info_hash.size());
        std::memcpy(packet + 36, req.peer_id.data(), req.peer_id.size());
        put_u64(packet + 56, static_cast<uint64_t>(req.uploaded));
        put_u64(packet + 64, static_cast<uint64_t>(req.magnet ? 0 : req.left));
        put_u64(packet + 72, static_cast<uint64_t>(req.downloaded));
        put_u32(packet + 80, static_cast<uint32_t>(req.event));  // BEP15 事件码与 TrackerEvent 一致
        put_u32(packet + 84, 0);                                 // ip: 0 = 用源地址
        put_u32(packet + 88, random_u32());                      // key
        put_u32(packet + 92, static_cast<uint32_t>(req.num_want > 0 ? req.num_want : 50));
        put_u16(packet + 96, req.port);
        if (sendto(sock, reinterpret_cast<const char*>(packet), sizeof(packet), 0,
                   reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            last_error = "sendto announce: " + win_error_text(GetLastError());
            continue;
        }
        int64_t deadline = std::min<int64_t>(overall_deadline, now_ms() + (3000LL << attempt));
        int n = udp_recv_wait(sock, buffer, static_cast<int>(sizeof(buffer)), deadline, cancel, &err);
        if (n == -2) {
            res.error = err;
            close_socket(&sock);
            return res;
        }
        if (n < 20) {
            last_error = "short udp announce response";
            continue;
        }
        uint32_t action = get_u32(buffer);
        if (get_u32(buffer + 4) != tx) {
            last_error = "udp announce transaction mismatch";
            continue;
        }
        if (action == 3) {
            res.error = "udp tracker error: " + std::string(reinterpret_cast<char*>(buffer + 8),
                                                           static_cast<size_t>(n - 8));
            close_socket(&sock);
            return res;
        }
        if (action != 1) {
            last_error = "unexpected udp announce action " + std::to_string(action);
            continue;
        }
        int32_t interval = static_cast<int32_t>(get_u32(buffer + 8));
        int32_t leechers = static_cast<int32_t>(get_u32(buffer + 12));
        int32_t seeders = static_cast<int32_t>(get_u32(buffer + 16));
        if (interval <= 0) interval = 1800;
        res.interval = interval;
        res.leechers = leechers > 0 ? leechers : 0;
        res.seeds = seeders > 0 ? seeders : 0;
        size_t peer_bytes = static_cast<size_t>(n - 20);
        if (peer_bytes % 6 != 0) {
            res.error = "invalid compact peers in udp response";
            close_socket(&sock);
            return res;
        }
        std::set<PeerAddr> peers;
        for (size_t i = 0; i + 6 <= peer_bytes; i += 6) {
            PeerAddr p;
            std::memcpy(&p.ip, buffer + 20 + i, 4);
            p.port = get_u16(buffer + 20 + i + 4);
            if (p.valid()) peers.insert(p);
        }
        res.peers.assign(peers.begin(), peers.end());
        res.ok = true;
        close_socket(&sock);
        return res;
    }
    close_socket(&sock);
    res.ok = false;
    res.error = last_error.empty() ? "udp announce failed" : last_error;
    return res;
}

AnnounceResponse tracker_announce(const AnnounceRequest& req, int timeout_ms,
                                  const std::atomic<bool>* cancel) {
    ParsedUrl u;
    if (!parse_url(req.url, &u)) {
        AnnounceResponse res;
        res.error = "invalid tracker url";
        return res;
    }
    if (u.scheme == "udp") {
        return tracker_announce_udp(req, timeout_ms, cancel);
    }
    if (u.scheme == "http" || u.scheme == "https") {
        return tracker_announce_http(req, timeout_ms, cancel);
    }
    AnnounceResponse res;
    res.error = "unsupported tracker scheme: " + u.scheme;
    return res;
}

}  // namespace fastbt
