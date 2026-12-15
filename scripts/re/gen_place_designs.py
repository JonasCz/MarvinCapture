"""Generate EP1C3T144 reference designs with registers pinned to random LAB cells (routing coverage).

usage: python3 -I gen_place_designs.py OUTDIR [--designs 40] [--seed 1] [--device EP1C3T144C8]
                                       [--mix iiooobbu] [--bad LC_X1_Y1,...]

route_decode.py learns routing-mux bits from designs; it can only decode routing choices that some
reference design used.  gen_coded_designs.py keeps logic near the pads, so few routing options get
exercised.  Here every used pad gets a private register at a random logic cell (set_location_assignment
LC_Xx_Yy_Nn), so pad-to-register and register-to-register routes cross the whole chip in varied ways:
  input pad  -> register at a random LC
  output pad <- register at a random LC, fed from a random input register
  bidir pad  : both, OE from a third random register
Clock: CLK0 (pin 16) as before.  LAB columns X1-12 and X15-26, rows Y1-13 (X13/14: M4K column).
--bad lists LAB locations to leave out; default X1-7 x Y6-8, the 21 LAB sites EP1C3 does not have
(Quartus 11.0 rejects them as illegal location assignments).
Writes OUTDIR/pNN/... and OUTDIR/run_all.sh (compile + routing back-annotation).
"""
import os, random, argparse, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_coded_designs import USER_IO, QSF

XS = list(range(1, 13)) + list(range(15, 27))
YS = list(range(1, 14))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('outdir')
    ap.add_argument('--designs', type=int, default=40)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--device', default='EP1C3T144C8')
    ap.add_argument('--mix', default='iiooobbu', help='per-pad mode drawn from these letters (i o b u)')
    ap.add_argument('--bad', default=','.join('LC_X%d_Y%d' % (x, y) for x in range(1, 8) for y in (6, 7, 8)))
    a = ap.parse_args()
    bad = set(x for x in a.bad.split(',') if x)
    labs = ['LC_X%d_Y%d' % (x, y) for x in XS for y in YS if 'LC_X%d_Y%d' % (x, y) not in bad]
    rnd = random.Random(a.seed)
    os.makedirs(a.outdir, exist_ok=True)
    for d in range(a.designs):
        cells = ['%s_N%d' % (l, n) for l in labs for n in range(10)]
        rnd.shuffle(cells)
        ports, body, qsf = ['input clk'], [], []
        ins, outs = [], []
        for p in USER_IO:
            m = rnd.choice(a.mix)
            if m == 'u':
                continue
            ports.append(('input p%d' if m == 'i' else 'output p%d' if m == 'o' else 'inout p%d') % p)
            qsf.append('set_location_assignment PIN_%d -to p%d' % (p, p))
            if m in 'ib':
                body.append('  reg ri%d; always @(posedge clk) ri%d <= p%d;' % (p, p, p))
                qsf.append('set_location_assignment %s -to ri%d' % (cells.pop(), p))
                qsf.append('set_instance_assignment -name FAST_INPUT_REGISTER OFF -to ri%d' % p)
                ins.append('ri%d' % p)
            if m in 'ob':
                outs.append((p, m))
        if not ins:
            continue
        for p, m in outs:
            src = rnd.choice(ins)
            body.append('  reg ro%d; always @(posedge clk) ro%d <= %s;' % (p, p, src))
            qsf.append('set_location_assignment %s -to ro%d' % (cells.pop(), p))
            if m == 'b':
                body.append('  reg re%d; always @(posedge clk) re%d <= %s;' % (p, p, rnd.choice(ins)))
                qsf.append('set_location_assignment %s -to re%d' % (cells.pop(), p))
                body.append("  assign p%d = re%d ? ro%d : 1'bz;" % (p, p, p))
            else:
                body.append('  assign p%d = ro%d;' % (p, p))
            qsf.append('set_instance_assignment -name FAST_OUTPUT_REGISTER OFF -to p%d' % p)
            qsf.append('set_instance_assignment -name FAST_OUTPUT_ENABLE_REGISTER OFF -to p%d' % p)
        name = 'p%02d' % d
        dd = os.path.join(a.outdir, name)
        os.makedirs(dd, exist_ok=True)
        open(os.path.join(dd, 'top.v'), 'w').write('module top(%s);\n%s\nendmodule\n' % (',\n  '.join(ports), '\n'.join(body)))
        open(os.path.join(dd, 'top.qsf'), 'w').write(QSF.format(device=a.device, clk=16) + '\n'.join(qsf) + '\n')
        open(os.path.join(dd, 'top.qpf'), 'w').write('PROJECT_REVISION = "top"\n')
    sh = os.path.join(a.outdir, 'run_all.sh')
    open(sh, 'w').write('''#!/bin/sh
# compile every design (map, fit, asm) and back-annotate its routing; JOBS=n in parallel
cd "$(dirname "$0")"
ls -d p*/ | sed 's#/##' | xargs -P "${JOBS:-6}" -I{} sh -c 'cd {} && [ -f top.rcf ] || \\
  (quartus_map top > build.log 2>&1 && quartus_fit top >> build.log 2>&1 && quartus_asm top >> build.log 2>&1 && \\
   quartus_cdb top --back_annotate=routing >> build.log 2>&1; echo "{} $(ls top.rbf top.rcf 2>/dev/null | tr "\\n" " ")")'
''')
    os.chmod(sh, 0o755)
    print('%d designs -> %s' % (a.designs, a.outdir))


if __name__ == '__main__':
    main()
