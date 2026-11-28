"""The MCP server: tools Claude uses to drive the GUI. Each test starts the MCP
server over stdio, as Claude Code does; the server launches its own app."""

import json
import os
import sys
from contextlib import asynccontextmanager
from pathlib import Path

import anyio
import pytest
from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client

from conftest import APP_BIN, HXC_ROOT, IMG_FILES, SCP

pytestmark = pytest.mark.anyio

EXPECTED_TOOLS = {
    "hxc_status",
    "hxc_open",
    "hxc_view",
    "hxc_zoom",
    "hxc_track",
    "hxc_summary",
    "hxc_histogram",
    "hxc_screenshot",
    "hxc_fs_list",
    "hxc_fs_extract",
    "hxc_quit",
}
FORBIDDEN_WORDS = ("write", "usb", "erase", "format", "dump", "emulat", "delete", "save")


@pytest.fixture
def anyio_backend():
    return "asyncio"


@asynccontextmanager
async def mcp_session(tmp_path, protected):
    env = dict(os.environ)
    env.update(
        HXC_APP=str(APP_BIN),
        HXC_MCP_STATE=str(tmp_path / "state.json"),
        HXC_MCP_PROTECT=str(protected),
        HXC_MCP_OUTDIR=str(tmp_path / "out"),
    )
    params = StdioServerParameters(
        command=sys.executable, args=["-m", "hxc_mcp"], env=env, cwd=str(HXC_ROOT / "claude")
    )
    async with stdio_client(params) as (read, write):
        async with ClientSession(read, write) as session:
            with anyio.fail_after(30):
                await session.initialize()
            try:
                yield session
            finally:
                await session.call_tool("hxc_quit", {})


async def call(session, tool, **args):
    res = await session.call_tool(tool, args)
    assert not res.is_error, (tool, args, res.content)
    texts = [c.text for c in res.content if c.type == "text"]
    return json.loads(texts[0]), res


@pytest.fixture
def protected(tmp_path):
    d = tmp_path / "archive"
    d.mkdir()
    return d


async def test_tools_are_the_read_only_set(tmp_path, protected):
    async with mcp_session(tmp_path, protected) as s:
        tools = (await s.list_tools()).tools
        names = {t.name for t in tools}
        assert names == EXPECTED_TOOLS
        for t in tools:
            text = (t.name + " " + (t.description or "")).lower()
            assert t.description, t.name
            for word in FORBIDDEN_WORDS:
                assert word not in t.name.lower(), (t.name, word)


async def test_acceptance_practice_disk(tmp_path, protected):
    """Open the practice read, go to track 0 side 0, find sector 4 bad, take a screenshot."""
    async with mcp_session(tmp_path, protected) as s:
        st, _ = await call(s, "hxc_status")
        assert st["app"] == "HxCFloppyEmulator"

        opened, _ = await call(s, "hxc_open", path=str(SCP))
        assert opened["loaded"]["tracks"] == 80

        view, _ = await call(s, "hxc_view", track=0, side=0, mode="track")
        assert (view["track"], view["side"], view["mode"]["index"]) == (0, 0, 0)

        track, _ = await call(s, "hxc_track", track=0, side=0)
        assert 4 in track["bad_sectors"]
        assert {x["id"]: x for x in track["sectors"]}[4]["bad"] is True

        z, _ = await call(s, "hxc_zoom", track=0, side=0, sector=4)
        assert z["sector"]["start_us"] >= z["window"]["start_us"]

        shot, res = await call(s, "hxc_screenshot")
        p = Path(shot["path"])
        assert p.exists() and p.read_bytes()[:8] == b"\x89PNG\r\n\x1a\n"
        assert p.parent == tmp_path / "out"
        images = [c for c in res.content if c.type == "image"]
        assert images and images[0].mime_type == "image/png"

        summ, _ = await call(s, "hxc_summary")
        sides = {x["side"]: (x["sectors"], x["bad"]) for x in summ["sides"]}
        assert sides == {0: (30, 2), 1: (30, 0)}

        hist, _ = await call(s, "hxc_histogram", track=0, side=0)
        assert hist["pulses"] > 10_000


async def test_files_list_and_extract(tmp_path, protected):
    import shutil

    from conftest import IMG_SRC

    img = tmp_path / "test.img"
    shutil.copyfile(IMG_SRC, img)
    async with mcp_session(tmp_path, protected) as s:
        await call(s, "hxc_open", path=str(img))
        listing, _ = await call(s, "hxc_fs_list", path="/", recursive=True)
        paths = {e["path"] for e in listing["entries"]}
        assert "/SUBDIR/SMALL.TXT" in paths
        dest = tmp_path / "files" / "SMALL.TXT"
        out, _ = await call(s, "hxc_fs_extract", path="/SUBDIR/SMALL.TXT", dest=str(dest))
        assert dest.read_bytes() == (IMG_FILES / "SUBDIR/SMALL.TXT").read_bytes()


async def test_errors_come_back_as_tool_errors(tmp_path, protected):
    async with mcp_session(tmp_path, protected) as s:
        res = await s.call_tool("hxc_open", {"path": "relative.scp"})
        assert res.is_error
        res = await s.call_tool("hxc_screenshot", {"path": str(protected / "x.png")})
        assert res.is_error
        assert list(protected.iterdir()) == []


async def test_quit_stops_the_app(tmp_path, protected):
    async with mcp_session(tmp_path, protected) as s:
        st, _ = await call(s, "hxc_status")
        pid = st["pid"]
        await call(s, "hxc_quit")
        import time

        for _ in range(50):
            try:
                os.kill(pid, 0)
            except ProcessLookupError:
                break
            time.sleep(0.1)
        else:
            pytest.fail("app still running after hxc_quit")
        assert not (tmp_path / "state.json").exists()
