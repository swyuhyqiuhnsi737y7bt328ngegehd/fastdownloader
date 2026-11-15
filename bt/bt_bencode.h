#pragma once
// fastbt — bencode 解码/编码。
// 关键点：解码时必须记录每个 value 在原始 buffer 中的字节区间，
// 因为 BitTorrent infohash = SHA1(原始 info dict 的完整 bencode 字节)。

#include "bt_common.h"

namespace fastbt {

enum class BType { kInt, kString, kList, kDict };

struct BValue {
    BType type = BType::kInt;
    int64_t int_value = 0;
    std::string str;  // kString
    std::vector<BValue> list;  // kList
    std::vector<std::pair<std::string, BValue>> dict;  // kDict（保持出现顺序）

    // 在解码源 buffer 中的区间 [raw_begin, raw_end)；用于取 info dict 原始字节。
    size_t raw_begin = 0;
    size_t raw_end = 0;

    bool is_dict() const { return type == BType::kDict; }
    bool is_list() const { return type == BType::kList; }
    bool is_string() const { return type == BType::kString; }
    bool is_int() const { return type == BType::kInt; }

    const BValue* find(const std::string& key) const;   // kDict 用
    std::string str_or(const std::string& key, const std::string& def) const;
    int64_t int_or(const std::string& key, int64_t def) const;
};

// 解析成功返回 true；失败时写入 *err。
bool bencode_parse(const std::string& data, BValue& out, std::string* err);

// 编码（dict 按插入顺序输出；计算 infohash 不需要重新编码，直接用 raw span）。
std::string bencode_encode(const BValue& value);

}  // namespace fastbt
