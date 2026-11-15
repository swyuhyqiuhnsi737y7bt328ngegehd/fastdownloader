# tests/test_ui_torrent.py - GUI 集成 BT 任务的适配层测试（不需要 fastbt.dll）
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
for p in (ROOT, HERE):
    if p not in sys.path:
        sys.path.insert(0, p)

from PyQt5.QtWidgets import QApplication                    # noqa: E402

import settings as settings_mod                            # noqa: E402
import task_store                                           # noqa: E402
import ui as ui_mod                                         # noqa: E402
from ui_helpers import FakeMessageBox                       # noqa: E402

_app = None


def setUpModule():
    global _app
    _app = QApplication.instance() or QApplication(sys.argv)


class FakeBtTask:
    """模拟 torrent_engine.TorrentTask 的最小接口。"""

    def __init__(self, state="ready", is_magnet=False):
        self.url = "magnet:?xt=urn:btih:" + "a" * 40 if is_magnet else "movie.torrent"
        self.save_path = os.path.join(tempfile.gettempdir(), "fd_bt_dl")
        self.is_magnet = is_magnet
        self.state = state
        self.started = self.paused = self.stopped = self.removed = False

    def start(self):
        self.started = True
        self.state = "downloading"

    def pause(self):
        self.paused = True
        self.state = "paused"

    def stop(self):
        self.stopped = True
        self.state = "stopped"

    def remove(self, delete_files=False):
        self.removed = True

    def get_info(self):
        return {
            "status": self.state,
            "name": "movie.mkv",
            "total": 1000,
            "done_bytes": 500,
            "downloaded": 300,
            "percent": 50.0,
            "speed": 100.0,
            "peers": 2,
            "seeds": 1,
            "piece_done": 5,
            "piece_count": 10,
            "info_hash": "abc123",
            "error": "",
            "is_magnet": self.is_magnet,
        }


class TorrentInputTest(unittest.TestCase):
    def test_detects_torrent_file(self):
        tmp = tempfile.mkdtemp(prefix="fd_ui_tor_")
        try:
            path = os.path.join(tmp, "a.torrent")
            with open(path, "wb") as f:
                f.write(b"d4:infod4:name1:ae")
            self.assertTrue(ui_mod._is_torrent_input(path))
            # 路径形态的 .torrent 即使不存在也按 BT 输入处理（随后会给出"文件不存在"错误），
            # 这样用户不会把一个本地路径当成 HTTP 链接去请求。
            self.assertTrue(
                ui_mod._is_torrent_input(os.path.join(tmp, "missing.torrent"))
            )
            self.assertFalse(ui_mod._is_torrent_input("https://example.com/a.zip"))
            self.assertFalse(ui_mod._is_torrent_input("https://example.com/a.torrent"))
        finally:
            import shutil

            shutil.rmtree(tmp, ignore_errors=True)

    def test_detects_magnet(self):
        self.assertTrue(ui_mod._is_torrent_input("magnet:?xt=urn:btih:" + "0" * 40))
        self.assertFalse(ui_mod._is_torrent_input("magnet:no-question-mark"))


class TorrentUiTaskTest(unittest.TestCase):
    def test_status_mapping(self):
        cases = {
            "metadata": "running",
            "checking": "running",
            "downloading": "running",
            "paused": "paused",
            "completed": "completed",
            "error": "error",
            "stopped": "stopped",
        }
        for bt_state, expected in cases.items():
            fake = FakeBtTask(state=bt_state)
            adapter = ui_mod.TorrentUiTask(1, fake)
            adapter.status = "queued" if bt_state == "ready" else "ready"
            info = adapter.get_info()
            self.assertEqual(info["status"], expected, bt_state)
            self.assertEqual(adapter.status, expected, bt_state)

    def test_queued_state_is_kept_while_idle(self):
        fake = FakeBtTask(state="ready")
        adapter = ui_mod.TorrentUiTask(2, fake)
        adapter.status = "queued"
        self.assertEqual(adapter.get_info()["status"], "queued")

    def test_completed_sets_final_path(self):
        fake = FakeBtTask(state="completed")
        adapter = ui_mod.TorrentUiTask(3, fake)
        info = adapter.get_info()
        self.assertEqual(info["status"], "completed")
        self.assertTrue(info["final_path"].endswith("movie.mkv"))
        self.assertEqual(info["downloaded"], 500)
        self.assertEqual(info["total"], 1000)

    def test_control_delegates(self):
        fake = FakeBtTask(state="paused")
        adapter = ui_mod.TorrentUiTask(4, fake)
        adapter.start()
        self.assertTrue(fake.started)
        self.assertEqual(adapter.status, "running")
        adapter.pause()
        self.assertTrue(fake.paused)
        adapter.stop()
        self.assertTrue(fake.stopped)
        adapter.remove()
        self.assertTrue(fake.removed)

    def test_detail_text_has_core_fields(self):
        fake = FakeBtTask(state="downloading")
        adapter = ui_mod.TorrentUiTask(5, fake)
        text = adapter.detail_text()
        self.assertIn("信息哈希", text)
        self.assertIn("abc123", text)
        self.assertIn("10", text)


class MainWindowTorrentTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="fd_ui_bt_")
        self._orig = task_store.STORE_FILE
        self._orig_settings = settings_mod.SETTINGS_FILE
        task_store.STORE_FILE = os.path.join(self.tmp, "tasks.json")
        settings_mod.SETTINGS_FILE = os.path.join(self.tmp, "settings.json")
        self.win = ui_mod.MainWindow()

    def tearDown(self):
        self.win._closing = True
        self.win.close()
        task_store.STORE_FILE = self._orig
        settings_mod.SETTINGS_FILE = self._orig_settings
        import shutil

        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_torrent_save_dir(self):
        self.assertEqual(self.win._torrent_save_dir(""), self.win.settings.save_directory)
        self.assertEqual(
            self.win._torrent_save_dir(self.tmp), os.path.normpath(self.tmp)
        )
        self.assertEqual(
            self.win._torrent_save_dir(os.path.join(self.tmp, "x.bin")),
            os.path.normpath(self.tmp),
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)


class MainWindowTorrentE2ETest(unittest.TestCase):
    """GUI 集成端到端：通过主窗口添加种子任务，轮询到完成并校验文件。"""

    @classmethod
    def setUpClass(cls):
        try:
            import torrent_engine
        except Exception as exc:  # pragma: no cover
            raise unittest.SkipTest("torrent_engine 不可用: %r" % (exc,))
        if not torrent_engine.is_available():
            raise unittest.SkipTest("fastbt.dll 未构建")

    def setUp(self):
        import torrent_engine

        torrent_engine.TorrentEngine.reset()
        self.tmp = tempfile.mkdtemp(prefix='fd_ui_bt_e2e_')
        os.environ['FASTBT_STATE_DIR'] = os.path.join(self.tmp, 'state')
        self._orig_store = task_store.STORE_FILE
        self._orig_settings = settings_mod.SETTINGS_FILE
        task_store.STORE_FILE = os.path.join(self.tmp, 'tasks.json')
        settings_mod.SETTINGS_FILE = os.path.join(self.tmp, 'settings.json')
        self._orig_msgbox = ui_mod.QMessageBox
        ui_mod.QMessageBox = FakeMessageBox
        self.win = ui_mod.MainWindow()
        self.win.settings.save_directory = os.path.join(self.tmp, 'dl')
        os.makedirs(self.win.settings.save_directory, exist_ok=True)

    def tearDown(self):
        self.win._closing = True
        self.win.close()
        ui_mod.QMessageBox = self._orig_msgbox
        task_store.STORE_FILE = self._orig_store
        settings_mod.SETTINGS_FILE = self._orig_settings
        import torrent_engine

        torrent_engine.TorrentEngine.reset()
        os.environ.pop('FASTBT_STATE_DIR', None)
        import shutil

        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_ui_downloads_torrent(self):
        import time

        import bt_harness as harness

        payload = bytes(bytearray((i * 13 + 1) & 0xFF for i in range(256 * 1024)))
        with harness.FakeTracker() as tracker:
            spec = harness.make_torrent_spec(
                payload,
                piece_length=32 * 1024,
                name='ui_torrent.bin',
                announce_url=tracker.announce_url,
            )
            with harness.FakeSeeder(spec=spec) as seeder:
                tracker.set_peers([seeder.address])
                torrent_path = harness.write_torrent(
                    spec, os.path.join(self.tmp, 'ui.torrent')
                )
                task = self.win._add_torrent_task(
                    torrent_path,
                    self.win.settings.save_directory,
                    start_now=True,
                )
                self.assertIsNotNone(task, 'UI 未能添加种子任务')
                deadline = time.time() + 90
                while time.time() < deadline:
                    _app.processEvents()
                    self.win._update_ui()
                    current = list(self.win.tasks.values())[0]
                    if current.status in ('completed', 'error', 'stopped'):
                        break
                    time.sleep(0.05)
        final = list(self.win.tasks.values())[0]
        self.assertEqual(final.status, 'completed', final.get_info())
        out = os.path.join(self.win.settings.save_directory, spec.name)
        self.assertTrue(os.path.isfile(out), '缺少输出文件 %r' % (out,))
        item = self.win._find_item(final.task_id)
        self.assertIsNotNone(item, '任务表里找不到对应行')
        self.assertIn('已完成', item.text(0))

