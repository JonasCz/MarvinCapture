// rawcap: raw SAA7113 ADC samples (VIPB = 1) plus AC'97 audio over the FX2 slave FIFO, for the
// Pinnacle 700-USB (EP1C3T144C8). Stream format and registers: fpga/rawcap/README.md.
//
// Clock domains: ifclk (FX2 IFCLK 30 MHz: I2C slave, registers, packer, packetizer), llc (SAA7113
// line-locked 27 MHz: VPO sampling), ac_bitclk (EMP202 12.288 MHz: AC-link). Crossings: 2-FF
// synchronisers for levels, toggles for commands, gray code for the pair-time counter, dcfifo
// for the data.
//
// Safety: FD is driven only while a stream is enabled; SLRD/SLOE/FIFOADR are driven to their
// inactive levels (FX2 strobes active-high in the vendor firmware, see fpga-own-design.md);
// PKTEND (129) is not driven (the vendor capture image leaves it alone too); SCL is input only,
// SDA open drain; VPO, flags and SDATA_IN are inputs.

module rawcap (
    input  wire       ifclk,
    input  wire       llc,
    input  wire       ac_bitclk,
    inout  wire [7:0] fd,
    output reg        slrd,
    output reg        slwr,
    output reg        sloe,
    output reg  [1:0] fifoadr,
    input  wire       flaga,
    input  wire       flagb,
    input  wire       flagc,
    input  wire       flagd,
    input  wire [7:0] vpo,
    output wire       ac_sdata_out,
    input  wire       ac_sdata_in,
    output wire       ac_sync,
    input  wire       i2c_scl,
    inout  wire       i2c_sda
);

    localparam [7:0] DESIGN_ID = 8'h52;   // 'R'
    localparam [7:0] VERSION   = 8'h01;

    // ------------------------------------------------------------------ registers (ifclk)
    wire       i2c_sda_low;
    wire       rw_en;
    wire [7:0] rw_addr, rw_data, r_ptr;
    reg  [7:0] r_rd;

    reg  [7:0] r_ctrl;     // 02: b0 video, b1 audio, b2 test pattern
    reg  [7:0] r_fmt;      // 03: b1:0 depth (0 = 8, 1 = 7, 2 = 6 bits), b2 round, b3 decimate, b4 keep 2nd byte
    reg  [7:0] r_fifo;     // 04: b1:0 full flag (0 = B, 1 = A, 2 = C), b2 flag active-low, b3 strobes active-low
    reg  [6:0] r_acidx;    // 08
    reg  [15:0] r_acdat;   // 09 lo, 0a hi
    reg        ac_req_tog, ac_rw;

    assign i2c_sda = i2c_sda_low ? 1'b0 : 1'bz;

    i2c_slave #(.ADDR(7'h78)) u_i2c (
        .clk(ifclk), .scl_in(i2c_scl), .sda_in(i2c_sda), .sda_low(i2c_sda_low),
        .wr_en(rw_en), .wr_addr(rw_addr), .wr_data(rw_data), .ptr(r_ptr), .rd_data(r_rd));

    always @(posedge ifclk) begin
        if (rw_en) begin
            case (rw_addr)
            8'h02: r_ctrl  <= rw_data;
            8'h03: r_fmt   <= rw_data;
            8'h04: r_fifo  <= rw_data;
            8'h08: r_acidx <= rw_data[6:0];
            8'h09: r_acdat[7:0]  <= rw_data;
            8'h0a: r_acdat[15:8] <= rw_data;
            8'h0b: if (rw_data[1:0] != 2'b00) begin ac_rw <= rw_data[1]; ac_req_tog <= ~ac_req_tog; end
            default: ;
            endcase
        end
    end

    wire v_en = r_ctrl[0];
    wire a_en = r_ctrl[1];
    wire any_en = v_en | a_en;

    // ------------------------------------------------------------------ video, llc domain
    reg  [7:0] vpo_r;                          // IOE input register
    always @(posedge llc) vpo_r <= vpo;

    reg  [2:0] llc_ven_s, llc_tp_s;
    always @(posedge llc) begin
        llc_ven_s <= {llc_ven_s[1:0], v_en};
        llc_tp_s  <= {llc_tp_s[1:0], r_ctrl[2]};
    end
    wire llc_ven = llc_ven_s[2];
    wire llc_tp  = llc_tp_s[2];

    wire [10:0] v_wrusedw;
    reg         v_wr;
    reg  [17:0] v_wdata;
    reg         ph, pend;
    reg  [7:0]  s0, tpcnt, llc_free;
    reg  [15:0] dropc;
    reg  [31:0] vt, vt_gray;
    wire [7:0]  samp = llc_tp ? tpcnt : vpo_r;
    wire        room = v_wrusedw < 11'd2040;

    always @(posedge llc) begin
        llc_free <= llc_free + 8'd1;
        v_wr <= 1'b0;
        if (!llc_ven) begin
            ph <= 1'b0; pend <= 1'b0; dropc <= 16'd0; vt <= 32'd0; tpcnt <= 8'd0;
        end else begin
            tpcnt <= tpcnt + 8'd1;
            ph <= ~ph;
            if (!ph) begin
                s0 <= samp;
                if (pend && room) begin
                    v_wr <= 1'b1; v_wdata <= {2'b10, dropc}; pend <= 1'b0; dropc <= 16'd0;
                end
            end else begin
                vt <= vt + 32'd1;
                if (room && !pend) begin
                    v_wr <= 1'b1; v_wdata <= {2'b00, s0, samp};
                end else begin
                    pend <= 1'b1;
                    if (dropc != 16'hffff) dropc <= dropc + 16'd1;
                end
            end
        end
        vt_gray <= vt ^ (vt >> 1);
    end

    // ------------------------------------------------------------------ video fifo
    reg         v_aclr;
    wire [17:0] v_q;
    wire        v_empty;
    wire [10:0] v_rdusedw;
    wire        v_rd;

    always @(posedge ifclk) v_aclr <= ~v_en;

    dcfifo #(
        .intended_device_family("Cyclone"), .lpm_type("dcfifo"),
        .lpm_width(18), .lpm_numwords(2048), .lpm_widthu(11),
        .lpm_showahead("ON"), .overflow_checking("ON"), .underflow_checking("ON"),
        .use_eab("ON"), .add_ram_output_register("OFF"),
        .rdsync_delaypipe(4), .wrsync_delaypipe(4), .clocks_are_synchronized("FALSE")
    ) u_vfifo (
        .aclr(v_aclr), .wrclk(llc), .wrreq(v_wr), .data(v_wdata), .wrusedw(v_wrusedw), .wrfull(),
        .rdclk(ifclk), .rdreq(v_rd), .q(v_q), .rdempty(v_empty), .rdusedw(v_rdusedw), .rdfull(),
        .wrempty());

    // ------------------------------------------------------------------ sample source + packer (ifclk)
    wire [1:0] depth = r_fmt[1:0];
    wire       rnd   = r_fmt[2];
    wire       deci  = r_fmt[3];
    wire       dsel  = r_fmt[4];

    reg        idx;                 // which byte of the pair is next (no decimation)
    wire       v_marker = !v_empty && v_q[17];
    wire       v_have   = !v_empty && !v_q[17];
    wire [7:0] v_samp   = deci ? (dsel ? v_q[7:0] : v_q[15:8]) : (idx ? v_q[7:0] : v_q[15:8]);

    wire [3:0] w = (depth == 2'd1) ? 4'd7 : (depth == 2'd2) ? 4'd6 : 4'd8;
    wire [8:0] r7 = {1'b0, v_samp} + 9'd1;
    wire [8:0] r6 = {1'b0, v_samp} + 9'd2;
    wire [7:0] red = (depth == 2'd1) ? (rnd ? (r7[8] ? 8'd127 : {1'b0, r7[7:1]}) : {1'b0, v_samp[7:1]}) :
                     (depth == 2'd2) ? (rnd ? (r6[8] ? 8'd63  : {2'b0, r6[7:2]}) : {2'b0, v_samp[7:2]}) :
                     v_samp;

    reg  [23:0] acc;
    reg  [4:0]  nb;                 // valid bits in acc (right-aligned, oldest at the top)
    wire        byte_avail = nb >= 5'd8;
    wire [4:0]  bsh = nb - 5'd8;
    wire [7:0]  pk_byte = acc >> bsh;
    wire        take_byte;          // from the packetizer
    wire [4:0]  nb_after = nb - (take_byte ? 5'd8 : 5'd0);
    wire        take_samp = v_en && v_have && ({1'b0, nb_after} + {2'b0, w} <= 6'd24);
    assign      v_rd = v_marker || (take_samp && (deci || idx));

    wire [23:0] acc_sh = (w == 4'd7) ? {acc[16:0], 7'b0} : (w == 4'd6) ? {acc[17:0], 6'b0} : {acc[15:0], 8'b0};

    always @(posedge ifclk) begin
        if (!v_en) begin
            acc <= 24'd0; nb <= 5'd0; idx <= 1'b0;
        end else begin
            if (take_samp) begin
                acc <= acc_sh | {16'd0, red};
                nb  <= nb_after + {1'b0, w};
                if (!deci) idx <= ~idx;
            end else
                nb <= nb_after;
        end
    end

    // words per 504-byte packet: 4032 bits / (w * samples per word)
    wire [10:0] need = deci ? ((depth == 2'd1) ? 11'd576 : (depth == 2'd2) ? 11'd672 : 11'd504)
                            : ((depth == 2'd1) ? 11'd288 : (depth == 2'd2) ? 11'd336 : 11'd252);
    wire video_ready = v_en && (v_rdusedw >= need);

    // ------------------------------------------------------------------ audio fifo
    reg         a_aclr;
    wire [32:0] a_q;
    wire        a_empty;
    wire [7:0]  a_rdusedw, a_wrusedw;
    wire        a_wr;
    wire [32:0] a_wdata;
    reg         a_rd;
    always @(posedge ifclk) a_aclr <= ~a_en;

    dcfifo #(
        .intended_device_family("Cyclone"), .lpm_type("dcfifo"),
        .lpm_width(33), .lpm_numwords(256), .lpm_widthu(8),
        .lpm_showahead("ON"), .overflow_checking("ON"), .underflow_checking("ON"),
        .use_eab("ON"), .add_ram_output_register("OFF"),
        .rdsync_delaypipe(4), .wrsync_delaypipe(4), .clocks_are_synchronized("FALSE")
    ) u_afifo (
        .aclr(a_aclr), .wrclk(ac_bitclk), .wrreq(a_wr), .data(a_wdata), .wrusedw(a_wrusedw), .wrfull(),
        .rdclk(ifclk), .rdreq(a_rd), .q(a_q), .rdempty(a_empty), .rdusedw(a_rdusedw), .rdfull(),
        .wrempty());

    wire audio_ready = a_en && !a_empty && (a_rdusedw >= 8'd126);

    // ------------------------------------------------------------------ AC'97 (bitclk)
    wire        ac_ack_tog, ac_ready, ac_ovf;
    wire [15:0] ac_rdata;
    ac97_link u_ac97 (
        .bitclk(ac_bitclk), .sync(ac_sync), .sdo(ac_sdata_out), .sdi(ac_sdata_in),
        .a_en_in(a_en), .vt_gray_in(vt_gray),
        .cmd_tog_in(ac_req_tog), .cmd_rw(ac_rw), .cmd_idx(r_acidx), .cmd_data(r_acdat),
        .ack_tog(ac_ack_tog), .rd_data(ac_rdata), .codec_ready(ac_ready),
        .fifo_wr(a_wr), .fifo_data(a_wdata), .fifo_usedw(a_wrusedw), .ovf(ac_ovf));

    // ------------------------------------------------------------------ status syncs (ifclk)
    reg [2:0] s_ack, s_rdy, s_aovf, s_llc, s_bclk;
    reg [7:0] bclk_free;
    always @(posedge ac_bitclk) bclk_free <= bclk_free + 8'd1;
    always @(posedge ifclk) begin
        s_ack  <= {s_ack[1:0], ac_ack_tog};
        s_rdy  <= {s_rdy[1:0], ac_ready};
        s_aovf <= {s_aovf[1:0], ac_ovf};
        s_llc  <= {s_llc[1:0], llc_free[7]};
        s_bclk <= {s_bclk[1:0], bclk_free[7]};
    end
    reg [11:0] llc_to, bclk_to;     // ~136 us without an edge = clock dead
    always @(posedge ifclk) begin
        llc_to  <= (s_llc[2]  != s_llc[1])  ? 12'hfff : (llc_to  != 0 ? llc_to  - 12'd1 : 12'd0);
        bclk_to <= (s_bclk[2] != s_bclk[1]) ? 12'hfff : (bclk_to != 0 ? bclk_to - 12'd1 : 12'd0);
    end
    wire ac_busy = s_ack[2] != ac_req_tog;

    // ------------------------------------------------------------------ packetizer (ifclk)
    localparam P_IDLE = 3'd0, P_HDR = 3'd1, P_VPAY = 3'd2, P_APAY = 3'd3, P_COOL = 3'd4;
    reg  [2:0]  pst;
    reg  [9:0]  pcnt;
    reg  [63:0] hdr;
    reg  [31:0] seq, aw, vdrop_total;
    reg  [15:0] drop_acc;
    reg         vdrop_flag, aerr;
    reg  [1:0]  bi;
    reg         is_audio;
    reg         we;              // FSM write enable (one stage before the pins)
    reg  [7:0]  fdo;
    reg  [3:0]  cool;
    reg         full_r, fd_oe;
    reg  [7:0]  fd_out;

    wire flag_sel = (r_fifo[1:0] == 2'd1) ? flaga : (r_fifo[1:0] == 2'd2) ? flagc : flagb;
    always @(posedge ifclk) full_r <= flag_sel ^ r_fifo[2];

    assign take_byte = (pst == P_VPAY) && byte_avail;

    wire [15:0] marker_val = v_marker ? v_q[15:0] : 16'd0;
    wire        hdr_latch  = (pst == P_IDLE) && any_en && !full_r && !audio_ready && video_ready;
    // drops up to now (for this header); the accumulator restarts after a video header
    wire [16:0] drop_sum   = {1'b0, drop_acc} + {1'b0, marker_val};
    wire [15:0] drop_sat   = drop_sum[16] ? 16'hffff : drop_sum[15:0];

    always @(posedge ifclk) begin
        we <= 1'b0;
        a_rd <= 1'b0;
        if (!v_en) begin
            drop_acc <= 16'd0; vdrop_flag <= 1'b0; vdrop_total <= 32'd0;
        end else begin
            drop_acc <= hdr_latch ? 16'd0 : drop_sat;
            if (v_marker) begin
                vdrop_flag <= 1'b1;
                vdrop_total <= vdrop_total + {16'd0, v_q[15:0]};
            end
        end
        if (!any_en) begin
            pst <= P_IDLE; seq <= 32'd0; aerr <= 1'b0;
        end else case (pst)
        P_IDLE:
            if (!full_r && audio_ready) begin
                hdr <= {8'h41, {s_aovf[2], 1'b0, r_fmt[5:0]}, seq[7:0], seq[15:8], seq[23:16], seq[31:24], 8'd125, 8'd0};
                seq <= seq + 32'd1; is_audio <= 1'b1; pcnt <= 10'd0; pst <= P_HDR;
            end else if (!full_r && video_ready) begin
                hdr <= {8'h56, {s_aovf[2], vdrop_flag | v_marker, r_fmt[5:0]}, seq[7:0], seq[15:8], seq[23:16], seq[31:24],
                        drop_sat[7:0], drop_sat[15:8]};
                vdrop_flag <= 1'b0;
                seq <= seq + 32'd1; is_audio <= 1'b0; pcnt <= 10'd0; pst <= P_HDR;
            end
        P_HDR: begin
            we <= 1'b1; fdo <= hdr[63:56]; hdr <= {hdr[55:0], 8'h00};
            pcnt <= pcnt + 10'd1;
            if (pcnt == 10'd7) begin pcnt <= 10'd0; bi <= 2'd0; pst <= is_audio ? P_APAY : P_VPAY; end
        end
        P_VPAY:
            if (byte_avail) begin
                we <= 1'b1; fdo <= pk_byte; pcnt <= pcnt + 10'd1;
                if (pcnt == 10'd503) begin pst <= P_COOL; cool <= 4'd8; end
            end
        P_APAY:
            if (bi == 2'd0) begin
                if (!a_empty) begin
                    a_rd <= 1'b1;
                    if (pcnt == 10'd0 && !a_q[32]) aerr <= 1'b1;
                    aw <= a_q[31:0]; fdo <= a_q[7:0]; we <= 1'b1; bi <= 2'd1; pcnt <= pcnt + 10'd1;
                end
            end else begin
                we <= 1'b1; fdo <= (bi == 2'd1) ? aw[15:8] : (bi == 2'd2) ? aw[23:16] : aw[31:24];
                bi <= bi + 2'd1; pcnt <= pcnt + 10'd1;
                if (pcnt == 10'd503) begin pst <= P_COOL; cool <= 4'd8; end
            end
        P_COOL: begin
            cool <= cool - 4'd1;
            if (cool == 4'd1) pst <= P_IDLE;
        end
        default: pst <= P_IDLE;
        endcase
    end

    // a_rd above is registered: the fifo sees it one cycle late, so P_APAY reads a word only every 4
    // cycles (bi) and the read lands before the next bi == 0. The same q is not seen twice.

    // pin stage
    always @(posedge ifclk) begin
        fd_oe    <= any_en;
        fd_out   <= fdo;
        slwr     <= we ^ r_fifo[3];
        slrd     <= r_fifo[3];
        sloe     <= r_fifo[3];
        fifoadr  <= 2'b00;
    end
    assign fd = fd_oe ? fd_out : 8'bzzzzzzzz;

    // ------------------------------------------------------------------ register read mux
    always @(*) begin
        case (r_ptr)
        8'h00: r_rd = DESIGN_ID;
        8'h01: r_rd = VERSION;
        8'h02: r_rd = r_ctrl;
        8'h03: r_rd = r_fmt;
        8'h04: r_rd = r_fifo;
        8'h05: r_rd = {bclk_to != 0, llc_to != 0, s_aovf[2], aerr, flagd, flagc, flagb, flaga};
        8'h06: r_rd = {6'd0, ac_busy, s_rdy[2]};
        8'h08: r_rd = {1'b0, r_acidx};
        8'h09: r_rd = r_acdat[7:0];
        8'h0a: r_rd = r_acdat[15:8];
        8'h0c: r_rd = ac_rdata[7:0];
        8'h0d: r_rd = ac_rdata[15:8];
        8'h10: r_rd = vdrop_total[7:0];
        8'h11: r_rd = vdrop_total[15:8];
        8'h12: r_rd = vdrop_total[23:16];
        8'h13: r_rd = vdrop_total[31:24];
        8'h14: r_rd = seq[7:0];
        8'h15: r_rd = seq[15:8];
        8'h16: r_rd = seq[23:16];
        8'h17: r_rd = seq[31:24];
        8'h18: r_rd = {5'd0, v_rdusedw[10:8]};
        8'h19: r_rd = v_rdusedw[7:0];
        default: r_rd = 8'h00;
        endcase
    end

endmodule

// ====================================================================== I2C slave
// Register pointer = first byte written, auto-increment. SCL input only, SDA pulled low only.
module i2c_slave #(parameter [6:0] ADDR = 7'h78) (
    input  wire       clk,
    input  wire       scl_in,
    input  wire       sda_in,
    output reg        sda_low,
    output reg        wr_en,
    output reg  [7:0] wr_addr,
    output reg  [7:0] wr_data,
    output reg  [7:0] ptr,
    input  wire [7:0] rd_data
);
    reg [2:0] scl_s, sda_s;
    reg [3:0] scl_h, sda_h;
    reg       scl, sda, scl_d, sda_d;
    always @(posedge clk) begin
        scl_s <= {scl_s[1:0], scl_in};
        sda_s <= {sda_s[1:0], sda_in};
        scl_h <= {scl_h[2:0], scl_s[2]};
        sda_h <= {sda_h[2:0], sda_s[2]};
        if (scl_h == 4'hf) scl <= 1'b1; else if (scl_h == 4'h0) scl <= 1'b0;
        if (sda_h == 4'hf) sda <= 1'b1; else if (sda_h == 4'h0) sda <= 1'b0;
        scl_d <= scl;
        sda_d <= sda;
    end
    wire start = scl && scl_d && sda_d && !sda;
    wire stop  = scl && scl_d && !sda_d && sda;
    wire rise  = scl && !scl_d;
    wire fall  = !scl && scl_d;

    localparam S_IDLE = 3'd0, S_ADDR = 3'd1, S_AACK = 3'd2, S_WR = 3'd3, S_WACK = 3'd4, S_RD = 3'd5, S_RACK = 3'd6;
    reg [2:0] st;
    reg [3:0] bc;
    reg [7:0] sr, tx;
    reg       rw, first, mack;

    always @(posedge clk) begin
        wr_en <= 1'b0;
        if (start) begin
            st <= S_ADDR; bc <= 4'd0; sda_low <= 1'b0;
        end else if (stop) begin
            st <= S_IDLE; sda_low <= 1'b0;
        end else case (st)
        S_ADDR:
            if (rise) begin sr <= {sr[6:0], sda}; bc <= bc + 4'd1; end
            else if (fall && bc == 4'd8) begin
                if (sr[7:1] == ADDR) begin sda_low <= 1'b1; rw <= sr[0]; st <= S_AACK; end
                else st <= S_IDLE;
            end
        S_AACK:
            if (fall) begin
                bc <= 4'd0;
                if (rw) begin tx <= rd_data; sda_low <= ~rd_data[7]; st <= S_RD; end
                else begin sda_low <= 1'b0; first <= 1'b1; st <= S_WR; end
            end
        S_WR:
            if (rise) begin sr <= {sr[6:0], sda}; bc <= bc + 4'd1; end
            else if (fall && bc == 4'd8) begin
                sda_low <= 1'b1; st <= S_WACK;
                if (first) begin ptr <= sr; first <= 1'b0; end
                else begin wr_en <= 1'b1; wr_addr <= ptr; wr_data <= sr; ptr <= ptr + 8'd1; end
            end
        S_WACK:
            if (fall) begin sda_low <= 1'b0; bc <= 4'd0; st <= S_WR; end
        S_RD:
            if (fall) begin
                bc <= bc + 4'd1;
                if (bc == 4'd7) begin sda_low <= 1'b0; ptr <= ptr + 8'd1; st <= S_RACK; end
                else sda_low <= ~tx[3'd6 - bc[2:0]];
            end
        S_RACK:
            if (rise) mack <= ~sda;
            else if (fall) begin
                if (mack) begin tx <= rd_data; sda_low <= ~rd_data[7]; bc <= 4'd0; st <= S_RD; end
                else st <= S_IDLE;
            end
        default: st <= S_IDLE;
        endcase
    end
endmodule

// ====================================================================== AC'97 link controller
// 256-bit frames at 48 kHz. SYNC and SDATA_OUT change on the rising edge, SDATA_IN is sampled on
// the falling edge; slot 0 bit 15 is the bit after the rising edge that raises SYNC (AC'97 2.x).
// PCM in: slots 3/4, top 16 of 20 bits. One command (slot 1/2) per request toggle.
// Audio fifo entries: {1, ts} before every 125th frame (ts = video pair time), else {0, R, L}.
module ac97_link (
    input  wire        bitclk,
    output reg         sync,
    output reg         sdo,
    input  wire        sdi,
    input  wire        a_en_in,
    input  wire [31:0] vt_gray_in,
    input  wire        cmd_tog_in,
    input  wire        cmd_rw,
    input  wire [6:0]  cmd_idx,
    input  wire [15:0] cmd_data,
    output reg         ack_tog,
    output reg  [15:0] rd_data,
    output reg         codec_ready,
    output reg         fifo_wr,
    output reg  [32:0] fifo_data,
    input  wire [7:0]  fifo_usedw,
    output reg         ovf
);
    reg [7:0] bc;                       // bit index of the frame, updated on the rising edge
    reg [2:0] en_s, tog_s;
    reg [31:0] vg1, vg2;
    always @(posedge bitclk) begin
        en_s  <= {en_s[1:0], a_en_in};
        tog_s <= {tog_s[1:0], cmd_tog_in};
        vg1 <= vt_gray_in; vg2 <= vg1;
    end
    wire a_en = en_s[2];

    // gray -> binary
    reg [31:0] ts;
    integer k;
    always @(*) begin
        ts[31] = vg2[31];
        for (k = 30; k >= 0; k = k - 1) ts[k] = ts[k + 1] ^ vg2[k];
    end

    // command state
    reg        cact, crw, waiting;
    reg  [6:0] cidx;
    reg  [15:0] cdat;
    reg  [3:0] wait_frames;
    reg        seen;

    wire [7:0]  c_n = bc + 8'd1;
    wire [7:0]  p   = c_n - 8'd1;       // = bc: bit driven at this edge
    wire [15:0] tag = {1'b1, cact, cact & ~crw, 13'd0};
    wire [19:0] s1  = {crw, cidx, 12'd0};
    wire [19:0] s2  = {cdat, 4'd0};
    wire        obit = (p < 8'd16) ? tag[4'd15 - p[3:0]] :
                       (p < 8'd36) ? s1[8'd35 - p] :
                       (p < 8'd56) ? s2[8'd55 - p] : 1'b0;

    // input capture on the falling edge
    reg       din;
    reg [7:0] dpos;
    always @(negedge bitclk) begin
        din  <= sdi;
        dpos <= bc - 8'd1;              // bit index of what SDATA_IN carries now
    end

    reg [95:0] fin;
    reg        parse, last_dpos95;
    reg [6:0]  fcnt;                   // frames in the current group of 125
    reg        group_ok, pend_s;
    reg [31:0] pend_word;

    always @(posedge bitclk) begin
        bc   <= c_n;
        sync <= c_n < 8'd16;
        sdo  <= (c_n == 8'd0) ? 1'b0 : obit;

        // frame start: take a new command
        if (c_n == 8'd0) begin
            if (cact) begin
                cact <= 1'b0;
                if (!crw) ack_tog <= seen;
                else begin waiting <= 1'b1; wait_frames <= 4'd8; end
            end else if (tog_s[2] != seen && !waiting) begin
                seen <= tog_s[2];
                cact <= 1'b1; crw <= cmd_rw; cidx <= cmd_idx; cdat <= cmd_data;
            end else if (waiting) begin
                wait_frames <= wait_frames - 4'd1;
                if (wait_frames == 4'd0) begin waiting <= 1'b0; ack_tog <= seen; end
            end
        end

        // shift in slots 0..4 (96 bits)
        if (dpos < 8'd96) fin <= {fin[94:0], din};
        last_dpos95 <= dpos == 8'd95;
        parse <= (dpos == 8'd95) && !last_dpos95;

        fifo_wr <= 1'b0;
        if (pend_s) begin
            fifo_wr <= 1'b1; fifo_data <= {1'b0, pend_word}; pend_s <= 1'b0;
        end
        if (parse) begin
            // fin[95:80] slot 0, [79:60] slot 1, [59:40] slot 2, [39:20] slot 3, [19:0] slot 4
            codec_ready <= fin[95];
            if (waiting && fin[94] && fin[78:72] == cidx) begin
                rd_data <= fin[59:44]; waiting <= 1'b0; ack_tog <= seen;
            end
            if (!a_en) begin
                fcnt <= 7'd0; group_ok <= 1'b0;
            end else if (fin[92] && fin[91]) begin
                if (fcnt == 7'd0) begin
                    group_ok <= fifo_usedw < 8'd120;
                    if (fifo_usedw < 8'd120) begin
                        fifo_wr <= 1'b1; fifo_data <= {1'b1, ts};
                        pend_s <= 1'b1; pend_word <= {fin[19:4], fin[39:24]};
                    end else ovf <= 1'b1;
                end else if (group_ok) begin
                    fifo_wr <= 1'b1; fifo_data <= {1'b0, fin[19:4], fin[39:24]};
                end
                fcnt <= (fcnt == 7'd124) ? 7'd0 : fcnt + 7'd1;
            end
        end
        if (!a_en) ovf <= 1'b0;
    end
endmodule
