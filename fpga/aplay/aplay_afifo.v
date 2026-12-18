// aplay_afifo: dual-clock FIFO in M4K (gray-coded pointers, 2-FF synchronisers), for the audio path
// of aplay (LLC writes the samples of the lines played, BIT_CLK reads). Depth 2^AW words of W bits.
//
// Write side: w_full, w_en (ignored when full), w_used (words in the FIFO as the writer sees them;
// may over-count by the synchroniser delay). Read side: r_empty, r_q = the head word (show-ahead: the
// RAM address is the next read pointer, so after r_pop r_q shows the next word in the next cycle; a
// word becomes visible at least two read clocks after it was written, so the RAM has it by then).
//
// Reset: w_clr (write domain) and r_clr (read domain, the same request synchronised) must both be
// held for several cycles of both clocks; the user stretches the request (aplay holds it >= 32
// IFCLK). Each side zeroes its own pointer; the other side's synchronised copy follows.
module aplay_afifo #(parameter integer W = 33, parameter integer AW = 8) (
    input  wire          wclk,
    input  wire          w_clr,
    input  wire          w_en,
    input  wire [W-1:0]  w_data,
    output wire          w_full,
    output wire [AW:0]   w_used,
    input  wire          rclk,
    input  wire          r_clr,
    input  wire          r_pop,
    output wire          r_empty,
    output wire [AW:0]   r_used,           // words in the FIFO as the reader sees them (may under-count)
    output reg  [W-1:0]  r_q
);
    reg [W-1:0] mem [0:(1<<AW)-1];

    function [AW:0] bin2gray(input [AW:0] b); bin2gray = b ^ (b >> 1); endfunction
    function [AW:0] gray2bin(input [AW:0] g);
        integer i;
        begin
            gray2bin[AW] = g[AW];
            for (i = AW - 1; i >= 0; i = i - 1) gray2bin[i] = gray2bin[i + 1] ^ g[i];
        end
    endfunction

    reg [AW:0] wp, wpg, rpg_s1, rpg_s2;
    reg [AW:0] rp, rpg, wpg_s1, wpg_s2;

    // ------------------------------------------------ write side
    wire [AW:0] rp_w = gray2bin(rpg_s2);
    assign w_used = wp - rp_w;
    assign w_full = (w_used[AW] == 1'b1);              // used == 2^AW
    wire we = w_en && !w_full && !w_clr;
    always @(posedge wclk) begin
        rpg_s1 <= rpg; rpg_s2 <= rpg_s1;
        if (we) mem[wp[AW-1:0]] <= w_data;
        if (w_clr) begin wp <= 0; wpg <= 0; end
        else if (we) begin wp <= wp + 1'b1; wpg <= bin2gray(wp + 1'b1); end
    end

    // ------------------------------------------------ read side
    assign r_empty = (wpg_s2 == rpg);
    assign r_used  = gray2bin(wpg_s2) - rp;
    wire        rd    = r_pop && !r_empty && !r_clr;
    wire [AW:0] rp_nx = r_clr ? {(AW+1){1'b0}} : rp + (rd ? 1'b1 : 1'b0);
    always @(posedge rclk) begin
        wpg_s1 <= wpg; wpg_s2 <= wpg_s1;
        r_q <= mem[rp_nx[AW-1:0]];
        rp  <= rp_nx;
        rpg <= bin2gray(rp_nx);
    end

    // synthesis translate_off
    initial begin wp = 0; wpg = 0; rp = 0; rpg = 0; rpg_s1 = 0; rpg_s2 = 0; wpg_s1 = 0; wpg_s2 = 0; end
    always @(posedge rclk) if (r_pop && r_empty && !r_clr) begin
        $display("ERROR aplay_afifo %m: pop while empty at %0t", $time); $stop;
    end
    // synthesis translate_on
endmodule
