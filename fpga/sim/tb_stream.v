// tb_stream: pkt_in + rec_fifo + testsrc + crc32_8 against fx2_model.
// Stream 0: a synthetic producer (random record types/lengths/gaps, some aborts), stream type 3.
// Stream 1: testsrc, stream type 7. Every committed record is logged to producer.txt, every drop
// too; fx2_model logs every packet the host takes to packets.txt; check_stream.py compares them.
// Phases: free-running, full host stall (drops), EP6 queue dry, slow (flush/padding),
// single-endpoint mode, restart (new session), rate test.
`timescale 1ns/1ps
module tb_stream;
    parameter integer FLAG_DLY = 4;
    parameter integer SEED = 1;

    reg clk = 0;
    always #16.667 clk = ~clk;

    reg rst = 1, en = 0, single = 0;
    reg [7:0] tlen = 8'd30, trate = 8'd0;
    reg test_on = 0;

    wire [7:0] fd_out; wire fd_oe, slwr, slrd, sloe; wire [1:0] fifoadr;
    wire flaga, flagb, flagc, flagd;
    wire [7:0] fd = fd_oe ? fd_out : 8'bzzzzzzzz;
    reg stall_all = 0, stall_ep2 = 0, stall_ep6 = 0;
    reg [15:0] host_cyc = 16'd300;

    // producers
    wire [1:0] p_start, p_ok, p_en, p_commit, p_abort, p_drop;
    wire [25:0] p_len;
    wire [15:0] p_data;
    wire pkt_sent, ep_now;

    pkt_in #(.N(2), .STYPES(8'h73), .AWS(8'hAA), .DESIGN_ID(4'he)) dut (
        .clk(clk), .rst(rst), .en(en),
        .flag_sel(2'd0), .single_ep(single), .adr_force(1'b0), .adr_val(2'b00),
        .flaga(flaga), .flagb(flagb), .flagc(flagc),
        .fd_out(fd_out), .fd_oe(fd_oe), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .p_start(p_start), .p_len(p_len), .p_ok(p_ok), .p_en(p_en), .p_data(p_data),
        .p_commit(p_commit), .p_abort(p_abort), .pkt_sent(pkt_sent), .p_drop(p_drop), .ep_now(ep_now));

    fx2_model #(.FLAG_DLY(FLAG_DLY)) fx2 (
        .ifclk(clk), .fd(fd), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(flagd),
        .fifo_rst(1'b0), .stall_all(stall_all), .stall_ep2(stall_ep2), .stall_ep6(stall_ep6), .host_cyc(host_cyc));

    // stream 1: test source
    testsrc u_ts (
        .clk(clk), .clr(rst || !en || !test_on), .tlen(tlen), .trate(trate),
        .p_start(p_start[1]), .p_len(p_len[25:13]), .p_ok(p_ok[1]), .p_en(p_en[1]),
        .p_data(p_data[15:8]), .p_commit(p_commit[1]), .p_abort(p_abort[1]));

    // stream 0: synthetic producer
    reg        s_start = 0, s_en = 0, s_commit = 0, s_abort = 0;
    reg [12:0] s_len = 0;
    reg [7:0]  s_data = 0;
    assign p_start[0] = s_start; assign p_len[12:0] = s_len; assign p_en[0] = s_en;
    assign p_data[7:0] = s_data; assign p_commit[0] = s_commit; assign p_abort[0] = s_abort;
    integer syn_mode = 0;          // 0 off, 1 busy (random gaps 0..200), 2 slow (gaps ~ 1-3 ms)
    integer seed;
    integer gap, plen, idx, rtype;
    reg     s_busy = 0;
    integer s_left;

    always @(posedge clk) begin
        s_start <= 0; s_en <= 0; s_commit <= 0; s_abort <= 0;
        if (rst || !en) begin
            s_busy <= 0; gap = 50;
        end else if (s_busy) begin
            if (s_left == 0) begin
                // occasionally abort instead of committing
                if (($random(seed) & 63) == 0) s_abort <= 1; else s_commit <= 1;
                s_busy <= 0;
            end else begin
                s_en <= 1;
                if (idx == 0) s_data <= {rtype[3:0], 1'b0, plen[10:8]};
                else if (idx == 1) s_data <= plen[7:0];
                else s_data <= $random(seed);
                idx = idx + 1;
                s_left = s_left - 1;
            end
        end else if (syn_mode != 0 && !s_start && !s_en && !s_commit && !s_abort) begin
            if (gap > 0) gap = gap - 1;
            else begin
                rtype = 1 + (($random(seed) & 32'h7fffffff) % 15);
                case (($random(seed) & 32'h7fffffff) % 8)
                0: plen = 0;
                1: plen = 1;
                2: plen = 495 + (($random(seed) & 32'h7fffffff) % 520);  // about one payload and more
                3: plen = 300 + (($random(seed) & 32'h7fffffff) % 200);
                default: plen = ($random(seed) & 32'h7fffffff) % 120;
                endcase
                s_len <= plen + 2;
                s_start <= 1;
                // the FIFO decides in this cycle with the s_len we drive now
                gap = (syn_mode == 1) ? (($random(seed) & 32'h7fffffff) % 200)
                                      : 30000 + (($random(seed) & 32'h7fffffff) % 60000);
            end
        end
        if (s_start && p_ok[0]) begin
            s_busy <= 1; idx = 0; s_left = plen + 2;
        end
    end

    // producer log: committed records and drops
    integer pf;
    reg [7:0] rb0 [0:5000];
    reg [7:0] rb1 [0:5000];
    integer n0 = 0, n1 = 0, k;
    reg open0 = 0, open1 = 0;
    integer drops0 = 0, drops1 = 0, recs0 = 0, recs1 = 0;
    always @(posedge clk) begin
        if (!rst && en) begin
            if (p_start[0]) begin open0 = p_ok[0]; n0 = 0; end
            if (p_en[0] && open0) begin rb0[n0] = p_data[7:0]; n0 = n0 + 1; end
            if (p_abort[0]) open0 = 0;
            if (p_commit[0] && open0) begin
                $fwrite(pf, "R 0 %0d ", fx2.cycle);
                for (k = 0; k < n0; k = k + 1) $fwrite(pf, "%02x", rb0[k]);
                $fwrite(pf, "\n"); open0 = 0; recs0 = recs0 + 1;
            end
            if (p_start[1]) begin open1 = p_ok[1]; n1 = 0; end
            if (p_en[1] && open1) begin rb1[n1] = p_data[15:8]; n1 = n1 + 1; end
            if (p_commit[1] && open1) begin
                $fwrite(pf, "R 1 %0d ", fx2.cycle);
                for (k = 0; k < n1; k = k + 1) $fwrite(pf, "%02x", rb1[k]);
                $fwrite(pf, "\n"); open1 = 0; recs1 = recs1 + 1;
            end
            if (p_drop[0]) begin $fwrite(pf, "D 0 %0d\n", fx2.cycle); drops0 = drops0 + 1; end
            if (p_drop[1]) begin $fwrite(pf, "D 1 %0d\n", fx2.cycle); drops1 = drops1 + 1; end
        end
    end

    // packet counters per phase
    integer pk2_at, pk6_at;
    task phase_start; begin pk2_at = fx2.pkts2; pk6_at = fx2.pkts6; end endtask

    task wait_ms(input integer ms); begin repeat (ms * 30000) @(posedge clk); end endtask

    // drain: stop producers, wait until everything is sent and taken by the host
    task drain; begin
        syn_mode = 0; test_on = 0;
        wait_ms(3);
    end endtask

    integer t0, p0;
    real mbs;
    initial begin
        seed = SEED;
        pf = $fopen("producer.txt", "w");
        fx2.open_file("packets.txt");
        repeat (20) @(posedge clk);
        rst = 0;
        repeat (20) @(posedge clk);

        // 1: free running, both streams, host fast enough
        $display("phase 1: free running (test source rate 0, 124-byte records) + synthetic");
        en = 1; test_on = 1; trate = 0; tlen = 30; syn_mode = 1;
        phase_start;
        wait_ms(3);
        $display("  packets EP2 %0d EP6 %0d", fx2.pkts2 - pk2_at, fx2.pkts6 - pk6_at);
        if (fx2.pkts2 - pk2_at < 20 || fx2.pkts6 - pk6_at < 20) begin $display("ERROR tb: both endpoints should carry packets"); fx2.errors = fx2.errors + 1; end

        // 2: host stalls 3 ms with timed test records (drops expected)
        $display("phase 2: host stall 3 ms, test source 1 record / 2 us (252 bytes)");
        trate = 2; tlen = 62;
        wait_ms(1);
        stall_all = 1; wait_ms(3); stall_all = 0;
        wait_ms(2);
        $display("  drops so far: stream 0 %0d, stream 1 %0d", drops0, drops1);
        if (drops1 == 0) begin $display("ERROR tb: the stall should have dropped test records"); fx2.errors = fx2.errors + 1; end

        // 3: EP6 queue dry for 2 ms: everything through EP2
        $display("phase 3: EP6 stalled 2 ms");
        trate = 4;
        stall_ep6 = 1; phase_start; wait_ms(2);
        $display("  packets EP2 %0d EP6 %0d during the EP6 stall", fx2.pkts2 - pk2_at, fx2.pkts6 - pk6_at);
        if (fx2.pkts2 - pk2_at < 50) begin $display("ERROR tb: EP2 should carry the stream while EP6 is stalled"); fx2.errors = fx2.errors + 1; end
        stall_ep6 = 0; wait_ms(1);

        // 4: slow: flush timer and padding
        $display("phase 4: slow producers (flush + padding)");
        trate = 250; tlen = 3; syn_mode = 2;
        wait_ms(12);

        // 5: single endpoint
        $display("phase 5: single endpoint mode");
        trate = 5; tlen = 40; syn_mode = 1;
        single = 1; wait_ms(1); phase_start; wait_ms(2);
        $display("  packets EP2 %0d EP6 %0d", fx2.pkts2 - pk2_at, fx2.pkts6 - pk6_at);
        if (fx2.pkts6 != pk6_at) begin $display("ERROR tb: EP6 used in single-endpoint mode"); fx2.errors = fx2.errors + 1; end
        stall_all = 1; wait_ms(1); stall_all = 0; wait_ms(1);
        single = 0;

        // 6: restart: drain, disable, enable (new session: sequence 0, first flag)
        $display("phase 6: restart");
        drain;
        en = 0; repeat (100) @(posedge clk);
        $fwrite(fx2.fh, "N\n"); $fwrite(pf, "N\n");
        en = 1; test_on = 1; trate = 3; tlen = 100; syn_mode = 1;
        wait_ms(3);

        // 7: rate: test source as fast as possible, synthetic off, host faster than the FPGA
        $display("phase 7: rate test (124-byte records, rate 0)");
        syn_mode = 0; trate = 0; tlen = 30; host_cyc = 200;
        wait_ms(1);
        t0 = fx2.cycle; p0 = fx2.pkts2 + fx2.pkts6;
        wait_ms(3);
        mbs = (fx2.pkts2 + fx2.pkts6 - p0) * 500.0 * 30.0 / (fx2.cycle - t0);
        $display("  payload rate %0.2f MB/s (packets %0d)", mbs, fx2.pkts2 + fx2.pkts6 - p0);
        if (mbs < 27.0) begin $display("ERROR tb: rate below 27 MB/s"); fx2.errors = fx2.errors + 1; end
        drain;

        $display("records committed: stream 0 %0d, stream 1 %0d; drops: %0d, %0d; packets EP2 %0d EP6 %0d",
                 recs0, recs1, drops0, drops1, fx2.pkts2, fx2.pkts6);
        $fclose(pf); $fclose(fx2.fh);
        if (fx2.errors != 0) $display("TB FAIL: %0d model errors", fx2.errors);
        else $display("TB PASS");
        $finish;
    end
endmodule
