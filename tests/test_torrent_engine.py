# tests/test_torrent_engine.py - ctypes 封装层的静态检查（大部分不需要 fastbt.dll）
import ctypes
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

import torrent_engine as te  # noqa: E402


class CtypesLayoutTest(unittest.TestCase):
    """ctypes 结构与 bt/fastbt_api.h 的布局对齐（ABI 测试的第一道防线）。"""

    def test_status_layout(self):
        # int32 x4 + int64 x6 + int32 x6 + char[41+260+520+512]
        self.assertEqual(ctypes.sizeof(te.FdStatus), 1424)
        self.assertEqual(te.FdStatus.abi_version.offset, 0)
        self.assertEqual(te.FdStatus.total_bytes.offset, 16)
        self.assertEqual(te.FdStatus.piece_count.offset, 64)
        self.assertEqual(te.FdStatus.info_hash_hex.offset, 88)
        self.assertEqual(te.FdStatus.name.offset, 88 + 41)
        self.assertEqual(te.FdStatus.save_path.offset, 88 + 41 + 260)
        self.assertEqual(te.FdStatus.error_msg.offset, 88 + 41 + 260 + 520)

    def test_config_layout(self):
        self.assertEqual(ctypes.sizeof(te.FdConfig), 64)
        self.assertEqual(te.FdConfig.listen_port.offset, 24)
        self.assertEqual(te.FdConfig.download_limit.offset, 32)
        self.assertEqual(te.FdConfig.dht_enabled.offset, 56)

    def test_char_array_sizes_match_header(self):
        expected = {
            "info_hash_hex": te.FD_BT_HASH_HEX_LEN,
            "name": te.FD_BT_NAME_MAX,
            "save_path": te.FD_BT_PATH_MAX,
            "error_msg": te.FD_BT_ERROR_MAX,
        }
        for name, size in expected.items():
            field_type = dict(te.FdStatus._fields_)[name]
            self.assertEqual(ctypes.sizeof(field_type), size)


class HelpersTest(unittest.TestCase):
    def test_status_names_cover_all_states(self):
        for value in range(8):
            self.assertIn(value, te._STATE_NAMES)

    def test_speed_limit_from_kbps(self):
        self.assertEqual(te.speed_limit_from_kbps(0), 0)
        self.assertEqual(te.speed_limit_from_kbps(1024), 1024 * 1024)
        self.assertEqual(te.speed_limit_from_kbps(None), 0)
        self.assertEqual(te.speed_limit_from_kbps("bad"), 0)

    def test_decode_stops_at_nul(self):
        self.assertEqual(te._decode(b"abc\x00def"), "abc")
        self.assertEqual(te._decode(b""), "")

    def test_availability_consistent_with_path(self):
        path = te.find_library_path()
        self.assertEqual(te.is_available(), path is not None)
        if path:
            self.assertTrue(os.path.isfile(path))

    def test_terminal_states(self):
        for state in ("completed", "error", "stopped"):
            self.assertIn(state, te.TERMINAL_STATES)
        self.assertNotIn("downloading", te.TERMINAL_STATES)


class AbiWhenBuiltTest(unittest.TestCase):
    """fastbt.dll 构建后才会运行的 ABI 对照检查。"""

    @classmethod
    def setUpClass(cls):
        if not te.is_available():
            raise unittest.SkipTest("fastbt.dll 未构建")

    def test_abi_sizes_match_c(self):
        lib = te.get_library()
        self.assertEqual(lib.fd_bt_abi_version(), te.FD_BT_ABI_VERSION)
        self.assertEqual(lib.fd_bt_status_size(), ctypes.sizeof(te.FdStatus))
        self.assertEqual(lib.fd_bt_config_size(), ctypes.sizeof(te.FdConfig))

    def test_version_string(self):
        lib = te.get_library()
        version = lib.fd_bt_version()
        self.assertIsInstance(version, bytes)
        self.assertTrue(version)

    def test_init_shutdown_cycle(self):
        # 用独立 data_dir，不能影响用户真实任务
        import tempfile
        import shutil

        tmp = tempfile.mkdtemp(prefix="fd_te_abi_")
        try:
            eng = te.TorrentEngine(data_dir=tmp, dht_enabled=False)
            self.assertGreaterEqual(eng.count(), 0)
            eng.shutdown()
        finally:
            te.TorrentEngine._instance = None
            te._Library.reset()
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
