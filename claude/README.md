# Driving the HxC GUI from Claude

This fork (`jraiford1/HxCFloppyEmulator`, branch `claude/control-api`) adds a small
local control API to the HxC Floppy Emulator GUI, and an MCP server so Claude can
drive the running app: open flux reads and images, move the track analyzer, read
back what it decodes, take screenshots, and copy files out of an image.

It is read only with respect to disks. No route or tool can reach a floppy drive,
the Greaseweazle, HxC's USB emulator, the floppy dump window, an image export or
save, or any file-system write. Host files are only ever created new (screenshots,
extracted files), never overwritten, and never inside protected folders
(`software/images/`, the archive, by default).

The base is the upstream release `HxCFloppyEmulator_V2_16_13_1`. Upstream code is
touched in four places only (20 lines): a render counter in `main.h`, its increment
in the analyzer's render thread, the server start-up call in `main_gui.cxx`, and the
build rule in the GUI Makefile. Everything else is new: `control_server.cxx/.h` and
this `claude/` folder.

## Build

Needs Xcode (or its command line tools), `make` and `wget`. Upstream's build
downloads FLTK 1.4.2 from FLTK's GitHub release and checks its MD5.

```bash
cd hxc/build && make -j8 && ./maccreatebundle HXCSOFT
```

That gives `hxc/build/HxCFloppyEmulator.app` (universal, arm64 + x86_64, ad-hoc
signed) and the CLI in `hxc/build/hxcfe_cmdline/`. A full build takes about 25 s;
a rebuild about 20 s, most of it upstream's FLTK copy step and the DMG.

## Run

Started normally (Finder, `open`), the app is exactly upstream's: no server. The
control server starts only when these are set in its environment:

| Variable | Meaning |
|---|---|
| `HXC_CONTROL_PORT` | TCP port on 127.0.0.1; `0` picks a free one |
| `HXC_CONTROL_TOKEN` | Shared secret, at least 16 characters; every request sends it as `X-HxC-Token` |
| `HXC_CONTROL_READYFILE` | Optional: the app writes `{"host","port","pid","api"}` here once listening |
| `HXC_CONTROL_PROTECT` | Optional: `:`-separated folders the app will never write into |
| `HXC_CONTROL_FS_TIMEOUT_MS` | Optional: time limit for a file-system request, default 20000 |

The MCP server sets all of these itself; you don't normally start the app by hand.
The app logs each request with a timestamp and its duration to stderr (the MCP
server sends that to `~/Library/Application Support/hxc-control/app.log`).

## The MCP server

Python, in `hxc/claude/hxc_mcp/`, run with uv. It is registered for the
Greaseweazle project (local scope, so it is private to this Mac and this folder):

```bash
claude mcp add -s local hxc -- uv run -q --frozen --directory "/Users/jon/Claude Projects/Greaseweazle/hxc/claude" python -m hxc_mcp
```

Sessions in the Greaseweazle folder see it as `hxc` (start a new session after
registering). The first tool call starts the GUI on screen; it stays open between
calls, and a restarted MCP server re-attaches to it through
`~/Library/Application Support/hxc-control/state.json` (mode 600: it holds the token).

| Tool | Does |
|---|---|
| `hxc_status` | Starts the app if needed; version, pid, loaded image |
| `hxc_open(path)` | Opens a `.scp`, `.hfe`, `.img`, ... read only. A big `.scp` takes ~20 s |
| `hxc_view(track, side, mode, x_time_us, x_offset_pct, y_time_us, analyzers)` | Gets or sets the analyzer view. Modes: `track`, `stream`, `stream_fat`, `disk`, `disk_35`, `disk_525_96`, `disk_525_48`, `disk_8` |
| `hxc_zoom(track, side, sector, reset)` | Zooms the track view to a whole track or one sector |
| `hxc_track(track, side)` | Each sector's ID (C/H/S/size), header/data CRC state, position in µs; bitrate, RPM, length; `bad_sectors` |
| `hxc_summary()` | Per-side sector and bad-sector counts, as the disk view counts them |
| `hxc_histogram(track, side, bin_ns)` | Flux pulse-length histogram and its peaks (flux images only) |
| `hxc_screenshot(path, what)` | PNG of the analyzer window (`window`) or just its graphic (`view`), returned as an image; default path `hxc/claude/out/` |
| `hxc_fs_list(path, recursive)` | Lists the FAT12 / AmigaDOS file system on the image. Each entry has `unsafe_name`; `truncated` and `notes` say what a recursive listing did not descend into |
| `hxc_fs_extract(path, dest)` | Copies a file or folder out to a new host path. A folder extracts what it can: `skipped` lists each entry left out and why, `complete` is false if any was |
| `hxc_quit()` | Closes the app |

Environment overrides for the MCP server: `HXC_APP` (app binary), `HXC_MCP_STATE`,
`HXC_MCP_OUTDIR`, `HXC_MCP_PROTECT` (default `software/images`).

Example, the acceptance check on the practice disk:

1. `hxc_open("/Users/jon/Claude Projects/Greaseweazle/software/rehearsal/ibm1200/practice1_full_read.scp")`
2. `hxc_view(track=0, side=0, mode="track")`
3. `hxc_track(0, 0)`: `bad_sectors` is `[4, 13]` (13 fails on the single revolution HxC decodes)
4. `hxc_zoom(track=0, side=0, sector=4)`, then `hxc_screenshot()`
5. `hxc_summary()`: side 0 has 30 sectors, 2 bad; side 1 has 30, none bad, the same as the
   disk view prints

## The control API

HTTP/1.1 on 127.0.0.1, one request at a time, parameters in the query string, JSON out
(`{"ok": true, ...}` or `{"ok": false, "error": "..."}`). Actions are `POST`, reads `GET`.

| Route | |
|---|---|
| `GET /status` | app, version, api, pid, routes, loading, loaded |
| `POST /open?path=` | 400 relative, 404 missing, 422 not loadable (the current image stays) |
| `GET /view`, `POST /view?track=&side=&mode=&x_time_us=&x_offset_pct=&y_time_us=&analyzers=&show=` | waits until the analyzer has redrawn |
| `POST /zoom?track=&side=[&sector=]`, `POST /zoom?reset=1` | |
| `GET /track?track=&side=` | |
| `GET /summary` | |
| `GET /histogram?track=&side=&bin_ns=` | 409 if the track has no flux |
| `POST /screenshot?path=&what=window\|view` | 409 if the file exists, 403 if protected |
| `GET /fs/list?path=&recursive=` | entries carry `unsafe_name`; `truncated` + `notes` for loops, unsafe or too-deep folders |
| `POST /fs/extract?path=&dest=` | 409 if dest exists, 403 if protected; for a folder, per-entry `skipped` and `complete` |
| `POST /quit` | |

Requests without the right token get 401; unknown routes 404; a known route with the
wrong method 405. The server only accepts loopback connections.

Names and structures inside an image are untrusted. The file-system routes:

- flag a name as unsafe if it is empty, `.` or `..`, or contains `/`, `\`, NUL or a control
  character, and never use it as a host path component;
- check that every extracted path, once resolved, is inside `dest` and outside the
  protected folders;
- never descend into a folder whose contents repeat a parent's (a directory loop), one with
  an unsafe name, or deeper than 16 levels, and stop at 20000 entries;
- extract a folder file by file: an unreadable file is skipped and reported, and is never
  left half-written; a file that reads short of its directory size is an error;
- stop reading a directory when an entry name repeats (the reader has gone round a looping
  cluster chain) and say so in `notes`;
- run on a worker thread with a time limit (`HXC_CONTROL_FS_TIMEOUT_MS`, default 20 s):
  libhxcfe's reader can spin forever on some corrupt chains (W31) and that call can't be
  interrupted, so a stuck request gets a 504, further file-system requests get a 503 until
  the app is restarted, and the image it was reading is kept in memory instead of freed;
- refuse (409) while HxC's own disk browser window is open, since it shares the same global
  file-system state;
- clean up after a failed mount (each one used to leak about 2.6 MB).

`/summary` always counts in the "Dummy disk" layout, so the answer doesn't depend on the
disk type the viewer shows (a physical type the image doesn't fit counts nothing).

Two things in upstream code the server works around:

- On macOS `hxc_setevent()` is a bare condition-variable signal, not a latched event,
  so a wake-up sent while the render thread is busy is lost. Upstream can leave
  `updating` stuck at 1 after start-up until someone moves a slider. The server
  re-signals while it waits for a render.
- FLTK's own PNG writer needs FLTK's bundled libpng, which upstream's FLTK build
  does not compile, so screenshots use a small PNG encoder on the system zlib.

## Tests

Test-driven: the suites in `claude/tests/` were written first and run red against
the unmodified app (81 tests: 75 "control server did not start", 1 "control_server.cxx
missing", 5 "No module named hxc_mcp.__main__"), then the code was written to make them
pass. The same for the later hardening (`test_api_fs_hardening.py`, from the W12/W26
reviews): crafted FAT12 images with a long name `../ESC.TXT`, a file whose size runs
past its clusters, and a folder that contains itself, plus a summary taken with the
viewer on a disk type the image doesn't fit; 6 red, then 6 green. Then five more from the
FAT review: a folder whose cluster chain loops back on itself (red: 20000 repeated
entries), one that loops with no live entries (red: the request hung), 300 failed mounts
(red: 793 MB leaked), plus a short single-file read and a blank name, which the previous
fix already handled. The tests drive the
real built app (windows appear on screen while they run).

```bash
cd hxc/claude && uv run pytest
```

Fixtures (read only, from `software/rehearsal/ibm1200/`): the practice flux read, and
`test.img` with the `src/` files it was built from (copied to a temp folder first).
The `.hfe` is made from that copy with the CLI.

## Timings (this Mac, 2026-11-27)

| Step | Time |
|---|---|
| Full build, universal | 24 s |
| Rebuild + bundle | 18-25 s |
| Opening the practice `.scp` (67 MB, 3 revolutions) | 19 s: 18.1 s is libhxcfe decoding the flux (the CLI takes the same), 0.9 s the analyzer redraw |
| View change / zoom | 0.06-0.9 s (disk views are the slow end) |
| `track` read-back | 3 ms |
| `summary` (whole-disk decode) | 0.85 s |
| Screenshot | 20-40 ms |
| API test suite | 67 s, 57 s of it three `.scp` opens (up to 7 min when the Mac is busy) |
| Idle GUI with an image shown | ~30% of a core: upstream redraws the analyzer at 10 Hz |

The `.scp` decode is single-threaded CPU work and swings with load: 18 s on a quiet Mac,
27-90 s during busy test runs, mostly in a long-running app. A clean repro (open an image,
show the track view, list files, then open the `.scp`) took 20 s, so it wasn't pinned to
this code. One suspect for later: upstream's log callback takes the global FLTK lock for
each of the loader's ~1000 log lines.
| MCP test suite | 25 s |
