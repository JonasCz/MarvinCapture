#!/usr/bin/env python3
"""Per-image output drive strength + slew rate table (data: scripts/re/drive-table.txt).

usage:
  python3 -I scripts/re/drive_table.py show IMAGE         pad -> drive/slew of IMAGE
  python3 -I scripts/re/drive_table.py qsf IMAGE          the .qsf assignments for IMAGE (build.sh appends them)
  python3 -I scripts/re/drive_table.py descends VARIANT IMAGE   exit 0 if VARIANT is IMAGE or inherits from it
  python3 -I scripts/re/drive_table.py list               every image with its entries
  --table FILE (first argument) reads another table file.

Library: load(path) -> Table; Table.image(name) -> {pad: (drive, slew)}; drive '4mA'..'24mA', slew
'fast' / 'slow'. DEFAULT = ('24mA', 'fast'), the Quartus default of 3.3-V LVTTL outputs.
"""
import os, re, sys

TABLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'drive-table.txt')
DRIVES = ('4mA', '8mA', '12mA', '16mA', '24mA')
SLEWS = ('fast', 'slow')
DEFAULT = ('24mA', 'fast')
QSF_DRIVE = {'4mA': '"MINIMUM CURRENT"', '8mA': '8MA', '12mA': '12MA', '16mA': '16MA', '24mA': '24MA'}


def pad_list(s):
    out = []
    for part in s.split(','):
        m = re.fullmatch(r'(\d+)(?:-(\d+))?', part.strip())
        if not m:
            raise ValueError('bad pad list %r' % s)
        a, b = int(m.group(1)), int(m.group(2) or m.group(1))
        if not (1 <= a <= b <= 144):
            raise ValueError('bad pad range %r' % part)
        out.extend(range(a, b + 1))
    return out


class Table:
    def __init__(self, path=TABLE):
        self.path = path
        self.buses = {}      # name -> (pads, ports)
        self.images = {}     # name -> (parent or None, {bus: (drive, slew)})
        for n, raw in enumerate(open(path), 1):
            line = raw.split('#', 1)[0].split()
            if not line:
                continue
            where = '%s:%d' % (os.path.basename(path), n)
            if line[0] == 'bus' and len(line) >= 4:
                name, pads = line[1], pad_list(line[2])
                if name in self.buses:
                    raise ValueError('%s: bus %s twice' % (where, name))
                taken = {p for b, (ps, _) in self.buses.items() for p in ps}
                if taken & set(pads):
                    raise ValueError('%s: bus %s reuses pads %s' % (where, name, sorted(taken & set(pads))))
                self.buses[name] = (pads, line[3:])
            elif line[0] == 'image' and len(line) >= 2:
                name, rest, parent = line[1], line[2:], None
                if rest[:1] == [':']:
                    if len(rest) < 2:
                        raise ValueError('%s: parent missing' % where)
                    parent, rest = rest[1], rest[2:]
                    if parent not in self.images:
                        raise ValueError('%s: parent %s not defined above' % (where, parent))
                if name in self.images:
                    raise ValueError('%s: image %s twice' % (where, name))
                ent = {}
                for kv in rest:
                    m = re.fullmatch(r'(\w+)=(\w+)/(\w+)', kv)
                    if not m or m.group(1) not in self.buses or m.group(2) not in DRIVES or m.group(3) not in SLEWS:
                        raise ValueError('%s: bad entry %r (BUS=DRIVE/SLEW, bus defined above, drive %s, slew %s)'
                                         % (where, kv, '/'.join(DRIVES), '/'.join(SLEWS)))
                    ent[m.group(1)] = (m.group(2), m.group(3))
                self.images[name] = (parent, ent)
            else:
                raise ValueError('%s: cannot parse %r' % (where, raw.strip()))

    def chain(self, name):
        if name not in self.images:
            raise KeyError('image %s is not in %s' % (name, self.path))
        out = []
        while name:
            out.append(name)
            name = self.images[name][0]
        return out

    def bus_entries(self, name):
        """{bus: (drive, slew)} of an image, parents applied."""
        ent = {}
        for n in reversed(self.chain(name)):
            ent.update(self.images[n][1])
        return ent

    def image(self, name):
        """{pad: (drive, slew)} of an image."""
        return {p: v for b, v in self.bus_entries(name).items() for p in self.buses[b][0]}

    def qsf(self, name):
        lines = ['# output drive + slew of image %s (scripts/re/drive-table.txt via drive_table.py)' % name]
        for b, (drv, slew) in sorted(self.bus_entries(name).items()):
            for port in self.buses[b][1]:
                lines.append('set_instance_assignment -name CURRENT_STRENGTH_NEW %s -to %s' % (QSF_DRIVE[drv], port))
                lines.append('set_instance_assignment -name SLOW_SLEW_RATE %s -to %s' % (
                    'ON' if slew == 'slow' else 'OFF', port))
        return '\n'.join(lines) + '\n'


def load(path=None):
    return Table(path or TABLE)


def main(a):
    path = None
    if a[:1] == ['--table'] and len(a) >= 2:
        path, a = a[1], a[2:]
    try:
        t = load(path)
        if len(a) == 2 and a[0] == 'show':
            for p, (d, s) in sorted(t.image(a[1]).items()):
                print('%3d %s %s' % (p, d, s))
        elif len(a) == 2 and a[0] == 'qsf':
            sys.stdout.write(t.qsf(a[1]))
        elif len(a) == 3 and a[0] == 'descends':
            return 0 if a[2] in t.chain(a[1]) else 1
        elif len(a) == 1 and a[0] == 'list':
            for n in t.images:
                print('%-12s %-34s %s' % (n, ' <- '.join(t.chain(n)[1:]) or '-',
                                         ' '.join('%s=%s/%s' % (b, d, s) for b, (d, s) in sorted(t.bus_entries(n).items()))))
        else:
            print(__doc__)
            return 2
    except (KeyError, ValueError) as e:
        print('drive_table: %s' % e, file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
