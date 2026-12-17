// pciprobe: PCI bring-up image (design id 0xE, "test"; image tag 'P','C' at registers 20/21) for the
// Pinnacle 500/700-USB (EP1C3T144C8). Plan: docs/handoff/phase1-pci.md section 9 steps 1-3; registers
// and the host side: fpga/pciprobe/README.md.
//
// The PCI tunnel master of fpga/common/pci_core.v (HAS_TARGET = 0, ALLOW_PARK = 0) and its arbiter,
// reachable over I2C only (entry registers, go, reply registers): no FX2 FIFO, no alt-setting
// dependency besides PRST# (released by the FX2 in alt 1 only). GNT# is never asserted (the FW3226
// can never master), the target does not exist (TRDY#/DEVSEL#/STOP# are inputs). Revision 3 adds
// register 54 (test only, 0 after reset): b0 inverts the address-phase PAR, b1 the write data's PAR, of
// the next tunnel entry (cleared when its reply is in): for the PERR#/SERR# experiment (E8). Revision 2 drives PAR
// (129) as the master: address phase and write data, one clock behind AD (pci_master.v); register 41 b6 = 1.
//
// SAFETY: driven pads, and nothing else:
//   - 127 SLRD, 128 SLWR, 130 PKTEND, 131 FIFOADR0, 132 FIFOADR1, 133 SLOE: constant 0 (inactive
//     in every alt setting; FIFOADR 00 = EP2, which is an OUT FIFO in alt 1, so PKTEND cannot commit
//     anything whatever its polarity). FD (144, 1-7) is not used: tri-stated.
//   - 143 SDA: open drain (I2C slave 0xf0).
//   - PCI, only while the layer is enabled (control b0, written through the tunnel, op 3) and not
//     switched off: AD (32 pads, pad order of pciprobe_pads.qsf), C/BE# 75/91/94/111, FRAME# 100,
//     IRDY# 99 during a tunnel cycle, after 16 idle bus edges (pci_arb), PAR 129 one clock behind them
//     (released on reads at A+1: the target drives it then); GNT# 125 driven high while
//     enabled (weak pull-up otherwise). Weak pull-ups on FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT#.
// The layer is switched off at once (pci_core `off`: master released at the next edge, control b0
// cleared, fault code 6 if it was on) by: FX2 PA3 high (pin 134: alt 0, SET_CONFIGURATION), no I2C
// access for 2^LEASE_BITS IFCLK (2.2 s: host keep-alive), a write to register 3b (host "off"), or
// GNT# reading back other than driven. Faults (watchdog, readback of any driven PCI pin) as pci_core.
// Never driven: 124 (INTA# = FX2 FLAGD), 126 (REQ#? not PAR: measured), 134, 142, 92.
//
// Trace: 512 x 72 bits (8 M4K) of the PCI pins and the layer's state, every IFCLK or only on change,
// with a trigger (tunnel cycle start, FRAME# falling, fault, off, or forced) and pre-trigger samples;
// read over I2C (README, "Trace").
module pciprobe #(
    parameter integer LEASE_BITS = 26,        // keep-alive: 2^26 IFCLK = 2.2 s
    parameter integer WD_CLKS    = 255
) (
    input  wire        ifclk,                 // 16: FX2 IFCLK 30 MHz (also the PCI clock)
    output wire        slrd,                  // 127
    output wire        slwr,                  // 128
    output wire        pktend,                // 130
    output wire [1:0]  fifoadr,               // 131, 132
    output wire        sloe,                  // 133
    input  wire        fx2_pa3,               // 134
    input  wire        i2c_scl,               // 142, input only
    inout  wire        i2c_sda,               // 143, open drain
    inout  wire [31:0] pci_ad,                // pad order (pciprobe_pads.qsf)
    inout  wire [3:0]  pci_cbe_n,
    inout  wire        pci_frame_n,
    inout  wire        pci_irdy_n,
    input  wire        pci_trdy_n,
    input  wire        pci_devsel_n,
    input  wire        pci_stop_n,
    inout  wire        pci_gnt_n,
    inout  wire        pci_par,               // 129: PAR (FW3226 pin 46, measured 2026-12-17)
    input  wire        pci_inta_n,            // 124 (= FX2 FLAGD): input only
    input  wire        pci_p126               // 126 (not PAR; REQ#?): input only
);
    localparam [7:0] HDL_REV = 8'h03;

    assign slrd = 1'b0; assign slwr = 1'b0; assign pktend = 1'b0; assign sloe = 1'b0;
    assign fifoadr = 2'b00;

    // ------------------------------------------------------------------ power-on reset
    // Registers power up 0 (ALLOW_POWER_UP_DONT_CARE OFF), so rst is high for 16 IFCLK.
    reg [4:0] por;
    // synthesis translate_off
    initial por = 5'd0;
    // synthesis translate_on
    wire rst = !por[4];
    always @(posedge ifclk) if (rst) por <= por + 5'd1;

    // ------------------------------------------------------------------ common registers
    wire       sda_low;
    wire [7:0] ctrl, fx2cfg, tlen, trate, img_addr, img_wdata, ptr;
    wire [31:0] uptime;
    wire       img_wr, rd_stb, ptr_wr, stream_en;
    reg  [7:0] img_rd;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;

    regs_common #(.DESIGN_ID(8'h0e), .HDL_REV(HDL_REV)) u_regs (
        .clk(ifclk), .rst(rst), .scl_in(i2c_scl), .sda_in(i2c_sda), .sda_low(sda_low),
        .ctrl(ctrl), .pa3(fx2_pa3), .stream_en(stream_en), .fx2cfg(fx2cfg), .tlen(tlen), .trate(trate),
        .flags(4'd0), .pkt_pulse(1'b0), .pkt_ep6(1'b0), .drop_n(3'd0), .uptime(uptime),
        .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .img_rd_data(img_rd),
        .ptr(ptr), .rd_stb(rd_stb), .ptr_wr(ptr_wr));

    // ------------------------------------------------------------------ PCI layer
    reg         c_start, c_valid;
    reg  [7:0]  c_data;
    wire        c_ready;
    wire        p_start, p_en, p_commit, p_abort;
    wire [12:0] p_len;
    wire [7:0]  p_data;
    wire [15:2] syn_addr;
    wire [31:0] stat_word;
    wire        fault;
    wire [7:0]  ctl;
    wire [5:0]  dbg;
    wire [31:0] ad_o;  wire ad_oe;
    wire [3:0]  cbe_o; wire cbe_oe;
    wire        frame_o, frame_oe, irdy_o, irdy_oe;
    wire        trdy_o, trdy_oe, devsel_o, devsel_oe, stop_o, stop_oe, gnt_o;
    wire        par_o, par_oe;
    wire        off;
    reg  [1:0]  par_flip;                     // register 54 (revision 3, test only, 0 after reset)

    pci_core #(.WD_CLKS(WD_CLKS), .HAS_TARGET(0), .ALLOW_PARK(0)) u_pci (
        .clk(ifclk), .rst(rst), .off(off), .par_flip(par_flip),
        .c_start(c_start), .c_valid(c_valid), .c_data(c_data), .c_ready(c_ready),
        .p_start(p_start), .p_len(p_len), .p_ok(1'b1), .p_en(p_en), .p_data(p_data),
        .p_commit(p_commit), .p_abort(p_abort),
        .syn_addr(syn_addr), .syn_data(32'd0), .stat_word(stat_word), .fault(fault), .ctl(ctl), .dbg(dbg),
        .ad_i(pci_ad), .ad_o(ad_o), .ad_oe(ad_oe), .cbe_i(pci_cbe_n), .cbe_o(cbe_o), .cbe_oe(cbe_oe),
        .frame_i(pci_frame_n), .frame_o(frame_o), .frame_oe(frame_oe),
        .irdy_i(pci_irdy_n), .irdy_o(irdy_o), .irdy_oe(irdy_oe),
        .trdy_i(pci_trdy_n), .trdy_o(trdy_o), .trdy_oe(trdy_oe),
        .devsel_i(pci_devsel_n), .devsel_o(devsel_o), .devsel_oe(devsel_oe),
        .stop_i(pci_stop_n), .stop_o(stop_o), .stop_oe(stop_oe),
        .par_i(pci_par), .par_o(par_o), .par_oe(par_oe), .gnt_o(gnt_o));

    // pads: every output and output enable is a register of pci_core (IOE registers in the fit);
    // TRDY#/DEVSEL#/STOP# are inputs here (no target), so trdy_o.. are unused
    assign pci_ad      = ad_oe    ? ad_o    : 32'bz;
    assign pci_cbe_n   = cbe_oe   ? cbe_o   : 4'bz;
    assign pci_frame_n = frame_oe ? frame_o : 1'bz;
    assign pci_irdy_n  = irdy_oe  ? irdy_o  : 1'bz;
    assign pci_par     = par_oe   ? par_o   : 1'bz;   // the master's PAR (address, write data)

    // GNT#: driven (high: never parked) only while the layer is enabled
    reg gnt_oe;
    assign pci_gnt_n = gnt_oe ? gnt_o : 1'bz;
    wire gnt_mis = gnt_oe && (pci_gnt_n != gnt_o);

    // ------------------------------------------------------------------ off sources
    reg        pa3_1, pa3_s;
    reg [LEASE_BITS:0] lcnt;
    reg        host_off;
    wire       lease_exp = lcnt[LEASE_BITS];
    assign off = pa3_s || lease_exp || host_off || gnt_mis;
    reg  [3:0] off_why;                       // sticky: b0 PA3, b1 keep-alive, b2 host, b3 GNT# readback
    reg        ctl0_d;
    always @(posedge ifclk) begin
        pa3_1 <= fx2_pa3; pa3_s <= pa3_1;
        host_off <= img_wr && img_addr == 8'h3b;
        gnt_oe <= !rst && ctl[0] && !off;
        ctl0_d <= ctl[0];
        if (rst || ptr_wr || img_wr || !ctl[0]) lcnt <= 0;
        else if (!lease_exp) lcnt <= lcnt + 1'b1;
        if (rst || (ctl[0] && !ctl0_d)) off_why <= 4'd0;
        else if (ctl[0]) off_why <= off_why | {gnt_mis, host_off, lease_exp, pa3_s};
    end

    // ------------------------------------------------------------------ tunnel over I2C
    // pci_core raises p_commit together with the last byte's p_en, so the record is complete one
    // clock later (p_commit_d)
    reg p_commit_d;
    always @(posedge ifclk) p_commit_d <= p_commit && !rst;
    reg  [7:0] ent [0:11];
    reg  [7:0] gocnt, donecnt;
    reg        busy, go_ign;
    reg  [1:0] fst;                           // 0 idle, 1 start, 2 feed, 3 wait for the reply
    reg  [3:0] fidx;
    reg  [7:0] rb [0:9];
    reg  [3:0] ri;
    reg  [7:0] rep [0:7];                     // tag, status, retries, lat, data LE
    integer k;
    always @(posedge ifclk) begin
        c_start <= 1'b0;
        if (img_wr && img_addr >= 8'h24 && img_addr <= 8'h2f) ent[img_addr - 8'h24] <= img_wdata;
        if (rst) begin
            fst <= 2'd0; busy <= 1'b0; go_ign <= 1'b0; gocnt <= 8'd0; donecnt <= 8'd0; c_valid <= 1'b0;
            par_flip <= 2'b00;
            ri <= 4'd0;
        end else begin
            if (img_wr && img_addr == 8'h30) begin
                if (busy) go_ign <= 1'b1;
                else begin busy <= 1'b1; go_ign <= 1'b0; gocnt <= gocnt + 8'd1; fst <= 2'd1; end
            end
            case (fst)
            2'd1: begin c_start <= 1'b1; fidx <= 4'd0; fst <= 2'd2; end
            2'd2: begin
                if (c_valid && c_ready) begin
                    if (fidx == 4'd11) begin c_valid <= 1'b0; fst <= 2'd3; end
                    else begin fidx <= fidx + 4'd1; c_data <= ent[fidx + 4'd1]; end
                end else if (!c_valid) begin c_valid <= 1'b1; c_data <= ent[fidx]; end
            end
            default: ;
            endcase
            // reply records (type 1, 8 bytes) from the core's serializer; nothing else is produced
            // without a target
            if (p_start) ri <= 4'd0;
            if (p_en) begin
                if (ri < 4'd10) rb[ri] <= p_data;
                ri <= ri + 4'd1;
            end
            if (img_wr && img_addr == 8'h54) par_flip <= img_wdata[1:0];
            if (p_commit_d && rb[0] == 8'h10 && rb[1] == 8'd8) begin
                par_flip <= 2'b00;            // one entry only
                for (k = 0; k < 8; k = k + 1) rep[k] <= rb[k + 2];
                donecnt <= donecnt + 8'd1;
                busy <= 1'b0; fst <= 2'd0;
            end
        end
    end

    // ------------------------------------------------------------------ live bus lines
    reg [4:0]  lines;                         // FRAME#, IRDY#, TRDY#, DEVSEL#, STOP# (sampled)
    reg        gnt_s, inta_s, p126_s;
    reg [3:0]  cbe_s;
    reg [31:0] ad_s;
    reg [7:0]  l_lines;
    reg [3:0]  l_cbe;
    reg [31:0] l_ad;
    reg [31:0] l_stat;
    always @(posedge ifclk) begin
        lines <= {pci_stop_n, pci_devsel_n, pci_trdy_n, pci_irdy_n, pci_frame_n};
        gnt_s <= pci_gnt_n; inta_s <= pci_inta_n; p126_s <= pci_p126;
        cbe_s <= pci_cbe_n; ad_s <= pci_ad;
        if (rd_stb && ptr == 8'h42) begin l_lines <= {2'd0, gnt_s, lines}; l_cbe <= cbe_s; l_ad <= ad_s; end
        if (rd_stb && ptr == 8'h3c) l_stat <= stat_word;
    end

    // ------------------------------------------------------------------ trace
    reg  [11:0] ts;
    reg  [71:0] tsamp, tprev;
    reg         off_q;
    always @(posedge ifclk) begin
        ts <= ts + 12'd1;
        off_q <= off;
        tprev <= tsamp;
        tsamp <= {ts, par_oe, pci_par, dbg[5:2], dbg[1:0], pa3_s, ctl[0], fault, gnt_oe, irdy_oe, frame_oe, cbe_oe, ad_oe,
                  pci_p126, pci_inta_n, pci_gnt_n, pci_stop_n, pci_devsel_n, pci_trdy_n, pci_irdy_n, pci_frame_n,
                  pci_cbe_n, pci_ad};
    end
    // control
    reg        t_mode;                        // 1: write a sample only when bits 59:0 change (or ts wraps)
    reg  [3:0] t_mask;                        // trigger: b0 tunnel cycle (FRAME# enable rises), b1 FRAME#
                                              // falls on the pin, b2 fault rises, b3 the layer switched off
    reg  [9:0] t_post;                        // samples after the trigger (1..512)
    reg  [1:0] t_st;                          // 0 idle, 1 armed, 2 post, 3 done
    reg  [8:0] t_wa;                          // next write address
    reg  [8:0] t_trig, t_end;
    reg  [9:0] t_cnt, t_pc;                   // samples since arm (saturating 512), post countdown
    reg        t_first;
    reg  [8:0] t_base;
    reg        t_arm_p, t_force_p;
    always @(posedge ifclk) begin
        t_arm_p <= 1'b0; t_force_p <= 1'b0;
        if (rst) begin
            t_mode <= 1'b0; t_mask <= 4'b0101; t_post <= 10'd384; t_base <= 9'd0;
        end else if (img_wr) begin
            case (img_addr)
            8'h48: begin t_arm_p <= img_wdata[0]; t_force_p <= img_wdata[1]; t_mode <= img_wdata[2]; end
            8'h49: t_mask <= img_wdata[3:0];
            8'h4a: t_post[7:0] <= img_wdata;
            8'h4b: t_post[9:8] <= img_wdata[1:0];
            8'h50: t_base[7:0] <= img_wdata;
            8'h51: t_base[8] <= img_wdata[0];
            default: ;
            endcase
        end
    end
    wire trig_ev = (t_mask[0] && tsamp[46] && !tprev[46]) || (t_mask[1] && !tsamp[32+4] && tprev[32+4]) ||
                   (t_mask[2] && tsamp[49] && !tprev[49]) || (t_mask[3] && off && !off_q);
    wire t_changed = (tsamp[59:0] != tprev[59:0]) || (tsamp[71:60] == 12'd0) || t_first;
    wire t_wr = (t_st == 2'd1 || t_st == 2'd2) && (!t_mode || t_changed);
    reg  [71:0] tmem [0:511];
    reg  [71:0] tq;
    reg  [8:0]  t_ra;
    always @(posedge ifclk) begin
        if (t_wr) tmem[t_wa] <= tsamp;
        tq <= tmem[t_ra];
    end
    always @(posedge ifclk) begin
        if (rst) begin
            t_st <= 2'd0; t_wa <= 9'd0; t_cnt <= 10'd0; t_first <= 1'b0; t_trig <= 9'd0; t_end <= 9'd0;
        end else begin
            if (t_wr) begin
                t_wa <= t_wa + 9'd1; t_first <= 1'b0;
                if (t_cnt != 10'd512) t_cnt <= t_cnt + 10'd1;
            end
            if (t_arm_p) begin
                t_st <= 2'd1; t_cnt <= 10'd0; t_first <= 1'b1;
            end else case (t_st)
            2'd1: if (trig_ev || t_force_p) begin
                    // this edge's sample (tsamp) is the trigger sample; it is written now in both modes
                    t_trig <= t_wa; t_st <= 2'd2;
                    t_pc <= (t_post == 10'd0) ? 10'd1 : (t_post > 10'd512 ? 10'd512 : t_post);
                    if (!t_wr) t_first <= 1'b1;      // change mode: make sure the trigger sample is kept
                end
            2'd2: begin
                if (t_wr) begin
                    t_pc <= t_pc - 10'd1;
                    if (t_pc == 10'd1) begin t_st <= 2'd3; t_end <= t_wa + 9'd1; end
                end
                if (t_force_p) begin t_st <= 2'd3; t_end <= t_wr ? t_wa + 9'd1 : t_wa; end
            end
            default: ;
            endcase
        end
    end

    // window 58..8d: 6 samples x 9 bytes from t_base
    wire [7:0] wv  = ptr - 8'h58;
    wire [2:0] widx = (wv >= 8'd45) ? 3'd5 : (wv >= 8'd36) ? 3'd4 : (wv >= 8'd27) ? 3'd3 :
                      (wv >= 8'd18) ? 3'd2 : (wv >= 8'd9) ? 3'd1 : 3'd0;
    wire [3:0] wbyte = wv[3:0] - {widx, 3'd0} - {1'b0, widx};
    always @(posedge ifclk) t_ra <= t_base + {6'd0, widx};
    reg [7:0] tbyte;
    always @(*) begin
        case (wbyte)
        4'd0: tbyte = tq[7:0];   4'd1: tbyte = tq[15:8];  4'd2: tbyte = tq[23:16];
        4'd3: tbyte = tq[31:24]; 4'd4: tbyte = tq[39:32]; 4'd5: tbyte = tq[47:40];
        4'd6: tbyte = tq[55:48]; 4'd7: tbyte = tq[63:56]; default: tbyte = tq[71:64];
        endcase
    end

    // ------------------------------------------------------------------ image register reads
    always @(*) begin
        if (ptr >= 8'h58 && ptr <= 8'h8d) img_rd = tbyte;
        else case (ptr)
        8'h20: img_rd = 8'h50;                // 'P'
        8'h21: img_rd = 8'h43;                // 'C'
        8'h22: img_rd = HDL_REV;
        8'h24: img_rd = ent[0];  8'h25: img_rd = ent[1];  8'h26: img_rd = ent[2];  8'h27: img_rd = ent[3];
        8'h28: img_rd = ent[4];  8'h29: img_rd = ent[5];  8'h2a: img_rd = ent[6];  8'h2b: img_rd = ent[7];
        8'h2c: img_rd = ent[8];  8'h2d: img_rd = ent[9];  8'h2e: img_rd = ent[10]; 8'h2f: img_rd = ent[11];
        8'h30: img_rd = gocnt;
        8'h31: img_rd = donecnt;
        8'h32: img_rd = {6'd0, go_ign, busy};
        8'h33: img_rd = rep[0]; 8'h34: img_rd = rep[1]; 8'h35: img_rd = rep[2]; 8'h36: img_rd = rep[3];
        8'h37: img_rd = rep[4]; 8'h38: img_rd = rep[5]; 8'h39: img_rd = rep[6]; 8'h3a: img_rd = rep[7];
        8'h3b: img_rd = {4'd0, off_why};
        8'h3c: img_rd = stat_word[7:0];
        8'h3d: img_rd = l_stat[15:8];
        8'h3e: img_rd = l_stat[23:16];
        8'h3f: img_rd = l_stat[31:24];
        8'h40: img_rd = ctl;
        8'h41: img_rd = {1'b0, 1'b1, lease_exp, p126_s, inta_s, gnt_oe, fault, pa3_s};   // b6: drives PAR
        8'h42: img_rd = {2'd0, gnt_s, lines};
        8'h43: img_rd = {4'd0, l_cbe};
        8'h44: img_rd = l_ad[7:0];  8'h45: img_rd = l_ad[15:8]; 8'h46: img_rd = l_ad[23:16]; 8'h47: img_rd = l_ad[31:24];
        8'h48: img_rd = {4'd0, t_mode, t_st == 2'd3, t_st == 2'd2, t_st == 2'd1};
        8'h49: img_rd = {4'd0, t_mask};
        8'h4a: img_rd = t_post[7:0];
        8'h4b: img_rd = {6'd0, t_post[9:8]};
        8'h4c: img_rd = t_end[7:0];
        8'h4d: img_rd = {7'd0, t_end[8]};
        8'h4e: img_rd = t_cnt[7:0];
        8'h4f: img_rd = {6'd0, t_cnt[9:8]};
        8'h50: img_rd = t_base[7:0];
        8'h51: img_rd = {7'd0, t_base[8]};
        8'h52: img_rd = t_trig[7:0];
        8'h53: img_rd = {7'd0, t_trig[8]};
        8'h54: img_rd = {6'd0, par_flip};
        default: img_rd = 8'h00;
        endcase
    end

    // synthesis translate_off
    initial begin
        gnt_oe = 1'b0; p_commit_d = 1'b0; pa3_1 = 1'b0; pa3_s = 1'b0; lcnt = 0; host_off = 1'b0; c_start = 1'b0; c_valid = 1'b0;
        t_arm_p = 1'b0; t_force_p = 1'b0; ts = 14'd0; off_q = 1'b0; tsamp = 72'd0; tprev = 72'd0;
    end
    // synthesis translate_on
endmodule
