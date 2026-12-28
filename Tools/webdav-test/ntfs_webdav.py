#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
DEVELOPER-ONLY TEST HARNESS -- NOT THE PRODUCT.

Loopback WebDAV server that serves an NTFS image through the NoTFSBarrier C engine
(Engine/ntfsbridge.c + libntfs-3g), so the engine can be exercised from Finder /
mount_webdav on a machine without the FSKit entitlement. It tests the ENGINE only.
It is not FSKit, not the shipping code path, and its performance is meaningless.

Python 3.9 stdlib only. Binds to 127.0.0.1 only. Every engine call is serialized
by one lock (the engine is not thread safe).
"""
import argparse, base64, ctypes, errno, fcntl, hashlib, hmac, os, re, select, signal, socket, stat, struct, subprocess, sys, threading
import unicodedata, uuid, xml.etree.ElementTree as ET
from email.utils import formatdate
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import quote, unquote_to_bytes, urlsplit
from xml.sax.saxutils import escape
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DYLIB = os.path.join(HERE, "..", "..", "build", "webdav", "libntfsbridge.dylib")
NB_FILE, NB_DIR, NB_REPARSE = 1, 2, 3
NB_NAME_MAX = 768
CHUNK = 1 << 20
WCHUNK = 8 << 20    # PUT body is fed to nb_write in pieces of up to this size (one reusable buffer per PUT)
RCHUNK = 8 << 20    # GET reads from the engine in pieces of up to this size
SMALL_BODY_MAX = 1 << 20   # LOCK/PROPFIND/PROPPATCH/... bodies (every method but PUT), in both framing modes
AUTH_USER = "notfsbarrier"  # HTTP Basic user name; the password is the session token
MAX_CONN = 32              # concurrent connections; the 33rd is answered 503 and closed at once
FIRST_TIMEOUT = 10         # s: a NEW connection must send its first request line + headers this fast
IDLE_TIMEOUT = 120         # s: idle gap allowed between requests on a kept-alive connection (see README: measured)
BODY_TIMEOUT = float(os.environ.get("NBW_BODY_TIMEOUT", 60))   # s: longest a body read/response write may stall (per recv/send); env only for selftest
CACHE_TTL, CACHE_MAX = 5.0, 20000   # path/attr/listing cache lifetime (s) and entry bound
SIM_SEEK, SIM_BPS, SIM_SYNC = 0.008, 150e6, 0.020   # --sim-hdd model: seek s, bytes/s, per sync s
RO_WORDS = {
    0: "read/write",
    1: "read-only was requested",
    2: "the device is not writable",
    3: "the volume's dirty flag is set (in use by another session, or unsafe removal; "
       "run chkdsk on Windows, or this is an image copied from a live session)",
    4: "the NTFS journal is not clean (unsafe removal)",
    5: "the volume is hibernated or has Windows Fast Startup metadata",
}

# ---------------------------------------------------------------- ctypes ----
class Timespec(ctypes.Structure):
    _fields_ = [("tv_sec", ctypes.c_int64), ("tv_nsec", ctypes.c_long)]

class NbDevice(ctypes.Structure):
    _fields_ = [("ctx", ctypes.c_void_p), ("pread", ctypes.c_void_p), ("pwrite", ctypes.c_void_p),
                ("sync", ctypes.c_void_p), ("size_bytes", ctypes.c_uint64),
                ("sector_size", ctypes.c_uint32), ("writable", ctypes.c_bool)]

class NbInfo(ctypes.Structure):
    _fields_ = [("label", ctypes.c_char * 256), ("serial", ctypes.c_uint64),
                ("cluster_size", ctypes.c_uint32), ("total_bytes", ctypes.c_uint64),
                ("free_bytes", ctypes.c_uint64), ("ntfs_major", ctypes.c_uint8),
                ("ntfs_minor", ctypes.c_uint8), ("ro_reason", ctypes.c_int)]

class NbAttr(ctypes.Structure):
    _fields_ = [("ref", ctypes.c_uint64), ("parent", ctypes.c_uint64), ("type", ctypes.c_int),
                ("ntfs_flags", ctypes.c_uint32), ("nlink", ctypes.c_uint32),
                ("size", ctypes.c_uint64), ("alloc_size", ctypes.c_uint64),
                ("btime", Timespec), ("mtime", Timespec), ("ctime", Timespec), ("atime", Timespec)]

PREAD = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_size_t)
PWRITE = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_size_t)
SYNC = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p)
DIRCB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint64, ctypes.c_int)


class Stats:
    """Cheap counters, no file names ever: only fixed keys (HTTP method, engine function, device op).
    Each entry is [count, seconds, bytes, non-sequential count]."""

    def __init__(self):
        self.lock = threading.Lock()
        self.c = {}
        self.last = {}
        self.t0 = self.tlast = time.monotonic()

    def add(self, key, dt, b=0, seek=0):
        with self.lock:
            e = self.c.get(key)
            if e is None:
                e = self.c[key] = [0, 0.0, 0, 0]
            e[0] += 1; e[1] += dt; e[2] += b; e[3] += seek

    def snap(self):
        with self.lock:
            return {k: list(v) for k, v in self.c.items()}

    def line(self, total=False):
        """One compact line. total=False: change since the previous periodic line; True: since start."""
        now = time.monotonic(); cur = self.snap()
        base = {} if total else self.last
        span = now - (self.t0 if total else self.tlast)
        if not total:
            self.last, self.tlast = cur, now
        groups = {"req": [], "eng": [], "dev": [], "cache": []}
        for k in sorted(cur):
            c = cur[k]; b = base.get(k, [0, 0.0, 0, 0])
            n, t, by, sk = c[0] - b[0], c[1] - b[1], c[2] - b[2], c[3] - b[3]
            if not n:
                continue
            g, _, name = k.partition(".")
            x = "%s=%d/%.2fs" % (name, n, t) if g != "cache" else "%s=%d" % (name, n)
            if g == "dev":
                if name != "sync":
                    x += "/%dKiB/seek%d" % (by >> 10, sk)
            groups[g].append(x)
        return "STATS %s %.0fs req[%s] eng[%s] dev[%s] cache[%s]" % (
            "total" if total else "interval", span, " ".join(groups["req"]), " ".join(groups["eng"]),
            " ".join(groups["dev"]), " ".join(groups["cache"]))

    def activity(self):
        with self.lock:
            return sum(v[0] for k, v in self.c.items() if k.startswith("req."))


STATS = Stats()


class TimedLib:
    """Proxy over the ctypes library: every nb_* call is counted and timed (includes device time inside it)."""

    def __init__(self, L, names):
        self._L = L
        for n in names:
            setattr(self, n, self._wrap("eng." + n, getattr(L, n)))

    @staticmethod
    def _wrap(key, f):
        pc = time.perf_counter
        def call(*a):
            t = pc()
            try:
                return f(*a)
            finally:
                STATS.add(key, pc() - t)
        return call


def load_lib(path=DYLIB):
    L = ctypes.CDLL(path)
    P, u64, vp, cp, i = ctypes.POINTER, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int
    sig = {
        "nb_mount": (i, [P(NbDevice), ctypes.c_bool, P(vp), P(NbInfo)]),
        "nb_unmount": (i, [vp]), "nb_sync": (i, [vp]), "nb_flush_metadata": (i, [vp]),
        "nb_volume_get_info": (i, [vp, P(NbInfo)]),
        "nb_root": (u64, [vp]),
        "nb_getattr": (i, [vp, u64, P(NbAttr)]),
        "nb_lookup": (i, [vp, u64, cp, P(NbAttr), ctypes.c_char_p]),
        "nb_readdir": (i, [vp, u64, DIRCB, vp]),
        "nb_create": (i, [vp, u64, cp, ctypes.c_bool, P(NbAttr)]),
        "nb_remove": (i, [vp, u64, cp, u64]),
        "nb_rename": (i, [vp, u64, cp, u64, u64, cp, ctypes.c_bool]),
        "nb_read": (i, [vp, u64, u64, vp, ctypes.c_size_t, P(ctypes.c_size_t)]),
        "nb_write": (i, [vp, u64, u64, vp, ctypes.c_size_t, P(ctypes.c_size_t)]),
        "nb_truncate": (i, [vp, u64, u64]),
        "nb_has_failed": (ctypes.c_bool, [vp]),
        "nb_quiesce": (i, [vp]), "nb_is_quiescent": (i, [vp]),
    }
    for n, (r, a) in sig.items():
        f = getattr(L, n); f.restype = r; f.argtypes = a
    return TimedLib(L, sig)


# ------------------------------------------------- device fd via authopen ----
AUTHOPEN = "/usr/libexec/authopen"
DEV_RE = re.compile(r"/dev/r?disk[0-9]+s[0-9]+")
AUTH_TIMEOUT = 300  # seconds the person has to answer the macOS authorization dialog


class DeviceOpenError(Exception):
    pass


def receive_device_fd(path, flags, binary=AUTHOPEN, timeout=AUTH_TIMEOUT):
    """Run `binary -stdoutpipe -o FLAGS PATH` with stdout = one end of a socketpair and receive the
    descriptor it sends (sendmsg + SCM_RIGHTS, per authopen(1)). Returns exactly one fd or raises
    DeviceOpenError. Does NOT check that the fd is a device: callers must also run validate_device_fd."""
    parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    fds = []
    try:
        p = subprocess.Popen([binary, "-stdoutpipe", "-o", str(flags), path], stdin=subprocess.DEVNULL,
                             stdout=child, stderr=subprocess.PIPE, close_fds=True)
    except OSError as e:
        parent.close(); child.close()
        raise DeviceOpenError("cannot run %s: %s" % (binary, e))
    child.close()
    deadline = time.monotonic() + timeout
    garbled = False
    try:
        while True:  # read until the helper closes its end; it sends the fd, then exits
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([parent], [], [], left)[0]:
                p.kill(); p.wait()
                raise DeviceOpenError("timed out after %ds waiting for the macOS authorization dialog to be answered" % timeout)
            data, anc, mflags, _ = parent.recvmsg(64, socket.CMSG_SPACE(16 * 4))
            for lvl, typ, cd in anc:
                if lvl == socket.SOL_SOCKET and typ == socket.SCM_RIGHTS:
                    cd = cd[:len(cd) - len(cd) % 4]
                    fds += list(struct.unpack("%di" % (len(cd) // 4), cd))
                else:
                    garbled = True
            if mflags & (socket.MSG_CTRUNC | socket.MSG_TRUNC):
                garbled = True
            if not data and not anc:
                break  # EOF
        try:
            err = p.communicate(timeout=max(1, deadline - time.monotonic()))[1]
            rc = p.returncode
        except subprocess.TimeoutExpired:
            p.kill(); p.wait()
            raise DeviceOpenError("timed out after %ds waiting for authopen to exit" % timeout)
        if rc != 0:
            raise DeviceOpenError("authorization cancelled or denied (authopen exit status %d): %s"
                                  % (rc, err.decode("utf-8", "replace").strip() or "no message"))
        if garbled or len(fds) != 1:
            raise DeviceOpenError("invalid reply from authopen: expected exactly 1 descriptor, got %d%s"
                                  % (len(fds), " (malformed message)" if garbled else ""))
        fd, fds = fds[0], []
        return fd
    finally:
        parent.close()
        for f in fds:
            try:
                os.close(f)
            except OSError:
                pass
        if p.poll() is None:
            p.kill(); p.wait()


def validate_device_fd(fd, path):
    """fd must be a block/char device with the same st_rdev as os.stat(path). Closes fd and raises if not."""
    try:
        st = os.fstat(fd)
        if not (stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode)):
            raise DeviceOpenError("invalid descriptor: not a block or character device")
        if st.st_rdev != os.stat(path).st_rdev:
            raise DeviceOpenError("invalid descriptor: it is not the device %s" % path)
    except BaseException as e:
        os.close(fd)
        if isinstance(e, OSError):
            raise DeviceOpenError("invalid descriptor: %s" % e)
        raise
    return fd


def open_device_fd(path, rw):
    """The only way this harness opens a device: authopen as the normal user, then receive + validate."""
    if os.geteuid() == 0:
        raise DeviceOpenError("do not run as root: run as your normal user; authorization is requested by macOS")
    binary, timeout = AUTHOPEN, AUTH_TIMEOUT
    override = os.environ.get("NB_AUTHOPEN_FOR_TEST")
    if override:  # self-test hook; never usable on a real device path
        if os.path.realpath(path).startswith("/dev/"):
            raise DeviceOpenError("NB_AUTHOPEN_FOR_TEST is refused for /dev paths")
        binary = override
        timeout = float(os.environ.get("NB_AUTHOPEN_TIMEOUT_FOR_TEST", timeout))
    elif not DEV_RE.fullmatch(path):
        raise DeviceOpenError("refusing: %s is not a partition device node (/dev/rdiskNsM)" % path)
    return validate_device_fd(receive_device_fd(path, os.O_RDWR if rw else os.O_RDONLY, binary, timeout), path)


def nfc(s):
    return unicodedata.normalize("NFC", s)


class Session:
    """One mounted engine volume + its Python block-device callbacks (kept alive here).
    Every engine call goes through self.lock."""

    def __init__(self, path, want_rw=True, allow_device=False, device_rw=False, lib=None, sim_hdd=False, cache=True):
        self.L = lib or load_lib()
        self.lock = threading.RLock()
        self.closing = False
        self.act_lock = threading.Lock()
        self.inflight, self.last_act, self.status = 0, time.monotonic(), None   # see quiesce_if_idle
        self.status_file, self.quiesce_failed_at = None, None
        self.free = 0   # free bytes when last idle; published with the status
        self.cache = cache
        self.names, self.attrs, self.lists, self.nent = {}, {}, {}, 0
        is_dev = bool(allow_device)
        if is_dev:
            want_rw = want_rw and device_rw  # devices are read-only unless --rw is given too
            try:
                self.fd = open_device_fd(path, want_rw)
            except DeviceOpenError as e:
                raise SystemExit("cannot open device: %s" % e)
        else:
            st = os.stat(path)
            if not stat.S_ISREG(st.st_mode):
                raise SystemExit("refusing: %s is not a regular file (use --allow-device for a device)" % path)
            self.fd = os.open(path, os.O_RDWR if want_rw else os.O_RDONLY)
        sector = 512
        if is_dev:
            sector = struct.unpack("I", fcntl.ioctl(self.fd, 0x40046418, b"\0" * 4))[0]  # DKIOCGETBLOCKSIZE
            cnt = struct.unpack("Q", fcntl.ioctl(self.fd, 0x40086419, b"\0" * 8))[0]     # DKIOCGETBLOCKCOUNT
            size = sector * cnt
        else:
            size = st.st_size
        self.dev_writable = want_rw

        self.sim_hdd = sim_hdd
        self.pos = -1   # where the previous device I/O ended (sequential = no seek)

        def _account(op, off, n):
            """Note whether this I/O is non-sequential and, with --sim-hdd, sleep the modelled hard-disk time."""
            seek = off != self.pos
            self.pos = off + n
            if self.sim_hdd:
                time.sleep((SIM_SEEK if seek else 0) + n / SIM_BPS)
            return seek

        def _pread(ctx, buf, off, n):
            t = time.perf_counter(); seek = 0
            try:
                seek = _account("pread", off, n)
                mv = memoryview((ctypes.c_ubyte * n).from_address(buf))  # read straight into the C buffer
                done = 0
                while done < n:
                    got = os.preadv(self.fd, [mv[done:]], off + done)
                    if not got:
                        return errno.EIO
                    done += got
                return 0
            except OSError as e:
                return e.errno or errno.EIO
            except BaseException:
                return errno.EIO
            finally:
                STATS.add("dev.pread", time.perf_counter() - t, n, seek)

        def _pwrite(ctx, buf, off, n):
            t = time.perf_counter(); seek = 0
            try:
                seek = _account("pwrite", off, n)
                mv = memoryview((ctypes.c_ubyte * n).from_address(buf))  # no copy of the C buffer
                done = 0
                while done < n:
                    done += os.pwrite(self.fd, mv[done:], off + done)
                return 0
            except OSError as e:
                return e.errno or errno.EIO
            except BaseException:
                return errno.EIO
            finally:
                STATS.add("dev.pwrite", time.perf_counter() - t, n, seek)

        def _sync(ctx):
            t = time.perf_counter()
            try:
                if self.sim_hdd:
                    time.sleep(SIM_SYNC)
                try:
                    fcntl.fcntl(self.fd, 51)  # F_FULLFSYNC
                except OSError:
                    try:
                        fcntl.ioctl(self.fd, 0x20006416)  # DKIOCSYNCHRONIZE: flush the drive's write cache
                    except OSError:
                        # No way to make the drive flush its cache: writes still work as before, but
                        # the volume is then never declared safe to unplug (see quiesce_if_idle).
                        if not FLUSH_UNVERIFIED:
                            FLUSH_UNVERIFIED.append(True)
                            print("NOTE device cache flush unavailable; 'safe to unplug' disabled", flush=True)
                        os.fsync(self.fd)
                return 0
            except OSError as e:
                return e.errno or errno.EIO
            except BaseException:
                return errno.EIO
            finally:
                STATS.add("dev.sync", time.perf_counter() - t)

        self._cb = (PREAD(_pread), PWRITE(_pwrite), SYNC(_sync))  # keep alive
        self.dev = NbDevice(None, ctypes.cast(self._cb[0], ctypes.c_void_p),
                            ctypes.cast(self._cb[1], ctypes.c_void_p),
                            ctypes.cast(self._cb[2], ctypes.c_void_p), size, sector, want_rw)
        self.vol = ctypes.c_void_p()
        self.info = NbInfo()
        err = self.L.nb_mount(ctypes.byref(self.dev), want_rw, ctypes.byref(self.vol), ctypes.byref(self.info))
        if err:
            os.close(self.fd)
            raise SystemExit("nb_mount failed: errno %d (%s)" % (err, os.strerror(err)))
        self.ro_reason = self.info.ro_reason
        self.read_only = self.ro_reason != 0
        self.free = self.info.free_bytes
        self.root = self.L.nb_root(self.vol)

    # -- short-lived caches (all under self.lock). This process is the ONLY writer of the volume, so every
    # mutation made through the methods below invalidates what it could have changed; the TTL and the engine's
    # own ref validation (ESTALE) are the second line of defence. Mutating handlers never trust a cached entry
    # for their TARGET name: they use fresh=True lookups.
    #   names[dir_ref][name] -> ((ref, type) | None for "absent", expiry)   path component resolution
    #   attrs[ref]           -> (NbAttr, expiry)
    #   lists[dir_ref]       -> ([(name, ref, type)], expiry)                PROPFIND depth 1 listing
    def inv_all(self):
        self.names.clear(); self.attrs.clear(); self.lists.clear(); self.nent = 0

    def inv_dir(self, d):
        n = self.names.pop(d, None)
        if n:
            self.nent -= len(n)
        self.lists.pop(d, None); self.attrs.pop(d, None)

    def inv_ref(self, r):
        self.attrs.pop(r, None)

    def _put_name(self, d, name, v):
        if self.nent > CACHE_MAX or len(self.attrs) > CACHE_MAX:
            self.inv_all()
        m = self.names.setdefault(d, {})
        if name not in m:
            self.nent += 1
        m[name] = (v, time.monotonic() + CACHE_TTL)

    def getattr(self, ref):
        """(err, NbAttr), from the attr cache while fresh."""
        with self.lock:
            if self.cache:
                e = self.attrs.get(ref)
                if e and e[1] > time.monotonic():
                    STATS.add("cache.attr_hit", 0)
                    return 0, e[0]
            a = NbAttr()
            err = self.L.nb_getattr(self.vol, ref, ctypes.byref(a))
            if not err and self.cache:
                self.attrs[ref] = (a, time.monotonic() + CACHE_TTL)
            return err, a

    def lookup_stored(self, d, name, fresh=False):
        """Try the name as given, then NFC. Returns (err, NbAttr, stored_name or None).
        Cached (names + attrs) unless fresh=True; fresh also returns the on-disk spelling of the name."""
        with self.lock:
            if self.cache and not fresh:
                e = self.names.get(d, {}).get(name)
                if e and e[1] > time.monotonic():
                    if e[0] is None:
                        STATS.add("cache.neg_hit", 0)
                        return errno.ENOENT, NbAttr(), None
                    err, a = self.getattr(e[0][0])   # validates the ref (engine: ESTALE/ENOENT if it died)
                    if not err and a.type == e[0][1]:
                        STATS.add("cache.name_hit", 0)
                        return 0, a, None
                    self.inv_dir(d)   # stale: forget this directory's entries, resolve for real
            a = NbAttr(); stored = ctypes.create_string_buffer(NB_NAME_MAX)
            nn = nfc(name)
            err = errno.ENOENT
            for n in [name] + ([nn] if nn != name else []):
                err = self.L.nb_lookup(self.vol, d, n.encode("utf-8"), ctypes.byref(a), stored)
                if err != errno.ENOENT:
                    break
            if self.cache:
                if not err:
                    self._put_name(d, name, (a.ref, a.type))
                    self.attrs[a.ref] = (a, time.monotonic() + CACHE_TTL)
                elif err == errno.ENOENT:
                    self._put_name(d, name, None)
            return err, a, (stored.value.decode("utf-8") if not err else None)

    def lookup(self, d, name, fresh=False):
        err, a, _ = self.lookup_stored(d, name, fresh)
        return err, a

    def walk(self, parts):
        """Resolve all components. Returns (err, NbAttr). Empty parts = root."""
        with self.lock:
            err, a = self.getattr(self.root)
            for p in parts:
                if err:
                    break
                if a.type != NB_DIR:
                    return errno.ENOTDIR, a
                err, a = self.lookup(a.ref, p)
            return err, a

    def readdir(self, d, cached=False):
        """cached=True (PROPFIND): reuse a fresh listing and seed the name cache from it."""
        with self.lock:
            if cached and self.cache:
                e = self.lists.get(d)
                if e and e[1] > time.monotonic():
                    STATS.add("cache.list_hit", 0)
                    return 0, e[0]
            out = []
            def cb(ctx, name, ref, typ):
                out.append((name.decode("utf-8", "replace"), ref, typ)); return 0
            c = DIRCB(cb)
            err = self.L.nb_readdir(self.vol, d, c, None)
            if cached and self.cache and not err:
                self.lists[d] = (out, time.monotonic() + CACHE_TTL)
                for n, r, t in out:
                    self._put_name(d, n, (r, t))
            return err, out

    def create(self, d, name, is_dir):
        a = NbAttr()
        with self.lock:
            try:
                err = self.L.nb_create(self.vol, d, nfc(name).encode("utf-8"), is_dir, ctypes.byref(a))
            finally:
                self.inv_dir(d)
        return err, a

    def remove(self, d, name, ref):
        with self.lock:
            try:
                return self.L.nb_remove(self.vol, d, name.encode("utf-8"), ref)
            finally:
                self.inv_dir(d); self.inv_dir(ref)

    def rename(self, sdir, sname, sref, ddir, dname, replace):
        with self.lock:
            try:
                return self.L.nb_rename(self.vol, sdir, sname.encode(), sref, ddir, nfc(dname).encode(), replace)
            finally:
                self.inv_all()   # rare; the replaced destination's ref is unknown here

    def read(self, ref, off, n):
        buf = ctypes.create_string_buffer(n); done = ctypes.c_size_t(0)
        with self.lock:
            err = self.L.nb_read(self.vol, ref, off, buf, n, ctypes.byref(done))
        return err, buf.raw[:done.value]

    def read_into(self, ref, off, buf, n):
        """Read up to n bytes into the writable buffer `buf` (bytearray) without copying. Returns (err, done)."""
        done = ctypes.c_size_t(0)
        c = (ctypes.c_char * n).from_buffer(buf)
        with self.lock:
            err = self.L.nb_read(self.vol, ref, off, c, n, ctypes.byref(done))
        return err, done.value

    def write(self, ref, off, data):
        """Write all of data (any bytes-like; a writable buffer is passed to the engine without a copy)."""
        mv = memoryview(data).cast("B"); pos = 0
        try:
            while pos < len(mv):
                piece = mv[pos:]
                n = len(piece)
                arg = bytes(piece) if piece.readonly else (ctypes.c_char * n).from_buffer(piece)
                done = ctypes.c_size_t(0)
                with self.lock:
                    if self.closing:
                        return errno.EIO
                    try:
                        err = self.L.nb_write(self.vol, ref, off + pos, arg, n, ctypes.byref(done))
                    finally:
                        self.inv_ref(ref)
                del arg, piece
                if err:
                    return err
                if done.value == 0:
                    return errno.EIO
                pos += done.value
            return 0
        finally:
            mv.release()

    def truncate(self, ref, size):
        with self.lock:
            try:
                return self.L.nb_truncate(self.vol, ref, size)
            finally:
                self.inv_ref(ref)

    def set_status(self, st):
        """safe = nothing pending, in-use marker clear (OK to unplug); busy = writes may be pending; error = the
        last quiesce failed. Printed on every change and written atomically to --status-file if given
        (line 1: the status; line 2: free and total bytes as of the last idle moment)."""
        if st == self.status:
            return
        try:
            print("STATUS " + st, flush=True)
        except Exception:
            pass
        if self.status_file:
            try:
                tmp = self.status_file + ".tmp"
                with open(tmp, "w") as f:
                    f.write("%s\n%d %d\n" % (st, self.free, self.info.total_bytes))
                os.replace(tmp, self.status_file)
            except OSError:
                # could not publish (host disk full?): a stale "safe" must not survive. Readers treat a
                # missing file as unknown; self.status stays unset so the next call tries again.
                try:
                    os.unlink(self.status_file)
                except OSError:
                    pass
                self.status = None
                return
        self.status = st

    def touch(self, modifying):
        """A request started (+1) / ended (-1 via done()). A modifying one makes the status busy at once."""
        with self.act_lock:
            self.inflight += 1
            self.last_act = time.monotonic()
            if modifying:
                self.set_status("busy")   # under act_lock: cannot interleave with the idle thread's "safe"

    def done(self):
        with self.act_lock:
            self.inflight -= 1
            self.last_act = time.monotonic()

    def quiesce_if_idle(self, idle):
        """Called by the idle thread: no request in flight for `idle` s -> nb_quiesce under the engine lock.
        A read-only volume is always safe. Failure -> status error, retried only after new activity."""
        if self.closing:
            return
        if self.read_only:
            self.set_status("safe")
            return
        with self.lock:
            with self.act_lock:
                if self.inflight or time.monotonic() - self.last_act < idle:
                    return
                seen = self.last_act
                # Free space (in-memory in the engine, no device I/O): republish when it changed, also
                # for a volume that never becomes "safe" (no cache flush, or a lock never released).
                i = NbInfo()
                if (not self.closing and self.status and self.L.nb_volume_get_info(self.vol, ctypes.byref(i)) == 0
                        and i.free_bytes != self.free):
                    self.free = i.free_bytes
                    st, self.status = self.status, None
                    self.set_status(st)
            if self.status == "safe" or self.quiesce_failed_at == seen or self.closing or FLUSH_UNVERIFIED:
                return
            err = self.L.nb_quiesce(self.vol)
            if err:
                self.quiesce_failed_at = seen
                self.set_status("error")
            else:
                self.quiesce_failed_at = None
                with self.act_lock:
                    # a request that arrived while we were quiescing is waiting for the engine lock and
                    # may be about to write: it has already said "busy", so do not overwrite that
                    # An outstanding WebDAV lock means a client has a file open for writing: macOS sends
                    # the data only when the file is closed, so the copy is not on the drive yet.
                    # ponytail: a lock the client never releases keeps this at "busy" until Eject.
                    if (not self.inflight and self.last_act == seen and not Handler.locks
                            and self.L.nb_is_quiescent(self.vol) == 1):
                        self.set_status("safe")

    def volinfo(self):
        i = NbInfo()
        with self.lock:
            err = self.L.nb_volume_get_info(self.vol, ctypes.byref(i))
        return (i.total_bytes, i.free_bytes) if not err else (0, 0)

    def close(self):
        """Stop new engine work, sync, unmount. Returns (sync_err, unmount_err)."""
        with self.lock:
            self.closing = True
            s = self.L.nb_sync(self.vol)
            u = self.L.nb_unmount(self.vol)
            self.vol = ctypes.c_void_p()
        os.close(self.fd)
        return s, u

    def tree(self):
        """For verification: {path: sha256 hex, or None for directories}."""
        res = {}
        def rec(d, prefix):
            err, ents = self.readdir(d)
            assert err == 0, err
            for name, ref, typ in ents:
                p = prefix + "/" + name
                if typ == NB_DIR:
                    res[p] = None; rec(ref, p)
                else:
                    h = hashlib.sha256(); off = 0
                    while True:
                        e, data = self.read(ref, off, CHUNK)
                        assert e == 0, e
                        if not data:
                            break
                        h.update(data); off += len(data)
                    res[p] = h.hexdigest()
        rec(self.root, "")
        return res


# ------------------------------------------------------------------ HTTP ----
STATUS = {errno.ENOENT: 404, errno.ESTALE: 404, errno.ENOTEMPTY: 409, errno.ENOTDIR: 409,
          errno.ENOSPC: 507, errno.EDQUOT: 507, errno.EROFS: 403, errno.EACCES: 403,
          errno.EPERM: 403, errno.EINVAL: 403, errno.ENAMETOOLONG: 403, errno.EILSEQ: 403,
          errno.EISDIR: 405, errno.EEXIST: 405, errno.ENOTSUP: 403}
XML_BODY = {"LOCK", "PROPFIND", "PROPPATCH"}
# no DTDs/entities (no entity expansion, no external refs); no NUL or UTF-16 BOM either: expat sniffs UTF-16/32 by itself
# and would hide a DOCTYPE from the byte search
XML_FORBIDDEN = re.compile(rb"<!(doctype|entity)|\x00|\A\xff\xfe|\A\xfe\xff", re.I)
# characters XML 1.0 cannot carry (and lone surrogates): replaced by U+FFFD wherever a name goes into XML text
XML_BAD = re.compile("[\x00-\x08\x0b\x0c\x0e-\x1f\ud800-\udfff\ufffe\uffff]")


def xml_text(s):
    return escape(XML_BAD.sub("\ufffd", s))


def parse_xml(body):
    # encoding forced to UTF-8: a declared encoding (EBCDIC, ...) cannot hide a DOCTYPE from XML_FORBIDDEN
    return ET.fromstring(body, parser=ET.XMLParser(encoding="utf-8"))


FLUSH_UNVERIFIED = []   # non-empty once a device cache flush could not be performed
MODIFYING = {"PUT", "DELETE", "MKCOL", "MOVE", "COPY", "LOCK", "UNLOCK", "PROPPATCH"}
METHODS = ["OPTIONS", "PROPFIND", "PROPPATCH", "HEAD", "GET", "PUT", "DELETE", "MKCOL",
           "MOVE", "COPY", "LOCK", "UNLOCK", "POST"]


class Fail(Exception):
    def __init__(self, code, msg=""):
        self.code, self.msg = code, msg


def efail(err, override=None):
    return Fail((override or {}).get(err, STATUS.get(err, 500)), os.strerror(err))


def etag(a):
    """Strong validator from the ref, size and mtime (ns): changes whenever a PUT changes the file."""
    return '"%x-%x-%x"' % (a.ref, a.size, a.mtime.tv_sec * 1000000000 + a.mtime.tv_nsec)


def http_date(ts):
    return formatdate(ts, usegmt=True)


def iso_date(ts):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(ts))


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = FIRST_TIMEOUT          # socket timeout for the first request of a connection (setup())
    wbufsize = 1 << 16               # buffered wfile: headers + body leave in one send; flushed after each request
    disable_nagle_algorithm = True   # TCP_NODELAY
    S = None          # Session
    verbose = False
    locks = {}        # token -> path (fake, in-memory)
    auth = None       # --token-file: the exact Authorization header value every request must carry

    def log_message(self, fmt, *a):
        if self.verbose:
            sys.stderr.write("%s %s\n" % (self.address_string(), fmt % a))   # request line only: never the credentials

    nreq = 0
    def handle_one_request(self):
        # new connection: short first-request timeout; kept-alive connection: the longer idle gap macOS leaves
        self.connection.settimeout(IDLE_TIMEOUT if self.nreq else FIRST_TIMEOUT)
        self.nreq += 1
        super().handle_one_request()

    # -- plumbing
    def send_simple(self, code, body=b"", headers=None, ctype="text/plain; charset=utf-8"):
        self.send_response(code)
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        if not self.body_done:
            self.send_header("Connection", "close"); self.close_connection = True
        if body or code not in (204, 304):
            self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD" and body:
            self.wfile.write(body)

    def framing(self):
        """Validate request framing once, before any body byte is read. Returns the Content-Length (int) or None for
        chunked. Anything ambiguous is a 400 (request smuggling / desync): CL+TE together, repeated or non-numeric CL,
        any Transfer-Encoding other than exactly 'chunked'."""
        cl = self.headers.get_all("Content-Length") or []
        te = self.headers.get_all("Transfer-Encoding") or []
        if cl and te:
            raise Fail(400, "Content-Length together with Transfer-Encoding")
        if te:
            if len(te) != 1 or te[0].strip().lower() != "chunked":
                raise Fail(400, "unsupported Transfer-Encoding")
            return None
        if len(cl) > 1:
            raise Fail(400, "repeated Content-Length")
        if cl:
            v = cl[0].strip()
            if not re.fullmatch(r"[0-9]{1,18}", v):   # ponytail: >18 digits (~1 EB) is refused rather than parsed
                raise Fail(400, "bad Content-Length")
            return int(v)
        return 0

    def _line(self):
        """One CRLF/LF-terminated framing line (<= 1024 bytes), without the line end. Else 400 (too long / EOF)."""
        line = self.rfile.readline(1025)
        if not line.endswith(b"\n") or len(line) > 1024:
            raise Fail(400, "bad chunk framing")
        return line.rstrip(b"\r\n")

    def chunk_size(self):
        size = self._line().split(b";", 1)[0]   # chunk extensions are ignored
        if not re.fullmatch(rb"[0-9A-Fa-f]{1,16}", size):
            raise Fail(400, "bad chunk size")
        return int(size, 16)

    def chunk_end(self, size):
        """After a chunk's data: its CRLF. After the last chunk (size 0): trailer lines up to the blank line."""
        if size:
            if self.rfile.readline(3) not in (b"\r\n", b"\n"):
                raise Fail(400, "bad chunk framing")
            return
        for _ in range(64):
            if not self._line():
                return
        raise Fail(400, "too many trailer lines")

    def body_iter(self, cap=None):
        """Yield request body pieces (Content-Length or chunked). With cap: more than cap bytes -> 413."""
        left = self.cl
        total = 0
        if left is not None:
            if cap is not None and left > cap:
                raise Fail(413, "body too large")
            while left > 0:
                d = self.rfile.read(min(left, CHUNK))   # left > 0: never a negative or unbounded read
                if not d:
                    raise ConnectionError("short body")
                left -= len(d); yield d
        else:
            while True:
                size = self.chunk_size()
                if size:
                    total += size
                    if cap is not None and total > cap:
                        raise Fail(413, "body too large")
                    while size > 0:
                        d = self.rfile.read(min(size, CHUNK))
                        if not d:
                            raise ConnectionError("short chunk")
                        size -= len(d); yield d
                    self.chunk_end(1)
                else:
                    self.chunk_end(0)
                    break
        self.body_done = True

    def body_buffers(self, bufsize):
        """Yield the request body as memoryviews of ONE reusable buffer, each up to bufsize bytes (the last may be
        shorter); a piece is only valid until the next iteration. Content-Length or chunked."""
        left = self.cl
        if left is None:
            hint = self.headers.get("X-Expected-Entity-Length", "").strip()
            size = min(bufsize, int(hint)) if re.fullmatch(r"[0-9]{1,18}", hint) and int(hint) > 0 else min(bufsize, CHUNK)
        else:
            size = min(bufsize, left)
        buf = bytearray(max(size, 1)); mv = memoryview(buf); filled = 0
        if left is None:
            while True:
                n = self.chunk_size()
                if n == 0:
                    self.chunk_end(0)
                    break
                while n > 0:
                    r = self.rfile.readinto(mv[filled:filled + min(n, len(mv) - filled)])
                    if not r:
                        raise ConnectionError("short chunk")
                    filled += r; n -= r
                    if filled == len(mv):
                        yield mv[:filled]; filled = 0
                self.chunk_end(1)
        else:
            while left > 0:
                r = self.rfile.readinto(mv[filled:filled + min(left, len(mv) - filled)])
                if not r:
                    raise ConnectionError("short body")
                filled += r; left -= r
                if filled == len(mv) or not left:
                    yield mv[:filled]; filled = 0
        if filled:
            yield mv[:filled]
        self.body_done = True

    def read_small_body(self):
        data = bytearray()
        for d in self.body_iter(SMALL_BODY_MAX):
            data += d
        self.body_done = True
        return bytes(data)

    def parts(self, raw=None):
        p = urlsplit(raw or self.path).path
        try:
            comps = [unquote_to_bytes(c).decode("utf-8") for c in p.split("/") if c]
        except UnicodeDecodeError:
            raise Fail(400, "bad UTF-8 in path")
        if any(c in (".", "..") or "\0" in c for c in comps):   # a NUL would silently truncate the name in the C engine
            raise Fail(400, "bad path")
        return comps

    def authorized(self):
        got = self.headers.get_all("Authorization") or []
        return self.auth is None or (len(got) == 1 and hmac.compare_digest(got[0].encode("utf-8", "replace"), self.auth.encode()))

    def dispatch(self, name):
        self.body_done = False
        if not self.authorized():   # before anything else: no body read, no effect on the busy/idle status
            try:
                self.send_simple(401, b"", {"WWW-Authenticate": 'Basic realm="NoTFSBarrier"'})
            except OSError:
                self.close_connection = True
            return
        t0 = time.perf_counter()
        self.S.touch(name in MODIFYING and not self.S.read_only)
        try:
            self.dispatch2(name)
        finally:
            self.S.done()
            STATS.add("req." + name, time.perf_counter() - t0)

    def dispatch2(self, name):
        self.body_done = False
        try:
            self.parts()  # a bad path is refused before any body is read
            self.cl = self.framing()
            self.connection.settimeout(BODY_TIMEOUT)   # a stalled body (or a client that stops reading) times out
            if name not in ("PUT",):
                body = self.read_small_body()
                if name in XML_BODY and XML_FORBIDDEN.search(body):
                    raise Fail(400, "DOCTYPE/ENTITY not allowed")
            else:
                body = None
            if name in MODIFYING and self.S.read_only:
                raise Fail(403, "volume is read-only: " + RO_WORDS.get(self.S.ro_reason, "?"))
            if self.S.closing:
                raise Fail(503, "shutting down")
            getattr(self, "m_" + name)(body)
        except Fail as f:
            try:
                self.send_simple(f.code, (f.msg or "").encode())
            except OSError:
                self.close_connection = True
        except (ConnectionError, BrokenPipeError, TimeoutError, OSError):
            self.close_connection = True
        except Exception as e:  # never kill the thread silently
            if self.verbose:
                import traceback; traceback.print_exc()
            self.close_connection = True
            try:
                self.send_simple(500, b"internal error")
            except Exception:
                pass

    # -- methods
    def m_OPTIONS(self, body):
        self.send_simple(200, b"", {"DAV": "1, 2", "MS-Author-Via": "DAV",
                                    "Allow": ", ".join(METHODS), "Accept-Ranges": "bytes"})

    def m_POST(self, body):
        raise Fail(405)

    def m_COPY(self, body):
        raise Fail(501, "COPY not implemented")

    def stat(self, parts):
        err, a = self.S.walk(parts)
        if err:
            raise efail(err)
        return a

    def m_HEAD(self, body):
        self.m_GET(body)

    def m_GET(self, body):
        a = self.stat(self.parts())
        if a.type == NB_DIR:
            raise Fail(405, "collection")
        size = a.size; start, end, code = 0, size - 1, 200
        hdr = {"Accept-Ranges": "bytes", "Last-Modified": http_date(a.mtime.tv_sec),
               "ETag": etag(a)}
        rng = self.headers.get("Range")
        if rng:
            m = re.match(r"bytes=(\d*)-(\d*)$", rng.strip())
            if m and (m.group(1) or m.group(2)):
                if not m.group(1):
                    start = max(0, size - int(m.group(2)))
                else:
                    start = int(m.group(1))
                    if m.group(2):
                        end = min(end, int(m.group(2)))
                if start >= size or start > end:
                    raise Fail(416)
                code = 206
                hdr["Content-Range"] = "bytes %d-%d/%d" % (start, end, size)
        n = max(0, end - start + 1) if size else 0
        self.send_response(code)
        for k, v in hdr.items():
            self.send_header(k, v)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(n))
        self.end_headers()
        if self.command == "HEAD":
            return
        off = start; left = n
        buf = bytearray(min(left, RCHUNK)) if left else None
        while left:
            err, got = self.S.read_into(a.ref, off, buf, min(left, RCHUNK))
            if err or not got:
                self.close_connection = True  # cannot change status now; abort
                return
            self.wfile.write(memoryview(buf)[:got]); off += got; left -= got

    def m_PUT(self, body):
        parts = self.parts()
        if not parts:
            raise Fail(405)
        err, pa = self.S.walk(parts[:-1])
        if err:
            raise efail(err, {errno.ENOENT: 409})
        if pa.type != NB_DIR:
            raise Fail(409)
        S = self.S
        with S.lock:
            err, a, _ = S.lookup_stored(pa.ref, parts[-1], fresh=True)   # target is never taken from the cache
            if err == 0:
                if a.type == NB_DIR:
                    raise Fail(405, "is a collection")
                err = S.truncate(a.ref, 0) if a.size else 0   # an empty file needs no truncate
                created = False
            elif err == errno.ENOENT:
                err, a = S.create(pa.ref, parts[-1], False); created = True
            if err:
                raise efail(err)
        off = 0
        for data in self.body_buffers(WCHUNK):
            err = S.write(a.ref, off, data)
            if err:
                raise efail(err)  # body unread -> send_simple closes the connection
            off += len(data)
        # The upload is complete: write the file's deferred metadata (size, directory entry) now, so
        # an acknowledged PUT does not depend on a later request arriving. No device cache flush.
        with S.lock:
            err = errno.EIO if S.closing else S.L.nb_flush_metadata(S.vol)
        if err:
            raise efail(err)
        hdr = {}
        e, fa = S.getattr(a.ref)   # honest validators so the client need not PROPFIND after the PUT
        if not e:
            hdr = {"ETag": etag(fa), "Last-Modified": http_date(fa.mtime.tv_sec)}
        self.send_simple(201 if created else 204, b"", hdr)

    def m_MKCOL(self, body):
        parts = self.parts()
        if not parts:
            raise Fail(405)
        err, pa = self.S.walk(parts[:-1])
        if err:
            raise efail(err, {errno.ENOENT: 409})
        if pa.type != NB_DIR:
            raise Fail(409)
        with self.S.lock:
            err, _ = self.S.lookup(pa.ref, parts[-1], fresh=True)
            if err == 0:
                raise Fail(405, "exists")
            err, _ = self.S.create(pa.ref, parts[-1], True)
        if err:
            raise efail(err, {errno.ENOENT: 409})
        self.send_simple(201)

    def rm_tree(self, d, name, ref, typ):
        """Depth-first; returns first errno or 0."""
        if typ == NB_DIR:
            err, ents = self.S.readdir(ref)
            if err:
                return err
            for n, r, t in ents:
                err = self.rm_tree(ref, n, r, t)
                if err:
                    return err
        return self.S.remove(d, name, ref)

    def m_DELETE(self, body):
        parts = self.parts()
        if not parts:
            raise Fail(403)
        with self.S.lock:
            err, pa = self.S.walk(parts[:-1])
            if err:
                raise efail(err)
            err, a, stored = self.S.lookup_stored(pa.ref, parts[-1], fresh=True)
            if err:
                raise efail(err)
            err = self.rm_tree(pa.ref, stored, a.ref, a.type)   # `stored` = the name as on disk
        if err:
            raise efail(err)
        self.send_simple(204)

    def m_MOVE(self, body):
        dest = self.headers.get("Destination")
        if not dest:
            raise Fail(400, "no Destination")
        src, dst = self.parts(), self.parts(dest)
        if not src or not dst:
            raise Fail(403)
        replace = self.headers.get("Overwrite", "T").upper() != "F"
        with self.S.lock:
            err, spa = self.S.walk(src[:-1])
            if err:
                raise efail(err)
            err, sa, sname = self.S.lookup_stored(spa.ref, src[-1], fresh=True)
            if err:
                raise efail(err)
            err, dpa = self.S.walk(dst[:-1])
            if err:
                raise efail(err, {errno.ENOENT: 409})
            if dpa.type != NB_DIR:
                raise Fail(409)
            err, da = self.S.lookup(dpa.ref, dst[-1], fresh=True)
            existed = err == 0
            if existed and da.ref == sa.ref and src[-1] == dst[-1] and spa.ref == dpa.ref:
                raise Fail(403, "source equals destination")
            if existed and not replace:
                raise Fail(412, "destination exists")
            err = self.S.rename(spa.ref, sname, sa.ref, dpa.ref, dst[-1], replace)
        if err:
            raise efail(err, {errno.EEXIST: 412, errno.EISDIR: 409})
        self.send_simple(204 if existed else 201)

    # -- locking (fake, in memory)
    def m_LOCK(self, body):
        parts = self.parts(); created = False
        err, a = self.S.walk(parts)
        if err == errno.ENOENT and parts:
            err, pa = self.S.walk(parts[:-1])
            if err:
                raise efail(err, {errno.ENOENT: 409})
            err, _ = self.S.create(pa.ref, parts[-1], False)
            if err:
                raise efail(err)
            created = True
        elif err:
            raise efail(err)
        m = re.search(r"opaquelocktoken:[0-9a-f-]+", self.headers.get("If", ""))
        token = m.group(0) if m else "opaquelocktoken:" + str(uuid.uuid4())
        self.locks[token] = parts
        owner = ""
        if body:
            try:
                o = parse_xml(body).find("{DAV:}owner")
                owner = "<D:owner>%s</D:owner>" % "".join(
                    ET.tostring(c, encoding="unicode") for c in o) if o is not None and len(o) else (
                    "<D:owner>%s</D:owner>" % escape(o.text or "") if o is not None else "")
            except ET.ParseError:
                pass
        xml = ('<?xml version="1.0" encoding="utf-8"?><D:prop xmlns:D="DAV:"><D:lockdiscovery><D:activelock>'
               '<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope>'
               '<D:depth>0</D:depth>%s<D:timeout>Second-3600</D:timeout>'
               '<D:locktoken><D:href>%s</D:href></D:locktoken></D:activelock></D:lockdiscovery></D:prop>'
               % (owner, token))
        self.send_simple(201 if created else 200, xml.encode(),
                         {"Lock-Token": "<%s>" % token}, "application/xml; charset=utf-8")

    def m_UNLOCK(self, body):
        t = self.headers.get("Lock-Token", "").strip("<> ")
        self.locks.pop(t, None)
        self.send_simple(204)

    def m_PROPPATCH(self, body):
        # Accepts and stores nothing (207 OK per property). Keeps Finder copies working
        # (it sets Win32 timestamps/attributes after PUT); a 403 would make them fail.
        a = self.stat(self.parts())
        props = []
        try:
            root = parse_xml(body or b"<x/>")
            for act in root:
                for pr in act:
                    for p in pr:
                        ns, _, local = p.tag[1:].partition("}") if p.tag.startswith("{") else ("", "", p.tag)
                        props.append('<n:%s xmlns:n="%s"/>' % (local, escape(ns, {'"': "&quot;"})))
        except ET.ParseError:
            raise Fail(400)
        xml = ('<?xml version="1.0" encoding="utf-8"?><D:multistatus xmlns:D="DAV:"><D:response>'
               '<D:href>%s</D:href><D:propstat><D:prop>%s</D:prop><D:status>HTTP/1.1 200 OK</D:status>'
               '</D:propstat></D:response></D:multistatus>'
               % (escape(self.href(self.parts(), a.type == NB_DIR)), "".join(props)))
        self.send_simple(207, xml.encode(), None, "application/xml; charset=utf-8")

    # -- PROPFIND
    @staticmethod
    def href(parts, is_dir):
        h = "/" + "/".join(quote(p, safe="", errors="replace") for p in parts)
        return h + "/" if is_dir and not h.endswith("/") else h

    def response(self, parts, name, a, quota):
        d = a.type == NB_DIR
        mt = a.mtime.tv_sec
        bt = a.btime.tv_sec or mt
        p = ["<D:displayname>%s</D:displayname>" % xml_text(name),
             "<D:resourcetype>%s</D:resourcetype>" % ("<D:collection/>" if d else ""),
             "<D:creationdate>%s</D:creationdate>" % iso_date(bt),
             "<D:getlastmodified>%s</D:getlastmodified>" % http_date(mt)]
        if not d:
            p.append("<D:getcontentlength>%d</D:getcontentlength>" % a.size)
            p.append("<D:getcontenttype>application/octet-stream</D:getcontenttype>")
        p.append("<D:getetag>%s</D:getetag>" % etag(a))
        p.append("<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope>"
                 "<D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>")
        p.append("<D:lockdiscovery/>")
        p.append("<D:quota-available-bytes>%d</D:quota-available-bytes>"
                 "<D:quota-used-bytes>%d</D:quota-used-bytes>" % quota)
        return ("<D:response><D:href>%s</D:href><D:propstat><D:prop>%s</D:prop>"
                "<D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>"
                % (escape(self.href(parts, d)), "".join(p)))

    def m_PROPFIND(self, body):
        parts = self.parts()
        if self.verbose:
            sys.stderr.write("PROPFIND body: %r\n" % body[:600])
        depth = self.headers.get("Depth", "infinity").strip()
        out = []
        with self.S.lock:
            a = self.stat(parts)
            total, free = self.S.volinfo()
            quota = (free, total - free)
            out.append(self.response(parts, parts[-1] if parts else "", a, quota))
            if a.type == NB_DIR and depth != "0":  # infinity treated as 1
                err, ents = self.S.readdir(a.ref, cached=True)
                if err:
                    raise efail(err)
                for n, r, t in ents:
                    e, ca = self.S.getattr(r)
                    if e:
                        continue
                    out.append(self.response(parts + [n], n, ca, quota))
        xml = ('<?xml version="1.0" encoding="utf-8"?><D:multistatus xmlns:D="DAV:">%s</D:multistatus>'
               % "".join(out))
        self.send_simple(207, xml.encode(), None, "application/xml; charset=utf-8")


for _m in METHODS:
    setattr(Handler, "do_" + _m, (lambda m: lambda self: self.dispatch(m))(_m))


class Server(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 64

    def __init__(self, *a, max_conn=MAX_CONN, **kw):
        self.slots = threading.BoundedSemaphore(max_conn)
        super().__init__(*a, **kw)

    def process_request(self, request, client_address):
        # over the cap: no thread, no waiting; a one-line 503 (best effort) and close. Bounds threads and memory.
        if not self.slots.acquire(blocking=False):
            try:
                request.settimeout(1)
                request.sendall(b"HTTP/1.1 503 Busy\r\nConnection: close\r\nContent-Length: 0\r\n\r\n")
            except OSError:
                pass
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except BaseException:
            self.slots.release()
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self.slots.release()


def refuse_root(euid=None):
    """This harness never runs as root, for any target (a bug in it must not be a root bug)."""
    if (os.geteuid() if euid is None else euid) == 0:
        raise SystemExit("refusing to run as root: run as your normal user (macOS asks for device access itself)")


def read_token_file(path):
    """The session token, from a file that only this user can have written/read: a regular file (not a symlink)
    owned by the current user with mode exactly 0600. Read once; one trailing newline is stripped."""
    try:
        if stat.S_ISLNK(os.lstat(path).st_mode):
            raise ValueError("token file is a symlink")
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except OSError as e:
        raise ValueError("cannot open token file: %s" % e.strerror)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise ValueError("token file is not a regular file")
        if st.st_uid != os.geteuid():
            raise ValueError("token file is not owned by the current user")
        if stat.S_IMODE(st.st_mode) != 0o600:
            raise ValueError("token file mode must be 0600, is %04o" % stat.S_IMODE(st.st_mode))
        data = os.read(fd, 4097)
    finally:
        os.close(fd)
    tok = data.decode("ascii", "replace")
    if tok.endswith("\n"):
        tok = tok[:-1]
    if not re.fullmatch(r"[A-Za-z0-9_-]{16,256}", tok):
        raise ValueError("token must be 16-256 characters of [A-Za-z0-9_-]")
    return tok


def check_sim_hdd(path, allow_device, sim_hdd):
    """--sim-hdd is for image files only. Pure string/realpath logic: opens nothing."""
    if sim_hdd and (allow_device or os.path.realpath(path).startswith("/dev/")):
        raise ValueError("--sim-hdd is refused for device targets (benchmark simulation, image files only)")


def main():
    ap = argparse.ArgumentParser(description="TEST HARNESS: serve an NTFS image over loopback WebDAV via the engine")
    ap.add_argument("image")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--ro", action="store_true", help="request a read-only mount")
    ap.add_argument("--allow-device", action="store_true")
    ap.add_argument("--rw", action="store_true", help="with --allow-device: allow writing to the device")
    ap.add_argument("--verbose", action="store_true", help="log requests (including file names)")
    ap.add_argument("--dylib", "--lib", dest="dylib", metavar="PATH", default=DYLIB, help="engine dylib to load")
    ap.add_argument("--stats-interval", type=float, default=10.0, metavar="N",
                    help="print one STATS line (counts and times, no file names) every N s while there is activity, "
                         "and at shutdown; 0 disables (default 10)")
    ap.add_argument("--no-cache", action="store_true", help="disable the short-lived path/attr/listing cache")
    ap.add_argument("--sim-hdd", action="store_true",
                    help="BENCHMARK ONLY, image files only: sleep a modelled hard-disk time in the device callbacks "
                         "(8 ms seek, 150 MB/s, 20 ms per sync); refused with --allow-device or a /dev path")
    ap.add_argument("--token-file", metavar="PATH", help="file holding the session token (regular file, yours, mode 0600, "
                    "not a symlink): every request must carry it as the HTTP Basic password (401 and close otherwise). "
                    "Never given on the command line, so it stays out of ps")
    ap.add_argument("--idle-quiesce", type=float, default=5.0, metavar="N",
                    help="after N s with no request in flight, flush everything and clear the volume's in-use "
                         "marker (nb_quiesce) so the drive is safe to unplug; the next write sets it again. "
                         "0 disables (default 5)")
    ap.add_argument("--status-file", metavar="PATH",
                    help="write safe|busy|error here on every change (atomic); the same words are printed as "
                         "'STATUS <word>' lines")
    ap.add_argument("--stop-file", help="shut down cleanly when this file appears (polled every 0.5 s)")
    refuse_root()   # before anything else, for every target
    a = ap.parse_args()
    if a.status_file:   # a leftover "safe" from an earlier run must not be visible while this one mounts
        try:
            os.unlink(a.status_file)
        except OSError:
            pass
    try:
        check_sim_hdd(a.image, a.allow_device, a.sim_hdd)
    except ValueError as e:
        ap.error(str(e))
    if a.stats_interval < 0:
        ap.error("--stats-interval must be >= 0")
    token = None
    if a.token_file is not None:
        try:
            token = read_token_file(a.token_file)
        except ValueError as e:
            ap.error("--token-file: %s" % e)
    S = Session(a.image, want_rw=not a.ro, allow_device=a.allow_device, device_rw=a.rw,
                lib=load_lib(a.dylib), sim_hdd=a.sim_hdd, cache=not a.no_cache)
    if S.read_only:
        print("READ-ONLY: %s. All modifying requests will get 403." % RO_WORDS.get(S.ro_reason, "unknown"),
              flush=True)
    else:
        print("Mounted read/write (in-use flag set on the volume until clean unmount).", flush=True)
    if a.idle_quiesce < 0:
        ap.error("--idle-quiesce must be >= 0")
    S.status_file = a.status_file
    S.set_status("safe" if S.read_only else "busy")   # a read/write mount has set the marker
    Handler.S, Handler.verbose = S, a.verbose
    if token is not None:
        Handler.auth = "Basic " + base64.b64encode(("%s:%s" % (AUTH_USER, token)).encode()).decode()
    try:
        srv = Server(("127.0.0.1", a.port), Handler)
    except BaseException as e:  # fail closed: never serve; unmount the volume cleanly first
        s, u = S.close()
        print("FATAL: %s (nb_sync=%d nb_unmount=%d)" % (e, s, u), file=sys.stderr, flush=True)
        sys.exit(2)
    stop = lambda *_: threading.Thread(target=srv.shutdown, daemon=True).start()
    signal.signal(signal.SIGINT, stop); signal.signal(signal.SIGTERM, stop)
    if a.stop_file:
        def poll():
            while not os.path.exists(a.stop_file):
                time.sleep(0.5)
            stop()
        threading.Thread(target=poll, daemon=True).start()
    print("READY http://127.0.0.1:%d/ label=%r read_only=%s" % (a.port, S.info.label.decode("utf-8", "replace"),
                                                              S.read_only), flush=True)
    if a.idle_quiesce > 0 or S.read_only:
        def idle_loop():
            while not S.closing:
                time.sleep(min(0.5, max(a.idle_quiesce / 4, 0.05)) if a.idle_quiesce else 0.5)
                try:
                    S.quiesce_if_idle(a.idle_quiesce)
                except Exception:
                    pass   # never kill the thread; the status stays as it was
        threading.Thread(target=idle_loop, daemon=True).start()
    if a.stats_interval > 0:
        def report():
            seen = 0
            while True:
                time.sleep(a.stats_interval)
                n = STATS.activity()
                if n != seen:  # only while there is activity
                    seen = n
                    print(STATS.line(), flush=True)
        threading.Thread(target=report, daemon=True).start()
    # SIGUSR1 = print a STATS line now (used by scripts/bench-webdav.sh); never kills the server
    signal.signal(signal.SIGUSR1, lambda *_: threading.Thread(
        target=lambda: print(STATS.line(), flush=True), daemon=True).start())
    srv.serve_forever()
    srv.server_close()
    s, u = S.close()
    if a.stats_interval > 0:
        print(STATS.line(total=True), flush=True)
    print("nb_sync=%d nb_unmount=%d (%s)" % (s, u, "OK" if not (s or u) else "FAILED; in-use flag may remain set"),
          flush=True)
    sys.exit(1 if (s or u) else 0)


if __name__ == "__main__":
    main()
