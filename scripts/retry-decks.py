#!/usr/bin/env python3
"""Run the random-deck simulation (tests/engine/test_marvin_retry_decks.c) in parallel, and compare two runs.

  retry-decks.py run EXE OUT.csv [--variant place|series|plain|real-...] [--count N] [--first SEED] [--jobs N] [--chunk N]
  retry-decks.py summary FILE.csv
  retry-decks.py compare A.csv B.csv        A/B of two engine builds, seed by seed (differences are B - A)

EXE is copied to a temporary folder first, so rebuilding it during a run does no harm. Children run at idle priority.
In a series run a seed has three tapes: the tables count tapes, the seed-by-seed comparison counts seeds.
"""
import argparse
import csv
import glob
import math
import os
import random
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait

FIELDS = ("variant,seed,tape,class,kind,failed,fail_bits,hostile,giveups,sections,winds,dirt,landings,late,"
          "err_med,err_p90,dropped,extra_s,text,lead_sum,leads").split(",")
MSYS_BIN = r"C:\msys64\ucrt64\bin"


# ---------------------------------------------------------------- run

def read_rows(path):
    """The complete rows of a CSV; a line cut short by a crash is left out."""
    rows = []
    if os.path.exists(path):
        with open(path, newline="", encoding="utf-8", errors="replace") as f:
            for r in csv.DictReader(f):
                r.setdefault("lead_sum", "0")       # (files of before the lead-in was counted)
                r.setdefault("leads", "0")
                if None in r or any(r.get(k) is None for k in FIELDS):
                    continue
                try:
                    int(r["seed"]), int(r["tape"]), float(r["extra_s"])
                except ValueError:
                    continue
                rows.append(r)
    return rows


def key(r):
    return int(r["seed"]), int(r["tape"])


def write_rows(path, rows):
    with open(path, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, FIELDS, lineterminator="\n")
        w.writeheader()
        w.writerows(rows)


def cmd_run(a):
    if a.count < 1 or a.first < 0:
        sys.exit("--count must be at least 1 and --first at least 0")
    jobs = a.jobs or max(1, (os.cpu_count() or 1) - 4)
    # plain mode re-runs its fixed seeds in every process: fewer, bigger chunks
    chunk = a.chunk or (50 if a.variant == "plain" else 10)
    env = dict(os.environ)
    env.pop("MARVIN_TEST_LOG", None)
    if os.path.isdir(MSYS_BIN):
        env["PATH"] = MSYS_BIN + os.pathsep + env.get("PATH", "")
    flags = {}
    if os.name == "nt":
        flags["creationflags"] = subprocess.IDLE_PRIORITY_CLASS
    else:
        os.nice(19 - os.nice(0))        # the children inherit it

    tmp = tempfile.mkdtemp(prefix="retry-decks-")
    live, lock, stop = set(), threading.Lock(), threading.Event()
    try:
        exe = shutil.copy2(a.exe, tmp)
        for dll in glob.glob(os.path.join(glob.escape(os.path.dirname(os.path.abspath(a.exe))), "*.dll")):
            shutil.copy2(dll, tmp)
        print(f"note: running a copy of {a.exe} in {tmp}; a rebuild now does not change this run")

        def one(first, n):
            part = os.path.join(tmp, f"{first}.csv")
            cmd = [exe] + ([] if a.variant == "plain" else a.variant.split("-")) + [str(n), str(first)]
            with lock:
                if stop.is_set():
                    return first, n, [], 0
                p = subprocess.Popen(cmd, env=dict(env, MARVIN_TEST_CSV=part), cwd=tmp, stdin=subprocess.DEVNULL,
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **flags)
                live.add(p)
            code = p.wait()
            with lock:
                live.discard(p)
            got = {}
            for r in read_rows(part):
                if first <= int(r["seed"]) < first + n:
                    got.setdefault(key(r), r)
            return first, n, list(got.values()), code

        rows, crashes, done, t0, said = [], [], 0, time.time(), 0.0
        end = a.first + a.count
        tapes = (0, 1, 2) if a.variant == "series" else (0,)
        pool = ThreadPoolExecutor(jobs)
        try:
            left = {pool.submit(one, s, min(chunk, end - s)) for s in range(a.first, end, chunk)}
            while left:
                ready, left = wait(left, timeout=0.5, return_when=FIRST_COMPLETED)      # (a timeout: Ctrl+C gets in)
                for f in ready:
                    first, n, got, code = f.result()
                    rows += got
                    done += n
                    have = {key(r) for r in got}
                    lost = [s for s in range(first, first + n) if any((s, t) not in have for t in tapes)]
                    if code not in (0, 1) or lost:
                        msg = f"CRASH: seeds {first}..{first + n - 1}: exit code {code}"
                        if lost:
                            msg += f", rows missing for {len(lost)} seed(s), first {lost[0]}"
                        crashes.append(msg)
                        print(msg, flush=True)
                if ready and (time.time() - said >= 10 or not left):
                    said = time.time()
                    eta = (said - t0) / done * (a.count - done)
                    print(f"{done}/{a.count} decks, {said - t0:.0f} s, about {eta:.0f} s left", flush=True)
        finally:
            stop.set()
            with lock:
                for p in live:
                    p.kill()
            pool.shutdown(wait=True, cancel_futures=True)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    rows.sort(key=key)
    write_rows(a.out, rows)
    print(f"{len(rows)} rows written to {a.out}\n")
    summary(rows)
    if crashes:
        print(f"\n{len(crashes)} chunk(s) crashed or lost rows:")
        print("\n".join(sorted(crashes)))
        return 2
    return 0


# ---------------------------------------------------------------- figures

def hostile(r):
    return r["class"] == "hostile" or r["hostile"] == "1"


def num(r, k):
    try:
        return float(r[k])
    except ValueError:
        return 0.0


def ratio(a, b, scale=1.0):
    return scale * a / b if b else None


def median(v):
    return statistics.median(v) if v else None


# (heading, decimals)
COLUMNS = [("decks", 0), ("fail%", 2), ("gaveup%", 2), ("gu/100sec", 2), ("dirt/deck", 2), ("winds/sec", 3),
           ("extra_s/sec", 2), ("late%", 2), ("err_med", 2), ("err_p90", 2), ("dropped", 0), ("lead", 2)]


def figures(rows):
    n = len(rows)

    def total(k):
        return sum(num(r, k) for r in rows)

    landed = [r for r in rows if num(r, "landings") > 0]        # without a landing there is no error to speak of
    return [n,
            ratio(sum(num(r, "failed") != 0 for r in rows), n, 100),
            ratio(sum(num(r, "giveups") > 0 for r in rows), n, 100),
            ratio(total("giveups"), total("sections"), 100),
            ratio(total("dirt"), n),
            ratio(total("winds"), total("sections")),
            ratio(total("extra_s"), total("sections")),
            ratio(total("late"), total("landings"), 100),
            median([num(r, "err_med") for r in landed if r["err_med"]]),
            median([num(r, "err_p90") for r in landed if r["err_p90"]]),
            sum(num(r, "dropped") > 0 for r in rows),
            ratio(total("lead_sum"), total("leads"))]


def groups(rows):
    """(name, predicate) of the lines of a table, those that have rows."""
    def sane(field, value):
        return lambda r: not hostile(r) and r[field] == value

    g = [(f"class {c}", sane("class", c)) for c in ("old", "new")]
    g += [(f"kind {k}", sane("kind", k)) for k in ("DV", "DVslow", "HDV")]
    if any(r["variant"] == "series" for r in rows):
        g += [(f"tape {t}", sane("tape", t)) for t in ("0", "1", "2")]
    g += [("total", lambda r: not hostile(r)), ("hostile (apart)", hostile)]
    return [(name, p) for name, p in g if any(p(r) for r in rows)]


def cell(v, dec, signed=False):
    if v is None:
        return "-"
    return f"{v:{'+' if signed else ''}.{dec}f}"


def line(name, values, signed=False):
    out = f"{name:<18}"
    for (head, dec), v in zip(COLUMNS, values):
        out += f" {cell(v, dec, signed):>{max(len(head), 7)}}"
    print(out)


def header():
    print(f"{'':<18}" + "".join(f" {h:>{max(len(h), 7)}}" for h, _ in COLUMNS))


def summary(rows):
    if not rows:
        print("no rows")
        return
    header()
    for name, p in groups(rows):
        line(name, figures([r for r in rows if p(r)]))


# ---------------------------------------------------------------- compare

def sign_test(a, b):
    """Two-sided exact sign test: a changes one way, b the other."""
    n = a + b
    if not n:
        return 1.0
    term = tail = 1
    for i in range(min(a, b)):
        term = term * (n - i) // (i + 1)
        tail += term
    return min(1.0, 2 * tail / (1 << n))


def bootstrap(d, resamples=4000):
    """95 % interval of the mean of d."""
    rng = random.Random(1)
    means = sorted(sum(rng.choices(d, k=len(d))) / len(d) for _ in range(resamples))
    return means[int(0.025 * resamples)], means[int(0.975 * resamples) - 1]


def per_seed(rows):
    out = {}
    for r in rows:
        s = out.setdefault(int(r["seed"]), {"failed": False, "giveups": 0.0, "extra_s": 0.0})
        s["failed"] |= num(r, "failed") != 0
        s["giveups"] += num(r, "giveups")
        s["extra_s"] += num(r, "extra_s")
    return out


def changes(title, seeds, what):
    print(f"  {title}: {len(seeds)}" + (f" ({what} {' '.join(map(str, seeds[:30]))})" if seeds else ""))


def paired(title, sa, sb):
    seeds = sorted(sa)
    print(f"\n{title}: {len(seeds)} seeds")
    worse = [s for s in seeds if sb[s]["failed"] and not sa[s]["failed"]]
    better = [s for s in seeds if sa[s]["failed"] and not sb[s]["failed"]]
    changes("newly fail", worse, "seeds")
    changes("newly pass", better, "seeds")
    print(f"  failures, sign test p = {sign_test(len(worse), len(better)):.4g}")
    more = [s for s in seeds if sb[s]["giveups"] > sa[s]["giveups"]]
    fewer = [s for s in seeds if sb[s]["giveups"] < sa[s]["giveups"]]
    changes("more give-ups", more, "seeds")
    changes("fewer give-ups", fewer, "seeds")
    print(f"  give-ups, sign test p = {sign_test(len(more), len(fewer)):.4g}")
    d = [sb[s]["extra_s"] - sa[s]["extra_s"] for s in seeds]
    lo, hi = bootstrap(d)
    print(f"  extra_s per deck: mean difference {sum(d) / len(d):+.2f} s, bootstrap 95 % {lo:+.2f} .. {hi:+.2f}")


def compare(a, b):
    da, db = {key(r): r for r in a}, {key(r): r for r in b}
    both = sorted(da.keys() & db.keys())
    seeds = {s for s, _ in both}
    out_a = len({s for s, _ in da.keys() - db.keys()})
    out_b = len({s for s, _ in db.keys() - da.keys()})
    print(f"{len(seeds)} seeds in both ({len(both)} rows); left out: {out_a} seed(s) only in A, {out_b} only in B")
    if not both:
        return 1
    ra, rb = [da[k] for k in both], [db[k] for k in both]
    if {r["variant"] for r in ra} != {r["variant"] for r in rb}:
        print("WARNING: the two files are of different variants")
    other = sorted({k[0] for k in both if any(da[k][f] != db[k][f] for f in ("class", "kind", "text"))})
    if other:
        print(f"WARNING: {len(other)} seed(s) are not the same deck in A and B (class, kind or text), e.g. "
              + " ".join(map(str, other[:5])))
    print()
    header()
    for name, p in groups(ra + rb):
        # a row's group is decided by A, so both lines are of the same decks
        keys = [k for k in both if p(da[k])]
        if not keys:
            continue
        fa, fb = figures([da[k] for k in keys]), figures([db[k] for k in keys])
        print(name)
        line("  A", fa)
        line("  B", fb)
        line("  B - A", [None if x is None or y is None else y - x for x, y in zip(fa, fb)], True)
    for title, want in (("Seed by seed", False), ("Hostile decks, seed by seed", True)):
        keys = [k for k in both if hostile(da[k]) == want]
        if keys:
            paired(title, per_seed([da[k] for k in keys]), per_seed([db[k] for k in keys]))
    return 0


# ----------------------------------------------------------------

def load(path):
    if not os.path.isfile(path):
        sys.exit(f"no such file: {path}")
    return read_rows(path)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("run", help="run decks in parallel")
    p.add_argument("exe")
    p.add_argument("out")
    p.add_argument("--variant", default="place",
                   choices=("place", "series", "plain", "real-dsr1500", "real-mv890", "real-hc1e"))
    p.add_argument("--count", type=int, default=4000)
    p.add_argument("--first", type=int, default=0)
    p.add_argument("--jobs", type=int, help="default: cores - 4")
    p.add_argument("--chunk", type=int, help="seeds per process; default 10 (plain: 50)")
    p = sub.add_parser("summary", help="table of one run")
    p.add_argument("file")
    p = sub.add_parser("compare", help="compare two runs seed by seed")
    p.add_argument("a")
    p.add_argument("b")
    a = ap.parse_args()
    if a.cmd == "run":
        if not os.path.isfile(a.exe):
            sys.exit(f"no such file: {a.exe}")
        return cmd_run(a)
    if a.cmd == "summary":
        summary(load(a.file))
        return 0
    return compare(load(a.a), load(a.b))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\ninterrupted", file=sys.stderr)
        sys.exit(130)
