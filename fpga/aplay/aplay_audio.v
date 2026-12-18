// aplay_audio: the BIT_CLK side of aplay (docs/handoff/aplay-image.md section 3.4): AC-link
// controller (frame timing, SYNC, slot 0 tag, codec register commands in slots 1/2, PCM out in slots
// 3/4) and the sample player against the running sample counter S.
//
// AC-link timing as fpga/rawcap's ac97_link (proven on the 700 with codec register reads/writes):
// 256-bit frames at 48 kHz; SYNC and SDATA_OUT change on the rising edge, SDATA_IN is sampled on the
// falling edge; slot 0 bit 15 is the bit after the rising edge that raises SYNC.
//
// Player: the FIFO (aplay_afifo, read side here) holds header words {1, first index} and sample words
// {0, R16, L16}. N = index of the sample at the head. Continuously (outside the frame-start cycle):
// a header sets N and is popped; a sample with N < S (late) is popped and counted as discarded. At
// the frame start: a sample with N = S is played (popped), anything else gives silence (counted). S
// counts the frames that take a sample (all frames; with `slotreq` only those the codec requested).
module aplay_audio #(
    parameter integer TW = 24,            // sample counter width (indices compared modulo 2^TW)
    parameter integer CW = 16             // event counter width
) (
    input  wire        bitclk,
    // from IFCLK / LLC (unsynchronised)
    input  wire        link_a,            // AC-link on
    input  wire        flush_a,
    input  wire        tl0_tog_a,         // toggles at TL 0 (aplay_video)
    input  wire        playing_a,         // the video timeline runs
    input  wire        flash_a,
    input  wire [1:0]  asrc,              // 0 host, 1 tone, 2 beep on flash, 3 silence
    input  wire        slotreq_en,
    input  wire        cmd_tog_a,
    input  wire        cmd_rw,
    input  wire [6:0]  cmd_idx,
    input  wire [15:0] cmd_data,
    input  wire        snap_req_a,
    // FIFO read side
    input  wire        f_empty,
    input  wire [32:0] f_q,
    output wire        f_pop,
    // AC-link pins
    output reg         sync,
    output reg         sdo,
    input  wire        sdi,
    // to IFCLK
    output reg         ack_tog,
    output reg  [15:0] rd_data,
    output reg         codec_ready,
    output reg         snap_ack,
    output reg  [TW-1:0] h_s,
    output reg  [CW-1:0] h_sil, h_disc
);
    reg [1:0] s_link, s_flush, s_tl0, s_play, s_flash, s_cmd, s_snap;
    always @(posedge bitclk) begin
        s_link <= {s_link[0], link_a}; s_flush <= {s_flush[0], flush_a}; s_tl0 <= {s_tl0[0], tl0_tog_a};
        s_play <= {s_play[0], playing_a}; s_flash <= {s_flash[0], flash_a}; s_cmd <= {s_cmd[0], cmd_tog_a};
        s_snap <= {s_snap[0], snap_req_a};
    end
    wire link = s_link[1];
    wire flush = s_flush[1];

    // ------------------------------------------------------------ frame counter, command state
    reg  [7:0]  bc;
    wire [7:0]  c_n = bc + 8'd1;
    wire [7:0]  p   = bc;
    wire        fstart = (c_n == 8'd0);   // the edge that starts a frame (SYNC rises)
    reg         cact, crw, waiting, seen;
    reg  [6:0]  cidx;
    reg  [15:0] cdat;
    reg  [3:0]  wait_frames;
    reg  [15:0] sl, sr;                   // PCM of the current frame
    reg         pv;                       // slots 3/4 valid in the current frame
    wire [15:0] tag = {1'b1, cact, cact & ~crw, pv, pv, 11'd0};
    wire [19:0] s1  = {crw, cidx, 12'd0};
    wire [19:0] s2  = {cdat, 4'd0};
    wire [19:0] s3  = {sl, 4'd0};
    wire [19:0] s4  = {sr, 4'd0};
    wire        obit = (p < 8'd16) ? tag[4'd15 - p[3:0]] :
                       (p < 8'd36) ? s1[8'd35 - p] :
                       (p < 8'd56) ? s2[8'd55 - p] :
                       (p < 8'd76) ? s3[8'd75 - p] :
                       (p < 8'd96) ? s4[8'd95 - p] : 1'b0;

    reg       din;
    reg [7:0] dpos;
    always @(negedge bitclk) begin din <= sdi; dpos <= bc - 8'd1; end
    reg [59:0] fin;                       // SDATA_IN slots 0-2 (60 bits)
    reg        parse, last95, req_next;

    // ------------------------------------------------------------ player state
    reg [TW-1:0] S, N;
    reg [CW-1:0] c_sil, c_disc;
    reg        nv, aplay_on, tl0_seen;
    reg [5:0]  tone;
    wire       hdr  = f_q[32];
    wire [TW-1:0] dN = N - S;
    wire       want = !(slotreq_en) || req_next;      // this frame takes a sample
    wire       host = (asrc == 2'd0);
    wire       bg_pop = aplay_on && host && !fstart && !f_empty && (hdr || !nv || dN[TW-1]);
    wire       fs_play = aplay_on && host && fstart && want && !f_empty && !hdr && nv && dN == 0;
    assign f_pop = bg_pop || fs_play;

    always @(posedge bitclk) begin
        bc   <= c_n;
        sync <= link && (c_n < 8'd16);
        sdo  <= link && (c_n != 8'd0) && obit;

        if (fstart) begin
            // command (as rawcap)
            if (cact) begin
                cact <= 1'b0;
                if (!crw) ack_tog <= seen;
                else begin waiting <= 1'b1; wait_frames <= 4'd8; end
            end else if (s_cmd[1] != seen && !waiting && link) begin
                seen <= s_cmd[1];
                cact <= 1'b1; crw <= cmd_rw; cidx <= cmd_idx; cdat <= cmd_data;
            end else if (waiting) begin
                wait_frames <= wait_frames - 4'd1;
                if (wait_frames == 4'd0) begin waiting <= 1'b0; ack_tog <= seen; end
            end
            // PCM of the frame that starts now
            pv <= link && want;
            tone <= (tone == 6'd47) ? 6'd0 : tone + 6'd1;
            sl <= 16'd0; sr <= 16'd0;
            if (asrc == 2'd1 || (asrc == 2'd2 && s_flash[1])) begin
                sl <= (tone < 6'd24) ? 16'h2000 : 16'he000; sr <= (tone < 6'd24) ? 16'h2000 : 16'he000;
            end else if (fs_play) begin
                sl <= f_q[15:0]; sr <= f_q[31:16];
            end
            if (aplay_on && host && want) begin
                if (fs_play) N <= N + 1'b1;
                else c_sil <= c_sil + 1'b1;
            end
            if (aplay_on && want) S <= S + 1'b1;
        end else if (bg_pop) begin
            if (hdr) begin N <= f_q[TW-1:0]; nv <= 1'b1; end
            else if (nv) begin N <= N + 1'b1; c_disc <= c_disc + 1'b1; end
        end

        // timeline start: S = 0 is the first frame that starts after TL 0 is seen here
        if (flush || !s_play[1]) begin
            aplay_on <= 1'b0; tl0_seen <= s_tl0[1]; S <= 0; nv <= 1'b0;
            if (flush) begin c_sil <= 0; c_disc <= 0; end
        end else if (s_tl0[1] != tl0_seen) begin
            tl0_seen <= s_tl0[1]; aplay_on <= 1'b1; S <= 0;
        end

        // SDATA_IN slots 0..4
        if (dpos < 8'd60) fin <= {fin[58:0], din};
        last95 <= dpos == 8'd59;
        parse  <= (dpos == 8'd59) && !last95;
        if (parse) begin
            // fin[59:44] slot 0, [43:24] slot 1, [23:4] slot 2
            codec_ready <= fin[59];
            req_next <= !fin[35];         // SLOTREQ slot 3 (slot 1 bit 11), active low
            if (waiting && fin[58] && fin[42:36] == cidx) begin
                rd_data <= fin[23:8]; waiting <= 1'b0; ack_tog <= seen;
            end
        end

        if (s_snap[1] != snap_ack) begin
            h_s <= S; h_sil <= c_sil; h_disc <= c_disc; snap_ack <= s_snap[1];
        end
    end

    // synthesis translate_off
    initial begin
        bc = 0; cact = 0; crw = 0; waiting = 0; seen = 0; ack_tog = 0; snap_ack = 0; sync = 0; sdo = 0;
        S = 0; N = 0; nv = 0; aplay_on = 0; tl0_seen = 0; c_sil = 0; c_disc = 0; tone = 0; pv = 0;
        s_link = 0; s_flush = 2'b11; s_tl0 = 0; s_play = 0; s_flash = 0; s_cmd = 0; s_snap = 0; req_next = 0;
        codec_ready = 0; dpos = 8'hff; last95 = 0; parse = 0; sl = 0; sr = 0;
    end
    // synthesis translate_on
endmodule
