#!/usr/bin/env python3
"""Trim a PicoScope CSV export to a window around the trigger.

    tools/pico-trim.py in.csv[.gz] out.csv.gz --window-ms 1.0

A 500 MS/s capture over 5 ms is ~84 MB of text, and the part that carries
anything is a fraction of it: the 8-bit front end emits a dozen distinct
levels, so nearly every row is a repeat.  This keeps +/-window-ms around
t = 0 and writes the same two-line PicoScope header, so the result is still a
valid export and `tools/3v3-report.py` reads it unchanged.

WHAT A TRIM COSTS, AND WHY THIS ONE IS SAFE.  Any statistic counted over the
capture scales with its length, so trimming silently changes it.  On the
2026-12-05 capture every DEEP excursion (>= 2 codes below the floor) and both
channel minima are inside +/-0.2 ms, so they survive any window down to that;
what shrinks is the count of SHALLOW crossings, which are the ripple's bottom
edge dancing across a threshold that sits inside the quantisation band and are
not events at all.  Check that before trusting a trim on a different capture:
run it, compare the deep counts and the minima, and only then throw the
original away.
"""
import argparse, csv, gzip, os, sys


def opener(path, mode):
    return gzip.open(path, mode) if path.endswith('.gz') else open(path, mode)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--window-ms', type=float, required=True,
                    help='keep +/- this many ms around t = 0')
    a = ap.parse_args()
    w = abs(a.window_ms)

    kept = total = 0
    lo = hi = None
    with opener(a.src, 'rt') as fin, opener(a.dst, 'wt') as fout:
        r = csv.reader(fin)
        head, units = next(r), next(r)
        fout.write(','.join(head) + '\n')
        fout.write(','.join(units) + '\n')
        for row in r:
            if len(row) < 2 or not row[0].strip():
                continue
            try:
                t = float(row[0])
            except ValueError:
                continue
            total += 1
            if -w <= t <= w:
                kept += 1
                lo = t if lo is None else lo
                hi = t
                fout.write(','.join(row) + '\n')
    si, so = os.path.getsize(a.src), os.path.getsize(a.dst)
    print('kept %d of %d samples (%.1f%%), %.5f..%.5f ms'
          % (kept, total, 100.0 * kept / total, lo, hi))
    print('%s %.1f MB -> %s %.1f MB (%.1f%%)'
          % (os.path.basename(a.src), si / 1048576,
             os.path.basename(a.dst), so / 1048576, 100.0 * so / si))


if __name__ == '__main__':
    main()
