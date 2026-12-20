// aplay_fx2_model (simulation only): the FX2 side of the slave FIFO for the aplay image (alt 2 of our
// firmware, docs/reference/fpga-aplay.md#out-stream-transport): EP2 and EP6 bulk OUT, 4 x 512 each (AUTOOUT: a packet
// becomes readable whole), and, for the optional status-IN path, an IN FIFO at FIFOADR 11 (EP8,
// 2 x 512, taken by the host at once).
//
// Host: the OUT stream comes from a byte memory (aplay_out.hex) cut into chunks of CHUNK packets;
// chunk c goes to EP2 (c even) or EP6 (c odd) (all to EP2 with SINGLE), each endpoint's chunks in
// order, one packet every HOST_CYC IFCLK per endpoint while its FIFO has room and the chunk's release
// time (aplay_chunks.txt, us after `t0`, -1 = at once) has passed.
// FIFO read side (synchronous, IFCLK): FD shows the head byte of the addressed OUT FIFO while SLOE is
// high (tXFD after each edge); an edge with SLRD high advances it; FLAGC = empty of the addressed
// FIFO, FLAGB = full (IN EP8), FLAGA = 0, valid tXFLG after the edge.
// Checks (ERROR lines, counted in `errors`): SLRD on an empty FIFO, SLRD with SLOE low, SLRD with
// FIFOADR not OUT or changed within 1 cycle, SLWR not at FIFOADR 11, SLWR into a full EP8, FD driven
// by both sides, SLOE high with FIFOADR 11.
module aplay_fx2_model #(
    parameter integer CHUNK    = 2,
    parameter integer SINGLE   = 0,
    parameter integer HOST_CYC = 1090,     // per endpoint: 2 x 512 B per 1090 IFCLK at 48 MHz = 45 MB/s
    parameter integer MHZ      = 48,
    parameter integer MAXB     = 1 << 20,
    parameter integer MAXC     = 4096
) (
    input  wire       ifclk,
    inout  wire [7:0] fd,
    input  wire       fpga_fd_oe,         // the bench passes the DUT's FD output enable (contention check)
    input  wire       slwr,
    input  wire       slrd,
    input  wire       sloe,
    input  wire [1:0] fifoadr,
    output reg        flaga,
    output reg        flagb,
    output reg        flagc,
    input  wire       go,                 // host may send (streams enabled)
    input  wire       t0                  // release times count from the rise of t0
);
    reg [7:0] stream [0:MAXB-1];
    integer   nbytes, nchunks, rel [0:MAXC-1];
    reg [7:0] fifo [0:1][0:2047];
    integer   wr_p [0:1], rd_p [0:1], cnt [0:1];       // bytes in each OUT FIFO
    integer   nextc [0:1], pkt_in_chunk [0:1], ht [0:1];
    integer   errors, cycle, inpk, fh_in, t0_cyc, i, e, c, r, n;
    reg [7:0] inbuf [0:511];
    integer   in_fill, in_full, in_t, oe_cyc;
    reg [1:0] adr_d1, adr_d2;
    reg [7:0] fd_drv;
    reg       fd_en;
    assign fd = fd_en ? fd_drv : 8'hzz;

    task load(input [8*256-1:0] dir);
        reg [8*512-1:0] fn;
        integer fh, ep, us;
        begin
            $sformat(fn, "%0s/aplay_out.hex", dir);
            for (i = 0; i < MAXB; i = i + 1) stream[i] = 8'hxx;
            $readmemh(fn, stream);
            nbytes = 0; while (nbytes < MAXB && stream[nbytes] !== 8'hxx) nbytes = nbytes + 1;
            $sformat(fn, "%0s/aplay_chunks.txt", dir);
            fh = $fopen(fn, "r"); nchunks = 0;
            while ($fscanf(fh, "%d %d\n", ep, us) == 2) begin rel[nchunks] = us; nchunks = nchunks + 1; end
            $fclose(fh);
            $display("  fx2 model: %0d bytes, %0d chunks", nbytes, nchunks);
        end
    endtask
    task open_in(input [8*256-1:0] name); begin fh_in = $fopen(name, "w"); end endtask

    initial begin
        errors = 0; cycle = 0; inpk = 0; fh_in = 0; t0_cyc = -1; nbytes = 0; nchunks = 0;
        for (e = 0; e < 2; e = e + 1) begin wr_p[e] = 0; rd_p[e] = 0; cnt[e] = 0; nextc[e] = e; pkt_in_chunk[e] = 0; ht[e] = 0; end
        if (SINGLE) nextc[1] = 1 << 30;
        in_fill = 0; in_full = 0; in_t = 0; fd_en = 0; flaga = 0; flagb = 0; flagc = 1; adr_d1 = 0; adr_d2 = 0; oe_cyc = 0;
    end

    function integer epi(input [1:0] a); epi = a[1]; endfunction
    wire [1:0] adr = fifoadr;

    always @(posedge ifclk) begin
        cycle = cycle + 1;
        if (t0 && t0_cyc < 0) t0_cyc = cycle;
        // ---- checks
        if (fd_en && fpga_fd_oe === 1'b1) begin $display("ERROR fx2: FD driven by both sides at %0d", cycle); errors = errors + 1; end
        if (sloe === 1'b1 && adr === 2'b11) begin $display("ERROR fx2: SLOE with FIFOADR 11 at %0d", cycle); errors = errors + 1; end
        if (slrd === 1'b1) begin
            if (sloe !== 1'b1) begin $display("ERROR fx2: SLRD with SLOE low at %0d", cycle); errors = errors + 1; end
            if (adr[0] !== 1'b0 || adr !== adr_d1 || adr !== adr_d2) begin
                $display("ERROR fx2: SLRD with FIFOADR %b (prev %b %b) at %0d", adr, adr_d1, adr_d2, cycle); errors = errors + 1;
            end else begin
                e = epi(adr);
                if (cnt[e] == 0) begin
                    if (errors < 20) $display("ERROR fx2: SLRD on empty EP%0d at %0d", e ? 6 : 2, cycle);
                    errors = errors + 1;
                end else begin rd_p[e] = (rd_p[e] + 1) % 2048; cnt[e] = cnt[e] - 1; end
            end
        end else if (slrd !== 1'b0) begin $display("ERROR fx2: SLRD is %b at %0d", slrd, cycle); errors = errors + 1; end
        if (slwr === 1'b1) begin
            if (adr !== 2'b11) begin $display("ERROR fx2: SLWR with FIFOADR %b at %0d", adr, cycle); errors = errors + 1; end
            else if (in_full >= 2) begin $display("ERROR fx2: SLWR into full EP8 at %0d", cycle); errors = errors + 1; end
            else begin
                if (^fd === 1'bx) begin $display("ERROR fx2: FD undriven during SLWR at %0d", cycle); errors = errors + 1; end
                inbuf[in_fill] = fd; in_fill = in_fill + 1;
                if (in_fill == 512) begin
                    in_fill = 0; in_full = in_full + 1; inpk = inpk + 1;
                    if (fh_in != 0) begin
                        $fwrite(fh_in, "P 8 %0d ", cycle);
                        for (i = 0; i < 512; i = i + 1) $fwrite(fh_in, "%02x", inbuf[i]);
                        $fwrite(fh_in, "\n");
                    end
                end
            end
        end else if (slwr !== 1'b0) begin $display("ERROR fx2: SLWR is %b at %0d", slwr, cycle); errors = errors + 1; end
        adr_d2 = adr_d1; adr_d1 = adr;
        // ---- host: IN packets taken after 100 cycles
        if (in_full > 0) begin in_t = in_t + 1; if (in_t >= 100) begin in_full = in_full - 1; in_t = 0; end end
        // ---- host: OUT packets
        for (e = 0; e < 2; e = e + 1) begin
            if (ht[e] > 0) ht[e] = ht[e] - 1;
            c = nextc[e];
            if (go && ht[e] == 0 && c < nchunks && cnt[e] <= 2048 - 512 &&
                (rel[c] < 0 || (t0_cyc >= 0 && (cycle - t0_cyc) >= rel[c] * MHZ))) begin
                for (i = 0; i < 512; i = i + 1) begin
                    fifo[e][wr_p[e]] = stream[(c * CHUNK + pkt_in_chunk[e]) * 512 + i];
                    wr_p[e] = (wr_p[e] + 1) % 2048;
                end
                cnt[e] = cnt[e] + 512;
                ht[e] = HOST_CYC;
                pkt_in_chunk[e] = pkt_in_chunk[e] + 1;
                if (pkt_in_chunk[e] == CHUNK) begin pkt_in_chunk[e] = 0; nextc[e] = c + (SINGLE ? 1 : 2); end
            end
        end
        // ---- outputs after the edge (tXFD / tXFLG)
        n = epi(adr);
        fd_en  <= #9 (sloe === 1'b1 && adr[0] === 1'b0);
        fd_drv <= #9 (cnt[n] > 0) ? fifo[n][rd_p[n]] : 8'hee;
        flagc  <= #9 (adr == 2'b11) ? 1'b0 : (cnt[n] == 0);
        flagb  <= #9 (adr == 2'b11) ? (in_full >= 2) : (cnt[n] == 2048);
    end
endmodule
