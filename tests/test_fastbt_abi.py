# tests/test_fastbt_abi.py - fastbt.dll 的 C ABI 测试（标准库 unittest + ctypes）
#
# 验证 bt/fastbt_api.h 与 Python ctypes 绑定（torrent_engine.py）的 ABI 一致性：
# 版本/结构体大小、init/shutdown 生命周期、错误码、缓冲区拷出语义、非法输入不崩溃。
# 通过 torrent_engine 模块复用 FdConfig / FdStatus 与 fd_bt_* 绑定，避免两份定义漂移。
#
# 运行：
#   python -m unittest tests.test_fastbt_abi -v
#   python tests/test_fastbt_abi.py
# 指定 DLL：
#   set FASTBT_DLL=D:\path\to\fastbt.dll
# DLL 不存在时整个用例 skip（先运行 bt\build_bt.bat）。
import ctypes
import os
import shutil
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
for _path in (ROOT, HERE):
    if _path not in sys.path:
        sys.path.insert(0, _path)

# ---- 定位 fastbt.dll：FASTBT_DLL 环境变量优先，其次 bt\dist\fastbt.dll ----
_ENV_DLL = os.environ.get("FASTBT_DLL", "").strip()
DLL_PATH = (
    os.path.abspath(_ENV_DLL)
    if _ENV_DLL
    else os.path.join(ROOT, "bt", "dist", "fastbt.dll")
)
DLL_AVAILABLE = os.path.isfile(DLL_PATH)
if DLL_AVAILABLE:
    # 让 torrent_engine.find_library_path() 使用同一个 DLL。
    os.environ["FASTBT_DLL"] = DLL_PATH

try:
    import torrent_engine as te  # noqa: E402
    _IMPORT_ERROR = None
except ModuleNotFoundError as _exc:  # 封装层还没交付时跳过，其余导入错误照常报错
    te = None
    _IMPORT_ERROR = _exc


@unittest.skipUnless(
    DLL_AVAILABLE,
    "fastbt.dll 不存在：先运行 bt\\build_bt.bat 生成 bt\\dist\\fastbt.dll，"
    "或用 FASTBT_DLL 指向已编译的 DLL",
)
class FastBtAbiTest(unittest.TestCase):
    """通过 torrent_engine 的 ctypes 绑定校验 C ABI 契约。"""

    @classmethod
    def setUpClass(cls):
        cls.data_dir = tempfile.mkdtemp(prefix="fastbt_abi_")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.data_dir, ignore_errors=True)

    # ---- 每个用例：干净初始化一个引擎 ----
    def setUp(self):
        if te is None:
            self.skipTest("torrent_engine.py 不可用：{}".format(_IMPORT_ERROR))
        try:
            self.lib = te.get_library()
        except te.TorrentUnavailable as exc:
            self.fail("加载 fastbt.dll 失败：{}".format(exc))
        # 干净起点；未初始化时 shutdown 也必须是安全 no-op。
        self.lib.fd_bt_shutdown()
        self.config = self._make_config()
        code = self.lib.fd_bt_init(ctypes.byref(self.config))
        self.assertEqual(te.FD_BT_OK, code, "fd_bt_init 失败：{}".format(self._last_error()))

    def tearDown(self):
        try:
            self.lib.fd_bt_shutdown()
        except Exception:  # tearDown 不掩盖测试本身的失败
            pass

    # ---- 辅助 ----
    def _make_config(self, **overrides):
        cfg = te.FdConfig()
        cfg.data_dir = self.data_dir.encode("utf-8")
        cfg.proxy = b""
        cfg.dht_bootstrap = None
        cfg.listen_port = 0
        cfg.connection_limit = 0  # 0 -> 引擎默认 32
        cfg.download_limit = 0
        cfg.upload_limit = 0
        cfg.enable_upload = 0
        cfg.verify_on_add = 1
        cfg.dht_enabled = 0  # 离线 ABI 测试：不触发 DHT/bootstrap 网络访问
        cfg.flags = 0
        for name, value in overrides.items():
            setattr(cfg, name, value)
        return cfg

    def _last_error(self):
        need = self.lib.fd_bt_get_last_error(None, 0)
        if not need or need <= 0:
            return ""
        buf = ctypes.create_string_buffer(need)
        written = self.lib.fd_bt_get_last_error(
            ctypes.cast(buf, ctypes.c_void_p), need
        )
        if written <= 0:
            return ""
        return buf.raw[:written].decode("utf-8", "replace")

    # ---- 版本与结构体布局 ----
    def test_abi_version_and_version_string(self):
        self.assertEqual(te.FD_BT_ABI_VERSION, self.lib.fd_bt_abi_version())
        version = self.lib.fd_bt_version()
        self.assertIsInstance(version, bytes)
        self.assertTrue(version.strip(), "fd_bt_version 不应为空")

    def test_struct_sizes_match_c_header(self):
        status_size = self.lib.fd_bt_status_size()
        config_size = self.lib.fd_bt_config_size()
        self.assertEqual(ctypes.sizeof(te.FdStatus), status_size)
        self.assertEqual(ctypes.sizeof(te.FdConfig), config_size)
        # 冻结 ABI（x64 Windows）的期望值：C/Python 两边同时改错时也能拦住。
        self.assertEqual(1424, status_size, "fd_bt_status 布局变了？ABI 版本需同步提升")
        self.assertEqual(64, config_size, "fd_bt_config 布局变了？ABI 版本需同步提升")
        # fd_bt_config 的 DHT 字段（磁力支持）必须在结构体里。
        config_fields = [name for name, _ in te.FdConfig._fields_]
        self.assertIn("dht_bootstrap", config_fields)
        self.assertIn("dht_enabled", config_fields)
        status_fields = [name for name, _ in te.FdStatus._fields_]
        for required in ("info_hash_hex", "name", "save_path", "error_msg"):
            self.assertIn(required, status_fields)

    # ---- 生命周期 ----
    def test_double_init_busy_then_shutdown_and_reinit(self):
        # setUp 已成功 init；重复 init 必须 BUSY 且给出可读错误。
        code = self.lib.fd_bt_init(ctypes.byref(self.config))
        self.assertEqual(te.FD_BT_ERR_BUSY, code)
        self.assertTrue(self._last_error(), "BUSY 后应有 get_last_error 文本")
        self.lib.fd_bt_shutdown()
        self.lib.fd_bt_shutdown()  # 重复 shutdown 安全
        code = self.lib.fd_bt_init(ctypes.byref(self.config))
        self.assertEqual(te.FD_BT_OK, code, "shutdown 后应能再次 init")

    def test_shutdown_uninitialized_safe_and_not_initialized_errors(self):
        self.lib.fd_bt_shutdown()
        self.lib.fd_bt_shutdown()
        status = te.FdStatus()
        self.assertEqual(
            te.FD_BT_ERR_NOT_INITIALIZED,
            self.lib.fd_bt_get_status(0, ctypes.byref(status)),
        )
        # 恢复初始化，保证 tearDown 与后续断言状态一致。
        self.assertEqual(te.FD_BT_OK, self.lib.fd_bt_init(ctypes.byref(self.config)))

    def test_negative_config_values_accepted(self):
        self.lib.fd_bt_shutdown()
        cfg = self._make_config(
            connection_limit=-8,
            download_limit=-1024,
            upload_limit=-1,
            listen_port=-5,
        )
        code = self.lib.fd_bt_init(ctypes.byref(cfg))
        self.assertEqual(te.FD_BT_OK, code, "配置负值应被规整而不是拒绝：{}".format(self._last_error()))

    # ---- 错误 / 缓冲区语义 ----
    def test_get_status_unknown_is_not_found(self):
        status = te.FdStatus()
        code = self.lib.fd_bt_get_status(987654, ctypes.byref(status))
        self.assertEqual(te.FD_BT_ERR_NOT_FOUND, code)
        self.assertTrue(self._last_error(), "未知任务应写 get_last_error")

    def test_get_last_error_buffer_semantics(self):
        # 先触发一个错误
        self.lib.fd_bt_get_status(987654, ctypes.byref(te.FdStatus()))
        need = self.lib.fd_bt_get_last_error(None, 0)
        self.assertGreater(need, 1, "错误信息应非空，需要大小含 NUL")
        untouched = b"X" * need
        buf = ctypes.create_string_buffer(untouched, need)
        code = self.lib.fd_bt_get_last_error(ctypes.cast(buf, ctypes.c_void_p), need - 1)
        self.assertEqual(need, code, "缓冲区不够时应只返回所需大小（含 NUL）")
        self.assertEqual(untouched, buf.raw, "缓冲区不够时不应写入内容")
        code = self.lib.fd_bt_get_last_error(ctypes.cast(buf, ctypes.c_void_p), need)
        self.assertEqual(need - 1, code, "成功时应返回写入长度（不含 NUL）")
        self.assertEqual(b"\x00", buf.raw[need - 1:need], "缓冲区内容必须 NUL 结尾")
        self.assertTrue(buf.raw[:code].decode("utf-8", "replace"))

    def test_invalid_arguments_return_invalid_arg(self):
        self.assertEqual(te.FD_BT_ERR_INVALID_ARG, self.lib.fd_bt_get_status(0, None))
        out = ctypes.c_int32(7)
        self.assertEqual(
            te.FD_BT_ERR_INVALID_ARG,
            self.lib.fd_bt_add_torrent_file(None, b"D:\\", 1, ctypes.byref(out)),
        )
        self.assertEqual(
            te.FD_BT_ERR_INVALID_ARG,
            self.lib.fd_bt_add_magnet(b"", b"D:\\", 1, ctypes.byref(out)),
        )

    # ---- 任务接口：非法输入必须返回负错误码而不是崩溃 ----
    def test_add_torrent_file_missing_path_negative(self):
        out = ctypes.c_int32(123)
        missing = os.path.join(self.data_dir, "does_not_exist.torrent")
        save_dir = os.path.join(self.data_dir, "downloads")
        code = self.lib.fd_bt_add_torrent_file(
            missing.encode("utf-8"), save_dir.encode("utf-8"), 1, ctypes.byref(out)
        )
        self.assertLess(code, 0, "缺失的 .torrent 文件应返回负错误码")
        self.assertEqual(-1, out.value, "失败时 out_id 应为 -1")
        self.assertTrue(self._last_error())
        self.assertEqual(0, self.lib.fd_bt_count())

    def test_add_magnet_invalid_negative(self):
        out = ctypes.c_int32(123)
        save_dir = os.path.join(self.data_dir, "downloads")
        code = self.lib.fd_bt_add_magnet(
            b"not-a-magnet-uri", save_dir.encode("utf-8"), 1, ctypes.byref(out)
        )
        self.assertLess(code, 0, "非法磁力链应返回负错误码（不得崩溃）")
        self.assertEqual(-1, out.value)
        self.assertEqual(0, self.lib.fd_bt_count())

    def test_unknown_ids_and_set_limits(self):
        self.assertEqual(0, self.lib.fd_bt_count())
        self.assertEqual(te.FD_BT_OK, self.lib.fd_bt_set_limits(0, 0))
        self.assertEqual(te.FD_BT_OK, self.lib.fd_bt_set_limits(-1, -1))  # 负值 = 不限速
        for call in (self.lib.fd_bt_start, self.lib.fd_bt_pause, self.lib.fd_bt_stop):
            self.assertEqual(te.FD_BT_ERR_NOT_FOUND, call(999999))
        self.assertEqual(te.FD_BT_ERR_NOT_FOUND, self.lib.fd_bt_remove(999999, 0))
        self.assertEqual(
            te.FD_BT_ERR_NOT_FOUND, self.lib.fd_bt_get_info_json(999999, None, 0)
        )
        self.assertEqual(
            te.FD_BT_ERR_NOT_FOUND, self.lib.fd_bt_get_torrent_file(999999, None, 0)
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
