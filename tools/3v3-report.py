#!/usr/bin/env python3
"""The INA228 shunt in the supply kills the Axelera Metis. Why is still open.

A CONTROLLED SWAP settled the WHAT on 2026-12-05: same firmware, same host,
same workload, two consecutive cold boots differing in one thing -- whether
the shunt harness was in the 3.3 V path. It is no longer a correlation over
sessions and the census is now corroboration rather than the argument.

What is NOT settled is the mechanism, and the measurements rule out the
obvious one: the rail holds 3.219-3.252 V right through the failure, nowhere
near the 3.003 V limit, and a 2 ns capture of a benchmark start shows four
quantisation codes of movement. So it is not a brown-out at the point this
shunt measures.

    tools/3v3-report.py [-o docs/reports/3v3_investigation]

Writes one `data.js` (a single `const RAIL`) beside the hand-written
`index.html`, from a fixed evidence set in that directory: nothing in the page
re-derives a number and nothing is typed in.

THE CENSUS IS THE EVIDENCE, not a curated pair.  The claim is about every
attempt, so quoting one success and one failure would be choosing the data.
Every mb-benchmark log is classified by whether it carries `_INA228_` columns
-- read from the file, not from memory -- and sessions too short to contain a
benchmark are dropped, because counting an app launch as a failure would be
dishonest in the direction of the conclusion.

Everything else is support, and is kept because it CLOSES OFF alternatives:

  waveform     the rail at 2 ns through a benchmark start, so "it browns out"
               can be answered rather than assumed.
  kernel       what the failure looks like below userspace, captured over
               netconsole: firmware reload, Link down, MSI timeout.
  three_cards  the rail's behaviour with neighbours, which is where the
               97 mV of harness drop was measured.
"""
import argparse, csv, glob, gzip, io, json, math, os, re, statistics as st

PS5000_MAX_VALUE, COUNTS_PER_LSB = 32512, 256
SPEC_FLOOR_V, RAIL_NOMINAL_V = 3.003, 3.3
INA228_LSB_MV, INA228_AVG_MS, SHUNT_OHM = 0.1953125, 67.0, 0.015

# THE SCOPE PROBES DO NOT STRADDLE THE SHUNT ALONE -- OR DO THEY? THIS IS AN
# UPPER BOUND, NOT A MEASUREMENT.
#
# Until 2026-12-06 this report divided the A-B drop by SHUNT_OHM and quoted the
# result as the card's current. That is wrong: the drop and the shunt's own
# VSHUNT register disagree by 4.6x. Read simultaneously on an idle rail, three
# times running:
#
#     scope CHA - CHB   45.5 mV      INA228 VSHUNT   9.93 mV
#     INA228 CURRENT    0.661 A      INA228 VBUS     3.2388 V
#
# The chip is NOT miscalibrated -- CONFIG 0x0000 (ADCRANGE 0), SHUNT_CAL 1875,
# VSHUNT/CURRENT = 15.00 mOhm, exactly the Adafruit breakout's integrated
# 15 mOhm 0.1% part. So the disagreement is about the VOLTAGE.
#
# BUT IT CANNOT BE ATTRIBUTED TO THE HARNESS, because the scope is 8 bit and
# each channel carries its own DC offset. One code is 39.4 mV on this range,
# and the offset is of that order. We have a direct measurement of ONE
# channel's: VBUS is wired to the V+ terminal, which on this rig is the CARD
# side (the leads are reversed, so current runs IN- -> shunt -> IN+), i.e. the
# same node CHB is on. CHB reads 30.8 mV HIGH against the 16-bit register.
# CHA's offset has no such reference and is unknown.
#
# The two limits, therefore:
#   CHA offset == CHB's   -> they cancel, true drop 45.5 mV -> 68.8 mOhm
#   CHA offset == 0       -> true drop 13.6 mV, floored by VSHUNT -> ~15 mOhm
# and a CHA offset only ~4 mV from CHB's puts the excess at zero. So the
# harness excess is anywhere in 0 .. 54 mOhm. Quote the BOUND, never the 54.
#
# WHAT SETTLES IT: two current levels. Series resistance scales with current,
# offset does not, so the slope of scope-drop against INA228 current is the
# real resistance and the intercept is the combined offset. The supply sweep
# produces that data for free.
#
# Consequence for this page: the scope drop is a VOLTAGE measurement with an
# uncharacterised offset. Current comes from the INA228, which measures its
# own shunt; absolute volts come from VBUS, which is 16 bit.
PROBE_SPAN = {'scope_mv': 45.5, 'vshunt_mv': 9.93, 'amps': 0.661,
              'vbus_v': 3.23880, 'chb_v': 3.26963,
              'n': 3, 'when': '2026-12-06'}
PROBE_SPAN['chb_offset_mv'] = 1000 * (PROBE_SPAN['chb_v'] - PROBE_SPAN['vbus_v'])
PROBE_SPAN['mohm_hi'] = PROBE_SPAN['scope_mv'] / PROBE_SPAN['amps']
PROBE_SPAN['mohm_lo'] = PROBE_SPAN['vshunt_mv'] / PROBE_SPAN['amps']
PROBE_SPAN['excess_max_mohm'] = PROBE_SPAN['mohm_hi'] - SHUNT_OHM * 1000
PROBE_SPAN['ratio'] = PROBE_SPAN['scope_mv'] / PROBE_SPAN['vshunt_mv']
# kept under the old name so the take02 table's span column still resolves;
# it is the UPPER bound, and the page says so wherever it appears.
PROBE_SPAN['mohm'] = PROBE_SPAN['mohm_hi']
SCOPE_RANGE_MV = 5000.0
CUTOFF = '2026-12-01'
# The census ENDS where the controlled swap begins, and that is not tidiness.
# It classifies a session by whether the log carries `_INA228_` columns, which
# means THE I2C BRIDGE WAS ENUMERATED -- not that the shunt was in the 3.3 V
# path. Those coincided for every session in the window, because the harness
# was fitted or removed as a unit. The swap broke the coincidence: its first
# run left the bridge plugged in on USB and took the shunt out of the rail
# only, so the file looks instrumented and the rail was not. Counting it would
# report a card that ran with the shunt out as a card that ran with it in.
CENSUS_END = '2026-12-05T16:20'


def lsb_mv(range_mv):
    """One real 8-bit code: range/127, not range/128 -- the driver scales onto
    +/-32512 and a code is 256 of those counts. Confirmed by the exports,
    whose levels step by exactly this."""
    return range_mv * COUNTS_PER_LSB / PS5000_MAX_VALUE


def stats(v):
    v = [x for x in v if x is not None]
    return None if not v else {'n': len(v), 'mean': st.mean(v), 'min': min(v),
                               'max': max(v), 'sd': st.pstdev(v) if len(v) > 1 else 0.0}


def pearson(x, y):
    p = [(a, b) for a, b in zip(x, y) if a is not None and b is not None]
    if len(p) < 3:
        return None
    xs, ys = [q[0] for q in p], [q[1] for q in p]
    mx, my = st.mean(xs), st.mean(ys)
    den = math.sqrt(sum((a - mx) ** 2 for a in xs) * sum((b - my) ** 2 for b in ys))
    return None if den == 0 else sum((a - mx) * (b - my) for a, b in zip(xs, ys)) / den


def suffix_col(h, s):
    return next((c for c in h if c.endswith(s)), None)


def read_session(path, label, traces=False):
    with open(path, newline='') as fh:
        rows = list(csv.DictReader(fh))
    hdr = list(rows[0].keys())
    num = lambda c: ([float(r[c]) if r[c].strip() else None for r in rows]
                     if c else [None] * len(rows))
    S = {'iv': num(suffix_col(hdr, '_INA228_VBUS')), 'ii': num(suffix_col(hdr, '_INA228_CURRENT')),
         'pv': num(suffix_col(hdr, '_ATX3.3V_VBUS')), 'pi': num(suffix_col(hdr, '_ATX3.3V_CURRENT')),
         'state': [r.get('bench_state', '') for r in rows]}
    scope = [c for c in hdr if re.match(r'.*_(MIN|MAX|PP)$', c)]
    chans = []
    for ch in (sorted({c.split('_')[-2] for c in scope}) if traces else []):
        mn, mx = suffix_col(hdr, '_' + ch + '_MIN'), suffix_col(hdr, '_' + ch + '_MAX')
        if mn and mx:
            chans.append({'name': ch, 'min': num(mn), 'max': num(mx),
                          'min_s': stats(num(mn)), 'max_s': stats(num(mx))})
    out = {'file': os.path.basename(path), 'label': label, 'n': len(rows),
           'start': rows[0]['time'], 'end': rows[-1]['time'],
           'has_ina': any('_INA228_' in c for c in hdr),
           'ina': {'v': stats(S['iv']), 'i': stats(S['ii'])},
           'pmd': {'v': stats(S['pv']), 'i': stats(S['pi'])},
           'scope_chans': chans,
           'scope_live_rows': sum(1 for r in rows if scope and r[scope[0]].strip()),
           'corr': {'rail': pearson(S['iv'], S['pi']), 'own': pearson(S['iv'], S['ii'])},
           'series': ({'iv': S['iv'], 'ii': S['ii'], 'pv': S['pv'], 'pi': S['pi'],
                       'state': S['state']} if traces else None),
           'clocks': ([r['time'][11:19] for r in rows] if traces else None)}
    segs = {}
    for k in ('idle', 'starting', 'running'):
        i = [j for j in range(len(rows)) if S['state'][j] == k]
        if i:
            segs[k] = {'n': len(i), **{f: stats([S[f][j] for j in i])
                                       for f in ('iv', 'ii', 'pv', 'pi')}}
    out['segments'] = segs
    if 'idle' in segs and 'running' in segs and segs['idle']['pi'] and segs['running']['pi']:
        di = segs['running']['pi']['mean'] - segs['idle']['pi']['mean']
        dv = segs['running']['pv']['mean'] - segs['idle']['pv']['mean']
        dc = (segs['running']['iv']['mean'] - segs['idle']['iv']['mean']
              if segs['idle']['iv'] else None)
        out['step'] = {'rail_di': di, 'pmd_dv_mv': 1000 * dv,
                       'rail_mohm': (-1000 * dv / di) if di else None,
                       'card_dv_mv': (1000 * dc) if dc is not None else None,
                       'card_mohm': (-1000 * dc / di) if (dc is not None and di) else None}
    fps = []
    for c in hdr:
        m = re.fullmatch(r'(\w+)_fps', c)
        if m:
            v = [float(r[c]) for r in rows if r[c].strip() and float(r[c]) > 0]
            if v:
                fps.append({'card': m.group(1), 'mean': st.mean(v), 'max': max(v),
                            'n': len(v), 'minutes': len(v) / 60.0})
    out['fps'] = fps
    ev, pm = [], None
    for r in rows:
        m = r.get('message', '')
        if m and m != pm:
            keep = [p.strip() for p in m.split(';')
                    if 'capturing:' not in p and 'OVERFLOWED' not in p]
            if keep:
                ev.append({'clock': r['time'][11:19], 'msg': '; '.join(keep)})
        pm = m
    out['events'] = ev
    return out


def read_waveform(path):
    """A block capture: consecutive samples, not the per-tick min/max the
    streaming columns carry. This is what answers "did the rail brown out"."""
    opener = gzip.open if path.endswith('.gz') else open
    t, cols, names = [], [], []
    with opener(path, 'rt', newline='') as fh:
        r = csv.reader(fh)
        names = [h.strip() for h in next(r)[1:]]
        next(r)
        cols = [[] for _ in names]
        for row in r:
            if len(row) < 2 or not row[0].strip():
                continue
            try:
                vals = [float(x) for x in row[:1 + len(names)]]
            except ValueError:
                continue
            t.append(vals[0])
            for i in range(len(names)):
                cols[i].append(vals[1 + i])
    dt = ((t[-1] - t[0]) / 1000.0) / (len(t) - 1)
    L = lsb_mv(SCOPE_RANGE_MV) / 1000.0
    out = {'file': os.path.basename(path), 'n': len(t), 'span_ms': t[-1] - t[0],
           'dt_ns': dt * 1e9, 'rate_msps': 1e-6 / dt, 'lsb_mv': lsb_mv(SCOPE_RANGE_MV),
           'channels': []}
    for nm, v in zip(names, cols):
        lv = sorted({round(x, 5) for x in v})
        modal = max(lv, key=lambda x: sum(1 for y in v if round(y, 5) == x))
        out['channels'].append({
            'name': nm, 'stats': stats(v), 'pp': max(v) - min(v), 'modal_v': modal,
            'n_levels': len(lv), 'span_codes': (max(v) - min(v)) / L,
            'below_spec': sum(1 for x in v if x < SPEC_FLOOR_V),
            'margin_mv': 1000 * (min(v) - SPEC_FLOOR_V)})
    NB = 620
    step = max(1, len(t) // NB)
    out['env_t'] = [round(t[a], 6) for a in range(0, len(t), step)]
    for e, v in zip(out['channels'], cols):
        e['env_lo'] = [round(min(v[a:min(a + step, len(t))]), 6) for a in range(0, len(t), step)]
        e['env_hi'] = [round(max(v[a:min(a + step, len(t))]), 6) for a in range(0, len(t), step)]
    out['env_us'] = step * dt * 1e6
    out['y_lo'] = min(c['stats']['min'] for c in out['channels'])
    out['y_hi'] = max(c['stats']['max'] for c in out['channels'])
    return out


def read_kernel(path):
    """The netconsole trace, with every line put on the WALL CLOCK.

    A kernel log is stamped in seconds since boot and an app log in local
    time, so the two cannot be compared without an anchor. The anchor is in
    the trace itself: the deliberate `netconsole test HH:MM:SS` line written
    before the run carries both clocks on one line. Parsing it rather than
    hard-coding an offset means the alignment is derived from the evidence
    and a different trace realigns itself.
    """
    lines = []
    raw_lines = []
    with open(path) as fh:
        for ln in fh:
            raw_lines.append(ln)
            ln = ln.rstrip('\n')
            # Two shapes, because the two traces came from different places:
            # netconsole gives `[  532.971627] msg` (seconds since boot), and
            # journalctl gives `Dec 05 16:28:44 host kernel: msg` (wall clock).
            # Normalising here means the page draws both the same way.
            m = re.match(r'\[\s*([\d.]+)\]\s*(.*)', ln)
            if m:
                t, msg = float(m.group(1)), m.group(2)
            else:
                # journalctl, with or without short-precise's fractional
                # seconds -- the fraction is what places an event inside a
                # capture window, so it must not be thrown away.
                m = re.match(r'\w{3}\s+\d+\s+(\d{2}):(\d{2}):(\d{2}(?:\.\d+)?)\s+'
                             r'\S+\s+kernel:\s*(.*)', ln)
                if not m:
                    continue
                t = int(m.group(1)) * 3600 + int(m.group(2)) * 60 + float(m.group(3))
                msg = m.group(4)
            key = ('scope' if 'usb 5-2' in msg else
                   'fail' if re.search(r'Link down|MSI timeout', msg) else
                   'axl' if msg.startswith('axl') else
                   'warn' if ('WARNING' in msg or 'trace' in msg or msg.startswith('?')
                              or 'Comm:' in msg or '+0x' in msg) else 'other')
            lines.append({'t': t, 'msg': msg, 'kind': key})
    t0 = min(l['t'] for l in lines)
    anchor = None
    wall = all(re.match(r'\w{3}\s+\d+\s+\d{2}:\d{2}:\d{2}', x) for x in raw_lines) if raw_lines else False
    if wall:
        for l in lines:
            w = l['t']
            l['clock'] = ('%02d:%02d:%06.3f' % (int(w) // 3600, (int(w) % 3600) // 60, w % 60)
                          if w != int(w) else
                          '%02d:%02d:%02d' % (int(w) // 3600, (int(w) % 3600) // 60, int(w) % 60))
    for l in lines:
        m = re.search(r'(\d{2}):(\d{2}):(\d{2})', l['msg'])
        if m and 'netconsole test' in l['msg']:
            anchor = (l['t'], int(m.group(1)) * 3600 + int(m.group(2)) * 60 + int(m.group(3)))
            break
    for l in lines:
        l['rel'] = round(l['t'] - t0, 3)
        if anchor and not wall:
            w = anchor[1] + (l['t'] - anchor[0])
            l['clock'] = '%02d:%02d:%06.3f' % (w // 3600, (w % 3600) // 60, w % 60)
    down = next((l for l in lines if 'Link down' in l['msg']), None)
    reload_ = next((l for l in lines if 'firmware reload' in l['msg']), None)
    return {'file': os.path.basename(path), 'lines': lines, 'anchored': bool(anchor),
            'down_clock': down.get('clock') if down else None,
            'down_sec': (down.get('clock') or '')[:8] if down else None,
            'gap_s': round(down['t'] - reload_['t'], 3) if (down and reload_) else None}


def census(roots):
    out = []
    for f in sorted(set(sum([glob.glob(os.path.join(r, '*.csv')) for r in roots], []))):
        try:
            with open(f, newline='') as fh:
                hdr = next(csv.reader(fh))
        except Exception:
            continue
        if 'axelera_fps' not in hdr or 'time' not in hdr:
            continue
        has_ina = any('_INA228_' in c for c in hdr)
        cards, n, t0 = {}, 0, ''
        with open(f, newline='') as fh:
            for d in csv.DictReader(fh):
                n += 1
                if not t0:
                    t0 = (d.get('time') or '')[:16]
                for c in ('axelera', 'deepx', 'memryx', 'hailo'):
                    v = (d.get(c + '_fps') or '').strip()
                    if v:
                        try:
                            x = float(v)
                            if x > 0:
                                cards.setdefault(c, []).append(x)
                        except ValueError:
                            pass
        if n < 20 or t0 < CUTOFF or t0 >= CENSUS_END:
            continue
        out.append({'start': t0, 'has_ina': has_ina, 'rows': n, 'file': os.path.basename(f),
                    'cards': [{'card': k, 'mean': st.mean(v), 'n': len(v)}
                              for k, v in sorted(cards.items())]})
    seen, uniq = set(), []
    for o in out:          # one file can exist in logs/ and docs/data/
        k = (o['start'], o['rows'])
        if k not in seen:
            seen.add(k)
            uniq.append(o)
    return uniq


def read_deep(bins_path, start_path, kern, sess):
    """The 4.295 s capture at 64 ns -- the whole of the part's sample memory.

    Two files, because one cannot be both: `bins` is per-millisecond MIN/MAX
    over the entire window (4 295 rows, every one of the 67 108 864 samples
    accounted for), and `start` is the first 4 ms at the native 64 ns, which
    is the only stretch of the window where anything moves.

    WHEN `Link down` FELL IS AN INTERVAL, NOT A POINT, and the page has to
    draw it that way. The capture's own start time was not recorded -- the
    note carrying it was overwritten by the `capture off` note before the
    1 Hz tick sampled it -- so the window is bracketed by the two session
    ticks that straddle it: streaming was still live on one and blank on the
    next. Anything narrower would be invented.
    """
    bins = []
    with open(bins_path) as fh:
        for r in csv.DictReader(fh):
            bins.append({'ms': int(r['ms']), 'n': int(r['n']),
                         'a_lo': float(r['a_min']), 'a_hi': float(r['a_max']),
                         'b_lo': float(r['b_min']), 'b_hi': float(r['b_max'])})
    # distinct (min,max) quadruples, which is the whole result in one number
    quads = {}
    for b in bins:
        k = (b['a_lo'], b['a_hi'], b['b_lo'], b['b_hi'])
        quads.setdefault(k, []).append(b['ms'])
    quiet = max(quads.items(), key=lambda kv: len(kv[1]))
    others = [{'ms': v[0], 'n': len(v), 'a_lo': k[0], 'a_hi': k[1],
               'b_lo': k[2], 'b_hi': k[3]}
              for k, v in quads.items() if k != quiet[0]]
    others.sort(key=lambda o: o['ms'])

    head = []
    with open(start_path) as fh:
        fh.readline(); fh.readline(); fh.readline()
        for ln in fh:
            p = ln.rstrip('\n').split(',')
            if len(p) < 3:
                continue
            try:
                head.append((float(p[0]) * 1000.0, float(p[1]), float(p[2])))
            except ValueError:
                continue
    # how long the opening excursion lasts, measured rather than eyeballed:
    # the last sample above the quiet ceiling
    ceil_a = quiet[0][1]
    last = 0
    for i, (us, a, b) in enumerate(head):
        if a > ceil_a + 1e-9:
            last = i
    n_above = sum(1 for _, a, _ in head if a > ceil_a + 1e-9)

    # the window, bracketed by the ticks either side of it
    ticks = sess['clocks'] or []
    scope_live = sess['series']['iv'] if sess['series'] else None
    down = kern.get('down_clock')
    def secs(c):
        h, m, s2 = c.split(':')[0:3]
        return int(h) * 3600 + int(m) * 60 + float(s2)
    bracket = None
    if down and ticks and sess['scope_chans']:
        dn = secs(down)
        # The window is bracketed by the two ticks that straddle it: the last
        # one carrying a live streaming reading (the block had not started) and
        # the first one without (it had). Streaming and block are mutually
        # exclusive on this API, which is what makes the gap a timestamp.
        mins = sess['scope_chans'][0]['min']
        live_rows = [i for i, v in enumerate(mins) if v is not None]
        if live_rows:
            k = live_rows[-1]
            lo_t = secs(ticks[k])            # window opened no earlier than this
            hi_t = lo_t + 1.0                # and no later than the next tick
            bracket = {'lo_s': dn - hi_t, 'hi_s': dn - lo_t,
                       'tick_live': ticks[k],
                       'tick_blank': ticks[min(k + 1, len(ticks) - 1)]}
    return {'bins_file': os.path.basename(bins_path),
            'start_file': os.path.basename(start_path),
            'n_bins': len(bins), 'bins': bins,
            'samples': sum(b['n'] for b in bins), 'dt_ns': 64.0,
            'span_s': sum(b['n'] for b in bins) * 64e-9,
            'quiet': {'a_lo': quiet[0][0], 'a_hi': quiet[0][1],
                      'b_lo': quiet[0][2], 'b_hi': quiet[0][3], 'n': len(quiet[1])},
            'others': others,
            'head': [{'us': h[0] * 1000.0, 'a': h[1], 'b': h[2]} for h in head[:4000]],
            'head_n': len(head),
            'excursion': {'n': n_above, 'us': (last + 1) * 0.064,
                          'peak_a': max(a for _, a, _ in head),
                          'peak_b': max(b for _, _, b in head)},
            'down_clock': down, 'bracket': bracket,
            'kernel': kern, 'session': sess}


TRIG_V = 3.45          # config/picoscope.conf: block_trigger = CHA rising 3.45 25 30


def read_trig(bins_path, near_path, meta_path, klog_path, sess):
    """The same 4.295 s at 64 ns, with the trigger armed -- and the event placed.

    WHAT THIS RUN ADDS IS A TIMESTAMP, not more samples. The earlier capture
    had to be bracketed between two session ticks because its start time was
    lost, which put `Link down` somewhere in a one-second interval. Here the
    probe stamps the instant the acquisition completed, and the edge is that
    minus the post-trigger length, so every kernel line lands on a sample
    index instead of inside a band.

    IT ALSO SHOWS THE TRIGGER DID NOT FIRE ON THE RAIL, and the page must say
    so rather than quietly presenting `t = 0` as an event: no sample in the
    window reaches the 3.45 V threshold, and the capture completed in its own
    length plus 44 ms -- which is what an untriggered one takes. So `t = 0` is
    arming plus the pre-trigger length, by construction.
    """
    bins = []
    with open(bins_path) as fh:
        for r in csv.DictReader(fh):
            bins.append({'ms': int(r['ms']), 'n': int(r['n']),
                         'a_lo': float(r['a_min']), 'a_hi': float(r['a_max']),
                         'b_lo': float(r['b_min']), 'b_hi': float(r['b_max'])})
    quads = {}
    for b in bins:
        k = (b['a_lo'], b['a_hi'], b['b_lo'], b['b_hi'])
        quads.setdefault(k, []).append(b['ms'])
    quiet = max(quads.items(), key=lambda kv: len(kv[1]))
    others = [{'ms': v[0], 'n': len(v), 'a_lo': k[0], 'a_hi': k[1],
               'b_lo': k[2], 'b_hi': k[3]}
              for k, v in quads.items() if k != quiet[0]]
    others.sort(key=lambda o: o['ms'])

    meta = io.open(meta_path, encoding='utf-8').read().strip()
    m = re.search(r'fired (\d\d):(\d\d):(\d\d\.\d+)', meta)
    fire = int(m.group(1)) * 3600 + int(m.group(2)) * 60 + float(m.group(3)) if m else None
    w = re.search(r'window (\d\d:\d\d:\d\d\.\d+)\.\.(\d\d:\d\d:\d\d\.\d+)', meta)
    pre_s = float(re.search(r'([\d.]+) s before it', meta).group(1))
    post_s = float(re.search(r'([\d.]+) s after', meta).group(1))

    # every kernel line in the window, as a sample offset rather than a band
    events, lines = [], []
    for ln in io.open(klog_path, encoding='utf-8'):
        lines.append(ln.rstrip('\n'))
        k = re.match(r'\w+ +\d+ (\d\d):(\d\d):(\d\d\.\d+) \S+ kernel: (.*)', ln)
        if not k or fire is None:
            continue
        ts = int(k.group(1)) * 3600 + int(k.group(2)) * 60 + float(k.group(3))
        txt = k.group(4)
        what = re.sub(r'^axl \S+: ', '', txt)
        if 'Comm:' in what:
            what = 'triton_trace mmap WARNING (fs/exec.c:118 path_noexec)'
        elif what.startswith('WARNING'):
            continue
        t = ts - fire
        events.append({'what': what, 'clock': '%02d:%02d:%06.3f' % (
                           int(ts // 3600), int(ts % 3600 // 60), ts % 60),
                       't_s': t, 'inside': -pre_s <= t <= post_s})

    # the native-resolution neighbourhood of Link down, min/max per 32 samples
    near, raw = [], []
    with open(near_path) as fh:
        fh.readline(); fh.readline(); fh.readline()
        for ln in fh:
            q = ln.rstrip('\n').split(',')
            if len(q) < 3:
                continue
            try:
                raw.append((float(q[0]), float(q[1]), float(q[2])))
            except ValueError:
                continue
    for i in range(0, len(raw) - 31, 32):
        c = raw[i:i + 32]
        near.append({'ms': c[0][0],
                     'a_lo': min(x[1] for x in c), 'a_hi': max(x[1] for x in c),
                     'b_lo': min(x[2] for x in c), 'b_hi': max(x[2] for x in c)})

    a_hi = max(b['a_hi'] for b in bins)
    b_hi = max(b['b_hi'] for b in bins)
    return {'bins_file': os.path.basename(bins_path),
            'near_file': os.path.basename(near_path),
            'meta_file': os.path.basename(meta_path),
            'meta': meta, 'kernel_lines': lines,
            'n_bins': len(bins), 'bins': bins,
            'samples': sum(b['n'] for b in bins), 'dt_ns': 64.0,
            'span_s': sum(b['n'] for b in bins) * 64e-9,
            'pre_s': pre_s, 'post_s': post_s,
            'window': {'from': w.group(1) if w else None, 'to': w.group(2) if w else None},
            'fire_clock': re.search(r'fired (\S+)', meta).group(1) if m else None,
            'quiet': {'a_lo': quiet[0][0], 'a_hi': quiet[0][1],
                      'b_lo': quiet[0][2], 'b_hi': quiet[0][3], 'n': len(quiet[1])},
            'others': others, 'events': events, 'near': near,
            # THE TRIGGER'S OWN VERDICT ON ITSELF: the threshold against the
            # highest sample anywhere in the window.
            'trigger': {'v': TRIG_V, 'peak_a': a_hi, 'peak_b': b_hi,
                        'reached': a_hi >= TRIG_V or b_hi >= TRIG_V,
                        'short_mv': 1000 * (TRIG_V - max(a_hi, b_hi))},
            'session': sess}


# The manual wide capture is the FIRST thing in the report now, because it is
# the first time the event has been seen at all. Everything that came before it
# measured a rail that did not move; this one moves.
EVENT_LO, EVENT_HI = 1532.0, 1539.0      # the event, in the capture's own ms
TRIG_DWELL_US = 10.0                      # the pulse width the trigger qualifies on


def read_event(bins_path, zoom_path, steps_path, dwell_path, kern_path, sess):
    """Waveform 5 of the manual PicoScope capture -- the starting point.

    THIS CAPTURE HAS NO WALL-CLOCK ANCHOR AND THE PAGE MUST SAY SO. It was
    taken from PicoScope's own software, free-running with no trigger, so
    nothing in the file carries a time of day. The session log and the kernel
    log for the same minute are included beside it, but the alignment between
    them is NOT established -- that is what the trigger exists to produce.
    Writing "this is Link down" here would be an invention.

    What the capture does establish, on its own, is that there IS an event and
    that it is unique in 4.59 s: see `steps` (one step 2.2x larger than any
    other) and `dwell` (the only excursion that lasts).
    """
    bins = [{'ms': int(r['ms']), 'n': int(r['n']),
             'a_lo': float(r['a_min']), 'a_hi': float(r['a_max']),
             'b_lo': float(r['b_min']), 'b_hi': float(r['b_max'])}
            for r in csv.DictReader(open(bins_path))]

    # native samples around the event, folded to ~900 min/max columns so the
    # chart draws every sample rather than a decimated subset of them
    raw = []
    with open(zoom_path) as fh:
        fh.readline(); fh.readline(); fh.readline()
        for ln in fh:
            q = ln.rstrip('\n').split(',')
            if len(q) < 3 or 'NaN' in ln:
                continue
            try: raw.append((float(q[0]), float(q[1]), float(q[2])))
            except ValueError: pass
    z0, z1 = raw[0][0], raw[-1][0]
    NB = 900
    cols = {}
    for t, a, b in raw:
        k = min(NB - 1, int((t - z0) / (z1 - z0) * NB))
        c = cols.setdefault(k, [t, a, a, b, b])
        c[1] = min(c[1], a); c[2] = max(c[2], a)
        c[3] = min(c[3], b); c[4] = max(c[4], b)
    zoom = [{'ms': c[0], 'a_lo': c[1], 'a_hi': c[2], 'b_lo': c[3], 'b_hi': c[4]}
            for _, c in sorted(cols.items())]

    steps = [{'ms': int(r['at_ms']), 'da': float(r['d_cha_mv']),
              'db': float(r['d_chb_mv']), 'size': float(r['size_mv'])}
             for r in csv.DictReader(open(steps_path))]
    dwell = [{'ch': r['ch'], 'v': float(r['threshold_v']),
              'in_us': float(r['event_us']), 'in_at': float(r['event_at_ms']),
              'out_us': float(r['other_us']), 'out_at': float(r['other_at_ms'])}
             for r in csv.DictReader(open(dwell_path))]

    # the level either side, from the bins' midpoints, well clear of the event
    def level(lo, hi):
        g = [b for b in bins if lo <= b['ms'] <= hi]
        return (sum((b['a_lo'] + b['a_hi']) / 2 for b in g) / len(g),
                sum((b['b_lo'] + b['b_hi']) / 2 for b in g) / len(g))
    before = level(1200, int(EVENT_LO) - 2)
    after = level(int(EVENT_HI) + 6, 1900)

    # the deepest the rail actually went, as a 10 us mean -- NOT the lowest
    # single sample, which on an 8-bit front end is one code of noise. The
    # whole-capture minimum is 2.9528 V and it is 1 sample long; quoting it as
    # a sub-spec excursion would be wrong.
    dip, win = None, []
    for t, a, b in raw:
        win.append((t, a, b))
        while win and t - win[0][0] > 0.010:
            win.pop(0)
        if len(win) > 40:
            mb = sum(x[2] for x in win) / len(win)
            if dip is None or mb < dip['b']:
                dip = {'ms': win[len(win) // 2][0], 'b': mb,
                       'a': sum(x[1] for x in win) / len(win)}

    # the shunt drop is the one that reads as current, so it gets its own row
    drop_before = 1000 * (before[0] - before[1])
    drop_after = 1000 * (after[0] - after[1])

    # THE TRIGGER THIS CAPTURE DEFINES, by a stated rule rather than an argmax.
    #
    # Two things have to be true at once. The threshold must sit BELOW the
    # channel's own quiet floor, or the rail's one-code dither crosses it
    # constantly and only the pulse-width qualifier is holding the trigger
    # off. And the event must dwell there far longer than any glitch does.
    #
    # The channel is CHB, the CARD side, chosen and not computed: it is where
    # the event is deepest (it leaves its quiet floor by ~143 mV against CHA's
    # ~98 mV), and it is the voltage the card actually sees. A plain argmax
    # over both channels picks CHA 3.24 V on ratio alone -- a threshold that
    # sits INSIDE CHA's dither, where every sample below it is noise the
    # qualifier has to reject. Prefer margin over ratio.
    # The dither floor, NOT the absolute minimum. The minimum over the whole
    # capture is 2.9528 V and it is ONE SAMPLE -- taking it as the floor makes
    # every sane threshold look like it has negative margin. The median of the
    # per-millisecond minima is the level the rail's one-code dither actually
    # reaches, thousands of times a second, which is what a threshold has to
    # clear.
    floor_b = st.median([b['b_lo'] for b in bins
                         if not (EVENT_LO <= b['ms'] <= EVENT_HI)])
    cand = [d for d in dwell
            if d['ch'] == 'CHB' and d['in_us'] >= 100.0 and d['out_us'] <= 0.25]
    best = min(cand, key=lambda d: d['v']) if cand else None
    if best:
        best = dict(best, margin_mv=1000 * (floor_b - best['v']),
                    ratio=best['in_us'] / max(best['out_us'], 0.208))
    alt = max((d for d in dwell if d['ch'] == 'CHA' and d['out_us'] <= 0.25),
              key=lambda d: d['in_us'], default=None)

    return {'bins_file': os.path.basename(bins_path),
            'zoom_file': os.path.basename(zoom_path),
            'n_bins': len(bins), 'bins': bins,
            'samples': sum(b['n'] for b in bins), 'dt_ns': 208.0,
            'span_s': sum(b['n'] for b in bins) * 208e-9,
            'zoom': zoom, 'zoom_from': z0, 'zoom_to': z1, 'zoom_n': len(raw),
            'lo': EVENT_LO, 'hi': EVENT_HI,
            'before': {'a': before[0], 'b': before[1], 'drop_mv': drop_before},
            'after': {'a': after[0], 'b': after[1], 'drop_mv': drop_after},
            'step': {'a_mv': 1000 * (after[0] - before[0]),
                     'b_mv': 1000 * (after[1] - before[1]),
                     'drop_mv': drop_after - drop_before},
            'dip': dip,
            'steps': steps, 'n_steps': len(steps),
            'step_ratio': steps[0]['size'] / steps[1]['size'] if len(steps) > 1 else None,
            'dwell': dwell, 'trigger': best, 'trigger_alt': alt,
            'dwell_us': TRIG_DWELL_US, 'quiet_floor_b': floor_b,
            'kernel': read_kernel(kern_path), 'session': sess,
            # STATED, not inferred: there is no alignment between the two.
            'anchored': False}


def read_take02(bins_path, near_path, meta_path, kern_path, sess):
    """The first ANCHORED capture of a failure -- triggered, 2026-12-06 13:19.

    THE TRIGGER FINALLY HELD OFF AND THEN FIRED ON THE EVENT. It sat armed
    13.8 s on an idle rail and fired 136 ms BEFORE `Link down`, so for the
    first time the whole failure sequence sits inside one 4.295 s window whose
    clock is known, with no bracket and no inference.

    AND THE RAIL DOES NOT MOVE. That is the finding, and it is a negative one:
    across all 4 295 one-millisecond bins, including the one `Link down` falls
    in, both channels hold the same four quantisation codes. Step across the
    event: 0.0 mV. So what is being characterised here is not a transient at
    all -- it is a LEVEL. The card side sits at 3.2649 V mean, 186 mV above
    the 3.003 V floor, in spec throughout and never once below it, and the
    card dies anyway.
    """
    bins = [{'ms': int(r['ms']), 'n': int(r['n']),
             'a_lo': float(r['a_min']), 'a_hi': float(r['a_max']),
             'a_mu': float(r['a_mean']),
             'b_lo': float(r['b_min']), 'b_hi': float(r['b_max']),
             'b_mu': float(r['b_mean'])}
            for r in csv.DictReader(open(bins_path))]

    raw = []
    with open(near_path) as fh:
        fh.readline(); fh.readline(); fh.readline()
        for ln in fh:
            q = ln.rstrip('\n').split(',')
            if len(q) < 3 or 'NaN' in ln:
                continue
            try: raw.append((float(q[0]), float(q[1]), float(q[2])))
            except ValueError: pass
    z0, z1 = raw[0][0], raw[-1][0]
    NB, cols = 900, {}
    for t, a, b in raw:
        k = min(NB - 1, int((t - z0) / (z1 - z0) * NB))
        c = cols.setdefault(k, [t, a, a, b, b])
        c[1] = min(c[1], a); c[2] = max(c[2], a)
        c[3] = min(c[3], b); c[4] = max(c[4], b)
    near = [{'ms': c[0], 'a_lo': c[1], 'a_hi': c[2], 'b_lo': c[3], 'b_hi': c[4]}
            for _, c in sorted(cols.items())]

    meta = io.open(meta_path, encoding='utf-8').read().strip()
    m = re.search(r'fired (\d\d):(\d\d):(\d\d\.\d+)', meta)
    fire = int(m.group(1)) * 3600 + int(m.group(2)) * 60 + float(m.group(3))
    pre_s = float(re.search(r'([\d.]+) s before it', meta).group(1))
    post_s = float(re.search(r'([\d.]+) s after', meta).group(1))
    am = re.search(r'armed (\d\d):(\d\d):(\d\d\.\d+)', meta)
    armed = int(am.group(1)) * 3600 + int(am.group(2)) * 60 + float(am.group(3))
    tg = re.search(r'trigger (CH[AB]) (\w+) ([\d.]+) V held > ([\d.]+) us', meta)

    events, lines = [], []
    for ln in io.open(kern_path, encoding='utf-8'):
        lines.append(ln.rstrip('\n'))
        k = re.match(r'\w+ +\d+ (\d\d):(\d\d):(\d\d\.\d+) \S+ kernel: (.*)', ln)
        if not k:
            continue
        ts = int(k.group(1)) * 3600 + int(k.group(2)) * 60 + float(k.group(3))
        t = ts - fire
        events.append({'what': re.sub(r'^axl \S+: ', '', k.group(4)),
                       'clock': '%02d:%02d:%06.3f' % (int(ts // 3600),
                                                      int(ts % 3600 // 60), ts % 60),
                       't_s': t, 'inside': -pre_s <= t <= post_s})

    # ONE quadruple for every bin, or the claim is not what it looks like
    quads = {}
    for b in bins:
        quads.setdefault((b['a_lo'], b['a_hi'], b['b_lo'], b['b_hi']), []).append(b['ms'])
    quiet = max(quads.items(), key=lambda kv: len(kv[1]))

    def level(lo, hi):
        g = [b for b in bins if lo <= b['ms'] <= hi]
        n = sum(b['n'] for b in g)
        return (sum(b['a_mu'] * b['n'] for b in g) / n,
                sum(b['b_mu'] * b['n'] for b in g) / n)
    before, after = level(-1000, -200), level(400, 2000)

    # THE LEVEL IS THE SUBJECT NOW, so it is weighted by sample count rather
    # than by bin -- the first and last bins are partial.
    tot = sum(b['n'] for b in bins)
    a_mean = sum(b['a_mu'] * b['n'] for b in bins) / tot
    b_mean = sum(b['b_mu'] * b['n'] for b in bins) / tot
    b_min = min(b['b_lo'] for b in bins)
    return {'bins_file': os.path.basename(bins_path),
            'n_bins': len(bins), 'bins': bins, 'samples': tot, 'dt_ns': 64.0,
            'span_s': tot * 64e-9, 'pre_s': pre_s, 'post_s': post_s,
            'near': near, 'near_from': z0, 'near_to': z1, 'near_n': len(raw),
            'held_off_s': fire - armed,
            'trigger': {'ch': tg.group(1), 'dir': tg.group(2),
                        'v': float(tg.group(3)), 'us': float(tg.group(4))},
            'quiet': {'a_lo': quiet[0][0], 'a_hi': quiet[0][1],
                      'b_lo': quiet[0][2], 'b_hi': quiet[0][3], 'n': len(quiet[1])},
            'identical': len(quiet[1]) == len(bins),
            'step': {'a_mv': 1000 * (after[0] - before[0]),
                     'b_mv': 1000 * (after[1] - before[1])},
            'level': {'a': a_mean, 'b': b_mean, 'b_min': b_min,
                      'drop_mv': 1000 * (a_mean - b_mean),
                      # NOT (a_mean - b_mean) / SHUNT_OHM: see PROBE_SPAN.
                      # The probes span ~69 mOhm, of which the shunt is 15.
                      'span_mohm': PROBE_SPAN['mohm'],
                      'margin_mv': 1000 * (b_mean - SPEC_FLOOR_V),
                      'margin_min_mv': 1000 * (b_min - SPEC_FLOOR_V)},
            'events': events, 'kernel_lines': lines, 'meta': meta,
            'session': sess}


def read_tolerances(path, level):
    """What each card actually ALLOWS on 3.3 V, and where we sit against it.

    THE FLOOR THIS WHOLE REPORT USED IS THE CONNECTOR'S, NOT THE CARD'S.
    `BUVL`, every "in spec" claim above and the 3.003 V line on every chart
    come from the PCI-SIG M.2 form-factor limit of +/-9 %. That is the right
    floor for the Metis only because the Metis publishes nothing narrower --
    its datasheet gives current and power and defers to the standard. Three of
    the four cards here publish +/-5 %, i.e. a floor of 3.135 V, 132 mV higher
    than the one we have been measuring against.

    So "in spec" has meant two different things depending on which card is in
    the slot, and the margin is quoted here against BOTH.
    """
    rows = []
    for r in csv.DictReader(open(path)):
        pub = r['published'].strip().lower() == 'yes'
        rows.append({
            'card': r['card'],
            'pct': float(r['tolerance_pct']) if r['tolerance_pct'].strip() else None,
            'vmin': float(r['vmin']) if r['vmin'].strip() else None,
            'vmax': float(r['vmax']) if r['vmax'].strip() else None,
            'published': pub, 'source': r['source'],
            # margin from the level MEASURED in the anchored capture, so the
            # two halves of this page cannot drift apart
            'margin_mv': (1000 * (level['b'] - float(r['vmin']))
                          if r['vmin'].strip() else None),
            'margin_min_mv': (1000 * (level['b_min'] - float(r['vmin']))
                              if r['vmin'].strip() else None),
        })
    strict = [r for r in rows if r['vmin'] is not None
              and 'connector' not in r['card'].lower()]
    tight = min(strict, key=lambda r: r['margin_min_mv']) if strict else None
    return {'rows': rows, 'file': os.path.basename(path),
            'level': level, 'tightest': tight,
            'unpublished': [r['card'] for r in rows if not r['published']]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('-o', '--outdir', default='docs/reports/3v3_investigation')
    a = ap.parse_args()
    j = lambda f: os.path.join(a.outdir, f)

    d = {'spec_floor_v': SPEC_FLOOR_V, 'rail_nominal_v': RAIL_NOMINAL_V,
         'ina228_lsb_mv': INA228_LSB_MV, 'ina228_avg_ms': INA228_AVG_MS,
         'shunt_ohm': SHUNT_OHM, 'probe_span': PROBE_SPAN,
         'scope_lsb_mv': lsb_mv(SCOPE_RANGE_MV),
         'cutoff': CUTOFF, 'generated_by': 'tools/3v3-report.py',
         'probe': read_session(j('session-axelera-only-20261205.csv'),
                               'Axelera alone, scope capturing from Start', traces=True),
         # The controlled swap. Two cold boots 7 minutes apart, firmware 1.8.0
         # in both, one variable.
         'swap_a': read_session(j('swap-A-shunt-out-20261205.csv'),
                                'without the INA228 in the 3.3 V path', traces=True),
         'swap_b': read_session(j('swap-B-shunt-in-20261205.csv'),
                                'with the INA228 in the 3.3 V path', traces=True),
         'kernel_b': read_kernel(j('kernel-swap-B-20261205.log')),
         'three': read_session(j('session-three-cards-20261205.csv'), 'three cards'),
         'no_ina': read_session(j('session-without-ina228-20261202.csv'),
                                'no INA228 in the supply'),
         'wave': read_waveform(j('waveform-at-start-500mss.csv.gz')),
         'kernel': read_kernel(j('kernel-trace-20261205-1539.log'))}
    pr, th, ni = d['probe'], d['three'], d['no_ina']
    sa, sb = d['swap_a'], d['swap_b']     # NOT `a` -- that is the arg namespace
    card = lambda se, nm: next((f for f in se['fps'] if f['card'] == nm), None)
    d['swap'] = {
        'a_fps': card(sa, 'axelera'), 'b_fps': card(sb, 'axelera'),
        'a_file': sa['file'], 'b_file': sb['file'],
        'a_start': sa['start'], 'b_start': sb['start'],
        # the rail during the failing run -- this is what rules out a brown-out
        'b_vbus': sb['ina']['v'], 'b_cur': sb['ina']['i'],
        'b_margin_mv': (1000 * (sb['ina']['v']['min'] - SPEC_FLOOR_V)) if sb['ina']['v'] else None,
        'gap_s': d['kernel_b']['gap_s'],
        'down_clock': d['kernel_b']['down_clock'],
    }
    # THE PMD2 IS THE ONLY INSTRUMENT COMMON TO BOTH RUNS. The card's own
    # INA228 cannot compare them -- in run A the shunt is out of the path, so
    # its columns describe nothing. The PMD2 sits on the PSU's ATX 3.3 V,
    # upstream of the harness and of the card, and reads the same quantity
    # whichever way the rail is wired.
    d['pmd_swap'] = {'a': {}, 'b': {}, 'whole': {}}
    for key, se in (('a', sa), ('b', sb)):
        for seg in ('idle', 'starting', 'running'):
            g = se['segments'].get(seg)
            if g and g.get('pv'):
                d['pmd_swap'][key][seg] = {'n': g['n'], 'v': g['pv'], 'i': g['pi']}
        d['pmd_swap']['whole'][key] = {'v': se['pmd']['v'], 'i': se['pmd']['i']}
    ra, rb = d['pmd_swap']['a'].get('running'), d['pmd_swap']['b'].get('running')
    ia, ib = d['pmd_swap']['a'].get('idle'), d['pmd_swap']['b'].get('idle')
    if ra and rb:
        d['pmd_swap']['run_dv_mv'] = 1000 * (rb['v']['mean'] - ra['v']['mean'])
        d['pmd_swap']['run_di'] = rb['i']['mean'] - ra['i']['mean']
    if ia and ib:
        d['pmd_swap']['idle_dv_mv'] = 1000 * (ib['v']['mean'] - ia['v']['mean'])
        d['pmd_swap']['idle_di'] = ib['i']['mean'] - ia['i']['mean']
    if ra and ia:
        d['pmd_swap']['a_load_di'] = ra['i']['mean'] - ia['i']['mean']
    if rb and ib:
        d['pmd_swap']['b_load_di'] = rb['i']['mean'] - ib['i']['mean']

    # Traces for the chart, with t = 0 at each run's OWN benchmark start. The
    # two runs began 7 minutes apart and ran for different lengths, so wall
    # clock would put them side by side rather than on top of each other; the
    # state transition is the event they share.
    for key, se in (('a', sa), ('b', sb)):
        st_ = se['series']['state']
        z = next((i for i, x in enumerate(st_) if x in ('starting', 'running')), 0)
        d['pmd_swap'][key + '_trace'] = {
            't': [i - z for i in range(len(st_))],
            'v': se['series']['pv'], 'i': se['series']['pi'],
            'cv': se['series']['iv'], 'ci': se['series']['ii'],
            'state': st_, 'zero': z, 'clocks': se['clocks'],
            # The scope's per-tick MIN and MAX, which is a BAND and not a
            # line: each pair is the extremes of ~1e6 samples at 1 us, so
            # there is no single value for that second to plot.
            'chans': [{'name': c['name'], 'min': c['min'], 'max': c['max']}
                      for c in se['scope_chans']]}
    # Where run B's Link down falls on that same aligned axis, so the chart can
    # mark it. The kernel trace is wall clock and the session is too, so this
    # is an index lookup rather than an estimate.
    d['pmd_swap']['b_down_t'] = None
    dc = d['kernel_b'].get('down_clock')
    if dc and sb['clocks']:
        try:
            d['pmd_swap']['b_down_t'] = (sb['clocks'].index(dc[:8])
                                         - d['pmd_swap']['b_trace']['zero'])
        except ValueError:
            pass

    cen = census(['logs', 'docs/data'])
    perf = lambda o: any(c['card'] == 'axelera' and c['mean'] > 100 for c in o['cards'])
    other = lambda o: any(c['card'] != 'axelera' for c in o['cards'])
    d['census'] = {'sessions': cen, 'end': CENSUS_END,
                   'no_ina_total': sum(1 for o in cen if not o['has_ina']),
                   'no_ina_ran': sum(1 for o in cen if not o['has_ina'] and perf(o)),
                   'ina_total': sum(1 for o in cen if o['has_ina']),
                   'ina_ran': sum(1 for o in cen if o['has_ina'] and perf(o)),
                   'ina_others_ran': sum(1 for o in cen if o['has_ina'] and other(o)),
                   'best': max((o for o in cen if not o['has_ina'] and perf(o)),
                               key=lambda o: len(o['cards']), default=None)}
    if th['ina']['v'] and th['pmd']['v']:
        d['drop_mv'] = 1000 * (th['pmd']['v']['mean'] - th['ina']['v']['mean'])
    d['shunt_drop'] = {'mv': 1000 * th['ina']['i']['mean'] * SHUNT_OHM,
                       'at_a': th['ina']['i']['mean'],
                       'amps_per_code': lsb_mv(SCOPE_RANGE_MV) / 1000.0 / SHUNT_OHM}
    # The block capture's coverage, stated as the fraction it is. 0.5 ms
    # against the seconds between arming and the failure is the whole reason
    # it saw nothing, and it is an argument for a trigger rather than a
    # bigger buffer: covering that gap at 2 ns needs more samples than the
    # instrument holds.
    if d['kernel']['gap_s'] is not None and d['kernel']['down_clock']:
        req = next((e for e in pr['events'] if 'block capture requested' in e['msg']), None)
        if req:
            hh, mm, ss = (int(x) for x in req['clock'].split(':'))
            dh, dm, dsec = d['kernel']['down_clock'].split(':')
            gap = (int(dh) * 3600 + int(dm) * 60 + float(dsec)) - (hh * 3600 + mm * 60 + ss)
            d['coverage'] = {
                'capture_s': d['wave']['span_ms'] / 1000.0,
                'requested_at': req['clock'], 'down_at': d['kernel']['down_clock'],
                'gap_s': gap, 'pct': 100.0 * (d['wave']['span_ms'] / 1000.0) / gap,
                'samples_needed': gap / (d['wave']['dt_ns'] / 1e9),
                'samples_held': 67108864}
    # The STREAMING capture does cover it: a MIN is the minimum of ~1e6
    # samples in that second, so the second containing Link down is measured.
    if d['kernel'].get('down_sec') and pr['clocks']:
        try:
            k = pr['clocks'].index(d['kernel']['down_sec'][:8])
        except ValueError:
            k = None
        if k is not None:
            d['at_failure'] = {
                'clock': pr['clocks'][k], 'index': k,
                'chans': [{'name': c['name'], 'min': c['min'][k], 'max': c['max'][k]}
                          for c in pr['scope_chans']],
                'iv': pr['series']['iv'][k], 'ii': pr['series']['ii'][k]}
            lo = [c['min'] for c in d['at_failure']['chans'] if c['min'] is not None]
            if lo:
                d['at_failure']['lowest'] = min(lo)
                d['at_failure']['margin_mv'] = 1000 * (min(lo) - SPEC_FLOOR_V)
    lows = [c['stats']['min'] for c in d['wave']['channels']]
    d['rail_ok'] = {'lowest_v': min(lows), 'margin_mv': 1000 * (min(lows) - SPEC_FLOOR_V),
                    'samples': d['wave']['n'], 'dt_ns': d['wave']['dt_ns'],
                    'stream_ticks': pr['scope_live_rows']}

    d['deep'] = read_deep(j('capture-64ns-20261205-bins.csv'),
                          j('capture-64ns-20261205-start.csv'),
                          read_kernel(j('kernel-64ns-20261205.log')),
                          read_session(j('session-64ns-20261205.csv'),
                                       'with the INA228, 64 ns x 67 108 864', traces=True))

    d['event'] = read_event(j('event-20261206-bins.csv'),
                            j('event-20261206-zoom.csv'),
                            j('event-20261206-steps.csv'),
                            j('event-20261206-dwell.csv'),
                            j('kernel-20261206.log'),
                            read_session(j('session-20261206.csv'),
                                         'the manual wide capture', traces=True))

    d['take02'] = read_take02(j('take02-20261206-bins.csv'),
                              j('take02-20261206-linkdown.csv'),
                              j('take02-20261206.meta'),
                              j('kernel-take02-20261206.log'),
                              read_session(j('session-take02-20261206.csv'),
                                           'take02, triggered and anchored',
                                           traces=True))

    d['tol'] = read_tolerances(j('tolerances.csv'), d['take02']['level'])

    d['trig'] = read_trig(j('capture-trig-20261205-bins.csv'),
                          j('capture-trig-20261205-linkdown.csv'),
                          j('capture-trig-20261205.meta'),
                          j('kernel-trig-20261205.log'),
                          read_session(j('session-trig-20261205.csv'),
                                       'with the INA228, triggered', traces=True))

    # HOW THE TWO CHANNELS SIT RELATIVE TO EACH OTHER, per capture. Across a
    # shunt the card side must read LOWER than the supply side by the drop, so
    # a capture where one channel's band ENCLOSES the other's is telling us
    # something other than a DC offset and has to be visible as such.
    def geometry(name, chans, lo_key, hi_key):
        if len(chans) != 2:
            return None
        a, b = chans
        lo = [(x, y) for x, y in zip(a[lo_key], b[lo_key])
              if x is not None and y is not None]
        hi = [(x, y) for x, y in zip(a[hi_key], b[hi_key])
              if x is not None and y is not None]
        if not lo or not hi:
            return None
        pair = [(al, ah, bl, bh) for (al, bl), (ah, bh) in zip(lo, hi)]
        enclosed = sum(1 for al, ah, bl, bh in pair if al >= bl and ah <= bh)
        dlo = 1000 * (sum(x for x, _ in lo) / len(lo) - sum(y for _, y in lo) / len(lo))
        dhi = 1000 * (sum(x for x, _ in hi) / len(hi) - sum(y for _, y in hi) / len(hi))
        return {'capture': name, 'a': a['name'], 'b': b['name'],
                'dlo_mv': dlo, 'dhi_mv': dhi,
                'dlo_codes': dlo / lsb_mv(SCOPE_RANGE_MV), 'dhi_codes': dhi / lsb_mv(SCOPE_RANGE_MV),
                'n': len(pair), 'enclosed': enclosed,
                # a clean offset moves both edges the same way by the same amount
                'offset': dlo > 0 and dhi > 0, 'encloses': enclosed == len(pair)}

    d['geometry'] = [g for g in (
        geometry('waveform at 2 ns', d['wave']['channels'], 'env_lo', 'env_hi'),
        geometry('streaming, the 15:39 failure', d['probe']['scope_chans'], 'min', 'max'),
        geometry('streaming, with INA228', d['pmd_swap']['b_trace']['chans'], 'min', 'max'),
    ) if g]

    os.makedirs(a.outdir, exist_ok=True)
    with open(j('data.js'), 'w') as fh:
        fh.write('/* generated by %s -- do not edit */\n' % d['generated_by'])
        fh.write('const RAIL = ' + json.dumps(d, separators=(',', ':'), allow_nan=False) + ';\n')
    c = d['census']
    print('wrote', j('data.js'), os.path.getsize(j('data.js')), 'bytes')
    print('  census since %s: WITHOUT INA228 %d/%d ran the Axelera; WITH %d/%d '
          '(other cards ran in %d of those)'
          % (CUTOFF, c['no_ina_ran'], c['no_ina_total'], c['ina_ran'], c['ina_total'],
             c['ina_others_ran']))
    print('  waveform: %d samples at %.2f ns, lowest %.4f V (%+.0f mV vs floor)'
          % (d['wave']['n'], d['wave']['dt_ns'], d['rail_ok']['lowest_v'],
             d['rail_ok']['margin_mv']))
    print('  kernel: Link down %.3f s after the firmware reload, at %s'
          % (d['kernel']['gap_s'] or 0, d['kernel']['down_clock']))
    if 'coverage' in d:
        c2 = d['coverage']
        print('  block capture covered %.4f %% of the %.1f s from arming to Link down'
              % (c2['pct'], c2['gap_s']))
    if 'at_failure' in d:
        f = d['at_failure']
        print('  STREAMING at %s (the Link-down second): lowest %.4f V, %+.0f mV vs floor'
              % (f['clock'], f['lowest'], f['margin_mv']))
    print('  PSU -> card drop: %.0f mV' % d.get('drop_mv', 0))
    sw = d['swap']
    print('  SWAP  without INA228: %s fps   with INA228: %s fps'
          % ('%.0f' % sw['a_fps']['mean'] if sw['a_fps'] else 'none',
             '%.0f' % sw['b_fps']['mean'] if sw['b_fps'] else 'none'))
    print('        B rail held %.4f-%.4f V (%+.0f mV vs floor); Link down %.2f s after reload'
          % (sw['b_vbus']['min'], sw['b_vbus']['max'], sw['b_margin_mv'], sw['gap_s'] or 0))

    # How far below the limit the card-side channel sits, and FOR HOW LONG --
    # it matters whether this is an event at the failure or a standing state.
    bt = d['pmd_swap']['b_trace']
    for c in bt['chans']:
        below = [(t, v) for t, v in zip(bt['t'], c['min'])
                 if v is not None and v < SPEC_FLOOR_V]
        live = [v for v in c['min'] if v is not None]
        c['below_n'] = len(below)
        c['live_n'] = len(live)
        c['lowest'] = min(live) if live else None
        c['first_below_t'] = below[0][0] if below else None
        c['below_before_start'] = sum(1 for t, _ in below if t < 0)
    ps = d['pmd_swap']
    print('  PMD2 (PSU rail, common to both): idle dV %+.1f mV / dI %+.3f A;  '
          'running dV %+.1f mV / dI %+.3f A'
          % (ps.get('idle_dv_mv', 0), ps.get('idle_di', 0),
             ps.get('run_dv_mv', 0), ps.get('run_di', 0)))
    for g in d['geometry']:
        print('  geometry %-32s A-B: lo %+7.1f mV (%+.2f codes)  hi %+7.1f mV (%+.2f codes)  '
              'A inside B on %d/%d  -> %s'
              % (g['capture'], g['dlo_mv'], g['dlo_codes'], g['dhi_mv'], g['dhi_codes'],
                 g['enclosed'], g['n'],
                 'B ENCLOSES A' if g['encloses'] else
                 ('clean offset, B below A' if g['offset'] else 'mixed')))
    for c in bt['chans']:
        print('  scope run B %-5s lowest %.4f V, below %.3f on %d of %d ticks '
              '(%d of them BEFORE the start)'
              % (c['name'], c['lowest'] or 0, SPEC_FLOOR_V, c['below_n'], c['live_n'],
                 c['below_before_start']))


if __name__ == '__main__':
    main()
