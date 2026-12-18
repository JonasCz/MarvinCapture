"""Generate a group-tested ("coded") reference-design set for the EP1C3T144 pad-bit map.

usage: python3 -I gen_coded_designs.py OUTDIR [--designs 40] [--seed 1] [--pins 1,2,...] [--device EP1C3T144C8]

Every design uses (almost) every user I/O pin at once, each in a mode drawn from MODES so that over the
set each pin sees each mode the same number of times (balanced random code).  solve_coded.py then finds,
for every configuration bit, the single pin whose mode sequence explains it.  That needs ~40 compiles
instead of one per pin and mode.

Logic: a W-bit state register s (clocked from CLK0, pin 16) rotates and XORs in every input; outputs are
XOR pairs of s bits (combinational, so not packed into the IOE), OE comes from another s bit.  Nothing can
be optimized away because every input reaches s and s reaches every output.
Modes:
  U   unused (no port)            I   input                 O   output (combinational)
  T   tri-state output (OE)       B   bidirectional         R   input, IOE input register
  Q   output, IOE output register P   input, weak pull-up
  i   input into a private LAB register    o   output from a private LAB register
  b   bidir with private LAB registers for data in, data out and OE
      (i/o/b give the fitter a reason to put a register next to the pad: short, local first hops)
  C   bidir, 3.3-V LVCMOS                  K   output, 12 mA (LVTTL)
  W   output, minimum current strength     S   bidir with IOE input, output and OE registers
  drive/slew sweep (rbf_drive.py), all plain combinational LVTTL outputs:
  D   4 mA      E   8 mA      G   16 mA      H   24 mA (explicit; O is the 24 mA default)
  L   slow slew, 24 mA         M   slow slew, minimum current
--modes picks the alphabet (default UIOTBRQPiob); it is written to OUTDIR/modes.txt for the solvers.
Writes OUTDIR/dNN/{top.v,top.qsf,top.qpf}, OUTDIR/code.csv (design,pin,mode) and OUTDIR/run_all.sh.
"""
import os, sys, random, argparse

USER_IO = ([1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 25, 26, 27, 28] + list(range(31, 43)) + list(range(47, 63)) +
           list(range(67, 80)) + [82, 83, 84, 85, 91, 94, 96, 97, 98, 99, 100] + list(range(103, 115)) +
           list(range(119, 135)) + [139, 140, 141, 142, 143, 144])
MODES = 'UIOTBRQPiob'
CLK_PIN = 16
DRIVE = {'D': '4MA', 'E': '8MA', 'G': '16MA', 'H': '24MA'}

QSF = '''set_global_assignment -name FAMILY Cyclone
set_global_assignment -name DEVICE {device}
set_global_assignment -name TOP_LEVEL_ENTITY top
set_global_assignment -name VERILOG_FILE top.v
set_global_assignment -name SEED 1
set_global_assignment -name GENERATE_RBF_FILE ON
set_global_assignment -name CYCLONE_CONFIGURATION_SCHEME "PASSIVE SERIAL"
set_global_assignment -name USE_CONFIGURATION_DEVICE OFF
set_global_assignment -name RESERVE_ALL_UNUSED_PINS "AS INPUT TRI-STATED"
set_global_assignment -name STRATIX_DEVICE_IO_STANDARD "3.3-V LVTTL"
set_global_assignment -name OPTIMIZE_IOC_REGISTER_PLACEMENT_FOR_TIMING OFF
set_global_assignment -name FITTER_EFFORT "FAST FIT"
set_global_assignment -name RESERVE_ASDO_AFTER_CONFIGURATION "USE AS REGULAR IO"
set_global_assignment -name RESERVE_FLASH_NCE_AFTER_CONFIGURATION "USE AS REGULAR IO"
set_global_assignment -name ON_CHIP_BITSTREAM_DECOMPRESSION OFF
set_location_assignment PIN_{clk} -to clk
'''


def verilog(modes):
    """modes: {pin: mode} without 'U'."""
    ports, body, extra = ['input clk'], [], []
    ins = [p for p, m in modes.items() if m in 'IBRPibCS']
    outs = [p for p, m in modes.items() if m in 'OTBQobCKWSDEGHLM']
    for p, m in modes.items():
        if m == 'C':
            extra.append('set_instance_assignment -name IO_STANDARD "3.3-V LVCMOS" -to p%d' % p)
        if m == 'K':
            extra.append('set_instance_assignment -name CURRENT_STRENGTH_NEW 12MA -to p%d' % p)
        if m in 'WM':
            extra.append('set_instance_assignment -name CURRENT_STRENGTH_NEW "MINIMUM CURRENT" -to p%d' % p)
        if m in DRIVE:
            extra.append('set_instance_assignment -name CURRENT_STRENGTH_NEW %s -to p%d' % (DRIVE[m], p))
        if m in 'LM':
            extra.append('set_instance_assignment -name SLOW_SLEW_RATE ON -to p%d' % p)
    W = max(len(ins), len(outs), 4) + 1
    body.append('  reg [%d:0] s;' % (W - 1))
    terms = []
    for k, p in enumerate(ins):
        m = modes[p]
        if m in 'BbCS':
            ports.append('inout p%d' % p)
        else:
            ports.append('input p%d' % p)
        if m == 'R':
            body.append('  reg r%d; always @(posedge clk) r%d <= p%d;' % (p, p, p))
            extra.append('set_instance_assignment -name FAST_INPUT_REGISTER ON -to r%d' % p)
            terms.append('r%d' % p)
        elif m == 'S':
            body.append('  reg r%d; always @(posedge clk) r%d <= p%d;' % (p, p, p))
            extra.append('set_instance_assignment -name FAST_INPUT_REGISTER ON -to r%d' % p)
            terms.append('r%d' % p)
        elif m in 'ib':
            body.append('  reg ri%d; always @(posedge clk) ri%d <= p%d;' % (p, p, p))
            extra.append('set_instance_assignment -name FAST_INPUT_REGISTER OFF -to ri%d' % p)
            terms.append('ri%d' % p)
        else:
            terms.append('p%d' % p)
        if m == 'P':
            extra.append('set_instance_assignment -name WEAK_PULL_UP_RESISTOR ON -to p%d' % p)
    vec = ['1\'b0'] * W
    for k, t in enumerate(terms):
        vec[W - 1 - k] = t
    body.append('  always @(posedge clk) s <= {s[%d:0], s[%d]} ^ {%s};' % (W - 2, W - 1, ', '.join(vec)))
    for j, p in enumerate(outs):
        m = modes[p]
        a, b, c = j % W, (j + 1) % W, (j + 2) % W
        if m in 'OKWDEGHLM':
            ports.append('output p%d' % p)
            body.append('  assign p%d = s[%d] ^ s[%d];' % (p, a, b))
        elif m == 'T':
            ports.append('output p%d' % p)
            body.append('  assign p%d = s[%d] ? (s[%d] ^ s[%d]) : 1\'bz;' % (p, c, a, b))
        elif m in 'BC':
            body.append('  assign p%d = s[%d] ? (s[%d] ^ s[%d]) : 1\'bz;' % (p, c, a, b))
        elif m in 'ob':
            if m == 'o':
                ports.append('output p%d' % p)
            body.append('  reg ro%d, re%d; always @(posedge clk) begin ro%d <= s[%d] ^ s[%d]; re%d <= s[%d]; end'
                        % (p, p, p, a, b, p, c))
            body.append('  assign p%d = re%d ? ro%d : 1\'bz;' % (p, p, p) if m == 'b' else '  assign p%d = ro%d;' % (p, p))
            extra.append('set_instance_assignment -name FAST_OUTPUT_REGISTER OFF -to p%d' % p)
            extra.append('set_instance_assignment -name FAST_OUTPUT_ENABLE_REGISTER OFF -to p%d' % p)
        elif m == 'S':
            body.append('  reg ro%d, re%d; always @(posedge clk) begin ro%d <= s[%d] ^ s[%d]; re%d <= s[%d]; end'
                        % (p, p, p, a, b, p, c))
            body.append('  assign p%d = re%d ? ro%d : 1\'bz;' % (p, p, p))
            extra.append('set_instance_assignment -name FAST_OUTPUT_REGISTER ON -to p%d' % p)
            extra.append('set_instance_assignment -name FAST_OUTPUT_ENABLE_REGISTER ON -to p%d' % p)
        elif m == 'Q':
            ports.append('output reg p%d' % p)
            body.append('  always @(posedge clk) p%d <= s[%d] ^ s[%d];' % (p, a, b))
            extra.append('set_instance_assignment -name FAST_OUTPUT_REGISTER ON -to p%d' % p)
    v = 'module top(%s);\n%s\nendmodule\n' % (',\n  '.join(ports), '\n'.join(body))
    return v, extra


def balanced_code(pins, n, rnd):
    code = {}
    for p in pins:
        seq = [MODES[i % len(MODES)] for i in range(n)]
        rnd.shuffle(seq)
        code[p] = seq
    return code


def main():
    global MODES
    ap = argparse.ArgumentParser()
    ap.add_argument('outdir')
    ap.add_argument('--designs', type=int, default=40)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--pins', default='')
    ap.add_argument('--device', default='EP1C3T144C8')
    ap.add_argument('--modes', default=MODES)
    a = ap.parse_args()
    MODES = a.modes
    pins = [int(x) for x in a.pins.split(',')] if a.pins else USER_IO
    rnd = random.Random(a.seed)
    code = balanced_code(pins, a.designs, rnd)
    os.makedirs(a.outdir, exist_ok=True)
    rows = []
    for d in range(a.designs):
        name = 'd%02d' % d
        modes = {p: code[p][d] for p in pins if code[p][d] != 'U'}
        v, extra = verilog(modes)
        dd = os.path.join(a.outdir, name)
        os.makedirs(dd, exist_ok=True)
        open(os.path.join(dd, 'top.v'), 'w').write(v)
        q = QSF.format(device=a.device, clk=CLK_PIN)
        q += ''.join('set_location_assignment PIN_%d -to p%d\n' % (p, p) for p in modes)
        q += '\n'.join(extra) + '\n'
        open(os.path.join(dd, 'top.qsf'), 'w').write(q)
        open(os.path.join(dd, 'top.qpf'), 'w').write('PROJECT_REVISION = "top"\n')
        rows += ['%s,%d,%s' % (name, p, code[p][d]) for p in pins]
    # baselines: one tiny design per unused-pin mode (only clk -> one register -> nothing else used)
    for tag, mode in (('tri', 'AS INPUT TRI-STATED'), ('gnd', 'AS OUTPUT DRIVING GROUND'),
                      ('pu', 'AS INPUT TRI-STATED WITH WEAK PULL-UP')):
        dd = os.path.join(a.outdir, 'base_' + tag)
        os.makedirs(dd, exist_ok=True)
        open(os.path.join(dd, 'top.v'), 'w').write(
            'module top(input clk, output q); reg r; always @(posedge clk) r <= ~r; assign q = r; endmodule\n')
        q = QSF.format(device=a.device, clk=CLK_PIN).replace('"AS INPUT TRI-STATED"\n', '"%s"\n' % mode, 1)
        q += 'set_location_assignment PIN_%d -to q\n' % pins[0]
        open(os.path.join(dd, 'top.qsf'), 'w').write(q)
        open(os.path.join(dd, 'top.qpf'), 'w').write('PROJECT_REVISION = "top"\n')
    open(os.path.join(a.outdir, 'modes.txt'), 'w').write(MODES + '\n')
    open(os.path.join(a.outdir, 'code.csv'), 'w').write('design,pin,mode\n' + '\n'.join(rows) + '\n')
    sh = os.path.join(a.outdir, 'run_all.sh')
    open(sh, 'w').write('''#!/bin/sh
# compile every design (map, fit, asm only); JOBS=n in parallel
cd "$(dirname "$0")"
ls -d d*/ base_*/ | sed 's#/##' | xargs -P "${JOBS:-6}" -I{} sh -c 'cd {} && [ -f top.rbf ] || \\
  (quartus_map top > build.log 2>&1 && quartus_fit top >> build.log 2>&1 && quartus_asm top >> build.log 2>&1; \\
   [ -f output_files/top.rbf ] && cp output_files/top.rbf top.rbf; echo "{} $(ls top.rbf 2>/dev/null || echo FAILED)")'
''')
    os.chmod(sh, 0o755)
    print('%d designs, %d pins -> %s' % (a.designs, len(pins), a.outdir))


if __name__ == '__main__':
    main()
