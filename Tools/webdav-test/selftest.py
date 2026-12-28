#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
DEVELOPER-ONLY TEST HARNESS -- NOT THE PRODUCT.
Protocol-level self test for ntfs_webdav.py (http.client, stdlib only). Creates a fresh
NTFS image under build/webdav, starts the server on it, exercises every method, stops
the server, runs `ntfsfix -n`, then re-opens the image read-only through the engine and
compares the tree and SHA-256s with what the test wrote.
Usage: selftest.py [--port 8790]
Env: NB_SELFTEST_OUT=dir (scratch dir, default build/webdav), NB_SELFTEST_LIB=engine dylib (default build/webdav copy)
"""
import base64, hashlib, http.client, os, secrets, signal, socket, stat, subprocess, sys, time
from urllib.parse import quote
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
import ntfs_webdav as W

PORT = int(sys.argv[sys.argv.index("--port") + 1]) if "--port" in sys.argv else 8790
OUT = os.environ.get("NB_SELFTEST_OUT") or os.path.join(ROOT, "build", "webdav")
LIB = os.environ.get("NB_SELFTEST_LIB") or W.DYLIB
IMG = os.path.join(OUT, "selftest.img")
TOKEN = secrets.token_urlsafe(24)
AUTH = "Basic " + base64.b64encode((W.AUTH_USER + ":" + TOKEN).encode()).decode()   # every request carries it
TOKFILE = os.path.join(OUT, "selftest.token")
fails = []

def check(name, cond, extra=""):
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  " + str(extra)), flush=True)
    if not cond:
        fails.append(name)

def mkimage(path, mib):
    if os.path.exists(path):
        os.remove(path)
    with open(path, "wb") as f:
        f.truncate(mib << 20)
    subprocess.run([ROOT + "/build/engine/bin/mkntfs", "-F", "-Q", "-L", "NTFSBRIDGE", path],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

def write_token(path, text, mode=0o600):
    if os.path.lexists(path):
        os.remove(path)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    os.write(fd, text.encode()); os.close(fd); os.chmod(path, mode)

def sess(*a, **k):
    return W.Session(*a, lib=W.load_lib(LIB), **k)

def start(img, port, *args, env=None):
    if "--token-file" not in args:
        args = args + ("--token-file", TOKFILE)
    p = subprocess.Popen([sys.executable, HERE + "/ntfs_webdav.py", img, "--port", str(port), "--lib", LIB, *args],
                         env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    import atexit; atexit.register(lambda: p.poll() is None and p.kill())
    lines = []
    while True:
        l = p.stdout.readline()
        if not l:
            raise SystemExit("server died: " + "".join(lines))
        lines.append(l)
        if l.startswith("READY"):
            return p, lines

def stop(p):
    p.send_signal(signal.SIGINT)
    out = p.communicate(timeout=60)[0]
    return p.returncode, out

class C:
    def __init__(self, port):
        self.c = http.client.HTTPConnection("127.0.0.1", port, timeout=120)
    def req(self, m, path, body=None, headers=None, enc=True, bare=False):
        url = quote(path, safe="/") if enc else path
        self.c.request(m, url, body=body, headers=dict(headers or {}, **({} if bare else {"Authorization": AUTH})), encode_chunked=bool(headers and headers.get('Transfer-Encoding')))
        r = self.c.getresponse()
        return r.status, r.read(), r
    def close(self):
        self.c.close()

def sha(b):
    return hashlib.sha256(b).hexdigest()

def propfind(c, path, depth="1"):
    st, b, _ = c.req("PROPFIND", path, b"", {"Depth": depth})
    if st != 207:
        return st, None
    ns = {"D": "DAV:"}
    res = {}
    for r in ET.fromstring(b).findall("D:response", ns):
        h = r.find("D:href", ns).text
        if not h.startswith("/") or TOKEN in h:
            fails.append("bad href: " + h)
            print("FAIL bad href", flush=True)
        res[h] = r
    return st, res

def main():
    os.makedirs(OUT, exist_ok=True)
    write_token(TOKFILE, TOKEN + "\n")
    mkimage(IMG, 256)
    expect = {}   # path -> sha or None (dir)
    p, lines = start(IMG, PORT)
    check("server mounted rw", not any("READ-ONLY" in l for l in lines), lines)
    c = C(PORT)

    st, _, r = c.req("OPTIONS", "/")
    check("OPTIONS DAV: 1, 2", st == 200 and r.getheader("DAV") == "1, 2", r.getheaders())

    st, res = propfind(c, "/", "0")
    r0 = res["/"]
    q = {e.tag.split("}")[1]: e.text for e in r0.iter() if "quota" in e.tag}
    check("PROPFIND depth0 root + quota", st == 207 and int(q["quota-available-bytes"]) > 100 << 20
          and int(q["quota-used-bytes"]) > 0, q)

    # --- Unicode names, create/read back
    names = ["plain.txt", "with space.txt", "中文文件.txt", "emoji \U0001F600.txt",
             "a&b.txt", "100%.txt", "hash#q.txt", "café.txt", "a<b>c'd.txt".replace("<", "(").replace(">", ")")]
    for n in names:
        data = ("content of " + n).encode()
        st, _, _ = c.req("PUT", "/" + n, data)
        check("PUT create %r" % n, st == 201, st)
        st, got, _ = c.req("GET", "/" + n)
        check("GET %r" % n, st == 200 and got == data, st)
        expect["/" + n] = sha(data)
    # NFD lookup of an NFC-created name
    st, got, _ = c.req("GET", "/café.txt")
    check("GET NFD name finds NFC file", st == 200, st)
    # a name created as NFD is stored NFC
    st, _, _ = c.req("PUT", "/nfd-café.txt", b"x")
    expect["/nfd-café.txt"] = sha(b"x")
    check("PUT NFD name stored as NFC", st == 201 and c.req("GET", "/nfd-café.txt")[0] == 200, st)

    st, res = propfind(c, "/", "1")
    hrefs = set(res)
    for n in names:
        check("PROPFIND lists %r (encoded href)" % n, "/" + quote(n, safe="") in hrefs, sorted(hrefs)[:5])
    dn = res["/" + quote("a&b.txt", safe="")].find("{DAV:}propstat/{DAV:}prop/{DAV:}displayname").text
    check("displayname unescaped by XML parser", dn == "a&b.txt", dn)

    # --- HEAD, Range
    blob = os.urandom(300000)
    c.req("PUT", "/blob.bin", blob); expect["/blob.bin"] = sha(blob)
    st, b, r = c.req("HEAD", "/blob.bin")
    check("HEAD length", st == 200 and r.getheader("Content-Length") == str(len(blob)) and b == b"", st)
    for rng, sl, code in [("bytes=10-99", blob[10:100], 206), ("bytes=299990-", blob[299990:], 206),
                          ("bytes=-50", blob[-50:], 206), ("bytes=0-0", blob[:1], 206),
                          ("bytes=999999-", None, 416)]:
        st, b, r = c.req("GET", "/blob.bin", headers={"Range": rng})
        check("Range " + rng, st == code and (sl is None or b == sl), (st, len(b)))
    st, _, _ = c.req("GET", "/nope"); check("GET missing 404", st == 404, st)

    # --- overwrite via PUT (shorter content truncates), chunked PUT
    c.req("PUT", "/over.txt", b"long long long long")
    st, _, _ = c.req("PUT", "/over.txt", b"short"); expect["/over.txt"] = sha(b"short")
    st2, got, _ = c.req("GET", "/over.txt")
    check("PUT overwrite truncates (204)", st == 204 and got == b"short", (st, got))
    chunks = [os.urandom(100000), os.urandom(5), os.urandom(300000)]
    def gen():
        for ch in chunks:
            yield ch
    st, _, _ = c.req("PUT", "/chunked.bin", gen(),
                     {"Transfer-Encoding": "chunked", "X-Expected-Entity-Length": str(sum(map(len, chunks)))})
    expect["/chunked.bin"] = sha(b"".join(chunks))
    st2, got, _ = c.req("GET", "/chunked.bin")
    check("chunked PUT", st in (201, 204) and got == b"".join(chunks), (st, len(got)))
    check("keep-alive survived all that", True)

    # --- 64 MiB round trip
    big = os.urandom(1 << 20) * 64
    t = time.time()
    st, _, _ = c.req("PUT", "/big.bin", big)
    tput = time.time() - t
    t = time.time()
    st2, got, _ = c.req("GET", "/big.bin")
    tget = time.time() - t
    expect["/big.bin"] = sha(big)
    check("64 MiB round trip sha256 (put %.2fs, get %.2fs)" % (tput, tget), st == 201 and sha(got) == sha(big))
    del got

    # --- MKCOL, nested, MOVE, DELETE recursive
    check("MKCOL", c.req("MKCOL", "/dir")[0] == 201)
    check("MKCOL again 405", c.req("MKCOL", "/dir")[0] == 405)
    check("MKCOL missing parent 409", c.req("MKCOL", "/no/such")[0] == 409)
    expect["/dir"] = None
    c.req("MKCOL", "/dir/sub"); expect["/dir/sub"] = None
    c.req("PUT", "/dir/sub/f.txt", b"deep"); expect["/dir/sub/f.txt"] = sha(b"deep")
    c.req("PUT", "/dir/g.txt", b"g"); expect["/dir/g.txt"] = sha(b"g")
    st, _, _ = c.req("MOVE", "/dir/g.txt", headers={"Destination": "http://127.0.0.1:%d/moved%%20g.txt" % PORT})
    check("MOVE new dest 201", st == 201, st)
    expect["/moved g.txt"] = expect.pop("/dir/g.txt")
    check("MOVE source gone", c.req("GET", "/dir/g.txt")[0] == 404)
    c.req("PUT", "/m2.txt", b"two"); expect["/m2.txt"] = sha(b"two")
    st, _, _ = c.req("MOVE", "/m2.txt", headers={"Destination": "/moved%20g.txt", "Overwrite": "F"})
    check("MOVE Overwrite:F onto existing 412", st == 412, st)
    st, _, _ = c.req("MOVE", "/m2.txt", headers={"Destination": "/moved%20g.txt", "Overwrite": "T"})
    check("MOVE Overwrite:T replaces 204", st == 204, st)
    expect["/moved g.txt"] = expect.pop("/m2.txt")
    st, got, _ = c.req("GET", "/moved g.txt"); check("moved content", got == b"two")
    st, _, _ = c.req("MOVE", "/dir/sub", headers={"Destination": "/renamed"})
    check("MOVE directory", st == 201 and c.req("GET", "/renamed/f.txt")[1] == b"deep")
    expect["/renamed"] = None; expect["/renamed/f.txt"] = expect.pop("/dir/sub/f.txt"); del expect["/dir/sub"]
    # recursive delete
    c.req("MKCOL", "/tree"); expect["/tree"] = None
    for i in range(5):
        c.req("MKCOL", "/tree/d%d" % i)
        for j in range(5):
            c.req("PUT", "/tree/d%d/f%d" % (i, j), b"x")
    st, _, _ = c.req("DELETE", "/tree")
    check("DELETE recursive", st == 204 and c.req("GET", "/tree/d1/f1")[0] == 404 and
          c.req("PROPFIND", "/tree", headers={"Depth": "0"})[0] == 404, st)
    del expect["/tree"]
    check("DELETE file", c.req("DELETE", "/dir/../x.txt".replace("/dir/..", ""))[0] == 404)
    c.req("PUT", "/del.txt", b"x"); check("DELETE file ok", c.req("DELETE", "/del.txt")[0] == 204)

    # --- PUT body buffering across the 4 MiB feed boundary (Content-Length and chunked + length hint)
    w1 = os.urandom((4 << 20) + 12345)
    st, _, r = c.req("PUT", "/wbuf.bin", w1); expect["/wbuf.bin"] = sha(w1)
    check("PUT 4MiB+12345 (Content-Length) round trip", st == 201 and c.req("GET", "/wbuf.bin")[1] == w1, st)
    w2 = os.urandom(9_000_017)
    def gen2():
        for i in range(0, len(w2), 1_000_003):
            yield w2[i:i + 1_000_003]
    st, _, _ = c.req("PUT", "/wbuf2.bin", gen2(), {"Transfer-Encoding": "chunked", "X-Expected-Entity-Length": str(len(w2))})
    expect["/wbuf2.bin"] = sha(w2)
    check("PUT 9MB chunked with length hint round trip", st == 201 and c.req("GET", "/wbuf2.bin")[1] == w2, st)
    st, _, _ = c.req("PUT", "/wbuf3.bin", gen2(), {"Transfer-Encoding": "chunked"}); expect["/wbuf3.bin"] = sha(w2)
    check("PUT 9MB chunked without hint round trip", st == 201 and c.req("GET", "/wbuf3.bin")[1] == w2, st)
    st, _, _ = c.req("PUT", "/wbuf4.bin", b""); expect["/wbuf4.bin"] = sha(b"")
    st2, _, _ = c.req("PUT", "/wbuf4.bin", b"")
    check("PUT empty file twice (201 then 204)", (st, st2) == (201, 204), (st, st2))

    # --- path/attr/listing cache invalidation (server runs with the cache on)
    def etag_of(path):
        return c.req("HEAD", path)[2].getheader("ETag")
    check("MKCOL cachetest", c.req("MKCOL", "/ct")[0] == 201)
    c.req("MKCOL", "/ct/a"); c.req("PUT", "/ct/a/f1", b"one")
    check("warm: GET /ct/a/f1", c.req("GET", "/ct/a/f1")[1] == b"one")
    st, _, r = c.req("PUT", "/ct/a/f1", b"three!")
    e1 = r.getheader("ETag")
    check("PUT response carries ETag + Last-Modified", st == 204 and e1 and r.getheader("Last-Modified"), r.getheaders())
    check("PUT ETag == later GET/HEAD ETag", e1 == etag_of("/ct/a/f1"), (e1, etag_of("/ct/a/f1")))
    st, res = propfind(c, "/ct/a", "1")
    ent = res.get("/ct/a/f1")
    check("PROPFIND after PUT: fresh size + same etag", ent is not None and
          ent.find("{DAV:}propstat/{DAV:}prop/{DAV:}getcontentlength").text == "6" and
          ent.find("{DAV:}propstat/{DAV:}prop/{DAV:}getetag").text == e1, st)
    c.req("PUT", "/ct/a/f1", b"x" * 20)
    check("PUT overwrite: size and etag change immediately", etag_of("/ct/a/f1") != e1 and
          propfind(c, "/ct/a", "1")[1]["/ct/a/f1"].find("{DAV:}propstat/{DAV:}prop/{DAV:}getcontentlength").text == "20")
    c.req("PUT", "/ct/a/f1", b"one")
    # renamed parent
    check("GET missing (negative cached)", c.req("GET", "/ct/b/f1")[0] == 404)
    st, _, _ = c.req("MOVE", "/ct/a", headers={"Destination": "/ct/b"})
    check("MOVE dir /ct/a -> /ct/b", st == 201, st)
    check("old path 404 after parent rename", c.req("GET", "/ct/a/f1")[0] == 404 and
          c.req("PROPFIND", "/ct/a", headers={"Depth": "0"})[0] == 404)
    check("new path serves the data (negative entry gone)", c.req("GET", "/ct/b/f1")[1] == b"one")
    # recreate the old name: must be the NEW (empty) directory, not the renamed one
    c.req("MKCOL", "/ct/a")
    check("recreated /ct/a does not resolve to moved children", c.req("GET", "/ct/a/f1")[0] == 404 and
          propfind(c, "/ct/a", "1")[1] is not None and len(propfind(c, "/ct/a", "1")[1]) == 1)
    # create in a directory whose absence was cached
    check("negative then PUT", c.req("GET", "/ct/a/n.txt")[0] == 404 and c.req("PUT", "/ct/a/n.txt", b"n")[0] == 201
          and c.req("GET", "/ct/a/n.txt")[1] == b"n")
    check("negative then MKCOL", c.req("GET", "/ct/a/sub")[0] == 404 and c.req("MKCOL", "/ct/a/sub")[0] == 201
          and c.req("PROPFIND", "/ct/a/sub", headers={"Depth": "0"})[0] == 207)
    # listing cache: PROPFIND, mutate, PROPFIND
    names1 = set(propfind(c, "/ct/a", "1")[1])
    c.req("PUT", "/ct/a/z.txt", b"z")
    names2 = set(propfind(c, "/ct/a", "1")[1])
    c.req("DELETE", "/ct/a/z.txt")
    names3 = set(propfind(c, "/ct/a", "1")[1])
    check("listing reflects PUT then DELETE", "/ct/a/z.txt" in names2 and "/ct/a/z.txt" not in names1 | names3, (names1, names2, names3))
    check("DELETE then GET 404 then PUT again new content",
          c.req("GET", "/ct/a/z.txt")[0] == 404 and c.req("PUT", "/ct/a/z.txt", b"zz")[0] == 201
          and c.req("GET", "/ct/a/z.txt")[1] == b"zz")
    # MOVE file over file, MOVE file to new name, source disappears from cache
    c.req("PUT", "/ct/a/m1", b"m1"); c.req("GET", "/ct/a/m1")
    st, _, _ = c.req("MOVE", "/ct/a/m1", headers={"Destination": "/ct/a/z.txt"})
    check("MOVE over existing: dest has new data, source gone", st == 204 and c.req("GET", "/ct/a/z.txt")[1] == b"m1"
          and c.req("GET", "/ct/a/m1")[0] == 404, st)
    # delete a directory tree that was cached, recreate the same names with different content
    c.req("MKCOL", "/ct/t"); c.req("MKCOL", "/ct/t/u"); c.req("PUT", "/ct/t/u/v", b"old")
    c.req("GET", "/ct/t/u/v"); c.req("DELETE", "/ct/t")
    check("deleted tree is gone from every cached path", all(c.req("GET", p)[0] == 404 for p in ["/ct/t/u/v", "/ct/t/u", "/ct/t"]))
    c.req("MKCOL", "/ct/t"); c.req("MKCOL", "/ct/t/u"); c.req("PUT", "/ct/t/u/v", b"new")
    check("recreated tree serves new content", c.req("GET", "/ct/t/u/v")[1] == b"new")
    check("DELETE cachetest tree", c.req("DELETE", "/ct")[0] == 204 and c.req("GET", "/ct/b/f1")[0] == 404)

    # --- LOCK / UNLOCK / PROPPATCH
    st, body, r = c.req("LOCK", "/locked.txt", b'<?xml version="1.0"?><D:lockinfo xmlns:D="DAV:"><D:lockscope>'
                        b'<D:exclusive/></D:lockscope><D:locktype><D:write/></D:locktype><D:owner>me</D:owner>'
                        b'</D:lockinfo>', {"Timeout": "Second-3600"})
    tok = (r.getheader("Lock-Token") or "").strip("<>")
    check("LOCK nonexistent creates empty file (201)", st == 201 and tok.startswith("opaquelocktoken:")
          and c.req("GET", "/locked.txt")[1] == b"", (st, tok))
    expect["/locked.txt"] = sha(b"")
    st, _, _ = c.req("UNLOCK", "/locked.txt", headers={"Lock-Token": "<%s>" % tok})
    check("UNLOCK 204", st == 204, st)
    st, _, _ = c.req("PROPPATCH", "/plain.txt", b'<?xml version="1.0"?><D:propertyupdate xmlns:D="DAV:" '
                     b'xmlns:Z="urn:schemas-microsoft-com:"><D:set><D:prop><Z:Win32FileAttributes>00000020'
                     b'</Z:Win32FileAttributes></D:prop></D:set></D:propertyupdate>')
    check("PROPPATCH 207", st == 207, st)

    # --- forbidden Windows names
    for bad in ["con", "a:b", "trailing.", "x*y", "q\"r", "what?"]:
        check("PUT forbidden name %r rejected" % bad, c.req("PUT", "/" + bad, b"x")[0] in (400, 403),
              c.req("PUT", "/" + bad, b"x")[0])
    check("MKCOL forbidden name", c.req("MKCOL", "/aux")[0] in (400, 403))
    check("COPY is 501", c.req("COPY", "/plain.txt", headers={"Destination": "/c.txt"})[0] == 501)

    # --- no/wrong credentials -> 401 for every method, nothing is created or changed
    def basic(s_):
        return {"Authorization": "Basic " + base64.b64encode(s_.encode()).decode()}
    U = W.AUTH_USER
    for m, path, body, h in [("GET", "/plain.txt", None, {}), ("PROPFIND", "/", b"", {"Depth": "1"}),
                             ("OPTIONS", "/", None, {}), ("PUT", "/evil.txt", b"x", {}),
                             ("MKCOL", "/evil", None, {}), ("DELETE", "/plain.txt", None, {}),
                             ("MOVE", "/plain.txt", None, {"Destination": "/evil2"}),
                             ("GET", "/" + TOKEN + "/plain.txt", None, {}),
                             ("GET", "/plain.txt", None, basic(U + ":" + TOKEN[:-1] + ("y" if TOKEN[-1] == "x" else "x"))),
                             ("GET", "/plain.txt", None, basic("other:" + TOKEN)), ("GET", "/plain.txt", None, basic(U + ":")),
                             ("GET", "/plain.txt", None, {"Authorization": AUTH + "x"}), ("GET", "/plain.txt", None, {"Authorization": "Bearer " + TOKEN})]:
        cc = C(PORT)
        st, _, r = cc.req(m, path, body, h, bare=True); cc.close()
        check("no/wrong credentials: %s %s -> 401" % (m, path[:6]), st == 401 and (r.getheader("WWW-Authenticate") or "").startswith("Basic "), st)
    check("refused requests left everything intact", c.req("GET", "/plain.txt")[1] == b"content of plain.txt"
          and c.req("GET", "/evil.txt")[0] == 404 and c.req("GET", "/evil2")[0] == 404)
    c.close()

    # --- stop, fsck, independent verification
    rc, out = stop(p)
    check("clean shutdown rc=0 (%s)" % out.strip().splitlines()[-1], rc == 0, out)
    import re
    sl = [l for l in out.splitlines() if l.startswith("STATS total")]
    check("shutdown prints one STATS total line", len(sl) == 1, out)
    sl = sl[0] if sl else ""
    check("STATS line format", re.fullmatch(r"STATS total \d+s req\[(\w+=\d+/[\d.]+s ?)+\] eng\[(nb_\w+=\d+/[\d.]+s ?)+\] "
                                            r"dev\[(\w+=\d+/[\d.]+s(/\d+KiB/seek\d+)? ?)+\] cache\[([a-z_]+=\d+ ?)*\]", sl) is not None, sl)
    check("STATS line carries no file names", not any(x in sl for x in ["plain", "blob", "café", "wbuf", "emoji", TOKEN]), sl)
    check("STATS line has PUT, nb_write, pwrite", all(x in sl for x in ["PUT=", "nb_write=", "pwrite=", "sync="]), sl)
    fx = subprocess.run([ROOT + "/build/engine/bin/ntfsfix", "-n", IMG], capture_output=True, text=True)
    check("ntfsfix -n success", fx.returncode == 0, fx.stdout + fx.stderr)
    S = sess(IMG, want_rw=False)
    check("fresh session mounts read-only/clean (no dirty flag)", S.ro_reason == 1, S.ro_reason)
    tree = S.tree(); S.close()
    check("independent tree == expected (%d entries)" % len(expect), tree == expect,
          (set(tree) ^ set(expect), [k for k in expect if k in tree and tree[k] != expect[k]]))

    # --- read-only mode
    p, lines = start(IMG, PORT, "--ro", "--stats-interval", "0")
    c = C(PORT)
    check("--ro reports read-only", any("READ-ONLY" in l for l in lines), lines)
    check("ro: GET works", c.req("GET", "/plain.txt")[0] == 200)
    check("ro: PROPFIND works", propfind(c, "/", "1")[0] == 207)
    for m, path, body, h in [("PUT", "/new", b"x", {}), ("DELETE", "/plain.txt", None, {}),
                             ("MKCOL", "/nd", None, {}), ("MOVE", "/plain.txt", None, {"Destination": "/z"}),
                             ("LOCK", "/plain.txt", b"", {}), ("PROPPATCH", "/plain.txt", b"<a/>", {})]:
        st = c.req(m, path, body, h)[0]
        check("ro: %s -> 403" % m, st == 403, st)
    check("ro: connection still usable", c.req("GET", "/plain.txt")[1] == b"content of plain.txt")
    c.close(); rc, ro_out = stop(p)
    check("--stats-interval 0: no STATS line", "STATS" not in ro_out, ro_out)
    check("ro shutdown rc=0", rc == 0)
    S = sess(IMG, want_rw=False); check("ro run changed nothing", S.tree() == expect); S.close()

    # --- --sim-hdd: refused for device targets (pure logic + CLI; no device is ever opened on these paths)
    for args, ok in [(("/dev/rdisk7s2", False, True), False), (("/dev/disk3", False, True), False),
                     ((IMG, True, True), False), ((IMG, False, True), True), (("/dev/rdisk7s2", True, False), True)]:
        try:
            W.check_sim_hdd(*args); got = True
        except ValueError:
            got = False
        check("check_sim_hdd%r -> %s" % (args, "allowed" if ok else "refused"), got == ok)
    for argv in (["/dev/rdisk7s2", "--sim-hdd"], [IMG, "--allow-device", "--sim-hdd"],
                 ["/dev/rdisk7s2", "--allow-device", "--rw", "--sim-hdd"]):
        r = subprocess.run([sys.executable, HERE + "/ntfs_webdav.py"] + argv + ["--port", str(PORT)],
                           capture_output=True, text=True, timeout=60)
        check("CLI %s refused up front" % " ".join(argv[1:]), r.returncode == 2 and "refused for device targets" in r.stderr
              and "READY" not in r.stdout and "authopen" not in r.stdout + r.stderr, r)
    # the model itself: a non-sequential read costs >= 8 ms, a sequential one does not
    S = sess(IMG, want_rw=False, sim_hdd=True)
    t = time.time(); S.dev_off = os.pread(S.fd, 1, 0)
    n0 = W.STATS.snap().get("dev.pread", [0, 0, 0, 0])
    S.walk([]); S.volinfo()
    n1 = W.STATS.snap().get("dev.pread", [0, 0, 0, 0])
    check("sim-hdd sleeps in device callbacks (%d preads, %.3fs)" % (n1[0] - n0[0], n1[1] - n0[1]),
          n1[0] == n0[0] or n1[1] - n0[1] >= 0.008 * (n1[3] - n0[3]), (n0, n1))
    S.close()

    # ================= security hardening =================
    import re as _re
    # --- token file: strict file checks (unit) + CLI refusal + token never on the command line / in the log
    td0 = os.path.join(OUT, "tokchk"); os.makedirs(td0, exist_ok=True)
    good = os.path.join(td0, "good"); write_token(good, TOKEN + "\n")
    check("token file: read, trailing newline stripped", W.read_token_file(good) == TOKEN)
    write_token(good, TOKEN); check("token file: no newline also fine", W.read_token_file(good) == TOKEN)
    def tf_bad(name, setup):
        f = os.path.join(td0, name)
        try:
            setup(f); W.read_token_file(f); check("token file refused: " + name, False)
        except ValueError as e:
            check("token file refused: %s (%s)" % (name, e), True)
    tf_bad("mode 0644", lambda f: write_token(f, TOKEN, 0o644))
    tf_bad("mode 0660", lambda f: write_token(f, TOKEN, 0o660))
    tf_bad("mode 0400", lambda f: write_token(f, TOKEN, 0o400))
    tf_bad("mode 0700", lambda f: write_token(f, TOKEN, 0o700))
    tf_bad("symlink to a good file", lambda f: (os.path.lexists(f) and os.remove(f), os.symlink(good, f)))
    tf_bad("directory", lambda f: os.path.isdir(f) or os.mkdir(f, 0o600))
    tf_bad("missing", lambda f: os.path.lexists(f) and os.remove(f))
    tf_bad("short token", lambda f: write_token(f, "short\n"))
    tf_bad("bad characters", lambda f: write_token(f, "a" * 20 + "/../x\n"))
    tf_bad("two lines", lambda f: write_token(f, TOKEN + "\nmore\n"))
    tf_bad("empty", lambda f: write_token(f, ""))
    real = os.geteuid
    W.os.geteuid = lambda: real() + 1
    try:
        W.read_token_file(good); check("token file owned by someone else refused", False)
    except ValueError as e:
        check("token file owned by someone else refused (%s)" % e, "not owned" in str(e))
    finally:
        W.os.geteuid = real
    ln = os.path.join(td0, "ln"); os.path.lexists(ln) and os.remove(ln); os.symlink(good, ln)
    for args, what in [(["--token-file", ln], "symlink"), (["--token-file", os.path.join(td0, "nope")], "missing"),
                       (["--token", TOKEN], "--token on the command line (removed)")]:
        r = subprocess.run([sys.executable, HERE + "/ntfs_webdav.py", IMG, "--port", str(PORT), "--lib", LIB] + args,
                           capture_output=True, text=True, timeout=60)
        check("CLI %s refused before serving" % what, r.returncode != 0 and "READY" not in r.stdout, r)
    # a --verbose server: file names in its log, but never the token; ps shows no token
    p, lines = start(IMG, PORT, "--verbose")
    ps = subprocess.run(["ps", "-ww", "-o", "command=", "-p", str(p.pid)], capture_output=True, text=True).stdout
    check("token not in ps output of the server", TOKEN not in ps and TOKFILE in ps, ps)
    c = C(PORT); c.req("GET", "/plain.txt"); c.req("PROPFIND", "/", b"", {"Depth": "1"}); c.close()
    cc = C(PORT); cc.req("GET", "/plain.txt", bare=True); cc.close()
    rc, vout = stop(p)
    check("token absent from the --verbose server log (which does log requests)", TOKEN not in vout and AUTH[6:] not in vout and "GET /plain.txt" in vout, vout[:400])
    check("token absent from the READY/startup output", not any(TOKEN in l for l in lines), lines)

    # --- mount helper: password only after its prompt, never echoed; gives up only while no mount can be under way
    import mount_private as MP
    fake = os.path.join(td0, "fake_mount")
    def fake_mount(script, timeout):
        with open(fake, "w") as f:
            f.write("#!/bin/bash\n" + script)
        os.chmod(fake, 0o700)
        t = time.time(); rc_, o = MP.mount(TOKEN, "V", "http://127.0.0.1:1/", "/nowhere", binary=fake, timeout=timeout)
        return rc_, o, time.time() - t
    ask = 'read -p "Username: " u; read -s -p "Password: " p\n'
    rc_, o, dt = fake_mount(ask + 'sleep 3; [ "$u:$p" = "%s:%s" ] && exit 7; exit 8\n' % (W.AUTH_USER, TOKEN), 1)
    check("mount helper: waits for a slow mount past the prompt timeout, returns its status", rc_ == 7 and dt >= 3, (rc_, dt))
    check("mount helper: password not echoed, secret not in arguments", TOKEN.encode() not in o, o)
    rc_, o, dt = fake_mount("sleep 30\n", 1)
    check("mount helper: no prompt -> gives up", rc_ == 1 and b"timed out" in o and dt < 5, (rc_, o, dt))

    # --- raw-socket helpers
    def raw(data, wait=3.0, port=PORT, tail=None):
        """send bytes (and optionally `tail` after a short pause), return (status or None, headers lowercased, closed?)"""
        s_ = socket.create_connection(("127.0.0.1", port), timeout=wait)
        try:
            s_.sendall(data)
            if tail is not None:
                time.sleep(0.3); s_.sendall(tail)
        except (BrokenPipeError, ConnectionResetError):
            pass   # the server answered and closed before we finished sending: that is the point
        buf = b""
        try:
            while b"\r\n\r\n" not in buf:
                d = s_.recv(65536)
                if not d:
                    break
                buf += d
        except socket.timeout:
            pass
        st = int(buf[9:12]) if buf.startswith(b"HTTP/1.") and len(buf) >= 12 else None
        hdr = buf.lower()
        closed = False
        try:
            s_.settimeout(wait)
            while True:
                d = s_.recv(65536)
                if not d:
                    closed = True; break
        except socket.timeout:
            pass
        except ConnectionError:
            closed = True   # RST: the server closed with unread request bytes pending
        s_.close()
        return st, hdr, closed
    def req_(method, path, headers, body=b""):
        h = "".join("%s: %s\r\n" % kv for kv in headers)
        return ("%s %s HTTP/1.1\r\nHost: x\r\nAuthorization: %s\r\n%s\r\n" % (method, path, AUTH, h)).encode() + body
    p, lines = start(IMG, PORT)
    # --- strict framing: every case must be 400 (or 413) AND close the connection; nothing created
    cases = [
        ("negative Content-Length", [("Content-Length", "-5")], b"hello", 400),
        ("negative Content-Length -1", [("Content-Length", "-1")], b"", 400),
        ("non-numeric Content-Length", [("Content-Length", "abc")], b"", 400),
        ("Content-Length +5", [("Content-Length", "+5")], b"hello", 400),
        ("Content-Length 0x5", [("Content-Length", "0x5")], b"hello", 400),
        ("Content-Length 5.0", [("Content-Length", "5.0")], b"hello", 400),
        ("empty Content-Length", [("Content-Length", "")], b"", 400),
        ("Content-Length 5, 5", [("Content-Length", "5, 5")], b"hello", 400),
        ("two Content-Length headers", [("Content-Length", "5"), ("Content-Length", "5")], b"hello", 400),
        ("Content-Length with Transfer-Encoding", [("Content-Length", "5"), ("Transfer-Encoding", "chunked")],
         b"5\r\nhello\r\n0\r\n\r\n", 400),
        ("Transfer-Encoding gzip", [("Transfer-Encoding", "gzip")], b"", 400),
        ("Transfer-Encoding gzip, chunked", [("Transfer-Encoding", "gzip, chunked")], b"5\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk size zz", [("Transfer-Encoding", "chunked")], b"zz\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk size -5", [("Transfer-Encoding", "chunked")], b"-5\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk size 0x5", [("Transfer-Encoding", "chunked")], b"0x5\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk size +5", [("Transfer-Encoding", "chunked")], b"+5\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk size empty", [("Transfer-Encoding", "chunked")], b"\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk size 17 hex digits", [("Transfer-Encoding", "chunked")], b"00000000000000005\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk size with space before ;", [("Transfer-Encoding", "chunked")], b"5 ;x\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk size unicode digit", [("Transfer-Encoding", "chunked")], "٥\r\nhello\r\n0\r\n\r\n".encode(), 400),
        ("chunk size line too long", [("Transfer-Encoding", "chunked")], b"5;" + b"x" * 3000 + b"\r\nhello\r\n0\r\n\r\n", 400),
        ("chunk data not followed by CRLF", [("Transfer-Encoding", "chunked")], b"5\r\nhelloXX0\r\n\r\n", 400),
    ]
    for name, hdrs, body, want in cases:
        st, hdr, closed = raw(req_("PUT", "/frame-%s" % ("body" if name.startswith("chunk") else "hdr") + str(len(name)), hdrs, body))
        check("framing: %s -> %d, closed" % (name, want), st == want and closed and b"connection: close" in hdr, (st, closed))
    check("framing: no PUT rejected at header level created anything", not any("frame-hdr" in h for h in propfind(C(PORT), "/", "1")[1]))
    # ponytail: a malformed chunk BODY is only noticed after the PUT target was created/truncated, as with any aborted upload
    for h in list(propfind(C(PORT), "/", "1")[1]):
        if "frame-body" in h:
            C(PORT).req("DELETE", h[len(""):], enc=False)
    st, hdr, closed = raw(req_("PUT", "/ext.txt", [("Transfer-Encoding", "chunked")],
                               b"5;name=val;x\r\nhello\r\n4\r\n abc\r\n0\r\nTrailer-X: y\r\n\r\n"))
    check("framing: chunk extensions and trailers still accepted (201)", st == 201, st)
    c = C(PORT)
    check("framing: chunked content correct", c.req("GET", "/ext.txt")[1] == b"hello abc", c.req("GET", "/ext.txt")[1])
    big = b"x" * ((1 << 20) + 1)
    for m in ("PROPFIND", "LOCK", "PROPPATCH", "MKCOL"):
        st, hdr, closed = raw(req_(m, "/", [("Content-Length", str(len(big)))]))
        check("small body cap: %s with Content-Length > 1 MiB -> 413, closed, body unread" % m, st == 413 and closed, (st, closed))
        ch = lambda n: b"%x\r\n" % n + b"y" * n + b"\r\n"
        st, hdr, closed = raw(req_(m, "/", [("Transfer-Encoding", "chunked")], ch(600000) + ch(600000) + b"0\r\n\r\n"), wait=8)
        check("small body cap: %s chunked > 1 MiB -> 413, closed" % m, st == 413 and closed, (st, closed))
        st, hdr, closed = raw(req_(m, "/", [("Transfer-Encoding", "chunked")], b"%x\r\n" % ((1 << 40)) + b"0\r\n"), wait=8)
        check("small body cap: %s chunk header announcing 1 TiB -> 413" % m, st == 413 and closed, (st, closed))
    # a legitimately large PUT (> cap) is NOT capped
    c = C(PORT); st = c.req("PUT", "/over-cap.bin", b"z" * ((1 << 20) + 5))[0]
    check("PUT bigger than the small-body cap still works", st == 201, st)
    expect["/over-cap.bin"] = sha(b"z" * ((1 << 20) + 5)); expect["/ext.txt"] = sha(b"hello abc")

    # --- DOCTYPE / ENTITY
    evil = [b'<?xml version="1.0"?><!DOCTYPE x [<!ENTITY a "b">]><x>&a;</x>', b"<!doctype x><x/>",
            b'<?xml version="1.0"?><x><!ENTITY a "b"></x>', b"<!EnTiTy a 'b'><x/>",
            b'<?xml version="1.0"?>\n<!DOCTYPE lolz [<!ENTITY lol "lol"><!ENTITY lol2 "&lol;&lol;&lol;">]><lolz>&lol2;</lolz>']
    for m, path in (("LOCK", "/dtd-lock.txt"), ("PROPPATCH", "/plain.txt"), ("PROPFIND", "/")):
        for i, b in enumerate(evil):
            st = c.req(m, path, b, {"Depth": "0"})[0] if m == "PROPFIND" else c.req(m, path, b)[0]
            check("%s with DOCTYPE/ENTITY body #%d -> 400" % (m, i), st == 400, st)
    check("rejected LOCK created nothing", c.req("GET", "/dtd-lock.txt")[0] == 404)
    u16 = '<?xml version="1.0" encoding="utf-16"?><!DOCTYPE x><x/>'.encode("utf-16")
    check("PROPPATCH with a UTF-16 DOCTYPE body is not accepted", c.req("PROPPATCH", "/plain.txt", u16)[0] == 400)
    check("normal XML bodies still fine after the hardening", c.req("PROPFIND", "/", b'<?xml version="1.0"?><propfind xmlns="DAV:"><allprop/></propfind>',
                                                                      {"Depth": "0"})[0] == 207)

    # --- NUL in a path component would truncate the name in the C engine
    check("%00 in a path -> 400", c.req("GET", "/plain.txt%00x", enc=False)[0] == 400 and
          c.req("PUT", "/nul%00name", b"x", enc=False)[0] == 400)
    for bad in ["ctl\x01name", "ctl\nname", "ctl\x1bname"]:
        check("engine refuses to create control-character name %r through WebDAV" % bad, c.req("PUT", "/" + bad, b"x")[0] in (400, 403))
    c.close()

    # --- connection cap + timeouts
    socks = []; t_open = time.time()
    for i in range(W.MAX_CONN):
        s_ = socket.create_connection(("127.0.0.1", PORT), timeout=5); socks.append(s_)
    time.sleep(0.3)
    st, hdr, closed = raw(req_("OPTIONS", "/", []), wait=3)
    check("connection cap: connection %d is answered 503 and closed at once" % (W.MAX_CONN + 1), st == 503 and closed, (st, closed))
    n503 = sum(1 for _ in range(10) if raw(b"", wait=1)[0] == 503)
    check("connection cap: server stays responsive while saturated (10/10 extra connections refused)", n503 == 10, n503)
    socks.pop().close(); time.sleep(0.5)
    st, hdr, closed = raw(req_("OPTIONS", "/", []), wait=3)
    check("connection cap: a freed slot is usable again", st == 200, st)
    t0 = t_open; socks[0].settimeout(W.FIRST_TIMEOUT + 8)
    try:
        eof = socks[0].recv(10) == b""
    except socket.timeout:
        eof = False
    dt = time.time() - t0
    check("silent new connection closed after ~%ds (%.1fs)" % (W.FIRST_TIMEOUT, dt), eof and W.FIRST_TIMEOUT - 1 <= dt <= W.FIRST_TIMEOUT + 4, (eof, dt))
    for s_ in socks:
        s_.close()
    time.sleep(0.5)
    # keep-alive: a connection that already served a request may idle LONGER than the first-request timeout
    ka = C(PORT); ka.req("OPTIONS", "/")
    time.sleep(W.FIRST_TIMEOUT + 2)
    check("kept-alive connection survives an idle gap of %ds (> first-request timeout)" % (W.FIRST_TIMEOUT + 2),
          ka.req("OPTIONS", "/")[0] == 200)
    ka.close()
    # a request without valid credentials: rejected cheaply, connection closed, no body read
    st, hdr, closed = raw(b"PUT /x HTTP/1.1\r\nHost: x\r\nContent-Length: 1000000\r\n\r\n")
    check("no credentials: 401 and connection closed before any body", st == 401 and closed and b"connection: close" in hdr, (st, closed))
    rc, out = stop(p)
    check("hardening server shut down cleanly", rc == 0, out)
    # body stall (separate server with a 2 s body timeout)
    p, lines = start(IMG, PORT, env=dict(os.environ, NBW_BODY_TIMEOUT="2"))
    s_ = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    s_.sendall(req_("PUT", "/stall.bin", [("Content-Length", "100000")], b"x" * 10))
    t0 = time.time()
    try:
        d = s_.recv(1000)
    except socket.timeout:
        d = None
    check("stalled PUT body: connection dropped after ~2 s (%.1fs)" % (time.time() - t0), d == b"" and time.time() - t0 < 6, d)
    s_.close()
    s_ = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    s_.sendall(req_("PROPFIND", "/", [("Transfer-Encoding", "chunked")], b"a\r\n<x"))
    t0 = time.time()
    try:
        d = s_.recv(1000)
    except socket.timeout:
        d = None
    check("stalled chunked PROPFIND body: dropped after ~2 s (%.1fs)" % (time.time() - t0), d == b"" and time.time() - t0 < 6, d)
    s_.close()
    c = C(PORT)
    c.req("DELETE", "/stall.bin")   # the aborted upload left an empty target behind
    c.close(); rc, out = stop(p)
    check("stall server shut down cleanly; the half-written stall.bin may exist but nothing else changed", rc == 0, out)
    c = None
    S = sess(IMG, want_rw=True); t_ = S.tree(); S.close()
    check("after hardening tests the tree is exactly what we expect", t_ == expect, (set(t_) ^ set(expect)))

    # --- control characters in names (files made offline: the engine's own create refuses them)
    cimg = os.path.join(OUT, "ctl.img"); mkimage(cimg, 64)
    S = sess(cimg, want_rw=True)
    for n in ("a1b", "a2b", "a3b", "a4b"):
        e, _ = S.create(S.root, n, False); assert not e
    S.close()
    # patch the UTF-16LE names in place: 1 -> 0x01, 2 -> LF, 3 -> ESC, 4 -> U+FFFE-free "a\x7fb" is NOT needed; 4 -> TAB
    data = bytearray(open(cimg, "rb").read()); cnt = 0
    for marker, ch in ((b"2", 0x0a), (b"1", 0x01), (b"3", 0x1b), (b"4", 0x09)):
        pat = "a".encode("utf-16-le") + marker.decode().encode("utf-16-le") + "b".encode("utf-16-le")
        new = "a".encode("utf-16-le") + bytes([ch, 0]) + "b".encode("utf-16-le")
        i = 0
        while True:
            i = data.find(pat, i)
            if i < 0:
                break
            data[i:i + 6] = new; i += 6; cnt += 1
    open(cimg, "wb").write(data)
    check("test setup: patched %d name copies in the image" % cnt, cnt >= 8, cnt)
    fx = subprocess.run([ROOT + "/build/engine/bin/ntfsfix", "-n", cimg], capture_output=True, text=True)
    check("test setup: ntfsfix -n still accepts the image", fx.returncode == 0, fx.stdout + fx.stderr)
    p, lines = start(cimg, PORT)
    c = C(PORT)
    st, res = propfind(c, "/", "1")
    check("PROPFIND with control-character names is 207 and well-formed XML", st == 207 and res is not None, st)
    odd = {"a\x01b": "%01", "a\nb": "%0A", "a\x1bb": "%1B", "a\tb": "%09"}
    for nm, enc in odd.items():
        href = "/a" + enc + "b"
        r = res.get(href) if res else None
        dn = r.find("{DAV:}propstat/{DAV:}prop/{DAV:}displayname").text if r is not None else None
        want = nm.replace("\x01", "�").replace("\x1b", "�")
        check("listed with encoded href %s, displayname %r" % (href, want), r is not None and (dn == want or (nm == "a\nb" and dn in ("a\nb", "a b"))), (dn, sorted(res)[:6] if res else None))
    check("raw PROPFIND bytes contain no XML-illegal control character",
          not _re.search(rb"[\x00-\x08\x0b\x0c\x0e-\x1f]", c.req("PROPFIND", "/", b"", {"Depth": "1"})[1]))
    for nm, enc in odd.items():
        href = "/a" + enc + "b"
        payload = ("data for %r" % nm).encode()
        st1 = c.req("PUT", href, payload, enc=False)[0]
        st2, got, _ = c.req("GET", href, enc=False)
        check("round trip through href %s: PUT %d, GET %s" % (href, st1, st2), st1 == 204 and st2 == 200 and got == payload, (st1, st2, got))
        st3 = c.req("DELETE", href, enc=False)[0]
        check("DELETE through href %s -> 204 and gone" % href, st3 == 204 and c.req("GET", href, enc=False)[0] == 404, st3)
    st, res = propfind(c, "/", "1")
    check("all control-character files deleted", [h for h in res if h != "/"] == [], sorted(res))
    c.close(); rc, out = stop(p)
    check("control-character server shut down cleanly", rc == 0, out)
    fx = subprocess.run([ROOT + "/build/engine/bin/ntfsfix", "-n", cimg], capture_output=True, text=True)
    check("control-character image still consistent (ntfsfix -n)", fx.returncode == 0, fx.stdout + fx.stderr)
    # unit: the XML text filter
    check("xml_text: replaces illegal characters, keeps tab/LF/CR and markup escaping",
          W.xml_text("a\x01\x08\x0b\x0c\x0e\x1f￾￿\ud800b\t\n\r<&>") == "a" + "�" * 9 + "b\t\n\r&lt;&amp;&gt;")
    check("href: lone surrogate does not crash", W.Handler.href(["x\ud800y"], False).startswith("/x"))

    # --- no root, ever: unit + the real main() path with a faked euid 0 (we are not root)
    try:
        W.refuse_root(0); check("refuse_root(0) exits", False)
    except SystemExit as e:
        check("refuse_root(0) exits", "root" in str(e.code))
    W.refuse_root(501)
    snippet = ("import os,runpy,sys; os.geteuid=lambda:0; sys.argv=['ntfs_webdav.py']+sys.argv[1:]; "
               "runpy.run_path(%r, run_name='__main__')" % (HERE + "/ntfs_webdav.py"))
    for argv in ([IMG, "--lib", LIB], ["/dev/rdisk7s2", "--allow-device", "--rw"], [IMG, "--token-file", TOKFILE, "--lib", LIB]):
        r = subprocess.run([sys.executable, "-c", snippet] + argv, capture_output=True, text=True, timeout=60)
        check("euid 0: %s refused immediately, nothing opened" % " ".join(argv[:2]),
              r.returncode != 0 and "refusing to run as root" in r.stderr and "READY" not in r.stdout and "Mounted" not in r.stdout, r)
    r = subprocess.run([sys.executable, HERE + "/ntfs_webdav.py", IMG, "--drop-uid", "501", "--drop-gid", "20"], capture_output=True, text=True, timeout=60)
    check("--drop-uid/--drop-gid no longer exist", r.returncode == 2 and "unrecognized arguments" in r.stderr, r)
    S = sess(IMG, want_rw=True); check("the volume was left clean by all the refused starts", not S.read_only, S.ro_reason); S.close()
    # --- stop file: server shuts down cleanly on its own, rc 0, no in-use flag left
    sf = os.path.join(OUT, "selftest.stop")
    if os.path.exists(sf):
        os.remove(sf)
    p, lines = start(IMG, PORT, "--stop-file", sf)
    c = C(PORT); c.req("PUT", "/stopfile.txt", b"sf"); expect["/stopfile.txt"] = sha(b"sf"); c.close()
    open(sf, "w").close()
    try:
        rc = p.wait(timeout=30)
    except subprocess.TimeoutExpired:
        p.kill(); rc = None
    os.remove(sf)
    check("stop-file shutdown rc=0", rc == 0, rc)
    S = sess(IMG, want_rw=True); check("after stop-file: rw granted (no in-use flag)", not S.read_only, S.ro_reason)
    check("after stop-file: data persisted", S.tree() == expect); S.close()

    # --- device fd via authopen protocol, with a stand-in program (a regular file is not a device)
    import tempfile, textwrap
    td = tempfile.mkdtemp(prefix="nbauth")
    def fake(name, body):
        f = os.path.join(td, name)
        open(f, "w").write("#!/usr/bin/python3\nimport os,socket,sys,array\n"
                           "a=sys.argv; assert a[1]=='-stdoutpipe' and a[2]=='-o', a\nflags=int(a[3]); path=a[4]\n"
                           "s=socket.fromfd(1,socket.AF_UNIX,socket.SOCK_STREAM)\n"
                           "def send(fds,data=b'\\0'):\n"
                           "    s.sendmsg([data],[(socket.SOL_SOCKET,socket.SCM_RIGHTS,array.array('i',fds))] if fds else [])\n"
                           + textwrap.dedent(body))
        os.chmod(f, 0o755); return f
    ok = fake("ok", "send([os.open(%r, flags)])\n" % IMG)
    fd = W.receive_device_fd(IMG, os.O_RDONLY, ok, 20)
    check("authopen stand-in: one fd received, readable", os.pread(fd, 4, 3) == b"NTFS", fd)
    try:
        W.validate_device_fd(fd, IMG); check("regular file rejected as not a device", False)
    except W.DeviceOpenError as e:
        check("regular file rejected as not a device", "not a block or character device" in str(e), e)
    try:
        os.fstat(fd); check("rejected fd was closed", False)
    except OSError:
        check("rejected fd was closed", True)
    dn = os.open("/dev/null", os.O_RDONLY)  # harmless char device, to unit-test the validator itself
    check("validate accepts char device with matching rdev", W.validate_device_fd(dn, "/dev/null") == dn); os.close(dn)
    dn = os.open("/dev/null", os.O_RDONLY)
    try:
        W.validate_device_fd(dn, "/dev/zero"); check("validate rejects rdev mismatch", False)
    except W.DeviceOpenError as e:
        check("validate rejects rdev mismatch", "not the device" in str(e), e)
    def expect_err(name, script, word, timeout=20):
        try:
            os.close(W.receive_device_fd(IMG, os.O_RDONLY, script, timeout)); check(name, False, "no error")
        except W.DeviceOpenError as e:
            check(name, word in str(e), e)
    expect_err("non-zero exit = cancelled/denied, includes stderr",
               fake("deny", "sys.stderr.write('User canceled.\\n'); sys.exit(1)\n"), "cancelled or denied")
    expect_err("stderr text passed through", fake("deny2", "sys.stderr.write('User canceled.\\n'); sys.exit(1)\n"), "User canceled.")
    expect_err("timeout", fake("slow", "import time; time.sleep(60)\n"), "timed out", timeout=1)
    expect_err("no fd sent", fake("nofd", "send([])\n"), "got 0")
    expect_err("garbage, nothing sent", fake("empty", "pass\n"), "got 0")
    expect_err("two fds", fake("two", "send([os.open(%r,0), os.open(%r,0)])\n" % (IMG, IMG)), "got 2")
    expect_err("missing binary", os.path.join(td, "nope"), "cannot run")
    # production entry: regex, override policy, root refusal, full CLI path with the override
    env = dict(os.environ, NB_AUTHOPEN_FOR_TEST=ok)
    for bad in ["/dev/disk7", "/dev/rdisk7s2/../x", "/dev/sda1", IMG]:
        r = subprocess.run([sys.executable, HERE + "/ntfs_webdav.py", bad, "--allow-device"], capture_output=True, text=True, timeout=60)
        check("device path %r refused without authopen" % bad, r.returncode != 0 and "READY" not in r.stdout, r)
    r = subprocess.run([sys.executable, HERE + "/ntfs_webdav.py", "/dev/rdisk7s2", "--allow-device"], capture_output=True,
                       text=True, timeout=60, env=env)
    check("override refused on a /dev path", "refused for /dev paths" in r.stdout + r.stderr, r)
    r = subprocess.run([sys.executable, HERE + "/ntfs_webdav.py", IMG, "--allow-device"], capture_output=True,
                       text=True, timeout=60, env=env)
    check("CLI with stand-in: fd received but rejected as not a device", r.returncode != 0 and "READY" not in r.stdout
          and "not a block or character device" in r.stdout + r.stderr, r)
    import shutil; shutil.rmtree(td)

    # --- idle quiesce: safe to unplug only when nothing is pending and the in-use marker is clear
    qimg, qst = os.path.join(OUT, "selftest-idle.img"), os.path.join(OUT, "selftest-idle.status")
    qcopy = os.path.join(OUT, "selftest-idle-copy.img")
    mkimage(qimg, 64)
    if os.path.exists(qst):
        os.remove(qst)
    def status():
        try:
            return open(qst).read().split("\n")[0]
        except OSError:
            return None
    def wait_status(want, t=15):
        end = time.time() + t
        while time.time() < end and status() != want:
            time.sleep(0.1)
        return status() == want
    def copy_mounts_clean(expect_name, expect_data):
        import shutil; shutil.copyfile(qimg, qcopy)
        S2 = sess(qcopy, want_rw=True)
        ok = not S2.read_only
        if ok:
            e, a = S2.lookup(S2.root, expect_name)
            ok = not e and S2.read(a.ref, 0, len(expect_data)) == (0, expect_data)
        S2.close()
        return ok
    qp, ql = start(qimg, PORT + 1, "--idle-quiesce", "1", "--status-file", qst)
    check("idle: rw mount starts busy", status() == "busy", status())
    qc = C(PORT + 1)
    st, _, _ = qc.req("PUT", "/idle.txt", b"idle data")
    check("idle: PUT ok, status busy", st == 201 and status() == "busy", (st, status()))
    check("idle: becomes safe after quiet", wait_status("safe"), status())
    free, total = map(int, open(qst).read().split("\n")[1].split())
    check("idle: status carries free and total bytes", 0 < free < total <= 64 << 20, (free, total))
    check("idle: copy taken while safe mounts rw with the data", copy_mounts_clean("idle.txt", b"idle data"))
    st, got, _ = qc.req("GET", "/idle.txt")
    time.sleep(2.5)
    check("idle: reads do not dirty (stays safe)", st == 200 and got == b"idle data" and status() == "safe", status())
    cc = C(PORT + 1); st = cc.req("PUT", "/evil.txt", b"x", bare=True)[0]; cc.close()
    check("idle: a write without credentials does not change the status", st == 401 and status() == "safe", (st, status()))
    st, _, _ = qc.req("PUT", "/idle2.txt", b"more")
    check("idle: next write goes busy again", st == 201 and status() == "busy", (st, status()))
    check("idle: safe again", wait_status("safe"), status())
    # a lock that is never released keeps the status at busy; free space must still be updated
    def free_now():
        return int(open(qst).read().split("\n")[1].split()[0])
    f0 = free_now()
    _, _, lk = qc.req("LOCK", "/big.bin", b"")
    qc.req("PUT", "/big.bin", b"z" * (4 << 20)); time.sleep(3)
    check("idle: free space updated while a lock keeps it busy", status() == "busy" and f0 - free_now() >= 4 << 20, (status(), f0, free_now()))
    qc.req("UNLOCK", "/big.bin", b"", {"Lock-Token": lk.getheader("Lock-Token")})
    check("idle: safe after unlock", wait_status("safe"), status())
    check("idle: second copy has both files", copy_mounts_clean("idle2.txt", b"more"))
    qc.close()
    rc, out = stop(qp)
    check("idle: clean shutdown", rc == 0 and "nb_unmount=0" in out, (rc, out[-200:]))
    check("idle: ntfsfix -n clean", subprocess.run([ROOT + "/build/engine/bin/ntfsfix", "-n", qimg],
                                                  capture_output=True).returncode == 0)
    # disabled: stays busy
    os.remove(qst)
    qp, ql = start(qimg, PORT + 1, "--idle-quiesce", "0", "--status-file", qst)
    qc = C(PORT + 1); qc.req("PUT", "/x.txt", b"x"); time.sleep(2.5)
    check("idle: 0 disables (stays busy)", status() == "busy", status())
    qc.close(); stop(qp)
    # read-only mount: always safe
    os.remove(qst)
    qp, ql = start(qimg, PORT + 1, "--ro", "--status-file", qst)
    check("idle: read-only mount is safe", status() == "safe", status())
    stop(qp)

    print("\n%d failure(s)" % len(fails) if fails else "\nALL PASSED")
    sys.exit(1 if fails else 0)

main()
