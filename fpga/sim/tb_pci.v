// tb_pci: pci_core (tunnel master, arbiter, target) against fw3226_model with pci_check watching
// every edge (docs/reference/fpga-dv.md#bus-safety).
//   SCRAMBLE = 1: the AD pads are wired to the model in a scrambled order (anchors AD0/1/15/22/23/24
//   kept), as on a board before the bit order is known: the IDSEL scan finds the one pad that answers,
//   the returned IDs are unscrambled, then configuration reads/writes through the host-side
//   (un)scrambling only. This is the discovery procedure of section 7.
//   SCRAMBLE = 0: true order (the fixed .qsf): configuration, OHCI register access, retry, master
//   abort, local RAM, the target (DMA reads from RAM and the synthesized region, DMA writes as event
//   records, region 3 unclaimed), arbitration under concurrent DMA, back-pressure, watchdog fault,
//   readback fault.
`timescale 1ns/1ps
module tb_pci;
    parameter integer SCRAMBLE = 0;
    parameter integer DEVSEL_CLK = 2;
    parameter integer TW = 1;
    localparam integer IDSEL_BIT = 17;
    localparam [31:0] TB = 32'h0100_0000;       // target base (pci_core default)
    localparam [31:0] BAR = 32'h8000_0000;

    reg clk = 0; always #16.667 clk = ~clk;
    reg rst = 1, prst_n = 0;

    // ------------------------------------------------------------ pad order
    reg [4:0] P [0:31];
    integer i, j;
    initial begin
        if (SCRAMBLE) begin
            P[0]=0; P[1]=1; P[2]=4; P[3]=12; P[4]=6; P[5]=14; P[6]=11; P[7]=16; P[8]=31; P[9]=28;
            P[10]=21; P[11]=30; P[12]=8; P[13]=5; P[14]=20; P[15]=15; P[16]=18; P[17]=27; P[18]=7;
            P[19]=3; P[20]=9; P[21]=17; P[22]=22; P[23]=23; P[24]=24; P[25]=2; P[26]=19; P[27]=26;
            P[28]=13; P[29]=29; P[30]=10; P[31]=25;
        end else for (i = 0; i < 32; i = i + 1) P[i] = i;
    end
    function [31:0] to_pad(input [31:0] t);    // host side: true-order value -> pad order
        integer q; begin for (q = 0; q < 32; q = q + 1) to_pad[q] = t[P[q]]; end
    endfunction
    function [31:0] from_pad(input [31:0] p);
        integer q; begin from_pad = 0; for (q = 0; q < 32; q = q + 1) from_pad[P[q]] = p[q]; end
    endfunction

    // ------------------------------------------------------------ bus
    wire [31:0] ad;
    wire [3:0]  cbe_n;
    wire frame_n, irdy_n, trdy_n, devsel_n, stop_n, par;
    pullup (frame_n); pullup (irdy_n); pullup (trdy_n); pullup (devsel_n); pullup (stop_n);
    wire gnt_n;
    reg  inj = 0, inj_par = 0;                   // readback-fault tests: overpower IRDY# / PAR
    assign (supply0, supply1) irdy_n = inj ? 1'b1 : 1'bz;

    wire [31:0] f_ad_o, f_ad_i; wire f_ad_oe;
    wire [3:0] f_cbe_o; wire f_cbe_oe;
    wire f_frame_o, f_frame_oe, f_irdy_o, f_irdy_oe, f_trdy_o, f_trdy_oe;
    wire f_devsel_o, f_devsel_oe, f_stop_o, f_stop_oe, f_par_o, f_par_oe;
    assign par = f_par_oe ? f_par_o : 1'bz;
    assign (supply0, supply1) par = inj_par ? ~f_par_o : 1'bz;
    // pad j of the FPGA <-> true AD bit P[j]
    wire [31:0] perm_drive;
    genvar gj;
    generate for (gj = 0; gj < 32; gj = gj + 1) begin : pad
        // the bus bit this pad reaches is P[gj]; built from a constant table for the generate
        localparam integer T = (SCRAMBLE == 0) ? gj :
            (gj==0)?0:(gj==1)?1:(gj==2)?4:(gj==3)?12:(gj==4)?6:(gj==5)?14:(gj==6)?11:(gj==7)?16:
            (gj==8)?31:(gj==9)?28:(gj==10)?21:(gj==11)?30:(gj==12)?8:(gj==13)?5:(gj==14)?20:(gj==15)?15:
            (gj==16)?18:(gj==17)?27:(gj==18)?7:(gj==19)?3:(gj==20)?9:(gj==21)?17:(gj==22)?22:(gj==23)?23:
            (gj==24)?24:(gj==25)?2:(gj==26)?19:(gj==27)?26:(gj==28)?13:(gj==29)?29:(gj==30)?10:25;
        assign ad[T] = f_ad_oe ? f_ad_o[gj] : 1'bz;
        assign f_ad_i[gj] = ad[T];
    end endgenerate
    assign cbe_n    = f_cbe_oe    ? f_cbe_o    : 4'bz;
    assign frame_n  = f_frame_oe  ? f_frame_o  : 1'bz;
    assign irdy_n   = f_irdy_oe   ? f_irdy_o   : 1'bz;
    assign trdy_n   = f_trdy_oe   ? f_trdy_o   : 1'bz;
    assign devsel_n = f_devsel_oe ? f_devsel_o : 1'bz;
    assign stop_n   = f_stop_oe   ? f_stop_o   : 1'bz;

    // ------------------------------------------------------------ DUT
    reg c_start = 0, c_valid = 0; reg [7:0] c_data = 0; wire c_ready;
    wire p_start, p_en, p_commit, p_abort; wire [12:0] p_len; wire [7:0] p_data; reg p_ok_en = 1;
    wire [15:2] syn_addr; reg [31:0] syn_data;
    wire [31:0] stat_word; wire fault; wire [7:0] ctl;
    always @(posedge clk) syn_data <= 32'h5a000000 | {syn_addr, 2'b00};

    pci_core #(.TGT_BASE(TB), .WD_CLKS(100)) dut (
        .clk(clk), .rst(rst), .off(1'b0), .par_flip(2'b00), .dbg(),
        .c_start(c_start), .c_valid(c_valid), .c_data(c_data), .c_ready(c_ready),
        .p_start(p_start), .p_len(p_len), .p_ok(p_ok_en), .p_en(p_en), .p_data(p_data),
        .p_commit(p_commit), .p_abort(p_abort),
        .syn_addr(syn_addr), .syn_data(syn_data), .stat_word(stat_word), .fault(fault), .ctl(ctl),
        .ad_i(f_ad_i), .ad_o(f_ad_o), .ad_oe(f_ad_oe), .cbe_i(cbe_n), .cbe_o(f_cbe_o), .cbe_oe(f_cbe_oe),
        .frame_i(frame_n), .frame_o(f_frame_o), .frame_oe(f_frame_oe),
        .irdy_i(irdy_n), .irdy_o(f_irdy_o), .irdy_oe(f_irdy_oe),
        .trdy_i(trdy_n), .trdy_o(f_trdy_o), .trdy_oe(f_trdy_oe),
        .devsel_i(devsel_n), .devsel_o(f_devsel_o), .devsel_oe(f_devsel_oe),
        .stop_i(stop_n), .stop_o(f_stop_o), .stop_oe(f_stop_oe),
        .par_i(par), .par_o(f_par_o), .par_oe(f_par_oe), .gnt_o(gnt_n));

    wire m_ad, m_cbe, m_frame, m_irdy, m_trdy, m_devsel, m_stop, m_par;
    fw3226_model #(.DEVSEL_CLK(DEVSEL_CLK), .TW(TW)) fw (
        .clk(clk), .prst_n(prst_n), .ad(ad), .cbe_n(cbe_n), .frame_n(frame_n), .irdy_n(irdy_n),
        .trdy_n(trdy_n), .devsel_n(devsel_n), .stop_n(stop_n), .par(par), .gnt_n(gnt_n), .idsel(ad[IDSEL_BIT]),
        .oe_ad(m_ad), .oe_cbe(m_cbe), .oe_frame(m_frame), .oe_irdy(m_irdy), .oe_trdy(m_trdy),
        .oe_devsel(m_devsel), .oe_stop(m_stop), .oe_par(m_par));

    reg mask = 0;
    pci_check chk (.clk(clk), .mask(mask), .ad(ad), .cbe_n(cbe_n), .frame_n(frame_n), .irdy_n(irdy_n),
        .trdy_n(trdy_n), .devsel_n(devsel_n), .stop_n(stop_n), .gnt_n(gnt_n), .par(par),
        .oe_a({f_par_oe, f_stop_oe, f_devsel_oe, f_trdy_oe, f_irdy_oe, f_frame_oe, f_cbe_oe, f_ad_oe}),
        .oe_b({m_par, m_stop, m_devsel, m_trdy, m_irdy, m_frame, m_cbe, m_ad}));

    // ------------------------------------------------------------ command feeder
    reg [7:0] cq [0:65535]; integer cqn = 0, cqi = 0;
    always @(posedge clk) begin
        if (c_valid && c_ready) begin c_valid <= 0; cqi = cqi + 1; end
        else if (!c_valid && cqi < cqn) begin c_valid <= 1; c_data <= cq[cqi]; end
    end
    task put(input [7:0] b); begin cq[cqn] = b; cqn = cqn + 1; end endtask
    reg [7:0] tagc = 0;
    task entry(input [7:0] op, input [3:0] cmd, input [3:0] be, input [7:0] flags,
               input [31:0] addr, input [31:0] data);
        begin
            tagc = tagc + 1;
            put(op); put({be, cmd}); put(tagc); put(flags);
            put(addr[7:0]); put(addr[15:8]); put(addr[23:16]); put(addr[31:24]);
            put(data[7:0]); put(data[15:8]); put(data[23:16]); put(data[31:24]);
        end
    endtask

    // ------------------------------------------------------------ record sink
    reg [7:0] rb [0:15]; integer rn = 0, rstart = 0;
    integer n_rep = 0, n_ev = 0, fails = 0;
    reg [7:0]  rep_status [0:255]; reg [7:0] rep_retries [0:255]; reg [7:0] rep_lat [0:255];
    reg [31:0] rep_data [0:255]; reg rep_seen [0:255];
    reg [31:0] ev_addr [0:4095]; reg [31:0] ev_data [0:4095]; reg [3:0] ev_be [0:4095];
    reg [31:0] ev_next;
    integer k;
    initial for (k = 0; k < 256; k = k + 1) rep_seen[k] = 0;
    always @(posedge clk) begin
        if (p_start) begin rn = 0; rstart = 1; end
        if (p_en) begin rb[rn] = p_data; rn = rn + 1; end
        if (p_commit) begin
            if (rb[0] == 8'h10 && rb[1] == 8'd8 && rn == 10) begin
                rep_status[rb[2]] = rb[3]; rep_retries[rb[2]] = rb[4]; rep_lat[rb[2]] = rb[5];
                rep_data[rb[2]] = {rb[9], rb[8], rb[7], rb[6]}; rep_seen[rb[2]] = 1; n_rep = n_rep + 1;
            end else if (rb[0] == 8'h20 && rb[1] == 8'd9 && rn == 11) begin
                ev_addr[n_ev] = {rb[5], rb[4], rb[3], rb[2]}; ev_be[n_ev] = rb[6][3:0];
                ev_data[n_ev] = {rb[10], rb[9], rb[8], rb[7]};
                ev_next = ev_addr[n_ev] + 4; n_ev = n_ev + 1;
            end else if (rb[0] == 8'h30 && rb[1] == 8'd4 && rn == 6) begin
                ev_addr[n_ev] = ev_next; ev_be[n_ev] = 4'hf; ev_data[n_ev] = {rb[5], rb[4], rb[3], rb[2]};
                ev_next = ev_next + 4; n_ev = n_ev + 1;
            end else begin
                $display("ERROR tb: bad record %02x %02x (%0d bytes)", rb[0], rb[1], rn); fails = fails + 1;
            end
        end
    end

    task fail(input [8*80-1:0] msg); begin $display("ERROR tb: %0s", msg); fails = fails + 1; end endtask

    // run one entry and wait for its reply
    reg [7:0] st; reg [31:0] rd; reg [7:0] rt, rl;
    task run(input [7:0] op, input [3:0] cmd, input [3:0] be, input [7:0] flags,
             input [31:0] addr, input [31:0] data);
        integer w; reg [7:0] t;
        begin
            entry(op, cmd, be, flags, addr, data); t = tagc;
            w = 0;
            while (!rep_seen[t] && w < 200000) begin @(posedge clk); w = w + 1; end
            if (!rep_seen[t]) begin fail("no reply"); st = 8'hff; end
            else begin st = rep_status[t]; rd = rep_data[t]; rt = rep_retries[t]; rl = rep_lat[t]; end
            rep_seen[t] = 0;
        end
    endtask
    // host-side helpers (true order in, pad order on the wire)
    task cfg_rd(input [7:0] reg_); run(1, 4'b1010, 4'hf, 8'h40, to_pad((1 << IDSEL_BIT) | reg_), 0); endtask
    task cfg_wr(input [7:0] reg_, input [31:0] v, input [3:0] be);
        run(1, 4'b1011, be, 8'h40, to_pad((1 << IDSEL_BIT) | reg_), to_pad(v)); endtask
    task mem_rd(input [31:0] a); run(1, 4'b0110, 4'hf, 0, to_pad(a), 0); endtask
    task mem_wr(input [31:0] a, input [31:0] v, input [3:0] be); run(1, 4'b0111, be, 0, to_pad(a), to_pad(v)); endtask
    task ctlw(input [31:0] v); run(3, 0, 0, 0, 0, v); endtask

    task dma(input wr, input [31:0] a, input integer n, input [3:0] be0);
        begin
            fw.dma_wr = wr; fw.dma_addr = a; fw.dma_n = n; fw.dma_i = 0; fw.dma_err = 0;
            fw.dma_done = 0; fw.dma_be0 = be0; fw.dma_go = 1;
        end
    endtask
    task dma_wait;
        integer w;
        begin
            w = 0; while (!fw.dma_done && w < 400000) begin @(posedge clk); w = w + 1; end
            if (!fw.dma_done) fail("DMA job did not finish");
        end
    endtask

    integer hits, hitpad, e0, n_before;
    reg [31:0] v, exp;
    initial begin
        repeat (10) @(posedge clk);
        rst <= 0;
        repeat (40) @(posedge clk);
        prst_n <= 1;                                 // alt 1: PRST# released
        // nothing driven before the PCI layer is enabled
        for (i = 0; i < 100; i = i + 1) begin
            @(posedge clk);
            if (f_ad_oe || f_cbe_oe || f_frame_oe || f_irdy_oe || f_trdy_oe || f_devsel_oe || f_stop_oe || f_par_oe || gnt_n !== 1'b1)
                fail("a pin driven before enable");
        end
        mem_rd(BAR);
        if (st != 5) fail("PCI op not refused while disabled");
        ctlw(32'h1);                                 // PCI layer on, GNT# not parked, target off

        if (SCRAMBLE) begin
            // ---------------- IDSEL scan: one-hot address in pad order, register 0
            hits = 0; hitpad = -1;
            for (j = 0; j < 32; j = j + 1) begin
                run(1, 4'b1010, 4'hf, 8'h40, 32'd1 << j, 0);
                if (st == 0) begin
                    hits = hits + 1; hitpad = j; v = rd;
                    $display("  IDSEL scan: pad %0d answers, DEVSEL# edge %0d, data (pad order) %08x", j, rl[2:0], rd);
                end else if (st != 1) fail("scan: status other than ok / master abort");
            end
            if (hits != 1 || P[hitpad] != IDSEL_BIT) fail("IDSEL scan did not find exactly the IDSEL pad");
            if (from_pad(v) != {16'h5811, 16'h11c1}) fail("unscrambled IDs wrong");
            else $display("  unscrambled IDs %08x", from_pad(v));
            cfg_rd(8'h08);
            if (st != 0 || from_pad(rd) != 32'h0c001061) fail("class code (unscrambled)");
            cfg_wr(8'h10, 32'hffffffff, 4'hf); cfg_rd(8'h10);
            if (from_pad(rd) != 32'hfffff800) fail("BAR0 sizing through scrambled pads");
            else $display("  BAR0 sizing mask %08x", from_pad(rd));
        end else begin
            // ---------------- configuration
            cfg_rd(8'h00);
            if (st != 0 || rd != 32'h581111c1) fail("config IDs");
            $display("  config IDs %08x, DEVSEL# edge %0d, TRDY# edge %0d", rd, rl[2:0], rl[7:3]);
            if (rl[2:0] != DEVSEL_CLK) fail("DEVSEL# timing as reported");
            cfg_rd(8'h08); if (rd != 32'h0c001061) fail("class code");
            cfg_wr(8'h10, 32'hffffffff, 4'hf); cfg_rd(8'h10); if (rd != 32'hfffff800) fail("BAR0 sizing");
            cfg_wr(8'h10, BAR, 4'hf);
            cfg_wr(8'h0c, 32'h00002000, 4'h2);
            cfg_wr(8'h04, 32'h00000006, 4'h3);
            cfg_rd(8'h04); if (rd[15:0] != 16'h0006) fail("command register");
            // a config read to a pad that is not IDSEL: master abort
            run(1, 4'b1010, 4'hf, 8'h40, 32'h0040_0000, 0);
            if (st != 1 || rd != 32'hffffffff) fail("master abort on config");
            // ---------------- OHCI registers
            mem_rd(BAR); if (st != 0 || rd != 32'h01010010) fail("OHCI Version");
            mem_rd(BAR + 32'h1c); if (rd != 32'h31333934) fail("BusID");
            mem_wr(BAR + 32'h18, 32'h04040404, 4'hf);
            mem_wr(BAR + 32'h18, 32'haabbccdd, 4'h2);
            mem_rd(BAR + 32'h18); if (rd != 32'h0404cc04) fail("byte enables on write");
            // retry handling
            fw.retry_next = 3; mem_rd(BAR);
            if (st != 0 || rt != 3 || rd != 32'h01010010) fail("auto-retry");
            else $display("  auto-retry: ok after %0d retries", rt);
            fw.retry_next = 1; run(1, 4'b0110, 4'hf, 8'h01, BAR, 0);
            if (st != 3) fail("no-auto-retry flag"); fw.retry_next = 0;
            // master abort on memory
            mem_rd(32'h9000_0000); if (st != 1 || rd != 32'hffffffff) fail("master abort on memory");
            // ---------------- local RAM
            for (i = 0; i < 16; i = i + 1) begin
                run(4, 0, 0, 0, 4 * i, 32'hc0de0000 + i); if (st != 0) fail("local RAM write");
            end
            run(5, 0, 0, 0, 4 * 5, 0); if (st != 0 || rd != 32'hc0de0005) fail("local RAM read");
            // ---------------- target
            ctlw(32'h7);                             // enable, park GNT# on the FW3226, target on
            dma(0, TB + 32'h10000, 8, 4'hf); dma_wait;
            for (i = 0; i < 8; i = i + 1) if (fw.dma_data[i] !== 32'hc0de0000 + i) fail("DMA read from RAM");
            $display("  DMA read 8 quadlets from RAM: %0d transactions (disconnect each)", fw.dma_restarts + 1);
            dma(0, TB + 32'h00100, 4, 4'hf); dma_wait;
            for (i = 0; i < 4; i = i + 1) if (fw.dma_data[i] !== (32'h5a000100 + 4 * i)) fail("DMA read from synthesized region");
            dma(0, TB + 32'h20000, 2, 4'hf); dma_wait;
            if (fw.dma_data[0] !== 0 || fw.dma_data[1] !== 0) fail("write-through region reads 0");
            // writes
            e0 = n_ev;
            for (i = 0; i < 6; i = i + 1) fw.dma_data[i] = 32'h11110000 + i;
            dma(1, TB + 32'h20040, 6, 4'h3); dma_wait;
            repeat (100) @(posedge clk);
            if (n_ev - e0 != 6) fail("DMA write events count");
            for (i = 0; i < 6; i = i + 1)
                if (ev_addr[e0+i] != TB + 32'h20040 + 4 * i || ev_data[e0+i] != 32'h11110000 + i ||
                    ev_be[e0+i] != ((i == 0) ? 4'h3 : 4'hf)) fail("DMA write event content");
            e0 = n_ev;
            for (i = 0; i < 4; i = i + 1) fw.dma_data[i] = 32'h22220000 + i;
            dma(1, TB + 32'h10020, 4, 4'hf); dma_wait;
            repeat (100) @(posedge clk);
            if (n_ev - e0 != 4) fail("RAM write events");
            run(5, 0, 0, 0, 32'h28, 0); if (rd != 32'h22220002) fail("RAM written by DMA");
            dma(0, TB + 32'h30000, 1, 4'hf); dma_wait;
            if (!fw.dma_err) fail("region 3 must not be claimed");
            // ---------------- tunnel and DMA at the same time
            e0 = n_ev;
            for (i = 0; i < 40; i = i + 1) fw.dma_data[i] = 32'h33330000 + i;
            dma(1, TB + 32'h20100, 40, 4'hf);
            for (i = 0; i < 10; i = i + 1) begin
                mem_rd(BAR); if (st != 0 || rd != 32'h01010010) fail("tunnel read during DMA");
            end
            dma_wait; repeat (200) @(posedge clk);
            if (n_ev - e0 != 40) fail("events during concurrent tunnel traffic");
            for (i = 0; i < 40; i = i + 1) if (ev_data[e0+i] != 32'h33330000 + i || ev_addr[e0+i] != TB + 32'h20100 + 4*i)
                fail("event order/content under concurrency");
            $display("  concurrent: 40 DMA quadlets and 10 tunnel reads, %0d DMA transactions", fw.dma_restarts + 1);
            // ---------------- back-pressure: record FIFO full, the target retries, nothing lost
            e0 = n_ev; n_before = dut.g_tgt.u_t.n_retries;
            p_ok_en = 0;
            for (i = 0; i < 10; i = i + 1) fw.dma_data[i] = 32'h44440000 + i;
            dma(1, TB + 32'h20200, 10, 4'hf);
            repeat (3000) @(posedge clk);
            p_ok_en = 1;
            dma_wait; repeat (200) @(posedge clk);
            if (n_ev - e0 != 10) fail("events lost under back-pressure");
            if (dut.g_tgt.u_t.n_retries == n_before) fail("no target retry under back-pressure");
            $display("  back-pressure: %0d target retries, 10/10 events", dut.g_tgt.u_t.n_retries - n_before);
            // ---------------- watchdog: a target that claims and never answers
            fw.hang = 1; mem_rd(BAR);
            if (st != 4) fail("watchdog status");
            repeat (5) @(posedge clk);
            if (!fault) fail("fault not set by the watchdog");
            if (f_ad_oe || f_cbe_oe || f_frame_oe || f_irdy_oe || f_trdy_oe || f_devsel_oe || f_stop_oe || f_par_oe || gnt_n !== 1'b1)
                fail("pins driven while faulted");
            fw.hang = 0;
            mem_rd(BAR); if (st != 5) fail("PCI op not refused while faulted");
            run(6, 0, 0, 0, 0, 0); if (rd[3:0] != 4'd1 || !rd[4]) fail("status word fault code");
            ctlw(32'hf);                             // clear the fault, stay enabled
            mem_rd(BAR); if (st != 0 || rd != 32'h01010010) fail("recovery after the fault");
            // ---------------- readback fault: something else drives IRDY# while we do
            ctlw(32'h1);
            fork
                mem_rd(BAR);
                begin
                    while (!(f_irdy_oe && f_irdy_o == 1'b0)) @(posedge clk);
                    mask = 1; #1 inj = 1; @(posedge clk); @(posedge clk); #1 inj = 0;
                    repeat (10) @(posedge clk); mask = 0;
                end
            join
            if (!fault || dut.fault_code != 4'd4) fail("readback fault (IRDY#)");
            else $display("  readback fault detected, code %0d", dut.fault_code);
            ctlw(32'h9); mem_rd(BAR); if (st != 0) fail("recovery after the readback fault");
            // ---------------- PAR readback: something else drives PAR during a write data phase
            fork
                mem_wr(BAR + 32'h18, 32'h12345678, 4'hf);
                begin
                    while (!(f_par_oe && f_irdy_oe && f_irdy_o == 1'b0 && dut.u_m.nd != 0)) @(posedge clk);
                    mask = 1; fw.par_quiet = 1; #1 inj_par = 1; @(posedge clk); #1 inj_par = 0;
                    repeat (10) @(posedge clk); mask = 0; fw.par_quiet = 0;
                end
            join
            if (!fault || dut.fault_code != 4'd7) fail("readback fault (PAR)");
            else $display("  PAR readback fault detected, code %0d", dut.fault_code);
            ctlw(32'h9); mem_rd(BAR); if (st != 0) fail("recovery after the PAR readback fault");
            if (fw.n_par_addr != 0) fail("address parity errors seen by the model");
            $display("  parity: %0d address / %0d write-data errors seen by the model",
                     fw.n_par_addr, fw.n_par_data);
        end

        repeat (50) @(posedge clk);
        $display("replies %0d, events %0d, checker errors %0d, tb failures %0d", n_rep, n_ev, chk.errors, fails);
        if (chk.errors == 0 && fails == 0) $display("TB PASS"); else $display("TB FAIL");
        $finish;
    end

    initial begin #300_000_000; $display("ERROR tb: timeout"); $finish; end
endmodule
