#!/usr/bin/env python3
"""Cross-accelerator comparison report: frame rate, power, efficiency, thermals.

    tools/accel-compare-report.py logs/<session>.csv [more.csv ...]

Writes docs/reports/accel-compare/data.js — a single `const CMP = {...}` — next
to a hand-written index.html that renders every table from it. Same contract as
the ra6m5-report-* scripts: NOTHING in the page re-derives a number and nothing
is typed into it, so the prose can be checked against the data, and the script
regenerates byte-identical. Assert that after any change; it is the cheapest
regression test this has.

Conventions carried over from those scripts, each load-bearing:

  * Telemetry columns are resolved by SUFFIX, never by full name. A BDF moves
    across reboots (CLAUDE.md: DeepX and MemryX have swapped), so `_POW` is
    found under whichever address the startup note gives that card today.
  * Card identity comes from the log's OWN startup note, which is the only
    place a log records which address is which card.
  * A missing reading is JSON null, never 0. `0.0 fps` means "ran and produced
    nothing"; null means "no reading". Conflating them is how a card with no
    power sensor acquires a fabricated efficiency.
  * Per-card temperature is the MAX over that card's sensors, never the mean —
    the hottest die is what throttles.

MERGING SESSIONS. Later files win per (row, card) cell, so a re-run replaces an
earlier result rather than being averaged with it: the two are not repeats of
one measurement, they are a measurement and its replacement. Every cell records
which session it came from, so the page can show provenance per number.

THE SETTLING RULE, stated because it changes the numbers. A tread here is only
~20 s. The first samples of a run include model load and ramp, so for each
(row, card) this takes the rows where that run is `running`, drops the first
`RAMP_DROP`, and reports the MEDIAN of the last `SETTLE_N` samples. Median, not
max: a max reports the luckiest second, and on a short tread that is noise.
Not a mean either, because a load transient at the start of the window drags it.

WHY THE WATTS ARE NOT COMPARABLE ACROSS CARDS, and why the page says so loudly:
each figure is that card's own sensor measuring a different thing. Hailo's is
firmware-averaged chip power; MemryX's is its own on-module sensor; the
SAKURA-II's is its BMC reading the whole module's 3.3 V rail, which includes a
~7 W idle floor. No INA228 shunts were on the bus for these sessions, so there
is no common instrument to normalise them against. fps/W is therefore reported
PER CARD and the page refuses to rank on it.
"""

import csv
import json
import os
import re
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
OUT_DIR = os.path.join(REPO, "docs", "reports", "accel-compare")

RAMP_DROP = 3      # samples discarded at the start of every run
SETTLE_N = 8       # samples the reported median is taken over
MIN_SAMPLES = 2    # fewer settled samples than this and the cell is null

# Cards in Accel order, which is also the order every graph and legend uses.
CARDS = ["axelera", "deepx", "hailo", "memryx", "qualcomm", "sakura", "akida"]
CARD_LABEL = {
    "axelera": "Axelera Metis", "deepx": "DeepX M1", "hailo": "Hailo-8",
    "memryx": "MemryX MX3", "qualcomm": "Qualcomm NSP",
    "sakura": "EdgeCortix SAKURA-II", "akida": "BrainChip Akida",
}
# util.h's accent:: values, duplicated here exactly as csv-to-html-plot.py
# duplicates them: colour means one card, everywhere.
CARD_COLOR = {
    "axelera": "#D99A2B", "deepx": "#5B6FA8", "hailo": "#E8705A",
    "memryx": "#8FA37A", "qualcomm": "#9B6B9E", "sakura": "#C2A878",
    "akida": "#3F9C9A",
}

# The probe name each card's startup-note entry uses, which is what maps a
# card to the BDF its telemetry columns are prefixed with.
NOTE_NAME = {
    "axelera": "Axelera", "deepx": "DeepX", "hailo": "Hailo", "memryx": "MemryX",
    "qualcomm": "Qualcomm", "sakura": "Sakura", "akida": "Akida",
}

# Power lives under a different suffix depending on the probe that published
# it: the SAKURA-II BMC emits POWER, the Hailo and MemryX probes emit POW.
POWER_SUFFIXES = ("_POWER", "_POW")
# `_T<n>` is a temperature and `_C<n>` is a CORE CLOCK — they differ by one
# letter and sit side by side in the header. Matching `C\d` as a temperature
# reports DeepX at "1000 °C" and MemryX at "600 °C", which is its clock in MHz
# and looks almost plausible next to a real die reading. Keep these apart.
TEMP_RE = re.compile(r"_(TEMP|T_SAK|TS\d+|T\d+|BRD\d+)$")
CLOCK_RE = re.compile(r"_(CLK|C\d+)$")
TELEMETRY_EXCLUDE = re.compile(r"_(INA228|CTL|FAN|SYS|V3V3|I3V3)", re.I)


def fnum(s):
    """A CSV field as a float, or None. An empty field is a gap, never a 0."""
    if s is None:
        return None
    s = s.strip()
    if not s:
        return None
    try:
        v = float(s)
    except ValueError:
        return None
    return None if v != v else v          # NaN is a gap too


def median(xs):
    xs = sorted(xs)
    n = len(xs)
    if not n:
        return None
    return xs[n // 2] if n % 2 else (xs[n // 2 - 1] + xs[n // 2]) / 2.0


def catalog_kinds(want_artifact=None):
    """Display name -> 'model' | 'pipeline', read from config/models.conf.

    With `want_artifact` set to a vendor key (e.g. "sakura"), also returns
    display name -> that vendor's artifact name, which is what links a catalog
    row to a deployment directory in the partition measurement.

    Classified from the catalog rather than by guessing at the display string,
    so a pipeline whose name happens to carry no separator is still a pipeline.
    """
    path = os.environ.get("MB_BENCH_MODELS_CONFIG",
                          os.path.join(REPO, "config", "models.conf"))
    kinds, order, arts = {}, [], {}
    section = name = art = None

    def flush():
        if section and name:
            kinds[name] = section
            order.append(name)
            if art:
                arts[name] = art

    with open(path) as fh:
        for line in fh:
            line = line.split("#", 1)[0].strip()
            if line.startswith("[") and line.endswith("]"):
                flush()
                body = line[1:-1]
                section = ("model" if body.startswith("model:")
                           else "pipeline" if body.startswith("pipeline:") else None)
                name = art = None
            elif section and "=" in line:
                k, v = (x.strip() for x in line.split("=", 1))
                if k.lower() == "name":
                    name = v
                elif want_artifact and k.lower() == want_artifact:
                    art = v
    flush()
    return kinds, order, arts


def card_bdfs(note):
    """card -> BDF, from the log's own startup note. The only record of this.

    The `: \\d+ temp` anchor is load-bearing: a BDF contains colons, so a bare
    non-greedy `(\\S+?):` captures just `0000` and every telemetry column then
    fails to match by prefix — silently, leaving the card with no power and no
    temperature while its frame rate still reports fine.
    """
    out = {}
    for card, probe in NOTE_NAME.items():
        m = re.search(re.escape(probe) + r" @ (\S+?): \d+ temp", note or "")
        if m:
            out[card] = m.group(1)
    return out


def columns_for(fieldnames, bdf):
    """(power, [temps], [clocks]) for one card's BDF, matched by suffix."""
    power, temps, clocks = None, [], []
    for c in fieldnames:
        if not c.startswith(bdf + "_"):
            continue
        if TELEMETRY_EXCLUDE.search(c):
            continue
        if any(c.endswith(s) for s in POWER_SUFFIXES):
            if power is None:
                power = c
        elif TEMP_RE.search(c):
            temps.append(c)
        elif CLOCK_RE.search(c):
            clocks.append(c)
    return power, temps, clocks


def read_session(path):
    """One session -> {(row_name, card): cell}, plus session metadata."""
    with open(path, newline="") as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        return {}, None

    note = rows[0].get("message", "") or ""
    bdfs = card_bdfs(note)
    cols = {c: columns_for(rows[0].keys(), b) for c, b in bdfs.items()}
    session = os.path.basename(path)

    # Split into runs: a maximal stretch of one bench_model while running.
    runs, cur = [], None
    for r in rows:
        name = (r.get("bench_model") or "").strip().strip('"')
        state = (r.get("bench_state") or "").strip()
        if name and state == "running":
            if cur is None or cur["name"] != name:
                cur = {"name": name, "rows": []}
                runs.append(cur)
            cur["rows"].append(r)
        else:
            cur = None

    cells = {}
    for run in runs:
        body = run["rows"][RAMP_DROP:] or run["rows"][-1:]
        window = body[-SETTLE_N:]
        for card in bdfs:
            fps = [v for v in (fnum(r.get(card + "_fps")) for r in window) if v is not None]
            if len(fps) < MIN_SAMPLES:
                continue
            fps_med = median(fps)
            pcol, tcols, ccols = cols[card]
            watts = None
            if pcol:
                w = [v for v in (fnum(r.get(pcol)) for r in window) if v is not None]
                watts = median(w) if len(w) >= MIN_SAMPLES else None
            # Temperature: per-sample MAX across the card's sensors, then the
            # median of that. Max because the hottest die is what throttles;
            # a mean buries one sensor running well above its neighbours.
            per_sample_max = []
            for r in window:
                vals = [v for v in (fnum(r.get(t)) for t in tcols) if v is not None]
                if vals:
                    per_sample_max.append(max(vals))
            temp = median(per_sample_max) if len(per_sample_max) >= MIN_SAMPLES else None
            # Clock: per-sample MEAN across cores, then the median. Mean here
            # and max above, deliberately — throttling moves a card's cores
            # together, so the average reads as "the card's clock".
            per_sample_avg = []
            for r in window:
                vals = [v for v in (fnum(r.get(t)) for t in ccols) if v is not None]
                if vals:
                    per_sample_avg.append(sum(vals) / len(vals))
            clock = median(per_sample_avg) if len(per_sample_avg) >= MIN_SAMPLES else None

            # Did this card carry an error for this run? Load failures leave
            # fps at 0 and put the reason in `message`.
            err = None
            for r in run["rows"]:
                msg = r.get("message") or ""
                m = re.search(re.escape(CARD_LABEL[card].split()[0]) + r"|" + card,
                              msg, re.I)
                if m and ("fail" in msg.lower() or "error" in msg.lower()
                          or "Check failed" in msg):
                    err = re.sub(r"\s+", " ", msg)[:240]
                    break

            ran = fps_med is not None and fps_med > 0
            cells[(run["name"], card)] = {
                "fps": round(fps_med, 1) if fps_med is not None else None,
                "watts": round(watts, 2) if watts is not None else None,
                "fps_per_w": (round(fps_med / watts, 1)
                              if ran and watts and watts > 0 else None),
                "mj_per_frame": (round(1000.0 * watts / fps_med, 2)
                                 if ran and watts and watts > 0 else None),
                "temp": round(temp, 1) if temp is not None else None,
                "clock": round(clock, 0) if clock is not None else None,
                "samples": len(fps),
                "ran": ran,
                "error": err if not ran else None,
                "session": session,
                "cfg": (next((r.get(card + "_cfg") for r in reversed(run["rows"])
                              if (r.get(card + "_cfg") or "").strip()), None) or None),
            }

    meta = {
        "file": session,
        "start": rows[0]["time"],
        "end": rows[-1]["time"],
        "rows": len(rows),
        "shown": (re.search(r"accelerators shown: ([^;]*)", note).group(1).strip()
                  if re.search(r"accelerators shown: ([^;]*)", note) else None),
        "probes": [p.strip() for p in note.split(";")
                   if "@" in p and "sensor" in p],
    }
    return cells, meta


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)

    # --partition <json> from tools/sakura-profile.cpp. Optional: without it
    # the report simply carries no execution-split column rather than guessing.
    argv = list(argv)
    partition = {}
    if "--partition" in argv:
        i = argv.index("--partition")
        with open(argv[i + 1]) as fh:
            partition = json.load(fh)
        del argv[i:i + 2]

    kinds, cat_order, sakura_art = catalog_kinds(want_artifact="sakura")

    # deployment dir -> {npu_pct, host_pct, host_backends}. ONLY the
    # percentages are carried: the profiler's absolute `total_us` is not a
    # stable per-frame latency (ResNet-50 reads 6629 us in one run against a
    # measured frame time near 1274 us), so quoting it would invent a number.
    split = {}
    for dep, rec in (partition.get("deployments") or {}).items():
        host = sum(u["pct"] for u in rec["units"] if u.get("host") is True)
        unknown = [u["backend"] for u in rec["units"] if u.get("host") is None]
        split[dep] = {
            "npu_pct": round(100.0 - host, 2),
            "host_pct": round(host, 2),
            "host_backends": sorted({u["backend"] for u in rec["units"]
                                     if u.get("host") is True}),
            "unknown_backends": sorted(set(unknown)),
        }
    merged, sessions = {}, []
    for path in argv[1:]:
        cells, meta = read_session(path)
        if meta is None:
            continue
        sessions.append(meta)
        merged.update(cells)            # later file wins, deliberately

    rows_seen = []
    for (name, _card) in merged:
        if name not in rows_seen:
            rows_seen.append(name)
    # Catalog order first, anything unknown after it in first-seen order.
    rows_seen.sort(key=lambda n: (cat_order.index(n) if n in cat_order
                                  else len(cat_order) + rows_seen.index(n)))

    cards_present = [c for c in CARDS
                     if any((n, c) in merged for n in rows_seen)]

    def pack(kind):
        out = []
        for name in rows_seen:
            if kinds.get(name, "model") != kind:
                continue
            cells = {c: merged.get((name, c)) for c in cards_present}
            runners = [c for c, v in cells.items() if v and v["ran"]]
            best = max((cells[c]["fps"] for c in runners), default=None)
            out.append({
                "name": name,
                "cells": cells,
                "best": best,
                "best_card": (max(runners, key=lambda c: cells[c]["fps"])
                              if runners else None),
                # Relative to the fastest card on THIS row, so a row is read
                # across and never against another row's absolute rate.
                "rel": {c: (round(cells[c]["fps"] / best, 3)
                            if best and cells[c] and cells[c]["ran"] else None)
                        for c in cards_present},
                # FOUR OUTCOMES, AND THEY MUST NOT BE CONFLATED. A blank cell
                # saying "the catalog names no artifact for this card" and a
                # blank cell saying "it was asked to run and produced nothing"
                # are opposite facts about the card. `<card>_cfg` is the
                # discriminator: MainWindow writes it only for cards actually
                # in the run, so an empty cfg means the row was never offered
                # to that card.
                # Execution split, SAKURA-II only for now: it is the one card
                # whose artifact declares its own partition. Absent for the
                # others rather than assumed — see the report's own note.
                "split": (split.get(sakura_art.get(name))
                          if name in sakura_art else None),
                "coverage": {c: ("ran" if cells[c] and cells[c]["ran"]
                                 else "failed" if cells[c] and cells[c]["error"]
                                 else "not-configured" if cells[c] and not cells[c]["cfg"]
                                 else "no-result" if cells[c]
                                 else "not-configured")
                             for c in cards_present},
            })
        return out

    data = {
        "generated_from": [s["file"] for s in sessions],
        "partition_frames": partition.get("frames"),
        "partition_card": "sakura" if split else None,
        "sessions": sessions,
        "cards": cards_present,
        "card_label": {c: CARD_LABEL[c] for c in cards_present},
        "card_color": {c: CARD_COLOR[c] for c in cards_present},
        "power_cards": sorted({c for c in cards_present
                               for n in rows_seen
                               if merged.get((n, c)) and merged[(n, c)]["watts"]}),
        "settle": {"ramp_drop": RAMP_DROP, "window": SETTLE_N,
                   "stat": "median", "min_samples": MIN_SAMPLES},
        "models": pack("model"),
        "pipelines": pack("pipeline"),
    }

    os.makedirs(OUT_DIR, exist_ok=True)
    out = os.path.join(OUT_DIR, "data.js")
    with open(out, "w") as fh:
        fh.write("// Generated by tools/accel-compare-report.py — do not edit.\n")
        fh.write("const CMP = ")
        json.dump(data, fh, indent=2, sort_keys=True)
        fh.write(";\n")

    # Print every scalar the page's prose quotes, so the prose can be checked
    # against the data rather than remembered.
    print(f"wrote {out}")
    print(f"sessions: {', '.join(s['file'] for s in sessions)}")
    print(f"cards: {', '.join(cards_present)}   "
          f"with power: {', '.join(data['power_cards']) or 'none'}")
    print(f"settling: drop {RAMP_DROP}, median of last {SETTLE_N}")
    if split:
        print(f"\nexecution split (SAKURA-II, {partition.get('frames')} frames/deployment):")
        for row in data["models"] + data["pipelines"]:
            sp = row.get("split")
            if sp:
                print(f"   {row['name']:30s} NPU {sp['npu_pct']:6.2f}%  "
                      f"host {sp['host_pct']:5.2f}%  {', '.join(sp['host_backends']) or '-'}")
    for kind in ("models", "pipelines"):
        print(f"\n== {kind} ==")
        hdr = f"{'row':34s}" + "".join(f"{c:>12s}" for c in cards_present)
        print(hdr)
        for row in data[kind]:
            line = f"{row['name']:34s}"
            for c in cards_present:
                cell, cov = row["cells"][c], row["coverage"][c]
                line += (f"{cell['fps']:12.1f}" if cov == "ran"
                         else f"{'FAILED':>12s}" if cov == "failed"
                         else f"{'—':>12s}")
            print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
