#pragma once
// fastbt — 内置 BitTorrent 引擎：公共基础类型与平台工具。
// 仅支持 Windows（本项目目标平台）。

#ifndef _WIN32
#error "fastbt only supports Windows"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace fastbt {

constexpr int kSha1Len = 20;
using Sha1Digest = std::array<uint8_t, kSha1Len>;
constexpr int kBlockSize = 16384;  // 16 KiB，BT 惯例

// 多文件 torrent 里的一个文件；offset 是在整个 torrent 数据流中的起始偏移。
struct FileEntry {
    std::string path;   // 相对 torrent 根目录的路径（已做安全过滤，使用 '/' 分隔）
    int64_t length = 0;
    int64_t offset = 0;
};

struct PeerAddr {
    uint32_t ip = 0;  // 网络字节序（与 sockaddr_in.sin_addr.s_addr 一致）
    uint16_t port = 0;  // 主机字节序

    bool operator==(const PeerAddr& o) const { return ip == o.ip && port == o.port; }
    bool operator<(const PeerAddr& o) const {
        if (ip != o.ip) return ip < o.ip;
        return port < o.port;
    }
    bool valid() const { return ip != 0 && port != 0; }
};

std::string hex_encode(const uint8_t* data, size_t len);
std::string hex_encode(const Sha1Digest& digest);
// hex 长度必须恰好为 out_len*2，否则返回 false。
bool hex_decode(const std::string& hex, uint8_t* out, size_t out_len);

// ASCII/UTF-8 <-> 宽字符（C ABI 统一使用 UTF-8）。
std::string utf8_from_wide(const wchar_t* wide);
std::wstring wide_from_utf8(const std::string& utf8);

int64_t now_ms();
void sleep_ms(int ms);

}  // namespace fastbt
