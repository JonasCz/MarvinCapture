// acap_cpu_model (simulation only): the FX2's 8051 with firmware 0.9's audio loop, as acap_pkt.v's CPU route
// sees it (docs/reference/fx2-firmware.md): polls SLRD (RDY0), raises PA7 when it has room in its ring, polls for
// SLRD low, lowers PA7 and reads 64 bytes off FD, one per 16 clocks, then sends one packet to EP1 IN, whose
// single buffer the host empties unless `stall`. Everything the 8051 does lies on its 4-clock
// instruction grid; the polls are 28 clocks apart plus some random instructions.
//
// Checks ("ERROR cpu_model", counted in `errors`): every byte is stable from 8 clocks before to 5 after the
// sample point (hardware 2026-12-22: the firmware samples ~9.5 clocks after a byte starts), SLWR stays low
// and FD is driven during the read, SLRD comes down within 700 clocks of PA7 (a video packet + SETTLE).
//
// busy: the CPU does something else (an I2C command). hang_n > 0: at its hang_n-th packet the CPU raises PA7
// and stops for hang_cyc clocks, lowers it and reads nothing (the packet must come again).
module acap_cpu_model #(
    parameter integer RING = 116           // packets
) (
    input  wire       clk,
    input  wire       on,                  // op AUDIO on
    input  wire       slrd,
    input  wire       slwr,
    input  wire [7:0] fd,
    input  wire       stall,
    input  wire       busy,
    input  wire [31:0] hang_n,
    input  wire [31:0] hang_cyc,
    output reg        pa7
);
    reg [511:0] ring [0:RING-1];
    reg [511:0] pk;
    reg [7:0]   h [0:1100];
    integer cnt = 0, rd = 0, wr = 0, errors = 0, taken = 0, timeouts = 0, rmax = 0, maxwait = 0;
    integer fh = 0, cycle = 0, seed = 11, ep1 = 0, n, m, t, bad;
    initial pa7 = 1'b0;
    always @(posedge clk) begin
        cycle = cycle + 1;
        if (ep1 > 0 && !stall) ep1 = ep1 - 1;      // the host takes EP1's buffer within ~10 us
    end

    task clocks(input integer k); repeat (k) @(posedge clk); endtask
    task jitter; clocks(4 * ($unsigned($random(seed)) % 6)); endtask
    task fail(input [8*40-1:0] what);
        begin
            errors = errors + 1;
            if (errors <= 10) $display("ERROR cpu_model: %0s (packet %0d) at %0t", what, taken, $time);
        end
    endtask

    task take;
        begin
            pa7 <= #3 1'b1;
            if (hang_n != 0 && taken == hang_n - 1 && timeouts == 0) begin
                timeouts = 1; clocks(hang_cyc); pa7 <= #3 1'b0;
            end else begin
                t = cycle;
                clocks(28);
                while (slrd && cycle - t < 2000) clocks(28);
                if (cycle - t > maxwait) maxwait = cycle - t;
                if (cycle - t > 700) fail("no grant");
                jitter;
                pa7 <= #3 1'b0;                    // clock edge 0
                bad = 0;
                for (n = 1; n <= 16 + 16 * 63 + 5; n = n + 1) begin
                    @(posedge clk); h[n] = fd;
                    if (slwr !== 1'b0) bad = 1;
                end
                if (bad) fail("SLWR while the CPU reads");
                bad = 0;
                for (n = 0; n < 64; n = n + 1) begin
                    pk[511 - 8 * n -: 8] = h[16 + 16 * n];
                    for (m = 8; m <= 21; m = m + 1) if (h[16 * n + m] !== h[16 + 16 * n]) bad = 1;
                end
                if (bad || ^pk === 1'bx) fail("a byte is not stable around its sample point");
                ring[wr] = pk; wr = (wr + 1) % RING; cnt = cnt + 1; taken = taken + 1;
                if (cnt > rmax) rmax = cnt;
            end
        end
    endtask

    always begin
        clocks(28); jitter;
        if (busy) ;
        else if (on && slrd === 1'b1 && cnt < RING) take;
        if (!busy && cnt > 0 && ep1 == 0) begin
            clocks(1300);                          // ring -> EP1 IN
            if (fh != 0) $fwrite(fh, "A %0d %0128x\n", cycle, ring[rd]);
            rd = (rd + 1) % RING; cnt = cnt - 1; ep1 = 480;
        end
    end
endmodule
