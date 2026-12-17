// rec_out: OUT (host to device) record parser for the playout images (own-bitstreams-plan.md
// section 2). Not used by an image yet (phases 3 and 5).
//
// Record (5-byte header, then the payload):
//   byte 0     magic (MAGIC, default 0xA5)
//   byte 1     flags (passed through)
//   byte 2     seq8: 0 for the first record after clr, then +1 per record (wraps)
//   bytes 3-4  u16 LE: b11:0 payload length (0..4095), b15:12 tag (record kind, image-defined)
//   payload
// A wrong magic or sequence number sets the sticky `err` (err_code 1 = magic, 2 = sequence) and from
// then on every input byte is accepted and discarded until clr.
//
// Input: in_valid / in_ready / in_data (byte stream, e.g. from the FX2 OUT FIFO). Output: hdr_stb
// pulses once per good header (hdr_flags, hdr_tag, hdr_len); then the payload bytes on o_valid /
// o_ready / o_data, o_last on the last one. A header with length 0 has no payload bytes.
module rec_out #(parameter [7:0] MAGIC = 8'ha5) (
    input  wire        clk,
    input  wire        clr,
    input  wire        in_valid,
    input  wire [7:0]  in_data,
    output wire        in_ready,
    output reg         hdr_stb,
    output reg  [7:0]  hdr_flags,
    output reg  [3:0]  hdr_tag,
    output reg  [11:0] hdr_len,
    output wire        o_valid,
    output wire [7:0]  o_data,
    output wire        o_last,
    input  wire        o_ready,
    output reg         err,
    output reg  [1:0]  err_code,
    output reg  [7:0]  seq_exp,
    output reg  [31:0] rec_count
);
    localparam H0 = 3'd0, H1 = 3'd1, H2 = 3'd2, H3 = 3'd3, H4 = 3'd4, PAY = 3'd5;
    reg [2:0]  st;
    reg [11:0] left;
    reg [7:0]  lo;

    wire in_pay = (st == PAY) && !err;
    assign in_ready = in_pay ? o_ready : 1'b1;
    assign o_valid  = in_pay && in_valid;
    assign o_data   = in_data;
    assign o_last   = (left == 12'd1);

    wire take = in_valid && in_ready;

    always @(posedge clk) begin
        hdr_stb <= 1'b0;
        if (clr) begin
            st <= H0; err <= 1'b0; err_code <= 2'd0; seq_exp <= 8'd0; rec_count <= 32'd0;
        end else if (take && !err) begin
            case (st)
            H0: if (in_data == MAGIC) st <= H1;
                else begin err <= 1'b1; err_code <= 2'd1; end
            H1: begin hdr_flags <= in_data; st <= H2; end
            H2: if (in_data == seq_exp) st <= H3;
                else begin err <= 1'b1; err_code <= 2'd2; end
            H3: begin lo <= in_data; st <= H4; end
            H4: begin
                hdr_len <= {in_data[3:0], lo};
                hdr_tag <= in_data[7:4];
                left    <= {in_data[3:0], lo};
                hdr_stb <= 1'b1;
                seq_exp <= seq_exp + 8'd1;
                rec_count <= rec_count + 32'd1;
                st <= ({in_data[3:0], lo} == 12'd0) ? H0 : PAY;
            end
            default: begin
                left <= left - 12'd1;
                if (left == 12'd1) st <= H0;
            end
            endcase
        end
    end
endmodule
