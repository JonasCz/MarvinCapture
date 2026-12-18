// acap_pll_model: behavioural stand-in for acap's PLL1 (altpll, x1, normal mode, phase 0) in the
// iverilog benches (compiled with -DACAP_SIM). Not a model of the loop dynamics; it models what the
// design relies on:
//   - the output is a clean clock at the reference's average period, its rising edge at the
//     reference's rising edge (zero delay, as the compensated PLL at the VPO input registers); the
//     phase reference follows the input edges with a gain of 1/8 (loop averaging);
//   - a reference edge more than 12 % of a period before the next one is due (an extra glitch edge)
//     is ignored; a missing reference edge is filled in (the VCO runs on);
//   - locked after 64 good reference periods; unlocked when two reference edges in a row are missing
//     (LLC stopped) or after areset. While unlocked the output free-runs at the last period (the real
//     VCO drifts): the design must not use it then.
// Counters for the bench: glitches (extra edges ignored), fills (missing edges filled).
`timescale 1ns/1ps
module acap_pll_model (
    input  wire inclk,
    input  wire areset,
    output reg  clk,
    output reg  locked
);
    real    per = 37.037;                    // period estimate (ns)
    realtime t_last = 0.0;                   // time of the last output rising edge
    integer good = 0, miss = 0, glitches = 0, fills = 0;
    reg     have = 0;
    event   rise;
    initial begin clk = 0; locked = 0; end

    // reference edges
    always @(posedge inclk) begin
        if (areset) ;
        else if (!have || miss >= 2) begin
            // the first edge, or the first after the reference stopped: start over from it
            have = 1; t_last = $realtime; good = 0; miss = 0; locked = 0; -> rise;
        end else begin : ref
            real d;
            d = $realtime - t_last;
            if (d < 0.88 * per) begin
                if (d > 0.01) glitches = glitches + 1;   // an extra edge: ignored
            end else begin                               // (later than 1.12 periods: filled already)
                // the loop averages: the edge goes out now, but the phase reference moves only by
                // an eighth of the error (an early glitch edge accepted here pulls it by < 2 %)
                if (d > 0.97 * per && d < 1.03 * per) per = per + (d - per) / 16.0;
                t_last = t_last + per + (d - per) / 8.0; miss = 0;
                if (good < 64) good = good + 1; else locked = 1;
                -> rise;
            end
        end
    end

    // flywheel: no reference edge 1.12 periods after the last rise -> the edge the VCO makes anyway,
    // timed one period after the last (emitted 0.12 period late: tb_acap's VPO changes 10 ns after
    // LLC, as the SAA7113's tPD, so the late edge still takes the right byte)
    always begin : fly
        real tw;
        if (!have || areset) #(per / 8.0);
        else begin
            tw = t_last + 1.12 * per - $realtime;
            if (tw > 0.002) #(tw);   // (a smaller wait rounds to 0 at 1 ps: no zero-delay loop)
            else begin
                miss = miss + 1; fills = fills + 1;
                if (miss >= 2) begin
                    if (locked) $display("  pll model: unlocked at %0t (no reference edge for 2 periods)", $time);
                    locked = 0; good = 0;
                end
                t_last = t_last + per;
                -> rise;
            end
        end
    end

    // output edges
    always @(rise) begin
        clk = 1'b1;
        #(per / 2.0) clk = 1'b0;
    end

    always @(posedge areset) begin locked = 0; good = 0; have = 0; end
endmodule
