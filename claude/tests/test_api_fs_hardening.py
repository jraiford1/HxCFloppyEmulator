"""Hostile or damaged file systems must not make the API write outside the
destination, hang, or give up on a whole extraction (W11 review findings from
W12 and W26). The images are crafted from a copy of the practice test.img by
editing FAT12 directory entries directly.

These tests start their own app, so a crash here can't take down the others.
"""

import secrets
import shutil
import struct

import pytest

from conftest import IMG_FILES, IMG_SRC, SCP, Api, launch_app


@pytest.fixture
def own_app(workdir, protected_dir):
    token = secrets.token_hex(16)
    proc, info = launch_app(workdir, protected_dir, token)
    api = Api(f"http://127.0.0.1:{info['port']}", token)
    api.proc = proc
    yield api
    if proc.poll() is None:
        try:
            api.call("POST", "/quit", timeout=5)
            proc.wait(5)
        except Exception:
            proc.kill()


class Fat12:
    """Just enough FAT12 to find and edit directory entries in an image file."""

    def __init__(self, path):
        self.path = path
        self.data = bytearray(path.read_bytes())
        bps, spc, reserved, nfats, root_entries = struct.unpack_from("<HBHBH", self.data, 0x0B)
        spf = struct.unpack_from("<H", self.data, 0x16)[0]
        self.bps, self.spc = bps, spc
        self.root = (reserved + nfats * spf) * bps
        self.root_entries = root_entries
        self.data_start = self.root + root_entries * 32

    def cluster_offset(self, cluster):
        return self.data_start + (cluster - 2) * self.spc * self.bps

    def entries(self, base, count):
        for i in range(count):
            off = base + i * 32
            yield off, bytes(self.data[off:off + 11])

    def find(self, base, count, name11):
        for off, name in self.entries(base, count):
            if name == name11:
                return off
        raise KeyError(name11)

    def free_slot(self, base, count):
        for off, name in self.entries(base, count):
            if name[0] in (0x00, 0xE5):
                return off
        raise KeyError("no free slot")

    def set_long_name(self, off, name):
        """Rewrite the one VFAT long-name entry in front of the short entry at off
        (up to 13 characters; the short name and its checksum stay as they are)."""
        lfn = off - 32
        assert self.data[lfn + 11] == 0x0F and self.data[lfn] == 0x41, "expected a single LFN entry"
        chars = [ord(c) for c in name] + [0x0000] + [0xFFFF] * 13
        chars = chars[:13]
        slots = list(range(1, 11, 2)) + list(range(14, 26, 2)) + list(range(28, 32, 2))
        for pos, ch in zip(slots, chars):
            struct.pack_into("<H", self.data, lfn + pos, ch)

    def fat_offsets(self):
        reserved, nfats = struct.unpack_from("<HB", self.data, 0x0E)[0], self.data[0x10]
        spf = struct.unpack_from("<H", self.data, 0x16)[0]
        return [(reserved + i * spf) * self.bps for i in range(nfats)]

    def set_fat(self, cluster, value):
        """Set a FAT12 entry in every FAT copy."""
        for base in self.fat_offsets():
            off = base + cluster * 3 // 2
            word = struct.unpack_from("<H", self.data, off)[0]
            if cluster & 1:
                word = (word & 0x000F) | (value << 4)
            else:
                word = (word & 0xF000) | value
            struct.pack_into("<H", self.data, off, word)

    def save(self):
        self.path.write_bytes(self.data)


@pytest.fixture(scope="module")
def escape_img(workdir):
    """README.TXT's long name set to '../ESC.TXT'."""
    img = workdir / "escape.img"
    shutil.copyfile(IMG_SRC, img)
    fat = Fat12(img)
    off = fat.find(fat.root, fat.root_entries, b"README  TXT")
    fat.set_long_name(off, "../ESC.TXT")
    fat.save()
    return img


@pytest.fixture(scope="module")
def short_img(workdir):
    """RANDOM.BIN's size inflated past the end of its clusters, so it can't be read whole."""
    img = workdir / "short.img"
    shutil.copyfile(IMG_SRC, img)
    fat = Fat12(img)
    off = fat.find(fat.root, fat.root_entries, b"RANDOM  BIN")
    struct.pack_into("<I", fat.data, off + 28, 1_100_000)
    fat.save()
    return img


@pytest.fixture(scope="module")
def loop_img(workdir):
    """SUBDIR gets an entry LOOP that points back at SUBDIR's own cluster."""
    img = workdir / "loop.img"
    shutil.copyfile(IMG_SRC, img)
    fat = Fat12(img)
    off = fat.find(fat.root, fat.root_entries, b"SUBDIR     ")
    cluster = struct.unpack_from("<H", fat.data, off + 26)[0]
    base = fat.cluster_offset(cluster)
    slot = fat.free_slot(base, fat.spc * fat.bps // 32)
    entry = bytearray(fat.data[off:off + 32])  # copy SUBDIR's own entry (dir attribute, cluster)
    entry[0:11] = b"LOOP       "
    fat.data[slot:slot + 32] = entry
    fat.save()
    return img


def subdir_cluster(fat):
    off = fat.find(fat.root, fat.root_entries, b"SUBDIR     ")
    return struct.unpack_from("<H", fat.data, off + 26)[0]


@pytest.fixture(scope="module")
def chainloop_img(workdir):
    """SUBDIR's cluster chain points back at itself, and the rest of its
    cluster is deleted entries, so a reader runs off the end of the cluster
    and round again: the same entries forever."""
    img = workdir / "chainloop.img"
    shutil.copyfile(IMG_SRC, img)
    fat = Fat12(img)
    c = subdir_cluster(fat)
    base = fat.cluster_offset(c)
    for off, name in fat.entries(base, fat.spc * fat.bps // 32):
        if name[0] == 0x00:
            fat.data[off] = 0xE5
    fat.set_fat(c, c)
    fat.save()
    return img


@pytest.fixture(scope="module")
def hang_img(workdir):
    """As chainloop, but every entry in SUBDIR's cluster is deleted, so a reader
    loops round the cluster without ever returning an entry."""
    img = workdir / "hang.img"
    shutil.copyfile(IMG_SRC, img)
    fat = Fat12(img)
    c = subdir_cluster(fat)
    base = fat.cluster_offset(c)
    for off, name in fat.entries(base, fat.spc * fat.bps // 32):
        fat.data[off] = 0xE5
    fat.set_fat(c, c)
    fat.save()
    return img


@pytest.fixture(scope="module")
def blank_name_img(workdir):
    """SMALL.TXT's short name is all spaces and its long name empty."""
    img = workdir / "blankname.img"
    shutil.copyfile(IMG_SRC, img)
    fat = Fat12(img)
    base = fat.cluster_offset(subdir_cluster(fat))
    off = fat.find(base, fat.spc * fat.bps // 32, b"SMALL   TXT")
    if fat.data[off - 32 + 11] == 0x0F:
        fat.set_long_name(off, "")
    fat.data[off:off + 11] = b" " * 11
    fat.save()
    return img


@pytest.fixture(scope="module")
def no_fs_img(workdir):
    """An Amiga .adf of zeros: no FAT boot sector (Amiga MFM sectors) and no DOS
    boot block, so neither file system mounts. (A zero-filled PC .img does mount
    as FAT12: upstream doesn't validate the BPB, W34.)"""
    img = workdir / "nofs.adf"
    img.write_bytes(bytes(901120))
    return img


def rss_kb(pid):
    import subprocess

    return int(subprocess.run(["ps", "-o", "rss=", "-p", str(pid)], capture_output=True, text=True).stdout.strip())


def files_under(root):
    return sorted(str(p.relative_to(root)) for p in root.rglob("*") if p.is_file())


def test_list_flags_unsafe_names(own_app, escape_img):
    own_app.ok("POST", "/open", path=str(escape_img))
    entries = own_app.ok("GET", "/fs/list", path="/")["entries"]
    bad = [e for e in entries if "esc" in e["name"].lower()]
    assert bad, [e["name"] for e in entries]
    assert bad[0]["unsafe_name"] is True
    assert all(e["unsafe_name"] is False for e in entries if e not in bad)


def test_extract_never_writes_outside_dest(own_app, escape_img, workdir):
    own_app.ok("POST", "/open", path=str(escape_img))
    area = workdir / "escape-area"
    area.mkdir()
    dest = area / "out"
    r = own_app.ok("POST", "/fs/extract", path="/", dest=str(dest))
    # nothing may appear next to dest, only inside it
    assert sorted(p.name for p in area.iterdir()) == ["out"], sorted(p.name for p in area.iterdir())
    skipped = {s["path"]: s["reason"] for s in r["skipped"]}
    assert any("esc" in p.lower() for p in skipped), r
    assert r["complete"] is False


def test_extract_reports_per_file_errors(own_app, short_img, workdir):
    own_app.ok("POST", "/open", path=str(short_img))
    dest = workdir / "per-file" / "out"
    r = own_app.ok("POST", "/fs/extract", path="/", dest=str(dest))
    skipped = {s["path"].upper(): s["reason"] for s in r["skipped"]}
    assert "/RANDOM.BIN" in skipped, r          # size runs past its clusters
    got = files_under(dest)
    assert "SUBDIR/NESTED.DAT" in got and "SUBDIR/SMALL.TXT" in got, got
    assert (dest / "SUBDIR/SMALL.TXT").read_bytes() == (IMG_FILES / "SUBDIR/SMALL.TXT").read_bytes()
    assert not (dest / "RANDOM.BIN").exists(), "a failed file must not be left half-written"


def test_recursive_list_survives_a_directory_loop(own_app, loop_img):
    own_app.ok("POST", "/open", path=str(loop_img))
    r = own_app.ok("GET", "/fs/list", path="/", recursive=True)
    paths = [e["path"] for e in r["entries"]]
    assert len(paths) < 100, len(paths)
    assert "/SUBDIR/LOOP" in paths
    assert r["truncated"] is True
    assert own_app.proc.poll() is None


def test_extract_survives_a_directory_loop(own_app, loop_img, workdir):
    own_app.ok("POST", "/open", path=str(loop_img))
    dest = workdir / "loop-out"
    r = own_app.ok("POST", "/fs/extract", path="/SUBDIR", dest=str(dest))
    assert "NESTED.DAT" in files_under(dest)
    assert any("LOOP" in s["path"] for s in r["skipped"]), r
    assert len(files_under(dest)) < 10


def test_summary_does_not_depend_on_the_viewer_disk_type(own_app):
    own_app.ok("POST", "/open", path=str(SCP))
    own_app.ok("POST", "/view", mode="disk_8")  # 8-inch, 77 tracks: the 80-track image doesn't fit
    s = own_app.ok("GET", "/summary")
    sides = {x["side"]: (x["sectors"], x["bad"]) for x in s["sides"]}
    assert sides == {0: (30, 2), 1: (30, 0)}


def test_single_file_short_read_is_an_error(own_app, short_img, workdir):
    own_app.ok("POST", "/open", path=str(short_img))
    dest = workdir / "short-single" / "RANDOM.BIN"
    status, body = own_app.post("/fs/extract", path="/RANDOM.BIN", dest=str(dest))
    assert status != 200 and body["ok"] is False
    assert not dest.exists()


def test_listing_stops_on_a_looping_chain(own_app, chainloop_img):
    own_app.ok("POST", "/open", path=str(chainloop_img))
    r = own_app.ok("GET", "/fs/list", path="/SUBDIR")
    names = [e["name"] for e in r["entries"]]
    assert sorted(names) == ["NESTED.DAT", "SMALL.TXT"], names[:10]
    assert r["truncated"] is True
    assert any("repeat" in n["reason"] for n in r["notes"]), r["notes"]


def test_hanging_directory_read_times_out(own_app, hang_img):
    own_app.ok("POST", "/open", path=str(hang_img))
    import time

    t = time.time()
    status, body = own_app.call("GET", "/fs/list", path="/SUBDIR", timeout=40)
    assert status == 504 and body["ok"] is False, (status, body)
    assert time.time() - t < 30
    # the app still answers, and refuses further file-system work until restarted
    assert own_app.ok("GET", "/status")["loaded"]["path"] == str(hang_img)
    status, body = own_app.get("/fs/list", path="/")
    assert status == 503 and "restart" in body["error"]


def test_blank_name_is_listed_and_flagged(own_app, blank_name_img):
    own_app.ok("POST", "/open", path=str(blank_name_img))
    entries = own_app.ok("GET", "/fs/list", path="/SUBDIR")["entries"]
    names = [e["name"] for e in entries]
    assert "NESTED.DAT" in names
    blank = [e for e in entries if e["name"].strip(" .") == ""]
    assert blank, names
    assert blank[0]["unsafe_name"] is True


def test_failed_mounts_do_not_leak(own_app, no_fs_img):
    own_app.ok("POST", "/open", path=str(no_fs_img))
    for _ in range(20):
        status, _ = own_app.get("/fs/list", path="/")
        assert status == 422
    # Two windows of 300 calls: a leak per call grows both (it was ~2.6 MB a call,
    # 780 MB a window); a one-off allocation elsewhere in the GUI grows only one.
    growth = []
    for _ in range(2):
        before = rss_kb(own_app.proc.pid)
        for _ in range(300):
            own_app.get("/fs/list", path="/")
        growth.append(rss_kb(own_app.proc.pid) - before)
    assert min(growth) < 3000, f"RSS grew {growth} KB over two windows of 300 failed mounts"
