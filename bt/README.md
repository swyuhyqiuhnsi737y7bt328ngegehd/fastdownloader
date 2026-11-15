# fastbt — 内置 BitTorrent 引擎（C++ / DLL）

fastdownloader 的原生 BT 下载引擎：C++17 实现，编译成 `fastbt.dll`，通过 C ABI
给 Python（ctypes）调用，再由 GUI/CLI 接入任务系统。

## 为什么是独立 DLL

- 协议栈与 Python 主程序解耦：崩溃隔离、可单独测试、可复用；
- C ABI 稳定，不依赖 CPython ABI（与 `plugins/plugin_api.h`、`downloader_api.h` 同一思路）；
- 源码运行和 Nuitka 打包都只是"把 fastbt.dll 放对位置"。

## 目录与职责

| 文件 | 说明 |
|------|------|
| `fastbt_api.h` | **对 Python 的 C ABI（冻结，不允许随意改）** |
| `bt_common.h` | 平台/基础类型（Windows 头、Sha1Digest、FileEntry、PeerAddr、工具） |
| `bt_sha1.h` | SHA-1（infohash / piece 校验） |
| `bt_bencode.h` | bencode 解码/编码 + 原始字节 span（infohash 必须用 info dict 原始字节） |
| `bt_torrent_meta.h` | .torrent 元数据解析（单文件/多文件、tracker、piece 哈希） |
| `bt_storage.h` | 分片 <-> 文件映射、落盘、读回校验、断点续传校验 |
| `bt_engine.h` | 引擎门面（C API 唯一依赖的 C++ 接口），内部线程/peer 管理 |
| `bt_tracker.h` | HTTP(S)（WinHTTP）/ UDP tracker announce |
| `bt_peer.h` | peer wire 协议（握手、位图、请求/分片、keep-alive、BEP10/BEP9 元数据交换） |
| `bt_dht.h` | DHT 节点（BEP5：bootstrap、get_peers、announce_peer），磁力任务用 |
| `c_api.cpp` | C ABI 实现：注册表、锁、UTF-8、错误码、状态快照 |
| `build_bt.bat` | MinGW g++ 构建 → `bt/dist/fastbt.dll` |

## 约束

- 只支持 Windows（目标就是本项目）。
- v1 范围：`.torrent` **和磁力链**下载（HTTP/HTTPS/UDP tracker、DHT(BEP5)、
  BEP10 扩展协议 + BEP9 元数据交换、单/多文件、分片 SHA1 校验、暂停/继续/停止、
  进度/速度/peer 统计、限速、续传校验）。
- 已支持 PEX（BEP11）：从 peer 交换节点（advertise ut_pex），补充 tracker/DHT 之外的 peer 来源。
- 已支持上传/做种（默认关闭，`enable_upload=1` 开启）：监听端口接收入站连接、
  unchoke + request→piece 上传、上传限速、上传速度/分享率统计；下载完成后保持连接继续做种。
  公网做种需要自行做 NAT/防火墙端口映射。
- 已支持 peer 连接代理：`http://` 用 HTTP CONNECT，`socks5://` 用 SOCKS5（无认证）；
  socks5 时 tracker 直连（WinHTTP 不支持 SOCKS），http(s) 代理仍同时用于 tracker。
- v1 **不做**：MSE 加密、uTP、IPv6、BEP47 padding 文件。接口预留，后续版本补。
- 下载数据直接写用户目录；元数据/续传状态写 `config.data_dir/bt/`。
- 路径安全：torrent 里的 `name`/`path` 必须过滤 `..`、绝对路径、盘符、非法字符。

## 性能调优（已落地）

调度器目标：高延迟/WAN、多 peer 时也能跑满带宽，尾盘不被慢 peer 拖住。

- **rarest-first 分片选择**：按 peer 持有数优先冷门分片（剩余分片多时按步长采样，
  最多 256 个候选，避免每 tick 全量扫描）；启动阶段仍优先最前面的分片。
- **动态并发分片数**：约"每连接 2 片"，上限 40；受 64MB 分片缓冲预算和剩余分片数约束。
- **深请求管道**：每 peer 最多 64 个在途块（16KB/块），全局在途块上限 2048
  （约 32MB），兼顾高 RTT 吞吐与内存占用。
- **endgame 尾盘**：剩余分片都在下载中且剩余块不多时，同一块向多个 peer 重复请求；
  谁先到用谁的，立即 cancel 其余请求，避免最后几块卡在慢 peer 上。
- **连接数**：默认最多 50 个 peer 连接（fd_set 上限 64，留余量）。
- **块游标**：每个分片记录下次找空闲块的位置，避免大分片/多 peer 时每次请求从头扫描。

用 tests/benchmark_bt_latency.py（多进程假 seeder 模拟 RTT）回归验证；本机参考
（32MB，64KB/256KB 分片，RTT 20~50ms）：相比 v1 首版，单 peer 50ms RTT 约 3.9×，
多 peer 场景约 2~2.9×。

## 构建

```bat
cd bt
build_bt.bat            :: 产物 bt\dist\fastbt.dll
```

g++ 来自 Nuitka 的缓存工具链（已在 PATH），需要 `-lws2_32 -lwinhttp`。
