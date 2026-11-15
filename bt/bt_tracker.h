#pragma once
// fastbt — tracker announce（HTTP(S) via WinHTTP + UDP BEP15）。
// 本层只实现“一次 announce”的阻塞调用；定时器、重试调度、事件语义由 engine 负责。

#include "bt_common.h"

#include <atomic>
#include <string>
#include <vector>

namespace fastbt {

// 事件码：HTTP 用 started/stopped/completed 文本；BEP15 用 0/1/2/3 数值，二者一一对应。
enum TrackerEvent {
    kTrackerEventNone = 0,
    kTrackerEventCompleted = 1,
    kTrackerEventStarted = 2,
    kTrackerEventStopped = 3,
};

struct AnnounceRequest {
    std::string url;          // http(s):// 或 udp:// announce URL
    Sha1Digest info_hash{};
    std::string peer_id;      // 必须恰好 20 字节
    uint16_t port = 0;        // v1 不监听，通常 0
    int64_t uploaded = 0;
    int64_t downloaded = 0;
    int64_t left = 0;         // 磁力元数据未知时按 0 上报
    int event = kTrackerEventNone;
    int num_want = 50;
    bool magnet = false;      // true = 元数据未到手（left/total 未知）
    std::string proxy;        // http://host:port；仅 HTTP(S) 使用，空 = 直连
};

struct AnnounceResponse {
    bool ok = false;
    std::string error;
    int32_t interval = 1800;      // 秒
    int32_t min_interval = 0;     // 秒
    int32_t seeds = 0;            // complete
    int32_t leechers = 0;         // incomplete
    std::vector<PeerAddr> peers;
};

bool tracker_url_is_udp(const std::string& url);

// 阻塞执行一次 announce（含有限重试/退避）；cancel 置位时尽快返回失败。
AnnounceResponse tracker_announce(const AnnounceRequest& req, int timeout_ms,
                                  const std::atomic<bool>* cancel);
// 单元测试/复用用：不做 URL 分发，直接走对应传输层。
AnnounceResponse tracker_announce_http(const AnnounceRequest& req, int timeout_ms,
                                       const std::atomic<bool>* cancel);
AnnounceResponse tracker_announce_udp(const AnnounceRequest& req, int timeout_ms,
                                      const std::atomic<bool>* cancel);

}  // namespace fastbt
