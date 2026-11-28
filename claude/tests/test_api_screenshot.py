"""Screenshots of the analyzer, rendered inside the app (no screen recording)."""

from PIL import Image

from conftest import png_size


def colours(path):
    with Image.open(path) as im:
        return len(im.convert("RGB").getcolors(1 << 24) or [])


def test_screenshot_window(scp_loaded, workdir):
    scp_loaded.ok("POST", "/view", track=0, side=0, mode="track")
    out = workdir / "window.png"
    r = scp_loaded.ok("POST", "/screenshot", path=str(out), what="window")
    assert r["path"] == str(out)
    assert png_size(out) == (r["width"], r["height"])
    assert colours(out) > 16, "image looks blank"


def test_screenshot_view_is_the_graphic_only(scp_loaded, workdir):
    v = scp_loaded.ok("POST", "/view", track=0, side=0, mode="track")
    out = workdir / "view.png"
    r = scp_loaded.ok("POST", "/screenshot", path=str(out), what="view")
    assert (r["width"], r["height"]) == (v["size"]["width"], v["size"]["height"])
    assert png_size(out) == (r["width"], r["height"])
    assert colours(out) > 16


def test_screenshot_follows_view(scp_loaded, workdir):
    scp_loaded.ok("POST", "/view", track=0, side=0, mode="track", x_offset_pct=0, x_time_us=200000)
    a = workdir / "a.png"
    scp_loaded.ok("POST", "/screenshot", path=str(a), what="view")
    scp_loaded.ok("POST", "/zoom", track=0, side=0, sector=4)
    b = workdir / "b.png"
    scp_loaded.ok("POST", "/screenshot", path=str(b), what="view")
    assert a.read_bytes() != b.read_bytes()


def test_screenshot_refuses_overwrite(scp_loaded, workdir):
    out = workdir / "exists.png"
    out.write_bytes(b"keep")
    status, body = scp_loaded.post("/screenshot", path=str(out))
    assert status == 409 and body["ok"] is False
    assert out.read_bytes() == b"keep"


def test_screenshot_refuses_relative_path(scp_loaded):
    status, body = scp_loaded.post("/screenshot", path="shot.png")
    assert status == 400


def test_screenshot_refuses_protected_dir(scp_loaded, protected_dir):
    status, body = scp_loaded.post("/screenshot", path=str(protected_dir / "x.png"))
    assert status == 403
    status, body = scp_loaded.post("/screenshot", path=str(protected_dir / "sub" / ".." / "y.png"))
    assert status == 403
    assert sorted(p.name for p in protected_dir.iterdir()) == ["keep.txt"]


def test_screenshot_bad_what(scp_loaded, workdir):
    status, body = scp_loaded.post("/screenshot", path=str(workdir / "w.png"), what="desktop")
    assert status == 400
