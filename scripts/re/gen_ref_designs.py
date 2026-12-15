"""Generate the Quartus II reference-design set for the EP1C3T144 pad-bit database.

usage:
  python3 -I gen_ref_designs.py OUTDIR --pins PINLIST [--device EP1C3T144C8]
                                [--anchors PIN_a,PIN_b,PIN_c,PIN_d] [--clk PIN_x] [--features PIN,PIN,...]

PINLIST: either a Quartus .pin report (from compiling the baseline once) or a text file with one
         pin name per line (PIN_1 ... PIN_144; only user I/O pins).  From a .pin report every pin whose
         usage is RESERVED_INPUT*, GND* (unused-pin modes) or a user signal is taken as user I/O.
Writes   OUTDIR/<design>/{top.v,top.qsf}, OUTDIR/manifest.csv (input for rbf_pad_db.py build) and
         OUTDIR/run_all.sh (compile every design with quartus_sh; produces <design>/top.rbf).

Design set (per user I/O pin P; anchors are two input/output helper pairs on different die edges):
  IN       P -> anchor output             (two variants: anchor pair 1 and pair 2)
  OUT      anchor input -> P              (two variants)
  BIDIR    P tri-stated by anchor input, P read back to anchor output (two variants)
  features (only for --features pins, a few per bank/edge): I/O standards, drive strengths,
           weak pull-up, bus hold, open drain, IOE input/output/OE registers vs. LAB registers.
Baselines: one empty design per unused-pin mode (the vendor setting is unknown; pick the baseline
whose bits match the vendor images' 'edge frames' best).

Assignment names below are those of Quartus II 9.x-13.0; check them against the installed version
(`quartus_sh --qhelp`, or the QSF reference) before a full run. Wrong names abort the compile, they
do not silently produce wrong data.
"""
import sys, os, re, argparse

UNUSED_MODES = {
    'unused_input_tristate': 'AS INPUT TRI-STATED',
    'unused_output_gnd': 'AS OUTPUT DRIVING GROUND',
    'unused_input_weakpullup': 'AS INPUT TRI-STATED WITH WEAK PULL-UP',
}
IO_STANDARDS = ['3.3-V LVTTL', '3.3-V LVCMOS', '2.5 V', '1.8 V', '1.5 V', 'SSTL-2 CLASS I', 'SSTL-3 CLASS I']
DRIVES = ['MINIMUM CURRENT', '4MA', '8MA', '12MA', '16MA', '24MA']   # verify names for Cyclone

COMMON_QSF = '''set_global_assignment -name FAMILY Cyclone
set_global_assignment -name DEVICE {device}
set_global_assignment -name TOP_LEVEL_ENTITY top
set_global_assignment -name VERILOG_FILE top.v
set_global_assignment -name SEED 1
set_global_assignment -name GENERATE_RBF_FILE ON
set_global_assignment -name CYCLONE_CONFIGURATION_SCHEME "PASSIVE SERIAL"
set_global_assignment -name RESERVE_ALL_UNUSED_PINS "{unused}"
set_global_assignment -name STRATIX_DEVICE_IO_STANDARD "3.3-V LVTTL"
set_global_assignment -name USE_CONFIGURATION_DEVICE OFF
'''

V_EMPTY = 'module top(); endmodule\n'
V_IN = 'module top(input p, output q); assign q = p; endmodule\n'
V_OUT = 'module top(input a, output p); assign p = a; endmodule\n'
V_BIDIR = 'module top(inout p, input a, output q); assign p = a ? 1\'bz : 1\'b0; assign q = p; endmodule\n'
V_OUT_TRI = 'module top(input a, input oe, output p); assign p = oe ? a : 1\'bz; endmodule\n'
V_OUT_REG = '''module top(input clk, input a, output reg p);
  always @(posedge clk) p <= a;
endmodule
'''
V_IN_REG = '''module top(input clk, input p, output reg q);
  reg r; always @(posedge clk) begin r <= p; q <= r; end
endmodule
'''


def read_pins(path):
    txt = open(path, errors='replace').read()
    if ' : ' not in txt:
        return [l.strip() for l in txt.splitlines() if l.strip() and not l.startswith('#')]
    pins = []
    for line in txt.splitlines():
        f = [x.strip() for x in line.split(':')]
        if len(f) < 3 or not f[1].isdigit():
            continue
        usage = f[0]
        if usage.startswith('RESERVED_INPUT') or usage.startswith('GND*') or re.match(r'^[a-z_][a-z0-9_\[\]]*$', usage):
            pins.append('PIN_' + f[1])
    return pins


class Gen:
    def __init__(self, out, device):
        self.out, self.device, self.rows, self.names = out, device, [], []

    def design(self, name, verilog, locs, extra='', unused='AS INPUT TRI-STATED', row=None):
        d = os.path.join(self.out, name)
        os.makedirs(d, exist_ok=True)
        open(os.path.join(d, 'top.v'), 'w').write(verilog)
        q = COMMON_QSF.format(device=self.device, unused=unused)
        for port, pin in locs.items():
            q += 'set_location_assignment %s -to %s\n' % (pin, port)
        q += extra
        open(os.path.join(d, 'top.qsf'), 'w').write(q)
        open(os.path.join(d, 'top.qpf'), 'w').write('PROJECT_REVISION = "top"\n')
        self.names.append(name)
        if row:
            row['rbf'] = '%s/top.rbf' % name
            self.rows.append(row)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('outdir'); ap.add_argument('--pins', required=True)
    ap.add_argument('--device', default='EP1C3T144C8')
    ap.add_argument('--anchors', default='', help='4 pins: in1,out1,in2,out2 (default: first/last pins of the list)')
    ap.add_argument('--clk', default='', help='dedicated clock input pin for the register variants')
    ap.add_argument('--features', default='', help='pins that get the feature sweep')
    a = ap.parse_args()
    pins = read_pins(a.pins)
    if len(pins) < 8:
        raise SystemExit('pin list too short (%d)' % len(pins))
    anc = a.anchors.split(',') if a.anchors else [pins[0], pins[1], pins[-1], pins[-2]]
    pairs = [(anc[0], anc[1]), (anc[2], anc[3])]
    alt = [(pins[len(pins) // 4], pins[len(pins) // 4 + 1]), (pins[3 * len(pins) // 4], pins[3 * len(pins) // 4 + 1])]
    g = Gen(a.outdir, a.device)
    for name, mode in UNUSED_MODES.items():
        g.design('base_' + name, V_EMPTY, {}, unused=mode,
                 row={'kind': 'baseline', 'pin': name, 'mode': '', 'anchor': '', 'baseline': '', 'ref_mode': ''})
    base = 'unused_input_tristate'
    for p in pins:
        use = [pr for pr in pairs if p not in pr]
        use += [pr for pr in alt if p not in pr]
        use = use[:2]
        for i, (ain, aout) in enumerate(use):
            n = p.replace('PIN_', 'p')
            row = lambda m, an: {'kind': 'pin', 'pin': p, 'mode': m, 'anchor': an, 'baseline': base, 'ref_mode': ''}
            g.design('%s_IN_%d' % (n, i), V_IN, {'p': p, 'q': aout}, row=row('IN', aout))
            g.design('%s_OUT_%d' % (n, i), V_OUT, {'a': ain, 'p': p}, row=row('OUT', ain))
            g.design('%s_BIDIR_%d' % (n, i), V_BIDIR, {'p': p, 'a': ain, 'q': aout}, row=row('BIDIR', ain + '+' + aout))
    for p in [x for x in a.features.split(',') if x]:
        n = p.replace('PIN_', 'p')
        for i, (ain, aout) in enumerate(pairs):
            def row(m, an, ref=''):
                return {'kind': 'pin', 'pin': p, 'mode': m, 'anchor': an, 'baseline': base, 'ref_mode': ref}
            for s in IO_STANDARDS:
                tag = re.sub(r'[^A-Za-z0-9]', '', s)
                g.design('%s_OUT_std%s_%d' % (n, tag, i), V_OUT, {'a': ain, 'p': p},
                         'set_instance_assignment -name IO_STANDARD "%s" -to p\n' % s, row=row('OUT:STD_' + tag, ain))
                g.design('%s_IN_std%s_%d' % (n, tag, i), V_IN, {'p': p, 'q': aout},
                         'set_instance_assignment -name IO_STANDARD "%s" -to p\n' % s, row=row('IN:STD_' + tag, aout))
            for dr in DRIVES:
                tag = re.sub(r'[^A-Za-z0-9]', '', dr)
                g.design('%s_OUT_drv%s_%d' % (n, tag, i), V_OUT, {'a': ain, 'p': p},
                         'set_instance_assignment -name CURRENT_STRENGTH_NEW "%s" -to p\n' % dr, row=row('OUT:DRV_' + tag, ain))
            g.design('%s_IN_pu_%d' % (n, i), V_IN, {'p': p, 'q': aout},
                     'set_instance_assignment -name WEAK_PULL_UP_RESISTOR ON -to p\n', row=row('IN:PULLUP', aout))
            g.design('%s_IN_bh_%d' % (n, i), V_IN, {'p': p, 'q': aout},
                     'set_instance_assignment -name ENABLE_BUS_HOLD_CIRCUITRY ON -to p\n', row=row('IN:BUSHOLD', aout))
            g.design('%s_OUT_od_%d' % (n, i), V_OUT, {'a': ain, 'p': p},
                     'set_instance_assignment -name AUTO_OPEN_DRAIN_PINS ON -to p\n', row=row('OUT:OPENDRAIN', ain))
            g.design('%s_OUT_tri_%d' % (n, i), V_OUT_TRI, {'a': ain, 'oe': aout, 'p': p}, row=row('OUT:TRI', ain + '+' + aout))
            if a.clk:
                g.design('%s_OUT_reglab_%d' % (n, i), V_OUT_REG, {'clk': a.clk, 'a': ain, 'p': p},
                         'set_instance_assignment -name FAST_OUTPUT_REGISTER OFF -to p\n', row=row('OUT:REG_LAB', ain))
                g.design('%s_OUT_regioe_%d' % (n, i), V_OUT_REG, {'clk': a.clk, 'a': ain, 'p': p},
                         'set_instance_assignment -name FAST_OUTPUT_REGISTER ON -to p\n', row=row('OUT:REG_IOE', ain, 'OUT:REG_LAB'))
                g.design('%s_IN_reglab_%d' % (n, i), V_IN_REG, {'clk': a.clk, 'p': p, 'q': aout},
                         'set_instance_assignment -name FAST_INPUT_REGISTER OFF -to r\n', row=row('IN:REG_LAB', aout))
                g.design('%s_IN_regioe_%d' % (n, i), V_IN_REG, {'clk': a.clk, 'p': p, 'q': aout},
                         'set_instance_assignment -name FAST_INPUT_REGISTER ON -to r\n', row=row('IN:REG_IOE', aout, 'IN:REG_LAB'))
    with open(os.path.join(a.outdir, 'manifest.csv'), 'w') as fh:
        cols = ['rbf', 'kind', 'pin', 'mode', 'anchor', 'baseline', 'ref_mode']
        fh.write(','.join(cols) + '\n')
        for r in g.rows:
            fh.write(','.join(r.get(c, '') for c in cols) + '\n')
    with open(os.path.join(a.outdir, 'run_all.sh'), 'w') as fh:
        fh.write('#!/bin/sh\n# compile every reference design; JOBS=n runs n in parallel\nset -e\ncd "$(dirname "$0")"\n')
        fh.write('ls -d */ | sed "s#/##" | xargs -P "${JOBS:-4}" -I{} sh -c \'cd {} && [ -f top.rbf ] || '
                 '(quartus_sh --flow compile top > build.log 2>&1 && (ls top.rbf output_files/top.rbf 2>/dev/null | head -1 | xargs -I@ cp @ top.rbf.tmp; '
                 '[ -f top.rbf.tmp ] && mv top.rbf.tmp top.rbf || quartus_cpf -c $(ls top.sof output_files/top.sof 2>/dev/null | head -1) top.rbf))\'\n')
    os.chmod(os.path.join(a.outdir, 'run_all.sh'), 0o755)
    print('%d designs (%d pins) written to %s' % (len(g.names), len(pins), a.outdir))


if __name__ == '__main__':
    main()
