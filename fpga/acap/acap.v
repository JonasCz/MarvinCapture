// acap: analog capture image (design id 2) for the Pinnacle 500/700/510/710-USB (EP1C3T144C8).
// BT.656 line records or raw samples, plus AC'97 audio, in the common packet format.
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
    parameter integer AW_V     = 11,       // video stream FIFO: 2^AW_V bytes (11 = 4 M4K; keep <= 11, see pkt_in avail_b)
    parameter integer AW_A     = 10,       // audio stream FIFO (10 = 2 M4K)
    parameter integer CDC_AW   = 8,        // LLC -> IFCLK FIFO: 2^CDC_AW x 18 (8 = 1 M4K)
    parameter integer HAS_GEN  = 0,        // BT.656 test generator (~150 LEs; doesn't fit with raw: build.sh gen)
    parameter integer HAS_RAW  = 1,        // raw mode (rawcap)
    parameter integer IFCLK_HZ = 48000000  // our FX2 firmware (owner, 2026-12-18); 30000000 = vendor firmware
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
    localparam [3:0] DESIGN_ID = 4'h2;
    localparam [7:0] HDL_REV   = 8'h01;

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
    wire [1:0] p_drop;
    reg  [7:0] img_rd;
    assign i2c_sda = sda_low ? 1'b0 : 1'bz;
    assign pktend = 1'b0;

    regs_common #(.DESIGN_ID({4'd0, DESIGN_ID}), .HDL_REV(HDL_REV)) u_regs (
        .clk(ifclk), .rst(rst), .scl_in(i2c_scl), .sda_in(i2c_sda), .sda_low(sda_low),
        .ctrl(ctrl), .pa3(fx2_pa3), .stream_en(stream_en), .fx2cfg(fx2cfg), .tlen(tlen), .trate(trate),
        .flags({flagd, flagc, flagb, flaga}),
        .pkt_pulse(pkt_sent), .pkt_ep6(pkt_ep), .drop_n({2'd0, p_drop[0]} + {2'd0, p_drop[1]}), .uptime(uptime),
        .img_wr(img_wr), .img_addr(img_addr), .img_wdata(img_wdata), .img_rd_data(img_rd),
        .ptr(ptr), .rd_stb(rd_stb), .ptr_wr(ptr_wr));

    // ------------------------------------------------------------------ image registers
    reg [7:0]  r_mode;
    reg [10:0] r_line, r_seg, r_wfirst, r_wlast;
    reg [2:0]  r_wflags;
    reg [7:0]  r_nblk, r_chunk;
    reg [6:0]  r_acidx;
    reg [15:0] r_acdat;
    reg        ac_req_tog, ac_rw;
    always @(posedge ifclk) begin
        if (rst) begin
            r_mode <= 8'h00; r_line <= 11'd1440; r_seg <= 11'd720; r_wfirst <= 11'd0; r_wlast <= 11'd2046;
            r_wflags <= 3'd0; r_nblk <= 8'd120; r_chunk <= 8'd40; ac_req_tog <= 1'b0; ac_rw <= 1'b0;
        end else if (img_wr) begin
            case (img_addr)
            8'h20: r_mode <= img_wdata;
            8'h21: r_line[7:0] <= img_wdata;
            8'h22: r_line[10:8] <= img_wdata[2:0];
            8'h23: r_seg[7:0] <= img_wdata;
            8'h24: r_seg[10:8] <= img_wdata[2:0];
            8'h25: r_wfirst[7:0] <= img_wdata;
            8'h26: r_wfirst[10:8] <= img_wdata[2:0];
            8'h27: r_wlast[7:0] <= img_wdata;
            8'h28: r_wlast[10:8] <= img_wdata[2:0];
            8'h29: r_wflags <= img_wdata[2:0];
            8'h2a: r_nblk <= img_wdata;
            8'h2b: r_chunk <= img_wdata;
            8'h2c: r_acidx <= img_wdata[6:0];
            8'h2d: r_acdat[7:0] <= img_wdata;
            8'h2e: r_acdat[15:8] <= img_wdata;
            8'h2f: if (img_wdata[1:0] != 2'b00) begin ac_rw <= img_wdata[1]; ac_req_tog <= ~ac_req_tog; end
            default: ;
            endcase
        end
    end
    // a feature left out by parameter becomes a constant 0 here and synthesis removes its logic
    wire m_raw = r_mode[0] && HAS_RAW != 0, m_test = (r_mode[1] | ctrl[1]) && HAS_GEN != 0,
         m_ntsc = r_mode[2], m_deci = r_mode[3] && HAS_RAW != 0, m_keep2 = r_mode[4] && HAS_RAW != 0;

    reg v_on, a_on;                          // registered: v_on also drives the LLC side's async reset
    always @(posedge ifclk) begin
        v_on <= stream_en && !r_mode[5];
        a_on <= stream_en && !r_mode[6];
    end

    // ------------------------------------------------------------------ LLC side
    reg  [7:0] vpo_r;                        // IOE input register
    always @(posedge llc) vpo_r <= vpo;

    wire        cdc_we, cdc_wrst;
    wire [17:0] cdc_wd, cdc_q;
    wire [CDC_AW:0] cdc_used;
    wire        cdc_empty, cdc_rd;
    wire [15:0] vt_gray;
    wire        llc_alive;

    acap_llc #(.CDC_AW(CDC_AW)) u_llc (
        .clk(llc), .arst(!v_on), .vpo(vpo_r),
        .m_raw(m_raw), .m_test(m_test), .m_ntsc(m_ntsc), .m_deci(m_deci), .m_keep2(m_keep2),
        .w_en(cdc_we), .w_data(cdc_wd), .w_used(cdc_used), .w_rst(cdc_wrst),
        .vt_gray(vt_gray), .alive(llc_alive));

    afifo #(.AW(CDC_AW), .W(18)) u_cdc (
        .wclk(llc), .wr_arst(!v_on), .wr_en(cdc_we), .wr_data(cdc_wd), .wr_used(cdc_used), .wr_rst_o(cdc_wrst),
        .rclk(ifclk), .rd_clr(!v_on), .rd_en(cdc_rd), .rd_q(cdc_q), .rd_empty(cdc_empty));

    // ------------------------------------------------------------------ video producer + coder
    wire        u_start, u_ok, u_en, u_commit, u_abort, s_seg, s_last;
    wire [12:0] u_len;
    wire [7:0]  u_data;
    wire [3:0]  s_idx;
    wire [7:0]  coder_id;

    acap_vprod u_vp (
        .clk(ifclk), .clr(!v_on),
        .raw(m_raw), .deci(m_deci), .keep2(m_keep2), .test(m_test),
        .line_len(r_line), .seg_len(r_seg), .win_first(r_wfirst), .win_last(r_wlast), .win_flags(r_wflags),
        .raw_chunk16(r_chunk), .uptime(uptime),
        .f_q(cdc_q), .f_empty(cdc_empty), .f_rd(cdc_rd),
        .p_start(u_start), .p_len(u_len), .p_ok(u_ok), .p_en(u_en), .p_data(u_data),
        .p_commit(u_commit), .p_abort(u_abort),
        .s_seg(s_seg), .s_idx(s_idx), .s_last(s_last));

    wire        v_start, v_en, v_commit, v_abort;
    wire [12:0] v_len;
    wire [7:0]  v_data;
    wire [1:0]  p_ok;
    acap_coder u_coder (
        .clk(ifclk), .clr(!v_on), .raw(m_raw), .test(m_test),
        .u_start(u_start), .u_len(u_len), .u_ok(u_ok), .u_en(u_en), .u_data(u_data),
        .u_commit(u_commit), .u_abort(u_abort), .s_seg(s_seg), .s_idx(s_idx), .s_last(s_last),
        .d_start(v_start), .d_len(v_len), .d_ok(p_ok[1]), .d_en(v_en), .d_data(v_data),
        .d_commit(v_commit), .d_abort(v_abort), .id(coder_id));

    // ------------------------------------------------------------------ audio
    wire        ac_ack_tog, ac_ready, smp_tog, smp_ok, smp_rdy;
    wire [15:0] ac_rdata, smp_l, smp_r;
    wire [15:0] smp_vt;
    wire        bclk_alive;
    ac97_cap u_ac97 (
        .bitclk(ac_bitclk), .sync(ac_sync), .sdo(ac_sdata_out), .sdi(ac_sdata_in), .vt_gray_in(vt_gray),
        .cmd_tog_in(ac_req_tog), .cmd_rw(ac_rw), .cmd_idx(r_acidx), .cmd_data(r_acdat),
        .ack_tog(ac_ack_tog), .rd_data(ac_rdata), .codec_ready(ac_ready),
        .smp_tog(smp_tog), .smp_l(smp_l), .smp_r(smp_r), .smp_ok(smp_ok), .smp_rdy(smp_rdy), .smp_vt(smp_vt), .alive(bclk_alive));

    wire        a_start, a_en, a_commit;
    wire [12:0] a_len;
    wire [7:0]  a_data;
    acap_aprod u_ap (
        .clk(ifclk), .clr(!a_on), .nblk(r_nblk), .uptime(uptime),
        .smp_tog(smp_tog), .smp_l(smp_l), .smp_r(smp_r), .smp_ok(smp_ok), .smp_rdy(smp_rdy), .smp_vt(smp_vt),
        .p_start(a_start), .p_len(a_len), .p_ok(p_ok[0]), .p_en(a_en), .p_data(a_data), .p_commit(a_commit));

    // ------------------------------------------------------------------ packetizer
    wire [7:0] fd_out;
    wire       fd_oe;
    pkt_in #(.N(2), .STYPES(8'h34), .AWS({AW_V[3:0], AW_A[3:0]}), .DESIGN_ID(DESIGN_ID),
             .FLUSH(IFCLK_HZ / 1000)) u_pkt (
        .clk(ifclk), .rst(rst), .en(stream_en),
        .flag_sel(fx2cfg[1:0]), .single_ep(fx2cfg[4]), .adr_force(1'b0), .adr_val(2'b00),
        .flaga(flaga), .flagb(flagb), .flagc(flagc),
        .fd_out(fd_out), .fd_oe(fd_oe), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .p_start({v_start, a_start}), .p_len({v_len, a_len}), .p_ok(p_ok), .p_en({v_en, a_en}),
        .p_data({v_data, a_data}), .p_commit({v_commit, a_commit}), .p_abort({v_abort, 1'b0}),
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
    initial begin llc_to = 0; bclk_to = 0; s_ack = 0; s_rdy = 0; s_llc = 0; s_bclk = 0;
                  v_on = 0; a_on = 0; end
    // synthesis translate_on

    always @(*) begin
        case (ptr)
        8'h20: img_rd = r_mode;              // 21-2f are write-only (saves the read mux)
        8'h30: img_rd = {4'd0, llc_to != 0, bclk_to != 0, ac_busy, s_rdy[2]};
        8'h31: img_rd = ac_rdata[7:0];
        8'h32: img_rd = ac_rdata[15:8];
        8'h33: img_rd = {AW_A[3:0], AW_V[3:0]};
        8'h3d: img_rd = {6'd0, HAS_RAW != 0, HAS_GEN != 0};
        8'h3e: img_rd = coder_id;
        default: img_rd = 8'h00;
        endcase
    end
endmodule
