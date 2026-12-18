// acap (design id 2) and araw (design id 4): the analog capture images for the Pinnacle
// 500/700/510/710-USB (EP1C3T144C8), one source, two builds (owner, 2026-12-18: raw mode in its own
// image to make room for the line coder's MED):
//   acap  (defaults)              BT.656 lines + per-line audio + the BT.656 test generator
//   araw  (build.sh raw: HAS_656=0 HAS_RAW=1 HAS_GEN=0 DESIGN=4 CODER_2D=1)
//                                 raw mode (rawcap) + per-line audio + the lossless line coder
// Format version 2: one record per line period carrying its video (optional) and its AC'97 audio.
// Spec: docs/handoff/acap-image.md; packets and common registers: docs/handoff/stream-format.md.
//
// SAFETY: the only outputs are FD (144, 1-7; driven only while streams are enabled), SLRD 127 (0),
// SLWR 128, PKTEND 130 (0), FIFOADR 131/132, SLOE 133 (0), SDATA_OUT 57, SYNC 61 and SDA 143 (open
// drain). SCL 142 is an input only. VPO, flags, PA3, SDATA_IN are inputs; every other pad (PCI
// included) stays a tri-stated input (.qsf). Lint before loading (build.sh does).
//
// Clock domains: ifclk (FX2 IFCLK: registers, producers, packetizer), llc (SAA7113 27 MHz: VPO,
// parser, generator), ac_bitclk (EMP202 12.288 MHz: AC-link). Crossings: afifo (LLC words), toggle +
// holding registers (audio samples, AC'97 commands), gray code (vt to BIT_CLK), 2-FF synchronisers
// (quasi-static mode bits, status).
module acap #(
    parameter integer AW_V     = 12,       // record FIFO: 2^AW_V bytes (12 = 4 KB = 8 M4K): whole lines + reserve
    parameter integer CDC_AW   = 8,        // LLC -> IFCLK FIFO: 2^CDC_AW x 18 (8 = 1 M4K)
    parameter integer DESIGN   = 2,        // design id (register 01, packet byte 1): 2 acap, 4 araw
    parameter integer HAS_656  = 1,        // BT.656 mode (0: raw mode always, register 20 b0 ignored)
    parameter integer HAS_GEN  = 1,        // BT.656 test generator
    parameter integer HAS_RAW  = 0,        // raw mode (rawcap) and with it the line coder
    parameter integer RESERVE  = 128,      // FIFO bytes kept for audio stubs when admitting video
    parameter integer IFCLK_HZ = 48000000, // our FX2 firmware (owner, 2026-12-18); 30000000 = vendor firmware
    parameter integer CODER_2D = 1,        // line coder: MED on Y (2 M4K ring buffer)
    parameter integer CODER_CSETS = 3,     // line coder: chroma LS4 sets, b0 PAL, b1 NTSC
    parameter integer CODER_DECI = 0       // line coder: one-lane (decimated) records too
) (
    input  wire       ifclk,
    input  wire       llc,
    input  wire       ac_bitclk,
    inout  wire [7:0] fd,
    output wire       slrd,
    output wire       slwr,
    output wire       sloe,
    output wire [1:0] fifoadr,
    output wire       pktend,
    input  wire       flaga,
    input  wire       flagb,
    input  wire       flagc,
    input  wire       flagd,
    input  wire       fx2_pa3,
    input  wire [7:0] vpo,
    output wire       ac_sdata_out,
    input  wire       ac_sdata_in,
    output wire       ac_sync,
    input  wire       i2c_scl,
    inout  wire       i2c_sda
);
    localparam [3:0] DESIGN_ID = DESIGN;
    localparam [7:0] HDL_REV   = 8'h03;    // format version 2; rev 3: AC-link gate (20 b6), register 34, raw STRAY / LONG

    // ------------------------------------------------------------------ power-on reset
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
    wire       img_wr, rd_stb, ptr_wr, pkt_sent, stream_en, pkt_ep;
    wire       p_drop;
    reg  [7:0] img_rd;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;
    assign pktend = 1'b0;

    regs_common #(.DESIGN_ID({4'd0, DESIGN_ID}), .HDL_REV(HDL_REV)) u_regs (
        .clk(ifclk), .rst(rst), .scl_in(i2c_scl), .sda_in(i2c_sda), .sda_low(sda_low),
        .ctrl(ctrl), .pa3(fx2_pa3), .stream_en(stream_en), .fx2cfg(fx2cfg), .tlen(tlen), .trate(trate),
        .flags({flagd, flagc, flagb, flaga}),
        .pkt_pulse(pkt_sent), .pkt_ep6(pkt_ep), .drop_n({2'd0, p_drop}), .uptime(uptime),
        .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .img_rd_data(img_rd),
        .ptr(ptr), .rd_stb(rd_stb), .ptr_wr(ptr_wr));

    // ------------------------------------------------------------------ image registers
    reg [7:0]  r_mode;
    reg [10:0] r_line, r_lpairs, r_wfirst, r_wlast;
    reg [2:0]  r_wflags;
    reg [7:0]  r_rawp;
    reg [3:0]  r_cod;                       // coder: b1:0 level, b2 chroma NTSC, b3 Y = 2nd byte
    reg [6:0]  r_acidx;
    reg [15:0] r_acdat;
    reg        ac_req_tog, ac_rw;
    always @(posedge ifclk) begin
        if (rst) begin
            r_mode <= 8'h00; r_line <= 11'd1440; r_lpairs <= 11'd864; r_wfirst <= 11'd0; r_wlast <= 11'd2046;
            r_wflags <= 3'd0; r_rawp <= 8'd108; r_cod <= 4'd0; ac_req_tog <= 1'b0; ac_rw <= 1'b0;
        end else if (img_wr) begin
            case (img_addr)
            8'h20: r_mode <= img_wdata;
            8'h21: r_line[7:0] <= img_wdata;
            8'h22: r_line[10:8] <= img_wdata[2:0];
            8'h23: r_lpairs[7:0] <= img_wdata;
            8'h24: r_lpairs[10:8] <= img_wdata[2:0];
            8'h25: r_wfirst[7:0] <= img_wdata;
            8'h26: r_wfirst[10:8] <= img_wdata[2:0];
            8'h27: r_wlast[7:0] <= img_wdata;
            8'h28: r_wlast[10:8] <= img_wdata[2:0];
            8'h29: r_wflags <= img_wdata[2:0];
            8'h2a: r_cod <= img_wdata[3:0];
            8'h2b: r_rawp <= img_wdata;
            8'h2c: r_acidx <= img_wdata[6:0];
            8'h2d: r_acdat[7:0] <= img_wdata;
            8'h2e: r_acdat[15:8] <= img_wdata;
            8'h2f: if (img_wdata[1:0] != 2'b00) begin ac_rw <= img_wdata[1]; ac_req_tog <= ~ac_req_tog; end
            default: ;
            endcase
        end
    end
    // a feature left out by parameter becomes a constant 0 here and synthesis removes its logic
    wire m_raw = HAS_656 == 0 || (r_mode[0] && HAS_RAW != 0), m_test = (r_mode[1] | ctrl[1]) && HAS_GEN != 0,
         m_ntsc = r_mode[2], m_deci = r_mode[3] && HAS_RAW != 0, m_keep2 = r_mode[4] && HAS_RAW != 0;
    wire [9:0] raw_pairs = {r_rawp, 2'b00};

    reg on;                                  // registered: also drives the LLC side's async reset
    always @(posedge ifclk) on <= stream_en;

    // ------------------------------------------------------------------ LLC side
    reg  [7:0] vpo_r;                        // IOE input register
    always @(posedge llc) vpo_r <= vpo;

    wire        cdc_we, cdc_wrst;
    wire [17:0] cdc_wd, cdc_q;
    wire [CDC_AW:0] cdc_used;
    wire        cdc_empty, cdc_rd;
    wire        llc_alive;
    wire [7:0]  cdc_max;                     // LLC side: highest CDC FIFO fill this session (register 34)

    acap_llc #(.CDC_AW(CDC_AW), .HAS_656(HAS_656), .HAS_GEN(HAS_GEN)) u_llc (
        .clk(llc), .arst(!on), .vpo(vpo_r),
        .m_raw(m_raw), .m_test(m_test), .m_ntsc(m_ntsc), .m_deci(m_deci), .m_keep2(m_keep2),
        .line_pairs(r_lpairs), .raw_pairs(raw_pairs),
        .w_en(cdc_we), .w_data(cdc_wd), .w_used(cdc_used), .w_rst(cdc_wrst), .alive(llc_alive),
        .fmax(cdc_max));

    afifo #(.AW(CDC_AW), .W(18)) u_cdc (
        .wclk(llc), .wr_arst(!on), .wr_en(cdc_we), .wr_data(cdc_wd), .wr_used(cdc_used), .wr_rst_o(cdc_wrst),
        .rclk(ifclk), .rd_clr(!on), .rd_en(cdc_rd), .rd_q(cdc_q), .rd_empty(cdc_empty));

    // ------------------------------------------------------------------ audio
    wire        ac_ack_tog, ac_ready, smp_tog, smp_ok, smp_rdy, bclk_alive;
    wire [15:0] ac_rdata, smp_l, smp_r, smp_vt;
    wire        ac_sync_r, ac_sdo_r;
    ac97_cap u_ac97 (
        .bitclk(ac_bitclk), .sync(ac_sync_r), .sdo(ac_sdo_r), .sdi(ac_sdata_in), .vt_gray_in(16'd0),
        .cmd_tog_in(ac_req_tog), .cmd_rw(ac_rw), .cmd_idx(r_acidx), .cmd_data(r_acdat),
        .ack_tog(ac_ack_tog), .rd_data(ac_rdata), .codec_ready(ac_ready),
        .smp_tog(smp_tog), .smp_l(smp_l), .smp_r(smp_r), .smp_ok(smp_ok), .smp_rdy(smp_rdy), .smp_vt(smp_vt),
        .alive(bclk_alive));
    // AC-link gate (register 20 b6, default 0 = closed), as aplay's reg 20 b4: SYNC and SDATA_OUT are
    // held low at the pads by an IFCLK-domain bit, so they are low while the host pulses the codec's
    // RESET# (PD3) even though BIT_CLK, and with it ac97_cap's registers, stops then (EMP202: SYNC or
    // SDATA_OUT high at RESET# release = a test mode, BIT_CLK never starts; hardware 2026-12-18: 5 of
    // ~40 starts). The host opens the gate only once BIT_CLK runs after the reset.
    assign ac_sync      = ac_sync_r && r_mode[6];
    assign ac_sdata_out = ac_sdo_r  && r_mode[6];

    // ------------------------------------------------------------------ record producer + coder
    wire        u_start, u_ok, u_en, u_commit, s_open, s_pay, s_frz, u_smp, u_hdr, c_hold, c_hhold;
    wire [12:0] u_len, u_off, u_clen;
    wire [11:0] s_plen;
    wire        c_cod;
    wire [12:0] c_clen;
    wire [7:0]  u_data, coder_id;

    acap_vprod #(.RESERVE(RESERVE)) u_vp (
        .clk(ifclk), .clr(!on),
        .raw(m_raw), .deci(m_deci), .keep2(m_keep2), .vid_off(r_mode[5]),
        .line_len(r_line), .raw_pairs(raw_pairs), .win_first(r_wfirst), .win_last(r_wlast), .win_flags(r_wflags),
        .f_q(cdc_q), .f_empty(cdc_empty), .f_rd(cdc_rd),
        .smp_tog(smp_tog), .smp_l(smp_l), .smp_r(smp_r), .smp_ok(smp_ok), .smp_rdy(smp_rdy),
        .p_start(u_start), .p_len(u_len), .p_ok(u_ok), .p_en(u_en), .p_off(u_off), .p_data(u_data),
        .p_commit(u_commit), .p_clen(u_clen), .s_open(s_open), .s_pay(s_pay),
        .s_plen(s_plen), .s_frz(s_frz), .p_smp(u_smp), .p_hdr(u_hdr), .hold(c_hold), .hhold(c_hhold),
        .xtra16(m_raw && r_cod[1:0] != 2'd0), .c_cod(c_cod), .c_clen(c_clen));

    wire        v_start, v_en, v_commit, v_ok;
    wire [12:0] v_len, v_off, v_clen;
    wire [7:0]  v_data;
    generate if (HAS_RAW != 0) begin : g_coder   // the coder codes raw records only
        acap_coder #(.HAS_2D(CODER_2D), .C_SETS(CODER_CSETS), .HAS_DECI(CODER_DECI)) u_coder (
            .clk(ifclk), .clr(!on), .raw(m_raw), .deci(m_deci), .level(r_cod[1:0]), .c_ntsc_in(r_cod[2]),
            .yswap_in(r_cod[3]), .lpairs(r_lpairs),
            .u_start(u_start), .u_len(u_len), .u_ok(u_ok), .u_en(u_en), .u_off(u_off), .u_data(u_data),
            .u_smp(u_smp), .u_hdr(u_hdr), .u_commit(u_commit), .u_clen(u_clen), .s_open(s_open), .s_pay(s_pay),
            .s_plen(s_plen), .s_frz(s_frz), .hold(c_hold), .hhold(c_hhold), .c_cod(c_cod), .c_clen(c_clen),
            .d_start(v_start), .d_len(v_len), .d_ok(v_ok), .d_en(v_en), .d_off(v_off), .d_data(v_data),
            .d_commit(v_commit), .d_clen(v_clen), .id(coder_id));
    end else begin : g_nocoder
        assign v_start = u_start; assign v_len = u_len; assign u_ok = v_ok; assign v_en = u_en;
        assign v_off = u_off; assign v_data = u_data; assign v_commit = u_commit; assign v_clen = u_clen;
        assign c_hold = 1'b0; assign c_hhold = 1'b0; assign c_cod = 1'b0; assign c_clen = 13'd0;
        assign coder_id = 8'd0;
    end endgenerate

    // ------------------------------------------------------------------ packetizer: one stream
    wire [7:0] fd_out;
    wire       fd_oe;
    pkt_in #(.N(1), .STYPES(4'h3), .AWS(AW_V[3:0]), .DESIGN_ID(DESIGN_ID), .PATCH(1),
             .FLUSH(IFCLK_HZ / 1000)) u_pkt (
        .clk(ifclk), .rst(rst), .en(stream_en),
        .flag_sel(fx2cfg[1:0]), .single_ep(fx2cfg[4]), .adr_force(1'b0), .adr_val(2'b00),
        .flaga(flaga), .flagb(flagb), .flagc(flagc),
        .fd_out(fd_out), .fd_oe(fd_oe), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .p_start(v_start), .p_len(v_len), .p_ok(v_ok), .p_en(v_en), .p_data(v_data),
        .p_off(v_off), .p_clen(v_clen), .p_commit(v_commit), .p_abort(1'b0),
        .pkt_sent(pkt_sent), .pkt_ep(pkt_ep), .p_drop(p_drop), .ep_now());
    assign fd = fd_oe ? fd_out : 8'bzzzzzzzz;

    // ------------------------------------------------------------------ status
    reg [2:0] s_ack, s_rdy, s_llc, s_bclk;
    always @(posedge ifclk) begin
        s_ack  <= {s_ack[1:0], ac_ack_tog};
        s_rdy  <= {s_rdy[1:0], ac_ready};
        s_llc  <= {s_llc[1:0], llc_alive};
        s_bclk <= {s_bclk[1:0], bclk_alive};
    end
    reg [3:0] llc_to, bclk_to;               // 15 x 256 IFCLK (80 us at 48 MHz) without an edge = stopped
    wire      tick = uptime[7:0] == 8'd0;
    always @(posedge ifclk) begin
        llc_to  <= (s_llc[2]  != s_llc[1])  ? 4'hf : (tick && llc_to  != 0) ? llc_to  - 4'd1 : llc_to;
        bclk_to <= (s_bclk[2] != s_bclk[1]) ? 4'hf : (tick && bclk_to != 0) ? bclk_to - 4'd1 : bclk_to;
    end
    wire ac_busy = s_ack[2] != ac_req_tog;
    // synthesis translate_off
    initial begin llc_to = 0; bclk_to = 0; s_ack = 0; s_rdy = 0; s_llc = 0; s_bclk = 0; on = 0; end
    // synthesis translate_on

    always @(*) begin
        case (ptr)
        8'h20: img_rd = r_mode;              // 21-2f are write-only (saves the read mux)
        8'h30: img_rd = {4'd0, llc_to != 0, bclk_to != 0, ac_busy, s_rdy[2]};
        8'h31: img_rd = ac_rdata[7:0];
        8'h32: img_rd = ac_rdata[15:8];
        8'h33: img_rd = {4'd0, AW_V[3:0]};
        8'h34: img_rd = cdc_max;             // LLC-domain register, quasi-static (read after the stream)
        8'h3d: img_rd = {5'd0, HAS_656 != 0, HAS_RAW != 0, HAS_GEN != 0};
        8'h3e: img_rd = coder_id;
        default: img_rd = 8'h00;
        endcase
    end
endmodule
