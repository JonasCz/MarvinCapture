// I2C master tasks for the testbenches (open drain: the bench ANDs m_sda with the slave's).
// Needs: reg m_scl, m_sda; wire sda_bus; parameter/define T (quarter bit period, ns).
task i2c_start; begin m_sda = 1; m_scl = 1; #(T); m_sda = 0; #(T); m_scl = 0; #(T); end endtask
task i2c_stop;  begin m_sda = 0; #(T); m_scl = 1; #(T); m_sda = 1; #(2*T); end endtask
task i2c_bit_w(input b); begin m_sda = b; #(T); m_scl = 1; #(2*T); m_scl = 0; #(T); end endtask
task i2c_bit_r(output b); begin m_sda = 1; #(T); m_scl = 1; #(T); b = sda_bus; #(T); m_scl = 0; #(T); end endtask
task i2c_byte_w(input [7:0] v, output ack);
    integer n; reg a;
    begin
        for (n = 7; n >= 0; n = n - 1) i2c_bit_w(v[n]);
        i2c_bit_r(a); ack = ~a;
    end
endtask
task i2c_byte_r(output [7:0] v, input last);
    integer n; reg b;
    begin
        for (n = 7; n >= 0; n = n - 1) begin i2c_bit_r(b); v[n] = b; end
        i2c_bit_w(last);
    end
endtask
// write `n` bytes from wbuf to register `r` of slave 0x78
task i2c_write(input [7:0] r, input integer n);
    integer j; reg ack;
    begin
        i2c_start; i2c_byte_w(8'hf0, ack); if (!ack) begin $display("ERROR i2c: no ack on address"); fails = fails + 1; end
        i2c_byte_w(r, ack);
        for (j = 0; j < n; j = j + 1) begin i2c_byte_w(wbuf[j], ack); if (!ack) begin $display("ERROR i2c: no ack on data"); fails = fails + 1; end end
        i2c_stop;
    end
endtask
// set the pointer to `r`, repeated start, read `n` bytes into rbuf
task i2c_read(input [7:0] r, input integer n);
    integer j; reg ack;
    begin
        i2c_start; i2c_byte_w(8'hf0, ack); if (!ack) begin $display("ERROR i2c: no ack on address"); fails = fails + 1; end
        i2c_byte_w(r, ack);
        i2c_start; i2c_byte_w(8'hf1, ack);
        for (j = 0; j < n; j = j + 1) i2c_byte_r(rbuf[j], j == n - 1);
        i2c_stop;
    end
endtask
