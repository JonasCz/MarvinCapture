// tb_dv_ir: the dv image's isochronous receive path (phase 2, docs/reference/fpga-dv.md#isochronous-receive)
// against fw3226_model's IR DMA (buffer-fill + isochHeader, its 4 KB IR FIFO, the master stub
// honouring disconnect and Retry) and fx2_model, with pci_check watching every edge.
// The host programs everything through the tunnel as p1394_transport_tunnel.c does (PCI set-up, IR
// context 0: ContextControlClear, parser reset + enable (98), ContextMatch tag1 | channel, CommandPtr
// = the synthesized descriptors | Z, bufferFill | isochHeader, run). A 1394-side source hands one
// packet per cycle (CYC IFCLK = 125 us at 30 MHz) to the model's FIFO: DV (61883-2, 488 bytes, an
// empty CIP-only packet every 16th cycle) and HDV (61883-4, 1-3 source packets, DBS 6, FN 3, SPH).
// Every accepted packet is logged to ir_sent.txt ("S n hex(CIP + data)"; "L n" lost in the model's
// FIFO; "X" parser restarted); check_dv_ir.py rebuilds the packets from the stream-1 records in
// dv_packets.txt and compares, including the record type each packet must get (1 compact, 2 full,
// 3 full + previous bad).
// Covered: descriptor reads (the model checks INPUT_MORE / b = 3 / Z), a long DV run with empties,
// a 1394-side DBC break, a bad xferStatus, DV -> HDV -> DV, AR-like writes into region 2 between the
// packets (events on stream 0, in order), tunnel reads queued while the IR DMA runs, host stalls
// (fx2 stall_all) of 1 ms (no loss) and a long one (the time to the first packet lost in the model's
// FIFO is measured: the whole buffering chain), a desync (bad tcode) and the host's restart, the
// parser disabled while the context runs (writes discarded, no Retry), descriptor writebacks
// forwarded (98 b1). No record is ever dropped by pkt_in (Retry back-pressure only).
// Revision 4 (hardware round 8): the FW3226 overflow as seen on hardware (fw.ir_ovf_mode 1: the
// packet that overflows is cut, its tail and trailer filled with an xferStatus-like quadlet 0014xxxx,
// then silence; mode 2: cut without fill or trailer; extra fill quadlets after the trailer): the
// parser must hunt and resync at the next header by itself (99 b0 clear again, 9b counts), the cut
// packet's record must be followed by a type 3 record (the host drops it), the loss shows as a DBC
// break; a bad header resyncs the same way. Log lines: "B n" = the packet n was cut (its record's
// payload is not checked), "Z" = the next packet has a bad header (discarded).
// Revision 5 (ZLP after idle, docs/reference/fpga-dv.md#zero-length-packet-after-idle): the host model reads 8-packet (4 KiB)
// transfers; no zero-length packet while DV / HDV flows (including the 1 ms and the long host stall),
// at least ZLP_GAP cycles after the last SLWR for every one (fx2_model), every transfer ended at the
// end, data integrity unchanged (check_stream.py, check_dv_ir.py).
`timescale 1ns/1ps
module tb_dv_ir;
    parameter integer CYC = 3750;                // IFCLK per 1394 cycle (125 us at 30 MHz)
    parameter integer REFETCH = 0;               // model: re-read the descriptor per packet
    parameter integer DEVSEL_CLK = 2;
    parameter integer TW = 1;
    parameter integer LONG = 0;                  // 1: also a 20 ms stall
    parameter integer XFER = 8;                  // host transfer: 8 packets (4 KiB)
    localparam integer ZP = 2 << 13;             // the image's ZLP period (uptime bit 13: 16384 IFCLK)
    localparam T = 250;                          // quarter of a 1 MHz I2C bit
    localparam [31:0] TB  = 32'h0100_0000;
    localparam [31:0] BAR = 32'h0200_0000;
    localparam real HALF = 16.667;
    reg clk = 0; always #(HALF) clk = ~clk;
    reg prst_n = 0, pa3 = 1;
    integer i, j, fails = 0;

    // ------------------------------------------------------------ PCI bus
    wire [31:0] ad;
    wire [3:0]  cbe_n;
    wire frame_n, irdy_n, trdy_n, devsel_n, stop_n, gnt_n, par;
    pullup (frame_n); pullup (irdy_n); pullup (trdy_n); pullup (devsel_n); pullup (stop_n); pullup (gnt_n);
    pullup (par);
    pullup (cbe_n[0]); pullup (cbe_n[1]); pullup (cbe_n[2]); pullup (cbe_n[3]);
    genvar gj;
    generate for (gj = 0; gj < 32; gj = gj + 1) begin : pu
        pullup (ad[gj]);
    end endgenerate

    // ------------------------------------------------------------ FX2
    wire [7:0] fd; wire slrd, slwr, pktend, sloe; wire [1:0] fifoadr;
    wire flaga, flagb, flagc, flagd;
    reg  stall_all = 0;
    fx2_model #(.FLAG_DLY(4), .XFER(XFER), .ZLP_GAP(ZP - 600)) fx2 (
        .ifclk(clk), .fd(fd), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr), .pktend(pktend),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(flagd),
        .fifo_rst(1'b0), .stall_all(stall_all), .stall_ep2(1'b0), .stall_ep6(1'b0), .host_cyc(16'd300));

    // ------------------------------------------------------------ DUT
    reg  m_scl = 1, m_sda = 1;
    wire sda;
    assign sda = m_sda ? 1'bz : 1'b0;
    pullup (sda);
    wire sda_bus = sda;
    dv #(.LEASE_BITS(26), .WD_CLKS(100), .GNT_CLKS(3000), .FLUSH(30000)) dut (
        .ifclk(clk), .fd(fd), .slrd(slrd), .slwr(slwr), .pktend(pktend), .fifoadr(fifoadr), .sloe(sloe),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .pci_inta_n(1'b1),
        .fx2_pa3(pa3), .i2c_scl(m_scl), .i2c_sda(sda),
        .pci_ad(ad), .pci_cbe_n(cbe_n), .pci_frame_n(frame_n), .pci_irdy_n(irdy_n),
        .pci_trdy_n(trdy_n), .pci_devsel_n(devsel_n), .pci_stop_n(stop_n), .pci_gnt_n(gnt_n), .pci_par(par));

    wire m_ad, m_cbe, m_frame, m_irdy, m_trdy, m_devsel, m_stop, m_par;
    fw3226_model #(.DEVSEL_CLK(DEVSEL_CLK), .TW(TW)) fw (
        .clk(clk), .prst_n(prst_n), .ad(ad), .cbe_n(cbe_n), .frame_n(frame_n), .irdy_n(irdy_n),
        .trdy_n(trdy_n), .devsel_n(devsel_n), .stop_n(stop_n), .par(par), .gnt_n(gnt_n), .idsel(1'b1),
        .oe_ad(m_ad), .oe_cbe(m_cbe), .oe_frame(m_frame), .oe_irdy(m_irdy), .oe_trdy(m_trdy),
        .oe_devsel(m_devsel), .oe_stop(m_stop), .oe_par(m_par));

    reg mask = 1;
    pci_check chk (.clk(clk), .mask(mask), .ad(ad), .cbe_n(cbe_n), .frame_n(frame_n), .irdy_n(irdy_n),
        .trdy_n(trdy_n), .devsel_n(devsel_n), .stop_n(stop_n), .gnt_n(gnt_n), .par(par),
        .oe_a({dut.par_oe, dut.stop_oe, dut.devsel_oe, dut.trdy_oe, dut.irdy_oe, dut.frame_oe, dut.cbe_oe, dut.ad_oe}),
        .oe_b({m_par, m_stop, m_devsel, m_trdy, m_irdy, m_frame, m_cbe, m_ad}));

    reg [7:0] wbuf [0:127]; reg [7:0] rbuf [0:63];
    `include "i2c_master.vh"
    task fail(input [8*80-1:0] msg); begin $display("ERROR tb: %0s at %0t", msg, $time); fails = fails + 1; end endtask

    // ------------------------------------------------------------ producer log (streams 0 and 1)
    integer pf, sf;
    wire [1:0] ps = dut.u_core.p_start, pok = dut.u_core.p_ok, pen = dut.u_core.p_en;
    wire [1:0] pcm = dut.u_core.p_commit, pab = dut.u_core.p_abort, pdr = dut.u_core.p_drop;
    wire [15:0] pd = dut.u_core.p_data;
    wire        sen = dut.u_core.stream_en;
    reg [7:0] rb0 [0:5000]; reg [7:0] rb1 [0:5000];
    integer n0 = 0, n1 = 0, k, recs1 = 0, drops = 0, n_ev = 0;
    reg open0 = 0, open1 = 0;
    reg [31:0] ev_addr [0:8191]; reg [31:0] ev_data [0:8191]; reg [31:0] ev_next;
    reg [7:0] rep_status [0:255]; reg [31:0] rep_data [0:255]; reg rep_seen [0:255];
    initial for (k = 0; k < 256; k = k + 1) rep_seen[k] = 0;
    always @(posedge clk) begin
        if (!dut.rst && sen) begin
            if (ps[0]) begin open0 = pok[0]; n0 = 0; end
            if (pen[0] && open0) begin rb0[n0] = pd[7:0]; n0 = n0 + 1; end
            if (pab[0]) open0 = 0;
            if (pcm[0] && open0) begin
                $fwrite(pf, "R 0 %0d ", fx2.cycle);
                for (k = 0; k < n0; k = k + 1) $fwrite(pf, "%02x", rb0[k]);
                $fwrite(pf, "\n"); open0 = 0;
                if (rb0[0] == 8'h20 && n0 == 11) begin
                    ev_addr[n_ev % 8192] = {rb0[5], rb0[4], rb0[3], rb0[2]}; ev_data[n_ev % 8192] = {rb0[10], rb0[9], rb0[8], rb0[7]};
                    ev_next = ev_addr[n_ev % 8192] + 4; n_ev = n_ev + 1;
                end else if (rb0[0] == 8'h30 && n0 == 6) begin
                    ev_addr[n_ev % 8192] = ev_next; ev_data[n_ev % 8192] = {rb0[5], rb0[4], rb0[3], rb0[2]};
                    ev_next = ev_next + 4; n_ev = n_ev + 1;
                end else if (rb0[0] == 8'h10 && n0 == 10) begin
                    rep_status[rb0[2]] = rb0[3]; rep_data[rb0[2]] = {rb0[9], rb0[8], rb0[7], rb0[6]}; rep_seen[rb0[2]] = 1;
                end
            end
            if (ps[1]) begin open1 = pok[1]; n1 = 0; end
            if (pen[1] && open1) begin rb1[n1] = pd[15:8]; n1 = n1 + 1; end
            if (pcm[1] && open1) begin
                $fwrite(pf, "R 1 %0d ", fx2.cycle);
                for (k = 0; k < n1; k = k + 1) $fwrite(pf, "%02x", rb1[k]);
                $fwrite(pf, "\n"); open1 = 0; recs1 = recs1 + 1;
            end
            if (pdr[0]) begin $fwrite(pf, "D 0 %0d\n", fx2.cycle); drops = drops + 1; end
            if (pdr[1]) begin $fwrite(pf, "D 1 %0d\n", fx2.cycle); drops = drops + 1; fail("stream 1 record dropped (must be Retry)"); end
        end
    end

    // ------------------------------------------------------------ IR sink statistics
    integer ir_q = 0, ir_rty = 0, wb_seen = 0;
    always @(posedge clk) begin
        if (dut.ir_we) ir_q = ir_q + 1;
        // a region-3 write answered with Retry: STOP# without TRDY# while we claim a write
        if (dut.u_core.u_pci.g_tgt.u_t.st == 3'd1 && dut.u_core.u_pci.g_tgt.u_t.hit &&
            dut.u_core.u_pci.g_tgt.u_t.wr && dut.u_core.u_pci.g_tgt.u_t.ir_reg && !dut.ir_ready) ir_rty = ir_rty + 1;
    end

    // ------------------------------------------------------------ host side (tunnel over I2C)
    reg [7:0] tagc = 0, done_exp = 0;
    reg [7:0] st; reg [31:0] rd; reg [7:0] b;
    task wr1(input [7:0] r, input [7:0] v); begin wbuf[0] = v; i2c_write(r, 1); end endtask
    task rd1(input [7:0] r, output [7:0] v); begin i2c_read(r, 1); v = rbuf[0]; end endtask
    task fill(input integer o, input [7:0] op, input [3:0] cmd, input [3:0] be, input [7:0] flags,
              input [31:0] addr, input [31:0] data);
        begin
            tagc = tagc + 1; rep_seen[tagc] = 0;
            wbuf[o] = op; wbuf[o+1] = {be, cmd}; wbuf[o+2] = tagc; wbuf[o+3] = flags;
            wbuf[o+4] = addr[7:0]; wbuf[o+5] = addr[15:8]; wbuf[o+6] = addr[23:16]; wbuf[o+7] = addr[31:24];
            wbuf[o+8] = data[7:0]; wbuf[o+9] = data[15:8]; wbuf[o+10] = data[23:16]; wbuf[o+11] = data[31:24];
        end
    endtask
    task run(input [7:0] op, input [3:0] cmd, input [3:0] be, input [7:0] flags, input [31:0] addr, input [31:0] data);
        integer w;
        begin
            fill(0, op, cmd, be, flags, addr, data); wbuf[12] = 8'h01;
            i2c_write(8'h24, 13);
            done_exp = done_exp + 1;
            w = 0;
            i2c_read(8'h30, 11);
            while (rbuf[1] != done_exp && w < 50) begin i2c_read(8'h30, 11); w = w + 1; end
            if (rbuf[1] != done_exp) begin
                $display("  no reply: op %0d addr %08x: started %0d done %0d expected %0d, master state %0d, queue %0d, arb %0d, gnt %b, s0 avail %0d",
                         op, addr, rbuf[0], rbuf[1], done_exp, dut.u_core.u_pci.u_m.st, dut.u_core.q_ent, dut.u_core.u_pci.arb_state, gnt_n,
                         dut.u_core.u_pkt.avail_b[12:0]);
                fail("no reply"); st = 8'hff; done_exp = rbuf[1];
            end
            else begin st = rbuf[4]; rd = {rbuf[10], rbuf[9], rbuf[8], rbuf[7]}; end
        end
    endtask
    task cfg_wr(input [7:0] r, input [31:0] v, input [3:0] be); run(1, 4'b1011, be, 8'h40, {24'd0, r}, v); endtask
    task mem_rd(input [31:0] a); run(1, 4'b0110, 4'hf, 0, a, 0); endtask
    task mem_wr(input [31:0] a, input [31:0] v); begin run(1, 4'b0111, 4'hf, 0, a, v); if (st != 0) fail("tunnel write"); end endtask
    task ctlw(input [31:0] v); run(3, 0, 0, 0, 0, v); endtask

    // ------------------------------------------------------------ the 1394 side: one packet per cycle
    // CIP wire bytes: q0 = EOH0|SID, DBS, FN|QPC|SPH, DBC; q1 = EOH1|FMT, FDF, SYT hi, SYT lo.
    // AD value of a payload quadlet = {b3, b2, b1, b0} (wire order on AD[7:0] first).
    integer gen_on = 0, gen_mode = 0;            // 0 DV, 1 HDV
    integer pk_n = 0, cyc_n = 0, gen_dbc = 0, sent = 0, lost = 0, empties = 0;
    integer bad_next = 0, bogus_next = 0, hdv_n = 0, cuts = 0;
    reg [1:0] ok;
    reg [7:0] pb [0:4095];
    task put_q(input integer q);                 // pb[4q..4q+3] -> ir_pay[q]
        begin fw.ir_pay[q] = {pb[4*q+3], pb[4*q+2], pb[4*q+1], pb[4*q]}; end
    endtask
    task send_packet;
        integer len, nd, dbs, fn, sph, fmt, fdf, blocks, e, q;
        reg [31:0] h;
        begin
            e = 0;
            if (gen_mode == 0) begin
                dbs = 120; fn = 0; sph = 0; fmt = 8'h00; fdf = 8'h80;
                e = (cyc_n % 16 == 15);
                nd = e ? 0 : 480; blocks = e ? 0 : 1;
            end else begin
                dbs = 6; fn = 3; sph = 1; fmt = 8'h20; fdf = 8'h00;
                e = (cyc_n % 4 == 3);
                hdv_n = (hdv_n % 3) + 1;
                nd = e ? 0 : 192 * hdv_n; blocks = e ? 0 : 8 * hdv_n;
            end
            len = 8 + nd;
            pb[0] = 8'h01; pb[1] = dbs; pb[2] = (fn << 6) | (sph << 2); pb[3] = gen_dbc[7:0];
            pb[4] = 8'h80 | fmt; pb[5] = fdf; pb[6] = cyc_n[15:8]; pb[7] = cyc_n[7:0];
            for (q = 0; q < nd; q = q + 1) pb[8 + q] = (q < 4) ? (pk_n >> (8 * q)) : ((pk_n * 13 + q * 7 + (q >> 8)) & 8'hff);
            for (q = 0; q < len / 4; q = q + 1) put_q(q);
            h = {len[15:0], 2'b01, 6'd5, 4'ha, 4'd0};
            if (bogus_next) begin h[7:4] = 4'h0; bogus_next = 0; $fwrite(sf, "Z\n"); end
            if (bad_next && !e) begin
                // the model applies ir_bad_evt to the packet at its FIFO head: send into an empty FIFO
                while (fw.irq_pk != 0) @(posedge clk);
                fw.ir_bad_evt = 5'h1d; bad_next = 0;
            end
            fw.ir_rx(h, len / 4, ok);
            if (ok == 2) begin
                cuts = cuts + 1;
                if (!e) $fwrite(sf, "B %0d\n", pk_n); else $fwrite(sf, "E\n");
            end else if (e) empties = empties + (ok != 0);
            else if (ok) begin
                $fwrite(sf, "S %0d %0d ", pk_n, fw.ir_bad_evt != 0);
                for (q = 0; q < len; q = q + 1) $fwrite(sf, "%02x", pb[q]);
                $fwrite(sf, "\n"); sent = sent + 1;
            end else begin $fwrite(sf, "L %0d\n", pk_n); lost = lost + 1; end
            if (!e) pk_n = pk_n + 1;
            gen_dbc = (gen_dbc + blocks) % 256;
        end
    endtask
    integer t_stall = -1, t_loss = -1, lost0 = 0, t_fx2 = -1, t_rty = -1;
    // no ZLP while the source streams (zforbid windows), and its count
    reg     zforbid = 0;
    integer zbad = 0, zin = 0;
    always @(posedge clk) if (pktend === 1'b1) begin zin = zin + 1; if (zforbid) zbad = zbad + 1; end
    always @(posedge clk) if (t_stall >= 0) begin
        if (t_fx2 < 0 && fx2.nfull[0] == 4 && fx2.nfull[1] == 4) t_fx2 = fx2.cycle;
        if (t_rty < 0 && dut.u_core.u_pci.g_tgt.u_t.st == 3'd1 && dut.u_core.u_pci.g_tgt.u_t.ir_reg &&
            dut.u_core.u_pci.g_tgt.u_t.wr && !dut.ir_ready) t_rty = fx2.cycle;
    end
    initial begin
        forever begin
            repeat (CYC) @(posedge clk);
            if (gen_on) begin
                send_packet; cyc_n = cyc_n + 1;
                if (t_stall >= 0 && t_loss < 0 && fw.ir_lost > lost0) t_loss = fx2.cycle;
            end
        end
    end
    task cycles(input integer n); repeat (n * CYC) @(posedge clk); endtask

    // a host stall until the model's FIFO overflows (cuts a packet), then on: the parser must resync
    task ovf_test(input integer mode, input integer extra, input integer silence, input [8*60-1:0] what);
        integer c0, l0, w;
        reg [7:0] n9b, s, bp, bp2;
        begin
            i2c_read(8'h9b, 1); n9b = rbuf[0];
            i2c_read(8'h9c, 1);                            // clears the back-pressure run (9c)
            fw.ir_ovf_mode = mode; fw.ir_ovf_extra = extra; fw.ir_ovf_silence = silence;
            c0 = fw.ir_cuts; l0 = fw.ir_lost;
            stall_all = 1;
            w = 0; while (fw.ir_cuts == c0 && w < 600000) begin @(posedge clk); w = w + 1; end
            repeat (CYC) @(posedge clk);                   // one more packet into the full FIFO
            stall_all = 0;
            cycles(40);
            i2c_read(8'h9c, 1); bp = rbuf[0];
            i2c_read(8'h9c, 1); bp2 = rbuf[0];
            rd1(8'h99, s); i2c_read(8'h9b, 1);
            $display("  overflow (%0s): %0d cut, %0d lost whole; 99 = %02x, 9b %0d -> %0d; 9c back-pressure run %0d ticks, then %0d",
                     what, fw.ir_cuts - c0, fw.ir_lost - l0, s, n9b, rbuf[0], bp, bp2);
            if (bp < 20) fail("overflow: 9c did not see the back-pressure run (FW3226 FIFO full after ~33 ticks)");
            if (bp2 > 1) fail("overflow: 9c not cleared by its read");
            if (fw.ir_cuts == c0) fail("overflow: no packet was cut");
            if (s[0]) fail("overflow: the parser is still hunting (desync)");
            if (rbuf[0] == n9b) fail("overflow: 9b did not count the event");
        end
    endtask

    // ------------------------------------------------------------ host IR start / stop (as the transport)
    task ir_start;
        integer w;
        begin
            mem_wr(BAR + 32'h404, 32'hffffffff);          // ContextControlClear: everything
            w = 0; mem_rd(BAR + 32'h400);
            while (rd[10] && w < 100) begin mem_rd(BAR + 32'h400); w = w + 1; end
            wr1(8'h98, 8'h00); wr1(8'h98, 8'h01);         // parser reset + enable
            mem_wr(BAR + 32'h0ac, 32'h1);                 // IsoRecvIntMaskClear bit 0
            mem_wr(BAR + 32'h410, 32'h2000_0000 | 32'd5); // ContextMatch: tag1 (CIP), channel 5
            mem_wr(BAR + 32'h40c, TB | 32'h1);            // CommandPtr: descriptor 0, Z = 1
            mem_wr(BAR + 32'h400, 32'hc000_0000);         // bufferFill | isochHeader
            mem_wr(BAR + 32'h400, 32'h0000_8000);         // run
            mem_rd(BAR + 32'h400);
            if (!rd[15] || rd[11] || rd[31:30] != 2'b11) fail("IR context not running");
            $fwrite(sf, "X\n");
        end
    endtask
    task ir_stop;
        integer w;
        begin
            mem_wr(BAR + 32'h404, 32'h0000_8000);
            w = 0; mem_rd(BAR + 32'h400);
            while (rd[10] && w < 200) begin mem_rd(BAR + 32'h400); w = w + 1; end
            if (rd[10]) fail("IR context still active");
            wr1(8'h98, 8'h00);
        end
    endtask

    // ------------------------------------------------------------ the run
    integer e0, r0, ret0, q0, ev0, t0, wb0;
    reg [7:0] s99;
    initial begin
        pf = $fopen("dv_producer.txt", "w");
        sf = $fopen("ir_sent.txt", "w");
        fx2.open_file("dv_packets.txt");
        fw.ir_refetch = REFETCH;
        repeat (40) @(posedge clk);
        i2c_read(8'h20, 4);
        if (rbuf[0] != 8'h44 || rbuf[1] != 8'h56 || rbuf[2] != 8'h08 || rbuf[3][2:0] != 3'd1) fail("identity: dv rev 8 with one extension stream");
        pa3 = 0; repeat (40) @(posedge clk);
        prst_n = 1; repeat (20) @(posedge clk);
        mask = 0;
        ctlw(32'h8); ctlw(32'h1);
        cfg_wr(8'h0c, 32'h0, 4'h2);                       // latency timer 0
        cfg_wr(8'h10, BAR, 4'hf);
        cfg_wr(8'h04, 32'h0000_0006, 4'h3);               // memory + bus master
        mem_wr(BAR + 32'h08c, 32'hffffffff);              // IntMaskClear
        wr1(8'h55, 8'h01);                                // hold events while streams are off
        wr1(8'h04, 8'h01);                                // streams on
        ctlw(32'h7);                                      // layer, GNT# parked, target

        // ---------------- IR context on, DV
        ir_start;
        gen_on = 1; gen_mode = 0;
        cycles(2); zforbid = 1;
        cycles(38);
        i2c_read(8'h98, 4);
        $display("  DV: 40 cycles, %0d packets sent (%0d empty), regs 98-9a %02x %02x %02x",
                 sent, empties, rbuf[0], rbuf[1], rbuf[2]);
        if (rbuf[1][0]) fail("desync in a clean DV stream");
        // ---------------- a 1394-side break: the source skips a data block (DBC jump)
        gen_dbc = gen_dbc + 1; $fwrite(sf, "K\n");
        cycles(6);
        // ---------------- a bad xferStatus on one packet
        bad_next = 1; cycles(6);
        // ---------------- AR-like writes between the packets + tunnel reads queued meanwhile
        ev0 = n_ev; fw.ir_ar_every = 3;
        r0 = tagc;
        for (i = 0; i < 8; i = i + 1) fill(12 * i, 1, 4'b0110, 4'hf, 0, BAR, 0);
        i2c_write(8'ha0, 96); done_exp = done_exp + 8;
        cycles(30);
        fw.ir_ar_every = 0;
        for (i = 1; i <= 8; i = i + 1)
            if (!rep_seen[r0 + i] || rep_status[r0 + i] != 0 || rep_data[r0 + i] != 32'h01010010) fail("tunnel read while IR runs");
        if (n_ev - ev0 < 18) fail("AR-like events between the packets");
        for (i = ev0; i < n_ev; i = i + 2)
            if (ev_data[i % 8192][31:24] != 8'hab || ev_data[(i + 1) % 8192][31:24] != 8'hcd ||
                ev_data[(i + 1) % 8192][23:0] != ev_data[i % 8192][23:0]) fail("AR-like event contents");
        $display("  AR-like writes between the packets: %0d events; 8 tunnel reads queued meanwhile: replies ok", n_ev - ev0);
        // ---------------- HDV, then back to DV
        gen_mode = 1; cycles(40);
        gen_mode = 0; cycles(20);
        $display("  after DV -> HDV -> DV: %0d packets sent, %0d records, quadlets %0d, IR Retries %0d, FIFO max %0d of 1024 quadlets",
                 sent, recs1, ir_q, ir_rty, fw.ir_max_used);
        // ---------------- host stall of 1 ms: no loss
        lost0 = fw.ir_lost; ret0 = ir_rty; fw.ir_max_used = 0;
        stall_all = 1; repeat (30000) @(posedge clk); stall_all = 0;
        cycles(30);
        $display("  host stall 1 ms: lost %0d, IR Retries %0d, model FIFO max %0d quadlets", fw.ir_lost - lost0, ir_rty - ret0, fw.ir_max_used);
        if (fw.ir_lost != lost0) fail("packets lost in a 1 ms host stall");
        // ---------------- long host stall: time to the first loss in the FW3226's FIFO
        lost0 = fw.ir_lost; t_loss = -1; t_fx2 = -1; t_rty = -1; t_stall = fx2.cycle;
        stall_all = 1;
        t0 = 0; while (t_loss < 0 && t0 < 600000) begin @(posedge clk); t0 = t0 + 1; end
        repeat (60000) @(posedge clk);
        stall_all = 0;
        $display("  long host stall: FX2 buffers full after %0d us, image FIFO full (first IR Retry) after %0d us, first packet lost in the FW3226 model's 4 KB FIFO after %0d us; %0d lost in %0d us of stall",
                 (t_fx2 - t_stall) / 30, (t_rty - t_stall) / 30, (t_loss - t_stall) / 30, fw.ir_lost - lost0, (fx2.cycle - t_stall) / 30);
        if (t_loss < 0) fail("no loss in a long stall");
        t_stall = -1;
        cycles(40);
        if (LONG) begin
            lost0 = fw.ir_lost; stall_all = 1; repeat (600000) @(posedge clk); stall_all = 0; cycles(40);
            $display("  host stall 20 ms: %0d packets lost", fw.ir_lost - lost0);
        end
        zforbid = 0;
        $display("  ZLP: %0d while DV / HDV streamed (must be 0), %0d so far", zbad, zin);
        if (zbad != 0) fail("ZLP mid-stream");
        // ---------------- FW3226 overflow as on hardware (revision 4: the parser resyncs by itself)
        ovf_test(1, 0, 8, "cut + fill + trailer fill, 8 packets of silence");
        ovf_test(1, 5, 0, "cut + fill + trailer fill + 5 more fill quadlets");
        ovf_test(2, 0, 0, "cut without fill and trailer");
        fw.ir_ovf_mode = 0;
        // ---------------- desync: a header with a bad tcode; the parser resyncs at the next header
        i2c_read(8'h9b, 1); r0 = rbuf[0];
        bogus_next = 1; cycles(3);
        rd1(8'h99, s99); i2c_read(8'h9b, 1);
        if (s99[0] || rbuf[0] != ((r0 + 1) & 8'hff)) fail("no resync after a bad header (99 b0 / 9b)");
        else $display("  bad tcode: resynced at the next header (99 = %02x, 9b %0d -> %0d)", s99, r0, rbuf[0]);
        // the host restart (the fallback) still works
        gen_on = 0; repeat (2 * CYC) @(posedge clk);
        ir_stop;
        ir_start; gen_on = 1;
        cycles(12);
        rd1(8'h99, s99); if (s99[0]) fail("desync after the restart");
        // ---------------- parser disabled while the context runs: writes discarded, no Retry
        gen_on = 0; repeat (3 * CYC) @(posedge clk);       // the FIFO and the parser are empty
        ret0 = ir_rty; q0 = ir_q;
        wr1(8'h98, 8'h00); $fwrite(sf, "Y\n");
        gen_on = 1; cycles(8);
        if (ir_rty != ret0) fail("Retry while the parser is off");
        if (ir_q - q0 < 500) fail("region-3 writes not taken while the parser is off");
        $display("  parser off with the context running: %0d quadlets taken and discarded, no Retry", ir_q - q0);
        gen_on = 0; repeat (2 * CYC) @(posedge clk);
        ir_stop;
        // ---------------- descriptor writebacks forwarded as events (98 b1)
        ir_start; wr1(8'h98, 8'h03);
        ev0 = n_ev; gen_on = 1; cycles(6); gen_on = 0; repeat (2 * CYC) @(posedge clk);
        wb0 = 0;
        for (i = ev0; i < n_ev; i = i + 1) if (ev_addr[i % 8192][31:8] == TB[31:8] && ev_addr[i % 8192][3:0] == 4'hc) wb0 = wb0 + 1;
        if (wb0 < 5) fail("descriptor writebacks forwarded");
        $display("  98 b1: %0d descriptor writebacks forwarded as events", wb0);
        ir_stop;
        // ---------------- raw mode (98 b2, bring-up): the unparsed writes as events on stream 0
        $fwrite(sf, "Y\n");
        mem_wr(BAR + 32'h404, 32'hffffffff);
        wr1(8'h98, 8'h04);
        mem_wr(BAR + 32'h40c, TB | 32'h1);
        mem_wr(BAR + 32'h400, 32'hc000_0000);
        mem_wr(BAR + 32'h400, 32'h0000_8000);
        ev0 = n_ev; q0 = ir_q; gen_on = 1; gen_mode = 0; cyc_n = 0; cycles(3); gen_on = 0; repeat (2 * CYC) @(posedge clk);
        wb0 = 0; j = -1;
        for (i = ev0; i < n_ev; i = i + 1)
            if (ev_addr[i % 8192][31:12] == {TB[31:20], 8'h2f}) begin
                if (wb0 == 0) j = i;
                wb0 = wb0 + 1;
            end
        if (wb0 < 3 * 124 || j < 0 || ev_data[j % 8192] != 32'h01e8_45a0 || ev_data[(j + 1) % 8192][15:0] != 16'h7801 ||
            ir_q != q0) fail("raw mode: header + CIP as events, nothing in region 3");
        else $display("  98 b2 (raw): %0d IR write quadlets as events (header %08x, CIP q0 %08x)", wb0, ev_data[j % 8192], ev_data[(j + 1) % 8192]);
        ir_stop;
        // ---------------- end
        repeat (20000) @(posedge clk);
        while (dut.u_core.u_pkt.avail_b != 0 || fx2.nfull[0] != 0 || fx2.nfull[1] != 0 || dut.u_core.u_pkt.st != 0) @(posedge clk);
        repeat (600) @(posedge clk);
        t0 = 0;
        while ((fx2.xn[0] != 0 || fx2.xn[1] != 0 || fx2.nfull[0] != 0 || fx2.nfull[1] != 0 || fx2.fill[0] != 0 ||
                fx2.fill[1] != 0) && t0 < 3 * ZP) begin @(posedge clk); t0 = t0 + 1; end
        if (fx2.xn[0] != 0 || fx2.xn[1] != 0) fail("ZLP: a host transfer still open at the end");
        $display("  ZLPs EP2 %0d EP6 %0d (taken %0d, %0d ended no transfer), %0d host transfers of up to %0d packets",
                 fx2.zlps[0], fx2.zlps[1], fx2.zlp_taken, fx2.zlp_empty, fx2.xfers, XFER);
        if (fx2.zlps[0] + fx2.zlps[1] == 0) fail("no ZLP in the whole run");
        $display("  totals: %0d packets sent (%0d lost in the model FIFO, %0d cut), %0d empty, %0d stream-1 records, %0d quadlets, %0d IR Retries, %0d pkt_in drops, dead %0d",
                 sent, lost, cuts, empties, recs1, ir_q, ir_rty, drops, fw.ir_dead_n);
        if (fw.ir_dead_n != 0) fail("IR context went dead");
        if (chk.errors != 0) fail("pci_check errors");
        if (fw.n_par_addr != 0 || fw.n_par_data != 0) fail("parity errors");
        if (fx2.errors != 0) fail("fx2 model errors");
        $fclose(pf); $fclose(sf);
        if (fails == 0) $display("TB PASS"); else $display("TB FAIL (%0d)", fails);
        $finish;
    end
endmodule
