"""Generate EP1C3T144 reference designs that exercise the global clock network (for route_decode.py).

usage: python3 -I gen_clock_designs.py OUTDIR [--designs 40] [--seed 1] [--device EP1C3T144C8]

Each design takes a random subset of the dedicated clock pins (CLK0 16, CLK1 17, CLK2 93, CLK3 92) and
of the dual-purpose DPCLK pins (28, 10, 134, 119, 100, 82, 62, 47) as clocks, plus sometimes a clock
made in logic (a divider promoted to a global), and gives each clock a small register chain whose
input and output sit on random user I/O pins.  GLOBAL_SIGNAL "GLOBAL CLOCK" is forced on every clock.
Writes OUTDIR/cNN/{top.v,top.qsf,top.qpf}, OUTDIR/clocks.csv and OUTDIR/run_all.sh (also runs the
routing back-annotation, so route_decode.py can use the designs directly).
"""
import os, random, argparse, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_coded_designs import USER_IO, QSF

CLK = [16, 17, 93, 92]
DPCLK = [28, 10, 134, 119, 100, 82, 62, 47]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('outdir')
    ap.add_argument('--designs', type=int, default=40)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--device', default='EP1C3T144C8')
    a = ap.parse_args()
    rnd = random.Random(a.seed)
    os.makedirs(a.outdir, exist_ok=True)
    log = ['design,clock_pins,logic_clock']
    for d in range(a.designs):
        clks = rnd.sample(CLK, rnd.randint(1, 4)) + rnd.sample(DPCLK, rnd.randint(0, 3))
        logic = rnd.random() < 0.4
        free = [p for p in USER_IO if p not in clks]
        rnd.shuffle(free)
        ports, body, qsf = [], [], []
        names = []
        for k, cp in enumerate(clks):
            ports.append('input c%d' % cp)
            qsf.append('set_location_assignment PIN_%d -to c%d' % (cp, cp))
            qsf.append('set_instance_assignment -name GLOBAL_SIGNAL "GLOBAL CLOCK" -to c%d' % cp)
            names.append('c%d' % cp)
        if logic:
            body.append('  reg dv; always @(posedge %s) dv <= ~dv;' % names[0])
            qsf.append('set_instance_assignment -name GLOBAL_SIGNAL "GLOBAL CLOCK" -to dv')
            names.append('dv')
        for k, cn in enumerate(names):
            pi, po = free.pop(), free.pop()
            n = rnd.randint(2, 12)
            ports += ['input i%d' % pi, 'output o%d' % po]
            qsf += ['set_location_assignment PIN_%d -to i%d' % (pi, pi), 'set_location_assignment PIN_%d -to o%d' % (po, po)]
            body.append('  reg [%d:0] r%d; always @(posedge %s) r%d <= {r%d[%d:0], i%d};' % (n - 1, k, cn, k, k, n - 2, pi))
            body.append('  assign o%d = ^r%d;' % (po, k))
        name = 'c%02d' % d
        dd = os.path.join(a.outdir, name)
        os.makedirs(dd, exist_ok=True)
        open(os.path.join(dd, 'top.v'), 'w').write('module top(%s);\n%s\nendmodule\n' % (',\n  '.join(ports), '\n'.join(body)))
        q = QSF.format(device=a.device, clk=16)
        q = q.replace('set_location_assignment PIN_16 -to clk\n', '')
        open(os.path.join(dd, 'top.qsf'), 'w').write(q + '\n'.join(qsf) + '\n')
        open(os.path.join(dd, 'top.qpf'), 'w').write('PROJECT_REVISION = "top"\n')
        log.append('%s,%s,%d' % (name, ' '.join(map(str, clks)), logic))
    open(os.path.join(a.outdir, 'clocks.csv'), 'w').write('\n'.join(log) + '\n')
    sh = os.path.join(a.outdir, 'run_all.sh')
    open(sh, 'w').write('''#!/bin/sh
# compile every design (map, fit, asm) and back-annotate its routing; JOBS=n in parallel
cd "$(dirname "$0")"
ls -d c*/ | sed 's#/##' | xargs -P "${JOBS:-6}" -I{} sh -c 'cd {} && [ -f top.rcf ] || \\
  (quartus_map top > build.log 2>&1 && quartus_fit top >> build.log 2>&1 && quartus_asm top >> build.log 2>&1 && \\
   quartus_cdb top --back_annotate=routing >> build.log 2>&1; echo "{} $(ls top.rbf top.rcf 2>/dev/null | tr "\\n" " ")")'
''')
    os.chmod(sh, 0o755)
    print('%d designs -> %s' % (a.designs, a.outdir))


if __name__ == '__main__':
    main()
