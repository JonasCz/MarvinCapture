# Clocks of the pin monitor; the domains meet only through 2-FF synchronisers (divider MSBs).
create_clock -name ifclk -period 33.333 [get_ports ifclk]
create_clock -name llc -period 35.0 [get_ports llc]
create_clock -name ac_bitclk -period 81.38 [get_ports ac_bitclk]
create_clock -name pci_clk -period 33.333 [get_ports pci_clk]
set_clock_groups -asynchronous -group {ifclk} -group {llc} -group {ac_bitclk} -group {pci_clk}
# FX2 slave FIFO (IFCLK sourced by the FX2): flags valid 9.5 ns after IFCLK; SLWR/FD setup 10.4 / 9.2 ns
set_input_delay -clock ifclk -max 9.5 [get_ports {pin_139 pin_140 pin_141}]
set_input_delay -clock ifclk -min 0 [get_ports {pin_139 pin_140 pin_141}]
set_output_delay -clock ifclk -max 10.4 [get_ports {slwr fd[*] fifoadr[*]}]
set_output_delay -clock ifclk -min 0 [get_ports {slwr fd[*] fifoadr[*]}]
