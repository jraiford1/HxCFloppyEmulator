"""Listing and extracting files from the loaded image's file system (read only
on the image; writes only new host files outside protected folders)."""

from conftest import IMG_FILES, sha256


def names(entries):
    return {e["name"]: e for e in entries}


def test_list_root(img_loaded):
    r = img_loaded.ok("GET", "/fs/list", path="/")
    assert r["fs"].upper().startswith("FAT")
    e = names(r["entries"])
    assert e["README.TXT"]["size"] == 1760 and e["README.TXT"]["is_dir"] is False
    assert e["RANDOM.BIN"]["size"] == 900000
    assert e["SUBDIR"]["is_dir"] is True
    assert e["README.TXT"]["path"] == "/README.TXT"


def test_list_subdir(img_loaded):
    e = names(img_loaded.ok("GET", "/fs/list", path="/SUBDIR")["entries"])
    assert e["NESTED.DAT"]["size"] == 50000
    assert e["SMALL.TXT"]["size"] == 6
    assert "." not in e and ".." not in e


def test_list_recursive(img_loaded):
    paths = {x["path"] for x in img_loaded.ok("GET", "/fs/list", path="/", recursive=True)["entries"]}
    assert {"/README.TXT", "/RANDOM.BIN", "/SUBDIR", "/SUBDIR/NESTED.DAT", "/SUBDIR/SMALL.TXT"} <= paths


def test_list_missing_dir(img_loaded):
    status, body = img_loaded.get("/fs/list", path="/NOPE")
    assert status == 404


def test_extract_file_matches_source(img_loaded, workdir, img_copy):
    before = sha256(img_copy)
    out = workdir / "extract" / "README.TXT"
    r = img_loaded.ok("POST", "/fs/extract", path="/README.TXT", dest=str(out))
    assert r["files"] == [{"path": "/README.TXT", "dest": str(out), "size": 1760}]
    assert out.read_bytes() == (IMG_FILES / "README.TXT").read_bytes()
    assert sha256(img_copy) == before, "extracting must not change the image"


def test_extract_big_binary(img_loaded, workdir):
    out = workdir / "extract" / "RANDOM.BIN"
    img_loaded.ok("POST", "/fs/extract", path="/RANDOM.BIN", dest=str(out))
    assert sha256(out) == sha256(IMG_FILES / "RANDOM.BIN")


def test_extract_directory(img_loaded, workdir):
    out = workdir / "extract" / "SUBDIR"
    r = img_loaded.ok("POST", "/fs/extract", path="/SUBDIR", dest=str(out))
    assert {f["path"] for f in r["files"]} == {"/SUBDIR/NESTED.DAT", "/SUBDIR/SMALL.TXT"}
    assert (out / "NESTED.DAT").read_bytes() == (IMG_FILES / "SUBDIR/NESTED.DAT").read_bytes()
    assert (out / "SMALL.TXT").read_bytes() == (IMG_FILES / "SUBDIR/SMALL.TXT").read_bytes()


def test_extract_refuses_overwrite(img_loaded, workdir):
    out = workdir / "already.txt"
    out.write_text("keep")
    status, body = img_loaded.post("/fs/extract", path="/README.TXT", dest=str(out))
    assert status == 409
    assert out.read_text() == "keep"


def test_extract_refuses_protected(img_loaded, protected_dir):
    status, body = img_loaded.post("/fs/extract", path="/README.TXT", dest=str(protected_dir / "README.TXT"))
    assert status == 403
    assert sorted(p.name for p in protected_dir.iterdir()) == ["keep.txt"]


def test_extract_refuses_relative(img_loaded):
    status, body = img_loaded.post("/fs/extract", path="/README.TXT", dest="README.TXT")
    assert status == 400


def test_extract_missing_source(img_loaded, workdir):
    status, body = img_loaded.post("/fs/extract", path="/NOPE.TXT", dest=str(workdir / "nope.txt"))
    assert status == 404
