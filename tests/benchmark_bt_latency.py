# tests/benchmark_bt_latency.py - 手动 BT 吞吐基准（非 unittest，不会自动执行）
#
# 用多进程假 seeder 模拟 WAN 延迟：每个 seeder 先把管道里攒到的请求收齐，再
# sleep 一个 RTT 后整批回复。这样"每 peer 在途块数 / 同时下载分片数"就是吞吐瓶颈，
# 正好用来回归验证调度器优化（rarest-first、动态分片数、深管道、endgame）。
#
# 用法：
#   python tests/benchmark_bt_latency.py                  # 用 bt/dist/fastbt.dll
#   FASTBT_DLL=bt/build_tmp/xxx.dll python tests/benchmark_bt_latency.py
#
# 输出：每个场景一行 JSON（size/piece/seeders/rtt/耗时/MB/s）。


"""Latency-bound BT throughput benchmark (offline, multi-process seeders).

Each seeder process batches all pipelined requests, sleeps one simulated RTT,
then answers the whole batch. This makes request-pipeline depth and active-piece
count the binding constraints, which is what WAN downloads look like.
"""
import hashlib, json, multiprocessing as mp, os, shutil, socket, struct, sys, tempfile, threading, time

ROOT = r'D:\fastdownloader'
sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.join(ROOT, 'tests'))
os.chdir(ROOT)

from bt_harness import FakeTracker, make_torrent_spec, write_torrent, peer_message, make_handshake

PEER_ID = b'-FB0001-benchmark123'  # 8 + 12 = 20 bytes


def _payload(size):
    return bytes(bytearray((i * 131 + 17) & 0xFF for i in range(size)))


def _bitfield(piece_count):
    bits = bytearray((piece_count + 7) // 8)
    for i in range(piece_count):
        bits[i // 8] |= 1 << (7 - i % 8)
    return bytes(bits)


def _seeder_serve(conn, payload, piece_count, piece_len, infohash, rtt, bitfield):
    conn.settimeout(5.0)
    try:
        hs = b''
        while len(hs) < 68:
            chunk = conn.recv(68 - len(hs))
            if not chunk:
                return
            hs += chunk
        if hs[28:48] != infohash:
            return
        conn.sendall(make_handshake(infohash, PEER_ID))
        conn.sendall(peer_message(5, bitfield))
        buf = bytearray()
        pending = []
        conn.settimeout(0.005)  # 5ms drain window: collect a batch of pipelined requests
        while True:
            closed = False
            while True:
                try:
                    data = conn.recv(65536)
                except socket.timeout:
                    break
                except OSError:
                    return
                if not data:
                    closed = True
                    break
                buf += data
            # parse complete frames
            while len(buf) >= 4:
                (length,) = struct.unpack('>I', buf[:4])
                if length == 0:
                    del buf[:4]
                    continue
                if len(buf) < 4 + length:
                    break
                body = bytes(buf[4:4 + length])
                del buf[:4 + length]
                mid = body[0]
                if mid == 2:  # interested
                    conn.sendall(peer_message(1))
                elif mid == 6 and len(body) >= 12:  # request
                    idx, off, ln = struct.unpack('>III', body[1:13])
                    pending.append((idx, off, ln))
                elif mid == 8:  # cancel: drop matching pending request
                    if len(body) >= 12:
                        cidx, coff, clen = struct.unpack('>III', body[1:13])
                        pending = [r for r in pending if r != (cidx, coff, clen)]
            if closed:
                return
            if pending:
                time.sleep(rtt)
                out = bytearray()
                for idx, off, ln in pending:
                    start = idx * piece_len + off
                    data = payload[start:start + ln]
                    if len(data) != ln:
                        break
                    out += struct.pack('>I', 9 + ln) + b'\x07' + struct.pack('>II', idx, off) + data
                pending = []
                if out:
                    conn.sendall(bytes(out))
    finally:
        try:
            conn.close()
        except OSError:
            pass


def _seeder_main(infohash_hex, size, piece_len, rtt, ready_q):
    payload = _payload(size)
    piece_count = (size + piece_len - 1) // piece_len
    bitfield = _bitfield(piece_count)
    infohash = bytes.fromhex(infohash_hex)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('127.0.0.1', 0))
    srv.listen(16)
    ready_q.put(srv.getsockname()[1])
    while True:
        try:
            conn, _ = srv.accept()
        except OSError:
            return
        threading.Thread(target=_seeder_serve,
                         args=(conn, payload, piece_count, piece_len, infohash, rtt, bitfield),
                         daemon=True).start()


def run(size_mb, piece_kb, seeders, rtt_s, timeout=180):
    import torrent_engine as te
    size = int(size_mb * 1024 * 1024)
    piece_len = int(piece_kb * 1024)
    payload = _payload(size)
    ctx = mp.get_context('spawn')
    tmp = tempfile.mkdtemp(prefix='fd_lat_')
    procs = []
    try:
        tracker = FakeTracker()
        spec = make_torrent_spec(payload, piece_length=piece_len, name='lat.bin',
                                 announce_url=tracker.announce_url)
        ready_q = ctx.Queue()
        for _ in range(seeders):
            p = ctx.Process(target=_seeder_main,
                            args=(spec.info_hash_hex, size, piece_len, rtt_s, ready_q),
                            daemon=True)
            p.start()
            procs.append(p)
        ports = []
        deadline = time.time() + 20
        import queue as queue_mod

        while len(ports) < seeders and time.time() < deadline:
            try:
                ports.append(ready_q.get(timeout=1))
            except queue_mod.Empty:
                continue
            except Exception:
                break
        if len(ports) != seeders:
            print(json.dumps({'error': 'seeders failed to start', 'ports': len(ports)}))
            return
        tracker.set_peers([('127.0.0.1', port) for port in ports])
        torrent_path = write_torrent(spec, os.path.join(tmp, 'lat.torrent'))
        eng = te.TorrentEngine(data_dir=os.path.join(tmp, 'state'), dht_enabled=False)
        task = eng.add_torrent(torrent_path, os.path.join(tmp, 'dl'), start_paused=True)
        t0 = time.time()
        task.start()
        status = 'timeout'
        while time.time() - t0 < timeout:
            task.poll()
            if task.status in ('completed', 'error', 'stopped'):
                status = task.status
                break
            time.sleep(0.02)
        elapsed = time.time() - t0
        try:
            eng.shutdown()
        except Exception:
            pass
        out = os.path.join(tmp, 'dl', 'lat.bin')
        ok = os.path.isfile(out) and os.path.getsize(out) == size and hashlib.sha256(open(out, 'rb').read()).digest() == hashlib.sha256(payload).digest()
        print(json.dumps({
            'size_mb': size_mb, 'piece_kb': piece_kb, 'seeders': seeders, 'rtt_ms': round(rtt_s * 1000),
            'status': status, 'ok': ok, 'elapsed_s': round(elapsed, 3),
            'mb_per_s': round(size_mb / elapsed, 2) if status == 'completed' else 0,
            'dll': os.path.basename(os.environ.get('FASTBT_DLL', 'bt/dist/fastbt.dll')),
        }), flush=True)
    finally:
        for p in procs:
            if p.is_alive():
                p.terminate()
        for p in procs:
            p.join(timeout=3)
        shutil.rmtree(tmp, ignore_errors=True)


CASES = [
    # (size_mb, piece_kb, seeders, rtt_s)
    (16, 256, 1, 0.050),    # single peer, 50ms RTT: bounded by per-peer pipeline
    (32, 64, 6, 0.020),     # many peers, small pieces: bounded by active-piece count
    (32, 256, 6, 0.020),
    (32, 256, 6, 0.050),
]

if __name__ == '__main__':
    for args in CASES:
        run(*args)