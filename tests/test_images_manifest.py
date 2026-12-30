#!/usr/bin/env python3
"""Round trip of scripts/images-manifest.py on a scratch tree (run with python3 -I).

Fake .rbf files and FX2 arrays -> manifest; --check passes; a changed image fails --check; no .rbf
-> --check exits 77; regenerating without a file keeps its entry; unlisted files (experiments) are
never written; the entries are what the C side parses (MARVIN_IMAGE_* kinds, 64-hex hashes, sizes).

Usage: test_images_manifest.py SCRIPT
"""

import hashlib
import os
import re
import subprocess
import sys
import tempfile

fails = 0


def check(cond, what):
    global fails
    if not cond:
        print(f"FAIL: {what}")
        fails += 1


def run(script, root, out, *args):
    p = subprocess.run([sys.executable, "-I", script, "--root", root, "--out", out, *args],
                       capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def entries(out):
    with open(out, encoding="ascii") as f:
        text = f.read()
    return {m.group(1): (m.group(2), int(m.group(3), 16), m.group(4), int(m.group(5)), m.group(6))
            for m in re.finditer(r'\{ "([^"]+)", (MARVIN_IMAGE_\w+), 0x([0-9a-f]+), "([^"]+)", (\d+)u,\s*"([0-9a-f]{64})"(?:, \d+, \d+)? \}',
                                 text)}


def main():
    script = sys.argv[1]
    with tempfile.TemporaryDirectory() as root:
        out = os.path.join(root, "manifest.c")
        dv = bytes(range(256)) * 3
        acap = b"\x5a" * 1000
        write(os.path.join(root, "fpga/dv/out/dv.rbf"), dv)
        write(os.path.join(root, "fpga/acap/out/acap.rbf"), acap)
        write(os.path.join(root, "fpga/dv/out/dv_48.rbf"), b"margin")   # an experiment: not listed
        fx2 = bytes([0x02, 0x01, 0xd5, 0x32, 0xff])
        arr = ", ".join(f"0x{b:02x}" for b in fx2)
        write(os.path.join(root, "src/core/fx2fw_images/fx2fw_marvin56_minimal.c"),
              f"/* GENERATED */\n#include \"x.h\"\n\nconst unsigned char x[X_LEN] = {{\n    {arr},\n}};\n".encode())

        rc, msg = run(script, root, out)
        check(rc == 0, f"generate: {msg}")
        e = entries(out)
        check(set(e) == {"dv", "acap", "marvin56-minimal"}, f"entries {sorted(e)}")
        check(e.get("dv") == ("MARVIN_IMAGE_FPGA", 0x1, "fpga/dv/out/dv.rbf", len(dv), hashlib.sha256(dv).hexdigest()),
              "dv entry")
        check(e.get("acap", (0, 0))[1] == 0x2, "acap is design 2")
        with open(out, encoding="ascii") as f:
            mt = f.read()
        check('"%s", 30, 1 }' % hashlib.sha256(dv).hexdigest() in mt, "dv: 30 MHz, PRST# released")
        check('"%s", 48, 0 }' % hashlib.sha256(acap).hexdigest() in mt, "acap: 48 MHz, PRST# held")
        check(e.get("marvin56-minimal") == ("MARVIN_IMAGE_FX2FW", 0, "src/core/fx2fw_images/fx2fw_marvin56_minimal.c",
                                            len(fx2), hashlib.sha256(fx2).hexdigest()), "FX2 entry from the array")
        with open(out, encoding="ascii") as f:
            text = f.read()
        check("marvin_images_manifest_count" in text and '#include "marvin_images.h"' in text, "C shape")

        rc, msg = run(script, root, out, "--check")
        check(rc == 0, f"--check right after generating: {msg}")

        # a rebuilt image: --check fails and names it
        write(os.path.join(root, "fpga/dv/out/dv.rbf"), dv[:-1] + b"\x00")
        rc, msg = run(script, root, out, "--check")
        check(rc == 1 and "fpga/dv/out/dv.rbf" in msg, f"--check on a changed image: {rc} {msg}")
        rc, msg = run(script, root, out)
        check(rc == 0, "regenerate")
        rc, msg = run(script, root, out, "--check")
        check(rc == 0, f"--check after regenerating: {msg}")

        # an image built here but missing from the manifest: --check fails
        write(os.path.join(root, "fpga/aplay/out/aplay.rbf"), b"ap" * 100)
        rc, msg = run(script, root, out, "--check")
        check(rc == 1 and "not listed" in msg, f"--check with an unlisted built image: {msg}")
        os.remove(os.path.join(root, "fpga/aplay/out/aplay.rbf"))

        # files absent: their entries are kept on regeneration; --check skips with no .rbf at all
        before = entries(out)
        os.remove(os.path.join(root, "fpga/acap/out/acap.rbf"))
        rc, msg = run(script, root, out)
        check(rc == 0 and entries(out) == before and "kept: acap" in msg, f"absent acap kept: {msg}")
        os.remove(os.path.join(root, "fpga/dv/out/dv.rbf"))
        rc, msg = run(script, root, out, "--check")
        check(rc == 77, f"--check with no .rbf: exit {rc}")

        # byte-identical output on a second run (stable order)
        with open(out, "rb") as f:
            a = f.read()
        run(script, root, out)
        with open(out, "rb") as f:
            check(f.read() == a, "stable output")

    if fails:
        print(f"{fails} failure(s)")
        return 1
    print("all images-manifest generator tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
