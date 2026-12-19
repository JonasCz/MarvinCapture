#!/usr/bin/env python3 -I
"""Board-mapping experiments E1, E2, E4, E5 on the 700-USB (docs/handoff/board-unknowns.md 3.1).

Usage (from the repository root, device attached):
  python3 -I scripts/hw/board_map_700.py DEV700 [DEV500] [--only E1,E2,E4,E5] [--dry-run]
  python3 -I scripts/hw/board_map_700.py --selftest      # offline, no device: fake tools + fixtures
  python3 -I scripts/hw/board_map_700.py --parse FILE    # parse one saved pinmon output

DEV700 / DEV500 are the ids MarvinCaptureCLI lists (usb:2-1 or the serial, e.g. 61702907). DEV500 is only
needed for E5 (the 500 captures the 700's composite output). See docs/handoff/board-map-runbook.md.

Everything the script sends to the 700 goes through one whitelist (Tool.check): MarvinFpgaTool with
load of the pin monitor image, pinmon, regs, i2c-wr / i2c-rd to 0x4a and 0x54 only (writes to the
SAA7113 only at 0x11 / 0x12), reset / release of 4a and 54. No EEPROM address, no op 81, no other
image, no stream commands. The 500 only ever sees MarvinCaptureCLI.
"""
import argparse, datetime, json, os, re, shutil, signal, subprocess, sys, tempfile, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
FIX = os.path.join(HERE, "board_map_fixtures")
PINMON_RBF = "fpga/pinmon/out/pinmon.rbf"
UNKNOWN = [10, 11, 12, 25, 26, 27, 28] + list(range(31, 43)) + [54, 56, 58, 60, 62, 126]
# pad lists the pin monitor image may be linted against (docs/reference/fpga-tool.md "The pin monitor's pads")
PM_ALLOW = {1, 2, 3, 4, 5, 6, 7, 144, 127, 128, 130, 131, 132}
PM_OD = {143}
SAA, ADV = "4a", "54"


class Abort(Exception):
    pass


# ---------------------------------------------------------------- parsing the tool output

ROW = re.compile(r"^\s*(\d+)\s+(\d+)\s+(.*?)\s+([01])\s+(\d+\.\d)\s+(\d+(?:\.\d+)?|toggling|-)(\s+\(.*\))?\s*$")


def parse_pinmon(text):
    """MarvinFpgaTool pinmon output -> {'snaps','secs','i2c','freq','pads':{pin:{...}}}.
    edges: edges/s (float), or for --i2c True ('toggling') / False; None when the tool printed '-'."""
    r = {"snaps": None, "secs": None, "i2c": "polled" in text, "freq": "", "pads": {}}
    m = re.search(r"(\d+) snapshots over ([\d.]+) s", text)
    if m:
        r["snaps"], r["secs"] = int(m.group(1)), float(m.group(2))
    m = re.search(r"^(LLC .*)$", text, re.M)
    if m:
        r["freq"] = m.group(1).strip()
    for line in text.splitlines():
        m = ROW.match(line)
        if not m:
            continue
        e = m.group(6)
        edges = True if e == "toggling" else None if e == "-" else float(e)
        if r["i2c"] and e == "-":
            edges = False
        r["pads"][int(m.group(2))] = {"idx": int(m.group(1)), "net": m.group(3).strip(), "level": int(m.group(4)),
                                      "high": float(m.group(5)), "edges": edges, "fast": bool(m.group(7))}
    return r


def classify(p):
    """One pad of a parsed run -> (class, text). class: toggle / zero / one / mixed."""
    e = p["edges"]
    if e is True:
        return "toggle", "toggling"
    if isinstance(e, float) and e > 0:
        return "toggle", ("%.0f/s" % e) if e < 10000 else ("%.1fk/s" % (e / 1000))
    if p["high"] <= 0.5:
        return "zero", "0"
    if p["high"] >= 99.5:
        return "one", "1"
    return "mixed", "%.0f%%hi" % p["high"]


def steady(p):
    """0 / 1 for a pad that does not toggle and sits at one level, else None."""
    c, _ = classify(p)
    return {"zero": 0, "one": 1}.get(c)


def parse_i2c_rd(text):
    """'i2c 4a [11]: 0c 02' -> (sub, [bytes])"""
    m = re.search(r"i2c ([0-9a-f]{2}) \[([0-9a-f]{2})\]:((?: [0-9a-f]{2})+)", text)
    return (int(m.group(2), 16), [int(x, 16) for x in m.group(3).split()]) if m else None


# ---------------------------------------------------------------- analysis (summary tables)

def e1_summary(runs):
    """runs: ordered {label: parsed}. Returns (markdown, {pin: verdict})."""
    labels = list(runs)
    out = ["| pad | net | " + " | ".join(labels) + " | verdict |", "|---|---|" + "---|" * (len(labels) + 1)]
    verdicts = {}
    for pin in UNKNOWN:
        cells, cls = [], []
        net = ""
        for lb in labels:
            p = runs[lb]["pads"].get(pin)
            if not p:
                cells.append("?")
                continue
            c, t = classify(p)
            cells.append(t)
            cls.append(c)
            net = net or p["net"]
        if not cls:
            v = "no data"
        elif all(c == "zero" for c in cls):
            v = "STEADY 0 (PA1 candidate, or pull-down / strap)"
        elif all(c == "one" for c in cls):
            v = "floating 1 (undriven / pull-up)"
        elif all(c == "toggle" for c in cls):
            v = "TOGGLING (clock / sync)"
        elif len(set(cls)) > 1:
            v = "varies between runs: " + ",".join(sorted(set(cls)))
        else:
            v = "mixed"
        verdicts[pin] = v
        out.append("| %d | %s | %s | %s |" % (pin, net, " | ".join(cells), v))
    return "\n".join(out), verdicts


def level_of(p):
    if p["edges"] is True or (isinstance(p["edges"], float) and p["edges"] > 0):
        return None
    return 0 if p["high"] <= 5 else 1 if p["high"] >= 95 else None


def e2_analysis(steps):
    """steps: label -> parsed. Labels: A (11=0c), B (2c), C (8c), D (08), E (0c again), opt (12=b7, optional)."""
    res = {"RTS0": [], "RTS1": [], "RTCO": []}
    for pin in UNKNOWN:
        lv = {k: level_of(steps[k]["pads"][pin]) if pin in steps[k]["pads"] else None for k in "ABCDE" if k in steps}
        if len(lv) < 3:
            continue
        if lv.get("A") == 0 and lv.get("B") == 1 and lv.get("C") == 0 and lv.get("E", 0) == 0:
            res["RTS0"].append(pin)
        if lv.get("A") == 0 and lv.get("B") == 0 and lv.get("C") == 1 and lv.get("E", 0) == 0:
            res["RTS1"].append(pin)
        if "D" in steps and pin in steps["A"]["pads"] and pin in steps["D"]["pads"]:
            ea, ed = steps["A"]["pads"][pin]["edges"], steps["D"]["pads"][pin]["edges"]
            ea = ea if ea is not True else 1.0
            ed = ed if ed is not True else 1.0
            if (ea or 0) > 0 and not ed:
                res["RTCO"].append(pin)
    hints = []
    if "opt" in steps:
        for pin, p in steps["opt"]["pads"].items():
            if pin in UNKNOWN and isinstance(p["edges"], float):
                if 12000 <= p["edges"] <= 35000:
                    hints.append("pad %d: %.0f edges/s (about the 15.6 kHz line rate: HREF)" % (pin, p["edges"]))
                elif 40 <= p["edges"] <= 110:
                    hints.append("pad %d: %.0f edges/s (about the field rate: VS)" % (pin, p["edges"]))
    return res, hints


# ---------------------------------------------------------------- running tools

class Tool:
    def __init__(self, a, outdir):
        self.a, self.outdir, self.n, self.ncmd = a, outdir, 0, 0
        self.fpga = os.path.join(a.bin_dir, "MarvinFpgaTool")
        self.cli = os.path.join(a.bin_dir, "MarvinCaptureCLI")

    def check(self, args):
        """The whitelist. args = MarvinFpgaTool arguments after -d ID."""
        h = lambda s: re.fullmatch(r"[0-9a-f]{2}", s) is not None
        c, r = args[0], args[1:]
        ok = False
        if c == "load":
            ok = r == [PINMON_RBF, "--design", "d"]
        elif c == "regs":
            ok = not r
        elif c == "pinmon":
            ok = bool(re.fullmatch(r"--secs [1-9]\d?( --i2c --alt 1)?", " ".join(r)))
        elif c in ("reset", "release"):
            ok = len(r) == 1 and r[0] in (SAA, ADV)
        elif c == "i2c-rd":
            ok = len(r) in (2, 3) and r[0] in (SAA, ADV) and h(r[1]) and (len(r) == 2 or re.fullmatch(r"[0-9a-f]{1,2}", r[2]) is not None)
        elif c == "i2c-wr":
            ok = len(r) >= 3 and all(h(x) for x in r) and r[0] in (SAA, ADV) and (
                r[0] == ADV and len(r) <= 8 or r[0] == SAA and r[1] in ("11", "12") and len(r) == 3)
        if not ok:
            raise Abort("refused by the script's whitelist: MarvinFpgaTool " + " ".join(args))

    def _log(self, label, cmd, rc, text):
        self.n += 1
        fn = os.path.join(self.outdir, "%02d-%s.txt" % (self.n, label))
        with open(fn, "w") as f:
            f.write("$ %s\nexit %s\n\n%s" % (" ".join(cmd), rc, text))

    def run(self, label, cmd, timeout, quiet=False):
        print("  $ " + " ".join(cmd))
        self.ncmd += 1
        if self.a.interrupt_after and self.ncmd > self.a.interrupt_after:
            self.a.interrupt_after = 0
            raise KeyboardInterrupt
        if self.a.dry_run:
            return 0, ""
        try:
            p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout,
                               cwd=ROOT)
            rc, text = p.returncode, p.stdout
        except subprocess.TimeoutExpired as e:
            rc, text = "timeout", (e.stdout or b"").decode() if isinstance(e.stdout, bytes) else (e.stdout or "")
        self._log(label, cmd, rc, text)
        if not quiet:
            lines = text.rstrip().splitlines()
            for ln in (lines if len(lines) <= 10 else lines[:2] + ["    ... (%d lines, see the file)" % len(lines)]):
                print("    " + ln)
        return rc, text

    def t(self, label, *args, timeout=60, ignore_rc=False, quiet=False):
        self.check(list(args))
        rc, text = self.run(label, [self.fpga, "-d", self.a.dev700] + list(args), timeout, quiet)
        if rc != 0 and not ignore_rc:
            raise Abort("%s failed (exit %s)" % (" ".join(args), rc))
        return text

    def capture(self, label, out, secs):
        cmd = [self.cli, "-d", self.a.dev500, "-i", "composite", "--capture", out, "--wait", "wallclock=00:00:%02d" % secs]
        rc, text = self.run(label, cmd, secs + 60)
        return rc, text


def pinmon(T, label, secs=2, i2c=False):
    args = ["pinmon", "--secs", str(secs)] + (["--i2c", "--alt", "1"] if i2c else [])
    text = T.t(label, *args, timeout=secs + 40, quiet=True)
    if T.a.dry_run:
        return parse_pinmon("")
    r = parse_pinmon(text)
    if not r["pads"]:
        raise Abort("no pad table in the pinmon output (is the pin monitor image loaded?)")
    print("    %s snapshots over %s s; %s" % (r["snaps"], r["secs"], r["freq"]))
    return r


# ---------------------------------------------------------------- the experiments

class Board:
    """What the script changed, so that cleanup restores exactly that."""
    saa_regs = False
    saa_ce_low = False
    adv_touched = False


def ask(a, msg, default=""):
    """Enter = go on; s = skip this experiment; q = quit (restoring)."""
    print("\n>>> " + msg)
    if a.dry_run or a.no_prompt:
        print("    [%s]" % ("dry run" if a.dry_run else "no-prompt"))
        return default or "go"
    s = input("    Enter = go, s = skip, q = quit: ").strip().lower()
    if s == "q":
        raise Abort("quit by the owner")
    return "skip" if s == "s" else "go"


def yesno(a, msg, default="n"):
    print("\n>>> " + msg)
    if a.dry_run or a.no_prompt:
        print("    [%s: %s]" % ("dry run" if a.dry_run else "no-prompt", default))
        return default == "y"
    return input("    y/N: ").strip().lower() == "y"


def exp_e1(T, a, R):
    if ask(a, "E1 part 1: NO video source on the 700 (unplug composite and S-Video inputs). Pin monitor, alt 3 and alt 1.") == "skip":
        return "skipped"
    runs = {"nosrc alt3": pinmon(T, "e1-nosrc-alt3", 3), "nosrc alt1": pinmon(T, "e1-nosrc-alt1", 3, i2c=True)}
    if ask(a, "E1 part 2: connect a COMPOSITE source (camera or player with a picture) to the 700's composite input.") != "skip":
        runs["src alt3"] = pinmon(T, "e1-src-alt3", 3)
        runs["src alt1"] = pinmon(T, "e1-src-alt1", 3, i2c=True)
    md, v = e1_summary(runs)
    R["E1"] = {"verdicts": v}
    return md


def exp_e2(T, a, R):
    if ask(a, "E2: SAA7113 RTS0 / RTS1 / RTCO. Changes SAA7113 regs 0x11 / 0x12 (restored at the end). Video source: not needed.") == "skip":
        return "skipped"
    rd = parse_i2c_rd(T.t("e2-read-11-12", "i2c-rd", SAA, "11", "2"))
    if rd and rd[1][:2] != [0x0c, 0x02]:
        print("    NOTE: regs 11/12 read %s, not 0c 02; the script restores 0c / 02 as the handoff specifies" %
              " ".join("%02x" % x for x in rd[1]))
    R["E2_initial_11_12"] = rd[1][:2] if rd else None
    Board.saa_regs = True
    T.t("e2-12-22", "i2c-wr", SAA, "12", "22")
    steps = {}
    for key, val in (("A", "0c"), ("B", "2c"), ("C", "8c"), ("D", "08"), ("E", "0c")):
        T.t("e2-11-" + val + "-" + key, "i2c-wr", SAA, "11", val)
        time.sleep(0.05) if not a.dry_run else None
        steps[key] = pinmon(T, "e2-pinmon-" + key, 2)
    if yesno(a, "Optional: with a composite source attached, set 0x12 = b7 (RTS0 = HREF, RTS1 = VS)? Needs a picture source."):
        T.t("e2-12-b7", "i2c-wr", SAA, "12", "b7")
        steps["opt"] = pinmon(T, "e2-pinmon-opt", 2)
    res, hints = e2_analysis(steps)
    T.t("e2-restore-12", "i2c-wr", SAA, "12", "02")
    T.t("e2-restore-11", "i2c-wr", SAA, "11", "0c")
    Board.saa_regs = False
    R["E2"] = {"RTS0": res["RTS0"], "RTS1": res["RTS1"], "RTCO": res["RTCO"], "hints": hints}
    show = lambda k, how: "%s: %s" % (k, ("pad(s) " + ", ".join(map(str, res[k])) + " (" + how + ")") if res[k] else
                                       "no pad moved (the line goes elsewhere" + ("; RTCO then most likely ADV SCRESET)" if k == "RTCO" else ")"))
    lines = [show("RTS0", "high only in step B, 11=2c"), show("RTS1", "high only in step C, 11=8c"),
             show("RTCO", "edges with OERT=1 (11=0c), none with 11=08")] + ["optional 12=b7: " + h for h in hints]
    return "\n".join("- " + x for x in lines)


def exp_e4(T, a, R):
    if ask(a, "E4: ADV7179 RESET on FX2 PD1? Writes ADV7179 MR1 (0x01) = 0x10, pulses reset 54, reads MR1 back.") == "skip":
        return "skipped"
    Board.adv_touched = True
    T.t("e4-write-mr1", "i2c-wr", ADV, "01", "10")
    pre = parse_i2c_rd(T.t("e4-read-before", "i2c-rd", ADV, "01"))
    T.t("e4-reset", "reset", ADV)
    T.t("e4-release", "release", ADV)
    if not a.dry_run:
        time.sleep(0.05)
    post = parse_i2c_rd(T.t("e4-read-after", "i2c-rd", ADV, "01"))
    b = (pre[1][0] if pre else None, post[1][0] if post else None)
    if a.dry_run:
        return "(dry run)"
    if b[0] != 0x10:
        v = "INCONCLUSIVE: MR1 read %s before the reset, expected 10" % b[0]
    elif b[1] == 0x58:
        v = "YES: ADV7179 RESET is on FX2 PD1 (MR1 back to 58, the reset value)"
    elif b[1] == 0x10:
        v = "NO: MR1 still 10 after reset/release, RESET is not on PD1 (the firmware's 0x54 reset does nothing)"
    else:
        v = "UNEXPECTED: MR1 reads %02x after the reset" % b[1]
    R["E4"] = {"before": b[0], "after": b[1], "verdict": v}
    return v


def exp_e5(T, a, R):
    if not a.dev500:
        return "skipped: no DEV500 given"
    print("""
E5 needs: the 700's composite OUT (ST4) cabled into the 500's composite IN. Reference first (optional, by hand,
in other terminals): `MarvinPlayoutAnalog -d %s --bars` (runs until Ctrl-C) and, meanwhile,
`MarvinCaptureCLI -d %s -i composite --capture ref-bars.avi --wait wallclock=00:00:08`. Stop the playout
before going on; this script reloads the pin monitor image.""" % (a.dev700, a.dev500))
    if ask(a, "E5: encoder colour bars from the pin monitor image (no clock pad driven), captured on the 500.") == "skip":
        return "skipped"
    T.t("e5-load", "load", PINMON_RBF, "--design", "d", timeout=180)
    Board.adv_touched = True
    T.t("e5-reset", "reset", ADV)
    T.t("e5-release", "release", ADV)
    if not a.dry_run:
        time.sleep(0.05)
    for lb, args in (("mr0-4", ("00", "01", "10", "00", "08", "00")), ("tr07", ("07", "08")), ("08", ("08", "00")),
                     ("fsc", ("09", "cb", "8a", "09", "2a")), ("mr1-bars", ("01", "90")), ("tr07-88", ("07", "88")),
                     ("tr07-08", ("07", "08"))):
        T.t("e5-" + lb, "i2c-wr", ADV, *args)
    cap = os.path.join(T.outdir, "e5-bars-pinmon.avi")
    T.capture("e5-capture-pinmon", cap, a.cap_secs)
    ans = {}
    ans["bars with pinmon"] = yesno(a, "Did the 500 capture colour bars / lock (check e5-bars-pinmon.avi and the CLI output)?", "n")
    Board.saa_ce_low = True
    T.t("e5-llc-off", "reset", SAA)
    T.capture("e5-capture-llc-off", os.path.join(T.outdir, "e5-bars-llc-off.avi"), a.cap_secs)
    ans["bars with LLC off"] = yesno(a, "With the SAA7113 held in reset (LLC off): bars still there?", "n")
    T.t("e5-llc-on", "release", SAA)
    Board.saa_ce_low = False
    Board.saa_regs = True     # CE release resets the SAA7113 registers: restore 0x11 / 0x12 at the end
    if a.dry_run:
        return "(dry run)"
    if ans["bars with pinmon"] and not ans["bars with LLC off"]:
        v = "CLOCK is LLC (bars with pinmon, gone with the decoder off): skip probe group 1"
    elif not ans["bars with pinmon"]:
        v = "NO SIGNAL with pinmon: CLOCK comes from an FPGA pad the vendor render image drives (PLL1_OUT 26/27?): probe group 1"
    else:
        v = "bars stayed with LLC off: CLOCK is NOT LLC but an FPGA pad drives it (inconclusive for 26/27: probe group 1)"
    R["E5"] = {"answers": ans, "verdict": v}
    return v


EXPERIMENTS = [("E1", exp_e1), ("E2", exp_e2), ("E4", exp_e4), ("E5", exp_e5)]


# ---------------------------------------------------------------- cleanup, preflight, main

def cleanup(T, a):
    """Idempotent. Releases what was held, restores what was written, back to alt 3 with streams off."""
    old = signal.signal(signal.SIGINT, signal.SIG_IGN)   # a second Ctrl-C must not leave the chip held
    try:
        steps = []
        if Board.saa_ce_low:
            steps.append(("restore-release-4a", ("release", SAA)))
        if Board.saa_regs:
            steps += [("restore-12", ("i2c-wr", SAA, "12", "02")), ("restore-11", ("i2c-wr", SAA, "11", "0c"))]
        if Board.adv_touched:
            steps += [("restore-adv-reset", ("reset", ADV)), ("restore-adv-release", ("release", ADV))]
        steps.append(("restore-alt3", ("regs",)))      # any command: streams off, alt 3
        if len(steps) > 1:
            print("\nRestoring:")
        for lb, args in steps:
            try:
                T.t(lb, *args, ignore_rc=True, quiet=True)
            except Exception as e:
                print("  !! %s: %s" % (lb, e))
        Board.saa_ce_low = Board.saa_regs = Board.adv_touched = False
        if len(steps) > 1 and not a.dry_run:
            print("  Note: the SAA7113 registers were rewritten; load the capture image (run MarvinCaptureCLI) "
                  "before using video again.")
    finally:
        signal.signal(signal.SIGINT, old)


def preflight(a):
    err = []
    for n in ("MarvinFpgaTool", "MarvinCaptureCLI"):
        if not os.access(os.path.join(a.bin_dir, n), os.X_OK):
            err.append("missing tool: %s" % os.path.join(a.bin_dir, n))
    rbf = os.path.join(ROOT, PINMON_RBF)
    lint = rbf + ".lint"
    if not os.path.isfile(rbf):
        err.append("missing " + PINMON_RBF)
    if not os.path.isfile(lint):
        err.append("missing %s.lint (run fpga/pinmon/build.sh)" % PINMON_RBF)
    if not err:
        lines = open(lint).read().splitlines()
        crc = "%08x" % (zlib.crc32(open(rbf, "rb").read()) & 0xffffffff)
        if lines[0].strip() != crc:
            err.append(".lint CRC %s does not match the image (%s): rebuild / re-lint" % (lines[0].strip(), crc))
        print("Pin monitor .lint: CRC ok; lists: " + "; ".join(l.strip() for l in lines[1:]) +
              "\n  (the tool's own pad-list gate decides at load time)")
    if not a.dry_run and not err:
        text = subprocess.run([os.path.join(a.bin_dir, "MarvinCaptureCLI"), "--list-devices"], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, cwd=ROOT).stdout
        for nm, dv in (("700", a.dev700), ("500", a.dev500)):
            if dv and dv not in text:
                err.append("device %s (%s) not in the device list:\n%s" % (dv, nm, text))
    return err


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dev700", nargs="?")
    ap.add_argument("dev500", nargs="?")
    ap.add_argument("--only", default="E1,E2,E4,E5")
    ap.add_argument("--dry-run", action="store_true", help="print every command, run nothing (no USB access at all)")
    ap.add_argument("--bin-dir", default=os.path.join(ROOT, "build/macos-arm64/dist"))
    ap.add_argument("--out", help="output directory (default build/board-map-<timestamp>)")
    ap.add_argument("--cap-secs", type=int, default=8, help="E5 capture length on the 500 (bring-up takes ~5.5 s)")
    ap.add_argument("--no-prompt", action="store_true", help="never wait for Enter (self test)")
    ap.add_argument("--interrupt-after", type=int, default=0, help="test: raise Ctrl-C after N commands")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--parse", metavar="FILE")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if a.parse:
        r = parse_pinmon(open(a.parse).read())
        print(json.dumps({"snaps": r["snaps"], "freq": r["freq"], "pads": {str(k): dict(v, cls=classify(v)[1]) for k, v in r["pads"].items()}}, indent=1))
        return 0
    if not a.dev700:
        ap.error("DEV700 is required")
    only = [x.strip().upper() for x in a.only.split(",")]
    err = preflight(a)
    if err:
        print("Preflight failed:\n  " + "\n  ".join(err), file=sys.stderr)
        return 2
    stamp = datetime.datetime.now().strftime("%Y-%m-%d-%H%M%S")
    outdir = a.out or os.path.join(ROOT, "build", "board-map-" + stamp)
    if not a.dry_run:
        os.makedirs(outdir, exist_ok=True)
    print("Output: %s%s\nDevice 700: %s   500: %s\n" % (outdir, " (dry run: nothing written)" if a.dry_run else "", a.dev700, a.dev500 or "-"))
    T = Tool(a, outdir)
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    R, summary, rc = {}, [], 0
    try:
        print("Setup: loading the pin monitor image (lint-gated by the tool).")
        T.t("00-load-pinmon", "load", PINMON_RBF, "--design", "d", timeout=180)
        for name, fn in EXPERIMENTS:
            if name not in only:
                continue
            print("\n==== %s ====" % name)
            try:
                res = fn(T, a, R)
            except Abort as e:
                if str(e) == "quit by the owner":
                    raise
                res, rc = "FAILED: %s" % e, 1
                print("  !! " + res)
            summary.append("## %s\n\n%s\n" % (name, res))
            print("\n" + res)
        if "E7" in only:
            summary.append("## E7\n\nNot scripted: the loop-through variant needs the vendor capture image running on the 700 "
                           "(MarvinCaptureCLI owns the device then), see docs/handoff/board-map-runbook.md.\n")
    except (KeyboardInterrupt, Abort) as e:
        print("\n!! interrupted (%s): restoring" % (str(e) or "Ctrl-C"))
        rc = 130
    finally:
        cleanup(T, a)
        if not a.dry_run:
            with open(os.path.join(outdir, "summary.md"), "w") as f:
                f.write("# Board map %s (700 = %s, 500 = %s)\n\n%s" % (stamp, a.dev700, a.dev500, "\n".join(summary)))
            with open(os.path.join(outdir, "results.json"), "w") as f:
                json.dump(R, f, indent=1)
            print("\nSummary: %s/summary.md   raw output: %s/NN-*.txt" % (outdir, outdir))
    return rc


# ---------------------------------------------------------------- self test (offline)

def selftest():
    fails = []

    def chk(name, cond):
        print("  %-52s %s" % (name, "ok" if cond else "FAIL"))
        if not cond:
            fails.append(name)
    r = parse_pinmon(open(os.path.join(FIX, "sample_pinmon_alt3.txt")).read())
    chk("parse: 86 pads", len(r["pads"]) == 86)
    chk("parse: header", r["snaps"] == 3000 and r["freq"].startswith("LLC 27.0"))
    chk("parse: net with space (57)", r["pads"][57]["net"] == "AC SDATA_OUT")
    chk("parse: empty net (25), steady 0", r["pads"][25]["net"] == "" and classify(r["pads"][25])[0] == "zero")
    chk("parse: floating 1 (31)", classify(r["pads"][31])[0] == "one")
    chk("parse: toggling rate (54)", classify(r["pads"][54]) == ("toggle", "31.2k/s"))
    chk("parse: fast note (26)", r["pads"][26]["fast"])
    i = parse_pinmon(open(os.path.join(FIX, "sample_pinmon_i2c.txt")).read())
    chk("parse: i2c table", i["i2c"] and i["pads"][54]["edges"] is True and i["pads"][31]["edges"] is False)
    chk("parse: i2c-rd", parse_i2c_rd(open(os.path.join(FIX, "sample_i2c_rd.txt")).read()) == (0x11, [0x0c, 0x02]))
    # whole flow against the fake tools, with the interrupt test
    fake = os.path.join(FIX, "fake_bin")
    for case in ("full", "interrupt", "dry"):
        tmp = tempfile.mkdtemp(prefix="bm-selftest-")
        env = dict(os.environ, FAKE_BOARD_STATE=os.path.join(tmp, "state.json"))
        argv = [sys.executable, "-I", os.path.abspath(__file__), "usb:1-1", "usb:1-2", "--bin-dir", fake, "--out", os.path.join(tmp, "out"),
                "--cap-secs", "1"] + (["--dry-run"] if case == "dry" else ["--no-prompt"])
        if case == "interrupt":
            argv += ["--interrupt-after", "12"]
        p = subprocess.run(argv, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        out = p.stdout
        st = json.load(open(env["FAKE_BOARD_STATE"])) if os.path.exists(env["FAKE_BOARD_STATE"]) else {}
        if case == "full":
            res = json.load(open(os.path.join(tmp, "out", "results.json")))
            chk("full: exit 0", p.returncode == 0)
            chk("full: E1 pad 25 steady 0, 54 follows source", "STEADY 0" in res["E1"]["verdicts"]["25"] and "varies" in res["E1"]["verdicts"]["54"])
            chk("full: E2 RTS0=56 RTS1=58 RTCO=60", (res["E2"]["RTS0"], res["E2"]["RTS1"], res["E2"]["RTCO"]) == ([56], [58], [60]))
            chk("full: E4 YES", res["E4"]["verdict"].startswith("INCONCLUSIVE") is False and res["E4"]["after"] == 0x58)
            chk("full: restored (saa 11=0c 12=02, ce high, adv reset)", st.get("saa") == {"11": 0x0c, "12": 0x02} and not st.get("saa_ce_low"))
            chk("full: alt 3, streams off at the end", st.get("alt") == 3)
        elif case == "interrupt":
            chk("interrupt: exit 130", p.returncode == 130)
            chk("interrupt: restored", st.get("saa") == {"11": 0x0c, "12": 0x02} and st.get("alt") == 3 and "Restoring" in out)
        else:
            chk("dry: exit 0, no state, commands printed", p.returncode == 0 and not st and out.count("$ ") > 40)
        shutil.rmtree(tmp, ignore_errors=True)
    # the whitelist
    T = Tool(argparse.Namespace(bin_dir=".", dev700="x", dry_run=True, interrupt_after=0), ".")
    for bad in (["i2c-wr", "50", "00", "11"], ["i2c-wr", "4a", "00", "11"], ["i2c-wr", "a0", "00", "00"], ["reset", "f2"],
                ["wr", "04", "01"], ["stream"], ["load", "fpga/dv/out/dv.rbf", "--design", "1"], ["pinmon", "--secs", "3", "--alt", "0"]):
        try:
            T.check(bad)
            chk("whitelist refuses " + " ".join(bad), False)
        except Abort:
            chk("whitelist refuses " + " ".join(bad), True)
    print("selftest: %s" % ("FAILED (%d)" % len(fails) if fails else "all ok"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
