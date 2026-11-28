"""Test harness for the HxC control API and its MCP server.

The tests drive the real, built GUI app. The harness has its own tiny HTTP
client (urllib) so it never depends on the code under test.

Fixtures used (all read only):
  - the practice flux read, software/rehearsal/ibm1200/practice1_full_read.scp
    (override with HXC_TEST_SCP)
  - the FAT12 image written to it, software/rehearsal/ibm1200/test.img, and the
    source files it was built from (src/); copied to a temp dir before use.
"""

import hashlib
import json
import os
import secrets
import shutil
import subprocess
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

import pytest

HXC_ROOT = Path(__file__).resolve().parents[2]
PROJECT_ROOT = HXC_ROOT.parent
APP_BIN = Path(
    os.environ.get(
        "HXC_APP",
        HXC_ROOT / "build/HxCFloppyEmulator.app/Contents/MacOS/HxCFloppyEmulator",
    )
)
HXCFE_CLI = HXC_ROOT / "build/hxcfe_cmdline/App/hxcfe"
REHEARSAL = PROJECT_ROOT / "software/rehearsal/ibm1200"
SCP = Path(os.environ.get("HXC_TEST_SCP", REHEARSAL / "practice1_full_read.scp"))
IMG_SRC = REHEARSAL / "test.img"
IMG_FILES = REHEARSAL / "src"

READY_TIMEOUT = 30
CALL_TIMEOUT = 180


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


class Api:
    """Minimal client for the control API: query parameters in, JSON out."""

    def __init__(self, base, token):
        self.base = base
        self.token = token

    def call(self, method, route, token=..., timeout=CALL_TIMEOUT, **params):
        query = urllib.parse.urlencode(
            {k: (str(v).lower() if isinstance(v, bool) else v) for k, v in params.items() if v is not None}
        )
        url = self.base + route + ("?" + query if query else "")
        req = urllib.request.Request(url, method=method, data=b"" if method == "POST" else None)
        tok = self.token if token is ... else token
        if tok is not None:
            req.add_header("X-HxC-Token", tok)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return resp.status, json.loads(resp.read() or b"{}")
        except urllib.error.HTTPError as e:
            body = e.read()
            try:
                return e.code, json.loads(body or b"{}")
            except ValueError:
                return e.code, {"raw": body.decode("latin-1")}

    def get(self, route, **params):
        return self.call("GET", route, **params)

    def post(self, route, **params):
        return self.call("POST", route, **params)

    def ok(self, method, route, **params):
        status, body = self.call(method, route, **params)
        assert status == 200, f"{method} {route} {params} -> {status} {body}"
        assert body.get("ok") is True, body
        return body


@pytest.fixture(scope="session")
def workdir(tmp_path_factory):
    return tmp_path_factory.mktemp("hxc")


@pytest.fixture(scope="session")
def protected_dir(workdir):
    """Stands in for software/images/: the app must refuse to write here."""
    d = workdir / "archive"
    d.mkdir()
    (d / "keep.txt").write_text("archive\n")
    return d


@pytest.fixture(scope="session")
def img_copy(workdir):
    dst = workdir / "test.img"
    shutil.copyfile(IMG_SRC, dst)
    return dst


@pytest.fixture(scope="session")
def hfe_copy(workdir, img_copy):
    dst = workdir / "test.hfe"
    subprocess.run(
        [str(HXCFE_CLI), f"-finput:{img_copy}", "-conv:HXC_HFE", f"-foutput:{dst}"],
        check=True,
        capture_output=True,
    )
    assert dst.exists()
    return dst


def launch_app(workdir, protected_dir, token):
    ready = workdir / f"ready-{secrets.token_hex(4)}.json"
    env = dict(os.environ)
    env.update(
        HXC_CONTROL_PORT="0",
        HXC_CONTROL_TOKEN=token,
        HXC_CONTROL_READYFILE=str(ready),
        HXC_CONTROL_PROTECT=str(protected_dir),
        HXC_CONTROL_FS_TIMEOUT_MS="5000",  # file-system reads give up after 5 s in tests
    )
    log = open(workdir / "app.log", "ab")
    proc = subprocess.Popen([str(APP_BIN)], env=env, stdout=log, stderr=subprocess.STDOUT)
    deadline = time.time() + READY_TIMEOUT
    while time.time() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"app exited early with {proc.returncode}")
        if ready.exists():
            try:
                info = json.loads(ready.read_text())
                return proc, info
            except ValueError:
                pass  # still being written
        time.sleep(0.1)
    proc.kill()
    raise RuntimeError(
        f"control server did not start: no ready file {ready.name} within {READY_TIMEOUT}s"
    )


@pytest.fixture(scope="session")
def app(workdir, protected_dir):
    token = secrets.token_hex(16)
    proc, info = launch_app(workdir, protected_dir, token)
    api = Api(f"http://127.0.0.1:{info['port']}", token)
    api.proc = proc
    api.info = info
    yield api
    if proc.poll() is None:
        try:
            api.post("/quit")
            proc.wait(10)
        except Exception:
            proc.kill()


@pytest.fixture
def scp_loaded(app):
    status = app.ok("GET", "/status")
    if not status.get("loaded") or status["loaded"]["path"] != str(SCP):
        app.ok("POST", "/open", path=str(SCP))
    return app


@pytest.fixture
def img_loaded(app, img_copy):
    status = app.ok("GET", "/status")
    if not status.get("loaded") or status["loaded"]["path"] != str(img_copy):
        app.ok("POST", "/open", path=str(img_copy))
    return app


def png_size(path):
    data = Path(path).read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", "not a PNG"
    w = int.from_bytes(data[16:20], "big")
    h = int.from_bytes(data[20:24], "big")
    return w, h
