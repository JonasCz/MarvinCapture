"""Pad coordinates (top.png pixels, 50 px/mm) of the 700-USB ICs, measured from lead-row fits.
Each side: (first pin, last pin, start xy, end xy, outward unit normal)."""
import numpy as np

SIDES = {
    'U4': [  # EP1C3T144, pin 1 left side top, CCW
        (1, 36, (1825, 3236.3), (1825, 4117.0), (-1, 0)),
        (37, 72, (1940.3, 4215), (2816.0, 4215), (0, 1)),
        (73, 108, (2920, 4118.9), (2920, 3238.6), (1, 0)),   # 25.15 px pitch (was 3260.8: off by one pin at 108)
        (109, 144, (2816.3, 3165), (1938.5, 3165), (0, -1)),
    ],
    'FX2': [  # CY7C68013A QFN-56, pin 1 top side right end, CCW
        (1, 14, (1976, 2008), (1651, 2008), (0, -1)),
        (15, 28, (1597, 2062), (1597, 2387), (-1, 0)),
        (29, 42, (1650, 2445), (1975, 2445), (0, 1)),
        (43, 56, (2025, 2387), (2025, 2062), (1, 0)),
    ],
    'U3': [  # FW3226 TQFP-100; pin 1 taken at the TOP-RIGHT corner (top side right end), CCW.
        # Chosen from routing (56R pack RN2 at the right side = TPA/TPB 77-86, crystal top-right = XI/XO 93/94),
        # not from the marking.
        (1, 25, (4561.2, 2335), (3963.3, 2335), (0, -1)),
        (26, 50, (3840, 2437.2), (3840, 3040.8), (-1, 0)),
        (51, 75, (3961.3, 3150), (4561.8, 3150), (0, 1)),
        (76, 100, (4685, 3039.0), (4685, 2435.8), (1, 0)),
    ],
    'U1': [  # EMP202 LQFP-48 0.5 mm, pin 1 bottom side left end, CCW (nominal geometry, check)
        (1, 12, (5368.5, 4488), (5643.5, 4488), (0, 1)),
        (13, 24, (5731, 4400.5), (5731, 4125.5), (1, 0)),
        (25, 36, (5643.5, 4038), (5368.5, 4038), (0, -1)),
        (37, 48, (5281, 4125.5), (5281, 4400.5), (-1, 0)),
    ],
    'U6': [  # SAA7113H QFP-44 0.8 mm, pin 1 right side bottom end, CCW. Top row fitted; side rows +-1 pin
        (1, 11, (5425, 5759.5), (5425, 5355.3), (1, 0)),
        (12, 22, (5322.7, 5285), (4920.7, 5285), (0, -1)),
        (23, 33, (4810, 5355.3), (4810, 5759.5), (-1, 0)),
        (34, 44, (4924.8, 5900), (5326.3, 5900), (0, 1)),
    ],
    'U7': [  # ADV7179 LFCSP-40, pin 1 bottom side left end, CCW (pad centres approx, +-0.5 pitch)
        (1, 10, (3202.5, 1850), (3427.5, 1850), (0, 1)),
        (11, 20, (3522, 1789.5), (3522, 1564.5), (1, 0)),
        (21, 30, (3427.5, 1505), (3202.5, 1505), (0, -1)),
        (31, 40, (3105, 1564.5), (3105, 1789.5), (-1, 0)),
    ],
}


def pins(chip):
    out = {}
    for a, b, p0, p1, n in SIDES[chip]:
        p0, p1 = np.array(p0, float), np.array(p1, float)
        for i in range(a, b + 1):
            t = (i - a) / (b - a)
            out[i] = (p0 + t * (p1 - p0), np.array(n, float))
    return out
