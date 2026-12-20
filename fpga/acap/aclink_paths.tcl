# quartus_sta -t aclink_paths.tcl IMAGE: the AC-link pad delays behind docs/reference/fpga-acap.md#ac-link-audio-on-ifclk's output
# timing (they are false paths in the SDC: BIT_CLK / SDATA_IN are sampled as data, SYNC / SDATA_OUT are
# timed by the codec's BIT_CLK, not by an SDC clock). Writes aclink_paths.txt: pad -> first sample
# registers (bp / bn / dp / dn), and the SYNC / SDATA_OUT registers -> pads, per timing model.
set img [lindex $quartus(args) 0]
project_open $img -revision $img
set f [open aclink_paths.txt w]
foreach m {slow fast} {
    if {[catch {create_timing_netlist -model $m} e]} { puts $f "model $m: $e"; continue }
    read_sdc
    update_timing_netlist
    puts $f "== model $m"
    foreach {from to} [list [get_ports {ac_bitclk ac_sdata_in}] [get_registers {*fe|bp *fe|bn *fe|dp *fe|dn}] \
                            [get_registers {*u_ac97|*sync* *u_ac97|*sdo*}] [get_ports {ac_sync ac_sdata_out}]] {
        foreach_in_collection p [get_path -from $from -to $to -npaths 16 -pairs_only] {
            puts $f [format "%-40s -> %-40s %7.3f ns" [get_node_info -name [get_path_info $p -from]] \
                         [get_node_info -name [get_path_info $p -to]] [get_path_info $p -arrival_time]]
        }
    }
    delete_timing_netlist
}
close $f
project_close
