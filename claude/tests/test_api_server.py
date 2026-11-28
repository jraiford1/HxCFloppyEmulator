"""Control server basics: it runs only when asked, on loopback, behind a token,
and exposes exactly the read-only routes below."""

import socket

import pytest

# The complete route table. A new route must be added here on purpose; anything
# that could reach a physical drive, the USB emulator, or write a disk image
# must never appear.
EXPECTED_ROUTES = {
    "GET /status",
    "POST /open",
    "GET /view",
    "POST /view",
    "POST /zoom",
    "GET /track",
    "GET /summary",
    "GET /histogram",
    "POST /screenshot",
    "GET /fs/list",
    "POST /fs/extract",
    "POST /quit",
}


def test_ready_file_names_loopback(app):
    assert app.info["host"] == "127.0.0.1"
    assert isinstance(app.info["port"], int) and app.info["port"] > 0
    assert app.info["pid"] == app.proc.pid


def test_token_required(app):
    status, body = app.call("GET", "/status", token=None)
    assert status == 401 and body["ok"] is False


def test_wrong_token_refused(app):
    status, body = app.call("GET", "/status", token="0" * 32)
    assert status == 401 and body["ok"] is False


def test_status_identifies_app(app):
    body = app.ok("GET", "/status")
    assert body["app"] == "HxCFloppyEmulator"
    assert body["version"] == "2.16.13.1"
    assert body["api"] == 1
    assert body["pid"] == app.proc.pid
    assert "loaded" in body and "loading" in body


def test_route_table_is_exactly_the_read_only_set(app):
    body = app.ok("GET", "/status")
    assert set(body["routes"]) == EXPECTED_ROUTES


@pytest.mark.parametrize(
    "route",
    ["/usb", "/write", "/save", "/export", "/dump", "/erase", "/fs/write", "/fs/delete", "/fs/mkdir"],
)
def test_no_write_routes(app, route):
    for method in ("GET", "POST"):
        status, body = app.call(method, route)
        assert status == 404, (method, route, status, body)
        assert body["ok"] is False


def test_unknown_route_is_404(app):
    status, body = app.get("/no-such-route")
    assert status == 404 and "unknown route" in body["error"]


def test_actions_need_post(app):
    status, body = app.get("/open", path="/tmp/x.scp")
    assert status == 405 and body["ok"] is False


def test_not_reachable_on_other_interfaces(app):
    # Find a non-loopback address of this machine, if any, and check the port is closed there.
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("192.0.2.1", 9))  # TEST-NET, no packet is sent for UDP connect
        addr = s.getsockname()[0]
        s.close()
    except OSError:
        pytest.skip("no non-loopback interface")
    if addr.startswith("127."):
        pytest.skip("no non-loopback interface")
    c = socket.socket()
    c.settimeout(2)
    try:
        assert c.connect_ex((addr, app.info["port"])) != 0
    finally:
        c.close()


def test_source_has_no_drive_or_writer_calls():
    """The control module must not call into the USB emulator, a floppy dump or
    writer, or any file-system write."""
    from conftest import HXC_ROOT

    src = (HXC_ROOT / "HxCFloppyEmulator_software/sources/gui/control_server.cxx").read_text()
    forbidden = [
        "libusbhxcfe_",
        "hxcfe_createFile",
        "hxcfe_writeFile",
        "hxcfe_deleteFile",
        "hxcfe_createDir",
        "hxcfe_removeDir",
        "hxcfe_floppyExport",
        "hxcfe_imgExport",
        "fdrawcmd",
        "hxcfe_writeSectorData",
        "hxcfe_floppySectorBySectorCopy",
    ]
    found = [f for f in forbidden if f in src]
    assert not found, found
