// ev_drain.vh: the host side of dv_core's event drain (registers 9d-9f, a0-ff) for tb_dv, tb_dv_ir and tb_dvout,
// as p1394_transport_tunnel.c reads it: one I2C read of 3 + n bytes gives the bytes waiting, the bytes popped so
// far and n record bytes (0x00 at a record boundary = nothing there). The bytes are compared with what the core
// committed (gold), then taken apart into replies, events and notices. Needs: clk, rbuf, i2c_read, fail, dut.
    integer n_rep = 0, n_ev = 0, n_note = 0, ev_reads = 0, ev_pads = 0;
    reg [7:0]  rep_status [0:255]; reg [31:0] rep_data [0:255]; reg rep_seen [0:255]; reg [7:0] rep_order [0:1023];
    reg [31:0] ev_addr [0:8191]; reg [31:0] ev_data [0:8191]; reg [3:0] ev_be [0:8191];
    reg [31:0] ev_next = 0;
    reg [7:0]  note_kind [0:63]; reg [7:0] note_arg [0:63];
    integer    ek;
    initial for (ek = 0; ek < 256; ek = ek + 1) rep_seen[ek] = 0;

    // what the core committed
    reg [7:0] gold [0:65535]; reg [7:0] gb [0:63];
    integer   gw = 0, gr = 0, gn = 0, gi, ev_max = 0, ev_drops = 0;
    reg       gopen = 0;
    always @(posedge clk) if (!dut.rst) begin
        if (dut.u_core.s0_start) begin gopen = dut.u_core.s0_ok; gn = 0; end
        if (dut.u_core.s0_en && gopen) begin gb[gn] = dut.u_core.s0_data; gn = gn + 1; end
        if (dut.u_core.s0_abort) gopen = 0;
        if (dut.u_core.s0_commit && gopen) begin
            for (gi = 0; gi < gn; gi = gi + 1) begin gold[gw % 65536] = gb[gi]; gw = gw + 1; end
            gopen = 0;
        end
        if (dut.u_core.ev_drop) ev_drops = ev_drops + 1;
        if (dut.u_core.ev_avail > ev_max) ev_max = dut.u_core.ev_avail;
    end

    // the parser
    integer   rn = 0;                         // bytes of the current record so far
    integer   rl = 0;
    reg [7:0] rr [0:63];
    task ev_byte(input [7:0] v);
        begin
            if (gr >= gw || gold[gr % 65536] !== v) fail("event drain: byte differs from the one committed");
            gr = gr + 1;
            rr[rn] = v; rn = rn + 1;
            if (rn == 2) rl = {rr[0][3:0], rr[1]} + 2;
            if (rn > 2 && rn == rl) begin
                rn = 0;
                if (rr[0] == 8'h10 && rl == 10) begin
                    rep_status[rr[2]] = rr[3]; rep_data[rr[2]] = {rr[9], rr[8], rr[7], rr[6]};
                    rep_seen[rr[2]] = 1; rep_order[n_rep % 1024] = rr[2]; n_rep = n_rep + 1;
                end else if (rr[0] == 8'h20 && rl == 11) begin
                    ev_addr[n_ev % 8192] = {rr[5], rr[4], rr[3], rr[2]}; ev_be[n_ev % 8192] = rr[6][3:0];
                    ev_data[n_ev % 8192] = {rr[10], rr[9], rr[8], rr[7]};
                    ev_next = ev_addr[n_ev % 8192] + 4; n_ev = n_ev + 1;
                end else if (rr[0] == 8'h30 && rl == 6) begin
                    ev_addr[n_ev % 8192] = ev_next; ev_be[n_ev % 8192] = 4'hf;
                    ev_data[n_ev % 8192] = {rr[5], rr[4], rr[3], rr[2]};
                    ev_next = ev_next + 4; n_ev = n_ev + 1;
                end else if (rr[0] == 8'h40 && rl == 8) begin
                    note_kind[n_note % 64] = rr[2]; note_arg[n_note % 64] = rr[3]; n_note = n_note + 1;
                end else fail("event drain: unknown record");
            end
        end
    endtask

    integer ev_left = 0;                      // bytes known to be waiting after the last read
    integer ev_got = 0;                       // record bytes the last read brought
    integer ev_log = 0;                       // a file: "D pops(u8) waiting hex" per read
    task ev_poll;
        integer n, q;
        begin
            n = (ev_left == 0) ? 11 : (ev_left > 57) ? 57 : ev_left;
            i2c_read(8'h9d, 3 + n);
            ev_reads = ev_reads + 1;
            if ({rbuf[2], rbuf[1]} != gr % 65536) begin
                $display("  pops %0d, expected %0d", {rbuf[2], rbuf[1]}, gr % 65536); fail("event drain: pop count");
            end
            if (ev_log != 0) $fwrite(ev_log, "D %0d %0d ", gr & 255, rbuf[0]);
            ev_got = 0;
            for (q = 0; q < n; q = q + 1)
                if (rn == 0 && rbuf[3 + q] == 8'h00) ev_pads = ev_pads + 1;
                else begin
                    if (ev_log != 0) $fwrite(ev_log, "%02x", rbuf[3 + q]);
                    ev_byte(rbuf[3 + q]); ev_got = ev_got + 1;
                end
            if (ev_log != 0) $fwrite(ev_log, "\n");
            ev_left = (rbuf[0] == 8'hff) ? 255 : (rbuf[0] > ev_got) ? rbuf[0] - ev_got : 0;
        end
    endtask
    task ev_all;                              // until a read finds nothing
        begin ev_poll; while (ev_got != 0) ev_poll; end
    endtask
    task ev_reply(input [7:0] t);             // until the reply with tag t is in
        integer w;
        begin
            w = 0;
            while (!rep_seen[t] && w < 400) begin ev_poll; w = w + 1; end
        end
    endtask
