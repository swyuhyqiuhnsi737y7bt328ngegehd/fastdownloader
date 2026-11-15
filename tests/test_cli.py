# tests/test_cli.py - 命令行下载器测试
import contextlib
import hashlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
for p in (ROOT, HERE):
    if p not in sys.path:
        sys.path.insert(0, p)

import cli                                    # noqa: E402
import settings as settings_mod               # noqa: E402
from fault_server import FaultServer          # noqa: E402


class CliHelpersTest(unittest.TestCase):
    def test_parse_headers(self):
        got = cli.parse_headers(['Referer: https://a/', 'X-Test:1', 'broken'])
        self.assertEqual(got, {'Referer': 'https://a/', 'X-Test': '1'})

    def test_resolve_target(self):
        self.assertEqual(cli.resolve_target('https://e.com/a/b.zip', '', False), 'b.zip')
        out_dir = tempfile.mkdtemp()
        try:
            self.assertEqual(cli.resolve_target('https://e.com/a/b.zip', out_dir, False),
                             os.path.join(out_dir, 'b.zip'))
            self.assertEqual(cli.resolve_target('https://e.com/a/b.zip', out_dir, True),
                             os.path.join(out_dir, 'b.zip'))
            explicit = os.path.join(out_dir, 'renamed.bin')
            self.assertEqual(cli.resolve_target('https://e.com/a/b.zip', explicit, False), explicit)
        finally:
            shutil.rmtree(out_dir, ignore_errors=True)

    def test_collect_urls_dedupes_and_reads_file(self):
        tmp = tempfile.mkdtemp()
        try:
            listfile = os.path.join(tmp, 'urls.txt')
            with open(listfile, 'w', encoding='utf-8') as f:
                f.write('# comment\nhttps://a/1\n\nhttps://a/2\n')
            args = cli.build_parser().parse_args(['https://a/1', '-i', listfile])
            urls = cli.collect_urls(args, cli.build_parser())
            self.assertEqual(urls, ['https://a/1', 'https://a/2'])   # 去重且保序
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    def test_cli_does_not_import_pyqt(self):
        """命令行模式不该把 GUI 框架拖进来（否则打包版启动很慢）。

        必须在独立解释器里验证：完整测试套件里其它测试早就把 PyQt5 导进来了。"""
        import subprocess
        code = (
            "import sys; sys.path.insert(0, r'%s'); import cli; "
            "print(len([m for m in sys.modules if m.startswith('PyQt5')]))" % ROOT
        )
        proc = subprocess.run([sys.executable, '-c', code], capture_output=True,
                              text=True, timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stderr[:400])
        self.assertEqual(proc.stdout.strip(), '0',
                         'CLI 模块不应把 PyQt5 拉进来')


class CliRunTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='fd_cli_')
        self._orig_settings = settings_mod.SETTINGS_FILE
        settings_mod.SETTINGS_FILE = os.path.join(self.tmp, 'settings.json')

    def tearDown(self):
        settings_mod.SETTINGS_FILE = self._orig_settings
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _run(self, argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = cli.main(argv)
        return code, out.getvalue(), err.getvalue()

    def test_download_success(self):
        with FaultServer(size=512 * 1024) as srv:
            target = os.path.join(self.tmp, 'ok.bin')
            code, out, err = self._run([srv.url('/file'), '-o', target, '-t', '2', '--no-progress'])
            self.assertEqual(code, cli.EXIT_OK)
            self.assertTrue(os.path.exists(target))
            self.assertEqual(os.path.getsize(target), 512 * 1024)

    def test_json_output(self):
        with FaultServer(size=256 * 1024) as srv:
            target = os.path.join(self.tmp, 'j.bin')
            code, out, _ = self._run([srv.url('/file'), '-o', target, '--json', '--hash'])
            self.assertEqual(code, cli.EXIT_OK)
            payload = json.loads(out)
            self.assertTrue(payload['ok'])
            self.assertEqual(len(payload['results']), 1)
            entry = payload['results'][0]
            self.assertEqual(entry['status'], 'completed')
            self.assertEqual(entry['bytes'], 256 * 1024)
            self.assertEqual(len(entry['sha256']), 64)
            self.assertEqual(entry['sha256'], hashlib.sha256(srv.expected_bytes()).hexdigest())

    def test_wrong_sha256_fails_with_exit_code_1(self):
        with FaultServer(size=256 * 1024) as srv:
            target = os.path.join(self.tmp, 'bad.bin')
            code, _, err = self._run([srv.url('/file'), '-o', target,
                                      '--sha256', '0' * 64, '--no-progress'])
            self.assertEqual(code, cli.EXIT_FAILED)
            self.assertIn('SHA256', err)
            self.assertFalse(os.path.exists(target))
            self.assertTrue(os.path.exists(target + '.part'))

    def test_correct_sha256_passes_and_is_reported(self):
        with FaultServer(size=256 * 1024) as srv:
            expect = hashlib.sha256(srv.expected_bytes()).hexdigest()
            target = os.path.join(self.tmp, 'good.bin')
            code, out, _ = self._run([srv.url('/file'), '-o', target,
                                      '--sha256', expect, '--json'])
            self.assertEqual(code, cli.EXIT_OK)
            self.assertEqual(json.loads(out)['results'][0]['sha256'], expect)

    def test_multiple_urls_into_directory(self):
        with FaultServer(size=256 * 1024) as srv:
            code, out, _ = self._run([srv.url('/file'), srv.url('/norange'),
                                      '-o', self.tmp, '--json', '-j', '2'])
            self.assertEqual(code, cli.EXIT_OK)
            results = json.loads(out)['results']
            self.assertEqual(len(results), 2)
            self.assertTrue(all(r['status'] == 'completed' for r in results))
            self.assertTrue(os.path.exists(os.path.join(self.tmp, 'file.bin')))
            self.assertTrue(os.path.exists(os.path.join(self.tmp, 'norange.bin')))

    def test_no_urls_returns_usage(self):
        code, out, _ = self._run([])
        self.assertEqual(code, cli.EXIT_USAGE)
        self.assertIn('usage', out.lower())

    def test_sha256_with_multiple_urls_is_rejected(self):
        with self.assertRaises(SystemExit):
            with contextlib.redirect_stderr(io.StringIO()):
                cli.main(['http://a/1', 'http://a/2', '--sha256', '0' * 64])

    def test_input_file(self):
        with FaultServer(size=256 * 1024) as srv:
            listfile = os.path.join(self.tmp, 'list.txt')
            with open(listfile, 'w', encoding='utf-8') as f:
                f.write(f'# 注释行\n{srv.url("/file")}\n')
            code, out, _ = self._run(['-i', listfile, '-o', self.tmp, '--json'])
            self.assertEqual(code, cli.EXIT_OK)
            self.assertEqual(len(json.loads(out)['results']), 1)

    def test_conflict_policy_rename(self):
        """CLI 默认覆盖，但 --conflict rename 时不能动已有文件"""
        with FaultServer(size=256 * 1024) as srv:
            target = os.path.join(self.tmp, 'exists.bin')
            with open(target, 'wb') as f:
                f.write(b'KEEP')
            code, _, _ = self._run([srv.url('/file'), '-o', target,
                                    '--conflict', 'rename', '--no-progress'])
            self.assertEqual(code, cli.EXIT_OK)
            with open(target, 'rb') as f:
                self.assertEqual(f.read(), b'KEEP')

    def test_failed_download_reports_error(self):
        with FaultServer(size=64 * 1024) as srv:
            code, _, err = self._run([srv.url('/404'), '-o', os.path.join(self.tmp, 'x.bin'),
                                      '--no-progress', '--retries', '0'])
            self.assertEqual(code, cli.EXIT_FAILED)
            self.assertTrue(err.strip())


class CliTorrentInputTest(unittest.TestCase):
    """种子/磁力输入识别与 BT 引擎缺失时的行为（不依赖 fastbt.dll）。"""

    def test_torrent_input_detection(self):
        self.assertTrue(cli._is_torrent_input("magnet:?xt=urn:btih:" + "0" * 40))
        self.assertTrue(cli._is_torrent_input("movie.torrent"))
        self.assertTrue(cli._is_torrent_input("D:\\dl\\movie.TORRENT"))
        # http 链接即使以 .torrent 结尾，也还是普通 HTTP 下载
        self.assertFalse(cli._is_torrent_input("http://example.com/a.torrent"))
        self.assertFalse(cli._is_torrent_input("https://example.com/a.zip"))

    def test_parser_accepts_torrent_option(self):
        args = cli.build_parser().parse_args(["--torrent", "a.torrent"])
        self.assertEqual(args.torrent, ["a.torrent"])

    def test_missing_torrent_file_is_usage_error(self):
        tmp = tempfile.mkdtemp(prefix="fd_cli_tor_")
        try:
            missing = os.path.join(tmp, "missing.torrent")
            with contextlib.redirect_stdout(io.StringIO()):
                with contextlib.redirect_stderr(io.StringIO()):
                    with self.assertRaises(SystemExit) as ctx:
                        cli.main(["--torrent", missing])
            self.assertEqual(ctx.exception.code, cli.EXIT_USAGE)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    def test_torrent_without_engine_fails_cleanly(self):
        try:
            import torrent_engine

            if torrent_engine.is_available():
                self.skipTest("fastbt.dll 已构建，跳过引擎缺失路径")

            tmp = tempfile.mkdtemp(prefix="fd_cli_tor_")
            try:
                path = os.path.join(tmp, "a.torrent")
                with open(path, "wb") as f:
                    f.write(b"d4:infod4:name1:ae")
                out, err = io.StringIO(), io.StringIO()
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    code = cli.main([path, "-o", tmp, "--no-progress"])
                self.assertEqual(code, cli.EXIT_FAILED)
                self.assertIn("BT 引擎不可用", err.getvalue())
            finally:
                shutil.rmtree(tmp, ignore_errors=True)
        except ImportError:
            self.skipTest("torrent_engine 模块不可用")


class CliTorrentE2ETest(unittest.TestCase):
    """CLI 端到端：真实 fastbt.dll + 本地假 tracker/seeder（完全离线）。"""

    @classmethod
    def setUpClass(cls):
        try:
            import torrent_engine
        except Exception as exc:  # pragma: no cover - 依赖构建顺序
            raise unittest.SkipTest("torrent_engine 不可用: %r" % (exc,))
        if not torrent_engine.is_available():
            raise unittest.SkipTest("fastbt.dll 未构建")

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='fd_cli_bt_')
        self._orig_settings = settings_mod.SETTINGS_FILE
        settings_mod.SETTINGS_FILE = os.path.join(self.tmp, 'settings.json')

    def tearDown(self):
        settings_mod.SETTINGS_FILE = self._orig_settings
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _run_cli(self, args, timeout=180):
        import subprocess

        env = dict(os.environ)
        env.pop('FASTBT_DLL', None)  # 用默认的 bt/dist/fastbt.dll
        env['PYTHONIOENCODING'] = 'utf-8'
        # 别把续传状态写进仓库根目录
        env['FASTBT_STATE_DIR'] = os.path.join(self.tmp, 'engine_state')
        return subprocess.run(
            [sys.executable, 'cli.py', *args],
            cwd=ROOT,
            capture_output=True,
            text=True,
            encoding='utf-8',
            errors='replace',
            timeout=timeout,
            env=env,
        )

    def _assert_completed(self, proc, out_dir, spec):
        self.assertEqual(
            proc.returncode,
            0,
            (proc.stdout or '')[-500:] + ' | ' + (proc.stderr or '')[-900:],
        )
        payload = json.loads(proc.stdout)
        self.assertTrue(payload['ok'], payload)
        entry = payload['results'][0]
        self.assertEqual(entry['status'], 'completed', entry)
        path = os.path.join(out_dir, spec.name)
        self.assertTrue(os.path.isfile(path), '缺少输出文件 %r' % (path,))
        digest = hashlib.sha256()
        with open(path, 'rb') as handle:
            for chunk in iter(lambda: handle.read(1 << 20), b''):
                digest.update(chunk)
        self.assertEqual(
            digest.hexdigest(), hashlib.sha256(spec.files[0][1]).hexdigest()
        )

    def test_cli_downloads_torrent_file(self):
        import bt_harness as harness

        payload = bytes(bytearray((i * 7 + 3) & 0xFF for i in range(256 * 1024)))
        with harness.FakeTracker() as tracker:
            spec = harness.make_torrent_spec(
                payload,
                piece_length=32 * 1024,
                name='cli_torrent.bin',
                announce_url=tracker.announce_url,
            )
            with harness.FakeSeeder(spec=spec) as seeder:
                tracker.set_peers([seeder.address])
                torrent_path = harness.write_torrent(
                    spec, os.path.join(self.tmp, 't.torrent')
                )
                out_dir = os.path.join(self.tmp, 'dl_torrent')
                proc = self._run_cli([torrent_path, '-o', out_dir, '--json'])
        self._assert_completed(proc, out_dir, spec)

    def test_cli_downloads_magnet(self):
        import bt_harness as harness

        payload = bytes(bytearray((i * 11 + 5) & 0xFF for i in range(256 * 1024)))
        with harness.FakeTracker() as tracker:
            spec = harness.make_torrent_spec(
                payload,
                piece_length=32 * 1024,
                name='cli_magnet.bin',
                announce_url=tracker.announce_url,
            )
            with harness.FakeSeeder(spec=spec) as seeder:
                tracker.set_peers([seeder.address])
                magnet = harness.make_magnet(
                    spec.info_hash_hex, tracker.announce_url, name=spec.name
                )
                out_dir = os.path.join(self.tmp, 'dl_magnet')
                proc = self._run_cli([magnet, '-o', out_dir, '--json'])
        self._assert_completed(proc, out_dir, spec)


class CliEncodingTest(unittest.TestCase):
    """回归：输出被重定向到 GBK/ASCII 编码时，不能因 ✔ 等符号崩溃。

    中文 Windows 上 `python cli.py ... > log.txt` 或管道捕获输出时，
    Python 的 stdout 编码是 GBK；此时打印 ✔ ✘ 会抛 UnicodeEncodeError，
    表现为"文件其实下载成功了，程序却报错退出、日志为空"。
    """

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='fd_cli_enc_')

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _run(self, args, encoding):
        import subprocess

        env = dict(os.environ)
        env.pop('PYTHONIOENCODING', None)
        env['PYTHONIOENCODING'] = encoding
        return subprocess.run(
            [sys.executable, 'cli.py', *args],
            cwd=ROOT,
            capture_output=True,
            text=True,
            encoding=encoding,
            errors='replace',
            timeout=180,
            env=env,
        )

    def test_human_output_survives_gbk_locale(self):
        with FaultServer(size=128 * 1024) as srv:
            target = os.path.join(self.tmp, 'gbk.bin')
            proc = self._run([srv.url('/file'), '-o', target, '--hash'], 'gbk')
            self.assertEqual(proc.returncode, cli.EXIT_OK, proc.stderr[-600:])
            self.assertTrue(os.path.exists(target))
            self.assertNotIn('UnicodeEncodeError', proc.stderr)
            self.assertNotIn('Traceback', proc.stderr)
            # ✔ 降级为 [OK]，而不是崩溃
            self.assertIn('[OK]', proc.stdout)

    def test_error_output_survives_gbk_locale(self):
        with FaultServer(size=64 * 1024) as srv:
            proc = self._run(
                [
                    srv.url('/404'),
                    '-o',
                    os.path.join(self.tmp, 'x.bin'),
                    '--no-progress',
                    '--retries',
                    '0',
                ],
                'gbk',
            )
            self.assertEqual(proc.returncode, cli.EXIT_FAILED)
            self.assertNotIn('UnicodeEncodeError', proc.stderr)
            self.assertNotIn('Traceback', proc.stderr)
            self.assertIn('[FAIL]', proc.stderr)

    def test_json_stays_valid_when_locale_cannot_encode_cjk(self):
        with FaultServer(size=64 * 1024) as srv:
            target = os.path.join(self.tmp, '中文-文件.bin')
            proc = self._run(
                [srv.url('/file'), '-o', target, '--json', '--no-progress'],
                'ascii',
            )
            self.assertEqual(proc.returncode, cli.EXIT_OK, proc.stderr[-600:])
            # 非 ASCII 路径退回 \uXXXX 转义后，输出仍必须是合法 JSON
            payload = json.loads(proc.stdout)
            self.assertEqual(payload['results'][0]['status'], 'completed')


if __name__ == '__main__':
    unittest.main(verbosity=2)
