# 测试

标准库 `unittest`，无需额外依赖（GUI 测试需要 PyQt5）。

```bash
# 全部测试
python -m unittest discover -s tests -v

# 只跑引擎测试（多线程/断点续传/重试/限速/代理/Range 完整性）
python tests/test_engine.py -v

# 只跑队列与持久化测试
python tests/test_ui_queue.py -v

# BT 引擎（需要先构建 bt/dist/fastbt.dll）
python tests/test_fastbt_abi.py -v        # C ABI / ctypes 结构布局
python tests/test_torrent_engine.py -v    # Python 封装层
python tests/test_torrent_e2e.py -v       # 假 tracker + 假 seeder 端到端

# 手动吞吐基准（约 30s，多进程假 seeder 模拟 WAN 延迟）
python tests/benchmark_bt_latency.py
```

## 测试内容

| 文件 | 覆盖 |
|------|------|
| `fault_server.py` | 进程内**故障注入** HTTP 服务器：支持 Range 206、限速、忽略 Range、篡改 Content-Range、随机断连、无 Content-Length、401 认证、404、空响应 |
| `proxy_server.py` | 本地 HTTP 代理，用于验证代理配置确实生效 |
| `test_engine.py` | 分片下载正确性（SHA256 比对）、服务器不支持 Range 时降级单线程、未知大小下载、暂停/继续、停止/重启、**崩溃恢复**（子进程被硬杀后续传）、**重试退避**（503/断连/重试预算/4xx 不重试）、**Range 错位防护**、**令牌桶限速**（含运行中改速率）、代理、自定义请求头 |
| `test_ui_queue.py` | 队列并发上限、优先级插队、任务持久化与恢复、配置校验与损坏文件容错 |
| `test_ui_smoke.py` | 主窗口/设置对话框构建、自定义请求头解析、状态映射 |
| `bt_harness.py` | BT 测试夹具：bencode、合成 .torrent、假 HTTP tracker、假 peer（BEP10/BEP9 元数据、可注入坏分片），全部 127.0.0.1 |
| `proxy_harness.py` | 测试用 SOCKS5 / HTTP CONNECT 代理，记录连接与目标地址，验证 BT peer 连接确实走代理 |
| `test_fastbt_abi.py` | 原生 `fastbt.dll` 的 C ABI：ABI 版本、`fd_bt_status`/`fd_bt_config` 尺寸、init/shutdown、错误码、缓冲区语义 |
| `test_torrent_engine.py` | `torrent_engine.py` 的 ctypes 布局与工具函数；DLL 构建后自动补跑 ABIP 对照 |
| `test_torrent_e2e.py` | BT 端到端：单/多文件 .torrent、磁力链（BEP9 元数据）、PEX 发现新 peer、暂停/继续、坏分片重试、做种上传（假 leecher 从监听端口下载并校验）、peer 走 SOCKS5/HTTP 代理（`FASTBT_TEST_PROXY=http` 切换）、非法种子；不需要外网 |
| `test_ui_torrent.py` | GUI 集成：种子任务适配层状态映射、输入识别，以及经主窗口添加种子任务到完成的端到端用例 |
| `benchmark_bt_latency.py` | 手动 BT 吞吐基准（多进程假 seeder 模拟 WAN 延迟），回归验证调度优化；非 unittest，不自动执行 |

## 说明

- 测试全部在 `127.0.0.1` 上跑，不依赖外网。
- 引擎对回环地址会跳过浏览器 Cookie 扫描，因此测试启动很快。
- 限速/超时类测试使用宽松阈值（通常 ±50%），避免在繁忙机器上误报。
