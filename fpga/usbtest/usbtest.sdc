# usbtest clocks: IFCLK (FX2, 48 MHz), the only one. I2C (SCL, SDA), PA3 and FLAGD = the FX2's PA7 are
# asynchronous (two registers or a filter in the HDL).
create_clock -name ifclk -period 20.833 [get_ports ifclk]
set_false_path -from [get_ports {flagd}] -to [get_clocks {ifclk}]
# FX2 slave FIFO: as acap.sdc
set_input_delay -clock ifclk -max 9.5 [get_ports {flaga flagb flagc}]
set_input_delay -clock ifclk -min 0 [get_ports {flaga flagb flagc}]
set_output_delay -clock ifclk -max 10.4 [get_ports {slwr slrd fd[*] fifoadr[*]}]
set_output_delay -clock ifclk -min 0 [get_ports {slwr slrd fd[*] fifoadr[*]}]
