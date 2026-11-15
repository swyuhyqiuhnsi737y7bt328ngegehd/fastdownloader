# tests/bt_harness.py - 离线 BitTorrent 测试夹具（fake tracker + fake seeder，含 BEP10/BEP9）
#
# 仅用于本地测试：所有 socket 都绑定 127.0.0.1，不访问外网。
# 内容：
#   * 最小 bencode 编解码器 + .torrent 构造/解析工具
#   * TorrentSpec / make_torrent / make_magnet
#   * FakeTracker：ThreadingHTTPServer，/announce 返回 bencoded compact peers
#   * FakeSeeder：peer wire TCP 服务器（握手 / bitfield / unchoke / request->piece），
#     支持 BEP10 扩展握手 + BEP9 ut_metadata（磁力测试），可选篡改某个分片的数据以
#     测试引擎的 SHA1 校验/重试路径。
#
# 自检位于 tests/test_torrent_e2e.py::HarnessSelfTests，不依赖 fastbt.dll。
"""Offline BitTorrent test harness (bencode, torrent builder, fake tracker, fake seeder)."""

from __future__ import annotations

import hashlib
import os
import socket
import struct
import threading
import time
import urllib.parse
from contextlib import closing
from dataclasses import dataclass
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Dict, Iterable, List, Mapping, Optional, Sequence, Tuple, Union

__all__ = [
    "BencodeError",
    "BLOCK_SIZE",
    "PROTOCOL_NAME",
    "EXTENSION_MSG_ID",
    "UT_METADATA_ID",
    "UT_PEX_ID",
    "TorrentSpec",
    "bencode",
    "bdecode",
    "bdecode_prefix",
    "make_torrent",
    "make_torrent_spec",
    "make_magnet",
    "write_torrent",
    "parse_torrent",
    "make_handshake",
    "peer_message",
    "read_peer_message",
    "FakeTracker",
    "FakeSeeder",
    "PeerClient",
]

BLOCK_SIZE = 16384  # 标准 peer wire 请求块大小
PROTOCOL_NAME = b"BitTorrent protocol"
HANDSHAKE_LEN = 68
EXTENSION_MSG_ID = 20
UT_METADATA_ID = 1
UT_PEX_ID = 2  # BEP11 PEX（harness 通告给客户端的接收 ID）
METADATA_PIECE_SIZE = 16384
EXTENSION_RESERVED = b"\x00\x00\x00\x00\x00\x10\x00\x00"


# --------------------------------------------------------------------------- #
# bencode
# --------------------------------------------------------------------------- #
class BencodeError(ValueError):
    """bencode 数据非法（截断、越界、重复 key、多余尾部字节等）。"""


def bencode(value: Any) -> bytes:
    """编码为规范 bencode（dict key 升序，bytes/str 均可）。"""
    out = bytearray()
    _bencode(value, out, 0)
    return bytes(out)


def _bencode(value: Any, out: bytearray, depth: int) -> None:
    if depth > 64:
        raise BencodeError("bencode 嵌套过深")
    if isinstance(value, bool):
        raise TypeError("bencode 不支持 bool")
    if isinstance(value, int):
        out += b"i" + str(value).encode("ascii") + b"e"
    elif isinstance(value, (bytes, bytearray, memoryview)):
        data = bytes(value)
        out += str(len(data)).encode("ascii") + b":" + data
    elif isinstance(value, str):
        data = value.encode("utf-8")
        out += str(len(data)).encode("ascii") + b":" + data
    elif isinstance(value, Mapping):
        items = []
        for key, item in value.items():
            if isinstance(key, str):
                key = key.encode("utf-8")
            if not isinstance(key, bytes):
                raise TypeError("bencode dict key 必须是 bytes/str")
            items.append((key, item))
        items.sort(key=lambda kv: kv[0])
        out += b"d"
        for key, item in items:
            _bencode(key, out, depth + 1)
            _bencode(item, out, depth + 1)
        out += b"e"
    elif isinstance(value, (list, tuple)):
        out += b"l"
        for item in value:
            _bencode(item, out, depth + 1)
        out += b"e"
    else:
        raise TypeError("bencode 不支持类型: %r" % (type(value),))


def bdecode(data: Union[bytes, bytearray, memoryview]) -> Any:
    """解析完整 bencode 数据；尾部有多余字节时抛 BencodeError。"""
    raw = bytes(data)
    value, offset = bdecode_prefix(raw)
    if offset != len(raw):
        raise BencodeError("bencode 尾部有 %d 个多余字节" % (len(raw) - offset))
    return value


def bdecode_prefix(data: Union[bytes, bytearray, memoryview]) -> Tuple[Any, int]:
    """解析一个 bencode 值，返回 (value, 消耗的字节数)。用于 bencode 后跟原始数据的场景。"""
    raw = bytes(data)
    value, offset, _ = _bdecode(raw, 0, 0)
    return value, offset


def _bdecode(raw: bytes, index: int, depth: int) -> Tuple[Any, int, int]:
    if depth > 64:
        raise BencodeError("bencode 嵌套过深")
    if index >= len(raw):
        raise BencodeError("bencode 意外结束")
    ch = raw[index:index + 1]
    if ch == b"i":
        end = raw.find(b"e", index + 1)
        if end < 0:
            raise BencodeError("整数缺少结束符 e")
        token = raw[index + 1:end]
        if not token or token in (b"-", b"-0") or (token[:1] == b"0" and len(token) > 1):
            raise BencodeError("非法整数: %r" % (token,))
        if token[:1] == b"-":
            digits = token[1:]
        else:
            digits = token
        if not digits.isdigit():
            raise BencodeError("非法整数: %r" % (token,))
        return int(token), end + 1, end + 1
    if ch == b"l":
        index += 1
        items: List[Any] = []
        while True:
            if index >= len(raw):
                raise BencodeError("列表缺少结束符 e")
            if raw[index:index + 1] == b"e":
                return items, index + 1, index + 1
            item, index, _ = _bdecode(raw, index, depth + 1)
            items.append(item)
    if ch == b"d":
        index += 1
        mapping: Dict[bytes, Any] = {}
        while True:
            if index >= len(raw):
                raise BencodeError("字典缺少结束符 e")
            if raw[index:index + 1] == b"e":
                return mapping, index + 1, index + 1
            key, index, _ = _bdecode(raw, index, depth + 1)
            if not isinstance(key, bytes):
                raise BencodeError("字典 key 必须是字节串")
            if key in mapping:
                raise BencodeError("字典重复 key: %r" % (key,))
            value, index, value_end = _bdecode(raw, index, depth + 1)
            mapping[key] = value
    if ch.isdigit() if isinstance(ch, bytes) else False:
        colon = raw.find(b":", index)
        if colon < 0:
            raise BencodeError("字节串缺少冒号")
        token = raw[index:colon]
        if not token.isdigit() or (token[:1] == b"0" and len(token) > 1):
            raise BencodeError("非法字节串长度: %r" % (token,))
        length = int(token)
        start = colon + 1
        end = start + length
        if end > len(raw):
            raise BencodeError("字节串长度超出数据范围")
        return raw[start:end], end, end
    raise BencodeError("非法 bencode 前缀: %r" % (ch,))


# --------------------------------------------------------------------------- #
# .torrent 构造
# --------------------------------------------------------------------------- #
@dataclass(frozen=True)
class TorrentSpec:
    """一个自洽的 .torrent 描述：info dict 原始字节、pieces、文件内容都保留。"""

    name: str
    piece_length: int
    files: Tuple[Tuple[str, bytes], ...]  # (相对路径, 内容)；单文件时路径为 ""
    pieces: bytes                         # 每 20 字节一个分片 SHA1
    info_bytes: bytes
    torrent_bytes: bytes

    @property
    def multi_file(self) -> bool:
        return not (len(self.files) == 1 and self.files[0][0] == "")

    @property
    def flat_data(self) -> bytes:
        return b"".join(content for _, content in self.files)

    @property
    def total_length(self) -> int:
        return sum(len(content) for _, content in self.files)

    @property
    def piece_count(self) -> int:
        return len(self.pieces) // 20

    @property
    def info_hash(self) -> bytes:
        return hashlib.sha1(self.info_bytes).digest()

    @property
    def info_hash_hex(self) -> str:
        return self.info_hash.hex()

    def piece_hash(self, index: int) -> bytes:
        return self.pieces[index * 20:(index + 1) * 20]

    def piece_data(self, index: int) -> bytes:
        flat = self.flat_data
        return flat[index * self.piece_length:(index + 1) * self.piece_length]


def _normalise_files(payload: Any, multi_file: bool) -> Tuple[Tuple[str, bytes], ...]:
    if multi_file:
        if isinstance(payload, Mapping):
            items = list(payload.items())
        elif isinstance(payload, (list, tuple)):
            items = list(payload)
        else:
            raise TypeError("multi_file=True 时 payload 必须是 {相对路径: bytes} 或 [(路径, bytes)]")
        files: List[Tuple[str, bytes]] = []
        for rel, content in items:
            rel = str(rel).replace("\\", "/").strip("/")
            if not rel or rel.startswith("/") or ".." in rel.split("/"):
                raise ValueError("非法 torrent 文件路径: %r" % (rel,))
            files.append((rel, bytes(content)))
        if not files:
            raise ValueError("multi_file torrent 至少需要一个文件")
        return tuple(files)
    if not isinstance(payload, (bytes, bytearray, memoryview)):
        raise TypeError("单文件 torrent 的 payload 必须是 bytes")
    return (("", bytes(payload)),)


def make_torrent_spec(payload: Any, piece_length: int = 65536, name: str = "payload.bin",
                      announce_url: str = "http://127.0.0.1:1/announce",
                      multi_file: bool = False, private: bool = False,
                      comment: Optional[str] = None) -> TorrentSpec:
    """构造 .torrent；返回 TorrentSpec（同时包含 torrent 字节与 info 原始字节）。"""
    piece_length = int(piece_length)
    if piece_length <= 0:
        raise ValueError("piece_length 必须为正数")
    files = _normalise_files(payload, multi_file)
    flat = b"".join(content for _, content in files)
    if not flat:
        raise ValueError("payload 不能为空")
    pieces = b"".join(hashlib.sha1(flat[i:i + piece_length]).digest()
                      for i in range(0, len(flat), piece_length))
    info: Dict[bytes, Any] = {
        b"name": name.encode("utf-8"),
        b"piece length": piece_length,
        b"pieces": pieces,
    }
    if multi_file:
        info[b"files"] = [{b"length": len(content),
                           b"path": [part.encode("utf-8") for part in rel.split("/")]}
                          for rel, content in files]
    else:
        info[b"length"] = len(flat)
    if private:
        info[b"private"] = 1
    info_bytes = bencode(info)
    torrent: Dict[bytes, Any] = {b"info": info}
    if announce_url:
        torrent[b"announce"] = announce_url.encode("utf-8")
        torrent[b"announce-list"] = [[announce_url.encode("utf-8")]]
    if comment:
        torrent[b"comment"] = comment.encode("utf-8")
    torrent_bytes = bencode(torrent)
    return TorrentSpec(name=name, piece_length=piece_length, files=files, pieces=pieces,
                       info_bytes=info_bytes, torrent_bytes=torrent_bytes)


def make_torrent(payload: Any, piece_length: int = 65536, name: str = "payload.bin",
                 announce_url: str = "http://127.0.0.1:1/announce",
                 multi_file: bool = False, private: bool = False,
                 comment: Optional[str] = None) -> bytes:
    """构造 .torrent 文件字节（要求的最小接口）。"""
    return make_torrent_spec(payload, piece_length=piece_length, name=name,
                             announce_url=announce_url, multi_file=multi_file,
                             private=private, comment=comment).torrent_bytes


def write_torrent(torrent: Union[TorrentSpec, bytes], path: str) -> str:
    """把 .torrent 写盘（接受 TorrentSpec 或原始字节），返回路径。"""
    data = torrent.torrent_bytes if isinstance(torrent, TorrentSpec) else bytes(torrent)
    with open(path, "wb") as fh:
        fh.write(data)
    return path


def parse_torrent(torrent_bytes: Union[bytes, bytearray, memoryview]) -> Dict[str, Any]:
    """解析 .torrent，返回 {torrent, info, info_bytes, info_hash, info_hash_hex}。

    info_bytes 取自原始字节的 info dict 区间（infohash 必须按原始字节计算）。
    """
    raw = bytes(torrent_bytes)
    if raw[:1] != b"d":
        raise BencodeError("torrent 顶层不是字典")
    span = None
    index = 1
    while True:
        if index >= len(raw):
            raise BencodeError("torrent 顶层字典未结束")
        if raw[index:index + 1] == b"e":
            break
        key, index, _ = _bdecode(raw, index, 0)
        value_start = index
        _, index, _ = _bdecode(raw, index, 1)
        if key == b"info":
            span = (value_start, index)
    torrent = bdecode(raw)
    if not isinstance(torrent, dict) or b"info" not in torrent:
        raise BencodeError("torrent 缺少 info 字典")
    info_bytes = raw[span[0]:span[1]] if span else bencode(torrent[b"info"])
    return {
        "torrent": torrent,
        "info": torrent[b"info"],
        "info_bytes": info_bytes,
        "info_hash": hashlib.sha1(info_bytes).digest(),
        "info_hash_hex": hashlib.sha1(info_bytes).hexdigest(),
    }


def make_magnet(info_hash: Union[str, bytes], announce_url: Optional[str] = None,
                name: Optional[str] = None) -> str:
    """构造 magnet URI（xt=urn:btih:<hex>&tr=<tracker>&dn=<name>）。"""
    hex_hash = info_hash.hex() if isinstance(info_hash, (bytes, bytearray)) else str(info_hash)
    hex_hash = hex_hash.strip().lower()
    if len(hex_hash) != 40 or any(c not in "0123456789abcdef" for c in hex_hash):
        raise ValueError("infohash 必须是 40 位十六进制: %r" % (hex_hash,))
    parts = ["xt=urn:btih:" + hex_hash]
    if announce_url:
        value = announce_url if ("&" not in announce_url and "=" not in announce_url) else urllib.parse.quote(announce_url, safe="")
        parts.append("tr=" + value)
    if name:
        parts.append("dn=" + urllib.parse.quote(name, safe=""))
    return "magnet:?" + "&".join(parts)


# --------------------------------------------------------------------------- #
# peer wire 基础工具（测试客户端与 seeder 共用）
# --------------------------------------------------------------------------- #
def make_handshake(info_hash: bytes, peer_id: bytes, extension: bool = True) -> bytes:
    """构造 68 字节 BT 握手。"""
    if len(info_hash) != 20 or len(peer_id) != 20:
        raise ValueError("info_hash / peer_id 必须各 20 字节")
    reserved = EXTENSION_RESERVED if extension else b"\x00" * 8
    return bytes([len(PROTOCOL_NAME)]) + PROTOCOL_NAME + reserved + info_hash + peer_id


def peer_message(msg_id: int, payload: bytes = b"") -> bytes:
    """构造一条 peer wire 消息（4 字节长度前缀 + id + payload）。"""
    body = bytes([msg_id]) + bytes(payload)
    return struct.pack(">I", len(body)) + body


def _recv_exact(sock: socket.socket, size: int) -> Optional[bytes]:
    chunks = bytearray()
    while len(chunks) < size:
        try:
            chunk = sock.recv(size - len(chunks))
        except (OSError, ConnectionError):
            return None
        if not chunk:
            return None
        chunks += chunk
    return bytes(chunks)


def read_peer_message(sock: socket.socket) -> Optional[Tuple[Optional[int], bytes]]:
    """读一条消息，返回 (msg_id, payload)；keepalive 返回 (None, b"")；连接结束返回 None。"""
    header = _recv_exact(sock, 4)
    if header is None:
        return None
    (length,) = struct.unpack(">I", header)
    if length == 0:
        return (None, b"")
    if length > 4 * 1024 * 1024:
        raise ValueError("peer wire 消息过大: %d" % length)
    body = _recv_exact(sock, length)
    if body is None:
        return None
    return (body[0], body[1:])


def _make_bitfield(piece_count: int) -> bytes:
    bits = bytearray((piece_count + 7) // 8)
    for index in range(piece_count):
        bits[index // 8] |= 1 << (7 - index % 8)
    return bytes(bits)


# --------------------------------------------------------------------------- #
# FakeTracker
# --------------------------------------------------------------------------- #
class FakeTracker:
    """127.0.0.1 上的假 HTTP tracker：/announce 返回 compact peers。"""

    def __init__(self, peers: Sequence[Tuple[str, int]] = (), host: str = "127.0.0.1",
                 port: int = 0, interval: int = 5, complete: Optional[int] = None,
                 incomplete: int = 0) -> None:
        self.interval = int(interval)
        self.complete = complete
        self.incomplete = int(incomplete)
        self._lock = threading.Lock()
        self._peers: List[Tuple[str, int]] = []
        self.announces: List[Dict[bytes, bytes]] = []
        self.set_peers(peers)
        tracker = self

        class _Handler(BaseHTTPRequestHandler):
            def do_GET(self) -> None:  # noqa: N802 - http.server 约定
                tracker._handle_announce(self)

            def log_message(self, *args: Any) -> None:  # 静默
                pass

        self._httpd = ThreadingHTTPServer((host, port), _Handler)
        self._httpd.daemon_threads = True
        self.host = self._httpd.server_address[0]
        self.port = int(self._httpd.server_address[1])
        self._thread = threading.Thread(target=self._httpd.serve_forever,
                                        kwargs={"poll_interval": 0.05},
                                        name="fake-tracker", daemon=True)
        self._thread.start()

    # -- 生命周期 ---------------------------------------------------------- #
    def close(self) -> None:
        if getattr(self, "_closed", False):
            return
        self._closed = True
        try:
            self._httpd.shutdown()
        except Exception:
            pass
        try:
            self._httpd.server_close()
        except Exception:
            pass
        if self._thread.is_alive():
            self._thread.join(timeout=2.0)

    def __enter__(self) -> "FakeTracker":
        return self

    def __exit__(self, *exc_info: Any) -> None:
        self.close()

    # -- 状态 -------------------------------------------------------------- #
    @property
    def announce_url(self) -> str:
        return "http://%s:%d/announce" % (self.host, self.port)

    def set_peers(self, peers: Sequence[Tuple[str, int]]) -> None:
        prepared = [(str(ip), int(port)) for ip, port in peers]
        with self._lock:
            self._peers = prepared

    @property
    def peers(self) -> List[Tuple[str, int]]:
        with self._lock:
            return list(self._peers)

    @property
    def compact_peers(self) -> bytes:
        out = bytearray()
        for ip, port in self.peers:
            out += socket.inet_aton(ip)
            out += struct.pack(">H", port)
        return bytes(out)

    # -- 请求处理 ---------------------------------------------------------- #
    def _handle_announce(self, handler: BaseHTTPRequestHandler) -> None:
        parsed = urllib.parse.urlsplit(handler.path)
        if parsed.path.rstrip("/") not in ("/announce", ""):
            handler.send_error(404, "not found")
            return
        query = _parse_query_bytes(parsed.query)
        with self._lock:
            self.announces.append(query)
            peers = list(self._peers)
        compact = bytearray()
        for ip, port in peers:
            compact += socket.inet_aton(ip)
            compact += struct.pack(">H", port)
        body = bencode({
            b"interval": self.interval,
            b"min interval": 1,
            b"complete": len(peers) if self.complete is None else int(self.complete),
            b"incomplete": self.incomplete,
            b"peers": bytes(compact),
        })
        handler.send_response(200)
        handler.send_header("Content-Type", "text/plain")
        handler.send_header("Content-Length", str(len(body)))
        handler.end_headers()
        try:
            handler.wfile.write(body)
        except (OSError, ConnectionError):
            pass


def _parse_query_bytes(query: str) -> Dict[bytes, bytes]:
    result: Dict[bytes, bytes] = {}
    for part in query.split("&"):
        if not part:
            continue
        key, _, value = part.partition("=")
        result[urllib.parse.unquote_to_bytes(key)] = urllib.parse.unquote_to_bytes(value)
    return result


# --------------------------------------------------------------------------- #
# FakeSeeder
# --------------------------------------------------------------------------- #
class _SeederConnState:
    __slots__ = ("ut_metadata_id", "ut_pex_id", "metadata_pieces", "pex_sent")

    def __init__(self) -> None:
        self.ut_metadata_id = UT_METADATA_ID
        self.ut_pex_id = UT_PEX_ID
        self.metadata_pieces: set = set()
        self.pex_sent = False


def _compact_peers(peers: Sequence[Tuple[str, int]]) -> bytes:
    """把 [(ip, port)] 编码成 BEP11 的 compact peer 列表（6 字节/个）。"""
    out = bytearray()
    for ip, port in peers:
        out += socket.inet_aton(str(ip))
        out += struct.pack(">H", int(port))
    return bytes(out)


class FakeSeeder:
    """TCP peer wire 服务器：把一个 payload 当作完整种子对外提供。

    支持：握手（校验 infohash）、bitfield、interested -> unchoke、request -> piece、
    keepalive/cancel 忽略、BEP10 扩展握手 + BEP9 ut_metadata（磁力测试）。
    corrupt_piece_index 可让某个分片的数据被篡改：corrupt_mode="once" 时每个块只
    篡改一次（引擎应发现哈希错误、重下后成功），"always" 时永远返回坏数据。
    """

    def __init__(self, *, spec: Optional[TorrentSpec] = None,
                 data: Optional[Union[bytes, Sequence[Tuple[str, bytes]]]] = None,
                 piece_length: Optional[int] = None,
                 metadata: Optional[bytes] = None,
                 host: str = "127.0.0.1", port: int = 0,
                 peer_id: Optional[bytes] = None,
                 request_delay: float = 0.0,
                 metadata_delay: float = 0.0,
                 corrupt_piece_index: Optional[int] = None,
                 corrupt_mode: str = "once",
                 send_extended: bool = True,
                 pex_peers: Optional[Sequence[Tuple[str, int]]] = None) -> None:
        if spec is not None:
            data = spec.flat_data
            piece_length = spec.piece_length
            metadata = spec.info_bytes
        if metadata is None:
            raise ValueError("FakeSeeder 需要 metadata（info dict 原始字节）")
        if piece_length is None or int(piece_length) <= 0:
            raise ValueError("FakeSeeder 需要正的 piece_length")
        if data is None:
            raise ValueError("FakeSeeder 需要 data")
        if corrupt_mode not in ("once", "always"):
            raise ValueError("corrupt_mode 只能是 'once' / 'always'")
        if isinstance(data, (bytes, bytearray, memoryview)):
            flat = bytes(data)
        else:
            flat = b"".join(bytes(content) for _, content in data)
        if not flat:
            raise ValueError("FakeSeeder data 不能为空")

        self.piece_length = int(piece_length)
        self.metadata = bytes(metadata)
        self.infohash = hashlib.sha1(self.metadata).digest()
        self.piece_count = (len(flat) + self.piece_length - 1) // self.piece_length
        self._flat = flat
        self._bitfield = _make_bitfield(self.piece_count)
        self.peer_id = peer_id or (b"-FB0001-" + os.urandom(12))
        if len(self.peer_id) != 20:
            raise ValueError("peer_id 必须是 20 字节")
        self._request_delay = max(0.0, float(request_delay))
        self._metadata_delay = max(0.0, float(metadata_delay))
        self.corrupt_piece_index = corrupt_piece_index
        self.corrupt_mode = corrupt_mode
        self.send_extended = bool(send_extended)
        # BEP11：连上后主动推给客户端的一组 peer（用于验证 PEX 发现新节点）。
        self._pex_peers = [(str(ip), int(port)) for ip, port in (pex_peers or ())]

        self._lock = threading.Lock()
        self._corrupted_offsets: set = set()
        self.requests_served = 0
        self.pieces_served: set = set()
        self.corrupted_blocks_served = 0
        self.pex_messages_received = 0  # 统计客户端推给 seeder 的 ut_pex 消息数
        self._stop = threading.Event()
        self._conns: set = set()
        self._conn_threads: List[threading.Thread] = []

        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind((host, port))
        self._sock.listen(16)
        self._sock.settimeout(0.2)
        self.host = self._sock.getsockname()[0]
        self.port = int(self._sock.getsockname()[1])
        self._accept_thread = threading.Thread(target=self._accept_loop,
                                               name="fake-seeder-accept", daemon=True)
        self._accept_thread.start()

    # -- 生命周期 ---------------------------------------------------------- #
    @property
    def address(self) -> Tuple[str, int]:
        return (self.host, self.port)

    def close(self) -> None:
        if self._stop.is_set():
            return
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass
        with self._lock:
            conns = list(self._conns)
            threads = list(self._conn_threads)
        for conn in conns:
            try:
                conn.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                conn.close()
            except OSError:
                pass
        if self._accept_thread.is_alive():
            self._accept_thread.join(timeout=2.0)
        for thread in threads:
            if thread.is_alive():
                thread.join(timeout=1.0)

    def __enter__(self) -> "FakeSeeder":
        return self

    def __exit__(self, *exc_info: Any) -> None:
        self.close()

    # -- accept / 连接处理 -------------------------------------------------- #
    def _accept_loop(self) -> None:
        while not self._stop.is_set():
            try:
                conn, _addr = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            thread = threading.Thread(target=self._serve_connection, args=(conn,),
                                      name="fake-seeder-conn", daemon=True)
            with self._lock:
                self._conns.add(conn)
                self._conn_threads.append(thread)
            thread.start()

    def _serve_connection(self, conn: socket.socket) -> None:
        try:
            conn.settimeout(10.0)
            handshake = _recv_exact(conn, HANDSHAKE_LEN)
            if handshake is None:
                return
            if handshake[0] != len(PROTOCOL_NAME) or handshake[1:20] != PROTOCOL_NAME:
                return
            reserved = handshake[20:28]
            infohash = handshake[28:48]
            if infohash != self.infohash:
                return
            reply_reserved = EXTENSION_RESERVED if self.send_extended else reserved
            conn.sendall(bytes([len(PROTOCOL_NAME)]) + PROTOCOL_NAME + reply_reserved
                         + self.infohash + self.peer_id)
            state = _SeederConnState()
            if self.send_extended:
                self._send_extended_handshake(conn)
            # 只发送一次 bitfield：重复 bitfield 在严格实现中属于致命协议错误。
            # 磁力场景下客户端此时还不知道分片数，会把 bitfield 暂存到元数据到手后再消化。
            conn.sendall(peer_message(5, self._bitfield))
            while not self._stop.is_set():
                header = _recv_exact(conn, 4)
                if header is None:
                    break
                (length,) = struct.unpack(">I", header)
                if length == 0:
                    continue  # keepalive
                if length > 1024 * 1024:
                    break
                payload = _recv_exact(conn, length)
                if payload is None:
                    break
                msg_id = payload[0]
                body = payload[1:]
                if msg_id == 2:      # interested -> unchoke（bitfield 已在握手后发过，不能重复）
                    conn.sendall(peer_message(1))
                elif msg_id == 6:    # request
                    self._serve_request(conn, body)
                elif msg_id == EXTENSION_MSG_ID:
                    self._serve_extension(conn, body, state)
                # 其余消息（choke/have/not_interested/cancel/bitfield...）忽略
        except (OSError, ConnectionError, ValueError):
            pass
        finally:
            with self._lock:
                self._conns.discard(conn)
            try:
                conn.close()
            except OSError:
                pass

    # -- 扩展协议（BEP10/BEP9） -------------------------------------------- #
    def _send_extended_handshake(self, conn: socket.socket) -> None:
        payload = b"\x00" + bencode({
            b"m": {b"ut_metadata": UT_METADATA_ID, b"ut_pex": UT_PEX_ID},
            b"metadata_size": len(self.metadata),
            b"v": b"fastdownloader-test-harness/1.0",
        })
        conn.sendall(peer_message(EXTENSION_MSG_ID, payload))

    def _serve_extension(self, conn: socket.socket, body: bytes,
                         state: _SeederConnState) -> None:
        if not body:
            return
        ext_id = body[0]
        try:
            message, _consumed = bdecode_prefix(body[1:])
        except BencodeError:
            return
        if ext_id == 0:  # 对端扩展握手：记录它给 ut_metadata / ut_pex 分配的 id
            if isinstance(message, dict):
                mapping = message.get(b"m")
                if isinstance(mapping, dict):
                    if b"ut_metadata" in mapping:
                        try:
                            state.ut_metadata_id = int(mapping[b"ut_metadata"])
                        except (TypeError, ValueError):
                            pass
                    if b"ut_pex" in mapping:
                        try:
                            state.ut_pex_id = int(mapping[b"ut_pex"])
                        except (TypeError, ValueError):
                            pass
                # 对端握手里通告了 ut_pex 才推 PEX；每个连接只推一次。
                if self._pex_peers and not state.pex_sent and isinstance(mapping, dict):
                    compact = _compact_peers(self._pex_peers)
                    if compact:
                        pex = bencode({b"added": compact,
                                       b"added.f": bytes(len(self._pex_peers))})
                        conn.sendall(peer_message(EXTENSION_MSG_ID,
                                                  bytes([state.ut_pex_id]) + pex))
                        state.pex_sent = True
            return
        if ext_id == UT_PEX_ID:  # 客户端推来的 PEX：计数即可
            with self._lock:
                self.pex_messages_received += 1
            return
        if ext_id != UT_METADATA_ID or not isinstance(message, dict):
            return
        try:
            msg_type = int(message.get(b"msg_type", -1))
            piece = int(message[b"piece"])
        except (KeyError, TypeError, ValueError):
            return
        if msg_type != 0:
            return
        total = len(self.metadata)
        piece_start = piece * METADATA_PIECE_SIZE
        reply_id = state.ut_metadata_id
        if piece < 0 or piece_start >= total:
            conn.sendall(peer_message(EXTENSION_MSG_ID,
                                      bytes([reply_id]) + bencode({b"msg_type": 2, b"piece": piece})))
            return
        if self._metadata_delay:
            time.sleep(self._metadata_delay)
            if self._stop.is_set():
                return
        chunk = self.metadata[piece_start:piece_start + METADATA_PIECE_SIZE]
        reply = bencode({b"msg_type": 1, b"piece": piece, b"total_size": total}) + chunk
        conn.sendall(peer_message(EXTENSION_MSG_ID, bytes([reply_id]) + reply))
        with self._lock:
            state.metadata_pieces.add(piece)

    # -- 数据请求 ---------------------------------------------------------- #
    def _serve_request(self, conn: socket.socket, body: bytes) -> None:
        if len(body) < 12:
            return
        index, begin, length = struct.unpack(">III", body[:12])
        block = self._block_data(index, begin, length)
        if block is None:
            return
        if self._request_delay:
            time.sleep(self._request_delay)
            if self._stop.is_set():
                return
        conn.sendall(peer_message(7, struct.pack(">II", index, begin) + block))
        with self._lock:
            self.requests_served += 1
            self.pieces_served.add(index)

    def _block_data(self, index: int, begin: int, length: int) -> Optional[bytes]:
        if index < 0 or index >= self.piece_count or length <= 0 or length > self.piece_length:
            return None
        start = index * self.piece_length
        piece = self._flat[start:start + self.piece_length]
        if begin < 0 or begin + length > len(piece):
            return None
        block = bytearray(piece[begin:begin + length])
        corrupt = False
        if self.corrupt_piece_index == index:
            if self.corrupt_mode == "always":
                corrupt = True
            else:
                with self._lock:
                    if begin not in self._corrupted_offsets:
                        self._corrupted_offsets.add(begin)
                        corrupt = True
        if corrupt:
            for offset in range(0, len(block), 97):
                block[offset] ^= 0xFF
            with self._lock:
                self.corrupted_blocks_served += 1

        return bytes(block)


# --------------------------------------------------------------------------- #
# PeerClient：测试用最小 leecher，连接到引擎的做种端口按块下载
# --------------------------------------------------------------------------- #
class PeerClient:
    """对一个做种中的 peer 完成握手 + 下载，用于验证上传链路。

    只实现测试需要的最小协议：handshake / bitfield / have / unchoke / request /
    piece / keepalive；按分片内块顺序串行请求（本机回环足够快）。
    """

    def __init__(self, address, info_hash, peer_id=None, timeout=15.0):
        if isinstance(info_hash, str):
            info_hash = bytes.fromhex(info_hash)
        if len(info_hash) != 20:
            raise ValueError("info_hash 必须是 20 字节")
        self.info_hash = info_hash
        self.peer_id = peer_id or (b"-PY0001-" + os.urandom(12))
        if len(self.peer_id) != 20:
            raise ValueError("peer_id 必须是 20 字节")
        self.sock = socket.create_connection(address, timeout=timeout)
        self.sock.settimeout(timeout)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *exc_info):
        self.close()

    def _recv_message(self):
        header = _recv_exact(self.sock, 4)
        if header is None:
            raise ConnectionError("peer closed during download")
        (length,) = struct.unpack(">I", header)
        if length == 0:
            return (None, b"")
        if length > 4 * 1024 * 1024:
            raise ValueError("message too large: %d" % length)
        body = _recv_exact(self.sock, length)
        if body is None:
            raise ConnectionError("peer closed during download")
        return (body[0], body[1:])

    def handshake(self):
        self.sock.sendall(make_handshake(self.info_hash, self.peer_id))
        reply = _recv_exact(self.sock, HANDSHAKE_LEN)
        if (reply is None or reply[0] != len(PROTOCOL_NAME)
                or reply[1:20] != PROTOCOL_NAME):
            raise AssertionError("bad handshake reply: %r" % (reply[:20] if reply else None,))
        if reply[28:48] != self.info_hash:
            raise AssertionError("handshake infohash mismatch")

    def download(self, piece_count, piece_length, total_length, timeout=60.0):
        """请求全部分片并把内容拼起来返回；只接受与请求匹配的 piece 消息。"""
        import time as _time

        if piece_count <= 0 or piece_length <= 0 or total_length <= 0:
            raise ValueError("invalid torrent geometry")
        deadline = _time.monotonic() + timeout
        self.handshake()
        self.sock.sendall(peer_message(2))  # interested
        unchoked = False
        while not unchoked:
            if _time.monotonic() > deadline:
                raise TimeoutError("peer never unchoked us")
            msg_id, _payload = self._recv_message()
            if msg_id == 1:  # unchoke
                unchoked = True
        data = bytearray(total_length)
        for index in range(piece_count):
            piece_size = min(piece_length, total_length - index * piece_length)
            start = 0
            while start < piece_size:
                length = min(BLOCK_SIZE, piece_size - start)
                self.sock.sendall(peer_message(
                    6, struct.pack(">III", index, start, length)))
                while True:
                    if _time.monotonic() > deadline:
                        raise TimeoutError("piece %d offset %d timeout" % (index, start))
                    msg_id, payload = self._recv_message()
                    if msg_id == 7:  # piece
                        if len(payload) < 8:
                            raise AssertionError("short piece message")
                        ridx, roff = struct.unpack(">II", payload[:8])
                        if ridx != index or roff != start:
                            raise AssertionError(
                                "unexpected piece %d/%d (want %d/%d)"
                                % (ridx, roff, index, start))
                        chunk = payload[8:]
                        if len(chunk) != length:
                            raise AssertionError("short piece data")
                        data[index * piece_length + start:
                             index * piece_length + start + length] = chunk
                        break
                    # keepalive / bitfield / have 等忽略
                start += length
        return bytes(data)
