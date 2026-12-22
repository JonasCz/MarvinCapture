// tb_usbtest: the whole usbtest image against fx2_model, an I2C master and the FX2's CPU (acap_cpu_model.v).
// The packet file (out/.../packets.txt) is checked by tests/engine/usbtest_packets.c (run_usbtest.sh),
// which needs the "C" (settings), "G" (the unit's counters after a run) and "N" (new stream) lines written
// here; this bench checks the registers and the pins itself ("ERROR ..." lines).
//
// plusargs: +pat=N +len=N +rate_a=N +rate_b=N +na=N +nb=N (records - 1) +burst=1 +flat=1 +aud=0 +aper=N
//           (registers 20-2a)  +direct=1 (audio into EP6, register 05 b4)  +run=US generator on
//           +host=N IFCLK per packet the host takes (600 = 41 MB/s)
//           +stall_at=US +stall=US +stall_n=N +stall_gap=US   the host takes nothing
//           +left=1       audio left in EP6 at the end is no error
//           +fast=1       half way, the generator off and on again at once (no drain between: "F" line)
//           +flip_at=US   register 20 b3 (flat out) set US into the run, while a dropped record is skipped
//           +peaks=1      a second run without stalls, the first run's registers 30-33 not read
//           +restart=1    two more runs: the generator off and on, then streams off and on
//           +corrupt_fd=N one bit of FD flipped on the N-th byte the FPGA writes
//           +corrupt_fifo=N one bit flipped in the N-th data byte on its way into the record FIFO
`timescale 1ns/1ps
module tb_usbtest;
    localparam T = 400;                      // quarter of an I2C bit
    reg ifclk = 0;
    always #(500.0 / 48) ifclk = ~ifclk;

    wire flaga, flagb, flagc, flagd, pa7;
    reg  m_scl = 1, m_sda = 1;
    wire sda;
    assign sda = m_sda ? 1'bz : 1'b0;
    pullup (sda);
    wire sda_bus = sda;
    wire [7:0] fd; wire slrd, slwr, sloe, pktend; wire [1:0] fifoadr;
    reg  pa3 = 0, stall = 0;
    integer fails = 0, j;
    reg [7:0] wbuf [0:63]; reg [7:0] rbuf [0:63];

    usbtest dut (
        .ifclk(ifclk), .fd(fd), .slrd(slrd), .slwr(slwr), .sloe(sloe), .fifoadr(fifoadr), .pktend(pktend),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(pa7), .fx2_pa3(pa3), .i2c_scl(m_scl), .i2c_sda(sda));

    reg  cpu_on = 0;
    acap_cpu_model cpu (.clk(ifclk), .on(cpu_on), .slrd(slrd), .slwr(slwr), .fd(fd), .stall(stall),
        .busy(1'b0), .hang_n(32'd0), .hang_cyc(32'd0), .pa7(pa7));

    reg  [15:0] host_cyc = 600;
    reg  [7:0]  fdmask = 0;
    wire [7:0]  fd_x = fdmask != 0 ? fd ^ fdmask : fd;    // FD as the FX2 sees it
    fx2_model #(.FLAG_DLY(4), .PARTIAL_OK(1)) fx2 (
        .ifclk(ifclk), .fd(fd_x), .slwr(slwr), .slrd(1'b0), .sloe(sloe), .fifoadr(fifoadr),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .flagd(flagd),
        .fifo_rst(pa3), .stall_all(stall), .stall_ep2(1'b0), .stall_ep6(1'b0), .host_cyc(host_cyc), .pktend(1'b0));

    `include "i2c_master.vh"
    task wr1(input [7:0] r, input [7:0] v); begin wbuf[0] = v; i2c_write(r, 1); end endtask

    task error(input [8*60-1:0] what);
        begin fails = fails + 1; if (fails <= 20) $display("ERROR %0s at %0t", what, $time); end
    endtask

    // ------------------------------------------------------------ pins
    integer pin_bad = 0;
    always @(posedge ifclk) if (!dut.rst && (pktend !== 1'b0 || sloe !== 1'b0 || ^slrd === 1'bx ||
                                            (!dut.on && !dut.u_pkt.fd_oe && fd !== 8'bzzzzzzzz))) pin_bad = pin_bad + 1;

    // ------------------------------------------------------------ fault injection
    integer corrupt_fd = 0, corrupt_fifo = 0, n_wr = 0, n_dat = 0;
    always @(negedge ifclk) begin
        fdmask <= 0;
        if (slwr === 1'b1) begin
            n_wr = n_wr + 1;
            if (n_wr == corrupt_fd) fdmask <= 8'h04;
        end
    end
    always @(negedge ifclk)
        if (dut.u_gen.we && (dut.u_gen.st == 3'd4 || dut.u_gen.st == 3'd5) && dut.u_gen.olen > 12'd12) begin
            n_dat = n_dat + 1;
            if (n_dat == corrupt_fifo) begin
                force dut.v_wd = dut.u_gen.wd ^ 8'h20;
                @(posedge ifclk) #2 release dut.v_wd;
            end
        end

    // ------------------------------------------------------------ the true sample count
    // samples toggled into acap_aud since the generator's start; "S <record> <count>" at each record's start,
    // for the header's sample index (the count, or one less while the last sample is on its way)
    integer n_tog = 0, n_start = 0, fast_armed = 0;
    reg     tog_d = 0;
    reg [2:0] st_d = 0;
    reg [15:0] tog_adm;
    always @(negedge ifclk) begin
        if (dut.smp_tog !== tog_d) n_tog = n_tog + 1;
        tog_d = dut.smp_tog;
        if (st_d == 3'd2 && (dut.u_gen.st == 3'd3 || dut.u_gen.st == 3'd7))
            $fwrite(fx2.fh, "S %0d %0d\n", dut.u_gen.n_rec, tog_adm);
        st_d = dut.u_gen.st; tog_adm = n_tog;
        if (dut.u_gen.start) begin
            // a restart without a drain: the run before, as it ends ("F records samples cut dropped")
            if (fast_armed != 0) $fwrite(fx2.fh, "F %0d %0d %0d 0\n", dut.u_gen.n_rec, n_tog, dut.u_gen.n_cut);
            n_start = n_start + 1; n_tog = 0;
        end
    end
    // register 20 written while a dropped record is skipped
    integer n_flip_skip = 0;
    always @(posedge ifclk) if (dut.img_wr && dut.img_addr == 8'h20 && dut.u_gen.st == 3'd7) n_flip_skip = n_flip_skip + 1;

    // ------------------------------------------------------------ host stalls
    integer stall_at = -1, stall_us = 0, stall_n = 1, stall_gap = 1000;
    event go;
    always @(go) if (stall_at >= 0) begin
        #(stall_at * 1000);
        repeat (stall_n) begin
            stall = 1; #(stall_us * 1000); stall = 0;
            #(stall_gap * 1000);
        end
    end

    integer pat = 0, len = 1426, rate_a = 30667, rate_b = 30667, na = 0, nb = 0, burst = 0, flat = 0, aud = 1,
            aper = 999, direct = 0, run_us = 8000, restart = 0, host = 600, left = 0,
            fast = 0, flip_at = 0, peaks = 0, read_peaks = 1;
    reg [31:0] r_cut, r_rec, r_smp, r_drop, drop0;
    reg [15:0] r_hw, r_wait;

    task rd32(input [7:0] r, output [31:0] v);
        begin i2c_read(r, 4); v = {rbuf[3], rbuf[2], rbuf[1], rbuf[0]}; end
    endtask

    task config_regs;
        begin
            wbuf[0] = {3'd0, burst != 0, flat != 0, aud != 0, pat[1:0]};
            wbuf[1] = len[7:0]; wbuf[2] = len[15:8];
            wbuf[3] = rate_a[7:0]; wbuf[4] = rate_a[15:8];
            wbuf[5] = rate_b[7:0]; wbuf[6] = rate_b[15:8];
            wbuf[7] = na; wbuf[8] = nb;
            wbuf[9] = aper[7:0]; wbuf[10] = aper[15:8];
            i2c_write(8'h20, 11);
            i2c_read(8'h20, 11);
            for (j = 0; j < 11; j = j + 1) if (rbuf[j] !== wbuf[j]) error("register 20-2a read back");
        end
    endtask

    // one run of the generator, from 04 b1 on to everything read by the host
    // registers 30-33 against what the run did: the FIFO's high-water and the longest wait (units of 16
    // clocks = 1/3 us)
    task check_peaks;
        integer L, rate, buf_us, wait_us, lo, hi;
        begin
            L = (len < 16 ? 16 : len > 3072 ? 3072 : len) + 12;
            rate = (rate_a > rate_b && burst != 0 ? rate_b : rate_a) * 48 / 65536;    // bytes per us, the lower
            wait_us = r_wait / 3;
            if (stall_at >= 0) begin
                // the FX2's buffers (4 KB) and the FIFO's first 500 bytes fill before anything waits
                buf_us = 4600 / (flat != 0 ? 40 : rate) + 50;
                if (wait_us < stall_us - buf_us || wait_us > stall_us + 100) error("wait 32 does not fit the stall");
            end else if (wait_us > 60) error("wait 32 without a stall");
            // a stall or flat out fills the FIFO (to the margin); else: one record, a packet, the audio copy
            if (stall_at >= 0 || flat != 0) begin lo = 5500; hi = 5632; end
            else begin lo = L; hi = L + 1500; end
            if (r_hw < lo || r_hw > hi) begin error("high-water 30"); $display("  high-water %0d, not %0d..%0d", r_hw, lo, hi); end
        end
    endtask

    task one_run;
        integer quiet, t;
        reg [31:0] cut2;
        begin
            $fwrite(fx2.fh, "C %0d %0d %0d %0d %0d %0d %0d %0d %0d\n", pat, len < 16 ? 16 : len > 3072 ? 3072 : len,
                    rate_a, rate_b, na, nb, burst, flat != 0 || flip_at > 0, aud == 0 ? 0 : aper < 15 ? 16 : aper + 1);
            rd32(8'h10, drop0);
            wr1(8'h04, 8'h03);
            -> go;
            if (flip_at > 0) begin
                #(flip_at * 1000);
                wr1(8'h20, {3'd0, burst != 0, 1'b1, aud != 0, pat[1:0]});
                if (n_flip_skip == 0) error("register 20 was not written during a skip");
                #((run_us - flip_at) * 1000);
            end else if (fast != 0) begin
                #(run_us * 500);
                fast_armed = 1;
                wr1(8'h04, 8'h01);
                wr1(8'h04, 8'h03);
                #(run_us * 500);
                fast_armed = 0;
                if (n_start < 2) error("the generator did not restart");
            end else #(run_us * 1000);
            wr1(8'h04, 8'h01);
            // drain: until nothing has been left anywhere for 2 ms (the FIFO's flush timer is 1 ms)
            quiet = 0; t = 0;
            while (quiet < 20 && t < 1000) begin
                #100000; t = t + 1;
                if (stall || dut.u_gen.st != 0 || dut.u_gen.au || dut.v_cnt != 0 || dut.a_rdy || cpu.cnt != 0 ||
                    fx2.nfull[0] != 0 || fx2.nfull[1] != 0) quiet = 0; else quiet = quiet + 1;
            end
            if (t >= 1000) error("the generator did not drain");
            // (+left=1: the direct audio route after lost samples: the audio packets are then no multiple of
            // eight, and the last ones stay in EP6's buffer, as with acap)
            if (fx2.fill[0] != 0 || (fx2.fill[1] != 0 && left == 0)) error("a partial packet left in the FX2");
            if (fx2.fill[1] != 0) $display("  left in EP6: %0d bytes of audio", fx2.fill[1]);
            if (read_peaks != 0) begin i2c_read(8'h30, 4); r_hw = {rbuf[1], rbuf[0]}; r_wait = {rbuf[3], rbuf[2]}; end
            rd32(8'h34, r_cut); rd32(8'h38, r_rec); rd32(8'h3c, r_smp); rd32(8'h10, r_drop);
            // one read of 34-3f gives the same values
            i2c_read(8'h34, 12);
            if ({rbuf[3], rbuf[2], rbuf[1], rbuf[0]} !== r_cut || {rbuf[7], rbuf[6], rbuf[5], rbuf[4]} !== r_rec ||
                {rbuf[11], rbuf[10], rbuf[9], rbuf[8]} !== r_smp) error("registers 34-3f, one read");
            if (read_peaks != 0) begin
                check_peaks;
                i2c_read(8'h30, 4);          // cleared by the read before
                if ({rbuf[3], rbuf[2], rbuf[1], rbuf[0]} !== 32'd0) error("registers 30-33 not cleared by reading");
            end
            if (aud == 0 && r_smp != 0) error("samples with audio off");
            $display("  regs: records %0d cut %0d dropped %0d samples %0d high-water %0d wait %0d (%0d us)", r_rec,
                     r_cut, r_drop - drop0, r_smp, r_hw, r_wait, r_wait / 3);
            $fwrite(fx2.fh, "G %0d %0d %0d %0d\n", r_rec, r_smp, r_cut, r_drop - drop0);
        end
    endtask

    initial begin
        if (!$value$plusargs("pat=%d", pat)) pat = 0;
        if (!$value$plusargs("len=%d", len)) len = 1426;
        if (!$value$plusargs("rate_a=%d", rate_a)) rate_a = 30667;
        if (!$value$plusargs("rate_b=%d", rate_b)) rate_b = 30667;
        if (!$value$plusargs("na=%d", na)) na = 0;
        if (!$value$plusargs("nb=%d", nb)) nb = 0;
        if (!$value$plusargs("burst=%d", burst)) burst = 0;
        if (!$value$plusargs("flat=%d", flat)) flat = 0;
        if (!$value$plusargs("aud=%d", aud)) aud = 1;
        if (!$value$plusargs("aper=%d", aper)) aper = 999;
        if (!$value$plusargs("direct=%d", direct)) direct = 0;
        if (!$value$plusargs("run=%d", run_us)) run_us = 8000;
        if (!$value$plusargs("restart=%d", restart)) restart = 0;
        if (!$value$plusargs("host=%d", host)) host = 600;
        if (!$value$plusargs("left=%d", left)) left = 0;
        if (!$value$plusargs("fast=%d", fast)) fast = 0;
        if (!$value$plusargs("flip_at=%d", flip_at)) flip_at = 0;
        if (!$value$plusargs("peaks=%d", peaks)) peaks = 0;
        if (!$value$plusargs("stall_at=%d", stall_at)) stall_at = -1;
        if (!$value$plusargs("stall=%d", stall_us)) stall_us = 0;
        if (!$value$plusargs("stall_n=%d", stall_n)) stall_n = 1;
        if (!$value$plusargs("stall_gap=%d", stall_gap)) stall_gap = 1000;
        if (!$value$plusargs("corrupt_fd=%d", corrupt_fd)) corrupt_fd = 0;
        if (!$value$plusargs("corrupt_fifo=%d", corrupt_fifo)) corrupt_fifo = 0;
        host_cyc = host;
        fx2.open_file("packets.txt");
        cpu.fh = fx2.fh;
        #20000;
        i2c_read(8'h00, 4);
        if ({rbuf[0], rbuf[1], rbuf[2], rbuf[3]} !== 32'h4d060201) error("identity registers 00-03");
        i2c_read(8'h20, 11);
        if ({rbuf[0], rbuf[2], rbuf[1], rbuf[4], rbuf[3], rbuf[6], rbuf[5], rbuf[7], rbuf[8], rbuf[10], rbuf[9]}
            !== {8'h00, 16'd1440, 16'h4000, 16'h4000, 8'd0, 8'd0, 16'd999}) error("register defaults 20-2a");
        i2c_read(8'h30, 16);
        for (j = 0; j < 16; j = j + 1) if (rbuf[j] !== 8'h00) error("register defaults 30-3f");
        if (fd !== 8'bzzzzzzzz) error("FD driven before the streams are on");
        wr1(8'h05, direct != 0 ? 8'h10 : 8'h00);
        config_regs;
        cpu_on = direct == 0;
        read_peaks = peaks == 0;
        one_run;
        if (peaks != 0) begin
            // the peaks of the stalled run are still in 30-33: the next run's start clears them
            stall_at = -1; read_peaks = 1;
            one_run;
        end
        if (restart != 0) begin
            // the generator again, the stream stays on
            pat = 2; len = 551; rate_a = 12000; config_regs;
            stall_at = -1;
            one_run;
            // streams off and on
            wr1(8'h04, 8'h00);
            #200000;
            if (fd !== 8'bzzzzzzzz) error("FD driven with the streams off");
            $fwrite(fx2.fh, "N\n");
            pat = 0; len = 1738; rate_a = 37333; config_regs;
            one_run;
        end
        wr1(8'h04, 8'h00);
        #100000;
        if (fd !== 8'bzzzzzzzz) error("FD driven with the streams off");
        // PA3 (the interlock) takes the streams away
        wr1(8'h04, 8'h03);
        #500000;
        pa3 = 1; #2000;
        if (dut.on !== 1'b0 || fd !== 8'bzzzzzzzz || slwr !== 1'b0) error("PA3 does not stop the streams");
        if (pin_bad != 0) error("PKTEND / SLOE / SLRD / FD");
        $display("  fx2_model errors %0d, cpu_model errors %0d (packets %0d), bench errors %0d, time %0t", fx2.errors,
                 cpu.errors, cpu.taken, fails, $time);
        if (fails == 0 && fx2.errors == 0 && cpu.errors == 0) $display("BENCH OK");
        $finish;
    end

    initial begin #400_000_000; $display("ERROR timeout"); $finish; end
endmodule
