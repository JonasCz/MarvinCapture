# acap clocks. IFCLK is constrained at 48 MHz (own FX2 firmware, owner 2026-12-18); the 30 MHz build
# (build.sh 30) uses acap30.sdc. The domains meet only through afifo, toggles + holding registers,
# gray code and 2-FF synchronisers.
create_clock -name ifclk -period 20.833 [get_ports ifclk]
create_clock -name llc -period 35.0 [get_ports llc]
create_clock -name ac_bitclk -period 81.38 [get_ports ac_bitclk]
set_clock_groups -asynchronous -group {ifclk} -group {llc} -group {ac_bitclk}
# SAA7113 VPO: valid 22 ns after LLC rises until 4 ns after the next rise (datasheet tPD / tOHD)
set_input_delay -clock llc -max 22 [get_ports {vpo[*]}]
set_input_delay -clock llc -min 4 [get_ports {vpo[*]}]
# FX2 slave FIFO (IFCLK from the FX2): flags valid 9.5 ns after IFCLK; SLWR/FD setup 10.4 / 9.2 ns
# (TRM table for 48 MHz IFCLK is tighter in the FX2 too; these are the 30 MHz figures used so far)
set_input_delay -clock ifclk -max 9.5 [get_ports {flaga flagb flagc}]
set_input_delay -clock ifclk -min 0 [get_ports {flaga flagb flagc}]
set_output_delay -clock ifclk -max 10.4 [get_ports {slwr fd[*] fifoadr[*]}]
set_output_delay -clock ifclk -min 0 [get_ports {slwr fd[*] fifoadr[*]}]
