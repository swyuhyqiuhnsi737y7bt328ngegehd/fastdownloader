# torrent_engine.py - 原生 BitTorrent 引擎（bt/fastbt.dll）的 Python 封装
#
# 架构：C++ 引擎在 bt/ 目录，编译为 fastbt.dll，导出稳定 C ABI（bt/fastbt_api.h）。
# 本模块用 ctypes 加载 DLL，封装成 TorrentEngine / TorrentTask：
#   - CLI 直接使用；
#   - GUI 用 QTimer 定时 engine.poll() 刷新任务状态。
#
# 运行前提：先执行 bt\build_bt.bat 生成 bt\dist\fastbt.dll；找不到 DLL 时
# is_available() 返回 False，TorrentEngine.get() 抛 TorrentUnavailable。
import ctypes
import json
import os
import sys
import threading
import time

# ---- C ABI 常量（必须与 bt/fastbt_api.h 一致）----
FD_BT_ABI_VERSION = 1
FD_BT_HASH_HEX_LEN = 41
FD_BT_NAME_MAX = 260
FD_BT_PATH_MAX = 520
FD_BT_ERROR_MAX = 512

FD_BT_OK = 0
FD_BT_ERR_INVALID_ARG = -1
FD_BT_ERR_NOT_INITIALIZED = -2
FD_BT_ERR_NOT_FOUND = -3
FD_BT_ERR_IO = -4
FD_BT_ERR_PARSE = -5
FD_BT_ERR_UNSUPPORTED = -6
FD_BT_ERR_INTERNAL = -7
FD_BT_ERR_BUSY = -8

FD_BT_STATE_IDLE = 0
FD_BT_STATE_METADATA = 1
FD_BT_STATE_CHECKING = 2
FD_BT_STATE_DOWNLOADING = 3
FD_BT_STATE_PAUSED = 4
FD_BT_STATE_COMPLETED = 5
FD_BT_STATE_ERROR = 6
FD_BT_STATE_STOPPED = 7

_STATE_NAMES = {
    FD_BT_STATE_IDLE: "ready",
    FD_BT_STATE_METADATA: "metadata",
    FD_BT_STATE_CHECKING: "checking",
    FD_BT_STATE_DOWNLOADING: "downloading",
    FD_BT_STATE_PAUSED: "paused",
    FD_BT_STATE_COMPLETED: "completed",
    FD_BT_STATE_ERROR: "error",
    FD_BT_STATE_STOPPED: "stopped",
}

_ERROR_HINTS = {
    FD_BT_ERR_INVALID_ARG: "参数无效",
    FD_BT_ERR_NOT_INITIALIZED: "引擎未初始化",
    FD_BT_ERR_NOT_FOUND: "任务不存在",
    FD_BT_ERR_IO: "文件读写失败",
    FD_BT_ERR_PARSE: "文件解析失败",
    FD_BT_ERR_UNSUPPORTED: "不支持的格式",
    FD_BT_ERR_INTERNAL: "引擎内部错误",
    FD_BT_ERR_BUSY: "引擎已初始化",
}

TERMINAL_STATES = ("completed", "error", "stopped")


class TorrentUnavailable(RuntimeError):
    """fastbt.dll 不存在或加载失败。"""


class TorrentError(RuntimeError):
    """引擎返回错误。"""

    def __init__(self, code, message):
        self.code = code
        self.message = message
        super().__init__("[{}] {}".format(code, message))


class FdConfig(ctypes.Structure):
    _fields_ = [
        ("data_dir", ctypes.c_char_p),
        ("proxy", ctypes.c_char_p),
        ("dht_bootstrap", ctypes.c_char_p),
        ("listen_port", ctypes.c_int32),
        ("connection_limit", ctypes.c_int32),
        ("download_limit", ctypes.c_int64),
        ("upload_limit", ctypes.c_int64),
        ("enable_upload", ctypes.c_int32),
        ("verify_on_add", ctypes.c_int32),
        ("dht_enabled", ctypes.c_int32),
        ("flags", ctypes.c_int32),
    ]


class FdStatus(ctypes.Structure):
    _fields_ = [
        ("abi_version", ctypes.c_int32),
        ("torrent_id", ctypes.c_int32),
        ("state", ctypes.c_int32),
        ("error_code", ctypes.c_int32),
        ("total_bytes", ctypes.c_int64),
        ("done_bytes", ctypes.c_int64),
        ("downloaded_bytes", ctypes.c_int64),
        ("uploaded_bytes", ctypes.c_int64),
        ("down_speed", ctypes.c_int64),
        ("up_speed", ctypes.c_int64),
        ("piece_count", ctypes.c_int32),
        ("piece_done", ctypes.c_int32),
        ("peers_connected", ctypes.c_int32),
        ("seeds_connected", ctypes.c_int32),
        ("tracker_count", ctypes.c_int32),
        ("tracker_ok", ctypes.c_int32),
        ("info_hash_hex", ctypes.c_char * FD_BT_HASH_HEX_LEN),
        ("name", ctypes.c_char * FD_BT_NAME_MAX),
        ("save_path", ctypes.c_char * FD_BT_PATH_MAX),
        ("error_msg", ctypes.c_char * FD_BT_ERROR_MAX),
    ]


def _decode(raw):
    """NUL 结尾的 UTF-8 bytes -> str（容错解码，绝不抛异常）。"""
    if isinstance(raw, bytes):
        return raw.split(b"\x00", 1)[0].decode("utf-8", "replace")
    return str(raw or "")


def _encode(text):
    return (text or "").encode("utf-8")


def _data_dir():
    # 注意不要用 "bt"：源码运行时 paths.data_file("bt") 是仓库里的 bt/（C++ 源码目录），
    # 把 BT 续传状态写进去会污染源码树。用独立的 bt_state/。
    override = os.environ.get("FASTBT_STATE_DIR")
    if override:
        return override
    try:
        from paths import data_file

        return data_file("bt_state")
    except Exception:
        base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
        return os.path.join(base, "FastDownloader", "bt_state")


def _candidate_dll_paths():
    here = os.path.dirname(os.path.abspath(__file__))
    candidates = []
    env = os.environ.get("FASTBT_DLL")
    if env:
        candidates.append(env)
    candidates.append(os.path.join(here, "bt", "dist", "fastbt.dll"))
    candidates.append(os.path.join(here, "fastbt.dll"))
    try:
        argv0 = sys.argv[0] if sys.argv else ""
        if argv0:
            candidates.append(
                os.path.join(os.path.dirname(os.path.abspath(argv0)), "fastbt.dll")
            )
    except Exception:
        pass
    try:
        from paths import get_data_dir

        candidates.append(os.path.join(get_data_dir(), "fastbt.dll"))
    except Exception:
        pass
    return candidates


def find_library_path():
    """返回 fastbt.dll 的绝对路径；找不到返回 None。"""
    for path in _candidate_dll_paths():
        if path and os.path.isfile(path):
            return os.path.abspath(path)
    return None


def is_available():
    """fastbt.dll 是否可用（只用文件存在性判断，加载失败会在 get() 时抛错）。"""
    return find_library_path() is not None


class _Library:
    """ctypes 绑定层：加载 DLL 并声明所有导出函数的签名。"""

    _instance = None
    _instance_lock = threading.Lock()

    def __init__(self, path):
        self.path = path
        try:
            self.lib = ctypes.WinDLL(path)
        except (OSError, AttributeError) as exc:
            raise TorrentUnavailable("无法加载 fastbt.dll：{}".format(exc))
        self._bind()

    @classmethod
    def load(cls):
        if cls._instance is not None:
            return cls._instance
        with cls._instance_lock:
            if cls._instance is None:
                path = find_library_path()
                if not path:
                    raise TorrentUnavailable(
                        "未找到 fastbt.dll，请先运行 bt\\build_bt.bat 编译原生引擎"
                    )
                lib = cls(path)
                abi = lib.lib.fd_bt_abi_version()
                if abi != FD_BT_ABI_VERSION:
                    raise TorrentUnavailable(
                        "fastbt.dll ABI 版本不匹配：{} != {}".format(
                            abi, FD_BT_ABI_VERSION
                        )
                    )
                cls._instance = lib
        return cls._instance

    @classmethod
    def reset(cls):
        with cls._instance_lock:
            cls._instance = None

    def _bind(self):
        c_int32 = ctypes.c_int32
        c_int64 = ctypes.c_int64
        c_char_p = ctypes.c_char_p
        c_void_p = ctypes.c_void_p
        int32_p = ctypes.POINTER(c_int32)

        def sig(name, restype, argtypes):
            fn = getattr(self.lib, name)
            fn.restype = restype
            fn.argtypes = argtypes
            setattr(self, name, fn)

        sig("fd_bt_abi_version", c_int32, [])
        sig("fd_bt_version", c_char_p, [])
        sig("fd_bt_status_size", c_int32, [])
        sig("fd_bt_config_size", c_int32, [])
        sig("fd_bt_init", c_int32, [ctypes.POINTER(FdConfig)])
        sig("fd_bt_shutdown", None, [])
        sig("fd_bt_add_torrent_file", c_int32, [c_char_p, c_char_p, c_int32, int32_p])
        sig("fd_bt_add_magnet", c_int32, [c_char_p, c_char_p, c_int32, int32_p])
        sig("fd_bt_start", c_int32, [c_int32])
        sig("fd_bt_pause", c_int32, [c_int32])
        sig("fd_bt_stop", c_int32, [c_int32])
        sig("fd_bt_remove", c_int32, [c_int32, c_int32])
        sig("fd_bt_get_status", c_int32, [c_int32, ctypes.POINTER(FdStatus)])
        sig("fd_bt_get_info_json", c_int32, [c_int32, c_void_p, c_int32])
        sig("fd_bt_get_torrent_file", c_int32, [c_int32, c_void_p, c_int32])
        sig("fd_bt_count", c_int32, [])
        sig("fd_bt_set_limits", c_int32, [c_int64, c_int64])
        sig("fd_bt_get_last_error", c_int32, [c_void_p, c_int32])

    # ---- 辅助 ----
    def last_error(self):
        buf = ctypes.create_string_buffer(FD_BT_ERROR_MAX)
        try:
            n = self.fd_bt_get_last_error(
                ctypes.cast(buf, ctypes.c_void_p), FD_BT_ERROR_MAX
            )
        except Exception:
            return "未知错误"
        if n is None or n <= 0:
            return "未知错误"
        return _decode(buf.raw[:n])

    def _raise_last(self, code, action):
        hint = _ERROR_HINTS.get(code, "操作失败")
        detail = self.last_error()
        raise TorrentError(code, "{}：{}（{}）".format(action, hint, detail))

    def _buffer_result(self, fn, torrent_id):
        need = fn(torrent_id, None, 0)
        if need < 0:
            self._raise_last(need, "读取任务信息")
        if need == 0:
            return b""
        buf = ctypes.create_string_buffer(need)
        written = fn(torrent_id, ctypes.cast(buf, ctypes.c_void_p), need)
        if written < 0:
            self._raise_last(written, "读取任务信息")
        return buf.raw[:written]

    def info_json(self, torrent_id):
        raw = self._buffer_result(self.fd_bt_get_info_json, torrent_id)
        try:
            return json.loads(raw.decode("utf-8", "replace")) if raw else {}
        except (ValueError, TypeError):
            return {}

    def torrent_bytes(self, torrent_id):
        return self._buffer_result(self.fd_bt_get_torrent_file, torrent_id)


def get_library():
    """加载并返回 DLL 绑定对象（供 ABI 测试直接用）。"""
    return _Library.load()


class TorrentTask:
    """一个 BT 任务；属性设计成与 engine.DownloadTask 相近，方便 GUI/CLI 复用。"""

    def __init__(self, engine, task_id, url, save_path, is_magnet=False):
        self.engine = engine
        self.task_id = int(task_id)
        self.url = url
        self.save_path = save_path
        self.is_torrent = True
        self.is_magnet = bool(is_magnet)
        self.name = os.path.basename(str(url).rstrip("\\/")) or str(url)
        self.status = "ready"
        self.downloaded = 0
        self.total = 0
        self.done_bytes = 0
        self.speed = 0.0
        self.uploaded = 0
        self.up_speed = 0.0
        self.upload_ratio = 0.0
        self.listen_port = 0
        self.seeding = False
        self.percent = 0.0
        self.error_msg = ""
        self.error_code = 0
        self.peers = 0
        self.seeds = 0
        self.piece_count = 0
        self.piece_done = 0
        self.info_hash = ""
        self._final_path = None
        self._callback = None
        self._last_state = None
        self._lock = threading.RLock()

    # ---- 兼容 engine.DownloadTask 的私有别名 ----
    @property
    def _error_msg(self):
        return self.error_msg

    def set_callback(self, callback):
        with self._lock:
            self._callback = callback

    def start(self):
        self._call(self.engine._lib.fd_bt_start, "开始任务")
        self.poll()
        return True

    def pause(self):
        self._call(self.engine._lib.fd_bt_pause, "暂停任务")
        self.poll()
        return True

    def stop(self):
        self._call(self.engine._lib.fd_bt_stop, "停止任务")
        self.poll()
        return True

    def remove(self, delete_files=False):
        self._call(
            self.engine._lib.fd_bt_remove,
            "删除任务",
            1 if delete_files else 0,
            has_extra=True,
        )
        with self._lock:
            self.status = "stopped"
        self.engine._forget(self.task_id)
        return True

    def _call(self, fn, action, extra=None, has_extra=False):
        if has_extra:
            code = fn(self.task_id, extra)
        else:
            code = fn(self.task_id)
        if code != FD_BT_OK:
            self.engine._lib._raise_last(code, action)
        return code

    def poll(self):
        """从引擎拉一次最新状态；状态变化时触发回调。"""
        status = FdStatus()
        code = self.engine._lib.fd_bt_get_status(self.task_id, ctypes.byref(status))
        if code != FD_BT_OK:
            return False
        with self._lock:
            old = self.status
            self.status = _STATE_NAMES.get(status.state, "error")
            self.error_code = int(status.error_code)
            self.error_msg = _decode(status.error_msg)
            self.total = int(status.total_bytes)
            self.done_bytes = int(status.done_bytes)
            self.downloaded = int(status.downloaded_bytes)
            self.speed = float(status.down_speed)
            self.uploaded = int(status.uploaded_bytes)
            self.up_speed = float(status.up_speed)
            self.upload_ratio = (
                self.uploaded / float(self.total) if self.total > 0 else 0.0
            )
            self.percent = (
                100.0 * self.done_bytes / self.total if self.total > 0 else 0.0
            )
            self.peers = int(status.peers_connected)
            self.seeds = int(status.seeds_connected)
            self.piece_count = int(status.piece_count)
            self.piece_done = int(status.piece_done)
            self.info_hash = _decode(status.info_hash_hex)
            name = _decode(status.name)
            if name:
                self.name = name
            save_path = _decode(status.save_path)
            if save_path:
                self.save_path = save_path
            changed = old != self.status
            callback = self._callback if changed else None
        if callback is not None:
            try:
                callback(self.task_id, self.status, self)
            except Exception:
                pass
        return True

    def get_info(self):
        """GUI 详情用：常用字段 + 引擎 JSON 详情（文件/tracker 等）。"""
        with self._lock:
            info = {
                "name": self.name,
                "status": self.status,
                "path": self.save_path,
                "percent": self.percent,
                "speed": self.speed,
                "downloaded": self.downloaded,
                "done_bytes": self.done_bytes,
                "uploaded": self.uploaded,
                "up_speed": self.up_speed,
                "upload_ratio": self.upload_ratio,
                "total": self.total,
                "peers": self.peers,
                "seeds": self.seeds,
                "piece_done": self.piece_done,
                "piece_count": self.piece_count,
                "info_hash": self.info_hash,
                "is_magnet": self.is_magnet,
                "error": self.error_msg,
            }
        try:
            detail = self.engine._lib.info_json(self.task_id)
            if isinstance(detail, dict):
                info.update({k: v for k, v in detail.items() if k not in info})
        except TorrentError:
            pass
        return info

    @property
    def is_active(self):
        return self.status in ("metadata", "checking", "downloading")

    @property
    def finished(self):
        return self.status in TERMINAL_STATES

    def __repr__(self):
        return "<TorrentTask {} {} {}>".format(self.task_id, self.status, self.name)


class TorrentEngine:
    """引擎单例：负责初始化 DLL、创建任务、轮询状态。"""

    _instance = None
    _instance_lock = threading.Lock()

    def __init__(
        self,
        data_dir=None,
        proxy="",
        dht_enabled=True,
        enable_upload=False,
        listen_port=0,
        upload_limit=0,
    ):
        self._lib = _Library.load()
        self._lock = threading.RLock()
        self._tasks = {}
        self._closed = False
        self.enable_upload = bool(enable_upload)
        self.upload_limit = max(0, int(upload_limit or 0))
        resumed_dir = data_dir or _data_dir()
        try:
            os.makedirs(resumed_dir, exist_ok=True)
        except OSError:
            pass
        config = FdConfig()
        config.data_dir = _encode(resumed_dir)
        config.proxy = _encode(proxy or "")
        config.dht_bootstrap = None
        config.listen_port = max(0, int(listen_port or 0))
        config.connection_limit = 50  # fd_set 上限 64，留出余量
        config.download_limit = 0
        config.upload_limit = self.upload_limit
        config.enable_upload = 1 if self.enable_upload else 0
        config.verify_on_add = 1
        config.dht_enabled = 1 if dht_enabled else 0
        config.flags = 0
        code = self._lib.fd_bt_init(ctypes.byref(config))
        if code != FD_BT_OK:
            self._lib._raise_last(code, "初始化 BT 引擎")
        self.data_dir = resumed_dir
        self.listen_port = int(listen_port or 0)

    # ---- 单例 ----
    @classmethod
    def get(
        cls,
        data_dir=None,
        proxy="",
        dht_enabled=True,
        enable_upload=False,
        listen_port=0,
        upload_limit=0,
    ):
        if cls._instance is not None:
            return cls._instance
        with cls._instance_lock:
            if cls._instance is None:
                cls._instance = cls(
                    data_dir=data_dir,
                    proxy=proxy,
                    dht_enabled=dht_enabled,
                    enable_upload=enable_upload,
                    listen_port=listen_port,
                    upload_limit=upload_limit,
                )
        return cls._instance

    @classmethod
    def reset(cls):
        inst = cls._instance
        cls._instance = None
        if inst is not None:
            try:
                inst.shutdown()
            except Exception:
                pass

    # ---- 任务管理 ----
    def add_torrent(self, torrent_path, save_dir, start_paused=True):
        torrent_path = os.path.abspath(torrent_path)
        if not os.path.isfile(torrent_path):
            raise TorrentError(
                FD_BT_ERR_INVALID_ARG, "种子文件不存在：{}".format(torrent_path)
            )
        save_dir = os.path.abspath(save_dir or os.path.expanduser("~"))
        try:
            os.makedirs(save_dir, exist_ok=True)
        except OSError as exc:
            raise TorrentError(FD_BT_ERR_IO, "创建保存目录失败：{}".format(exc))
        task_id = ctypes.c_int32(-1)
        code = self._lib.fd_bt_add_torrent_file(
            _encode(torrent_path),
            _encode(save_dir),
            1 if start_paused else 0,
            ctypes.byref(task_id),
        )
        if code != FD_BT_OK:
            self._lib._raise_last(code, "添加种子任务")
        task = TorrentTask(self, task_id.value, torrent_path, save_dir, is_magnet=False)
        self._register(task)
        return task

    def add_magnet(self, magnet_uri, save_dir, start_paused=True):
        uri = (magnet_uri or "").strip()
        if not uri.lower().startswith("magnet:?"):
            raise TorrentError(
                FD_BT_ERR_INVALID_ARG, "不是合法的磁力链：{}".format(uri[:80])
            )
        save_dir = os.path.abspath(save_dir or os.path.expanduser("~"))
        try:
            os.makedirs(save_dir, exist_ok=True)
        except OSError as exc:
            raise TorrentError(FD_BT_ERR_IO, "创建保存目录失败：{}".format(exc))
        task_id = ctypes.c_int32(-1)
        code = self._lib.fd_bt_add_magnet(
            _encode(uri),
            _encode(save_dir),
            1 if start_paused else 0,
            ctypes.byref(task_id),
        )
        if code != FD_BT_OK:
            self._lib._raise_last(code, "添加磁力任务")
        task = TorrentTask(self, task_id.value, uri, save_dir, is_magnet=True)
        self._register(task)
        return task

    def _register(self, task):
        with self._lock:
            self._tasks[task.task_id] = task

    def _forget(self, task_id):
        with self._lock:
            self._tasks.pop(task_id, None)

    def tasks(self):
        with self._lock:
            return list(self._tasks.values())

    def task(self, task_id):
        with self._lock:
            return self._tasks.get(task_id)

    def poll(self):
        for task in self.tasks():
            try:
                task.poll()
            except Exception:
                pass

    def set_limits(self, download_bytes_per_sec=0, upload_bytes_per_sec=0):
        code = self._lib.fd_bt_set_limits(
            int(download_bytes_per_sec), int(upload_bytes_per_sec)
        )
        if code != FD_BT_OK:
            self._lib._raise_last(code, "设置 BT 限速")

    def count(self):
        code = self._lib.fd_bt_count()
        return max(0, int(code))

    def shutdown(self):
        with self._lock:
            if self._closed:
                return
            self._closed = True
            self._tasks.clear()
        try:
            self._lib.fd_bt_shutdown()
        finally:
            _Library.reset()


def speed_limit_from_kbps(kbps):
    """设置页/CLI 的 KB/s -> 引擎 bytes/s。"""
    try:
        return max(0, int(float(kbps or 0) * 1024))
    except (TypeError, ValueError):
        return 0
