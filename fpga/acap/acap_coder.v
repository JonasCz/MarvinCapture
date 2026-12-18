// acap_coder: the compressor insertion point of acap (docs/handoff/acap-image.md section 6).
// A record filter between the producer (acap_vprod) and the FIFO (rec_fifo PATCH port on both
// sides). This is the bypass (CODER_ID 0): wires. With format version 2 a coder needs no staging
// buffer: the producer reserves an upper bound, writes every byte at an offset and commits with the
// real length, so a coder can write its output from offset 9 sequentially, move the samples behind
// it (the producer tells their offset with each byte), patch the header and commit a shorter record.
// s_open / s_pay mark a record start and whether it has a payload; raw tells the mode.
module acap_coder #(parameter [7:0] CODER_ID = 8'd0) (
    input  wire        clk,
    input  wire        clr,
    input  wire        raw,
    input  wire        u_start,
    input  wire [12:0] u_len,
    output wire        u_ok,
    input  wire        u_en,
    input  wire [12:0] u_off,
    input  wire [7:0]  u_data,
    input  wire        u_commit,
    input  wire [12:0] u_clen,
    input  wire        s_open,
    input  wire        s_pay,
    output wire        d_start,
    output wire [12:0] d_len,
    input  wire        d_ok,
    output wire        d_en,
    output wire [12:0] d_off,
    output wire [7:0]  d_data,
    output wire        d_commit,
    output wire [12:0] d_clen,
    output wire [7:0]  id
);
    assign d_start = u_start;  assign d_len = u_len;   assign u_ok = d_ok;
    assign d_en = u_en;        assign d_off = u_off;   assign d_data = u_data;
    assign d_commit = u_commit; assign d_clen = u_clen;
    assign id = CODER_ID;
endmodule
