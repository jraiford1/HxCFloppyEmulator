"""Opening flux and image files, read only."""

from conftest import SCP, sha256


def test_open_scp(app):
    before = sha256(SCP)
    body = app.ok("POST", "/open", path=str(SCP))
    loaded = body["loaded"]
    assert loaded["path"] == str(SCP)
    assert loaded["name"] == SCP.name
    assert loaded["loader"] == "SCP_FLUX_STREAM"
    assert loaded["tracks"] == 80
    assert loaded["sides"] == 2
    assert sha256(SCP) == before, "opening must not change the file"

    status = app.ok("GET", "/status")
    assert status["loaded"]["path"] == str(SCP)
    assert status["loading"] is False


def test_open_img(app, img_copy):
    before = sha256(img_copy)
    loaded = app.ok("POST", "/open", path=str(img_copy))["loaded"]
    assert loaded["loader"] == "RAW_IMG"
    assert loaded["tracks"] == 84
    assert loaded["sides"] == 2
    assert sha256(img_copy) == before


def test_open_hfe(app, hfe_copy):
    loaded = app.ok("POST", "/open", path=str(hfe_copy))["loaded"]
    assert loaded["loader"] == "HXC_HFE"
    assert loaded["tracks"] == 84
    assert loaded["sides"] == 2


def test_open_relative_path_refused(app):
    status, body = app.post("/open", path="practice1_full_read.scp")
    assert status == 400 and body["ok"] is False


def test_open_missing_file_keeps_current_image(app, img_copy):
    app.ok("POST", "/open", path=str(img_copy))
    status, body = app.post("/open", path=str(img_copy.parent / "does-not-exist.scp"))
    assert status == 404 and body["ok"] is False
    assert app.ok("GET", "/status")["loaded"]["path"] == str(img_copy)


def test_open_unloadable_file_keeps_current_image(app, img_copy, workdir):
    junk = workdir / "junk.xyz"
    junk.write_bytes(b"not a disk image")
    app.ok("POST", "/open", path=str(img_copy))
    status, body = app.post("/open", path=str(junk))
    assert status == 422 and body["ok"] is False
    assert app.ok("GET", "/status")["loaded"]["path"] == str(img_copy)


def test_open_directory_refused(app, workdir):
    status, body = app.post("/open", path=str(workdir))
    assert status in (400, 422) and body["ok"] is False
