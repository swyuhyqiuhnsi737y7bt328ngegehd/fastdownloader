// fastbt — 分片 <-> 文件映射、落盘、读回校验、断点续传扫描、清理。
#include "bt_storage.h"

#include "bt_sha1.h"

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace fastbt {
namespace {

constexpr DWORD kMaxPathW = 32768;

std::string win_err_text(DWORD code) {
    if (code == 0) return std::string();
    wchar_t* buffer = nullptr;
    const DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::string out;
    if (len != 0 && buffer != nullptr) {
        std::wstring wide(buffer, len);
        while (!wide.empty() &&
               (wide.back() == L'\r' || wide.back() == L'\n' || wide.back() == L' ')) {
            wide.pop_back();
        }
        out = utf8_from_wide(wide.c_str());
    }
    if (buffer != nullptr) LocalFree(buffer);
    if (out.empty()) out = "win32 error " + std::to_string(code);
    return out;
}

bool is_directory(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// 递归创建目录（宽字符 API；相对路径与盘符路径均可）。
bool ensure_dir(const std::wstring& dir, std::string* err) {
    if (dir.empty()) {
        if (err != nullptr) *err = "storage: empty directory path";
        return false;
    }
    if (is_directory(dir)) return true;
    const size_t slash = dir.find_last_of(L"\\/");
    const bool drive_root = (slash == 2 && dir.size() >= 2 && dir[1] == L':');
    if (slash != std::wstring::npos && slash > 0 && !drive_root) {
        if (!ensure_dir(dir.substr(0, slash), err)) return false;
    }
    if (CreateDirectoryW(dir.c_str(), nullptr)) return true;
    const DWORD code = GetLastError();
    if (code == ERROR_ALREADY_EXISTS && is_directory(dir)) return true;
    if (err != nullptr) {
        *err = "storage: cannot create directory " + utf8_from_wide(dir.c_str()) + ": " +
               win_err_text(code);
    }
    return false;
}

bool file_size(const std::wstring& path, int64_t* out_size, bool* out_exists) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        if (out_exists != nullptr) *out_exists = false;
        return false;
    }
    if (out_exists != nullptr) *out_exists = true;
    if (out_size != nullptr) {
        *out_size = (static_cast<int64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    }
    return true;
}

std::wstring canonical_path(const std::wstring& path) {
    if (path.empty()) return path;
    std::vector<wchar_t> buffer(kMaxPathW);
    const DWORD len =
        GetFullPathNameW(path.c_str(), kMaxPathW, buffer.data(), nullptr);
    if (len == 0 || len >= kMaxPathW) return path;
    return std::wstring(buffer.data(), len);
}

// 严格校验 file_path 位于 root_dir 内（大小写不敏感），防止越权删除。
bool path_inside_root(const std::wstring& file_path, const std::wstring& root_dir) {
    std::wstring root = canonical_path(root_dir);
    while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) root.pop_back();
    if (root.empty()) return false;
    const std::wstring file = canonical_path(file_path);
    const std::wstring prefix = root + L"\\";
    if (file.size() <= prefix.size()) return false;
    const int cmp = CompareStringOrdinal(file.c_str(), static_cast<int>(prefix.size()),
                                         prefix.c_str(), static_cast<int>(prefix.size()), TRUE);
    return cmp == CSTR_EQUAL;
}

// 后序删除空目录树；只要目录里还有文件就保留并返回 false。
bool remove_empty_tree(const std::wstring& dir) {
    if (!is_directory(dir)) return false;
    bool all_empty = true;
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW((dir + L"\\*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) return false;
    do {
        if (data.cFileName[0] == L'.' &&
            (data.cFileName[1] == L'\0' ||
             (data.cFileName[1] == L'.' && data.cFileName[2] == L'\0'))) {
            continue;
        }
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (!remove_empty_tree(dir + L"\\" + data.cFileName)) all_empty = false;
        } else {
            all_empty = false;
        }
    } while (FindNextFileW(handle, &data));
    FindClose(handle);
    if (!all_empty) return false;
    return RemoveDirectoryW(dir.c_str()) != 0;
}

bool fail_msg(std::string* err, const std::string& msg) {
    if (err != nullptr) *err = "storage: " + msg;
    return false;
}

}  // namespace

Storage::Storage() = default;

Storage::~Storage() { close(); }

bool Storage::open(const TorrentMeta& meta, const std::string& save_dir, std::string* err) {
    close();
    if (err != nullptr) err->clear();
    if (!meta.valid()) return fail_msg(err, "invalid torrent metadata");
    if (save_dir.empty()) return fail_msg(err, "empty save directory");
    meta_ = meta;
    save_dir_ = save_dir;
    if (!ensure_dir(wide_from_utf8(save_dir_), err)) return false;
    files_.assign(meta_.files.size(), nullptr);
    // 创建目录与 0 字节文件（不预分配），文件句柄按需打开：避免多文件 torrent 一次
    // 占用成百上千个 FILE* 句柄（CRT 默认上限 512）。
    for (size_t i = 0; i < meta_.files.size(); ++i) {
        const std::wstring path = full_path(static_cast<int>(i));
        const size_t slash = path.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash > 0) {
            if (!ensure_dir(path.substr(0, slash), err)) {
                close();
                return false;
            }
        }
        const DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                if (err != nullptr) {
                    *err = "storage: path is a directory: " + utf8_from_wide(path.c_str());
                }
                close();
                return false;
            }
            continue;  // 已存在的文件保持原样
        }
        FILE* file = _wfopen(path.c_str(), L"wb");
        if (file == nullptr) {
            if (err != nullptr) {
                *err = "storage: cannot create " + utf8_from_wide(path.c_str()) + " (errno " +
                       std::to_string(errno) + ")";
            }
            close();
            return false;
        }
        std::fclose(file);
    }
    opened_ = true;
    return true;
}

void Storage::close() {
    for (FILE*& file : files_) {
        if (file != nullptr) {
            std::fclose(file);
            file = nullptr;
        }
    }
    files_.clear();
    opened_ = false;
}

std::wstring Storage::full_path(int file_index) const {
    return wide_from_utf8(save_path_for_file(meta_, file_index, save_dir_));
}

bool Storage::open_file(int file_index, std::string* err) {
    if (file_index < 0 || file_index >= static_cast<int>(meta_.files.size())) {
        return fail_msg(err, "file index out of range");
    }
    if (files_.size() != meta_.files.size()) return fail_msg(err, "storage not open");
    const std::wstring path = full_path(file_index);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 0) {
        if (!ensure_dir(path.substr(0, slash), err)) return false;
    }
    FILE* file = _wfopen(path.c_str(), L"r+b");
    if (file == nullptr) file = _wfopen(path.c_str(), L"wb+");
    if (file == nullptr) {
        return fail_msg(err, "cannot open " + utf8_from_wide(path.c_str()) + " (errno " +
                                  std::to_string(errno) + ")");
    }
    files_[file_index] = file;
    return true;
}

bool Storage::file_fully_present(const FileEntry& entry) const {
    if (entry.length <= 0) return true;
    int file_index = -1;
    for (size_t i = 0; i < meta_.files.size(); ++i) {
        if (meta_.files[i].offset == entry.offset && meta_.files[i].path == entry.path) {
            file_index = static_cast<int>(i);
            break;
        }
    }
    if (file_index < 0) return false;
    int64_t size = 0;
    bool exists = false;
    file_size(full_path(file_index), &size, &exists);
    return exists && size >= entry.length;
}

void Storage::scan_existing(std::vector<bool>* have_pieces) const {
    if (have_pieces == nullptr) return;
    have_pieces->assign(static_cast<size_t>(meta_.piece_count()), false);
    for (int i = 0; i < meta_.piece_count(); ++i) {
        (*have_pieces)[static_cast<size_t>(i)] = piece_available(i);
    }
}

bool Storage::piece_available(int index) const {
    if (save_dir_.empty() || meta_.files.empty()) return false;
    const int64_t size = meta_.piece_size(index);
    if (size <= 0) return false;
    const int64_t begin = meta_.piece_offset(index);
    const int64_t end = begin + size;
    bool covered = false;
    for (size_t i = 0; i < meta_.files.size(); ++i) {
        const FileEntry& entry = meta_.files[i];
        if (entry.length <= 0) continue;
        const int64_t file_end = entry.offset + entry.length;
        if (file_end <= begin || entry.offset >= end) continue;
        covered = true;
        const int64_t need_end = (end < file_end) ? end : file_end;
        if (need_end >= file_end) {
            if (!file_fully_present(entry)) return false;
        } else {
            int64_t actual = 0;
            bool exists = false;
            file_size(full_path(static_cast<int>(i)), &actual, &exists);
            if (!exists || actual < need_end - entry.offset) return false;
        }
    }
    return covered;
}

bool Storage::read_piece(int index, uint8_t* buffer, int64_t buffer_len, std::string* err) {
    if (err != nullptr) err->clear();
    if (!opened_ || files_.size() != meta_.files.size()) return fail_msg(err, "not open");
    if (buffer == nullptr) return fail_msg(err, "null buffer");
    const int64_t size = meta_.piece_size(index);
    if (size <= 0) return fail_msg(err, "invalid piece index " + std::to_string(index));
    if (buffer_len < size) {
        return fail_msg(err, "buffer too small for piece " + std::to_string(index));
    }
    const int64_t begin = meta_.piece_offset(index);
    const int64_t end = begin + size;
    for (size_t i = 0; i < meta_.files.size(); ++i) {
        const FileEntry& entry = meta_.files[i];
        if (entry.length <= 0) continue;
        const int64_t file_end = entry.offset + entry.length;
        if (file_end <= begin || entry.offset >= end) continue;
        const int64_t from = (begin > entry.offset) ? begin : entry.offset;
        const int64_t to = (end < file_end) ? end : file_end;
        if (files_[i] == nullptr && !open_file(static_cast<int>(i), err)) return false;
        FILE* file = files_[i];
        if (_fseeki64(file, from - entry.offset, SEEK_SET) != 0) {
            return fail_msg(err, "seek failed in " + utf8_from_wide(full_path(static_cast<int>(i)).c_str()));
        }
        const size_t want = static_cast<size_t>(to - from);
        const size_t got = std::fread(buffer + static_cast<size_t>(from - begin), 1, want, file);
        if (got != want) {
            return fail_msg(err, "short read in " + utf8_from_wide(full_path(static_cast<int>(i)).c_str()) +
                                      " (piece " + std::to_string(index) + ")");
        }
    }
    return true;
}

bool Storage::write_piece(int index, const uint8_t* data, int64_t len, std::string* err) {
    if (err != nullptr) err->clear();
    if (!opened_ || files_.size() != meta_.files.size()) return fail_msg(err, "not open");
    if (data == nullptr) return fail_msg(err, "null data");
    const int64_t size = meta_.piece_size(index);
    if (size <= 0) return fail_msg(err, "invalid piece index " + std::to_string(index));
    if (len < size) return fail_msg(err, "data too small for piece " + std::to_string(index));
    const int64_t begin = meta_.piece_offset(index);
    const int64_t end = begin + size;
    for (size_t i = 0; i < meta_.files.size(); ++i) {
        const FileEntry& entry = meta_.files[i];
        if (entry.length <= 0) continue;
        const int64_t file_end = entry.offset + entry.length;
        if (file_end <= begin || entry.offset >= end) continue;
        const int64_t from = (begin > entry.offset) ? begin : entry.offset;
        const int64_t to = (end < file_end) ? end : file_end;
        if (files_[i] == nullptr && !open_file(static_cast<int>(i), err)) return false;
        FILE* file = files_[i];
        if (_fseeki64(file, from - entry.offset, SEEK_SET) != 0) {
            return fail_msg(err, "seek failed in " + utf8_from_wide(full_path(static_cast<int>(i)).c_str()));
        }
        const size_t want = static_cast<size_t>(to - from);
        const size_t put = std::fwrite(data + static_cast<size_t>(from - begin), 1, want, file);
        if (put != want) {
            return fail_msg(err, "short write in " + utf8_from_wide(full_path(static_cast<int>(i)).c_str()) +
                                      " (piece " + std::to_string(index) + ")");
        }
        std::fflush(file);  // 让文件大小立即可见（piece_available/scan 按大小推断）
    }
    return true;
}

bool Storage::verify_piece(int index, std::string* err) {
    if (err != nullptr) err->clear();
    if (index < 0 || index >= meta_.piece_count()) {
        return fail_msg(err, "invalid piece index " + std::to_string(index));
    }
    const int64_t size = meta_.piece_size(index);
    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    if (!read_piece(index, buffer.data(), size, err)) return false;
    Sha1Digest digest;
    Sha1::hash(buffer.data(), buffer.size(), digest.data());
    if (digest != meta_.pieces[static_cast<size_t>(index)]) {
        return fail_msg(err, "piece " + std::to_string(index) + " hash mismatch");
    }
    return true;
}

void Storage::flush() {
    for (FILE* file : files_) {
        if (file != nullptr) std::fflush(file);
    }
}

bool Storage::delete_files(std::string* err) {
    if (err != nullptr) err->clear();
    close();
    if (meta_.files.empty()) return true;
    if (save_dir_.empty()) return fail_msg(err, "empty save directory");
    const std::wstring root = wide_from_utf8(save_dir_);
    bool ok = true;
    for (size_t i = 0; i < meta_.files.size(); ++i) {
        const std::wstring path = full_path(static_cast<int>(i));
        if (!path_inside_root(path, root)) {
            if (err != nullptr && err->empty()) {
                *err = "storage: refusing to delete outside save dir: " +
                       utf8_from_wide(path.c_str());
            }
            ok = false;
            continue;
        }
        if (DeleteFileW(path.c_str())) continue;
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) continue;
        if (err != nullptr && err->empty()) {
            *err = "storage: cannot delete " + utf8_from_wide(path.c_str()) + ": " +
                   win_err_text(code);
        }
        ok = false;
    }
    if (!meta_.single_file) {
        const std::wstring torrent_root = root + L"\\" + wide_from_utf8(meta_.name);
        if (path_inside_root(torrent_root, root)) remove_empty_tree(torrent_root);
    }
    return ok;
}

}  // namespace fastbt
