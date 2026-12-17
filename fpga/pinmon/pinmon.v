// pinmon: pin monitor / logic analyser image (design id 0xD) for the Pinnacle 500/700-USB
// (EP1C3T144C8). Record layouts and registers: fpga/pinmon/README.md. Stream format and common
// registers: docs/handoff/stream-format.md.
//
// SAFETY: the only outputs are FD (144, 1-7; driven only while streams are enabled), SLRD 127,
// SLWR 128, PKTEND 130 (held 0), FIFOADR0 131, FIFOADR1 132, SLOE 133 (held 0) and SDA 143 (open drain: driven low or released). Every
// other pad is an input (the monitored pads, the four clock inputs); unused pads are reserved as
// tri-stated inputs by the .qsf. Check with scripts/re/lint_rbf.py before loading (build.sh does).
//
// Per monitored pad (86, gen_pads.py): 2-FF synchronised level and an 8-bit
// wrapping counter of both edges, in the IFCLK domain (kept in an M4K, see "Edge counters"). Frequency meters: LLC (17), BIT_CLK (93), PCI
// clock (92), each divided by 8 in its own domain (only the divider's MSB crosses, through 2 FFs),
// and one register-selected pad; rising edges counted per 10 ms gate. Every 1 ms a snapshot (uptime,
// levels, frequencies, counters) goes to a 3-page RAM readable over I2C from 0x40, and, when enabled,
// out as a record on the monitor stream (type 6). Trace: 36 pads (four groups) sampled every
// tdiv+1 IFCLK into 1024 x 36 (8 M4K), trigger with pre-trigger samples, sent as 16 records.
// Stream 1 is the common test source (type 7).
module pinmon (
    input  wire       ifclk,
    input  wire       llc,
    input  wire       ac_bitclk,
    input  wire       pci_clk,
    inout  wire [7:0] fd,
    output wire       slrd,
    output wire       slwr,
    output wire       sloe,
    output wire [1:0] fifoadr,
    output wire       pktend,
`define PINMON_PORTS
`include "pinmon_pads.vh"
`undef PINMON_PORTS
    inout  wire       i2c_sda
);
    localparam integer NP      = `PINMON_NPADS;   // monitored pads (gen_pads.py)
    localparam [3:0] DESIGN_ID = 4'hd;
    localparam [7:0] HDL_REV   = 8'h01;
    localparam integer MS      = 30000;      // IFCLK per ms
    localparam integer GATE    = 300000;     // frequency gate, 10 ms

    // ------------------------------------------------------------------ power-on reset
    // Registers power up 0 (ALLOW_POWER_UP_DONT_CARE OFF in the .qsf), so rst is high for the first
    // 16 IFCLK after configuration, then stays low (por[4] set, the counter stops).
    reg [4:0] por;
    // synthesis translate_off
    initial por = 5'd0;
    // synthesis translate_on
    wire rst = !por[4];
    always @(posedge ifclk) if (rst) por <= por + 5'd1;

    // ------------------------------------------------------------------ pads
    reg  [NP-1:0] lvl;                          // synchronised levels (index = README "Pads")
`include "pinmon_pads.vh"
    reg  [NP-1:0] s1;
    always @(posedge ifclk) begin
        s1  <= pads_raw;                      // first synchroniser stage (in LEs: see README "Lint")
        lvl <= s1;
    end
    // Edge counters: 8-bit wrapping counters in an M4K, updated by a scan that visits one pad per
    // IFCLK (each pad every 86 cycles = 2.9 us). Between visits each pad counts its edges in a 2-bit
    // saturating counter, so up to 3 edges per 2.9 us are counted exactly; faster toggling counts 3
    // per visit (the frequency meter covers fast pads). `tok` is a one-hot ring at the scan position.
    reg  [NP-1:0] er;                         // lvl changes at this clock edge (second stage, like lvl)
    reg  [NP-1:0] tok;
    reg  [2*NP-1:0] pcv;                      // pending edges, pad i at [2i+1:2i]
    reg  [6:0]    sidx;                       // scan position (= the pad whose tok bit is set)
    always @(posedge ifclk) begin
        er <= s1 ^ lvl;
        if (rst) begin
            tok <= {{(NP-1){1'b0}}, 1'b1}; sidx <= 7'd0;
        end else begin
            tok <= {tok[NP-2:0], tok[NP-1]};
            sidx <= (sidx == NP - 1) ? 7'd0 : sidx + 7'd1;
        end
    end
    genvar gi;
    generate for (gi = 0; gi < NP; gi = gi + 1) begin : g_pend
        always @(posedge ifclk)
            if (rst)          pcv[2*gi+1:2*gi] <= 2'd0;
            else if (tok[gi]) pcv[2*gi+1:2*gi] <= {1'b0, er[gi]};
            else if (er[gi] && pcv[2*gi+1:2*gi] != 2'd3) pcv[2*gi+1:2*gi] <= pcv[2*gi+1:2*gi] + 2'd1;
    end endgenerate
    // counter RAM: read the next pad's count one cycle ahead, write count + pending at the visit
    reg  [7:0] cmem [0:127];
    reg  [7:0] cq;
    wire [6:0] sidx_nx = rst ? 7'd0 : (sidx == NP - 1) ? 7'd0 : sidx + 7'd1;
    wire [1:0] pend_now = pcv[2*sidx +: 2];
    wire [7:0] cnt_now  = cq + {6'd0, pend_now};   // the count of pad sidx after this visit
    always @(posedge ifclk) begin
        cq <= cmem[sidx_nx];
        if (!rst) cmem[sidx] <= cnt_now;
    end
    // synthesis translate_off
    integer ci;
    initial for (ci = 0; ci < 128; ci = ci + 1) cmem[ci] = 8'd0;
    // synthesis translate_on

    // ------------------------------------------------------------------ common registers
    wire       sda_low;
    wire [7:0] ctrl, fx2cfg, tlen, trate, img_addr, img_wdata, ptr;
    wire [31:0] uptime;
    wire       img_wr, rd_stb, ptr_wr, pkt_sent, stream_en, pkt_ep;
    wire [1:0] p_drop;
    reg  [7:0] img_rd;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;

    regs_common #(.DESIGN_ID({4'd0, DESIGN_ID}), .HDL_REV(HDL_REV)) u_regs (
        .clk(ifclk), .rst(rst), .scl_in(pin_142), .sda_in(i2c_sda), .sda_low(sda_low),
        .ctrl(ctrl), .pa3(pin_134), .stream_en(stream_en), .fx2cfg(fx2cfg), .tlen(tlen), .trate(trate),
        .flags({pin_124, pin_139, pin_140, pin_141}),
        .pkt_pulse(pkt_sent), .pkt_ep6(pkt_ep), .drop_n({2'd0, p_drop[0]} + {2'd0, p_drop[1]}), .uptime(uptime),
        .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .img_rd_data(img_rd),
        .ptr(ptr), .rd_stb(rd_stb), .ptr_wr(ptr_wr));

    // streams enabled (reg 04 b0) and not held off by the PA3 interlock (regs_common)
    wire en = stream_en;

    // image registers
    reg        snap_on;
    reg  [6:0] fsel;
    reg  [1:0] tg_sel;
    reg  [7:0] tdiv;
    reg  [5:0] tch;
    reg  [2:0] tmode;
    reg  [9:0] tpre;
    reg        cmd_arm, cmd_force, cmd_resend, cmd_stop;
    reg  [2:0] adr_dbg;                       // 2c: b0 force FIFOADR, b1 pin 130 level, b2 pin 131 level
    always @(posedge ifclk) begin
        cmd_arm <= 1'b0; cmd_force <= 1'b0; cmd_resend <= 1'b0; cmd_stop <= 1'b0;
        if (rst) begin
            snap_on <= 1'b1; adr_dbg <= 3'd0; fsel <= 7'd0; tg_sel <= 2'd0; tdiv <= 8'd0; tch <= 6'd0; tmode <= 3'd0; tpre <= 10'd512;
        end else if (img_wr) begin
            case (img_addr)
            8'h20: snap_on <= img_wdata[0];
            8'h2c: adr_dbg <= img_wdata[2:0];
            8'h21: fsel    <= (img_wdata > NP - 1) ? NP - 1 : img_wdata[6:0];
            8'h22: tg_sel  <= img_wdata[1:0];
            8'h23: tdiv    <= img_wdata;
            8'h24: tch     <= (img_wdata > 8'd35) ? 6'd35 : img_wdata[5:0];
            8'h25: tmode   <= img_wdata[2:0];
            8'h26: tpre[7:0] <= img_wdata;
            8'h27: tpre[9:8] <= img_wdata[1:0];
            8'h28: begin
                cmd_arm <= img_wdata[0]; cmd_force <= img_wdata[1];
                cmd_resend <= img_wdata[2]; cmd_stop <= img_wdata[3];
            end
            default: ;
            endcase
        end
    end

    // ------------------------------------------------------------------ frequency meters
    reg [2:0] dv_llc, dv_bclk, dv_pci;
    // synthesis translate_off
    initial begin dv_llc = 0; dv_bclk = 0; dv_pci = 0; end
    // synthesis translate_on
    always @(posedge llc)       dv_llc  <= dv_llc  + 3'd1;
    always @(posedge ac_bitclk) dv_bclk <= dv_bclk + 3'd1;
    always @(posedge pci_clk)   dv_pci  <= dv_pci  + 3'd1;

    reg  [2:0]  fy0, fy1, fy2;
    reg         fp_prev;
    reg  [15:0] fc0, fc1, fc2, fc3;
    reg  [63:0] frv;                          // last gate: {pad, pci, bclk, llc}, u16 each (saturating)
    reg  [18:0] gate;
    wire        fp_now = lvl[fsel];
    always @(posedge ifclk) begin
        fy0 <= {fy0[1:0], dv_llc[2]};
        fy1 <= {fy1[1:0], dv_bclk[2]};
        fy2 <= {fy2[1:0], dv_pci[2]};
        fp_prev <= fp_now;
        if (rst || gate == GATE - 1) begin
            gate <= 19'd0;
            if (!rst) frv <= {fc3, fc2, fc1, fc0};
            else frv <= 64'd0;
            fc0 <= 16'd0; fc1 <= 16'd0; fc2 <= 16'd0; fc3 <= 16'd0;
        end else begin
            gate <= gate + 19'd1;
            if (fy0[1] && !fy0[2] && fc0 != 16'hffff) fc0 <= fc0 + 16'd1;
            if (fy1[1] && !fy1[2] && fc1 != 16'hffff) fc1 <= fc1 + 16'd1;
            if (fy2[1] && !fy2[2] && fc2 != 16'hffff) fc2 <= fc2 + 16'd1;
            if (fp_now && !fp_prev && fc3 != 16'hffff) fc3 <= fc3 + 16'd1;
        end
    end

    // ------------------------------------------------------------------ trace capture
    localparam T_IDLE = 2'd0, T_PRE = 2'd1, T_POST = 2'd2, T_DONE = 2'd3;
    reg  [1:0]  tst;
    reg  [7:0]  tdc;                          // divider count
    reg  [9:0]  wa, nwr, post, trig_a, pre_a;
    reg  [1:0]  tg_a;
    reg  [7:0]  tdiv_a;
    reg         forced, tfirst, tprev, rd_pend;
    reg  [7:0]  capno;
    reg  [3:0]  chunk;
    reg  [35:0] tmem_lo [0:511];
    reg  [35:0] tmem_hi [0:511];
    reg  [9:0]  raddr;
    reg  [35:0] tq_lo, tq_hi;
    reg         rsel;
    wire [35:0] tq = rsel ? tq_hi : tq_lo;

    wire [35:0] tsamp = (tg_a == 2'd0) ? tgrp0 : (tg_a == 2'd1) ? tgrp1 : (tg_a == 2'd2) ? tgrp2 : tgrp3;
    wire        stick = (tdc == 8'd0);
    wire        tcur  = tsamp[tch];
    wire        tpv   = tfirst ? tcur : tprev;
    reg         cond;
    always @(*) begin
        case (tmode)
        3'd0: cond = 1'b1;
        3'd1: cond = !tpv && tcur;
        3'd2: cond = tpv && !tcur;
        3'd3: cond = tpv ^ tcur;
        3'd4: cond = tcur;
        3'd5: cond = !tcur;
        default: cond = 1'b0;
        endcase
    end
    wire trig = (nwr >= pre_a) && (cond || forced);
    wire twr  = stick && (tst == T_PRE || tst == T_POST);

    always @(posedge ifclk) begin
        if (twr && !wa[9]) tmem_lo[wa[8:0]] <= tsamp;
        if (twr &&  wa[9]) tmem_hi[wa[8:0]] <= tsamp;
        tq_lo <= tmem_lo[raddr[8:0]];
        tq_hi <= tmem_hi[raddr[8:0]];
        rsel  <= raddr[9];
    end

    // writer (declared here, used by the trace state for aborts)
    localparam W_IDLE = 3'd0, W_SSTART = 3'd1, W_SNAP = 3'd2, W_TSTART = 3'd3, W_TRC = 3'd4;
    reg [2:0] wst;
    reg [8:0] wi;                             // byte index of the record being written
    wire      wdone = (wst == W_TRC) && (wi == 9'd329);

    always @(posedge ifclk) begin
        tdc <= (stick || tst == T_IDLE || tst == T_DONE) ? tdiv_a : tdc - 8'd1;
        if (rst || cmd_stop) begin
            tst <= T_IDLE; rd_pend <= 1'b0;
            if (rst) capno <= 8'd0;
        end else if (cmd_arm) begin
            tst <= T_PRE; wa <= 10'd0; nwr <= 10'd0; forced <= 1'b0; tfirst <= 1'b1; rd_pend <= 1'b0;
            tg_a <= tg_sel; tdiv_a <= tdiv; pre_a <= tpre; tdc <= 8'd0;
        end else begin
            if (cmd_force) forced <= 1'b1;
            if (cmd_resend && tst == T_DONE) begin rd_pend <= 1'b1; chunk <= 4'd0; end
            if (twr) begin
                wa <= wa + 10'd1;
                tprev <= tcur; tfirst <= 1'b0;
                if (tst == T_PRE) begin
                    if (nwr != 10'h3ff) nwr <= nwr + 10'd1;
                    if (trig) begin
                        trig_a <= wa;
                        post <= 10'd1023 - pre_a;
                        if (pre_a == 10'd1023) begin tst <= T_DONE; capno <= capno + 8'd1; rd_pend <= 1'b1; chunk <= 4'd0; end
                        else tst <= T_POST;
                    end
                end else begin
                    post <= post - 10'd1;
                    if (post == 10'd1) begin tst <= T_DONE; capno <= capno + 8'd1; rd_pend <= 1'b1; chunk <= 4'd0; end
                end
            end
            if (wst == W_TRC && wdone) begin
                if (chunk == 4'd15) rd_pend <= 1'b0;
                chunk <= chunk + 4'd1;
            end
        end
    end
    wire [9:0] oldest = trig_a - pre_a;

    // ------------------------------------------------------------------ snapshot pages + RAM
    reg  [1:0]  pg_g, pg_l, pg_r;             // page being written, last complete, read by I2C
    reg  [7:0]  smem [0:511];
    reg  [7:0]  sq;
    wire [7:0]  soff = ptr - 8'h40;
    always @(posedge ifclk) sq <= smem[{pg_r, soff[6:0]}];

    // ------------------------------------------------------------------ monitor-stream writer
    localparam [7:0] SNAP_LEN = 27 + NP, TRC_LEN_LO = 8'h48;   // trace payload 328 = 0x148
    reg  [14:0] mscnt;
    reg         snap_req, wf;                 // wf: the open record is going to the FIFO
    reg  [15:0] snapno;
    reg  [31:0] snap_up;
    reg  [2:0]  bk;                           // byte of the current trace sample
    wire        snap_en = en && snap_on;
    wire        m_start = (wst == W_SSTART) ? snap_en : (wst == W_TSTART);
    // record lengths; while idle the trace waits for room for a chunk plus a snapshot (330 + 116), so
    // a trace readout never pushes out a snapshot
    wire [12:0] m_len   = (wst == W_SSTART) ? SNAP_LEN + 2 : (wst == W_TSTART) ? 13'd330 : 13'd330 + SNAP_LEN + 2;
    wire        m_ok;
    reg         m_en, m_commit, m_abort;
    reg  [7:0]  m_data;

    // snapshot byte mux (si = byte index of the 118-byte payload)
    wire [6:0]  si = wi[6:0] - 7'd2;
    wire [87:0] lvl88 = {{(88-NP){1'b0}}, lvl};
    reg  [7:0]  sb;
    always @(*) begin
        if (si < 7'd4)       sb = snap_up[8*si[1:0] +: 8];
        else if (si == 7'd4) sb = snapno[7:0];
        else if (si == 7'd5) sb = snapno[15:8];
        else if (si == 7'd6) sb = {4'd0, rd_pend, tst == T_DONE, tst == T_POST, tst == T_PRE};
        else if (si == 7'd7) sb = {1'b0, fsel};
        else if (si < 7'd19) sb = lvl88[8*(si - 7'd8) +: 8];
        else if (si < 7'd27) sb = frv[8*(si - 7'd19) +: 8];
        else                 sb = cnt_now;       // counters ride along with the scan (si = 27 + sidx)
    end

    // trace chunk bytes (wi 2..9 = chunk header, then 64 samples x 5 bytes)
    wire [9:0] cidx = {chunk, 6'd0};
    reg  [7:0] tb;
    always @(*) begin
        case (wi)
        9'd0: tb = 8'h21;                      // record type 2, length 0x148
        9'd1: tb = TRC_LEN_LO;
        9'd2: tb = cidx[7:0];
        9'd3: tb = {6'd0, cidx[9:8]};
        9'd4: tb = pre_a[7:0];
        9'd5: tb = {6'd0, pre_a[9:8]};
        9'd6: tb = {6'd0, tg_a};
        9'd7: tb = capno;
        9'd8: tb = tdiv_a;
        9'd9: tb = {7'd0, forced};
        default: case (bk)
            3'd0: tb = tq[7:0];
            3'd1: tb = tq[15:8];
            3'd2: tb = tq[23:16];
            3'd3: tb = tq[31:24];
            default: tb = {4'd0, tq[35:32]};
            endcase
        endcase
    end

    always @(posedge ifclk) begin
        m_en <= 1'b0; m_commit <= 1'b0; m_abort <= 1'b0;
        if (rst) begin
            mscnt <= 15'd0; snap_req <= 1'b0; wst <= W_IDLE; snapno <= 16'd0;
            pg_g <= 2'd0; pg_l <= 2'd1; pg_r <= 2'd2;
        end else begin
            if (mscnt == MS - 1) begin mscnt <= 15'd0; snap_req <= 1'b1; end
            else mscnt <= mscnt + 15'd1;

            // I2C latch: a pointer write of 0x40 takes the newest complete snapshot
            if (ptr_wr && ptr == 8'h40 && !(wst == W_SNAP && wi == SNAP_LEN + 1)) pg_r <= pg_l;

            case (wst)
            W_IDLE:                             // (wait while the last byte / commit is in flight)
                if (m_en || m_commit || m_abort) ;
                else if (snap_req) wst <= W_SSTART;
                else if (rd_pend && tst == T_DONE && en && m_ok) wst <= W_TSTART;
            W_SSTART: begin
                wf <= snap_en && m_ok; snap_req <= 1'b0; snap_up <= uptime; wi <= 9'd0; wst <= W_SNAP;
            end
            W_SNAP: if (!(wi == 9'd29 && sidx != 7'd0)) begin   // the counters start at scan position 0
                m_en <= wf;
                m_data <= (wi == 9'd0) ? 8'h10 : (wi == 9'd1) ? SNAP_LEN : sb;
                if (wi >= 9'd2) smem[{pg_g, si}] <= sb;
                wi <= wi + 9'd1;
                if (wi == SNAP_LEN + 1) begin
                    m_commit <= wf; wst <= W_IDLE; snapno <= snapno + 16'd1;
                    pg_l <= pg_g;
                    if (ptr_wr && ptr == 8'h40) pg_r <= pg_g;
                    pg_g <= 2'd3 - pg_g - pg_r;
                end
            end
            W_TSTART: begin
                wf <= m_ok; wi <= 9'd0; wst <= W_TRC;
            end
            W_TRC: begin
                if (cmd_arm || cmd_stop || !en) begin
                    m_abort <= 1'b1; wst <= W_IDLE;
                end else begin
                    m_en <= wf;
                    m_data <= tb;
                    // sample j: RAM address set at wi = 8 + 5j, its bytes go out at wi = 10 + 5j .. 14 + 5j
                    if (wi == 9'd8) raddr <= oldest + cidx;
                    else if (wi >= 9'd10 && bk == 3'd3) raddr <= raddr + 10'd1;
                    bk <= (wi < 9'd10 || bk == 3'd4) ? 3'd0 : bk + 3'd1;
                    wi <= wi + 9'd1;
                    if (wi == 9'd329) begin m_commit <= wf; wst <= W_IDLE; end
                end
            end
            default: wst <= W_IDLE;
            endcase
        end
    end

    // ------------------------------------------------------------------ packetizer + test source
    wire [7:0] fd_out;
    wire       fd_oe;
    wire [1:0] p_start, p_ok, p_en, p_commit, p_abort;
    wire [25:0] p_len;
    wire [15:0] p_data;
    wire       ep_now;
    assign fd = fd_oe ? fd_out : 8'bzzzzzzzz;
    assign pktend = 1'b0;                     // PKTEND (FX2 PA6, pin 130): never asserted (active-high in alt 3)

    assign p_start[0] = m_start;
    assign p_len[12:0] = m_len;
    assign m_ok = p_ok[0];
    assign p_en[0] = m_en;
    assign p_data[7:0] = m_data;
    assign p_commit[0] = m_commit;
    assign p_abort[0] = m_abort;

    testsrc u_ts (
        .clk(ifclk), .clr(rst || !en || !ctrl[1]), .tlen(tlen), .trate(trate),
        .p_start(p_start[1]), .p_len(p_len[25:13]), .p_ok(p_ok[1]), .p_en(p_en[1]),
        .p_data(p_data[15:8]), .p_commit(p_commit[1]), .p_abort(p_abort[1]));

    pkt_in #(.N(2), .STYPES(8'h76), .AWS(8'hA9), .DESIGN_ID(DESIGN_ID)) u_pkt (
        .clk(ifclk), .rst(rst), .en(en),
        .flag_sel(fx2cfg[1:0]), .single_ep(fx2cfg[4]),
        .adr_force(adr_dbg[0]), .adr_val({adr_dbg[2], adr_dbg[1]}),
        .flaga(pin_141), .flagb(pin_140), .flagc(pin_139),
        .fd_out(fd_out), .fd_oe(fd_oe), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .p_start(p_start), .p_len(p_len), .p_ok(p_ok), .p_en(p_en), .p_data(p_data),
        .p_commit(p_commit), .p_abort(p_abort), .pkt_sent(pkt_sent), .pkt_ep(pkt_ep), .p_drop(p_drop), .ep_now(ep_now));

    // ------------------------------------------------------------------ image register reads
    always @(*) begin
        if (ptr >= 8'h40 && ptr < 8'h40 + SNAP_LEN) img_rd = sq;
        else case (ptr)
        8'h20: img_rd = {7'd0, snap_on};
        8'h21: img_rd = {1'b0, fsel};
        8'h22: img_rd = {6'd0, tg_sel};
        8'h23: img_rd = tdiv;
        8'h24: img_rd = {2'd0, tch};
        8'h25: img_rd = {5'd0, tmode};
        8'h26: img_rd = tpre[7:0];
        8'h27: img_rd = {6'd0, tpre[9:8]};
        8'h28: img_rd = {4'd0, rd_pend, tst == T_DONE, tst == T_POST, tst == T_PRE};
        8'h29: img_rd = capno;
        8'h2a: img_rd = trig_a[7:0];
        8'h2b: img_rd = {6'd0, trig_a[9:8]};
        8'h2c: img_rd = {5'd0, adr_dbg};
        8'h30: img_rd = NP;
        8'h31: img_rd = SNAP_LEN;
        default: img_rd = 8'h00;
        endcase
    end
endmodule
