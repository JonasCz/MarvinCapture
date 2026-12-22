// tb_rec_fifo5k: rec_fifo5k against a behavioural model: random record lengths (1..4,095 bytes, some abandoned,
// some committed with the last byte), random reads, clears in the middle; every byte read, every wr_ok, the drop
// pulse and rd_avail are compared. Must pass the full, empty, 4,095 / 4,096 and 5,119 / 0 positions (counted).
`timescale 1ns/1ps
module tb_rec_fifo5k;
    reg clk = 0; always #5 clk = ~clk;
    reg clr = 1, ws = 0, we = 0, wc = 0, pop = 0;
    reg [12:0] wl = 0; reg [7:0] wd = 0;
    wire ok, drop; wire [12:0] av; wire [7:0] q;
    rec_fifo5k u (.clk(clk), .clr(clr), .wr_start(ws), .wr_len(wl), .wr_ok(ok), .wr_en(we), .wr_data(wd),
                  .wr_commit(wc), .drop(drop), .rd_avail(av), .rd_pop(pop), .rd_q(q));
    reg [7:0] m [0:1048575];                  // every committed byte, by its number
    reg [7:0] r [0:4095];                     // the record being written
    integer com = 0, com_d = 0, rdn = 0, n = 0, len = 0, i, c, st = 0, op = 0, errs = 0, seed = 1, mode = 0;
    integer n_full = 0, n_drop = 0, n_wrap = 0, n_seam = 0, n_empty = 0, recs = 0, clrs = 0, exp_drop = 0;
    task bad(input [8*40-1:0] w); begin if (errs < 10) $display("ERROR %0s at cycle %0d", w, c); errs = errs + 1; end endtask
    initial begin
        repeat (4) @(negedge clk); clr = 0;
        for (c = 0; c < 900000 && com < 1000000; c = c + 1) begin
            // (between the edges) outputs against the model
            if (av !== com_d - rdn) bad("rd_avail");
            if (com_d > rdn && q !== m[rdn]) bad("rd_q");
            if (drop !== (exp_drop != 0)) bad("drop");
            exp_drop = 0;
            if (c % 20000 == 0) mode = $random(seed) & 3;      // 0 balanced, 1 reader slow, 2 reader fast, 3 reader stopped
            // reader
            pop = (com_d > rdn) && (mode == 2 || (mode == 0 && ($random(seed) & 1)) || (mode == 1 && ($random(seed) & 7) == 0));
            if (com_d == rdn) n_empty = n_empty + 1;
            // writer
            ws = 0; we = 0; wc = 0; clr = 0;
            if (c % 90001 == 90000) begin clr = 1; pop = 0; clrs = clrs + 1; end
            else if (st == 0) begin
                if (($random(seed) & 3) == 0) begin
                    len = (($random(seed) & 7) == 0) ? 1 + ($random(seed) & 4094) : 1 + ($random(seed) & 511);
                    ws = 1; wl = len; n = 0; st = 1;
                    #1; if (ok !== (len + com - rdn < 5120)) bad("wr_ok");
                    if (com - rdn + len == 5119) n_full = n_full + 1;
                    op = ok; if (!ok) begin exp_drop = 1; n_drop = n_drop + 1; end
                end else if ((mode == 1 || mode == 3) && com - rdn > 4600 && com - rdn < 5119) begin   // aim at exactly full
                    len = 5119 - (com - rdn); ws = 1; wl = len; n = 0; st = 1;
                    #1; if (ok !== 1'b1) bad("wr_ok at exactly full");
                    n_full = n_full + 1; op = 1;
                end
            end else if (n < len) begin
                we = ($random(seed) & 7) != 0; wd = $random(seed);
                if (we) begin r[n] = wd; n = n + 1; end
                if (n == len) begin
                    if ((n & 31) == 7) st = 0;                 // abandoned: no commit, the next start takes its place
                    else if (n & 1) begin wc = 1; st = 0; end  // commit with the last byte
                    else st = 2;
                end
            end else begin wc = 1; st = 0; end
            if (u.rp == 13'd4095 && pop) n_seam = n_seam + 1;
            if (u.rp == 13'd5119 && pop) n_wrap = n_wrap + 1;
            @(posedge clk);
            // the model's step (rd_avail is one clock behind a commit)
            if (clr) begin rdn = com; com_d = com; st = 0; op = 0; end
            else begin
                com_d = com;
                if (pop) rdn = rdn + 1;
                if (wc && op) begin for (i = 0; i < len; i = i + 1) m[com + i] = r[i]; com = com + len; recs = recs + 1; op = 0; end
            end
            @(negedge clk);
        end
        $display("rec_fifo5k: %0d records, %0d bytes, %0d dropped, exactly full %0d, seam %0d, wrap %0d, empty %0d, clears %0d, errors %0d",
                 recs, com, n_drop, n_full, n_seam, n_wrap, n_empty, clrs, errs);
        if (errs == 0 && recs > 500 && n_full > 0 && n_drop > 0 && n_seam > 5 && n_wrap > 5 && n_empty > 0 && clrs > 0) $display("TB PASS");
        else $display("TB FAIL");
        $finish;
    end
endmodule
