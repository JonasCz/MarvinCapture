// tb_aplay_dec: the aplay line decoder (fpga/aplay/aplay_dec.v) alone against the C model
// (src/engine/marvin_aplay_vcode.c) on a stream from aplay_dec_gen.c: raw lines update the reference,
// coded lines (1-D / 2-D, cut short, extra bytes) are fed with random gaps (input not ready / not
// valid) as the record parser would, eof the cycle after the last byte; every decoded byte, its
// address and the count are compared. Records flagged abort (desc b8): clr for 2 cycles after half
// their bytes (a stream reset mid-line): the decoder must go idle and write nothing more; not compared. Prints "TB PASS" or ERROR lines.
`timescale 1ns/1ps
module tb_aplay_dec;
    parameter integer MAXB = 4000000, MAXD = 30000, MAXE = 4000000;
    parameter integer GAP = 30;           // % of cycles without an input byte
    reg clk = 0;
    always #10.4 clk = ~clk;
    reg [7:0]  recb [0:MAXB-1];
    reg [31:0] desc [0:MAXD-1];
    reg [7:0]  expb [0:MAXE-1];
    reg clr = 1, init = 0, mode2d = 0, in_valid = 0, eof = 0, r_we = 0;
    reg [7:0] in_data = 0, r_data = 0;
    reg [10:0] r_addr = 0;
    wire in_ready, act, done, o_we;
    wire [10:0] count, o_addr;
    wire [7:0] o_data;
    aplay_dec #(.TWOD(1)) dut (.clk(clk), .clr(clr), .init(init), .mode2d(mode2d), .in_valid(in_valid), .in_data(in_data),
        .in_ready(in_ready), .eof(eof), .act(act), .done(done), .count(count), .o_we(o_we), .o_addr(o_addr), .o_data(o_data),
        .r_we(r_we), .r_addr(r_addr), .r_data(r_data));

    integer bp = 0, dp = 0, ep = 0, errs = 0, rec = 0, coded = 0, outn = 0, base_e = 0, cyc = 0, busy_cyc = 0;
    integer coding, len, expn, i, seed = 7;
    reg fire, skipchk = 0, aft = 0;
    // decoded-byte checker
    always @(posedge clk) begin
        if (act) busy_cyc = busy_cyc + 1;
        if (o_we && aft) begin
            if (errs < 20) $display("ERROR rec %0d: write after clr", rec);
            errs = errs + 1;
        end
        if (o_we && !skipchk) begin
            if (o_addr !== outn[10:0] || o_data !== expb[base_e + outn]) begin
                if (errs < 20) $display("ERROR rec %0d byte %0d: addr %0d data %02x, expected %02x", rec, outn, o_addr, o_data, expb[base_e + outn]);
                errs = errs + 1;
            end
            outn = outn + 1;
        end
    end
    initial begin
        $readmemh("dec_rec.hex", recb);
        $readmemh("dec_desc.hex", desc);
        $readmemh("dec_exp.hex", expb);
        for (i = 0; i < 1440; i = i + 1) dut.refm[i] = 8'h55;
        repeat (4) @(negedge clk);
        clr = 0;
        while (desc[dp] !== 32'hffffffff) begin
            coding = desc[dp]; len = desc[dp + 1]; expn = desc[dp + 2]; dp = dp + 3;
            if (coding >= 256) begin                 // aborted: clr after half the bytes
                coded = coded + 1; skipchk = 1;
                @(negedge clk); init = 1; mode2d = (coding == 258);
                @(negedge clk); init = 0;
                i = 0;
                while (i < len / 2) begin
                    in_valid = ($urandom(seed) % 100) >= GAP; seed = seed + 1;
                    in_data = recb[bp + i];
                    #1;
                    fire = in_valid && (in_ready || !act);
                    @(negedge clk);
                    if (fire) i = i + 1;
                end
                in_valid = 0; clr = 1;
                @(negedge clk); aft = 1;               // from the second clr edge on: no write
                @(negedge clk);
                clr = 0;
                if (act) begin $display("ERROR rec %0d: still active after clr", rec); errs = errs + 1; end
                repeat (4) @(negedge clk);             // nothing may be written now (checker)
                aft = 0; skipchk = 0;
                bp = bp + len;
            end else if (coding == 0) begin
                for (i = 0; i < len; i = i + 1) begin
                    @(negedge clk); r_we = 1; r_addr = i; r_data = recb[bp + i];
                end
                @(negedge clk); r_we = 0;
                bp = bp + len;
            end else begin
                coded = coded + 1;
                outn = 0;
                @(negedge clk); init = 1; mode2d = (coding == 2);
                @(negedge clk); init = 0;
                i = 0;
                while (i < len) begin
                    // inputs change at the falling edge; the handshake is what the rising edge sees
                    in_valid = ($urandom(seed) % 100) >= GAP; seed = seed + 1;
                    in_data = recb[bp + i];
                    #1;
                    fire = in_valid && (in_ready || !act);   // decoder done: the parser discards the rest
                    @(negedge clk);
                    if (fire) i = i + 1;
                end
                in_valid = 0; eof = 1;
                while (act) @(negedge clk);
                @(negedge clk);
                if (count != expn || outn != expn) begin
                    $display("ERROR rec %0d (coding %0d, %0d bytes): count %0d, written %0d, expected %0d", rec, coding, len, count, outn, expn);
                    errs = errs + 1;
                end
                eof = 0;
                base_e = base_e + expn;
                bp = bp + len;
            end
            rec = rec + 1;
        end
        $display("records %0d (coded %0d), decoded bytes %0d, decoder busy %0d cycles, errors %0d", rec, coded, base_e, busy_cyc, errs);
        if (errs == 0) $display("TB PASS"); else $display("TB FAIL");
        $finish;
    end
endmodule
