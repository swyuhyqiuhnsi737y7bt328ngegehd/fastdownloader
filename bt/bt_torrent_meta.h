#pragma once
// fastbt — .torrent 元数据解析。

#include "bt_common.h"

namespace fastbt {

struct TorrentMeta {
    // info dict 的原始 bencode 字节（握手、infohash、后续磁力元数据交换都要用）。
    std::string info_raw;
    Sha1Digest info_hash{};  // SHA1(info_raw)

    std::string name;         // torrent 名（单文件时即文件名）
    int64_t piece_length = 0;
    std::vector<Sha1Digest> pieces;
    std::vector<FileEntry> files;  // 单文件时也只有一个元素
    int64_t total_size = 0;
    bool single_file = false;

    std::vector<std::string> announce_urls;  // announce + announce-list（已去重）
    std::string comment;
    std::string created_by;
    int64_t creation_date = 0;
    bool is_private = false;

    int piece_count() const { return static_cast<int>(pieces.size()); }
    int64_t piece_size(int index) const;    // 最后一片可能更短
    int64_t piece_offset(int index) const;  // index * piece_length
    // 是否含有合法的路径/大小（解析后自检用）。
    bool valid() const;
};

// 从 .torrent 文件字节解析；失败写 *err。
bool parse_torrent_meta(const std::string& torrent_bytes, TorrentMeta& out, std::string* err);

// 供 C API 输出任务详情（文件列表、tracker 等）的 JSON。
std::string torrent_meta_json(const TorrentMeta& meta);

// 计算保存路径。单文件 -> save_dir/name；多文件 -> save_dir/name/<relpath>。
std::string save_path_for_file(const TorrentMeta& meta, int file_index,
                               const std::string& save_dir);

}  // namespace fastbt
