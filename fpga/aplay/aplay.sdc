# Clocks of the aplay image; the three domains only meet through synchronisers, the dual-clock slot
# RAM and the gray-pointer audio FIFO. IFCLK = 48 MHz (our FX2 firmware, owner 2026-12-18); build.sh
# also runs the analysis at 30 MHz (aplay30.sta.rpt, from this file with the period replaced).
create_clock -name ifclk -period 20.833 [get_ports ifclk]
create_clock -name llc -period 37.037 [get_ports llc]
create_clock -name ac_bitclk -period 81.38 [get_ports ac_bitclk]
# the SLRD launch clock: PLL copy of IFCLK, leading it (aplay.v SLRD_PS)
derive_pll_clocks
set_clock_groups -asynchronous -group [get_clocks {ifclk u_pll|pll|clk[0]}] -group {llc} -group {ac_bitclk}
# FX2 synchronous slave FIFO, IFCLK sourced by the FX2 (data sheet tables 20 and 22; board traces
# not modelled):
# read: FD valid tXFD 11 ns, flags tXFLG 9.5 ns after IFCLK; SLRD setup tSRD 18.7 ns
# write (status IN only): SLWR / FD setup 10.4 / 9.2 ns
set_input_delay -clock ifclk -max 11.0 [get_ports {fd[*]}]
set_input_delay -clock ifclk -min 0 [get_ports {fd[*]}]
set_input_delay -clock ifclk -max 9.5 [get_ports {flaga flagb flagc}]
set_input_delay -clock ifclk -min 0 [get_ports {flaga flagb flagc}]
set_output_delay -clock ifclk -max 18.7 [get_ports {slrd}]
set_output_delay -clock ifclk -min 0 [get_ports {slrd}]
set_output_delay -clock ifclk -max 10.4 [get_ports {slwr}]
set_output_delay -clock ifclk -min 0 [get_ports {slwr}]
# (status-IN build: build.sh si appends the FD output delays)
# FIFOADR and SLOE change >= 3 cycles before they matter (fx2_out_rd / fx2_bus_arb settle counters)
set_false_path -to [get_ports {fifoadr[*] sloe pktend}]
# ADV7179 pixel port (data sheet: setup 3.5 ns, hold 4 ns to CLOCK = LLC, same net as our LLC pad);
# launched on the falling LLC edge (NEGEDGE = 1)
set_output_delay -clock llc -max 3.5 [get_ports {vpo[*]}]
set_output_delay -clock llc -min -4.0 [get_ports {vpo[*]}]
# AC-link (EMP202): SYNC / SDATA_OUT change on the rising BIT_CLK, the codec samples on the falling one
set_output_delay -clock ac_bitclk -max 10.0 [get_ports {ac_sync ac_sdata_out}]
set_output_delay -clock ac_bitclk -min 0 [get_ports {ac_sync ac_sdata_out}]
# SLRD leaves the PLL clock, which leads IFCLK by `lead`, and is meant for the second IFCLK edge after
# its launch (fx2_out_rd SLRD_LAT = 2): setup over T + lead; hold (tRDH 0) against the IFCLK edge in
# between, which is the default hold edge of a setup multicycle of 2, so no hold multicycle
set_multicycle_path -setup -end 2 -from [get_clocks {u_pll|pll|clk[0]}] -to [get_ports {slrd}]
