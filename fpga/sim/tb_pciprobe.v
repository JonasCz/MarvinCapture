// tb_pciprobe: the whole pciprobe image (fpga/pciprobe) against fw3226_model, with pci_check watching
// every edge and the host's side done over I2C only (entry registers, go, reply registers), as
// MarvinFpgaTool does it. The AD pads reach the model in a scrambled order (anchors kept), as on the
// board before the bit order is known (docs/handoff/phase1-pci.md section 7).
// Covered (revision 2: PAR driven on 129 and checked by the model and pci_check): identity registers; FX2 pads constant 0; no PCI pad driven before the layer is enabled
// (and GNT# only while enabled); refusal while disabled; park/target bits masked; IDSEL scan,
// unscrambled IDs, class code, BAR0 sizing through the scrambled pads; the trace (every-clock and
// change-only modes, trigger on the tunnel cycle, read back over I2C); switch-off by FX2 PA3, by the
// host keep-alive, by the host "off" register and by a GNT# readback mismatch (pins released within
// a few clocks, fault code 6, reason bits); watchdog fault; recovery after each.
`timescale 1ns/1ps
module tb_pciprobe;
    localparam T = 500;                          // quarter of a 500 kHz I2C bit
    localparam integer IDSEL_BIT = 17;
    reg clk = 0; always #16.667 clk = ~clk;
    reg prst_n = 0, pa3 = 1;

    // ------------------------------------------------------------ pad order (as tb_pci SCRAMBLE = 1)
    reg [4:0] P [0:31];
    integer i, j, fails = 0;
    initial begin
        P[0]=0; P[1]=1; P[2]=4; P[3]=12; P[4]=6; P[5]=14; P[6]=11; P[7]=16; P[8]=31; P[9]=28;
        P[10]=21; P[11]=30; P[12]=8; P[13]=5; P[14]=20; P[15]=15; P[16]=18; P[17]=27; P[18]=7;
        P[19]=3; P[20]=9; P[21]=17; P[22]=22; P[23]=23; P[24]=24; P[25]=2; P[26]=19; P[27]=26;
        P[28]=13; P[29]=29; P[30]=10; P[31]=25;
    end
    function [31:0] to_pad(input [31:0] t);
        integer q; begin for (q = 0; q < 32; q = q + 1) to_pad[q] = t[P[q]]; end
    endfunction
    function [31:0] from_pad(input [31:0] p);
        integer q; begin from_pad = 0; for (q = 0; q < 32; q = q + 1) from_pad[P[q]] = p[q]; end
    endfunction

    // ------------------------------------------------------------ bus
    wire [31:0] ad, pad_ad;
    wire [3:0]  cbe_n;
    wire frame_n, irdy_n, trdy_n, devsel_n, stop_n, gnt_n, par;
    pullup (frame_n); pullup (irdy_n); pullup (trdy_n); pullup (devsel_n); pullup (stop_n); pullup (gnt_n);
    pullup (par);                                // undriven PAR floats on the board; 1 here, not X
    pullup (cbe_n[0]); pullup (cbe_n[1]); pullup (cbe_n[2]); pullup (cbe_n[3]);
    reg  inj_gnt = 0;
    assign (supply0, supply1) gnt_n = inj_gnt ? 1'b0 : 1'bz;
    genvar gj;
    generate for (gj = 0; gj < 32; gj = gj + 1) begin : pad
        localparam integer TB_T =
            (gj==0)?0:(gj==1)?1:(gj==2)?4:(gj==3)?12:(gj==4)?6:(gj==5)?14:(gj==6)?11:(gj==7)?16:
            (gj==8)?31:(gj==9)?28:(gj==10)?21:(gj==11)?30:(gj==12)?8:(gj==13)?5:(gj==14)?20:(gj==15)?15:
            (gj==16)?18:(gj==17)?27:(gj==18)?7:(gj==19)?3:(gj==20)?9:(gj==21)?17:(gj==22)?22:(gj==23)?23:
            (gj==24)?24:(gj==25)?2:(gj==26)?19:(gj==27)?26:(gj==28)?13:(gj==29)?29:(gj==30)?10:25;
        tran (pad_ad[gj], ad[TB_T]);
        pullup (ad[gj]);                         // undriven pads read 1 on the board (phase 0)
    end endgenerate

    // ------------------------------------------------------------ DUT
    reg  m_scl = 1, m_sda = 1;
    wire sda;
    assign sda = m_sda ? 1'bz : 1'b0;
    pullup (sda);
    wire sda_bus = sda;
    wire slrd, slwr, pktend, sloe; wire [1:0] fifoadr;
    reg  inta_n = 1, p126 = 1;
    pciprobe #(.LEASE_BITS(16), .WD_CLKS(100)) dut (
        .ifclk(clk), .slrd(slrd), .slwr(slwr), .pktend(pktend), .fifoadr(fifoadr), .sloe(sloe),
        .fx2_pa3(pa3), .i2c_scl(m_scl), .i2c_sda(sda),
        .pci_ad(pad_ad), .pci_cbe_n(cbe_n), .pci_frame_n(frame_n), .pci_irdy_n(irdy_n),
        .pci_trdy_n(trdy_n), .pci_devsel_n(devsel_n), .pci_stop_n(stop_n), .pci_gnt_n(gnt_n), .pci_par(par),
        .pci_inta_n(inta_n), .pci_p126(p126));

    wire m_ad, m_cbe, m_frame, m_irdy, m_trdy, m_devsel, m_stop, m_par;
    fw3226_model #(.DEVSEL_CLK(2), .TW(1)) fw (
        .clk(clk), .prst_n(prst_n), .ad(ad), .cbe_n(cbe_n), .frame_n(frame_n), .irdy_n(irdy_n),
        .trdy_n(trdy_n), .devsel_n(devsel_n), .stop_n(stop_n), .par(par), .gnt_n(gnt_n), .idsel(ad[IDSEL_BIT]),
        .oe_ad(m_ad), .oe_cbe(m_cbe), .oe_frame(m_frame), .oe_irdy(m_irdy), .oe_trdy(m_trdy),
        .oe_devsel(m_devsel), .oe_stop(m_stop), .oe_par(m_par));

    reg mask = 1;                                // checks start once the bus has a defined state
    pci_check chk (.clk(clk), .mask(mask), .ad(ad), .cbe_n(cbe_n), .frame_n(frame_n), .irdy_n(irdy_n),
        .trdy_n(trdy_n), .devsel_n(devsel_n), .stop_n(stop_n), .gnt_n(gnt_n), .par(par),
        .oe_a({dut.par_oe, 3'b000, dut.irdy_oe, dut.frame_oe, dut.cbe_oe, dut.ad_oe}),
        .oe_b({m_par, m_stop, m_devsel, m_trdy, m_irdy, m_frame, m_cbe, m_ad}));

    reg [7:0] wbuf [0:63]; reg [7:0] rbuf [0:63];
    `include "i2c_master.vh"

    task fail(input [8*80-1:0] msg); begin $display("ERROR tb: %0s", msg); fails = fails + 1; end endtask

    // FX2 pads: constant 0 after the power-on reset
    always @(posedge clk) if (!dut.rst && {slrd, slwr, pktend, sloe, fifoadr} !== 6'd0) fail("an FX2 pad is not 0");
    // driven PCI pads only while the layer is enabled (control b0, as sampled by the core)
    integer drv_bad = 0;
    always @(posedge clk) if (!dut.rst && !dut.ctl[0] && !dut.ctl0_d && !dut.off &&
        (dut.ad_oe || dut.cbe_oe || dut.frame_oe || dut.irdy_oe || dut.gnt_oe || dut.par_oe)) drv_bad = drv_bad + 1;

    // ------------------------------------------------------------ host side (I2C)
    reg [7:0] done_exp = 0;
    reg [7:0] tagc = 0;
    reg [7:0] st, rt, rl; reg [31:0] rd;
    task wr1(input [7:0] r, input [7:0] v); begin wbuf[0] = v; i2c_write(r, 1); end endtask
    task rd1(input [7:0] r, output [7:0] v); begin i2c_read(r, 1); v = rbuf[0]; end endtask
    task run(input [7:0] op, input [3:0] cmd, input [3:0] be, input [7:0] flags,
             input [31:0] addr, input [31:0] data);
        integer w;
        begin
            tagc = tagc + 1;
            wbuf[0] = op; wbuf[1] = {be, cmd}; wbuf[2] = tagc; wbuf[3] = flags;
            wbuf[4] = addr[7:0]; wbuf[5] = addr[15:8]; wbuf[6] = addr[23:16]; wbuf[7] = addr[31:24];
            wbuf[8] = data[7:0]; wbuf[9] = data[15:8]; wbuf[10] = data[23:16]; wbuf[11] = data[31:24];
            wbuf[12] = 8'h01;                    // go
            i2c_write(8'h24, 13);
            done_exp = done_exp + 1;
            w = 0;
            i2c_read(8'h31, 10);
            while (rbuf[0] != done_exp && w < 50) begin i2c_read(8'h31, 10); w = w + 1; end
            if (rbuf[0] != done_exp) begin fail("no reply"); st = 8'hff; end
            else begin
                if (rbuf[2] != tagc) fail("reply tag");
                if (rbuf[1][1]) fail("go ignored");
                st = rbuf[3]; rt = rbuf[4]; rl = rbuf[5]; rd = {rbuf[9], rbuf[8], rbuf[7], rbuf[6]};
            end
        end
    endtask
    task cfg_rd(input [7:0] reg_); run(1, 4'b1010, 4'hf, 8'h40, to_pad((1 << IDSEL_BIT) | reg_), 0); endtask
    task cfg_wr(input [7:0] reg_, input [31:0] v, input [3:0] be);
        run(1, 4'b1011, be, 8'h40, to_pad((1 << IDSEL_BIT) | reg_), to_pad(v)); endtask
    task ctlw(input [31:0] v); run(3, 0, 0, 0, 0, v); endtask
    task status(output [31:0] w); begin i2c_read(8'h3c, 4); w = {rbuf[3], rbuf[2], rbuf[1], rbuf[0]}; end endtask
    reg [31:0] sw; reg [7:0] b;
    task expect_off(input [3:0] why, input [8*40-1:0] name);
        begin
            status(sw);
            if (!sw[4] || sw[3:0] != 4'd6) begin $display("  status %08x", sw); fail({name, ": fault code 6 expected"}); end
            rd1(8'h3b, b); if (b[3:0] != why) begin $display("  off reasons %02x", b); fail({name, ": off reason"}); end
            rd1(8'h40, b); if (b[0]) fail({name, ": control b0 still set"});
            if (dut.gnt_oe || dut.ad_oe || dut.frame_oe || dut.irdy_oe) fail({name, ": a pad still driven"});
            ctlw(32'h8);                         // clear the fault, stay off
            status(sw); if (sw[4]) fail({name, ": fault not cleared"});
        end
    endtask

    // ------------------------------------------------------------ trace readout
    reg [71:0] smp [0:511];
    reg [9:0]  t_cnt; reg [8:0] t_end, t_trig;
    task trace_info;
        begin
            i2c_read(8'h48, 12);
            t_end = {rbuf[5][0], rbuf[4]}; t_cnt = {rbuf[7][1:0], rbuf[6]}; t_trig = {rbuf[11][0], rbuf[10]};
        end
    endtask
    task trace_read(input [8:0] from, input integer n);   // n samples (multiple of 6) into smp[from..]
        integer s, q; reg [8:0] base;
        begin
            for (s = 0; s < n; s = s + 6) begin
                base = from + s;
                wbuf[0] = base[7:0]; wbuf[1] = {7'd0, base[8]}; i2c_write(8'h50, 2);
                i2c_read(8'h58, 54);
                for (q = 0; q < 6; q = q + 1)
                    smp[(base + q) & 9'h1ff] = {rbuf[9*q+8], rbuf[9*q+7], rbuf[9*q+6], rbuf[9*q+5], rbuf[9*q+4],
                                                rbuf[9*q+3], rbuf[9*q+2], rbuf[9*q+1], rbuf[9*q]};
            end
        end
    endtask
    // check one tunnel read cycle in the samples from `a` (n samples): FRAME# driven high first,
    // then FRAME# low with C/BE# = command (address phase), then IRDY# low, DEVSEL#/TRDY# low, and the
    // pins released at the end
    task check_cycle(input [8:0] a, input integer n, input [3:0] cmd, input [8*40-1:0] name);
        integer s, ph; reg [71:0] x;
        begin
            ph = 0;
            for (s = 0; s < n; s = s + 1) begin
                x = smp[(a + s) & 9'h1ff];
                case (ph)
                0: if (x[46] && x[36]) ph = 1;                                    // FRAME# driven high
                1: if (!x[36]) begin ph = 2; if (x[35:32] != cmd || !x[44]) fail({name, ": address phase"}); end
                2: if (!x[37] && x[36]) ph = 3;                                   // IRDY# low, FRAME# high
                3: if (!x[39] && !x[38]) ph = 4;                                  // DEVSEL#, TRDY#
                4: if (x[37] && !x[47] && !x[46] && !x[44]) ph = 5;               // released
                default: ;
                endcase
            end
            if (ph != 5) begin $display("  %0s: cycle phase reached %0d", name, ph); fail({name, ": cycle not seen in the trace"}); end
        end
    endtask

    integer hits, hitpad, k, n0, w;
    reg [31:0] v;
    initial begin
        repeat (40) @(posedge clk);
        // ---------------- identity
        i2c_read(8'h00, 4);
        if (rbuf[0] != 8'h4d || rbuf[1] != 8'h0e || rbuf[2] != 8'h01 || rbuf[3] != 8'h03) fail("common identity");
        i2c_read(8'h20, 3);
        if (rbuf[0] != 8'h50 || rbuf[1] != 8'h43 || rbuf[2] != 8'h03) fail("image tag 'PC' / revision 3");
        i2c_read(8'h41, 1); if (!rbuf[0][6]) fail("register 41 b6 (drives PAR) not set");
        // alt 0 -> alt 1: PA3 low, then PRST# released
        pa3 = 0;
        repeat (40) @(posedge clk);
        prst_n = 1;
        repeat (20) @(posedge clk);
        mask = 0;
        // enabling while PA3 was high was impossible: check it with PA3 high briefly
        pa3 = 1; repeat (5) @(posedge clk);
        ctlw(32'h1); rd1(8'h40, b); if (b[0]) fail("enabled while PA3 high");
        pa3 = 0; repeat (5) @(posedge clk);
        // ---------------- refused while disabled
        run(1, 4'b1010, 4'hf, 8'h40, 32'd1 << 21, 0);
        if (st != 5) fail("PCI op not refused while disabled");
        i2c_read(8'h41, 1); if (rbuf[0][2]) fail("GNT# driven while disabled");
        if (gnt_n !== 1'b1) fail("GNT# not high (pull-up) while disabled");
        // ---------------- enable; park and target bits are masked off in this image
        ctlw(32'h7);
        rd1(8'h40, b); if (b != 8'h01) begin $display("  control %02x", b); fail("control: only b0 may stick"); end
        i2c_read(8'h41, 1); if (!rbuf[0][2]) fail("GNT# not driven while enabled");
        // ---------------- trace armed on the first tunnel cycle, every clock, 64 after the trigger
        wbuf[0] = 8'h01; i2c_write(8'h49, 1);
        wbuf[0] = 8'd64; wbuf[1] = 8'd0; i2c_write(8'h4a, 2);
        wr1(8'h48, 8'h01);
        // ---------------- IDSEL scan: one-hot in pad order (not on the AD0/AD1 anchors)
        hits = 0; hitpad = -1;
        for (j = 2; j < 32; j = j + 1) begin
            run(1, 4'b1010, 4'hf, 8'h40, 32'd1 << j, 0);
            if (st == 0) begin
                hits = hits + 1; hitpad = j; v = rd;
                $display("  IDSEL scan: pad %0d answers, DEVSEL# edge %0d, data (pad order) %08x", j, rl[2:0], rd);
            end else if (st != 1) begin $display("  pad %0d status %0d", j, st); fail("scan: status other than ok / master abort"); end
            if (j == 2) begin
                // the first cycle (a master abort) is in the trace
                trace_info;
                if (t_cnt != 10'd512 && t_cnt < 10'd65) fail("trace: too few samples");
                rd1(8'h48, b); if (b[2:0] != 3'b100) begin $display("  trace state %02x", b); fail("trace not done"); end
                trace_read(t_trig - 9'd6, 72);
                if (!smp[t_trig][46] || smp[(t_trig - 1) & 9'h1ff][46]) fail("trace: trigger sample is not the FRAME# enable edge");
            end
        end
        if (hits != 1 || P[hitpad] != IDSEL_BIT) fail("IDSEL scan did not find exactly the IDSEL pad");
        if (from_pad(v) != {16'h5811, 16'h11c1}) fail("unscrambled IDs wrong");
        else $display("  unscrambled IDs %08x", from_pad(v));
        // ---------------- trace of a config read (every clock), then in change-only mode
        wr1(8'h48, 8'h01);
        cfg_rd(8'h08);
        if (st != 0 || from_pad(rd) != 32'h0c001061) fail("class code (unscrambled)");
        trace_info; trace_read(t_trig - 9'd6, 72);
        check_cycle(t_trig - 9'd1, 72, 4'b1010, "trace every clock");
        wr1(8'h48, 8'h05);                       // arm, change-only mode
        cfg_rd(8'h08);
        repeat (2000) @(posedge clk);
        wr1(8'h48, 8'h06);                       // stop the post-trigger capture now
        trace_info;
        $display("  change-only trace of a config read: %0d samples", t_cnt);
        if (t_cnt > 10'd42 || t_cnt < 10'd6) fail("change-only trace: sample count");
        trace_read(t_end - t_cnt[8:0], 42);
        check_cycle(t_end - t_cnt[8:0], t_cnt, 4'b1010, "trace change-only");
        // ---------------- BAR0 sizing through the scrambled pads
        cfg_wr(8'h10, 32'hffffffff, 4'hf); cfg_rd(8'h10);
        if (from_pad(rd) != 32'hfffff800) fail("BAR0 sizing");
        else $display("  BAR0 sizing mask %08x", from_pad(rd));
        cfg_wr(8'h10, 32'h0, 4'hf);
        // ---------------- revision 3: register 54 inverts PAR for one entry (E8)
        fw.par_quiet = 1; mask = 1;
        wr1(8'h54, 8'h01); cfg_rd(8'h00);
        if (st != 2) fail("inverted address PAR: target abort expected");
        if (fw.n_par_addr != 1) fail("inverted address PAR not seen by the model");
        rd1(8'h54, b); if (b != 0) fail("register 54 not cleared after the entry");
        cfg_rd(8'h00); if (st != 0) fail("PAR right again after the inverted one");
        wr1(8'h54, 8'h02); cfg_wr(8'h3c, 32'h0, 4'h1);
        if (st != 0 || fw.n_par_data != 1) fail("inverted write-data PAR not seen by the model");
        status(sw); if (sw[4]) fail("a fault from the PAR inversion (readback must follow the inverted value)");
        $display("  PAR inversion: address -> target abort, write data -> %0d data parity error(s) at the model", fw.n_par_data);
        fw.n_par_addr = 0; fw.n_par_data = 0; fw.par_quiet = 0;
        repeat (20) @(posedge clk); mask = 0;
        // ---------------- off by FX2 PA3 (alt change) in the middle of a hung cycle
        fw.hang = 1;
        fork
            run(1, 4'b1010, 4'hf, 8'h40, to_pad(1 << IDSEL_BIT), 0);
            begin
                while (!dut.irdy_oe) @(posedge clk);
                repeat (10) @(posedge clk);
                mask = 1; pa3 = 1;
                w = 0;
                while ((dut.ad_oe || dut.cbe_oe || dut.frame_oe || dut.irdy_oe || dut.gnt_oe) && w < 20) begin
                    @(posedge clk); w = w + 1;
                end
                $display("  PA3 high: every PCI pad released %0d clocks later", w);
                if (w > 4) fail("PA3: pads not released within 4 clocks");
                repeat (20) @(posedge clk); pa3 = 0; fw.hang = 0;
                repeat (300) @(posedge clk); mask = 0;
            end
        join
        if (st != 4) fail("PA3: reply status 4 expected");
        expect_off(4'b0001, "PA3");
        ctlw(32'h1); cfg_rd(8'h00); if (st != 0) fail("PA3: recovery");
        // ---------------- off by the host keep-alive (no I2C access for 2^16 clocks)
        repeat (70000) @(posedge clk);
        expect_off(4'b0010, "keep-alive");
        ctlw(32'h1); cfg_rd(8'h00); if (st != 0) fail("keep-alive: recovery");
        // ---------------- off by the host (register 3b)
        wr1(8'h3b, 8'h00);
        repeat (5) @(posedge clk);
        expect_off(4'b0100, "host off");
        // ---------------- off by GNT# reading back low
        ctlw(32'h1);
        mask = 1; inj_gnt = 1; repeat (4) @(posedge clk); inj_gnt = 0; repeat (4) @(posedge clk); mask = 0;
        expect_off(4'b1000, "GNT# readback");
        // ---------------- watchdog fault (a target that never answers)
        ctlw(32'h1);
        fw.hang = 1; cfg_rd(8'h00); fw.hang = 0;
        if (st != 4) fail("watchdog status");
        status(sw); if (!sw[4] || sw[3:0] != 4'd1) fail("watchdog fault code");
        if (dut.ad_oe || dut.frame_oe || dut.irdy_oe || dut.cbe_oe) fail("pins driven while faulted");
        cfg_rd(8'h00); if (st != 5) fail("not refused while faulted");
        ctlw(32'h9); cfg_rd(8'h00); if (st != 0 || from_pad(rd) != 32'h581111c1) fail("recovery after the watchdog");
        ctlw(32'h0);
        if (drv_bad) begin $display("  %0d clocks", drv_bad); fail("a PCI pad driven while the layer was off"); end
        repeat (50) @(posedge clk);
        if (fw.n_par_addr != 0 || fw.n_par_data != 0) fail("parity errors seen by the model");
        $display("checker errors %0d, tb failures %0d, model parity errors %0d / %0d", chk.errors, fails,
                 fw.n_par_addr, fw.n_par_data);
        if (chk.errors == 0 && fails == 0) $display("TB PASS"); else $display("TB FAIL");
        $finish;
    end

    initial begin #400_000_000; $display("ERROR tb: timeout"); $finish; end
endmodule
