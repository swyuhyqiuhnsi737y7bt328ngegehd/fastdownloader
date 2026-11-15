// fastbt — 公共基础工具实现（仅 Windows）。
#include "bt_common.h"

#include <chrono>
#include <thread>

namespace fastbt {

std::string hex_encode(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    if (data == nullptr || len == 0) return std::string();
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[data[i] >> 4];
        out[i * 2 + 1] = kHex[data[i] & 0x0f];
    }
    return out;
}

std::string hex_encode(const Sha1Digest& digest) {
    return hex_encode(digest.data(), digest.size());
}

bool hex_decode(const std::string& hex, uint8_t* out, size_t out_len) {
    if (out == nullptr) return false;
    if (out_len > 0 && hex.size() != out_len * 2) return false;
    if (out_len == 0) return hex.empty();
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < out_len; ++i) {
        const int hi = nibble(hex[i * 2]);
        const int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string utf8_from_wide(const wchar_t* wide) {
    if (wide == nullptr || wide[0] == L'\0') return std::string();
    const int chars = static_cast<int>(wcslen(wide));
    if (chars <= 0) return std::string();
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, chars, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return std::string();
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, chars, &out[0], bytes, nullptr, nullptr);
    return out;
}

std::wstring wide_from_utf8(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    const int chars = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                          static_cast<int>(utf8.size()), nullptr, 0);
    if (chars <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(chars), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), &out[0], chars);
    return out;
}

int64_t now_ms() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count());
}

void sleep_ms(int ms) {
    if (ms <= 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

}  // namespace fastbt
