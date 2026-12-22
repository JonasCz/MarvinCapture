# acap clocks. IFCLK is constrained at 48 MHz (own FX2 firmware, owner 2026-12-18). The domains meet
# only through afifo, toggles + holding registers, gray code and 2-FF synchronisers.
create_clock -name ifclk -period 20.833 [get_ports ifclk]
create_clock -name llc -period 35.0 [get_ports llc]
# BIT_CLK: since HDL rev 5 (docs/reference/fpga-acap.md#ac-link-audio-on-ifclk) a data input sampled on both IFCLK edges, like SDATA_IN
# (asynchronous, into first-stage registers: no timing path to analyse).
# The LLC domain runs on PLL1's copy of LLC (acap.v LLC_PLL = 1; x1, normal mode, phase LLC_PS):
# LLC's period is 35-39 ns (SAA7113 Tcy; the PLL is set up for 37.037), analysed at the minimum.
derive_pll_clocks
set_clock_groups -asynchronous -group {ifclk} -group [get_clocks {llc *u_pll|pll|clk[0]}]
set_false_path -from [get_ports {ac_bitclk ac_sdata_in}] -to [get_clocks {ifclk}]
# FLAGD = the FX2's PA7, a CPU port pin (acap_pkt.v's request / start): asynchronous here, two registers
set_false_path -from [get_ports {flagd}] -to [get_clocks {ifclk}]
# SAA7113 VPO: valid 22 ns after LLC rises until 4 ns after the next rise (datasheet tPD / tOHD,
# rise / fall times included), plus +-1.5 ns for the board (VPO through RN5 / RN6 47 ohm, LLC through
# R53 to three loads: the arrival skew between LLC and VPO at the FPGA pins is not measured)
set_input_delay -clock llc -max 23.5 [get_ports {vpo[*]}]
set_input_delay -clock llc -min 2.5 [get_ports {vpo[*]}]
# FX2 slave FIFO (IFCLK from the FX2): flags valid 9.5 ns after IFCLK; SLWR/FD setup 10.4 / 9.2 ns
# (TRM table for 48 MHz IFCLK is tighter in the FX2 too; these are the 30 MHz figures used so far)
set_input_delay -clock ifclk -max 9.5 [get_ports {flaga flagb flagc}]
set_input_delay -clock ifclk -min 0 [get_ports {flaga flagb flagc}]
# SLRD is a level for the CPU (RDY0, polled); the same limits, so that every edge is one IFCLK edge's
set_output_delay -clock ifclk -max 10.4 [get_ports {slwr slrd fd[*] fifoadr[*]}]
set_output_delay -clock ifclk -min 0 [get_ports {slwr slrd fd[*] fifoadr[*]}]
