// tb_pinmon: the whole pin-monitor image against fx2_model and an I2C master.
// Stimulus: pad 47 high, pad 54 gets 40 edges, pad 129 a 100 kHz square wave (frequency meter pad),
// pad 58 one rising edge (trace trigger), clocks LLC 27 MHz, BIT_CLK 12.288 MHz, PCI 30 MHz.
// The host takes the packets (packets.txt); the bench also reads the snapshot over I2C (i2c.txt).
// check_pinmon.py checks packets, records, snapshot fields, frequencies, the trace and the I2C copy.
`timescale 1ns/1ps
module tb_pinmon;
    localparam T = 1250;                  // quarter of a 200 kHz I2C bit
    reg ifclk = 0, llc = 0, bclk = 0, pclk = 0;
    always #16.667 ifclk = ~ifclk;
    always #18.5185 llc = ~llc;
    always #40.690 bclk = ~bclk;
    initial begin #7; forever #16.667 pclk = ~pclk; end

    reg  [144:0] pv = 145'd0;
    wire flaga, flagb, flagc, flagd;
    reg  m_scl = 1, m_sda = 1;
    wire [144:0] pw = {pv[144:143], m_scl, flaga, flagb, flagc, pv[138:125], flagd, pv[123:0]};
    wire sda;
    assign sda = m_sda ? 1'bz : 1'b0;
    pullup (sda);
    wire sda_bus = sda;

    wire [7:0] fd; wire slrd, slwr, sloe, pktend; wire [1:0] fifoadr;
    integer fails = 0, j, fh;
    reg [7:0] wbuf [0:63]; reg [7:0] rbuf [0:63];

    pinmon dut (
        .ifclk(ifclk), .llc(llc), .ac_bitclk(bclk), .pci_clk(pclk),
        .fd(fd), .slrd(slrd), .slwr(slwr), .sloe(sloe), .fifoadr(fifoadr), .pktend(pktend),
`include "pinmon_tbconn.vh"
        .i2c_sda(sda));

    fx2_model #(.FLAG_DLY(1)) fx2 (
        .ifclk(ifclk), .fd(fd), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(flagd),
        .fifo_rst(pv[134]), .stall_all(1'b0), .stall_ep2(1'b0), .stall_ep6(1'b0), .host_cyc(16'd300));

    `include "i2c_master.vh"

    // PA3 interlock: from 4 IFCLK after pad 134 goes high until it goes low, SLWR must stay low and
    // FD must not be driven (the FX2 model resets its FIFOs while 134 is high, as an alt change would)
    integer pa3_cnt = 0, pa3_bad = 0, slwr_seen = 0;
    always @(posedge ifclk) begin
        pa3_cnt <= pv[134] ? pa3_cnt + 1 : 0;
        if (pa3_cnt >= 4 && (slwr !== 1'b0 || fd !== 8'bzzzzzzzz)) pa3_bad = pa3_bad + 1;
        if (pv[134] && slwr === 1'b1) slwr_seen = slwr_seen + 1;
    end

    // 100 kHz on pad 129
    initial forever begin #5000 pv[129] = ~pv[129]; end
    // PKTEND (pin 130) and SLOE/SLRD must never be asserted
    integer pk_bad = 0;
    always @(posedge ifclk) if (!dut.rst && (pktend !== 1'b0 || sloe !== 1'b0 || slrd !== 1'b0)) pk_bad = pk_bad + 1;

    task wr1(input [7:0] r, input [7:0] v); begin wbuf[0] = v; i2c_write(r, 1); end endtask

    initial begin
        fx2.open_file("pinmon_packets.txt");
        fh = $fopen("pinmon_i2c.txt", "w");
        pv[47] = 1;
        #1000000;                               // 1 ms
        i2c_read(8'h00, 4);
        $display("  id: %02x %02x %02x %02x", rbuf[0], rbuf[1], rbuf[2], rbuf[3]);
        if (rbuf[0] != 8'h4d || rbuf[1] != 8'h0d || rbuf[2] != 8'h01) begin $display("ERROR identity registers"); fails = fails + 1; end
        i2c_read(8'h30, 2);
        if (rbuf[0] != 86 || rbuf[1] != 113) begin $display("ERROR pad count / snapshot length %0d %0d", rbuf[0], rbuf[1]); fails = fails + 1; end
        wr1(8'h21, 8'd79);                      // frequency meter pad: index 79 = pin 129
        wr1(8'h07, 8'd10); wr1(8'h08, 8'd20);   // test records: 40 bytes every 20 us
        wr1(8'h22, 8'd0); wr1(8'h23, 8'd1);     // trace group 0, every 2nd IFCLK
        wr1(8'h24, 8'd19); wr1(8'h25, 8'd1);    // channel 19 (pin 58), rising
        wr1(8'h26, 8'd100); wr1(8'h27, 8'd0);   // 100 samples before the trigger
        wr1(8'h28, 8'h01);                      // arm
        wr1(8'h04, 8'h03);                      // streams + test source on
        // pad 54: 40 edges
        for (j = 0; j < 40; j = j + 1) begin #3000 pv[54] = ~pv[54]; end
        #200000;
        pv[58] = 1;                             // trace trigger
        #8000000;                               // 8 ms of streaming
        // PA3 high mid-stream (as on SET_CONFIGURATION / alt 0): streams stop at once, packet aborted
        while (dut.rd_pend) @(posedge ifclk);  // after the trace records went out (and their flush)
        #2500000;
        @(posedge ifclk); while (!(dut.u_pkt.st == 1'b1 && dut.u_pkt.k > 10'd100)) @(posedge ifclk);
        #1 pv[134] = 1;
        #300000;                                // the host drains the complete packets meanwhile
        i2c_read(8'h06, 1);
        if (!(rbuf[0] & 8'h20)) begin $display("ERROR reg 06 b5 not set with PA3 high"); fails = fails + 1; end
        $fwrite(fx2.fh, "N\n");                 // new stream session after the interlock
        pv[134] = 0;
        $display("  PA3 interlock: %0d SLWR cycles after PA3 rose (pipeline), %0d violations", slwr_seen, pa3_bad);
        if (pa3_bad != 0 || slwr_seen > 3) begin $display("ERROR PA3 interlock"); fails = fails + 1; end
        #12000000;                              // 12 ms
        // snapshot over I2C: the pointer write of 0x40 latches it; read in two parts
        i2c_read(8'h40, 60);
        for (j = 0; j < 60; j = j + 1) $fwrite(fh, "%02x", rbuf[j]);
        i2c_read(8'h7c, 53);
        for (j = 0; j < 53; j = j + 1) $fwrite(fh, "%02x", rbuf[j]);
        $fwrite(fh, "\n");
        i2c_read(8'h28, 2);
        $display("  trace status %02x, captures %0d", rbuf[0], rbuf[1]);
        if (rbuf[0] != 8'h04 || rbuf[1] != 1) begin $display("ERROR trace status"); fails = fails + 1; end
        wr1(8'h04, 8'h01);                      // test source off
        #3000000;
        wr1(8'h04, 8'h00);                      // streams off, let the host drain the FX2
        #2000000;
        begin : epcount
            integer tot, e6;
            i2c_read(8'h0c, 4); tot = {rbuf[3], rbuf[2], rbuf[1], rbuf[0]};
            i2c_read(8'h18, 4); e6 = {rbuf[3], rbuf[2], rbuf[1], rbuf[0]};
            // the image counts packets of both sessions; the model counts what the host took (all, after
            // the drain) plus the one packet aborted by the PA3 case
            $display("  packets sent: %0d, to EP6 %0d (host took EP2 %0d, EP6 %0d)", tot, e6, fx2.pkts2, fx2.pkts6);
            if (e6 != fx2.pkts6 || tot - e6 != fx2.pkts2) begin $display("ERROR per-endpoint packet counters"); fails = fails + 1; end
        end
        // FIFOADR debug override (register 2c): b1 -> pin 130 = fifoadr[0], b2 -> pin 131 = fifoadr[1]
        wr1(8'h2c, 8'h05); #2000;
        if (fifoadr !== 2'b10) begin $display("ERROR override 05: fifoadr %b", fifoadr); fails = fails + 1; end
        wr1(8'h2c, 8'h03); #2000;
        if (fifoadr !== 2'b01) begin $display("ERROR override 03: fifoadr %b", fifoadr); fails = fails + 1; end
        i2c_read(8'h2c, 1); if (rbuf[0] != 8'h03) begin $display("ERROR reg 2c reads %02x", rbuf[0]); fails = fails + 1; end
        wr1(8'h2c, 8'h00); #2000;
        if (fifoadr !== 2'b00) begin $display("ERROR override off: fifoadr %b", fifoadr); fails = fails + 1; end
        $display("  FIFOADR override (reg 2c) ok");
        if (pk_bad != 0) begin $display("ERROR PKTEND/SLOE/SLRD asserted in %0d cycles", pk_bad); fails = fails + 1; end
        $fclose(fh); $fclose(fx2.fh);
        $display("packets EP2 %0d EP6 %0d, model errors %0d", fx2.pkts2, fx2.pkts6, fx2.errors);
        if (fx2.errors != 0 || fails != 0) $display("TB FAIL"); else $display("TB PASS");
        $finish;
    end
endmodule
