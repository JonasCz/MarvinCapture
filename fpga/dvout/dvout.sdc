# dvout (as dv.sdc, plus the OUT reader: FD / flag inputs, SLRD / SLOE / FIFOADR outputs). dv: one clock, IFCLK, which is also the FW3226's PCLK (same FX2 pin, two branches; the skew between
# them is not modelled). 30 MHz: IFCLK is the FW3226's PCI clock (measured, fpga-own-design.md), rated
# 33 MHz max by the FW322 data sheets, so the dv mode always runs IFCLK = 30 MHz (the FX2 firmware sets
# IFCONFIG per mode). MHZ=48 build.sh only checks the timing margin at 20.833 ns.
create_clock -name ifclk -period 33.333 [get_ports ifclk]
# PCI 2.2 (33 MHz) agent timing for the FW3226 (its data sheets have no PCI AC table): its outputs
# valid 2..11 ns after the clock (Tval), its inputs need 7 ns setup (Tsu) and 0 ns hold (Th).
set_input_delay  -clock ifclk -max 11 [get_ports {pci_ad[*] pci_cbe_n[*] pci_frame_n pci_irdy_n pci_trdy_n pci_devsel_n pci_stop_n pci_gnt_n pci_par}]
set_input_delay  -clock ifclk -min 2  [get_ports {pci_ad[*] pci_cbe_n[*] pci_frame_n pci_irdy_n pci_trdy_n pci_devsel_n pci_stop_n pci_gnt_n pci_par}]
set_output_delay -clock ifclk -max 7  [get_ports {pci_ad[*] pci_cbe_n[*] pci_frame_n pci_irdy_n pci_trdy_n pci_devsel_n pci_stop_n pci_gnt_n pci_par}]
set_output_delay -clock ifclk -min 0  [get_ports {pci_ad[*] pci_cbe_n[*] pci_frame_n pci_irdy_n pci_trdy_n pci_devsel_n pci_stop_n pci_gnt_n pci_par}]
# FX2 slave FIFO (IFCLK sourced by the FX2, as pinmon.sdc): flags valid 9.5 ns after IFCLK; SLWR/FD
# setup 10.4 / 9.2 ns (FX2 data sheet, synchronous slave FIFO)
# FX2 synchronous slave FIFO read (aplay.sdc at 30 MHz): FD valid tXFD = 11 ns after IFCLK, flags 9.5 ns;
# SLRD setup tSRD 18.7 ns, FIFOADR tSFA 25 ns (fx2_out_rd waits SETTLE cycles: multicycle in practice)
set_input_delay  -clock ifclk -max 11  [get_ports {fd[*]}]
set_input_delay  -clock ifclk -min 0   [get_ports {fd[*]}]
set_input_delay  -clock ifclk -max 9.5 [get_ports {flaga flagb flagc}]
set_input_delay  -clock ifclk -min 0   [get_ports {flaga flagb flagc}]
set_output_delay -clock ifclk -max 18.7 [get_ports {slrd}]
set_output_delay -clock ifclk -max 10.4 [get_ports {sloe}]
set_output_delay -clock ifclk -min 0    [get_ports {slrd sloe}]
set_false_path -to [get_ports {fifoadr[*]}]
# asynchronous inputs (synchronised in the design) and constant outputs
set_false_path -from [get_ports {fx2_pa3 i2c_scl i2c_sda pci_inta_n}]
set_false_path -to [get_ports {i2c_sda pktend slwr}]
