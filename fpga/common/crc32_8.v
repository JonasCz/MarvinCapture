// crc32_8: one byte of CRC-32 (IEEE 802.3 / zlib: reflected, polynomial 0xEDB88320), combinational.
// The register value is the raw (not inverted) state: start with 32'hffffffff, transmit ~crc.
// Format: docs/handoff/stream-format.md section 2.
module crc32_8 (
    input  wire [31:0] crc_in,
    input  wire [7:0]  d,
    output wire [31:0] crc_out
);
    function [31:0] step8;
        input [31:0] c;
        input [7:0]  b;
        integer i;
        reg [31:0] x;
        begin
            x = c ^ {24'd0, b};
            for (i = 0; i < 8; i = i + 1)
                x = x[0] ? ((x >> 1) ^ 32'hedb88320) : (x >> 1);
            step8 = x;
        end
    endfunction
    assign crc_out = step8(crc_in, d);
endmodule
