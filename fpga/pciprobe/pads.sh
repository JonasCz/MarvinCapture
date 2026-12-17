# The pciprobe image's pad lists for the lint (sourced by build.sh and seed_search.sh). Mirrored in
# src/engine/pin_pci.c (pin_pci_lint_pciprobe_ok), which the host checks before it loads the image.
# allow: FX2 127 SLRD, 128 SLWR, 130 PKTEND, 131 FIFOADR0, 132 FIFOADR1, 133 SLOE (all held 0);
#        AD (32), C/BE# 75 91 94 111, IRDY# 99, FRAME# 100, GNT# 125, PAR 129 (revision 2)
# od:    143 SDA
# pullup: STOP# 96, DEVSEL# 97, TRDY# 98, IRDY# 99, FRAME# 100, GNT# 125, PAR 129
PCIPROBE_ALLOW=127,128,129,130,131,132,133,67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,99,100,103,104,105,106,107,108,109,110,111,112,113,114,119,120,121,122,123,125
PCIPROBE_OD=143
PCIPROBE_PULLUP=96,97,98,99,100,125,129
# tristate: the PCI pads must have an output enable (never driven permanently): AD, C/BE#, IRDY#,
# FRAME#, GNT#, PAR (lint_rbf.py --tristate, fit report)
PCIPROBE_TRISTATE=67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,99,100,103,104,105,106,107,108,109,110,111,112,113,114,119,120,121,122,123,125,129
