// tb_rec_out: rec_out with random input gaps and output back-pressure; good records (lengths 0..600,
// all tags), then a bad magic and a bad sequence number (sticky error, recovery by clr).
`timescale 1ns/1ps
module tb_rec_out;
    reg clk = 0; always #16.667 clk = ~clk;
    reg clr = 1;
    reg in_valid = 0; reg [7:0] in_data = 0; wire in_ready;
    wire hdr_stb; wire [7:0] hdr_flags; wire [3:0] hdr_tag; wire [11:0] hdr_len;
    wire o_valid, o_last; wire [7:0] o_data; reg o_ready = 1;
    wire err; wire [1:0] err_code; wire [7:0] seq_exp; wire [31:0] rec_count;
    rec_out dut (.clk(clk), .clr(clr), .in_valid(in_valid), .in_data(in_data), .in_ready(in_ready),
        .hdr_stb(hdr_stb), .hdr_flags(hdr_flags), .hdr_tag(hdr_tag), .hdr_len(hdr_len),
        .o_valid(o_valid), .o_data(o_data), .o_last(o_last), .o_ready(o_ready),
        .err(err), .err_code(err_code), .seq_exp(seq_exp), .rec_count(rec_count));

    // input byte queue
    reg [7:0] q [0:200000]; integer qn = 0, qi = 0;
    // expected outputs
    reg [7:0] ep [0:200000]; integer en_ = 0, ei = 0;
    reg [23:0] eh [0:2000]; reg [11:0] el [0:2000]; integer hn = 0, hi = 0;
    integer seed = 7, fails = 0, i, r, len, ccount;

    task put(input [7:0] b); begin q[qn] = b; qn = qn + 1; end endtask
    task rec(input [7:0] magic, input [7:0] flags, input [7:0] seq, input [3:0] tag, input integer n, input integer expect);
        integer j; reg [7:0] b;
        begin
            put(magic); put(flags); put(seq); put(n & 255); put({tag, n[11:8]});
            if (expect) begin eh[hn] = {flags, tag, 4'd0, 8'd0}; el[hn] = n; hn = hn + 1; end
            for (j = 0; j < n; j = j + 1) begin
                b = $random(seed); put(b);
                if (expect) begin ep[en_] = b; en_ = en_ + 1; end
            end
        end
    endtask

    always @(posedge clk) begin
        if (in_valid && in_ready) qi = qi + 1;
        in_valid <= 0;
        if (!clr && qi + ((in_valid && in_ready) ? 0 : 0) < qn && ($random(seed) & 3) != 0) begin
            in_valid <= 1; in_data <= q[qi];
        end
        o_ready <= ($random(seed) & 3) != 0;
        if (hdr_stb) begin
            if (hi >= hn || hdr_flags !== eh[hi][23:16] || hdr_tag !== eh[hi][15:12] || hdr_len !== el[hi]) begin
                $display("ERROR header %0d: flags %02x tag %0d len %0d", hi, hdr_flags, hdr_tag, hdr_len); fails = fails + 1;
            end
            hi = hi + 1;
        end
        if (o_valid && o_ready) begin
            if (ei >= en_ || o_data !== ep[ei]) begin $display("ERROR payload byte %0d: %02x want %02x", ei, o_data, ep[ei]); fails = fails + 1; end
            ei = ei + 1;
        end
    end
    initial begin
        for (i = 0; i < 300; i = i + 1) begin
            r = $random(seed) & 32'h7fffffff;
            len = (i % 10 == 0) ? 0 : (r % 600);
            rec(8'ha5, r[7:0], i[7:0], r[11:8], len, 1);
        end
        repeat (5) @(posedge clk); clr = 0;
        wait (qi == qn); repeat (20) @(posedge clk);
        if (hi != 300 || ei != en_ || err) begin $display("ERROR after good records: %0d headers, %0d/%0d bytes, err %b", hi, ei, en_, err); fails = fails + 1; end
        else $display("  300 good records (%0d payload bytes) ok, rec_count %0d", ei, rec_count);
        // bad magic: sticky error, the rest is swallowed
        rec(8'h5a, 0, 8'd44, 1, 10, 0); rec(8'ha5, 0, 8'd44, 1, 10, 0);
        wait (qi == qn); repeat (20) @(posedge clk);
        if (!err || err_code != 1 || hi != 300) begin $display("ERROR bad magic: err %b code %0d", err, err_code); fails = fails + 1; end
        else $display("  bad magic: sticky error code 1, following record discarded ok");
        clr = 1; repeat (3) @(posedge clk); clr = 0;
        rec(8'ha5, 8'h11, 8'd0, 4'd3, 20, 1); rec(8'ha5, 8'h12, 8'd1, 4'd4, 0, 1);
        rec(8'ha5, 8'h13, 8'd5, 4'd5, 7, 0);                      // wrong sequence
        rec(8'ha5, 8'h14, 8'd2, 4'd5, 7, 0);
        wait (qi == qn); repeat (20) @(posedge clk);
        if (!err || err_code != 2 || hi != 302) begin $display("ERROR bad seq: err %b code %0d headers %0d", err, err_code, hi); fails = fails + 1; end
        else $display("  after clr: 2 records ok, then bad sequence: sticky error code 2 ok");
        if (fails) $display("TB FAIL"); else $display("TB PASS");
        $finish;
    end
endmodule
