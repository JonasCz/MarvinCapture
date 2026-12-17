// tb_crc: crc32_8 against zlib values (python3 -c "import zlib; ...").
`timescale 1ns/1ps
module tb_crc;
    reg  [31:0] c;
    reg  [7:0]  d;
    wire [31:0] n;
    crc32_8 u (.crc_in(c), .d(d), .crc_out(n));
    integer i, fails = 0;
    reg [8*9-1:0] s;
    task check(input [31:0] got, input [31:0] want, input [8*24-1:0] what);
        begin
            if (got !== want) begin $display("ERROR crc %0s: %08x, zlib %08x", what, got, want); fails = fails + 1; end
            else $display("  crc %0s = %08x ok", what, got);
        end
    endtask
    initial begin
        s = "123456789"; c = 32'hffffffff;
        for (i = 8; i >= 0; i = i - 1) begin d = s[8*i +: 8]; #1 c = n; end
        check(~c, 32'hcbf43926, "\"123456789\"");
        c = 32'hffffffff; d = "a"; #1 c = n;
        check(~c, 32'he8b7be43, "\"a\"");
        c = 32'hffffffff;
        for (i = 0; i < 508; i = i + 1) begin d = i; #1 c = n; end
        check(~c, 32'h49f1a5ee, "0..255 x 508");
        c = 32'hffffffff;
        for (i = 0; i < 1000; i = i + 1) begin d = i * 37 + 11; #1 c = n; end
        check(~c, 32'hc3905a1d, "(37i+11) x 1000");
        if (fails) $display("TB FAIL"); else $display("TB PASS");
        $finish;
    end
endmodule
