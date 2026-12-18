// aplay_video: the LLC side of aplay (docs/handoff/aplay-image.md section 3.3): BT.656 raster
// generator (PAL 625 / NTSC 525), test patterns, the line player over NSLOT line slots in M4K
// (written by the IFCLK side), the pixel-bus output stage, and the LLC counters with their snapshot.
//
// Clock-domain inputs from IFCLK: every cfg_* is quasi-static (changed only while stopped) and
// sampled directly; single bits (run, flush, pixoe, snap_req, wt[]) go through 2 FFs here. The slot
// tags/lengths (tag_*, len_*) are IFCLK registers that only change while their slot is empty, and
// are read here only while it is full (wt[k] != rt[k] after synchronisation), so they are stable.
module aplay_video #(
    parameter integer NSLOT   = 3,
    parameter integer LB      = 1440,     // bytes per line slot
    parameter integer NEGEDGE = 1,        // pixel bus launched on the falling LLC edge (hold margin)
    parameter integer TW      = 24,       // timeline (TL) width: tags compared modulo 2^TW
    parameter integer CW      = 16        // event counter width (wrap; the host extends them)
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
    input  wire         snap_req_a,
    // slot RAM write port (IFCLK)
    input  wire         wclk,
    input  wire         we,
    input  wire [12:0]  waddr,
    input  wire [7:0]   wdata,
    // to IFCLK (synchronised there)
    output reg  [NSLOT-1:0] rt,           // slot free toggles
    output reg          snap_ack,
    output reg          field_tog,        // toggles at each field start
    output reg          tl0_tog,          // toggles when the timeline starts (TL 0)
    output reg          flash,            // level: the current frame is a flash frame
    output reg          playing_o,
    // snapshot (stable after snap_ack)
    output reg  [TW-1:0] h_tl,
    output reg  [CW-1:0] h_played, h_under, h_early, h_late,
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
    // The slots are not a ring: the IFCLK side fills any free slot, and the player picks by tag. Queued
    // = full and not the slot on screen (kept for repeats). Any queued line with tag < TL is late and is
    // dropped (one per cycle, at any time, so a backlog after a host stall never blocks the stream);
    // at the decision of a content line a queued line with tag = TL is played (the old line's slot is
    // freed), else a queued line means "early" and no line "underrun"; both repeat the last line.
    reg [1:0]  shown;
    reg        shown_v;
    reg        dec;                       // deciding the current line
    reg [CW-1:0] c_played, c_under, c_early, c_late;
    wire [NSLOT-1:0] full = wts ^ rt;
    reg  [NSLOT-1:0] qd, late, ontime;
    reg  [1:0]  li, oi;                   // lowest late / on-time slot
    integer k;
    always @(*) begin
        li = 2'd0; oi = 2'd0;
        for (k = NSLOT - 1; k >= 0; k = k - 1) begin
            qd[k]     = full[k] && !(shown_v && shown == k);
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
    always @(posedge llc) begin
        if (flush) begin
            rt <= {NSLOT{1'b0}}; shown <= 2'd0; shown_v <= 1'b0; dec <= 1'b0;
            c_played <= 0; c_under <= 0; c_early <= 0; c_late <= 0;
        end else begin
            if (h == 11'd3 && playing && lc) dec <= 1'b1;
            if (playing && late != 0) begin                    // late: drop
                rt[li] <= ~rt[li]; c_late <= c_late + 1'b1;
            end else if (dec) begin
                dec <= 1'b0;
                if (ontime != 0) begin                          // on time: play it
                    if (shown_v) rt[shown] <= ~rt[shown];
                    shown <= oi; shown_v <= 1'b1; c_played <= c_played + 1'b1;
                end else if (qd != 0) c_early <= c_early + 1'b1;   // early: wait, repeat the last
                else c_under <= c_under + 1'b1;                   // empty: repeat the last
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
            h_misc <= {playing, s_oe[1], lf, shown_v, 2'd0, nfull - {1'b0, shown_v}};
            snap_ack <= s_snap[1];
        end
    end

    // ------------------------------------------------------------ slot RAM
    reg [7:0] vram [0:NSLOT*LB-1];
    always @(posedge wclk) if (we) vram[waddr] <= wdata;
    wire [10:0] x   = h - ACT;            // active byte index (valid when h >= ACT)
    wire        act = (h >= ACT);
    wire [12:0] base = (shown == 2'd0) ? 13'd0 : (shown == 2'd1) ? LB : 2 * LB;
    reg  [7:0]  q;
    always @(posedge llc) q <= vram[base + {2'd0, x}];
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
    always @(*) case (vsrc)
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
        dec = 0; snap_ack = 0; field_tog = 0; tl0_tog = 0; flash = 0; s_flush = 2'b11; s_run = 0; s_oe = 0;
        s_snap = 0; wt1 = 0; wts = 0; oer = 0; lif = 0; lf = 0; lv = 1; lc = 0;
        c_played = 0; c_under = 0; c_early = 0; c_late = 0;
    end
    // synthesis translate_on
endmodule
