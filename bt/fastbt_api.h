// fastbt - .torrent download engine (native C++ / DLL)
//
// 稳定 C ABI：Python 侧用 ctypes 调用。ABI 版本变化时同时提升 FD_BT_ABI_VERSION。
// 所有字符串参数/返回均为 UTF-8（Windows 路径在内部转 UTF-16 处理）。
// 错误码：0 成功，负数为错误；详细错误信息用 fd_bt_get_last_error 取。

#ifndef FASTBT_API_H
#define FASTBT_API_H

#include <stdint.h>

#ifdef _WIN32
#  ifdef FASTBT_BUILD_DLL
#    define FASTBT_API __declspec(dllexport)
#  else
#    define FASTBT_API __declspec(dllimport)
#  endif
#else
#  define FASTBT_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FD_BT_ABI_VERSION 1

#define FD_BT_HASH_HEX_LEN 41
#define FD_BT_NAME_MAX 260
#define FD_BT_PATH_MAX 520
#define FD_BT_ERROR_MAX 512

/* 错误码 */
#define FD_BT_OK 0
#define FD_BT_ERR_INVALID_ARG (-1)
#define FD_BT_ERR_NOT_INITIALIZED (-2)
#define FD_BT_ERR_NOT_FOUND (-3)
#define FD_BT_ERR_IO (-4)
#define FD_BT_ERR_PARSE (-5)
#define FD_BT_ERR_UNSUPPORTED (-6)
#define FD_BT_ERR_INTERNAL (-7)
#define FD_BT_ERR_BUSY (-8)

typedef enum fd_bt_state {
    FD_BT_STATE_IDLE = 0,        /* 已加入但未开始 */
    FD_BT_STATE_METADATA = 1,    /* 磁力任务：通过 tracker/DHT + peers 获取元数据中 */
    FD_BT_STATE_CHECKING = 2,    /* 校验/续传扫描中 */
    FD_BT_STATE_DOWNLOADING = 3,
    FD_BT_STATE_PAUSED = 4,
    FD_BT_STATE_COMPLETED = 5,
    FD_BT_STATE_ERROR = 6,
    FD_BT_STATE_STOPPED = 7
} fd_bt_state;

/* 初始化配置。字符串指针只在 fd_bt_init 调用期间读取，调用方可立即释放。 */
typedef struct fd_bt_config {
    const char* data_dir;      /* UTF-8：元数据/续传目录；NULL 或空 = 不持久化 */
    const char* proxy;         /* UTF-8：http(s):// 或 socks5://host:port；NULL/空 = 直连。
                                  http(s) 同时用于 tracker 与 peer（CONNECT）；socks5 只用于 peer */
    const char* dht_bootstrap; /* UTF-8：逗号分隔 host:port；NULL/空 = 内置公共 DHT 节点 */
    int32_t listen_port;       /* 做种监听端口；0 = 自动端口。enable_upload=0 时不监听 */
    int32_t connection_limit;  /* 总连接数上限；0 = 默认 50 */
    int64_t download_limit;    /* bytes/s；0 = 不限 */
    int64_t upload_limit;      /* 上传限速 bytes/s；0 = 不限（仅 enable_upload=1 时生效） */
    int32_t enable_upload;     /* 1 = 允许上传/做种（默认 0，只下载） */
    int32_t verify_on_add;     /* 1 = 添加时校验已有数据（续传），0 = 不校验 */
    int32_t dht_enabled;       /* 1 = 磁力任务用 DHT 找 peer（默认 1）；0 = 只用 tracker */
    int32_t flags;             /* 预留，0 */
} fd_bt_config;

/* 任务状态快照。字段布局与 torrent_engine.py 的 ctypes.Structure 必须一致，
 * 由 fd_bt_status_size() 与 ABI 测试守护。 */
typedef struct fd_bt_status {
    int32_t abi_version;
    int32_t torrent_id;
    int32_t state;         /* fd_bt_state */
    int32_t error_code;    /* FD_BT_ERR_* */
    int64_t total_bytes;
    int64_t done_bytes;        /* 已完成（校验通过）的字节 */
    int64_t downloaded_bytes;  /* 本次会话网络下载字节 */
    int64_t uploaded_bytes;
    int64_t down_speed;        /* bytes/s */
    int64_t up_speed;
    int32_t piece_count;
    int32_t piece_done;
    int32_t peers_connected;
    int32_t seeds_connected;
    int32_t tracker_count;
    int32_t tracker_ok;
    char info_hash_hex[FD_BT_HASH_HEX_LEN];
    char name[FD_BT_NAME_MAX];
    char save_path[FD_BT_PATH_MAX];
    char error_msg[FD_BT_ERROR_MAX];
} fd_bt_status;

/* ---- 生命周期 ---- */
FASTBT_API int32_t fd_bt_abi_version(void);
FASTBT_API const char* fd_bt_version(void);
FASTBT_API int32_t fd_bt_status_size(void);  /* sizeof(fd_bt_status)，ABI 自检 */
FASTBT_API int32_t fd_bt_config_size(void);  /* sizeof(fd_bt_config) */

/* 初始化全局引擎。重复调用返回 FD_BT_ERR_BUSY。 */
FASTBT_API int32_t fd_bt_init(const fd_bt_config* config);
/* 停止所有任务并关闭引擎；之后可再次 init。 */
FASTBT_API void fd_bt_shutdown(void);

/* ---- 任务 ---- */
/* 添加 .torrent 文件任务，返回 id（写入 *out_id）。
 * start_paused: 1 = 加入后保持 IDLE/PAUSED 等待 fd_bt_start。 */
FASTBT_API int32_t fd_bt_add_torrent_file(const char* torrent_path_utf8,
                                          const char* save_dir_utf8,
                                          int32_t start_paused,
                                          int32_t* out_id);
/* 磁力链任务：先用 tracker/DHT 找 peer 并交换元数据（BEP9），再下载。 */
FASTBT_API int32_t fd_bt_add_magnet(const char* magnet_utf8,
                                    const char* save_dir_utf8,
                                    int32_t start_paused,
                                    int32_t* out_id);

FASTBT_API int32_t fd_bt_start(int32_t torrent_id);
FASTBT_API int32_t fd_bt_pause(int32_t torrent_id);
FASTBT_API int32_t fd_bt_stop(int32_t torrent_id);
FASTBT_API int32_t fd_bt_remove(int32_t torrent_id, int32_t delete_files);

/* ---- 查询 ---- */
FASTBT_API int32_t fd_bt_get_status(int32_t torrent_id, fd_bt_status* out);
/* 任务详情 JSON（文件列表/tracker 等）。返回所需缓冲区大小（含 NUL）；
 * buf_len 不足时不写入内容，仅返回所需大小。成功返回写入长度（不含 NUL）。 */
FASTBT_API int32_t fd_bt_get_info_json(int32_t torrent_id, char* buf, int32_t buf_len);
/* 原始 .torrent 字节（任务由 torrent 文件添加时），语义同上。 */
FASTBT_API int32_t fd_bt_get_torrent_file(int32_t torrent_id, char* buf, int32_t buf_len);
FASTBT_API int32_t fd_bt_count(void);

/* ---- 全局设置 ---- */
FASTBT_API int32_t fd_bt_set_limits(int64_t download_bytes_per_sec,
                                    int64_t upload_bytes_per_sec);

/* 取本线程最近一次错误的可读信息（UTF-8）。返回写入长度，失败负数。 */
FASTBT_API int32_t fd_bt_get_last_error(char* buf, int32_t buf_len);

#ifdef __cplusplus
}
#endif

#endif /* FASTBT_API_H */
