// ac97_fe: the AC-link front end of ac97_cap (docs/reference/fpga-acap.md#ac-link-audio-on-ifclk). BIT_CLK and
// SDATA_IN are sampled as DATA on both IFCLK edges (96 MHz at 48 MHz IFCLK, 60 MHz at 30 MHz); BIT_CLK
// never clocks a flip-flop, so a runt / false edge at FPGA pad 93 (the 500's AC-link slips under
// SAA7113 VPO switching, section 16) can no longer advance the frame counter.
//
// Rising-edge detector with a blanking interval. BIT_CLK is 81.4 ns (+-0.75 ns jitter; its frequency
// follows LLC within ppm): sampled every Ts (10.42 / 16.67 ns) the first high sample of consecutive
// rising edges lies 7 or 8 samples apart at 96 MHz, 4 or 5 at 60 MHz, and the high phase (36-45 ns)
// has ended within 5 / 3 samples. A rise is ACCEPTED at the first high sample at least B (7 / 4)
// samples after the last accepted one, provided a low sample was seen since then (BIT_CLK stuck or
// floating high gives no rise at all, so `alive` / register 30 b2 stay honest). A runt or false edge in
// the low phase, or a dip in the high phase, inside the blanking interval is ignored and counted
// (glitch: a low-to-high transition there). Single events: a runt in the last sample before a real
// edge makes that acceptance one sample early, a dip on the edge's first high sample one sample late;
// no event adds or loses a period (an acceptance at B still lies in the next high phase, so a late one
// is followed by an on-time or equally late one). Not covered: runts in the last pre-edge sample of
// 4-5 consecutive periods (2-3 at 60 MHz) compound and would add a period; the hardware shows isolated
// runts (docs/reference/fpga-acap.md#ac-link-audio-on-ifclk).
//
// SDATA_IN: the sample D samples after the accepted one (D = 4 at 96 MHz: 42-52 ns after the codec's
// rising edge, 33-63 ns with a runt / dip; D = 2 at 60 MHz: 33-50 ns, 18-67 ns with a runt / dip),
// less the pads' skew (pad 59's path is 1.6-4 ns longer than pad 93's: 30 MHz with an early runt
// ~14.6 ns, at the codec's 15 ns tco: another 30 MHz limit); the codec launches it <= 15 ns
// after its rising edge and holds it to the next one (81.4 ns). `din` is valid with `samp`, D / 2
// cycles after the acceptance: after this period's `rise`, before the next one.
//
// Timing of `rise`: EVREG = 0: combinational from the second sample stage (logic launched on it
// changes 2 IFCLK after an older-slot sample, 1.5 after a newer-slot one; `rnew` says which);
// EVREG = 1: one register more. ac97_cap picks
// EVREG so that SYNC / SDATA_OUT change inside the codec's setup / hold window (section 16.5).
//
// Pipeline: capture (posedge sample bp at P_m, negedge sample bn at P_m + T/2; first-stage registers),
// then s1 at P_m+1 = {bp, bn} in time order (the negedge sample has half a cycle to settle, the posedge one
// a whole cycle), then the detector (two samples per cycle, older first).
module ac97_fe #(
    parameter integer B     = 7,       // blanking: samples from an accepted rise to the next possible one
    parameter integer D     = 4,       // SDATA_IN: samples after the accepted rise (even)
    parameter integer EVREG = 1        // 1: rise registered one cycle more
) (
    input  wire clk,
    input  wire bitclk,                // pad 93, as data
    input  wire sdi,                   // pad 59
    output wire rise,                  // one cycle per BIT_CLK period
    output wire rnew,                  // with rise: accepted on the newer (negedge) sample of the pair
    output wire samp,                  // din valid (one cycle)
    output wire din,
    output wire glitch                 // an extra low-to-high transition ignored (one cycle)
);
    reg bp, dp, bn, dn;
    always @(posedge clk) begin bp <= bitclk; dp <= sdi; end
    always @(negedge clk) begin bn <= bitclk; dn <= sdi; end
    reg [1:0] sb, sd;                  // [1] older (posedge sample), [0] newer (negedge sample)
    always @(posedge clk) begin sb <= {bp, bn}; sd <= {dp, dn}; end

    reg [3:0] ph;                      // distance of the last processed sample from the last accepted rise
    reg       xl;                      // the last processed BIT_CLK sample
    reg       lo;                      // a low sample since the last acceptance

    // older sample
    wire [3:0] d1 = ph == 4'hf ? ph : ph + 4'd1;
    wire       a1 = sb[1] && lo && d1 >= B;
    wire       g1 = sb[1] && !xl && !a1;
    wire [3:0] p1 = a1 ? 4'd0 : d1;
    wire       l1 = !a1 && (lo || !sb[1]);
    // newer sample
    wire [3:0] d2 = p1 == 4'hf ? p1 : p1 + 4'd1;
    wire       a2 = sb[0] && l1 && d2 >= B;
    wire       g2 = sb[0] && !sb[1] && !a2;
    wire [3:0] p2 = a2 ? 4'd0 : d2;
    wire       l2 = !a2 && (l1 || !sb[0]);

    always @(posedge clk) begin ph <= p2; xl <= sb[0]; lo <= l2; end

    // SDATA_IN D samples after the accepted one: D / 2 cycles later, the same slot of the pair
    localparam integer DC = D / 2;
    reg [DC-1:0] av;                   // acceptance in flight
    reg [DC-1:0] as;                   // its slot (1 = the older sample)
    always @(posedge clk) begin
        av <= {av, a1 || a2};          // (at most one acceptance per cycle: B >= 2)
        as <= {as, a1};
    end
    // combinational, DC cycles after the acceptance: strictly between this period's tick (the
    // acceptance cycle + EVREG) and the next one (>= 2.4 cycles later), as ac97_cap needs
    assign samp = av[DC-1];
    assign din  = as[DC-1] ? sd[1] : sd[0];

    wire r_c = a1 || a2;
    wire g_c = g1 || g2;
    generate if (EVREG != 0) begin : g_reg
        reg r_r, g_r, n_r;
        always @(posedge clk) begin r_r <= r_c; g_r <= g_c; n_r <= a2; end
        assign rise = r_r; assign glitch = g_r; assign rnew = n_r;
        // synthesis translate_off
        initial begin r_r = 0; g_r = 0; n_r = 0; end
        // synthesis translate_on
    end else begin : g_comb
        assign rise = r_c; assign glitch = g_c; assign rnew = a2;
    end endgenerate

    // synthesis translate_off
    // power-up 0; again 1 ns in, before the first clock edge: a testbench's clock that starts with an
    // x -> 0 event at time 0 can sample the pad as x there, and an x in ph never leaves (sim only)
    initial begin bp = 0; dp = 0; bn = 0; dn = 0; sb = 0; sd = 0; ph = 4'hf; xl = 0; lo = 0; av = 0; as = 0;
                  #1; bp = 0; dp = 0; bn = 0; dn = 0; sb = 0; sd = 0; ph = 4'hf; xl = 0; lo = 0; av = 0; as = 0; end
    // synthesis translate_on
endmodule
