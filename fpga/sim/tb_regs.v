// tb_regs: regs_common + i2c_slave through an I2C master model (400 kHz): identity, RW registers,
// latched 32-bit counters, overflow flag cleared by reading, flags, image register pass-through.
`timescale 1ns/1ps
module tb_regs;
    localparam T = 625;            // quarter of a 400 kHz bit
    reg clk = 0; always #16.667 clk = ~clk;
    reg rst = 1;
    reg m_scl = 1, m_sda = 1;
    wire sda_low;
    wire sda_bus = m_sda & ~sda_low;
    reg [3:0] flags = 4'b1010;
    reg pkt = 0; reg [2:0] dn = 0;
    reg ep6 = 0;
    always @(posedge clk) ep6 <= ~ep6;      // every other packet to EP6
    reg pa3 = 0; wire stream_en;
    wire [7:0] ctrl, fx2cfg, tlen, trate, img_addr, img_wdata, ptr;
    wire [31:0] uptime; wire img_wr, rd_stb, ptr_wr;
    integer fails = 0, j;
    reg [7:0] wbuf [0:63]; reg [7:0] rbuf [0:63];
    wire [7:0] img_rd = ptr ^ 8'h5a;

    regs_common #(.DESIGN_ID(8'h0d), .HDL_REV(8'h07)) dut (
        .clk(clk), .rst(rst), .scl_in(m_scl), .sda_in(sda_bus), .sda_low(sda_low),
        .ctrl(ctrl), .pa3(pa3), .stream_en(stream_en), .fx2cfg(fx2cfg), .tlen(tlen), .trate(trate), .flags(flags),
        .pkt_pulse(pkt), .pkt_ep6(ep6), .drop_n(dn), .uptime(uptime),
        .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .img_rd_data(img_rd),
        .ptr(ptr), .rd_stb(rd_stb), .ptr_wr(ptr_wr));

    `include "i2c_master.vh"

    // image writes seen
    reg [7:0] iw [0:255]; integer niw = 0;
    always @(posedge clk) if (img_wr) begin iw[img_addr] = img_wdata; niw = niw + 1; end
    // value of the packet counter when 0x0c is read (the latch point)
    reg [31:0] at_latch, at_latch6;
    always @(posedge clk) if (rd_stb && ptr == 8'h0c) begin at_latch = dut.pkts; at_latch6 = dut.pkts6; end

    task expect(input [7:0] got, input [7:0] want, input [8*24-1:0] what);
        begin if (got !== want) begin $display("ERROR %0s: %02x, want %02x", what, got, want); fails = fails + 1; end end
    endtask

    initial begin
        repeat (10) @(posedge clk); rst = 0;
        i2c_read(8'h00, 9);
        expect(rbuf[0], 8'h4d, "magic"); expect(rbuf[1], 8'h0d, "design id"); expect(rbuf[2], 8'h01, "version");
        expect(rbuf[3], 8'h07, "revision"); expect(rbuf[4], 8'h00, "ctrl after reset"); expect(rbuf[6], 8'h0a, "reg 06 flags");
        $display("  id regs: %02x %02x %02x %02x", rbuf[0], rbuf[1], rbuf[2], rbuf[3]);
        wbuf[0] = 8'h03; wbuf[1] = 8'h1f; wbuf[2] = 8'hee; wbuf[3] = 8'h3c; wbuf[4] = 8'h05;
        i2c_write(8'h04, 5);
        i2c_read(8'h04, 5);
        expect(rbuf[0], 8'h03, "reg 04"); expect(rbuf[1], 8'h13, "reg 05 (b2, b3 read 0)"); expect(rbuf[3], 8'h3c, "reg 07"); expect(rbuf[4], 8'h05, "reg 08");
        expect(ctrl, 8'h03, "ctrl port"); expect(fx2cfg, 8'h13, "fx2cfg port"); expect(tlen, 8'h3c, "tlen port"); expect(trate, 8'h05, "trate port");
        $display("  RW regs ok");
        // PA3 interlock: stream_en = reg 04 b0 and PA3 low; reg 06 b5 shows PA3
        if (stream_en !== 1'b1) begin $display("ERROR stream_en low with b0 set and PA3 low"); fails = fails + 1; end
        pa3 = 1; repeat (4) @(posedge clk);
        if (stream_en !== 1'b0) begin $display("ERROR stream_en high with PA3 high"); fails = fails + 1; end
        i2c_read(8'h06, 1); expect(rbuf[0] & 8'h20, 8'h20, "reg 06 b5 (PA3 high)");
        i2c_read(8'h04, 1); expect(rbuf[0], 8'h03, "reg 04 kept while PA3 high");
        pa3 = 0; repeat (4) @(posedge clk);
        if (stream_en !== 1'b1) begin $display("ERROR stream_en not back after PA3 low"); fails = fails + 1; end
        i2c_read(8'h06, 1); expect(rbuf[0] & 8'h20, 8'h00, "reg 06 b5 (PA3 low)");
        $display("  PA3 interlock ok");
        // counters: a packet every cycle, a drop every other cycle
        @(posedge clk); pkt <= 1;
        i2c_read(8'h0c, 4);
        if ({rbuf[3], rbuf[2], rbuf[1], rbuf[0]} !== at_latch) begin
            $display("ERROR packet counter read %08x, value at the latch %08x", {rbuf[3], rbuf[2], rbuf[1], rbuf[0]}, at_latch); fails = fails + 1;
        end else $display("  packet counter latched consistently: %0d", at_latch);
        i2c_read(8'h18, 4);
        if ({rbuf[3], rbuf[2], rbuf[1], rbuf[0]} !== at_latch6 || at_latch6 == 0) begin
            $display("ERROR EP6 packet counter read %08x, value at the 0x0c latch %08x", {rbuf[3], rbuf[2], rbuf[1], rbuf[0]}, at_latch6); fails = fails + 1;
        end else $display("  EP6 packet counter latched with 0x0c: %0d of %0d", at_latch6, at_latch);
        i2c_read(8'h14, 4);
        if ({rbuf[3], rbuf[2], rbuf[1], rbuf[0]} > uptime || {rbuf[3], rbuf[2], rbuf[1], rbuf[0]} + 5000 < uptime) begin
            $display("ERROR uptime %0d now %0d", {rbuf[3], rbuf[2], rbuf[1], rbuf[0]}, uptime); fails = fails + 1;
        end else $display("  uptime %0d ok", {rbuf[3], rbuf[2], rbuf[1], rbuf[0]});
        pkt <= 0;
        // overflow flag
        i2c_read(8'h06, 1); expect(rbuf[0] & 8'h10, 8'h00, "overflow before");
        @(posedge clk); dn <= 3; @(posedge clk); dn <= 0;
        i2c_read(8'h06, 1); expect(rbuf[0] & 8'h10, 8'h10, "overflow set");
        i2c_read(8'h06, 1); expect(rbuf[0] & 8'h10, 8'h00, "overflow cleared by reading");
        i2c_read(8'h10, 4); expect(rbuf[0], 8'h03, "drop counter");
        $display("  overflow flag and drop counter ok");
        // image registers
        for (j = 0; j < 4; j = j + 1) wbuf[j] = 8'h90 + j;
        i2c_write(8'h20, 4);
        expect(iw[8'h20], 8'h90, "image write 20"); expect(iw[8'h23], 8'h93, "image write 23");
        if (niw != 4) begin $display("ERROR %0d image writes", niw); fails = fails + 1; end
        i2c_read(8'h3e, 4);
        expect(rbuf[0], 8'h3e ^ 8'h5a, "image read 3e"); expect(rbuf[3], 8'h41 ^ 8'h5a, "image read 41");
        $display("  image register pass-through ok");
        // bus timeout: the master abandons a read while the slave holds SDA low (bit 7 of 0x4d is 0)
        begin : abandon
            reg ack;
            i2c_start; i2c_byte_w(8'hf0, ack); i2c_byte_w(8'h00, ack);
            i2c_start; i2c_byte_w(8'hf1, ack);          // SCL is left low here, the slave drives bit 7
            #(10 * T);
            if (sda_low !== 1'b1) begin $display("ERROR timeout test: slave not holding SDA low"); fails = fails + 1; end
            repeat (1500000 - 2000) @(posedge clk);
            if (sda_low !== 1'b1) begin $display("ERROR timeout: SDA released before 50 ms"); fails = fails + 1; end
            repeat (3000) @(posedge clk);
            if (sda_low !== 1'b0) begin $display("ERROR timeout: SDA still held low after 50 ms"); fails = fails + 1; end
            else $display("  abandoned read: SDA released after 50 ms of SCL inactivity");
            m_sda = 1; #(T); m_scl = 1; #(4 * T);       // master gives SCL back
            i2c_read(8'h00, 2);
            expect(rbuf[0], 8'h4d, "read after the timeout"); expect(rbuf[1], 8'h0d, "read after the timeout");
        end
        if (fails) $display("TB FAIL"); else $display("TB PASS");
        $finish;
    end
endmodule
