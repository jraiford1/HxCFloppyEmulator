"""Driving the track analyzer window: side, track, view mode, time scale, zoom."""

import pytest

MODE_NAMES = [
    "Track view",
    "Stream view",
    "Stream view (Fat pixels)",
    "Dummy disk",
    '3"1/2 135 TPI',
    '5"1/4 96 TPI',
    '5"1/4 48 TPI',
    '8" 48 TPI',
]


def test_view_state_shape(scp_loaded):
    v = scp_loaded.ok("GET", "/view")
    assert v["modes"] == MODE_NAMES
    for key in ("track", "side", "mode", "x_time_us", "x_offset_pct", "y_time_us", "analyzers", "shown", "size"):
        assert key in v, key
    assert v["mode"]["name"] == MODE_NAMES[v["mode"]["index"]]
    assert v["analyzers"]["iso_mfm"] is True
    assert v["size"]["width"] > 100 and v["size"]["height"] > 100


def test_set_track_side_mode(scp_loaded):
    v = scp_loaded.ok("POST", "/view", track=0, side=0, mode="track", show=True)
    assert (v["track"], v["side"], v["mode"]["index"]) == (0, 0, 0)
    assert v["shown"] is True
    assert v["rendered"] is True
    v = scp_loaded.ok("GET", "/view")
    assert (v["track"], v["side"], v["mode"]["name"]) == (0, 0, "Track view")

    v = scp_loaded.ok("POST", "/view", track=40, side=1)
    assert (v["track"], v["side"]) == (40, 1)


@pytest.mark.parametrize(
    "mode,index",
    [("track", 0), ("stream", 1), ("stream_fat", 2), ("disk", 3), ("disk_525_96", 5), ("5\"1/4 96 TPI", 5), ("4", 4)],
)
def test_mode_by_alias_name_or_index(scp_loaded, mode, index):
    v = scp_loaded.ok("POST", "/view", mode=mode)
    assert v["mode"]["index"] == index


def test_time_scale_and_offset(scp_loaded):
    v = scp_loaded.ok("POST", "/view", mode="track", track=0, side=0, x_time_us=20000, x_offset_pct=10)
    assert abs(v["x_time_us"] - 20000) <= 1
    assert abs(v["x_offset_pct"] - 10) < 0.01


@pytest.mark.parametrize(
    "params",
    [{"track": 200}, {"side": 2}, {"track": -1}, {"mode": "no-such-mode"}, {"x_offset_pct": 150}, {"track": "abc"}],
)
def test_bad_view_values_refused(scp_loaded, params):
    status, body = scp_loaded.post("/view", **params)
    assert status == 400 and body["ok"] is False


def test_analyzer_toggle(scp_loaded):
    v = scp_loaded.ok("POST", "/view", analyzers="iso_mfm,iso_fm")
    assert v["analyzers"]["iso_mfm"] is True and v["analyzers"]["amiga_mfm"] is False
    v = scp_loaded.ok("POST", "/view", analyzers="iso_mfm,iso_fm,amiga_mfm")
    assert v["analyzers"]["amiga_mfm"] is True


def test_zoom_to_sector(scp_loaded):
    sectors = {s["id"]: s for s in scp_loaded.ok("GET", "/track", track=0, side=0)["sectors"]}
    z = scp_loaded.ok("POST", "/zoom", track=0, side=0, sector=4)
    assert z["view"]["mode"]["index"] == 0
    assert (z["view"]["track"], z["view"]["side"]) == (0, 0)
    s, w = z["sector"], z["window"]
    assert abs(s["start_us"] - sectors[4]["start_us"]) < 1
    assert w["start_us"] <= s["start_us"] and w["end_us"] >= s["end_us"]
    sector_len = s["end_us"] - s["start_us"]
    assert (w["end_us"] - w["start_us"]) <= 3 * sector_len, "window should be zoomed to about the sector"


def test_zoom_to_track_shows_whole_track(scp_loaded):
    z = scp_loaded.ok("POST", "/zoom", track=40, side=1)
    assert (z["view"]["track"], z["view"]["side"], z["view"]["mode"]["index"]) == (40, 1, 0)
    assert z["window"]["start_us"] <= 0.5
    assert z["window"]["end_us"] >= z["track_duration_us"]


def test_zoom_missing_sector_is_404(scp_loaded):
    status, body = scp_loaded.post("/zoom", track=0, side=0, sector=99)
    assert status == 404 and body["ok"] is False


def test_zoom_reset(scp_loaded):
    scp_loaded.ok("POST", "/zoom", track=0, side=0, sector=4)
    z = scp_loaded.ok("POST", "/zoom", reset=True)
    assert z["view"]["x_offset_pct"] == 0
