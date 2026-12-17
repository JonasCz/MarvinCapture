# pciprobe: one clock, IFCLK (30 MHz), which is also the FW3226's PCLK (same FX2 pin, two branches;
# the skew between them is not modelled: at 33 ns it is irrelevant).
create_clock -name ifclk -period 33.333 [get_ports ifclk]
# PCI 2.2 (33 MHz) agent timing for the FW3226 (its datasheet has no PCI AC table): outputs valid
# 2..11 ns after the clock (Tval), inputs need 7 ns setup (Tsu) and 0 ns hold (Th).
set_input_delay  -clock ifclk -max 11 [get_ports {pci_ad[*] pci_cbe_n[*] pci_frame_n pci_irdy_n pci_trdy_n pci_devsel_n pci_stop_n pci_gnt_n pci_par}]
set_input_delay  -clock ifclk -min 2  [get_ports {pci_ad[*] pci_cbe_n[*] pci_frame_n pci_irdy_n pci_trdy_n pci_devsel_n pci_stop_n pci_gnt_n pci_par}]
set_output_delay -clock ifclk -max 7  [get_ports {pci_ad[*] pci_cbe_n[*] pci_frame_n pci_irdy_n pci_gnt_n pci_par}]
set_output_delay -clock ifclk -min 0  [get_ports {pci_ad[*] pci_cbe_n[*] pci_frame_n pci_irdy_n pci_gnt_n pci_par}]
# asynchronous inputs (synchronised in the design or only sampled for the trace / status)
set_false_path -from [get_ports {fx2_pa3 i2c_scl i2c_sda pci_inta_n pci_p126}]
set_false_path -to [get_ports {i2c_sda slrd slwr pktend sloe fifoadr[*]}]
