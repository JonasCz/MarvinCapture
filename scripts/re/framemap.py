"""Print a per-frame byte-occupancy map of the main frames of one or more .rbf files.
usage: python3 -I framemap.py FIRST LAST file1 [file2 ...]
Each row: frame index, then for every one of the 79 data bytes one character:
  '.' zero in all files, digit/letter = bitmask of which files have it non-zero
  (1 = file1, 2 = file2, 4 = file3), '#' = non-zero in all and identical, '*' = non-zero in all, differing.
"""
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rbf_parse as P
a, b = int(sys.argv[1]), int(sys.argv[2])
R = [P.parse(p) for p in sys.argv[3:]]
for f in range(a, b + 1):
    row = []
    for j in range(79):
        vals = [r['main'][f][j] for r in R]
        m = sum((1 << i) for i, v in enumerate(vals) if v)
        if m == 0: row.append('.')
        elif m == (1 << len(R)) - 1: row.append('#' if len(set(vals)) == 1 else '*')
        else: row.append('%x' % m)
    print('%3d %s' % (f, ''.join(row)))
