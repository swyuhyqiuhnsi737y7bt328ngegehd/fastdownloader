// fastbt 核心自测：SHA1 / bencode / torrent 元数据 / storage。
// 自包含 main()：输出 PASS/FAIL 计数，失败返回非 0。
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bt_bencode.h"
#include "bt_common.h"
#include "bt_sha1.h"
#include "bt_storage.h"
#include "bt_torrent_meta.h"

using namespace fastbt;

static int g_pass = 0;
static int g_fail = 0;

static void check_impl(bool ok, const char* expr, int line) {
    if (ok) {
        ++g_pass;
        return;
    }
    ++g_fail;
    std::printf("FAIL %s:%d: %s\n", __FILE__, line, expr);
}

static void check_str_impl(const std::string& got, const std::string& want, const char* expr,
                           int line) {
    if (got == want) {
        ++g_pass;
        return;
    }
    ++g_fail;
    std::printf("FAIL %s:%d: %s\n  got : %s\n  want: %s\n", __FILE__, line, expr, got.c_str(),
                want.c_str());
}

#define CHECK(expr) check_impl((expr), #expr, __LINE__)
#define CHECK_STR(got, want) check_str_impl((got), (want), #got " == " #want, __LINE__)

// ---------------------------------------------------------------- 基础工具

static std::string sha1_hex(const std::string& data) {
    Sha1Digest digest;
    Sha1::hash(data.data(), data.size(), digest.data());
    return hex_encode(digest);
}

static void test_common() {
    const uint8_t raw[4] = {0x00, 0x0f, 0xa5, 0xff};
    CHECK_STR(hex_encode(raw, 4), "000fa5ff");
    uint8_t back[4] = {0, 0, 0, 0};
    CHECK(hex_decode("000fa5ff", back, 4));
    CHECK(std::memcmp(back, raw, 4) == 0);
    CHECK(hex_decode("000FA5FF", back, 4));
    CHECK(!hex_decode("000fa5f", back, 4));
    CHECK(!hex_decode("000fa5fg", back, 4));
    CHECK(!hex_decode("000fa5ff00", back, 4));

    const std::string zh = "\xe4\xb8\x8b\xe8\xbd\xbd\xe4\xb8\xad\xe6\x96\x87";  // 下载中文
    CHECK_STR(utf8_from_wide(wide_from_utf8(zh).c_str()), zh);
    CHECK(wide_from_utf8(zh).size() == 4);
    CHECK(utf8_from_wide(nullptr).empty());
    CHECK(wide_from_utf8("").empty());

    const int64_t t0 = now_ms();
    CHECK(t0 > 0);
    sleep_ms(25);
    CHECK(now_ms() >= t0);  // 时钟不回退（不校验精度，避免计时器粒度导致偶发失败）
    sleep_ms(0);
}

// ---------------------------------------------------------------- SHA1

static void test_sha1() {
    CHECK_STR(sha1_hex(""), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    CHECK_STR(sha1_hex("abc"), "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK_STR(sha1_hex("The quick brown fox jumps over the lazy dog"),
              "2fd4e1c67a2d28fced849ee1bb76e7391b93eb12");
    CHECK_STR(sha1_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    CHECK_STR(sha1_hex(std::string(1000000, 'a')),
              "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
    // 分块 update == 一次性 hash（覆盖 56/64/65 字节边界与空 update）
    for (const size_t len : {0u, 1u, 55u, 56u, 63u, 64u, 65u, 129u}) {
        const std::string data = std::string(len, 'x') + std::string(len / 2, 'y');
        Sha1 ctx;
        size_t pos = 0;
        while (pos < data.size()) {
            const size_t step = (pos % 7) + 1;
            const size_t take = (data.size() - pos < step) ? data.size() - pos : step;
            ctx.update(data.data() + pos, take);
            pos += take;
        }
        uint8_t out[kSha1Len];
        ctx.final(out);
        CHECK_STR(hex_encode(out, kSha1Len), sha1_hex(data));
    }
}

// ---------------------------------------------------------------- bencode

static void test_bencode() {
    BValue v;
    std::string err;
    CHECK(bencode_parse("i42e", v, &err));
    CHECK(v.is_int() && v.int_value == 42);
    CHECK(v.raw_begin == 0 && v.raw_end == 4);
    CHECK(bencode_parse("i-17e", v, &err) && v.int_value == -17);
    CHECK(bencode_parse("0:", v, &err) && v.is_string() && v.str.empty());
    CHECK(bencode_parse("4:spam", v, &err) && v.str == "spam");
    CHECK(bencode_parse("le", v, &err) && v.is_list() && v.list.empty());
    CHECK(bencode_parse("de", v, &err) && v.is_dict() && v.dict.empty());
    CHECK(bencode_parse("li1e3:abce", v, &err));
    CHECK(v.list.size() == 2 && v.list[0].int_value == 1 && v.list[1].str == "abc");

    const std::string dict_src = "d3:foo3:bar1:xi9e4:listli1ei2eee";
    CHECK(bencode_parse(dict_src, v, &err));
    CHECK(v.is_dict());
    const BValue* foo = v.find("foo");
    CHECK(foo != nullptr && foo->is_string() && foo->str == "bar");
    if (foo != nullptr) {
        CHECK_STR(dict_src.substr(foo->raw_begin, foo->raw_end - foo->raw_begin), "3:bar");
    }
    const BValue* list = v.find("list");
    CHECK(list != nullptr && list->is_list() && list->list.size() == 2);
    if (list != nullptr) {
        CHECK_STR(dict_src.substr(list->raw_begin, list->raw_end - list->raw_begin), "li1ei2ee");
        CHECK(list->raw_begin == 23 && list->raw_end == 31);
    }
    CHECK(v.int_or("x", 0) == 9);
    CHECK(v.int_or("nope", 7) == 7);
    CHECK_STR(v.str_or("foo", ""), "bar");
    CHECK_STR(v.str_or("nope", "def"), "def");
    CHECK(v.find("nope") == nullptr);
    CHECK_STR(bencode_encode(v), dict_src);

    BValue round;
    CHECK(bencode_parse(bencode_encode(v), round, &err));
    CHECK_STR(bencode_encode(round), dict_src);

    const std::string bin("3:a\0b", 5);
    CHECK(bencode_parse(bin, v, &err) && v.is_string() && v.str.size() == 3);
    CHECK(bencode_parse("i9223372036854775807e", v, &err) && v.int_value == INT64_MAX);
    CHECK(bencode_parse("i-9223372036854775808e", v, &err) && v.int_value == INT64_MIN);

    const char* bad[] = {"",  "i",     "ie",    "i12",  "i-0e",   "i03e", "i+1e", "i1.5e",
                         "3:ab", "10:short", "l", "li1e", "d",      "d3:foo", "d3:fooe",
                         "di1ei2ee", "i1eX", "  i1e", "e",    "l1:aeX"};
    for (const char* src : bad) {
        BValue tmp;
        std::string perr;
        CHECK(!bencode_parse(src, tmp, &perr));
        CHECK(!perr.empty());
    }

    std::string deep(70, 'l');
    deep.append(70, 'e');
    BValue tmp;
    std::string perr;
    CHECK(!bencode_parse(deep, tmp, &perr));
    std::string ok_deep(60, 'l');
    ok_deep.append(60, 'e');
    CHECK(bencode_parse(ok_deep, tmp, &perr));
}

// ---------------------------------------------------------------- torrent 构造

static std::string benc_str(const std::string& s) { return std::to_string(s.size()) + ":" + s; }
static std::string benc_int(int64_t v) { return "i" + std::to_string(v) + "e"; }

static std::string make_pieces(const std::vector<std::string>& chunks) {
    std::string pieces;
    for (const std::string& chunk : chunks) {
        Sha1Digest digest;
        Sha1::hash(chunk.data(), chunk.size(), digest.data());
        pieces.append(reinterpret_cast<const char*>(digest.data()), kSha1Len);
    }
    return pieces;
}

static std::string make_single_info(const std::string& name, int64_t piece_len,
                                    const std::string& pieces, int64_t length) {
    return "d" + std::string("6:length") + benc_int(length) + "4:name" + benc_str(name) +
           "12:piece length" + benc_int(piece_len) + "6:pieces" + benc_str(pieces) + "e";
}

static std::string make_multi_info(const std::string& name, int64_t piece_len,
                                   const std::string& pieces,
                                   const std::vector<std::pair<std::string, int64_t>>& files) {
    std::string list = "l";
    for (const auto& file : files) {
        std::string path = "l";
        size_t start = 0;
        while (true) {
            const size_t slash = file.first.find('/', start);
            const std::string seg = (slash == std::string::npos)
                                        ? file.first.substr(start)
                                        : file.first.substr(start, slash - start);
            path += benc_str(seg);
            if (slash == std::string::npos) break;
            start = slash + 1;
        }
        path += "e";
        list += "d6:length" + benc_int(file.second) + "4:path" + path + "e";
    }
    list += "e";
    return "d" + std::string("5:files") + list + "4:name" + benc_str(name) + "12:piece length" +
           benc_int(piece_len) + "6:pieces" + benc_str(pieces) + "e";
}

static std::string announce_list_of(const std::vector<std::vector<std::string>>& tiers) {
    std::string out = "l";
    for (const auto& tier : tiers) {
        out += "l";
        for (const std::string& url : tier) out += benc_str(url);
        out += "e";
    }
    return out + "e";
}

static std::string build_torrent(const std::string& info, const std::string& announce,
                                 const std::string& announce_list) {
    std::string root = "d";
    if (!announce.empty()) root += "8:announce" + benc_str(announce);
    if (!announce_list.empty()) root += "13:announce-list" + announce_list;
    root += "7:comment" + benc_str("hello");
    root += "10:created by" + benc_str("fastbt-test");
    root += "13:creation date" + benc_int(1700000000);
    root += "4:info" + info;
    return root + "e";
}

static std::string single_torrent_bytes(std::string* out_info = nullptr) {
    const std::string info = make_single_info("test.bin", 4, make_pieces({"0123", "4567", "89"}), 10);
    if (out_info != nullptr) *out_info = info;
    return build_torrent(info, "http://tracker1/announce",
                         announce_list_of({{"http://tracker1/announce"},
                                           {"http://tracker2/announce"}}));
}

static std::string multi_torrent_bytes(std::string* out_info = nullptr) {
    const std::string info =
        make_multi_info("pack", 4, make_pieces({"ABCD", "EFGH"}), {{"a.txt", 3}, {"dir/b.txt", 5}});
    if (out_info != nullptr) *out_info = info;
    return build_torrent(info, "", "");
}

static void expect_parse_fail(const std::string& bytes, const char* what) {
    TorrentMeta tmp;
    std::string perr;
    const bool ok = parse_torrent_meta(bytes, tmp, &perr);
    if (!ok && !perr.empty()) {
        ++g_pass;
        return;
    }
    ++g_fail;
    std::printf("FAIL expected parse error: %s (ok=%d err=%s)\n", what, ok ? 1 : 0, perr.c_str());
}

// ---------------------------------------------------------------- torrent 元数据

static void test_torrent_meta() {
    TorrentMeta meta;
    std::string err;
    std::string info;
    const std::string torrent = single_torrent_bytes(&info);
    CHECK(parse_torrent_meta(torrent, meta, &err));
    CHECK(err.empty());
    CHECK(meta.single_file);
    CHECK_STR(meta.name, "test.bin");
    CHECK(meta.piece_length == 4);
    CHECK(meta.piece_count() == 3);
    CHECK(meta.total_size == 10);
    CHECK(meta.files.size() == 1);
    CHECK_STR(meta.files[0].path, "test.bin");
    CHECK(meta.files[0].offset == 0 && meta.files[0].length == 10);
    CHECK_STR(meta.info_raw, info);
    CHECK_STR(hex_encode(meta.info_hash), sha1_hex(info));
    CHECK(meta.announce_urls.size() == 2);
    CHECK_STR(meta.announce_urls[0], "http://tracker1/announce");
    CHECK_STR(meta.announce_urls[1], "http://tracker2/announce");
    CHECK(meta.creation_date == 1700000000);
    CHECK_STR(meta.comment, "hello");
    CHECK_STR(meta.created_by, "fastbt-test");
    CHECK(!meta.is_private);
    CHECK(meta.valid());
    CHECK(meta.piece_size(0) == 4);
    CHECK(meta.piece_size(2) == 2);
    CHECK(meta.piece_offset(2) == 8);
    CHECK(meta.piece_size(3) == 0);
    CHECK(meta.piece_size(-1) == 0);
    CHECK_STR(save_path_for_file(meta, 0, "C:\\dl"), "C:\\dl\\test.bin");
    CHECK_STR(save_path_for_file(meta, 0, "C:\\dl\\"), "C:\\dl\\test.bin");
    CHECK(save_path_for_file(meta, 1, "C:\\dl").empty());

    const std::string json = torrent_meta_json(meta);
    CHECK(json.find("\"name\":\"test.bin\"") != std::string::npos);
    CHECK(json.find("\"info_hash\":\"" + hex_encode(meta.info_hash) + "\"") !=
          std::string::npos);
    CHECK(json.find("\"piece_count\":3") != std::string::npos);
    CHECK(json.find("\"total_size\":10") != std::string::npos);
    CHECK(json.find("\"single_file\":true") != std::string::npos);
    CHECK(json.find("\"announce_urls\":[") != std::string::npos);
    std::printf("META_JSON_SINGLE=%s\n", json.c_str());

    // private 标志 + 磁力合成 torrent（只有 info dict）
    std::string priv_info = info;
    priv_info.insert(priv_info.size() - 1, "7:private" + benc_int(1));
    const std::string synth = "d4:info" + priv_info + "e";
    TorrentMeta syn;
    CHECK(parse_torrent_meta(synth, syn, &err));
    CHECK(syn.is_private);
    CHECK_STR(syn.info_raw, priv_info);
    CHECK(syn.announce_urls.empty());
    CHECK(syn.piece_count() == 3);

    // 多文件
    TorrentMeta multi;
    CHECK(parse_torrent_meta(multi_torrent_bytes(), multi, &err));
    CHECK(!multi.single_file);
    CHECK(meta.valid());
    CHECK(multi.valid());
    CHECK(multi.piece_count() == 2);
    CHECK(multi.total_size == 8);
    CHECK(multi.files.size() == 2);
    CHECK_STR(multi.files[0].path, "a.txt");
    CHECK(multi.files[0].offset == 0 && multi.files[0].length == 3);
    CHECK_STR(multi.files[1].path, "dir/b.txt");
    CHECK(multi.files[1].offset == 3 && multi.files[1].length == 5);
    CHECK_STR(multi.name, "pack");
    CHECK(multi.announce_urls.empty());
    CHECK_STR(save_path_for_file(multi, 0, "D:\\dl"), "D:\\dl\\pack\\a.txt");
    CHECK_STR(save_path_for_file(multi, 1, "D:\\dl\\"), "D:\\dl\\pack\\dir\\b.txt");
    const std::string multi_json = torrent_meta_json(multi);
    CHECK(multi_json.find("\"single_file\":false") != std::string::npos);
    CHECK(multi_json.find("\"path\":\"dir/b.txt\"") != std::string::npos);
    std::printf("META_JSON_MULTI=%s\n", multi_json.c_str());

    // 路径穿越 / 非法路径必须拒绝
    const std::string piece1 = make_pieces({"abcd"});
    expect_parse_fail(build_torrent(make_single_info("../evil", 4, piece1, 4), "", ""),
                      "name ../evil");
    expect_parse_fail(build_torrent(make_single_info("..", 4, piece1, 4), "", ""), "name ..");
    expect_parse_fail(build_torrent(make_single_info("C:evil", 4, piece1, 4), "", ""),
                      "name with drive letter");
    expect_parse_fail(build_torrent(make_single_info("a\\b", 4, piece1, 4), "", ""),
                      "name with backslash");
    expect_parse_fail(
        build_torrent(make_multi_info("pack", 4, piece1, {{"../evil.txt", 4}}), "", ""),
        "file path ../evil.txt");
    expect_parse_fail(
        build_torrent(make_multi_info("pack", 4, piece1, {{"/abs.txt", 4}}), "", ""),
        "absolute file path");
    expect_parse_fail(
        build_torrent(make_multi_info("pack", 4, piece1, {{"a//b.txt", 4}}), "", ""),
        "empty path segment");
    expect_parse_fail(
        build_torrent(make_multi_info("pack", 4, piece1, {{"C:/x.txt", 4}}), "", ""),
        "path with drive letter");
    expect_parse_fail(
        build_torrent(make_multi_info("pack", 4, piece1, {{"a\\b.txt", 4}}), "", ""),
        "path with backslash");
    expect_parse_fail(build_torrent(make_multi_info("pack", 4, piece1,
                                                     {{std::string("bad\x01name", 8), 4}}),
                                    "", ""),
                      "path with control char");
    expect_parse_fail(build_torrent(make_multi_info("pack", 4, piece1, {{"trail.", 4}}), "", ""),
                      "path trailing dot");
    expect_parse_fail(build_torrent(make_single_info("ok.bin", 4, std::string(19, 'x'), 4), "", ""),
                      "pieces not multiple of 20");
    expect_parse_fail(build_torrent(make_single_info("ok.bin", 4, piece1, 8), "", ""),
                      "piece count mismatch");
    expect_parse_fail(build_torrent(make_single_info("ok.bin", 0, "", 0), "", ""),
                      "piece length zero");
    expect_parse_fail(build_torrent(make_single_info("big.bin", 512LL * 1024 * 1024, "", 0), "", ""),
                      "piece length too large");
    expect_parse_fail("", "empty data");
    expect_parse_fail("i1e", "root not dict");
    expect_parse_fail("de", "missing info");
    expect_parse_fail("d4:infoi1ee", "info not dict");
    const std::string no_size = "d4:name" + benc_str("x") + "12:piece length" + benc_int(4) +
                                "6:pieces" + benc_str(piece1) + "e";
    expect_parse_fail(build_torrent(no_size, "", ""), "missing length/files");
    expect_parse_fail("not bencode", "garbage");
}

// ---------------------------------------------------------------- storage

static std::wstring make_temp_dir() {
    wchar_t base[MAX_PATH + 1] = {0};
    const DWORD len = GetTempPathW(MAX_PATH, base);
    static int counter = 0;
    const std::wstring dir = std::wstring(base, len) + L"fastbt_core_" +
                             std::to_wstring(GetCurrentProcessId()) + L"_" +
                             std::to_wstring(++counter);
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

static bool write_file_wide(const std::wstring& path, const std::string& content) {
    FILE* file = _wfopen(path.c_str(), L"wb");
    if (file == nullptr) return false;
    const bool ok = std::fwrite(content.data(), 1, content.size(), file) == content.size();
    std::fclose(file);
    return ok;
}

static std::string read_file_wide(const std::wstring& path) {
    FILE* file = _wfopen(path.c_str(), L"rb");
    if (file == nullptr) return std::string();
    std::string out;
    char buffer[4096];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) out.append(buffer, got);
    std::fclose(file);
    return out;
}

static void test_storage_single() {
    TorrentMeta meta;
    std::string err;
    CHECK(parse_torrent_meta(single_torrent_bytes(), meta, &err));

    const std::wstring tmp = make_temp_dir();
    CHECK(GetFileAttributesW(tmp.c_str()) != INVALID_FILE_ATTRIBUTES);
    CHECK(write_file_wide(tmp + L"\\sentinel.txt", "keep"));
    const std::string save_dir = utf8_from_wide(tmp.c_str());

    Storage storage;
    CHECK(storage.open(meta, save_dir, &err));
    CHECK(storage.is_open());
    CHECK(err.empty());
    CHECK(storage.meta().piece_count() == 3);
    CHECK(read_file_wide(tmp + L"\\test.bin").empty());

    uint8_t buffer[16] = {0};
    CHECK(!storage.read_piece(0, buffer, 4, &err));
    CHECK(!err.empty());
    CHECK(!storage.verify_piece(0, &err));
    std::vector<bool> have;
    storage.scan_existing(&have);
    CHECK(have.size() == 3 && !have[0] && !have[1] && !have[2]);
    CHECK(!storage.read_piece(-1, buffer, 16, &err));
    CHECK(!storage.read_piece(3, buffer, 16, &err));
    CHECK(!storage.write_piece(0, buffer, 2, &err));

    CHECK(storage.write_piece(0, reinterpret_cast<const uint8_t*>("0123"), 4, &err));
    CHECK(storage.piece_available(0));
    CHECK(!storage.piece_available(1));
    storage.scan_existing(&have);
    CHECK(have[0] && !have[1] && !have[2]);
    CHECK(storage.read_piece(0, buffer, 4, &err));
    CHECK(std::memcmp(buffer, "0123", 4) == 0);
    CHECK(storage.verify_piece(0, &err));
    CHECK(storage.write_piece(1, reinterpret_cast<const uint8_t*>("4567"), 4, &err));
    CHECK(storage.write_piece(2, reinterpret_cast<const uint8_t*>("89"), 2, &err));
    storage.flush();
    CHECK(storage.verify_piece(1, &err));
    CHECK(storage.verify_piece(2, &err));
    CHECK(storage.read_piece(2, buffer, 2, &err));
    CHECK(std::memcmp(buffer, "89", 2) == 0);
    CHECK(!storage.read_piece(0, buffer, 3, &err));
    storage.scan_existing(&have);
    CHECK(have[0] && have[1] && have[2]);
    CHECK_STR(read_file_wide(tmp + L"\\test.bin"), "0123456789");

    // 篡改 -> verify 失败；恢复 -> 通过
    CHECK(storage.write_piece(0, reinterpret_cast<const uint8_t*>("XXXX"), 4, &err));
    CHECK(!storage.verify_piece(0, &err));
    CHECK(!err.empty());
    CHECK(storage.write_piece(0, reinterpret_cast<const uint8_t*>("0123"), 4, &err));
    CHECK(storage.verify_piece(0, &err));

    CHECK(storage.delete_files(&err));
    CHECK(!storage.is_open());
    CHECK(GetFileAttributesW((tmp + L"\\test.bin").c_str()) == INVALID_FILE_ATTRIBUTES);
    CHECK(GetFileAttributesW((tmp + L"\\sentinel.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    CHECK_STR(read_file_wide(tmp + L"\\sentinel.txt"), "keep");
    DeleteFileW((tmp + L"\\sentinel.txt").c_str());
    RemoveDirectoryW(tmp.c_str());
}

static void test_storage_multi() {
    TorrentMeta meta;
    std::string err;
    CHECK(parse_torrent_meta(multi_torrent_bytes(), meta, &err));

    const std::wstring tmp = make_temp_dir();
    const std::string save_dir = utf8_from_wide(tmp.c_str());
    // 保存目录不存在 -> open 递归创建
    const std::wstring nested = tmp + L"\\sub\\deep\\dl";
    const std::string nested_dir = utf8_from_wide(nested.c_str());
    Storage nested_storage;
    CHECK(nested_storage.open(meta, nested_dir, &err));
    CHECK(GetFileAttributesW(nested.c_str()) != INVALID_FILE_ATTRIBUTES);
    CHECK(nested_storage.delete_files(&err));
    RemoveDirectoryW(nested.c_str());
    RemoveDirectoryW((tmp + L"\\sub\\deep").c_str());
    RemoveDirectoryW((tmp + L"\\sub").c_str());
    RemoveDirectoryW(tmp.c_str());

    Storage storage;
    CHECK(storage.open(meta, save_dir, &err));
    CHECK(storage.write_piece(0, reinterpret_cast<const uint8_t*>("ABCD"), 4, &err));
    CHECK(storage.piece_available(0));
    CHECK(!storage.piece_available(1));
    CHECK_STR(read_file_wide(tmp + L"\\pack\\a.txt"), "ABC");
    CHECK_STR(read_file_wide(tmp + L"\\pack\\dir\\b.txt"), "D");
    CHECK(storage.write_piece(1, reinterpret_cast<const uint8_t*>("EFGH"), 4, &err));
    CHECK(storage.verify_piece(0, &err));
    CHECK(storage.verify_piece(1, &err));
    CHECK_STR(read_file_wide(tmp + L"\\pack\\a.txt"), "ABC");
    CHECK_STR(read_file_wide(tmp + L"\\pack\\dir\\b.txt"), "DEFGH");
    uint8_t buffer[8] = {0};
    CHECK(storage.read_piece(1, buffer, 4, &err));
    CHECK(std::memcmp(buffer, "EFGH", 4) == 0);
    std::vector<bool> have;
    storage.scan_existing(&have);
    CHECK(have.size() == 2 && have[0] && have[1]);

    CHECK(storage.delete_files(&err));
    CHECK(GetFileAttributesW((tmp + L"\\pack\\a.txt").c_str()) == INVALID_FILE_ATTRIBUTES);
    CHECK(GetFileAttributesW((tmp + L"\\pack\\dir\\b.txt").c_str()) ==
          INVALID_FILE_ATTRIBUTES);
    CHECK(GetFileAttributesW((tmp + L"\\pack").c_str()) == INVALID_FILE_ATTRIBUTES);
    RemoveDirectoryW(tmp.c_str());

    TorrentMeta invalid;
    Storage invalid_storage;
    CHECK(!invalid_storage.open(invalid, save_dir, &err));
    CHECK(!err.empty());
}

static uint32_t g_rng = 0x12345678u;

static uint32_t rnd() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

// 畸形输入冒烟：截断/翻字节/随机字节都必须返回错误而不是崩溃。
static void test_fuzz_smoke() {
    const std::string valid = single_torrent_bytes();
    int failures = 0;
    for (int iter = 0; iter < 4000; ++iter) {
        std::string bytes = valid;
        const int mode = iter % 3;
        if (mode == 0) {
            bytes.resize(rnd() % (bytes.size() + 1));
        } else if (mode == 1) {
            const int flips = 1 + static_cast<int>(rnd() % 4);
            for (int f = 0; f < flips; ++f) {
                bytes[rnd() % bytes.size()] = static_cast<char>(rnd() & 0xff);
            }
        } else {
            bytes.assign(rnd() % 200, '\0');
            for (char& c : bytes) c = static_cast<char>(rnd() & 0xff);
        }
        BValue value;
        std::string err;
        if (bencode_parse(bytes, value, &err)) {
            if (bencode_parse(bencode_encode(value), value, &err) == false && err.empty()) ++failures;
        }
        TorrentMeta meta;
        std::string terr;
        if (parse_torrent_meta(bytes, meta, &terr)) {
            if (!meta.valid() || terr.empty() == false) ++failures;
        }
    }
    CHECK(failures == 0);
}

// 供外部工具交叉校验：test_core.exe <torrent 路径> 解析并输出 JSON + info_hash。
static int verify_torrent_file(const char* path_utf8) {
    const std::string bytes = read_file_wide(wide_from_utf8(path_utf8));
    if (bytes.empty()) {
        std::printf("VERIFY_FAIL empty or unreadable torrent file\n");
        return 1;
    }
    TorrentMeta meta;
    std::string err;
    if (!parse_torrent_meta(bytes, meta, &err)) {
        std::printf("VERIFY_FAIL %s\n", err.c_str());
        return 1;
    }
    std::printf("VERIFY_HASH=%s\n", hex_encode(meta.info_hash).c_str());
    std::printf("VERIFY_JSON=%s\n", torrent_meta_json(meta).c_str());
    return 0;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 2) return verify_torrent_file(argv[1]);
    std::printf("fastbt core self-test\n");
    test_common();
    test_sha1();
    test_bencode();
    test_torrent_meta();
    test_storage_single();
    test_storage_multi();
    test_fuzz_smoke();
    std::printf("\n%s: %d passed, %d failed\n", g_fail == 0 ? "ALL PASS" : "FAILURES", g_pass,
                g_fail);
    return g_fail == 0 ? 0 : 1;
}
