# Copyright (C) 2026 contributors to the jraiford1/HxCFloppyEmulator fork
# SPDX-License-Identifier: GPL-3.0-or-later
"""MCP tools for driving the HxC Floppy Emulator GUI.

Every tool is read only with respect to disks: nothing here can reach a
floppy drive, the Greaseweazle, HxC's USB emulator, or write a disk image.
Host files are only created new (screenshots, extracted files), never
overwritten, and never inside the protected folders (software/images by
default).
"""

from __future__ import annotations

import time
from pathlib import Path
from typing import Literal

from mcp.server.mcpserver import Image, MCPServer
from mcp.server.mcpserver.exceptions import ToolError

from hxc_mcp.app import ApiError, HxcApp

INSTRUCTIONS = """\
Drives the HxC Floppy Emulator GUI (a fork built in hxc/) so you can inspect
flux reads and disk images the way a person would in its track analyzer.
Start with hxc_status (it starts the app if needed), then hxc_open a file
(.scp, .hfe, .img, ...). hxc_view / hxc_zoom move the analyzer; hxc_track,
hxc_summary and hxc_histogram read back what it decodes; hxc_screenshot shows
you the window. Nothing here can write to a disk or touch a drive.
Opening a large .scp flux read takes about 20 seconds.
"""

mcp = MCPServer("hxc", instructions=INSTRUCTIONS)
app = HxcApp()


def _call(method: str, route: str, **params) -> dict:
    try:
        return app.call(method, route, **params)
    except ApiError as e:
        raise ToolError(str(e)) from None


@mcp.tool()
def hxc_status() -> dict:
    """Start the HxC GUI if it is not running, and report its version, pid and the loaded image."""
    return _call("GET", "/status")


@mcp.tool()
def hxc_open(path: str) -> dict:
    """Open a flux read or disk image (.scp, .hfe, .img, .imd, ...) in the GUI, read only.

    path must be absolute. A large .scp takes about 20 s to decode. If loading fails the
    previously loaded image stays."""
    return _call("POST", "/open", path=path)


@mcp.tool()
def hxc_view(
    track: int | None = None,
    side: int | None = None,
    mode: str | None = None,
    x_time_us: float | None = None,
    x_offset_pct: float | None = None,
    y_time_us: float | None = None,
    analyzers: list[str] | None = None,
) -> dict:
    """Get or set the track analyzer view. With no arguments, just report it.

    mode: track, stream, stream_fat, disk, disk_35, disk_525_96, disk_525_48, disk_8
    (or a view name or index). x_time_us is the width of the window in microseconds
    (track/stream views), x_offset_pct where it starts as a percentage of the track.
    analyzers: the decoders to enable, e.g. ["iso_mfm", "iso_fm", "amiga_mfm"]."""
    params = dict(track=track, side=side, mode=mode, x_time_us=x_time_us,
                  x_offset_pct=x_offset_pct, y_time_us=y_time_us, analyzers=analyzers)
    if all(v is None for v in params.values()):
        return _call("GET", "/view")
    return _call("POST", "/view", show=True, **params)


@mcp.tool()
def hxc_zoom(track: int | None = None, side: int | None = None, sector: int | None = None, reset: bool = False) -> dict:
    """Zoom the track view to a whole track, or to one sector on it (by sector ID).

    reset=true goes back to the full-width view."""
    if reset:
        return _call("POST", "/zoom", reset=True)
    return _call("POST", "/zoom", track=track, side=side, sector=sector)


@mcp.tool()
def hxc_track(track: int, side: int) -> dict:
    """Decode one track: each sector's ID (C/H/S/size), header and data CRC state, position,
    plus the track's bitrate, RPM, length and whether it has flux. bad_sectors lists IDs whose
    data could not be read cleanly."""
    return _call("GET", "/track", track=track, side=side)


@mcp.tool()
def hxc_summary() -> dict:
    """Per-side totals of sectors found and bad sectors over the whole disk, as the disk view counts them."""
    return _call("GET", "/summary")


@mcp.tool()
def hxc_histogram(track: int, side: int, bin_ns: int = 50) -> dict:
    """Flux pulse-length histogram for a track of a flux read (.scp etc.), with its peaks in ns.

    For HD MFM the peaks sit near 2000, 3000 and 4000 ns; for DD MFM near 4000, 6000, 8000."""
    return _call("GET", "/histogram", track=track, side=side, bin_ns=bin_ns)


@mcp.tool()
def hxc_screenshot(path: str | None = None, what: Literal["window", "view"] = "window") -> list:
    """Take a screenshot of the track analyzer, returned as an image and saved as a PNG.

    what=window: the whole analyzer window with its controls; what=view: just the graphic.
    path: an absolute .png path to create (never overwritten); default is a timestamped file
    in hxc/claude/out/."""
    if path is None:
        app.outdir.mkdir(parents=True, exist_ok=True)
        stamp = time.strftime("%Y%m%d-%H%M%S")
        path = str(app.outdir / f"hxc-{stamp}-{what}.png")
        n = 1
        while Path(path).exists():
            path = str(app.outdir / f"hxc-{stamp}-{what}-{n}.png")
            n += 1
    info = _call("POST", "/screenshot", path=path, what=what)
    import json

    return [json.dumps(info, indent=2), Image(path=info["path"])]


@mcp.tool()
def hxc_fs_list(path: str = "/", recursive: bool = False) -> dict:
    """List a directory of the file system on the loaded image (FAT12 or AmigaDOS).

    Names come from the image: entries with unsafe_name=true (/, \\, .., control characters)
    are never used as host paths. With recursive, truncated/notes say which folders were not
    descended (directory loops, unsafe names, more than 16 levels)."""
    return _call("GET", "/fs/list", path=path, recursive=recursive)


@mcp.tool()
def hxc_fs_extract(path: str, dest: str) -> dict:
    """Copy a file or a whole directory out of the loaded image to a new host path.

    dest must be absolute, must not exist, and must not be inside a protected folder
    (software/images, the archive). The image itself is never changed. For a folder, what can
    be read is extracted; skipped lists every entry left out and why (unreadable, unsafe name,
    loop), and complete is false if anything was skipped."""
    return _call("POST", "/fs/extract", path=path, dest=dest)


@mcp.tool()
def hxc_quit() -> dict:
    """Close the HxC GUI this server started (or re-attached to)."""
    return app.quit()


def main() -> None:
    mcp.run()


if __name__ == "__main__":
    main()
