# The dvout image's pad lists for the lint (sourced by build.sh). dv's lists (fpga/dv/pads.sh) minus FD:
# FD (1-7, 144) is an input in dvout (the OUT reader only reads), so it is not in the allow-list.
# allow: FX2 127 SLRD, 128 SLWR (constant 0), 130 PKTEND (constant 0), 131 FIFOADR0, 132 FIFOADR1, 133 SLOE;
#        AD (32), C/BE# 75 91 94 111, STOP# 96, DEVSEL# 97, TRDY# 98, IRDY# 99, FRAME# 100, GNT# 125, PAR 129
# od:    143 SDA
# pullup: STOP# 96, DEVSEL# 97, TRDY# 98, IRDY# 99, FRAME# 100, GNT# 125, PAR 129
# Per-image drive/slew table entry (for the per-image lint being built in the main checkout): PCI pads
# 24 mA fast; 127 128 130 131 132 133 24 mA slow (30 MHz image); 143 SDA 4 mA slow (table) - this build
# keeps 24 mA on SDA because this worktree's lint allows minimum current only on 57/61.
DVOUT_PCI=67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,96,97,98,99,100,103,104,105,106,107,108,109,110,111,112,113,114,119,120,121,122,123,125,129
DVOUT_ALLOW=127,128,130,131,132,133,$DVOUT_PCI
DVOUT_OD=143
DVOUT_PULLUP=96,97,98,99,100,125,129
DVOUT_TRISTATE=$DVOUT_PCI
