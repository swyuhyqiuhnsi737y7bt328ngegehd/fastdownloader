#pragma once
// fastbt — 分片与文件之间的映射、落盘、读回校验、续传校验。

#include "bt_common.h"
#include "bt_torrent_meta.h"

namespace fastbt {

class Storage {
public:
    Storage();
    ~Storage();

    // 创建目录并按需打开文件；不预分配。失败写 *err。
    bool open(const TorrentMeta& meta, const std::string& save_dir, std::string* err);
    void close();

    bool is_open() const { return opened_; }
    const TorrentMeta& meta() const { return meta_; }
    const std::string& save_dir() const { return save_dir_; }

    // 记录磁盘上已有数据对应的 piece 集合（断点续传用，不读盘、只按文件大小推断）。
    void scan_existing(std::vector<bool>* have_pieces) const;

    // 读取一个完整 piece；返回 false 表示短读/IO 错误。
    bool read_piece(int index, uint8_t* buffer, int64_t buffer_len, std::string* err);
    // 覆盖写一个完整 piece（分片边界可跨文件）。
    bool write_piece(int index, const uint8_t* data, int64_t len, std::string* err);
    // 读回并核对 SHA1。
    bool verify_piece(int index, std::string* err);
    // 该 piece 覆盖的文件区间是否已完整存在（只看文件大小）。
    bool piece_available(int index) const;

    void flush();

    // 删除本 torrent 的所有数据文件（remove(delete_files=1) 用）。
    bool delete_files(std::string* err);

private:
    bool file_fully_present(const FileEntry& entry) const;
    std::wstring full_path(int file_index) const;
    bool open_file(int file_index, std::string* err);

    TorrentMeta meta_;
    std::string save_dir_;
    std::vector<FILE*> files_;
    bool opened_ = false;
};

}  // namespace fastbt
