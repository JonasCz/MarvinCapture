// aplay_video: the LLC side of aplay (docs/reference/fpga-aplay.md#video-timeline): BT.656 raster
// generator (PAL 625 / NTSC 525), test patterns, the line player over NSLOT line slots in M4K
// (written by the IFCLK side), the pixel-bus output stage, and the LLC counters with their snapshot.
//
// Clock-domain inputs from IFCLK: every cfg_* is quasi-static (changed only while stopped) and
// sampled directly; single bits (run, flush, pixoe, snap_req, wt[]) go through 2 FFs here. The slot
// tags/lengths (tag_*, len_*) are IFCLK registers that only change while their slot is empty, and
// are read here only while it is full (wt[k] != rt[k] after synchronisation), so they are stable.
// (A coded line's length is written on the same IFCLK edge as its wt toggle: the 2-FF synchroniser
// is the whole margin, and enough, as the length is used only once the slot is on screen.)
module aplay_video #(
    parameter integer NSLOT   = 3,
    parameter integer LB      = 1440,     // video bytes per line slot
    parameter integer SS      = 1472,     // slot stride: video, then up to 8 samples (32 bytes)
    parameter integer NEGEDGE = 1,        // pixel bus launched on the falling LLC edge (hold margin)
    parameter integer TW      = 24,       // timeline (TL) width: tags compared modulo 2^TW
    parameter integer CW      = 16,       // event counter width (wrap; the host extends them)
    parameter integer HAS_PAT = 1         // 0: no bars / frame-counter patterns (LE budget of aplay_si)
) (
    input  wire         llc,
    // from IFCLK (unsynchronised)
    input  wire         flush_a,          // flush (stream off / RUN off / parser reset), stretched
    input  wire         run_a,
    input  wire         pixoe_a,
    input  wire         ntsc,
    input  wire [2:0]   vsrc,             // 0 host, 1 bars, 2 ramp, 3 frame counter, 4+ black
    input  wire [9:0]   w1a, w1b, w2a, w2b,   // content window (0 = default)
    input  wire [7:0]   flash_per,
    input  wire [NSLOT-1:0] wt_a,         // slot fill toggles
    input  wire [TW*NSLOT-1:0] tags,
    input  wire [11*NSLOT-1:0] lens,
    input  wire [4*NSLOT-1:0]  nsm,       // samples per slot (0..8)
    input  wire         snap_req_a,
    // slot RAM write port (IFCLK)
    input  wire         wclk,
    input  wire         we,
    input  wire [12:0]  waddr,
    input  wire [7:0]   wdata,
    // samples of the lines played, to the AC'97 side (write side of the LLC -> BIT_CLK FIFO)
    output reg          a_we,
    output reg  [31:0]  a_wd,
    input  wire [7:0]   a_used,           // FIFO fill (write side view)
    // to IFCLK (synchronised there)
    output reg  [NSLOT-1:0] rt,           // slot free toggles
    output reg          snap_ack,
    output reg          field_tog,        // toggles at each field start
    output reg          tl0_tog,          // toggles when the timeline starts (TL 0)
    output reg          flash,            // level: the current frame is a flash frame
    output reg          playing_o,
    // snapshot (stable after snap_ack)
    output reg  [TW-1:0] h_tl,
    output reg  [CW-1:0] h_played, h_under, h_early, h_late, h_fill,
    output reg  [7:0]   h_afill,          // audio FIFO fill at the snapshot
    output reg  [7:0]   h_misc,           // b1:0 queued, b4 shown, b5 F, b6 PIXOE, b7 playing
    // pixel bus
    output wire [7:0]   pix,
    output wire         pix_oe
);
    // ------------------------------------------------------------ synchronisers
    reg [1:0] s_flush, s_run, s_oe, s_snap;
    reg [NSLOT-1:0] wt1, wts;
    always @(posedge llc) begin
        s_flush <= {s_flush[0], flush_a};
        s_run   <= {s_run[0], run_a};
        s_oe    <= {s_oe[0], pixoe_a};
        s_snap  <= {s_snap[0], snap_req_a};
        wt1 <= wt_a; wts <= wt1;
    end
    wire flush = s_flush[1];

    // ------------------------------------------------------------ raster counters
    wire [10:0] HT  = ntsc ? 11'd1716 : 11'd1728;
    wire [10:0] ACT = ntsc ? 11'd276  : 11'd288;
    wire [9:0]  LPF = ntsc ? 10'd525  : 10'd625;
    reg  [10:0] h;
    reg  [9:0]  ln;
    always @(posedge llc) begin
        if (h >= HT - 11'd1) begin
            h <= 11'd0;
            ln <= (ln >= LPF) ? 10'd1 : ln + 10'd1;
        end else h <= h + 11'd1;
    end
    wire line_start = (h == 11'd0);

    // line attributes (BT.656, SAA7113 tables 6/7 "ITU 656"), registered at h == 1
    wire [9:0] d1a = ntsc ? 10'd23  : 10'd23;
    wire [9:0] d1b = ntsc ? 10'd262 : 10'd310;
    wire [9:0] d2a = ntsc ? 10'd285 : 10'd336;
    wire [9:0] d2b = ntsc ? 10'd524 : 10'd623;
    wire [9:0] c1a = (w1a != 0) ? w1a : d1a;
    wire [9:0] c1b = (w1b != 0) ? w1b : d1b;
    wire [9:0] c2a = (w2a != 0) ? w2a : d2a;
    wire [9:0] c2b = (w2b != 0) ? w2b : d2b;
    wire f_now = ntsc ? (ln <= 10'd3 || ln >= 10'd266) : (ln >= 10'd313);
    wire v_now = ntsc ? (ln <= 10'd19 || (ln >= 10'd264 && ln <= 10'd282))
                      : (ln <= 10'd22 || (ln >= 10'd311 && ln <= 10'd335) || ln >= 10'd624);
    wire c_now = !v_now && ((ln >= c1a && ln <= c1b) || (ln >= c2a && ln <= c2b));
    wire fstart_now = ntsc ? (ln == 10'd4 || ln == 10'd266) : (ln == 10'd1 || ln == 10'd313);
    reg  lf, lv, lc;
    reg  [8:0] lif;                       // content line index within the field
    always @(posedge llc) if (h == 11'd1) begin
        lf <= f_now; lv <= v_now; lc <= c_now;
        if (fstart_now) lif <= 9'd0;
        else if (lc) lif <= lif + 9'd1;   // lc of the previous line
    end

    // ------------------------------------------------------------ frame counter, flash, timeline
    reg [15:0] fcnt;
    reg [7:0]  fmod;
    reg        playing;
    reg [TW-1:0] tl;
    always @(posedge llc) begin
        if (line_start && ln == 10'd1) begin
            fcnt <= fcnt + 16'd1;
            if (fmod + 8'd1 >= flash_per) begin fmod <= 8'd0; flash <= 1'b1; end
            else begin fmod <= fmod + 8'd1; flash <= 1'b0; end
        end
        if (line_start && fstart_now) field_tog <= ~field_tog;
        if (flush || !s_run[1]) begin
            playing <= 1'b0; tl <= 0;
        end else if (line_start) begin
            if (!playing) begin
                if (ln == 10'd1) begin playing <= 1'b1; tl <= 0; tl0_tog <= ~tl0_tog; fcnt <= 16'd0; fmod <= 8'd0; flash <= 1'b1; end
            end else tl <= tl + 1'b1;
        end
        playing_o <= playing;
    end

    // ------------------------------------------------------------ line player
    // One record per timeline line (docs/reference/fpga-aplay.md#video-timeline): TL tag, that line's audio samples, and video
    // for content lines. The slots are not a ring: the IFCLK side fills any free slot, the player picks
    // by tag. Queued = full, not the slot on screen (kept for video repeats) and not being copied.
    // Queued lines with tag < TL are late and are dropped at any time (one per cycle). At the start of
    // every line while playing: a queued line with tag = TL is played: its samples go to the audio FIFO;
    // on a content line it also becomes the line on screen (the old one is freed), on other lines its
    // slot is freed after the copy. Else (early / underrun) the last video line is repeated and the
    // line's audio slot is filled with silence: n_nom samples from the same accumulator the host uses
    // (A(tl) = floor(tl * 2HT / 1125)), so audio never shifts against video.
    reg [1:0]  shown;
    reg        shown_v;
    reg        dec;                       // deciding the current line
    reg [CW-1:0] c_played, c_under, c_early, c_late, c_fill;
    wire [NSLOT-1:0] full = wts ^ rt;
    reg  [NSLOT-1:0] qd, late, ontime;
    reg  [1:0]  li, oi;                   // lowest late / on-time slot
    reg         cp_on, cp_sil, cp_free, cp_v;   // copying samples / silence; free the slot after
    reg  [1:0]  cp_bq;
    reg  [7:0]  q;                        // slot RAM read data (video or sample bytes)
    reg  [1:0]  cp_slot;
    reg  [3:0]  cp_n;                     // samples
    reg  [5:0]  cp_b;                     // byte (sample copy) / sample (silence) counter
    reg  [31:0] cp_w;                     // sample assembler
    reg  [10:0] acc;                      // sample-phase accumulator, half-LLC units mod 1125
    reg  [2:0]  n_nom;                    // samples of the current line (3 or 4)
    integer k;
    always @(*) begin
        li = 2'd0; oi = 2'd0;
        for (k = NSLOT - 1; k >= 0; k = k - 1) begin
            qd[k]     = full[k] && !(shown_v && shown == k) && !(cp_on && !cp_sil && cp_slot == k);
            late[k]   = qd[k] && tl_diff(tags[TW*k +: TW], tl);
            ontime[k] = qd[k] && (tags[TW*k +: TW] == tl);
            if (late[k]) li = k;
            if (ontime[k]) oi = k;
        end
    end
    function tl_diff(input [TW-1:0] t, input [TW-1:0] now);   // t < now (modulo 2^TW)
        reg [TW-1:0] d;
        begin d = t - now; tl_diff = d[TW-1]; end
    endfunction
    wire [12:0] acc2 = {2'd0, acc} + (ntsc ? 13'd3432 : 13'd3456);
    always @(posedge llc) begin
        a_we <= 1'b0;
        if (flush) begin
            rt <= {NSLOT{1'b0}}; shown <= 2'd0; shown_v <= 1'b0; dec <= 1'b0; cp_on <= 1'b0; cp_v <= 1'b0;
            c_played <= 0; c_under <= 0; c_early <= 0; c_late <= 0; c_fill <= 0; acc <= 11'd0; n_nom <= 3'd3;
        end else begin
            if (!playing) begin acc <= 11'd0; n_nom <= 3'd3; end
            else if (h == 11'd2) begin    // samples of line tl: A(tl+1) - A(tl)
                if (acc2 >= 13'd4500) begin acc <= acc2 - 13'd4500; n_nom <= 3'd4; end
                else begin acc <= acc2 - 13'd3375; n_nom <= 3'd3; end
            end
            if (h == 11'd3 && playing) dec <= 1'b1;
            // sample copy: the slot's sample bytes (after its video) through the slot RAM's read port,
            // one byte per cycle, data one cycle after the address; silence: one zero sample per cycle
            cp_v <= cp_on && !cp_sil && (cp_b < {cp_n, 2'b00});
            cp_bq <= cp_b[1:0];
            if (cp_v) begin
                cp_w <= {q, cp_w[31:8]};
                if (cp_bq == 2'd3) begin a_we <= 1'b1; a_wd <= {q, cp_w[31:8]}; end
            end
            if (cp_on) begin
                if (cp_sil ? (cp_b < {2'b00, cp_n}) : (cp_b < {cp_n, 2'b00})) begin
                    cp_b <= cp_b + 6'd1;
                    if (cp_sil) begin a_we <= 1'b1; a_wd <= 32'd0; c_fill <= c_fill + 1'b1; end
                end else begin
                    cp_on <= 1'b0;
                    if (cp_free) rt[cp_slot] <= ~rt[cp_slot];
                end
            end
            if (playing && late != 0) begin                    // late: drop
                rt[li] <= ~rt[li]; c_late <= c_late + 1'b1;
            end else if (dec && !cp_on) begin
                dec <= 1'b0;
                cp_on <= 1'b1; cp_b <= 6'd0;
                if (ontime != 0) begin                          // on time: play it
                    c_played <= c_played + 1'b1;
                    cp_sil <= 1'b0; cp_slot <= oi; cp_n <= nsm[4*oi +: 4];
                    if (lc) begin
                        if (shown_v) rt[shown] <= ~rt[shown];
                        shown <= oi; shown_v <= 1'b1; cp_free <= 1'b0;
                    end else cp_free <= 1'b1;
                end else begin                                  // early / underrun: repeat + silence
                    if (qd != 0) c_early <= c_early + 1'b1; else c_under <= c_under + 1'b1;
                    cp_sil <= 1'b1; cp_free <= 1'b0; cp_n <= {1'b0, n_nom};
                end
            end
        end
    end

    // ------------------------------------------------------------ snapshot
    integer qi;
    reg [1:0] nfull;
    always @(*) begin
        nfull = 2'd0;
        for (qi = 0; qi < NSLOT; qi = qi + 1) nfull = nfull + full[qi];
    end
    always @(posedge llc) begin
        if (s_snap[1] != snap_ack) begin
            h_tl <= tl; h_played <= c_played; h_under <= c_under; h_early <= c_early; h_late <= c_late;
            h_fill <= c_fill; h_afill <= a_used;
            h_misc <= {playing, s_oe[1], lf, shown_v, 2'd0, nfull - {1'b0, shown_v}};
            snap_ack <= s_snap[1];
        end
    end

    // ------------------------------------------------------------ slot RAM
    reg [7:0] vram [0:NSLOT*SS-1];
    always @(posedge wclk) if (we) vram[waddr] <= wdata;
    wire [10:0] x   = h - ACT;            // active byte index (valid when h >= ACT)
    wire        act = (h >= ACT);
    wire [12:0] base  = (shown == 2'd0) ? 13'd0 : (shown == 2'd1) ? SS : 2 * SS;
    wire [12:0] cbase = (cp_slot == 2'd0) ? LB : (cp_slot == 2'd1) ? SS + LB : 2 * SS + LB;
    // one read port: the sample copy (in horizontal blanking, h < ~45) or the video of the line on screen
    always @(posedge llc) q <= vram[cp_on ? cbase + {7'd0, cp_b} : base + {2'd0, x}];
    wire [10:0] slen = lens[11*shown +: 11];

    // ------------------------------------------------------------ pattern
    reg [7:0]  bc180;                     // bars: byte counter within a bar (180 bytes)
    reg [15:0] racc;                      // luma ramp: 16 + floor(pixel * 78 / 256), pixel = x / 2
    reg [2:0]  bar;
    reg [6:0]  bc90;                      // frame counter blocks: 90 bytes
    reg [3:0]  blk;
    always @(posedge llc) begin
        if (h == ACT - 11'd1) begin bc180 <= 8'd0; bar <= 3'd0; bc90 <= 7'd0; blk <= 4'd0; racc <= 16'd0; end
        else begin
            if (x[0]) racc <= racc + 16'd78;
            if (bc180 == 8'd179) begin bc180 <= 8'd0; bar <= bar + 3'd1; end else bc180 <= bc180 + 8'd1;
            if (bc90 == 7'd89) begin bc90 <= 7'd0; blk <= blk + 4'd1; end else bc90 <= bc90 + 7'd1;
        end
    end
    reg [7:0] by, bcb, bcr;
    always @(*) case (bar)                // 75 % bars (BT.601)
        3'd0: begin by = 8'd180; bcb = 8'd128; bcr = 8'd128; end
        3'd1: begin by = 8'd162; bcb = 8'd44;  bcr = 8'd142; end
        3'd2: begin by = 8'd131; bcb = 8'd156; bcr = 8'd44;  end
        3'd3: begin by = 8'd112; bcb = 8'd72;  bcr = 8'd58;  end
        3'd4: begin by = 8'd84;  bcb = 8'd184; bcr = 8'd198; end
        3'd5: begin by = 8'd65;  bcb = 8'd100; bcr = 8'd212; end
        3'd6: begin by = 8'd35;  bcb = 8'd212; bcr = 8'd114; end
        default: begin by = 8'd16; bcb = 8'd128; bcr = 8'd128; end
    endcase
    wire [7:0]  rampy = 8'd16 + racc[15:8];
    wire        isy  = x[0];
    wire        iscr = x[1];
    reg  [7:0]  py;                       // pattern luma (chroma 128 except bars)
    always @(*) begin
        if (flash) py = 8'd235;
        else if (lif >= 9'd32 && lif < 9'd64) py = fcnt[4'd15 - blk] ? 8'd235 : 8'd16;
        else if (lif >= 9'd80 && lif < 9'd112) py = (lf ^ x[10]) ? 8'd235 : 8'd16;
        else if (x[10:4] == fcnt[6:0]) py = 8'd235;
        else py = 8'd126;
    end
    reg [7:0] pat;
    always @(*) case ((HAS_PAT != 0 || vsrc == 3'd2) ? vsrc : 3'd4)
        3'd1: pat = isy ? by : (iscr ? bcr : bcb);
        3'd2: pat = isy ? rampy : 8'd128;
        3'd3: pat = isy ? py : 8'd128;
        default: pat = isy ? 8'd16 : 8'd128;
    endcase

    // ------------------------------------------------------------ byte stream (2 stages)
    wire [7:0] xy_e = {1'b1, lf, lv, 1'b1, lv ^ 1'b1, lf ^ 1'b1, lf ^ lv, lf ^ lv ^ 1'b1};
    wire [7:0] xy_s = {1'b1, lf, lv, 1'b0, lv, lf, lf ^ lv, lf ^ lv};
    reg [7:0]  b1;
    reg        use_ram1, black1, y1;
    reg [10:0] x1;
    always @(posedge llc) begin
        use_ram1 <= 1'b0; black1 <= 1'b0; y1 <= x[0]; x1 <= x;
        if (h == 11'd0 || h == ACT - 11'd4) b1 <= 8'hff;
        else if (h == 11'd1 || h == 11'd2 || h == ACT - 11'd3 || h == ACT - 11'd2) b1 <= 8'h00;
        else if (h == 11'd3) b1 <= xy_e;
        else if (h == ACT - 11'd1) b1 <= xy_s;
        else if (!act || lv) b1 <= h[0] ? 8'h10 : 8'h80;
        else if (!lc) b1 <= x[0] ? 8'h10 : 8'h80;
        else if (vsrc != 3'd0) b1 <= pat;
        else if (!playing || !shown_v) b1 <= x[0] ? 8'h10 : 8'h80;
        else begin use_ram1 <= 1'b1; black1 <= (x >= slen); b1 <= x[0] ? 8'h10 : 8'h80; end
    end
    reg [7:0] ob;
    always @(posedge llc) ob <= (use_ram1 && !black1) ? q : b1;   // q was clipped on write

    // output stage
    reg [7:0] pr;
    reg       oer;
    generate if (NEGEDGE) begin : g_neg
        always @(negedge llc) begin pr <= ob; oer <= s_oe[1]; end
    end else begin : g_pos
        always @(posedge llc) begin pr <= ob; oer <= s_oe[1]; end
    end endgenerate
    assign pix = pr;
    assign pix_oe = oer;

    // synthesis translate_off
    initial begin
        h = 0; ln = 1; fcnt = 0; fmod = 0; playing = 0; tl = 0; rt = 0; shown = 0; shown_v = 0;
        dec = 0; cp_on = 0; cp_v = 0; a_we = 0; acc = 0; n_nom = 3; c_fill = 0; snap_ack = 0; field_tog = 0; tl0_tog = 0; flash = 0; s_flush = 2'b11; s_run = 0; s_oe = 0;
        s_snap = 0; wt1 = 0; wts = 0; oer = 0; lif = 0; lf = 0; lv = 1; lc = 0;
        c_played = 0; c_under = 0; c_early = 0; c_late = 0;
    end
    // synthesis translate_on
endmodule
