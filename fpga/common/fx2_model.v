// fx2_model (simulation only): the FX2 side of the slave FIFO in alt setting 3, as our images use
// it (docs/handoff/stream-format.md section 1): EP2 and EP6, each a quad-buffered 512-byte AUTOIN
// FIFO, written by the FPGA on IFCLK; flags of the FIFOADR-selected FIFO (FLAGB = full,
// FLAGC = empty, active-high) with a delay of FLAG_DLY IFCLK cycles; a host that takes one committed
// packet every HOST_CYC cycles from whichever endpoint has one (alternating), unless stalled.
//
// Checks (each prints "ERROR fx2_model ..." and counts in `errors`):
//   - SLWR while the addressed FIFO has all four buffers committed (a write into a full FIFO)
//   - SLWR with FIFOADR 01/11, FD not driven (x/z) during SLWR, SLRD or SLOE active
//   - FIFOADR changed while the previously addressed FIFO holds a partial packet (not 512-aligned)
//   - FIFOADR setup/hold around SLWR (FX2 tSFA 25 ns, tFAH 10 ns): FIFOADR must have the same value
//     at the clock edge before, at, and after every edge that samples SLWR high (registered pins
//     change just after an edge, so a change on the sampling edge itself is a hold violation)
// Every packet the host takes is written to `file` as "P <ep 2|6> <cycle> <1024 hex digits>".
module fx2_model #(
    parameter integer FLAG_DLY   = 4
) (
    input  wire       ifclk,
    input  wire [7:0] fd,
    input  wire       slwr,
    input  wire       slrd,
    input  wire       sloe,
    input  wire [1:0] fifoadr,
    output wire       flaga,
    output wire       flagb,
    output wire       flagc,
    output wire       flagd,
    // host behaviour (driven by the testbench)
    input  wire       fifo_rst,       // FX2 FIFO reset (an alt-setting change): partial packets discarded
    input  wire       stall_all,
    input  wire       stall_ep2,
    input  wire       stall_ep6,
    input  wire [15:0] host_cyc
);
    reg [7:0] buf_mem [0:1][0:4][0:511];   // per EP: slots 0..3 committed ring, fill in a separate slot 4
    integer nfull [0:1];
    integer head  [0:1];
    integer fill  [0:1];
    integer errors, cycle, pkts2, pkts6, host_t, pref, fh, i, e, slot;
    reg [1:0] last_adr;
    reg [15:0] pipe_full, pipe_empty;

    initial begin
        nfull[0] = 0; nfull[1] = 0; head[0] = 0; head[1] = 0; fill[0] = 0; fill[1] = 0;
        errors = 0; cycle = 0; pkts2 = 0; pkts6 = 0; host_t = 0; pref = 0; last_adr = 2'b00;
        pipe_full = 0; pipe_empty = 16'hffff;
        fh = 0;
    end

    task open_file(input [8*256-1:0] name);
        begin fh = $fopen(name, "w"); end
    endtask

    wire wr  = slwr;                // strobes active-high (vendor firmware)
    wire rdx = slrd;
    wire oex = sloe;
    reg  [1:0] adr_prev = 2'b00;
    reg        wr_prev  = 1'b0;

    assign flagb = pipe_full[FLAG_DLY-1];
    assign flagc = pipe_empty[FLAG_DLY-1];
    assign flaga = 1'b0;
    assign flagd = 1'b1;          // INTA# idle

    function integer epi(input [1:0] a);
        epi = a[1];
    endfunction

    always @(posedge ifclk) begin
        cycle = cycle + 1;
        if (rdx === 1'b1 || oex === 1'b1) begin
            if (errors < 20) $display("ERROR fx2_model: SLRD/SLOE active at cycle %0d", cycle);
            errors = errors + 1;
        end
        if (wr === 1'b1 && fifoadr !== adr_prev) begin
            $display("ERROR fx2_model: FIFOADR setup: changed at the edge before SLWR at cycle %0d", cycle);
            errors = errors + 1;
        end
        if (wr_prev === 1'b1 && fifoadr !== adr_prev) begin
            $display("ERROR fx2_model: FIFOADR hold: changed on the edge that sampled SLWR at cycle %0d", cycle);
            errors = errors + 1;
        end
        adr_prev = fifoadr;
        wr_prev  = wr;
        if (fifo_rst === 1'b1) begin fill[0] = 0; fill[1] = 0; end
        if (fifoadr !== last_adr) begin
            if (fill[epi(last_adr)] != 0 && fifo_rst !== 1'b1) begin
                $display("ERROR fx2_model: FIFOADR changed with %0d bytes of a packet in EP%0d at cycle %0d",
                         fill[epi(last_adr)], epi(last_adr) ? 6 : 2, cycle);
                errors = errors + 1;
            end
            last_adr = fifoadr;
        end
        if (wr === 1'b1) begin
            if (fifoadr[0] !== 1'b0 || ^fifoadr === 1'bx) begin
                $display("ERROR fx2_model: SLWR with FIFOADR %b at cycle %0d", fifoadr, cycle);
                errors = errors + 1;
            end else begin
                e = fifoadr[1];
                if (^fd === 1'bx) begin
                    $display("ERROR fx2_model: FD not driven during SLWR at cycle %0d", cycle);
                    errors = errors + 1;
                end
                if (nfull[e] == 4) begin
                    if (errors < 20) $display("ERROR fx2_model: SLWR into a full FIFO (EP%0d) at cycle %0d", e ? 6 : 2, cycle);
                    errors = errors + 1;
                end else begin
                    buf_mem[e][4][fill[e]] = fd;
                    fill[e] = fill[e] + 1;
                    if (fill[e] == 512) begin
                        slot = (head[e] + nfull[e]) % 4;
                        for (i = 0; i < 512; i = i + 1) buf_mem[e][slot][i] = buf_mem[e][4][i];
                        nfull[e] = nfull[e] + 1;
                        fill[e] = 0;
                    end
                end
            end
        end else if (wr !== 1'b0) begin
            $display("ERROR fx2_model: SLWR is %b at cycle %0d", slwr, cycle);
            errors = errors + 1;
        end
        // host
        if (host_t > 0) host_t = host_t - 1;
        if (host_t == 0 && !stall_all) begin
            e = -1;
            if (pref == 0) begin
                if (nfull[0] > 0 && !stall_ep2) e = 0; else if (nfull[1] > 0 && !stall_ep6) e = 1;
            end else begin
                if (nfull[1] > 0 && !stall_ep6) e = 1; else if (nfull[0] > 0 && !stall_ep2) e = 0;
            end
            if (e >= 0) begin
                if (fh != 0) begin
                    $fwrite(fh, "P %0d %0d ", e ? 6 : 2, cycle);
                    for (i = 0; i < 512; i = i + 1) $fwrite(fh, "%02x", buf_mem[e][head[e]][i]);
                    $fwrite(fh, "\n");
                end
                if (e) pkts6 = pkts6 + 1; else pkts2 = pkts2 + 1;
                head[e] = (head[e] + 1) % 4;
                nfull[e] = nfull[e] - 1;
                pref = 1 - e;
                host_t = host_cyc;
            end
        end
        // flags of the addressed FIFO, delayed
        pipe_full  = {pipe_full[14:0],  (fifoadr[1] === 1'b1) ? (nfull[1] == 4) : (nfull[0] == 4)};
        pipe_empty = {pipe_empty[14:0], (fifoadr[1] === 1'b1) ? (nfull[1] == 0 && fill[1] == 0) : (nfull[0] == 0 && fill[0] == 0)};
    end
endmodule
