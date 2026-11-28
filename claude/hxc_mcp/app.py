# Copyright (C) 2026 contributors to the jraiford1/HxCFloppyEmulator fork
# SPDX-License-Identifier: GPL-3.0-or-later
"""Launching, finding and talking to the HxC GUI's control API.

The GUI only listens when started with HXC_CONTROL_PORT and HXC_CONTROL_TOKEN.
This module starts it that way, records {pid, port, token} in a private state
file so a restarted MCP server can re-attach to the same window, and wraps the
HTTP calls.
"""

from __future__ import annotations

import json
import os
import secrets
import subprocess
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

HXC_ROOT = Path(__file__).resolve().parents[2]
PROJECT_ROOT = HXC_ROOT.parent

DEFAULT_APP = HXC_ROOT / "build/HxCFloppyEmulator.app/Contents/MacOS/HxCFloppyEmulator"
DEFAULT_STATE = Path.home() / "Library/Application Support/hxc-control/state.json"
DEFAULT_PROTECT = PROJECT_ROOT / "software/images"
DEFAULT_OUTDIR = HXC_ROOT / "claude/out"

READY_TIMEOUT = 30
CALL_TIMEOUT = 600  # opening a big flux read takes ~20 s; a full disk render longer


class ApiError(Exception):
    def __init__(self, status: int, message: str):
        super().__init__(f"HTTP {status}: {message}")
        self.status = status
        self.message = message


def _env_path(name: str, default: Path) -> Path:
    v = os.environ.get(name)
    return Path(v) if v else default


def _pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


class HxcApp:
    def __init__(self) -> None:
        self.app = _env_path("HXC_APP", DEFAULT_APP)
        self.state_file = _env_path("HXC_MCP_STATE", DEFAULT_STATE)
        self.outdir = _env_path("HXC_MCP_OUTDIR", DEFAULT_OUTDIR)
        protect = os.environ.get("HXC_MCP_PROTECT")
        self.protect = [p for p in protect.split(":") if p] if protect else [str(DEFAULT_PROTECT)]
        self.port: int | None = None
        self.token: str | None = None
        self.pid: int | None = None
        self.proc: subprocess.Popen | None = None

    # -- HTTP -----------------------------------------------------------------

    def _request(self, method: str, route: str, params: dict, timeout: float = CALL_TIMEOUT) -> dict:
        clean = {}
        for k, v in params.items():
            if v is None:
                continue
            if isinstance(v, bool):
                v = "true" if v else "false"
            elif isinstance(v, (list, tuple)):
                v = ",".join(str(x) for x in v)
            clean[k] = v
        query = urllib.parse.urlencode(clean)
        url = f"http://127.0.0.1:{self.port}{route}" + (f"?{query}" if query else "")
        req = urllib.request.Request(url, method=method, data=b"" if method == "POST" else None)
        req.add_header("X-HxC-Token", self.token or "")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return json.loads(resp.read() or b"{}")
        except urllib.error.HTTPError as e:
            raw = e.read()
            try:
                body = json.loads(raw or b"{}")
                msg = body.get("error") or raw.decode("utf-8", "replace")
            except ValueError:
                msg = raw.decode("utf-8", "replace")
            raise ApiError(e.code, msg) from None

    def call(self, method: str, route: str, **params) -> dict:
        self.ensure()
        body = self._request(method, route, params)
        body.pop("ok", None)
        return body

    # -- lifecycle ------------------------------------------------------------

    def running(self) -> bool:
        return self.pid is not None and _pid_alive(self.pid)

    def ensure(self) -> None:
        """Make sure an app we can drive is running: ours, a recorded one, or a new one."""
        if self.running() and self._ping():
            return
        if self._attach_from_state():
            return
        self._launch()

    def _ping(self) -> bool:
        try:
            st = self._request("GET", "/status", {}, timeout=5)
            return st.get("pid") == self.pid
        except Exception:
            return False

    def _attach_from_state(self) -> bool:
        try:
            st = json.loads(self.state_file.read_text())
        except (OSError, ValueError):
            return False
        self.port, self.token, self.pid = st.get("port"), st.get("token"), st.get("pid")
        if self.pid and _pid_alive(self.pid) and self._ping():
            return True
        self.port = self.token = self.pid = None
        return False

    def _write_state(self) -> None:
        self.state_file.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.state_file.with_suffix(".tmp")
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            json.dump({"pid": self.pid, "port": self.port, "token": self.token, "app": str(self.app)}, f)
        os.replace(tmp, self.state_file)

    def _launch(self) -> None:
        if not self.app.exists():
            raise ApiError(0, f"HxC app not built: {self.app} (see hxc/readme.md)")
        token = secrets.token_hex(16)
        readydir = Path(tempfile.mkdtemp(prefix="hxc-ready-"))
        ready = readydir / "ready.json"
        env = dict(os.environ)
        env.update(
            HXC_CONTROL_PORT="0",
            HXC_CONTROL_TOKEN=token,
            HXC_CONTROL_READYFILE=str(ready),
            HXC_CONTROL_PROTECT=":".join(self.protect),
        )
        self.state_file.parent.mkdir(parents=True, exist_ok=True)
        log = open(self.state_file.parent / "app.log", "ab")
        self.proc = subprocess.Popen(
            [str(self.app)], env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        deadline = time.time() + READY_TIMEOUT
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise ApiError(0, f"HxC app exited at start (code {self.proc.returncode}); see {log.name}")
            if ready.exists():
                try:
                    info = json.loads(ready.read_text())
                    break
                except ValueError:
                    pass
            time.sleep(0.05)
        else:
            self.proc.kill()
            raise ApiError(0, "HxC app did not start its control server in time")
        try:
            ready.unlink()
            readydir.rmdir()
        except OSError:
            pass
        self.port, self.token, self.pid = info["port"], token, info["pid"]
        self._write_state()

    def quit(self) -> dict:
        if not self.running() and not self._attach_from_state():
            self._forget()
            return {"was_running": False}
        pid = self.pid
        try:
            self._request("POST", "/quit", {}, timeout=10)
        except Exception:
            pass
        deadline = time.time() + 10
        while time.time() < deadline and _pid_alive(pid):
            if self.proc is not None:
                self.proc.poll()
            time.sleep(0.05)
        if _pid_alive(pid):
            os.kill(pid, 15)
        if self.proc is not None:
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                pass
        self._forget()
        return {"was_running": True, "pid": pid}

    def _forget(self) -> None:
        self.port = self.token = self.pid = None
        self.proc = None
        try:
            self.state_file.unlink()
        except FileNotFoundError:
            pass
