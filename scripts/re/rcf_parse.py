"""Parse a Quartus II Routing Constraints File (.rcf, from `quartus_cdb top --back_annotate=routing`).

usage: python3 -I rcf_parse.py top.rcf            (prints every net's edges)

An .rcf lists per net the routing resources in source->sink order:
  signal_name = NET {	#SRC_CELL            source cell, e.g. IOC_X0_Y10_N1 or LC_X1_Y9_N0
      TYPE:XnYnSnIn;                        next resource, driven by the previous one
      label = Label_R, R;                   same, and remembers R under its label
      branch_point = Label_R;               continue from the labelled resource
      dest = ( node, PORT )[, route_port = P];	#DST_CELL   sink: DST_CELL:P (route_port if given)
  }
After a dest, a new branch starts again at the source cell unless it begins with branch_point.
Edges are (driver, driven) strings; cells appear as 'IOC_X0_Y10_N1' and sinks as 'LC_X1_Y10_N6:DATAB'.
"""
import sys, re

RES = re.compile(r'^([A-Z0-9_]+:X\d+Y\d+S\d+I\d+);')
LAB = re.compile(r'^label\s*=\s*Label_\S+,\s*([A-Z0-9_]+:X\d+Y\d+S\d+I\d+);')
BP = re.compile(r'^branch_point\s*=\s*Label_([A-Z0-9_]+:X\d+Y\d+S\d+I\d+);')
DEST = re.compile(r'^dest\s*=\s*\(\s*(.*?),\s*([A-Z0-9_]+)\s*\)(?:,\s*route_port\s*=\s*([A-Z0-9_]+))?;\s*#(\S+)')
SIG = re.compile(r'^signal_name\s*=\s*(.*?)\s*\{\s*#(\S+)')


def parse(path):
    """-> {net: {'src': cell, 'edges': set((a, b)), 'dests': [(cell, port, node)]}}"""
    nets, cur, last = {}, None, None
    for line in open(path, errors='replace'):
        s = line.strip()
        if not s or s.startswith('#'):
            continue
        m = SIG.match(s)
        if m:
            cur = {'src': m.group(2), 'edges': set(), 'dests': []}
            nets[m.group(1)] = cur
            last = m.group(2)
            continue
        if cur is None:
            continue
        if s == '}':
            cur = None
            continue
        m = RES.match(s) or LAB.match(s)
        if m:
            r = m.group(1)
            cur['edges'].add((last, r))
            last = r
            continue
        m = BP.match(s)
        if m:
            last = m.group(1)
            continue
        m = DEST.match(s)
        if m:
            node, port, rport, cell = m.groups()
            sink = '%s:%s' % (cell, rport or port)
            cur['edges'].add((last, sink))
            cur['dests'].append((cell, rport or port, node))
            last = cur['src']
    return nets


def edges(path):
    """All edges of all nets in one set."""
    out = set()
    for n in parse(path).values():
        out |= n['edges']
    return out


if __name__ == '__main__':
    for net, n in parse(sys.argv[1]).items():
        print('%s (%s): %d edges' % (net, n['src'], len(n['edges'])))
        for a, b in sorted(n['edges']):
            print('   %s -> %s' % (a, b))
