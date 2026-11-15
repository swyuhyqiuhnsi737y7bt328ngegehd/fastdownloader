# tests/test_torrent_e2e.py - 离线 BitTorrent E2E 测试（fake tracker + fake seeder + fastbt.dll）
#
# 运行：python -m unittest tests.test_torrent_e2e -v
#       python tests/test_torrent_e2e.py -v
#
# 全部网络交互都发生在 127.0.0.1（假 tracker / 假 seeder），不访问外网。
# 当 torrent_engine.py 或 bt/dist/fastbt.dll 不存在时，E2E 用例整体 skip；
# HarnessSelfTests 只测试测试夹具本身，始终运行。

import hashlib
import os
import random
import shutil
import socket
import struct
import sys
import tempfile
import time
import unittest
import urllib.request
from contextlib import ExitStack

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
for _p in (ROOT, HERE):
    if _p not in sys.path:
        sys.path.insert(0, _p)

from bt_harness import (  # noqa: E402
    FakeSeeder,
    FakeTracker,
    PeerClient,
    bdecode,
    bencode,
    bdecode_prefix,
    make_handshake,
    make_magnet,
    make_torrent,
    make_torrent_spec,
    parse_torrent,
    peer_message,
    read_peer_message,
    write_torrent,
)
from proxy_harness import HttpConnectProxy, Socks5Proxy  # noqa: E402

try:  # torrent_engine.py 由 Lead 维护；DLL 未构建时 import 也必须安全
    import torrent_engine
    _IMPORT_ERROR = None
except Exception as _exc:  # pragma: no cover - 依赖构建顺序
    torrent_engine = None
    _IMPORT_ERROR = _exc

KiB = 1024
MB = 1024 * 1024
BLOCK = 16384
TERMINAL = ("completed", "error", "stopped")

PEER_ID = b"-PY0001-abcdefghijkl"


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def make_payload(size, seed=0):
    return random.Random(seed).randbytes(size)


def _is_available():
    if torrent_engine is None:
        return False
    probe = getattr(torrent_engine, "is_available", None)
    if probe is None:
        return True
    try:
        return bool(probe())
    except Exception:
        return False


_ENGINE_READY = _is_available()
_SKIP_REASON = "torrent_engine/fastbt.dll unavailable"
if torrent_engine is None:
    _SKIP_REASON = "torrent_engine.py not available yet: %s" % (_IMPORT_ERROR,)
elif not _ENGINE_READY:
    _SKIP_REASON = "torrent_engine.is_available() is False (fastbt.dll not built)"


def _make_engine(data_dir, proxy=""):
    """按约定 API 创建引擎（优先禁用 DHT，保证测试完全离线）；兼容直接构造。"""
    engine_cls = getattr(torrent_engine, "TorrentEngine", None)
    if engine_cls is None:
        raise RuntimeError("torrent_engine.TorrentEngine 不存在")
    problems = []
    base = {"data_dir": data_dir}
    if proxy:
        base["proxy"] = proxy
    attempts = []
    getter = getattr(engine_cls, "get", None)
    if getter is not None:
        attempts.append(
            lambda: getter(
                **base, dht_enabled=False, enable_upload=True, listen_port=0
            )
        )
        attempts.append(lambda: getter(**base, dht_enabled=False))
        attempts.append(lambda: getter(**base))
    attempts.append(
        lambda: engine_cls(
            **base, dht_enabled=False, enable_upload=True, listen_port=0
        )
    )
    attempts.append(lambda: engine_cls(**base, dht_enabled=False))
    attempts.append(lambda: engine_cls(**base))
    for attempt in attempts:
        try:
            return attempt()
        except TypeError as exc:  # 包装层签名不支持该 kwargs -> 试下一种
            problems.append(repr(exc))
        except Exception as exc:
            problems.append(repr(exc))
            break  # DLL/ABI 类错误，再试也没用
    raise RuntimeError("无法创建 TorrentEngine: %s" % "; ".join(problems))


def _attr(task, *names):
    for name in names:
        try:
            value = getattr(task, name)
        except Exception:
            continue
        if value is not None:
            return value
    return None


def _status(task):
    return str(_attr(task, "status") or "")


def _diag(task, seeder=None, tracker=None):
    bits = []
    for name in ("status", "error_msg", "total", "downloaded", "piece_done",
                 "piece_count", "percent", "peers", "seeds", "info_hash", "name"):
        value = _attr(task, name)
        if value is not None and value != "":
            bits.append("%s=%r" % (name, value))
    bits.append("is_magnet=%r" % (_attr(task, "is_magnet"),))
    if seeder is not None:
        bits.append("seeder_requests=%d" % seeder.requests_served)
        bits.append("seeder_pieces=%s" % sorted(seeder.pieces_served))
    if tracker is not None:
        bits.append("tracker_announces=%d" % len(tracker.announces))
    return "[" + ", ".join(bits) + "]"


def _wait(eng, task, wanted, timeout, seen=None):
    """轮询 eng.poll() 直到作务状态进入 wanted；返回最终状态。"""
    deadline = time.monotonic() + timeout
    while True:
        eng.poll()
        current = _status(task)
        if seen is not None:
            seen.add(current)
        if current in wanted:
            return current
        if current in TERMINAL and current not in wanted:
            return current  # 已到终态（error/stopped/completed），不必等超时
        if time.monotonic() >= deadline:
            eng.poll()
            current = _status(task)
            if seen is not None:
                seen.add(current)
            return current
        time.sleep(0.02)


def _wait_until(eng, task, predicate, timeout, seen=None):
    deadline = time.monotonic() + timeout
    while True:
        eng.poll()
        current = _status(task)
        if seen is not None:
            seen.add(current)
        try:
            if predicate(task):
                return True
        except Exception:
            pass
        if current in ("error", "stopped"):
            return False
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.02)


class MiniPeer:
    """测试用最小 peer wire 客户端（用于 harness 自检）。"""

    def __init__(self, address, info_hash, peer_id=PEER_ID):
        self.info_hash = info_hash
        self.peer_id = peer_id
        self.sock = socket.create_connection(address, timeout=5)
        self.sock.settimeout(5)

    def handshake(self):
        self.sock.sendall(make_handshake(self.info_hash, self.peer_id))
        reply = self._recv_bytes(68)
        if reply[0] != 19 or reply[1:20] != b"BitTorrent protocol":
            raise AssertionError("bad handshake reply: %r" % (reply[:20],))
        return reply

    def _recv_bytes(self, count):
        data = b""
        while len(data) < count:
            chunk = self.sock.recv(count - len(data))
            if not chunk:
                raise AssertionError("socket closed")
            data += chunk
        return data

    def send(self, msg_id, payload=b""):
        self.sock.sendall(peer_message(msg_id, payload))

    def recv(self):
        message = read_peer_message(self.sock)
        if message is None:
            raise AssertionError("peer closed")
        return message

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


# --------------------------------------------------------------------------- #
# g) 夹具自检：不依赖 DLL / torrent_engine.py，始终运行
# --------------------------------------------------------------------------- #
class HarnessSelfTests(unittest.TestCase):
    def test_bencode_roundtrip(self):
        value = {b"a": 1, b"c": {b"d": -3}, b"b": [b"xyz", b"", [b"nested"]]}
        encoded = bencode(value)
        self.assertEqual(encoded, b"d1:ai1e1:bl3:xyz0:l6:nestedee1:cd1:di-3eee")
        self.assertEqual(bdecode(encoded), value)
        self.assertEqual(bencode({}), b"de")
        self.assertEqual(bencode([]), b"le")
        self.assertEqual(bencode(b"abc"), b"3:abc")
        self.assertEqual(bencode(-7), b"i-7e")

    def test_bencode_rejects_malformed(self):
        for bad in (b"i12", b"d1:a", b"3:ab", b"i01e", b"l", b"d1:ae", b"i1ei2e", b"x"):
            with self.assertRaises(ValueError, msg="应拒绝: %r" % (bad,)):
                bdecode(bad)

    def test_make_torrent_single_parse(self):
        payload = make_payload(150 * KiB, seed=1)
        spec = make_torrent_spec(payload, piece_length=32 * KiB, name="single.bin",
                                 announce_url="http://127.0.0.1:9/announce")
        parsed = parse_torrent(spec.torrent_bytes)
        self.assertEqual(parsed["info_hash_hex"], spec.info_hash_hex)
        self.assertEqual(parsed["info_bytes"], spec.info_bytes)
        self.assertEqual(parsed["info"][b"length"], len(payload))
        self.assertEqual(parsed["info"][b"piece length"], 32 * KiB)
        self.assertEqual(len(parsed["info"][b"pieces"]), spec.piece_count * 20)
        self.assertEqual(spec.piece_count, 5)
        for index in range(spec.piece_count):
            self.assertEqual(spec.piece_hash(index),
                             hashlib.sha1(spec.piece_data(index)).digest())
        self.assertEqual(make_torrent(payload, 32 * KiB, "single.bin",
                                     announce_url="http://127.0.0.1:9/announce"),
                         spec.torrent_bytes)

    def test_make_torrent_multi_parse(self):
        payload = {"alpha.txt": b"A" * 700, "nested/beta.bin": b"B" * 1300}
        spec = make_torrent_spec(payload, piece_length=1 * KiB, name="bundle", multi_file=True)
        self.assertTrue(spec.multi_file)
        self.assertEqual(spec.total_length, 2000)
        self.assertEqual(spec.piece_count, 2)
        parsed = parse_torrent(spec.torrent_bytes)
        files = parsed["info"][b"files"]
        self.assertEqual([item[b"path"] for item in files],
                         [[b"alpha.txt"], [b"nested", b"beta.bin"]])
        self.assertEqual([item[b"length"] for item in files], [700, 1300])

    def test_make_magnet(self):
        uri = make_magnet("AA" * 20, "http://127.0.0.1:1234/announce", name="file name.bin")
        self.assertTrue(uri.startswith("magnet:?xt=urn:btih:" + "aa" * 20))
        self.assertIn("&tr=http://127.0.0.1:1234/announce", uri)
        self.assertIn("&dn=file%20name.bin", uri)

    def test_fake_tracker_announce(self):
        seeder = FakeSeeder(data=b"x" * 40000, piece_length=16384,
                            metadata=parse_torrent(make_torrent(b"x" * 40000, 16384, "t.bin"))["info_bytes"])
        tracker = FakeTracker()
        try:
            tracker.set_peers([seeder.address])
            info_hash = seeder.infohash
            query = "info_hash=" + "".join("%%%02x" % byte for byte in info_hash)
            with urllib.request.urlopen(tracker.announce_url + "?" + query +
                                        "&peer_id=-PY0001-abcdefghijkl&compact=1&left=0",
                                        timeout=5) as response:
                body = bdecode(response.read())
            peers = body[b"peers"]
            self.assertEqual(len(peers), 6)
            self.assertEqual(socket.inet_ntoa(peers[:4]),
                             socket.inet_ntoa(socket.inet_aton(seeder.host)))
            self.assertEqual(struct.unpack(">H", peers[4:6])[0], seeder.port)
            self.assertEqual(tracker.announces[0][b"info_hash"], info_hash)
            self.assertGreater(body[b"interval"], 0)
        finally:
            tracker.close()
            seeder.close()

    def _seeder_spec(self, payload=None):
        payload = payload or make_payload(100 * KiB, seed=3)
        spec = make_torrent_spec(payload, piece_length=32 * KiB, name="wire.bin")
        return payload, spec

    def test_fake_seeder_serves_piece(self):
        payload, spec = self._seeder_spec()
        seeder = FakeSeeder(spec=spec)
        peer = None
        try:
            peer = MiniPeer(seeder.address, spec.info_hash)
            reply = peer.handshake()
            self.assertEqual(reply[20:28], b"\x00\x00\x00\x00\x00\x10\x00\x00")
            self.assertEqual(reply[28:48], spec.info_hash)
            got_bitfield = got_unchoke = False
            metadata_size = None
            peer.send(2)  # interested
            while not (got_bitfield and got_unchoke):
                msg_id, body = peer.recv()
                if msg_id == 20 and body[0] == 0:
                    metadata_size = bdecode_prefix(body[1:])[0][b"metadata_size"]
                elif msg_id == 5:
                    got_bitfield = True
                    for index in range(spec.piece_count):
                        self.assertTrue(body[index // 8] & (1 << (7 - index % 8)))
                elif msg_id == 1:
                    got_unchoke = True
            self.assertEqual(metadata_size, len(spec.info_bytes))
            peer.send(6, struct.pack(">III", 2, 0, BLOCK))
            while True:
                msg_id, body = peer.recv()
                if msg_id == 7:
                    index, begin = struct.unpack(">II", body[:8])
                    self.assertEqual((index, begin), (2, 0))
                    self.assertEqual(body[8:], spec.piece_data(2)[:BLOCK])
                    break
            deadline = time.monotonic() + 2.0
            while seeder.requests_served < 1 and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertGreaterEqual(seeder.requests_served, 1)
        finally:
            if peer is not None:
                peer.close()
            seeder.close()

    def test_fake_seeder_bep9_metadata(self):
        _, spec = self._seeder_spec()
        seeder = FakeSeeder(spec=spec, metadata_delay=0.0)
        peer = None
        try:
            peer = MiniPeer(seeder.address, spec.info_hash)
            peer.handshake()
            peer.send(20, b"\x00" + bencode({b"m": {b"ut_metadata": 1}}))
            peer.send(20, b"\x01" + bencode({b"msg_type": 0, b"piece": 0}))
            while True:
                msg_id, body = peer.recv()
                if msg_id == 20 and body[0] == 1:
                    message, used = bdecode_prefix(body[1:])
                    self.assertEqual(message, {b"msg_type": 1, b"piece": 0,
                                               b"total_size": len(spec.info_bytes)})
                    self.assertEqual(body[1 + used:], spec.info_bytes[:BLOCK])
                    break
        finally:
            if peer is not None:
                peer.close()
            seeder.close()

    def test_fake_seeder_corrupt_once(self):
        payload = make_payload(2 * 32 * KiB, seed=5)
        spec = make_torrent_spec(payload, piece_length=32 * KiB, name="corrupt.bin")
        with FakeSeeder(spec=spec, corrupt_piece_index=1) as seeder:
            expected = spec.piece_data(1)[:BLOCK]

            def fetch_block():
                peer = MiniPeer(seeder.address, spec.info_hash)
                try:
                    peer.handshake()
                    peer.send(6, struct.pack(">III", 1, 0, BLOCK))
                    while True:
                        msg_id, body = peer.recv()
                        if msg_id == 7:
                            return body[8:]
                finally:
                    peer.close()

            self.assertNotEqual(fetch_block(), expected)
            self.assertEqual(fetch_block(), expected)
            self.assertGreaterEqual(seeder.corrupted_blocks_served, 1)


# --------------------------------------------------------------------------- #
# a) - f) fastbt.dll 离线 E2E（DLL 未构建时整类 skip）
# --------------------------------------------------------------------------- #
@unittest.skipUnless(_ENGINE_READY, _SKIP_REASON)
class TorrentEngineE2ETests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.mkdtemp(prefix="fastbt_e2e_")
        cls._engine_data = os.path.join(cls._tmp, "engine_data")
        os.makedirs(cls._engine_data, exist_ok=True)
        proxy_kind = os.environ.get("FASTBT_TEST_PROXY", "socks5").strip().lower()
        if proxy_kind == "http":
            cls.proxy = HttpConnectProxy()
            proxy_url = "http://%s:%d" % cls.proxy.address
        else:
            cls.proxy = Socks5Proxy()
            proxy_url = "socks5://%s:%d" % cls.proxy.address
        cls.proxy.start()
        try:
            cls.eng = _make_engine(cls._engine_data, proxy=proxy_url)
        except Exception as exc:
            cls.proxy.close()
            shutil.rmtree(cls._tmp, ignore_errors=True)
            raise unittest.SkipTest("fastbt 引擎初始化失败: %r" % (exc,))

    @classmethod
    def tearDownClass(cls):
        engine = getattr(cls, "eng", None)
        if engine is not None:
            try:
                engine.shutdown()
            except Exception:
                pass
        proxy = getattr(cls, "proxy", None)
        if proxy is not None:
            proxy.close()
        shutil.rmtree(getattr(cls, "_tmp", ""), ignore_errors=True)

    # -- 工具 -------------------------------------------------------------- #
    def _save_dir(self, name):
        path = os.path.join(self._tmp, name)
        os.makedirs(path, exist_ok=True)
        return path

    def _torrent_path(self, name):
        return os.path.join(self._tmp, name + ".torrent")

    def _drop_task(self, task):
        if task is None:
            return
        for method in ("stop", "remove"):
            try:
                getattr(task, method)()
            except Exception:
                pass

    def _find_output(self, save_dir, spec):
        if not spec.multi_file:
            direct = os.path.join(save_dir, spec.name)
            if os.path.isfile(direct):
                return direct
            for root, _dirs, files in os.walk(save_dir):
                if spec.name in files:
                    return os.path.join(root, spec.name)
            self.fail("找不到下载文件 %r（save_dir=%r）" % (spec.name, save_dir))
        return None

    def _verify_output(self, save_dir, spec):
        if spec.multi_file:
            root = os.path.join(save_dir, spec.name)
            if not os.path.isdir(root):
                found = None
                for dirpath, dirnames, _files in os.walk(save_dir):
                    if os.path.basename(dirpath) == spec.name:
                        found = dirpath
                        break
                self.assertIsNotNone(found, "找不到多文件目录 %r（save_dir=%r）" % (spec.name, save_dir))
                root = found
            for relpath, content in spec.files:
                path = os.path.join(root, *relpath.split("/"))
                self.assertTrue(os.path.isfile(path), "缺少文件 %r" % (path,))
                self.assertEqual(sha256_file(path), sha256_bytes(content), "文件内容错误: %r" % (path,))
        else:
            path = self._find_output(save_dir, spec)
            self.assertEqual(sha256_file(path), sha256_bytes(spec.files[0][1]),
                             "下载文件内容与 payload 不一致: %r" % (path,))

    def _assert_completed_fields(self, task, spec):
        total = _attr(task, "total", "total_bytes")
        done = _attr(task, "done_bytes")
        downloaded = _attr(task, "downloaded")
        piece_done = _attr(task, "piece_done", "pieces_done")
        piece_count = _attr(task, "piece_count", "pieces_total")
        self.assertIsNotNone(total, "total 缺失")
        self.assertIsNotNone(done, "done_bytes 缺失")
        self.assertIsNotNone(downloaded, "downloaded 缺失")
        self.assertIsNotNone(piece_done, "piece_done 缺失")
        self.assertIsNotNone(piece_count, "piece_count 缺失")
        self.assertEqual(total, spec.total_length, "total 与 payload 大小不一致")
        self.assertEqual(done, spec.total_length, "done_bytes 与 payload 大小不一致")
        self.assertGreaterEqual(downloaded, spec.total_length, "downloaded 小于 total")
        self.assertEqual(piece_count, spec.piece_count, "piece_count 不一致")
        self.assertEqual(piece_done, piece_count, "piece_done != piece_count")
        percent = _attr(task, "percent")
        self.assertIsNotNone(percent)
        self.assertGreaterEqual(float(percent), 99.9, "percent 未到 100%")

    def _start_task(self, task, start_paused=True):
        self.assertTrue(hasattr(task, "start"), "TorrentTask 缺少 start()")
        task.start()

    # -- a) 单文件 .torrent E2E -------------------------------------------- #
    def test_single_file_torrent(self):
        save_dir = self._save_dir("single")
        payload = make_payload(1536 * KiB, seed=101)
        with ExitStack() as stack:
            tracker = stack.enter_context(FakeTracker())
            spec = make_torrent_spec(payload, piece_length=64 * KiB,
                                     name="payload_single.bin",
                                     announce_url=tracker.announce_url)
            seeder = stack.enter_context(FakeSeeder(spec=spec))
            tracker.set_peers([seeder.address])
            torrent_path = write_torrent(spec, self._torrent_path("single"))
            task = self.eng.add_torrent(torrent_path, save_dir, start_paused=True)
            try:
                self._start_task(task)
                status = _wait(self.eng, task, ("completed",), 90)
                self.assertEqual(status, "completed",
                                 "单文件下载未完成: " + _diag(task, seeder, tracker))
                self._verify_output(save_dir, spec)
                self._assert_completed_fields(task, spec)
                self.assertGreater(
                    self.proxy.connections,
                    0,
                    "peer 连接没有经过 SOCKS5 代理: %r" % (self.proxy.targets,),
                )
                self.assertTrue(
                    all(port > 0 for _host, port in self.proxy.targets),
                    "代理目标地址异常: %r" % (self.proxy.targets,),
                )
            finally:
                self._drop_task(task)

    # -- a4) 做种：完成后从监听端口上传给一个假 leecher --------------------- #
    def test_seeding_serves_upload(self):
        save_dir = self._save_dir("seed")
        payload = make_payload(1 * MB, seed=151)
        with ExitStack() as stack:
            tracker = stack.enter_context(FakeTracker())
            spec = make_torrent_spec(payload, piece_length=64 * KiB,
                                     name="seed_payload.bin",
                                     announce_url=tracker.announce_url)
            seeder = stack.enter_context(FakeSeeder(spec=spec))
            tracker.set_peers([seeder.address])
            torrent_path = write_torrent(spec, self._torrent_path("seed"))
            task = self.eng.add_torrent(torrent_path, save_dir, start_paused=True)
            client = None
            try:
                self._start_task(task)
                status = _wait(self.eng, task, ("completed",), 90)
                self.assertEqual(status, "completed",
                                 "做种测试的下载未完成: " + _diag(task, seeder, tracker))
                task.poll()
                info = task.get_info()
                self.assertTrue(info.get("seeding"), "完成后未进入做种状态: %r" % (info,))
                port = int(info.get("listen_port") or 0)
                self.assertGreater(port, 0, "做种监听端口未暴露: %r" % (info,))
                client = PeerClient(("127.0.0.1", port), spec.info_hash, timeout=15)
                data = client.download(
                    spec.piece_count, spec.piece_length, spec.total_length
                )
                self.assertEqual(
                    hashlib.sha256(data).hexdigest(),
                    hashlib.sha256(payload).hexdigest(),
                    "从做种端口下载到的内容不正确",
                )
                task.poll()
                info2 = task.get_info()
                self.assertGreater(
                    int(info2.get("uploaded") or 0), 0,
                    "上传统计未增加: %r" % (info2,),
                )
            finally:
                if client is not None:
                    client.close()
                self._drop_task(task)

    # -- a2) 多 seeder 并行：覆盖 rarest-first / 动态分片 / endgame 重复请求 -- #
    def test_multi_seeder_parallel(self):
        save_dir = self._save_dir("multiseed")
        payload = make_payload(2 * MB, seed=111)
        with ExitStack() as stack:
            tracker = stack.enter_context(FakeTracker())
            spec = make_torrent_spec(payload, piece_length=64 * KiB,
                                     name="multi_seed.bin",
                                     announce_url=tracker.announce_url)
            # 2 慢 2 快：尾盘若只等慢 peer 会拖时间，endgame 的重复请求应把速度拉回快 peer。
            seeders = [
                stack.enter_context(FakeSeeder(spec=spec, request_delay=0.01)),
                stack.enter_context(FakeSeeder(spec=spec, request_delay=0.01)),
                stack.enter_context(FakeSeeder(spec=spec)),
                stack.enter_context(FakeSeeder(spec=spec)),
            ]
            tracker.set_peers([s.address for s in seeders])
            torrent_path = write_torrent(spec, self._torrent_path("multiseed"))
            task = self.eng.add_torrent(torrent_path, save_dir, start_paused=True)
            try:
                self._start_task(task)
                status = _wait(self.eng, task, ("completed",), 90)
                self.assertEqual(status, "completed",
                                 "多 seeder 下载未完成: " + _diag(task, seeders[0], tracker))
                self._verify_output(save_dir, spec)
                self._assert_completed_fields(task, spec)
                self.assertGreater(sum(s.requests_served for s in seeders), 0)
            finally:
                self._drop_task(task)

    # -- a3) PEX（BEP11）：tracker 只给一个慢 peer，靠它推送的新 peer 加速 --- #
    def test_pex_discovers_extra_peer(self):
        save_dir = self._save_dir("pex")
        payload = make_payload(2 * MB, seed=131)
        with ExitStack() as stack:
            tracker = stack.enter_context(FakeTracker())
            spec = make_torrent_spec(payload, piece_length=64 * KiB,
                                     name="pex_payload.bin",
                                     announce_url=tracker.announce_url)
            extra = stack.enter_context(FakeSeeder(spec=spec))
            # tracker 只暴露 slow；extra 只能通过 slow 的 ut_pex 消息发现。
            slow = stack.enter_context(FakeSeeder(spec=spec, request_delay=0.01,
                                                 pex_peers=[extra.address]))
            tracker.set_peers([slow.address])
            torrent_path = write_torrent(spec, self._torrent_path("pex"))
            task = self.eng.add_torrent(torrent_path, save_dir, start_paused=True)
            try:
                self._start_task(task)
                status = _wait(self.eng, task, ("completed",), 90)
                self.assertEqual(status, "completed",
                                 "PEX 场景下载未完成: " + _diag(task, slow, tracker))
                self._verify_output(save_dir, spec)
                self.assertGreater(extra.requests_served, 0,
                                   "没有通过 PEX 发现额外 peer（extra.requests_served=0）: "
                                   + _diag(task, slow, tracker))
            finally:
                self._drop_task(task)

    # -- b) 多文件 .torrent E2E -------------------------------------------- #
    def test_multi_file_torrent(self):
        save_dir = self._save_dir("multi")
        payload = {
            "alpha.txt": make_payload(400 * KiB, seed=201),
            "nested/beta.bin": make_payload(700 * KiB, seed=202),
        }
        with ExitStack() as stack:
            tracker = stack.enter_context(FakeTracker())
            spec = make_torrent_spec(payload, piece_length=64 * KiB, name="multi_bundle",
                                     announce_url=tracker.announce_url, multi_file=True)
            self.assertTrue(spec.multi_file)
            seeder = stack.enter_context(FakeSeeder(spec=spec))
            tracker.set_peers([seeder.address])
            torrent_path = write_torrent(spec, self._torrent_path("multi"))
            task = self.eng.add_torrent(torrent_path, save_dir, start_paused=True)
            try:
                self._start_task(task)
                status = _wait(self.eng, task, ("completed",), 90)
                self.assertEqual(status, "completed",
                                 "多文件下载未完成: " + _diag(task, seeder, tracker))
                self._verify_output(save_dir, spec)
                self._assert_completed_fields(task, spec)
            finally:
                self._drop_task(task)

    # -- c) 暂停 -> 继续 ---------------------------------------------------- #
    def test_pause_then_resume(self):
        save_dir = self._save_dir("pause")
        payload = make_payload(2 * MB, seed=301)
        with ExitStack() as stack:
            tracker = stack.enter_context(FakeTracker())
            spec = make_torrent_spec(payload, piece_length=64 * KiB, name="pause_payload.bin",
                                     announce_url=tracker.announce_url)
            # request_delay 放慢传输，保证暂停发生在下载中途
            seeder = stack.enter_context(FakeSeeder(spec=spec, request_delay=0.02))
            tracker.set_peers([seeder.address])
            torrent_path = write_torrent(spec, self._torrent_path("pause"))
            task = self.eng.add_torrent(torrent_path, save_dir, start_paused=True)
            try:
                self._start_task(task)
                self.assertTrue(hasattr(task, "pause"), "TorrentTask 缺少 pause()")
                started = _wait_until(self.eng, task,
                                      lambda t: _status(t) == "downloading"
                                      and (_attr(t, "downloaded", "done_bytes") or 0) > 0,
                                      30)
                self.assertTrue(started, "下载迟迟没有开始: " + _diag(task, seeder, tracker))
                task.pause()
                paused = _wait(self.eng, task, ("paused",), 10)
                self.assertEqual(paused, "paused", "暂停后状态不是 paused: " + _diag(task, seeder, tracker))
                before = _attr(task, "downloaded", "done_bytes") or 0
                for _ in range(6):
                    self.eng.poll()
                    time.sleep(0.05)
                self.assertEqual(_status(task), "paused",
                                 "暂停期间任务自行恢复: " + _diag(task, seeder, tracker))
                after = _attr(task, "downloaded", "done_bytes") or 0
                self.assertLessEqual(after - before, spec.piece_length * 2,
                                     "暂停后仍在继续下载: before=%d after=%d" % (before, after))
                task.start()
                status = _wait(self.eng, task, ("completed",), 90)
                self.assertEqual(status, "completed",
                                 "恢复后未完成: " + _diag(task, seeder, tracker))
                self._verify_output(save_dir, spec)
                self._assert_completed_fields(task, spec)
            finally:
                self._drop_task(task)

    # -- d) 坏分片：不能产生损坏的最终文件（重试成功或明确失败） ------------ #
    def test_corrupt_piece_not_persisted(self):
        save_dir = self._save_dir("corrupt")
        payload = make_payload(512 * KiB, seed=401)
        with ExitStack() as stack:
            tracker = stack.enter_context(FakeTracker())
            spec = make_torrent_spec(payload, piece_length=64 * KiB,
                                     name="corrupt_payload.bin",
                                     announce_url=tracker.announce_url)
            seeder = stack.enter_context(FakeSeeder(spec=spec, corrupt_piece_index=3,
                                                    corrupt_mode="once"))
            tracker.set_peers([seeder.address])
            torrent_path = write_torrent(spec, self._torrent_path("corrupt"))
            task = self.eng.add_torrent(torrent_path, save_dir, start_paused=True)
            try:
                self._start_task(task)
                status = _wait(self.eng, task, ("completed", "error"), 60)
                self.assertGreaterEqual(seeder.corrupted_blocks_served, 1,
                                        "harness 未发出过坏数据，用例无效: " + _diag(task, seeder, tracker))
                self.assertIn(status, ("completed", "error"),
                              "坏分片导致卡死（应重试成功或明确报错）: " + _diag(task, seeder, tracker))
                if status == "completed":
                    # 引擎必须重新下载坏分片，最终内容与 payload 完全一致
                    self._verify_output(save_dir, spec)
                    self._assert_completed_fields(task, spec)
                else:
                    self.assertTrue(_attr(task, "error_msg"), "error 状态缺少 error_msg")
            finally:
                self._drop_task(task)

    # -- e) 磁力链 E2E（tracker + BEP9 元数据交换） ------------------------- #
    def test_magnet_metadata_then_download(self):
        save_dir = self._save_dir("magnet")
        payload = make_payload(1 * MB, seed=501)
        with ExitStack() as stack:
            tracker = stack.enter_context(FakeTracker())
            spec = make_torrent_spec(payload, piece_length=64 * KiB,
                                     name="magnet_payload.bin",
                                     announce_url=tracker.announce_url)
            # metadata_delay 保证引擎在 metadata 状态停留可观测；request_delay 保证能观测 downloading
            seeder = stack.enter_context(FakeSeeder(spec=spec, metadata_delay=0.2,
                                                    request_delay=0.01))
            tracker.set_peers([seeder.address])
            magnet = make_magnet(spec.info_hash_hex, tracker.announce_url, name=spec.name)
            task = self.eng.add_magnet(magnet, save_dir, start_paused=True)
            seen = set()
            try:
                self._start_task(task)
                status = _wait(self.eng, task, ("completed",), 120, seen=seen)
                self.assertEqual(status, "completed",
                                 "磁力下载未完成: " + _diag(task, seeder, tracker))
                self.assertIn("metadata", seen,
                              "未观测到 metadata 阶段, seen=%s %s" % (sorted(seen), _diag(task, seeder, tracker)))
                self.assertIn("downloading", seen,
                              "未观测到 downloading 阶段, seen=%s" % (sorted(seen),))
                self.assertEqual(str(_attr(task, "info_hash") or "").lower(), spec.info_hash_hex)
                self.assertTrue(_attr(task, "is_magnet"), "is_magnet 应为 True")
                self._verify_output(save_dir, spec)
                self._assert_completed_fields(task, spec)
            finally:
                self._drop_task(task)

    # -- f) 非法 .torrent：报错/负返回，不崩溃 ------------------------------ #
    def test_invalid_torrent_rejected(self):
        save_dir = self._save_dir("invalid")
        valid_bytes = make_torrent(make_payload(64 * KiB, seed=601), 16 * KiB, "x.bin")
        bad_files = [
            ("garbage", b"this is definitely not bencode"),
            ("truncated", valid_bytes[:40]),
            ("empty", b""),
        ]
        for label, data in bad_files:
            path = os.path.join(self._tmp, "invalid_%s.torrent" % label)
            with open(path, "wb") as handle:
                handle.write(data)
            try:
                task = self.eng.add_torrent(path, save_dir, start_paused=True)
            except Exception:
                continue  # 负返回/抛异常都算通过
            self.assertIsNotNone(task, "非法 torrent 既不报错也不返回任务: %s" % label)
            try:
                try:
                    task.start()
                except Exception:
                    pass
                status = _wait(self.eng, task, ("error", "stopped"), 20)
                self.assertIn(status, ("error", "stopped"),
                              "非法 torrent(%s) 未进入错误状态: %s" % (label, _diag(task)))
            finally:
                self._drop_task(task)
        with self.assertRaises(Exception):
            self.eng.add_torrent(os.path.join(self._tmp, "missing_file.torrent"),
                                 save_dir, start_paused=True)
        # 以上失败不得影响引擎：poll 仍然可用
        self.eng.poll()


if __name__ == "__main__":
    unittest.main(verbosity=2)
