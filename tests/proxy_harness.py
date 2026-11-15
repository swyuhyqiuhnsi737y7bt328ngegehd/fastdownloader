# tests/proxy_harness.py - 测试用最小代理（SOCKS5 / HTTP CONNECT）
#
# 只做 CONNECT、记录连接与目标地址，用于验证 BT peer 连接确实走了代理。
# 所有流量都在 127.0.0.1，不访问外网。

import socket
import struct
import threading


def _recv_exact(sock, count):
    data = b""
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            return None
        data += chunk
    return data


def _pump(src, dst):
    try:
        while True:
            data = src.recv(65536)
            if not data:
                break
            dst.sendall(data)
    except OSError:
        pass
    finally:
        try:
            dst.shutdown(socket.SHUT_WR)
        except OSError:
            pass


class _BaseProxy:
    def __init__(self, host="127.0.0.1"):
        self._server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._server.bind((host, 0))
        self._server.listen(64)
        self._server.settimeout(0.5)
        self.address = self._server.getsockname()
        self._stop = threading.Event()
        self._thread = None
        self._lock = threading.Lock()
        self.connections = 0
        self.targets = []

    def __enter__(self):
        self.start()
        return self

    def __exit__(self, *exc_info):
        self.close()

    def start(self):
        if self._thread is not None:
            return self
        self._thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._thread.start()
        return self

    def close(self):
        self._stop.set()
        try:
            self._server.close()
        except OSError:
            pass
        if self._thread is not None:
            self._thread.join(timeout=3)
            self._thread = None

    def _accept_loop(self):
        while not self._stop.is_set():
            try:
                conn, _addr = self._server.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    def _record(self, host, port):
        with self._lock:
            self.connections += 1
            self.targets.append((host, port))

    def _relay(self, conn, upstream):
        pump = threading.Thread(target=_pump, args=(conn, upstream), daemon=True)
        pump.start()
        _pump(upstream, conn)
        pump.join(timeout=5)

    def _handle(self, conn):
        raise NotImplementedError


class Socks5Proxy(_BaseProxy):
    """SOCKS5（无认证）CONNECT 代理。"""

    def _handle(self, conn):
        upstream = None
        try:
            conn.settimeout(10)
            head = _recv_exact(conn, 2)
            if head is None or head[0] != 5:
                return
            methods = _recv_exact(conn, head[1])
            if methods is None:
                return
            conn.sendall(b"\x05\x00")  # NO AUTH
            req = _recv_exact(conn, 4)
            if req is None or req[0] != 5 or req[1] != 1:
                return
            atyp = req[3]
            if atyp == 1:
                raw = _recv_exact(conn, 4)
                if raw is None:
                    return
                host = socket.inet_ntoa(raw)
            elif atyp == 3:
                length = _recv_exact(conn, 1)
                if length is None:
                    return
                raw = _recv_exact(conn, length[0])
                if raw is None:
                    return
                host = raw.decode("ascii", "replace")
            elif atyp == 4:
                raw = _recv_exact(conn, 16)
                if raw is None:
                    return
                host = socket.inet_ntop(socket.AF_INET6, raw)
            else:
                return
            port_raw = _recv_exact(conn, 2)
            if port_raw is None:
                return
            port = struct.unpack(">H", port_raw)[0]
            self._record(host, port)
            upstream = socket.create_connection((host, port), timeout=10)
            conn.sendall(b"\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00")
            self._relay(conn, upstream)
        except (OSError, ValueError):
            pass
        finally:
            for sock in (conn, upstream):
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass


class HttpConnectProxy(_BaseProxy):
    """HTTP CONNECT 代理（无认证），用于验证 peer 的 HTTP(S) 代理路径。"""

    def _handle(self, conn):
        upstream = None
        try:
            conn.settimeout(10)
            buf = b""
            while b"\r\n\r\n" not in buf:
                chunk = conn.recv(4096)
                if not chunk:
                    return
                buf += chunk
                if len(buf) > 16384:
                    return
            request_line = buf.split(b"\r\n", 1)[0].decode("ascii", "replace")
            parts = request_line.split()
            if len(parts) < 2 or parts[0].upper() != "CONNECT":
                conn.sendall(b"HTTP/1.1 405 Method Not Allowed\r\n\r\n")
                return
            authority = parts[1]
            host, _, port_text = authority.rpartition(":")
            port = int(port_text)
            self._record(host, port)
            upstream = socket.create_connection((host, port), timeout=10)
            conn.sendall(b"HTTP/1.1 200 Connection Established\r\n\r\n")
            self._relay(conn, upstream)
        except (OSError, ValueError):
            pass
        finally:
            for sock in (conn, upstream):
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass
