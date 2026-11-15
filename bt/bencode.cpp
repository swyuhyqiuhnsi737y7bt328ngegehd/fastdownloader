// fastbt — bencode 解码/编码实现。
// 解码器严格校验：整数/字符串长度格式、深度与大小限制、结尾多余字节；
// 每个 value 记录在源 buffer 中的 [raw_begin, raw_end) 区间（infohash 用）。
#include "bt_bencode.h"

#include <cstdint>

namespace fastbt {
namespace {

constexpr int kMaxDepth = 64;
constexpr size_t kMaxValues = 1u << 22;  // 单次解析最多 4M 个 value，防御畸形输入

bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

void encode_into(const BValue& value, std::string& out) {
    switch (value.type) {
        case BType::kInt:
            out.push_back('i');
            out += std::to_string(value.int_value);
            out.push_back('e');
            break;
        case BType::kString:
            out += std::to_string(value.str.size());
            out.push_back(':');
            out += value.str;
            break;
        case BType::kList:
            out.push_back('l');
            for (const BValue& item : value.list) encode_into(item, out);
            out.push_back('e');
            break;
        case BType::kDict:
            out.push_back('d');
            for (const auto& kv : value.dict) {
                out += std::to_string(kv.first.size());
                out.push_back(':');
                out += kv.first;
                encode_into(kv.second, out);
            }
            out.push_back('e');
            break;
    }
}

struct Parser {
    const std::string& data;
    size_t pos = 0;
    std::string err;
    size_t value_count = 0;

    explicit Parser(const std::string& raw) : data(raw) {}

    bool fail(const char* msg) {
        if (err.empty()) err.assign(msg);
        return false;
    }

    bool at_end() const { return pos >= data.size(); }
    char peek() const { return data[pos]; }

    bool parse_value(BValue& out, int depth) {
        if (depth > kMaxDepth) return fail("nesting too deep");
        if (at_end()) return fail("unexpected end of data");
        if (++value_count > kMaxValues) return fail("too many values");
        out.raw_begin = pos;
        const char c = peek();
        bool ok;
        if (c == 'i') {
            ok = parse_int(out);
        } else if (c == 'l') {
            ok = parse_list(out, depth);
        } else if (c == 'd') {
            ok = parse_dict(out, depth);
        } else if (is_digit(c)) {
            ok = parse_string(out);
        } else {
            return fail("invalid value type");
        }
        if (!ok) return false;
        out.raw_end = pos;
        return true;
    }

    bool parse_int(BValue& out) {
        ++pos;  // 'i'
        bool negative = false;
        if (!at_end() && peek() == '-') {
            negative = true;
            ++pos;
        }
        if (at_end() || !is_digit(peek())) return fail("invalid integer");
        if (peek() == '0' && pos + 1 < data.size() && is_digit(data[pos + 1])) {
            return fail("integer with leading zero");
        }
        uint64_t magnitude = 0;
        int digits = 0;
        while (!at_end() && is_digit(peek())) {
            const uint64_t digit = static_cast<uint64_t>(peek() - '0');
            if (magnitude > (UINT64_MAX - digit) / 10) return fail("integer overflow");
            magnitude = magnitude * 10 + digit;
            ++pos;
            if (++digits > 20) return fail("integer too long");
        }
        if (at_end() || peek() != 'e') return fail("unterminated integer");
        ++pos;
        if (negative) {
            if (magnitude == 0) return fail("negative zero");
            if (magnitude > 9223372036854775808ULL) return fail("integer overflow");
            out.int_value = (magnitude == 9223372036854775808ULL)
                                ? INT64_MIN
                                : -static_cast<int64_t>(magnitude);
        } else {
            if (magnitude > 9223372036854775807ULL) return fail("integer overflow");
            out.int_value = static_cast<int64_t>(magnitude);
        }
        out.type = BType::kInt;
        return true;
    }

    bool parse_string(BValue& out) {
        uint64_t len = 0;
        int digits = 0;
        while (!at_end() && is_digit(peek())) {
            if (digits == 0 && peek() == '0' && pos + 1 < data.size() && data[pos + 1] != ':') {
                return fail("string length with leading zero");
            }
            const uint64_t digit = static_cast<uint64_t>(peek() - '0');
            if (len > (UINT64_MAX - digit) / 10) return fail("string length overflow");
            len = len * 10 + digit;
            ++pos;
            if (++digits > 20) return fail("string length too long");
        }
        if (at_end() || peek() != ':') return fail("invalid string length");
        ++pos;
        if (len > static_cast<uint64_t>(data.size() - pos)) return fail("truncated string");
        out.type = BType::kString;
        out.str.assign(data, pos, static_cast<size_t>(len));
        pos += static_cast<size_t>(len);
        return true;
    }

    bool parse_list(BValue& out, int depth) {
        ++pos;  // 'l'
        out.type = BType::kList;
        while (true) {
            if (at_end()) return fail("unterminated list");
            if (peek() == 'e') {
                ++pos;
                return true;
            }
            out.list.emplace_back();
            if (!parse_value(out.list.back(), depth + 1)) {
                out.list.pop_back();
                return false;
            }
        }
    }

    bool parse_dict(BValue& out, int depth) {
        ++pos;  // 'd'
        out.type = BType::kDict;
        while (true) {
            if (at_end()) return fail("unterminated dict");
            if (peek() == 'e') {
                ++pos;
                return true;
            }
            if (!is_digit(peek())) return fail("dict key must be a string");
            BValue key;
            if (!parse_value(key, depth + 1)) return false;
            if (!key.is_string()) return fail("dict key must be a string");
            BValue value;
            if (!parse_value(value, depth + 1)) return false;
            out.dict.emplace_back(std::move(key.str), std::move(value));
        }
    }
};

}  // namespace

const BValue* BValue::find(const std::string& key) const {
    if (type != BType::kDict) return nullptr;
    for (const auto& kv : dict) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

std::string BValue::str_or(const std::string& key, const std::string& def) const {
    const BValue* v = find(key);
    if (v != nullptr && v->is_string()) return v->str;
    return def;
}

int64_t BValue::int_or(const std::string& key, int64_t def) const {
    const BValue* v = find(key);
    if (v != nullptr && v->is_int()) return v->int_value;
    return def;
}

bool bencode_parse(const std::string& data, BValue& out, std::string* err) {
    Parser parser(data);
    BValue root;
    if (!parser.parse_value(root, 0)) {
        if (err) *err = "bencode: " + parser.err;
        return false;
    }
    while (parser.pos < data.size() && is_ascii_space(data[parser.pos])) ++parser.pos;
    if (parser.pos != data.size()) {
        if (err) *err = "bencode: trailing data";
        return false;
    }
    out = std::move(root);
    if (err) err->clear();
    return true;
}

std::string bencode_encode(const BValue& value) {
    std::string out;
    encode_into(value, out);
    return out;
}

}  // namespace fastbt
