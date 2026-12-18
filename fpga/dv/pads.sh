# The dv image's pad lists for the lint (sourced by build.sh and seed_search.sh). The host's copy
# is src/engine/pin_pci.c pin_pci_lint_dv_ok (like pin_pci_lint_pciprobe_ok): keep in step; the host refuses a design 1 image whose .lint lists more.
# allow: FD 1-7, 144; FX2 127 SLRD, 128 SLWR, 130 PKTEND, 131 FIFOADR0, 132 FIFOADR1, 133 SLOE;
#        AD (32), C/BE# 75 91 94 111, STOP# 96, DEVSEL# 97, TRDY# 98, IRDY# 99, FRAME# 100, GNT# 125, PAR 129
# od:    143 SDA
# pullup: STOP# 96, DEVSEL# 97, TRDY# 98, IRDY# 99, FRAME# 100, GNT# 125, PAR 129
DV_PCI=67,68,69,70,71,72,73,74,75,76,77,78,79,82,83,84,85,91,94,96,97,98,99,100,103,104,105,106,107,108,109,110,111,112,113,114,119,120,121,122,123,125,129
DV_ALLOW=1,2,3,4,5,6,7,144,127,128,130,131,132,133,$DV_PCI
DV_OD=143
DV_PULLUP=96,97,98,99,100,125,129
# tristate: every PCI pad the image may drive has an output enable (never a constant driver)
DV_TRISTATE=$DV_PCI
