"""Reading back what the analyzer sees: sectors, CRCs, side summary, bitrate,
flux histogram. The expected values are HxC's own (W10's check): side 0 has 30
sectors with 2 bad, side 1 has 30 with none bad, and sector 4 of track 0 side 0
is unreadable."""

import pytest


def test_track0_side0_sector4_bad(scp_loaded):
    t = scp_loaded.ok("GET", "/track", track=0, side=0)
    assert (t["track"], t["side"]) == (0, 0)
    ids = sorted({s["id"] for s in t["sectors"]})
    assert ids == list(range(1, 16)), ids
    by_id = {s["id"]: s for s in t["sectors"]}
    s4 = by_id[4]
    assert s4["bad"] is True
    assert s4["data_crc_ok"] is False or s4["has_data"] is False
    assert 4 in t["bad_sectors"]
    for sid in (1, 2, 3, 5, 6):
        assert by_id[sid]["bad"] is False, by_id[sid]
        assert by_id[sid]["header_crc_ok"] is True
        assert by_id[sid]["data_crc_ok"] is True


def test_sector_fields(scp_loaded):
    s = scp_loaded.ok("GET", "/track", track=0, side=0)["sectors"][0]
    for key in (
        "id", "cylinder", "head", "size", "size_id", "encoding", "header_crc_ok", "data_crc_ok",
        "has_data", "bad", "header_crc", "data_crc", "start_cell", "end_cell", "start_us", "end_us",
    ):
        assert key in s, key
    assert s["cylinder"] == 0 and s["head"] == 0 and s["size"] == 512
    assert s["encoding"] == "ISO MFM"
    assert s["end_us"] > s["start_us"]


def test_track0_side1_all_good(scp_loaded):
    t = scp_loaded.ok("GET", "/track", track=0, side=1)
    assert len({s["id"] for s in t["sectors"]}) == 15
    assert t["bad_sectors"] == []


def test_blank_track_has_no_sectors(scp_loaded):
    t = scp_loaded.ok("GET", "/track", track=2, side=0)
    assert t["sectors"] == []


def test_track_timing_fields(scp_loaded):
    t = scp_loaded.ok("GET", "/track", track=0, side=0)
    assert t["has_stream"] is True
    assert 355 <= t["rpm"] <= 365 or t["rpm"] == 0 or t["rpm"] == 300
    assert t["length_cells"] > 0
    # 5.25-inch HD at 360 rpm: one revolution is about 166.7 ms
    assert 150_000 < t["duration_us"] < 600_000
    assert t["bitrate_variable"] in (True, False)
    assert 400_000 < t["mean_bitrate"] < 600_000


def test_side_summary_matches_hxc(scp_loaded):
    s = scp_loaded.ok("GET", "/summary")
    sides = {x["side"]: x for x in s["sides"]}
    assert (sides[0]["sectors"], sides[0]["bad"]) == (30, 2)
    assert (sides[1]["sectors"], sides[1]["bad"]) == (30, 0)
    assert s["tracks"] == 80


def test_histogram_shows_mfm_peaks(scp_loaded):
    h = scp_loaded.ok("GET", "/histogram", track=0, side=0, bin_ns=50)
    assert h["pulses"] > 10_000
    assert h["bin_ns"] == 50
    assert all(len(b) == 2 for b in h["bins"])
    peaks = h["peaks_ns"]
    # HD MFM at 500 kbit/s: flux gaps of 2, 3 and 4 microseconds
    for expected in (2000, 3000, 4000):
        assert any(abs(p - expected) <= 250 for p in peaks), (expected, peaks)


def test_histogram_needs_flux(img_loaded):
    status, body = img_loaded.get("/histogram", track=0, side=0)
    assert status == 409 and body["ok"] is False


def test_img_bitrate(img_loaded):
    t = img_loaded.ok("GET", "/track", track=0, side=0)
    assert t["has_stream"] is False
    assert t["bitrate"] == 500000
    assert t["bitrate_variable"] is False
    assert len(t["sectors"]) == 15 and t["bad_sectors"] == []


@pytest.mark.parametrize("params", [{"track": 99, "side": 0}, {"track": 0, "side": 5}, {}])
def test_track_bad_args(scp_loaded, params):
    status, body = scp_loaded.get("/track", **params)
    assert status == 400 and body["ok"] is False
