// pci_target: the FPGA as "host memory" for the FW3226's DMA (docs/reference/fpga-dv.md#target-host-memory).
//
// Claims memory cycles (Memory Read 0110, Write 0111, Read Multiple 1100, Read Line 1110, Write and
// Invalidate 1111) with addr[31:18] == TGT_BASE[31:18], medium DEVSEL# (sampled at A+2), while `en`
// (the FW3226 may be mastering and the target is enabled). Regions by addr[17:16]:
//   0  synthesized: read data from the image through syn_addr / syn_data (descriptors made of
//      constants and registers); writes forwarded as events
//   1  RAM: one M4K (2^RAM_AW quadlets, mirrored over the region), read and written by the chip;
//      writes are stored AND forwarded as events; the host fills it through the tunnel (loc_*)
//   2  write-through: writes forwarded as events, reads return 0
//   3  not claimed (the FW3226 sees a master abort); with IR_SINK = 1 (dv phase 2): the IR sink: claimed,
//      writes go out on the IR port (ir_we with the data on ad_i at that edge) and are accepted only
//      while ir_ready (else Retry), independently of the event slot; reads return 0
// IR_SINK = 1 also swallows writes to region 0 below offset 0x100 (the synthesized IR descriptors'
// status writebacks) while wb_drop is high, instead of making them events.
// IT_SRC = 1 (dvout, phase 3: docs/reference/fpga-dv.md#block-assignment-and-freeing): region 3 is claimed and its
// reads return syn_data (the image decodes syn_rgn / syn_addr: the IT packet ring), like region 0; a
// write to region 0 at offset >= 0x1000 (the IT descriptors' status writebacks) is taken at once
// (TRDY#, never Retry) and goes out on the writeback port (wb_we with the data on ad_i, the address in
// syn_addr) instead of becoming an event, unless wb_fwd (debug: then it is an event as before). Region-3
// writes are events. The image shares the RAM (the IT block table and template, xm_*): while the address is
// outside region 1 its read port follows xm_ra (data on loc_rdata one clock later, the timing of syn_data); xm_we
// writes one quadlet, allowed only in a claimed read of region 0 / 3 or while neither `active` nor loc_we is high.
// IT_SRC = 0 (default): exactly the behaviour above.
// Every data phase is the last one: TRDY# and STOP# are asserted together (disconnect with data),
// so a burst becomes a series of single-quadlet transactions. A write is accepted only when the
// event slot is free (else Retry: STOP# without TRDY#, nothing lost); the slot is emptied by the
// core's record serializer (ev_take). Reads take one wait state (RAM latency).
// Outputs are registers (IOE output registers in a fit). DEVSEL#/TRDY#/STOP# are driven high for
// one clock before they are released (sustained tri-state); AD is driven on reads only, from the
// clock after the turnaround (A+1) until the clock after the last data phase.
// Switched off: `kill` (a fault: another driver on a line we drive) releases every pin at the next
// edge. `soft` (the layer switched off, pci_core SOFT_OFF = 1) keeps the PCI rules: no new claim (a
// cycle still in decode is left unclaimed: master abort for the FW3226); a claimed cycle runs to its
// normal end (the master completes its data phase against our TRDY#/STOP#), but after OFF_CLKS
// clocks under `soft` DEVSEL#/TRDY#/STOP# are driven high for one clock and released anyway.
module pci_target #(
    parameter [31:0]  TGT_BASE = 32'h0100_0000,
    parameter integer RAM_AW   = 7,
    parameter integer OFF_CLKS = 15,
    parameter integer IR_SINK  = 0,
    parameter integer IT_SRC   = 0
) (
    input  wire        clk,
    input  wire        rst,
    input  wire        kill,
    input  wire        soft,
    input  wire        en,
    // pins (raw, sampled at the edge)
    input  wire [31:0] ad_i,
    input  wire [3:0]  cbe_i,
    input  wire        frame_n,
    input  wire        irdy_n,
    output reg  [31:0] ad_o,
    output reg         ad_oe,
    output reg         trdy_o,
    output reg         trdy_oe,
    output reg         devsel_o,
    output reg         devsel_oe,
    output reg         stop_o,
    output reg         stop_oe,
    output reg         par_o,             // PAR for our read data: one clock behind AD
    output reg         par_oe,
    // synthesized region
    output reg  [15:2] syn_addr,          // valid from the edge after the address phase
    output wire [1:0]  syn_rgn,           // the region of that address (IT_SRC: region 0 or 3 reads)
    input  wire [31:0] syn_data,          // needed one clock later
    // local RAM port (tunnel ops 4/5; only while the target is idle)
    input  wire        loc_we,
    input  wire        loc_re,
    input  wire [RAM_AW-1:0] loc_addr,
    input  wire [31:0] loc_wdata,
    output wire [31:0] loc_rdata,
    // event slot (one DMA write quadlet)
    output reg         ev_valid,
    input  wire        ev_take,
    output reg  [31:0] ev_addr,
    output reg  [3:0]  ev_be,
    output reg  [31:0] ev_data,
    // IR sink (IR_SINK = 1): ir_we pulses at the data transfer of a region-3 write (the quadlet is
    // ad_i at that edge, byte enables ignored: the FW3226 writes whole quadlets); a write is claimed
    // with TRDY# only if ir_ready was high one edge after the address phase, else Retry
    input  wire        ir_ready,
    output wire        ir_we,
    input  wire        wb_drop,
    // IT writebacks (IT_SRC = 1): wb_we pulses at the data transfer of a region-0 write at >= 0x1000
    input  wire        wb_fwd,
    output wire        wb_we,
    // the image's share of the RAM (IT_SRC = 1; see above)
    input  wire [RAM_AW-1:0] xm_ra,
    input  wire        xm_we,
    input  wire [RAM_AW-1:0] xm_wa,
    input  wire [31:0] xm_wd,
    input  wire [3:0]  xm_be,
    // counters
    output reg  [15:0] n_reads,
    output reg  [15:0] n_writes,
    output reg  [15:0] n_retries,
    output wire        active
);
    localparam T_IDLE = 3'd0, T_DEC = 3'd1, T_RD1 = 3'd2, T_DATA = 3'd3, T_END = 3'd4, T_WAIT = 3'd5;
    reg [2:0]  st;
    reg [31:0] addr;                     // [31:18] = TGT_BASE's (constant): the window match is in hit_w
    reg        hit_w;                    // the address phase's AD[31:18] == TGT_BASE[31:18]
    reg [3:0]  cmd;
    reg        frame_q, irdy_q;          // previous edge
    reg        wr;
    reg  [4:0] scnt;                      // clocks under `soft` in a claimed cycle
    assign active = (st != T_IDLE);

    // ---------------------------------------------------------------- RAM (simple dual port)
`ifdef __ICARUS__
    reg [31:0] ram [0:(1 << RAM_AW) - 1];
`endif
    reg [31:0] ram_q;
    wire       t_xfer  = (st == T_DATA) && !irdy_n && !trdy_o;
    wire       t_ramwr = t_xfer && wr && (addr[17:16] == 2'd1);
    wire       x_we    = (IT_SRC != 0) && xm_we;
    wire       ram_we  = loc_we || t_ramwr || x_we;
    wire [RAM_AW-1:0] wa = loc_we ? loc_addr : x_we ? xm_wa : addr[RAM_AW+1:2];
    wire [31:0]       wd = loc_we ? loc_wdata : x_we ? xm_wd : ad_i;
    wire [3:0]        wb = loc_we ? 4'hf : x_we ? xm_be : ~cbe_i;
    wire [RAM_AW-1:0] ra = loc_re ? loc_addr : ((IT_SRC != 0) && addr[17:16] != 2'd1) ? xm_ra : addr[RAM_AW+1:2];
`ifdef __ICARUS__
    // simulation model of the M4K below
    always @(posedge clk) begin
        if (ram_we) begin
            if (wb[0]) ram[wa][7:0]   <= wd[7:0];
            if (wb[1]) ram[wa][15:8]  <= wd[15:8];
            if (wb[2]) ram[wa][23:16] <= wd[23:16];
            if (wb[3]) ram[wa][31:24] <= wd[31:24];
        end
        ram_q <= ram[ra];
    end
`else
    // Quartus 11.0 does not infer byte enables from Verilog-2001: one M4K, simple dual port, x32
    // with byte enables, read address registered, output unregistered (same timing as above)
    wire [31:0] ram_qw;
    always @(*) ram_q = ram_qw;
    altsyncram #(
        .operation_mode("DUAL_PORT"), .intended_device_family("Cyclone"), .ram_block_type("M4K"),
        .width_a(32), .widthad_a(RAM_AW), .numwords_a(1 << RAM_AW), .width_byteena_a(4),
        .width_b(32), .widthad_b(RAM_AW), .numwords_b(1 << RAM_AW),
        .address_reg_b("CLOCK0"), .outdata_reg_b("UNREGISTERED"),
        .read_during_write_mode_mixed_ports("DONT_CARE"), .lpm_type("altsyncram")
    ) u_ram (
        .clock0(clk), .wren_a(ram_we), .address_a(wa), .data_a(wd), .byteena_a(wb),
        .address_b(ra), .q_b(ram_qw));
`endif
    assign loc_rdata = ram_q;

    wire mem_cmd = (cbe_i == 4'b0110) || (cbe_i == 4'b0111) || (cbe_i == 4'b1100) ||
                   (cbe_i == 4'b1110) || (cbe_i == 4'b1111);
    wire ir_reg = (IR_SINK != 0) && (addr[17:16] == 2'd3);
    wire hit = hit_w && ((addr[17:16] != 2'd3) || (IR_SINK != 0) || (IT_SRC != 0));
    assign ir_we = t_xfer && wr && ir_reg;
    wire wb_sw = (IR_SINK != 0) && wb_drop && (addr[17:16] == 2'd0) && (addr[15:8] == 8'd0);
    wire it_wb = (IT_SRC != 0) && !wb_fwd && (addr[17:16] == 2'd0) && (addr[15:12] != 4'd0);
    assign wb_we = t_xfer && wr && it_wb;
    assign syn_rgn = addr[17:16];

    // synthesis translate_off
    always @(posedge clk) if (!rst && x_we && (loc_we || t_ramwr)) begin
        $display("ERROR pci_target: the image's RAM write collides at %0t", $time); $stop;
    end
    initial begin
        st = T_IDLE; ad_oe = 1'b0; trdy_oe = 1'b0; devsel_oe = 1'b0; stop_oe = 1'b0;
        trdy_o = 1'b1; devsel_o = 1'b1; stop_o = 1'b1; ev_valid = 1'b0; frame_q = 1'b1; irdy_q = 1'b1;
        par_oe = 1'b0; par_o = 1'b0;
    end
    // synthesis translate_on

    // PAR one clock behind the AD we drive (with the master's C/BE# of that clock)
    always @(posedge clk) begin
        par_o  <= ^{ad_o, cbe_i};
        par_oe <= ad_oe && !rst && !kill;
    end

    always @(posedge clk) begin
        frame_q <= frame_n;
        irdy_q  <= irdy_n;
        if (ev_take) ev_valid <= 1'b0;
        if (rst || kill) begin
            st <= T_IDLE; ad_oe <= 1'b0; trdy_oe <= 1'b0; devsel_oe <= 1'b0; stop_oe <= 1'b0;
            trdy_o <= 1'b1; devsel_o <= 1'b1; stop_o <= 1'b1;
            if (rst) begin ev_valid <= 1'b0; n_reads <= 16'd0; n_writes <= 16'd0; n_retries <= 16'd0; end
        end else case (st)
        T_IDLE: begin
            // address phase: FRAME# asserted now, bus idle at the previous edge
            if (!frame_n && frame_q && irdy_q) begin
                addr <= {TGT_BASE[31:18], ad_i[17:0]}; syn_addr <= ad_i[15:2];
                hit_w <= (ad_i[31:18] == TGT_BASE[31:18]);
                wr <= cbe_i[0];
                st <= (en && mem_cmd) ? T_DEC : T_WAIT;
            end
        end
        T_DEC: begin                         // edge A+1: claim (DEVSEL# sampled at A+2)
            if (hit && !soft) begin
                devsel_o <= 1'b0; devsel_oe <= 1'b1;
                trdy_oe <= 1'b1; stop_oe <= 1'b1;
                if (wr) begin
                    stop_o <= 1'b0;          // disconnect with data, or retry
                    if (ir_reg ? ir_ready : (it_wb || !ev_valid || ev_take)) trdy_o <= 1'b0;
                    else n_retries <= n_retries + 16'd1;
                    st <= T_DATA;
                end else begin
                    ad_oe <= 1'b1;           // after the turnaround clock (A..A+1)
                    st <= T_RD1;
                end
            end else st <= T_WAIT;
        end
        T_RD1: begin                         // edge A+2: RAM data (read at A+1) available
            case (addr[17:16])
            2'd0:    ad_o <= syn_data;
            2'd1:    ad_o <= ram_q;
            2'd3:    ad_o <= (IT_SRC != 0) ? syn_data : 32'd0;
            default: ad_o <= 32'd0;
            endcase
            trdy_o <= 1'b0; stop_o <= 1'b0;
            st <= T_DATA;
        end
        T_DATA: begin
            if (t_xfer) begin
                trdy_o <= 1'b1;              // one quadlet per transaction
                if (wr) begin
                    if (!ir_reg && !wb_sw && !it_wb) begin
                        ev_valid <= 1'b1; ev_addr <= addr; ev_be <= ~cbe_i; ev_data <= ad_i;
                    end
                    n_writes <= n_writes + 16'd1;
                end else n_reads <= n_reads + 16'd1;
            end
            // last data phase complete (FRAME# deasserted, IRDY# asserted, TRDY# or STOP#), or the
            // master went away (bus idle)
            if ((frame_n && !irdy_n && (t_xfer || !stop_o)) || (frame_n && irdy_n)) begin
                devsel_o <= 1'b1; trdy_o <= 1'b1; stop_o <= 1'b1; ad_oe <= 1'b0;
                st <= T_END;
            end
        end
        T_END: begin                         // signals were driven high for one clock
            devsel_oe <= 1'b0; trdy_oe <= 1'b0; stop_oe <= 1'b0;
            st <= T_IDLE;
        end
        default: begin                       // T_WAIT: not ours; wait for the bus to go idle
            if (frame_n && irdy_n) st <= T_IDLE;
        end
        endcase
        // switched off in a claimed cycle that does not end: drive high for one clock, then release
        if (rst || kill || !soft || !(st == T_RD1 || st == T_DATA)) scnt <= 5'd0;
        else if (scnt == OFF_CLKS[4:0]) begin
            devsel_o <= 1'b1; trdy_o <= 1'b1; stop_o <= 1'b1; ad_oe <= 1'b0;
            st <= T_END;
        end else scnt <= scnt + 5'd1;
    end
endmodule
