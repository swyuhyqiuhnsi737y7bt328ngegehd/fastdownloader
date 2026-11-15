// fastbt — .torrent 元数据解析。
// 安全要求：name/path 必须过滤 ".."、绝对路径、盘符、反斜杠、控制字符、空段。
#include "bt_torrent_meta.h"

#include "bt_bencode.h"
#include "bt_sha1.h"

#include <cstdint>
#include <cstdio>

namespace fastbt {
namespace {

// Windows 非法文件名字符 + 控制字符 + 路径分隔符（路径用 '/' 规范化后逐段校验）。
bool is_forbidden_component_char(unsigned char c) {
    if (c < 0x20 || c == 0x7f) return true;
    switch (c) {
        case '\\': case '/': case ':': case '*': case '?': case '"':
        case '<': case '>': case '|':
            return true;
        default:
            return false;
    }
}

bool is_safe_component(const std::string& s) {
    if (s.empty() || s == "." || s == "..") return false;
    if (s.size() > 255) return false;
    const char last = s.back();
    if (last == ' ' || last == '.') return false;  // Windows 会静默截断
    for (const char ch : s) {
        if (is_forbidden_component_char(static_cast<unsigned char>(ch))) return false;
    }
    return true;
}

// 把相对路径按 '/' 拆段校验后重新拼接（输出用 '/'）。
bool normalize_rel_path(const std::string& raw, std::string* out) {
    if (raw.empty()) return false;
    std::string normalized;
    size_t start = 0;
    while (true) {
        const size_t slash = raw.find('/', start);
        const std::string comp =
            (slash == std::string::npos) ? raw.substr(start) : raw.substr(start, slash - start);
        if (!is_safe_component(comp)) return false;
        if (!normalized.empty()) normalized.push_back('/');
        normalized += comp;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    if (out != nullptr) *out = std::move(normalized);
    return true;
}

void json_escape(const std::string& s, std::string& out) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
            ++i;
        } else if (c == '\n') {
            out += "\\n";
            ++i;
        } else if (c == '\r') {
            out += "\\r";
            ++i;
        } else if (c == '\t') {
            out += "\\t";
            ++i;
        } else if (c < 0x20 || c == 0x7f) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
            ++i;
        } else if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
        } else {
            // 透传合法 UTF-8 多字节序列；非法字节替换为 U+FFFD，保证输出是合法 JSON。
            size_t len = 0;
            if ((c & 0xE0) == 0xC0) len = 2;
            else if ((c & 0xF0) == 0xE0) len = 3;
            else if ((c & 0xF8) == 0xF0) len = 4;
            bool ok = len != 0 && i + len <= s.size();
            if (ok) {
                for (size_t k = 1; k < len; ++k) {
                    if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) {
                out.append(s, i, len);
                i += len;
            } else {
                out += "\\ufffd";
                ++i;
            }
        }
    }
}

bool fail_with(std::string* err, const std::string& msg) {
    if (err != nullptr) *err = "torrent: " + msg;
    return false;
}

}  // namespace

int64_t TorrentMeta::piece_size(int index) const {
    if (index < 0 || index >= static_cast<int>(pieces.size()) || piece_length <= 0) return 0;
    const int64_t offset = static_cast<int64_t>(index) * piece_length;
    if (offset >= total_size) return 0;
    const int64_t remain = total_size - offset;
    return (remain < piece_length) ? remain : piece_length;
}

int64_t TorrentMeta::piece_offset(int index) const {
    if (index < 0) return 0;
    return static_cast<int64_t>(index) * piece_length;
}

bool TorrentMeta::valid() const {
    if (piece_length <= 0 || info_raw.empty() || name.empty() || files.empty()) return false;
    if (!is_safe_component(name)) return false;
    if (single_file && (files.size() != 1 || files[0].path != name)) return false;
    int64_t offset = 0;
    for (const FileEntry& entry : files) {
        if (entry.length < 0 || entry.offset != offset) return false;
        if (!normalize_rel_path(entry.path, nullptr)) return false;
        if (offset > INT64_MAX - entry.length) return false;
        offset += entry.length;
    }
    if (offset != total_size) return false;
    if (total_size > INT64_MAX - piece_length) return false;
    const int64_t expected = (total_size == 0)
                                 ? 0
                                 : (total_size + piece_length - 1) / piece_length;
    return static_cast<int64_t>(pieces.size()) == expected;
}

bool parse_torrent_meta(const std::string& torrent_bytes, TorrentMeta& out, std::string* err) {
    if (torrent_bytes.empty()) return fail_with(err, "empty data");
    BValue root;
    std::string perr;
    if (!bencode_parse(torrent_bytes, root, &perr)) return fail_with(err, perr);
    if (!root.is_dict()) return fail_with(err, "root is not a dict");
    const BValue* info = root.find("info");
    if (info == nullptr) return fail_with(err, "missing info dict");
    if (!info->is_dict()) return fail_with(err, "info is not a dict");
    if (info->raw_begin >= info->raw_end || info->raw_end > torrent_bytes.size()) {
        return fail_with(err, "bad info byte span");
    }

    TorrentMeta meta;
    meta.info_raw = torrent_bytes.substr(info->raw_begin, info->raw_end - info->raw_begin);
    Sha1::hash(meta.info_raw.data(), meta.info_raw.size(), meta.info_hash.data());

    const BValue* name = info->find("name");
    if (name == nullptr || !name->is_string()) return fail_with(err, "missing info.name");
    if (!is_safe_component(name->str)) return fail_with(err, "unsafe info.name");
    meta.name = name->str;

    const BValue* piece_length = info->find("piece length");
    if (piece_length == nullptr || !piece_length->is_int() || piece_length->int_value <= 0) {
        return fail_with(err, "invalid piece length");
    }
    if (piece_length->int_value > 64 * 1024 * 1024) return fail_with(err, "piece length too large");
    meta.piece_length = piece_length->int_value;

    const BValue* pieces = info->find("pieces");
    if (pieces == nullptr || !pieces->is_string()) return fail_with(err, "missing pieces");
    if (pieces->str.size() % kSha1Len != 0) {
        return fail_with(err, "pieces length is not a multiple of 20");
    }
    meta.pieces.resize(pieces->str.size() / kSha1Len);
    for (size_t i = 0; i < meta.pieces.size(); ++i) {
        std::memcpy(meta.pieces[i].data(), pieces->str.data() + i * kSha1Len, kSha1Len);
    }

    const BValue* files = info->find("files");
    const BValue* length = info->find("length");
    if (files != nullptr) {
        if (!files->is_list() || files->list.empty()) return fail_with(err, "bad files list");
        meta.single_file = false;
        int64_t offset = 0;
        for (const BValue& item : files->list) {
            if (!item.is_dict()) return fail_with(err, "file entry is not a dict");
            const BValue* file_len = item.find("length");
            if (file_len == nullptr || !file_len->is_int() || file_len->int_value < 0) {
                return fail_with(err, "bad file length");
            }
            const BValue* path = item.find("path");
            if (path == nullptr || !path->is_list() || path->list.empty()) {
                return fail_with(err, "bad file path");
            }
            std::string raw_path;
            bool first_segment = true;
            for (const BValue& segment : path->list) {
                if (!segment.is_string()) return fail_with(err, "bad file path segment");
                if (!first_segment) raw_path.push_back('/');
                first_segment = false;
                raw_path += segment.str;  // 保留空段，交给 normalize_rel_path 拒绝
            }
            FileEntry entry;
            if (!normalize_rel_path(raw_path, &entry.path)) return fail_with(err, "unsafe file path");
            if (offset > INT64_MAX - file_len->int_value) return fail_with(err, "size overflow");
            entry.length = file_len->int_value;
            entry.offset = offset;
            offset += entry.length;
            meta.files.push_back(std::move(entry));
        }
        meta.total_size = offset;
    } else if (length != nullptr) {
        if (!length->is_int() || length->int_value < 0) return fail_with(err, "bad length");
        meta.single_file = true;
        FileEntry entry;
        entry.path = meta.name;
        entry.length = length->int_value;
        entry.offset = 0;
        meta.files.push_back(entry);
        meta.total_size = length->int_value;
    } else {
        return fail_with(err, "missing length/files");
    }

    if (meta.total_size > INT64_MAX - meta.piece_length) return fail_with(err, "size overflow");
    const int64_t expected_pieces =
        (meta.total_size == 0) ? 0 : (meta.total_size + meta.piece_length - 1) / meta.piece_length;
    if (static_cast<int64_t>(meta.pieces.size()) != expected_pieces) {
        return fail_with(err, "piece count does not match total size");
    }

    const BValue* announce = root.find("announce");
    if (announce != nullptr && announce->is_string() && !announce->str.empty()) {
        meta.announce_urls.push_back(announce->str);
    }
    const BValue* announce_list = root.find("announce-list");
    if (announce_list != nullptr && announce_list->is_list()) {
        for (const BValue& tier : announce_list->list) {
            if (tier.is_list()) {
                for (const BValue& url : tier.list) {
                    if (!url.is_string() || url.str.empty()) continue;
                    bool dup = false;
                    for (const std::string& seen : meta.announce_urls) {
                        if (seen == url.str) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) meta.announce_urls.push_back(url.str);
                }
            } else if (tier.is_string() && !tier.str.empty()) {
                // 容忍个别客户端生成的非标准 announce-list（平铺字符串）。
                bool dup = false;
                for (const std::string& seen : meta.announce_urls) {
                    if (seen == tier.str) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) meta.announce_urls.push_back(tier.str);
            }
        }
    }

    meta.comment = root.str_or("comment", std::string());
    meta.created_by = root.str_or("created by", std::string());
    meta.creation_date = root.int_or("creation date", 0);
    meta.is_private = info->int_or("private", 0) == 1;

    if (!meta.valid()) return fail_with(err, "metadata self-check failed");
    out = std::move(meta);
    if (err != nullptr) err->clear();
    return true;
}

std::string torrent_meta_json(const TorrentMeta& meta) {
    std::string json;
    json.reserve(512 + meta.files.size() * 80 + meta.announce_urls.size() * 64);
    json += "{\"info_hash\":\"";
    json += hex_encode(meta.info_hash);
    json += "\",\"name\":\"";
    json_escape(meta.name, json);
    json += "\",\"piece_length\":";
    json += std::to_string(meta.piece_length);
    json += ",\"piece_count\":";
    json += std::to_string(meta.piece_count());
    json += ",\"total_size\":";
    json += std::to_string(meta.total_size);
    json += ",\"single_file\":";
    json += meta.single_file ? "true" : "false";
    json += ",\"private\":";
    json += meta.is_private ? "true" : "false";
    json += ",\"creation_date\":";
    json += std::to_string(meta.creation_date);
    json += ",\"comment\":\"";
    json_escape(meta.comment, json);
    json += "\",\"created_by\":\"";
    json_escape(meta.created_by, json);
    json += "\",\"announce_urls\":[";
    for (size_t i = 0; i < meta.announce_urls.size(); ++i) {
        if (i != 0) json.push_back(',');
        json.push_back('"');
        json_escape(meta.announce_urls[i], json);
        json.push_back('"');
    }
    json += "],\"files\":[";
    for (size_t i = 0; i < meta.files.size(); ++i) {
        if (i != 0) json.push_back(',');
        json += "{\"path\":\"";
        json_escape(meta.files[i].path, json);
        json += "\",\"length\":";
        json += std::to_string(meta.files[i].length);
        json += ",\"offset\":";
        json += std::to_string(meta.files[i].offset);
        json.push_back('}');
    }
    json += "]}";
    return json;
}

std::string save_path_for_file(const TorrentMeta& meta, int file_index,
                               const std::string& save_dir) {
    if (file_index < 0 || file_index >= static_cast<int>(meta.files.size())) return std::string();
    std::string base = save_dir;
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) base.pop_back();
    auto append = [&base](const std::string& comp) {
        if (!base.empty()) base.push_back('\\');
        base += comp;
    };
    if (meta.single_file) {
        append(meta.files[file_index].path);
    } else {
        append(meta.name);
        std::string rel = meta.files[file_index].path;
        for (char& ch : rel) {
            if (ch == '/') ch = '\\';
        }
        append(rel);
    }
    return base;
}

}  // namespace fastbt
