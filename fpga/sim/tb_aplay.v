// tb_aplay: the whole aplay image (fpga/aplay) against aplay_fx2_model (OUT stream from aplay_gen,
// built with the host writer src/engine/pin_aplay.c), an AC'97 codec model and a BT.656 checker.
// check_aplay.py checks the logs. Parameters:
//   MODE 0: host playout scenario (aplay_gen.c), PAL, small content window, status IN on, forced
//           underruns / early / late lines, late and missing audio, AC'97 command round trip,
//           a corrupted record at the end (sticky framing error)
//   MODE 1: NTSC, colour bars, no host stream (raster structure, bars values)
//   MODE 2: PAL, luma ramp (E7 bit-order check), tone
//   MODE 3: as MODE 0 on the NTSC raster (aplay_gen ... NTSC 1; content lines 23-30, 285-292)
// Logs (in the current directory): aplay_lines.txt, aplay_audio.txt, aplay_in.txt, aplay_tb.txt
`timescale 1ns/1ps
module tb_aplay;
    parameter integer MODE  = 0;
    parameter integer CHUNK = 2;
    parameter integer NFRAMES = 4;
    parameter integer SI = 1;             // build the status-IN path
    parameter integer MHZ = 48;           // IFCLK: 48 (aplay) or 30 (aplay30's clock; SLRD as in sim)
    localparam integer NT = (MODE == 1 || MODE == 3);    // NTSC raster
    localparam integer HOST = (MODE == 0 || MODE == 3);  // host stream from aplay_gen
    localparam T = 625;                   // quarter of a 400 kHz I2C bit
    reg ifclk = 0, llc = 0, bclk = 0;
    reg llc_run = 1, bclk_run = 1;        // MODE 2 stops LLC / BIT_CLK for the release tests
    always #(500.0 / MHZ) ifclk = ~ifclk;    // 48 MHz (our FX2 firmware) or 30 MHz
    always #18.5185 if (llc_run) llc = ~llc;
    always #40.690 if (bclk_run) bclk = ~bclk;
    reg chk_en = 1;                       // BT.656 checker and audio log on
    integer fails = 0, j, k, fh, fa, ft;

    wire [7:0] fd, vpo;
    // the SAA7113's VPO outputs on the same net: on at power-up, off before PIXOE (i2c-wr 4a 11 04)
    reg  saa_oe = 1;
    assign vpo = saa_oe ? 8'h55 : 8'hzz;
    wire dut_drv = (dut.pix_oe === 1'b1) && (dut.pixoe === 1'b1);
    always @(posedge ifclk or posedge llc) if (saa_oe && dut_drv) begin
        $display("ERROR pixel bus contention: SAA7113 VPO and the FPGA both drive at %0t", $time); fails = fails + 1;
    end
    wire slrd, slwr, sloe, pktend, flaga, flagb, flagc, ac_sync, ac_sdo;
    wire [1:0] fifoadr;
    reg  pa3 = 0, ac_sdi = 0;
    reg  m_scl = 1, m_sda = 1;
    wire sda;
    assign sda = m_sda ? 1'bz : 1'b0;
    pullup (sda);
    wire sda_bus = sda;
    reg [7:0] wbuf [0:63]; reg [7:0] rbuf [0:63];
    reg go = 0, t0 = 0;

    aplay dut (                           // status-IN path: compile with -DAPLAY_STATUS_IN=1 (SI = 1)
        .ifclk(ifclk), .llc(llc), .ac_bitclk(bclk), .fd(fd), .slrd(slrd), .slwr(slwr), .sloe(sloe),
        .fifoadr(fifoadr), .pktend(pktend), .flaga(flaga), .flagb(flagb), .flagc(flagc), .fx2_pa3(pa3),
        .i2c_scl(m_scl), .i2c_sda(sda), .ac_sdata_out(ac_sdo), .ac_sdata_in(ac_sdi), .ac_sync(ac_sync),
        .vpo(vpo));

    aplay_fx2_model #(.CHUNK(CHUNK), .MAXB(1 << 18), .MHZ(MHZ), .HOST_CYC(1090 * MHZ / 48)) fx2 (
        .ifclk(ifclk), .fd(fd), .fpga_fd_oe(dut.fd_oe === 1'b1), .slwr(slwr), .slrd(slrd), .sloe(sloe), .fifoadr(fifoadr),
        .flaga(flaga), .flagb(flagb), .flagc(flagc), .go(go), .t0(t0));

    `include "i2c_master.vh"
    task wr1(input [7:0] r, input [7:0] v); begin wbuf[0] = v; i2c_write(r, 1); end endtask

    // PKTEND never, SAA side: the VPO bus must stay undriven until PIXOE
    always @(posedge ifclk) if (pktend !== 1'b0) begin $display("ERROR pktend"); fails = fails + 1; end

    // ------------------------------------------------------------------ AC'97 codec model
    integer s_cur = 0, s_prev = 0;
    reg on_cur = 0, on_prev = 0;
    reg  [255:0] obits = 256'd0, ibits = 256'd0;
    integer      ak = 300, aframes = 0;
    reg          psync = 0, rd_pend = 0;
    reg  [6:0]   rd_idx;
    reg  [15:0]  creg [0:127];
    always @(negedge bclk) begin
        if (ac_sync && !psync) begin
            // a new frame starts: evaluate the previous one
            if (ak >= 96) begin
                if (obits[255] && obits[254] && obits[253] && !obits[255-16]) begin       // write command
                    creg[obits[255-17 -: 7]] = obits[255-36 -: 16];
                end
                rd_pend = obits[255] && obits[254] && obits[255-16];
                rd_idx  = obits[255-17 -: 7];
                if (chk_en && (on_prev || MODE == 2))
                    $fwrite(fa, "A %0d %0d %0d %04x %04x %0d\n", aframes, on_prev, s_prev,
                            obits[255-56 -: 16], obits[255-76 -: 16], obits[255-3] & obits[255-4]);
                aframes = aframes + 1;
            end
            ibits = 256'd0;
            ibits[255] = 1'b1;                                   // codec ready
            if (rd_pend) begin
                ibits[254] = 1; ibits[253] = 1;
                ibits[255-17 -: 7] = rd_idx;
                ibits[255-36 -: 16] = creg[rd_idx];
            end
            ibits[255-16-8] = 1'b0;                              // SLOTREQ slot 3: requested (0)
            ak = 0;
        end else begin
            if (ak < 256) obits[255 - ak] = ac_sdo;
            ak = ak + 1;
        end
        psync = ac_sync;
    end
    always @(posedge bclk) ac_sdi <= (ak < 256) ? ibits[255 - ak] : 1'b0;
    // index of the sample each frame plays (sampled before the DUT's update at the frame start)
    always @(posedge bclk) if (dut.u_audio.fstart) begin
        s_prev = s_cur; on_prev = on_cur; s_cur = dut.u_audio.S; on_cur = dut.u_audio.aplay_on;
    end

    // ------------------------------------------------------------------ BT.656 checker
    integer cst = 0, hcnt = 0, ln = 0, frm = 0, lines_in_frame = 0, cerr = 0, run_frame = -1;
    integer bytes_since = 0, actn = 0, lpf, first_sync = 0;
    reg [7:0] b3[0:2];
    reg       cf, cv, ch, seen_line1 = 0;
    reg [7:0] act [0:1439];
    integer   w1a = NT ? 23 : 23, w1b = NT ? 262 : 310, w2a = NT ? 285 : 336, w2b = NT ? 524 : 623;
    function exp_f(input integer l); exp_f = NT ? (l <= 3 || l >= 266) : (l >= 313); endfunction
    function exp_v(input integer l);
        exp_v = NT ? (l <= 19 || (l >= 264 && l <= 282)) : (l <= 22 || (l >= 311 && l <= 335) || l >= 624);
    endfunction
    task cerror(input [8*64-1:0] msg); begin
        if (cerr < 20) $display("ERROR bt656: %0s at line %0d frame %0d (t=%0t)", msg, ln, frm, $time);
        cerr = cerr + 1;
    end endtask
    // host line content, byte j >= 4 (aplay_gen.c content(): five variants by (TL / 4) % 5)
    function [7:0] exp_b(input integer tl, input integer j);
        case ((tl / 4) % 5)
        0: exp_b = 1 + (tl * 7 + j * 13) % 253;
        1: exp_b = 1 + (tl * 7 + (j / 16) * 13) % 253;
        2: exp_b = 1 + (tl * 3 + j) % 253;
        3: exp_b = 1 + (j * j * 31 + tl * 17) % 253;
        default: exp_b = 1 + ((tl / 8) * 5 + j * 13) % 253;
        endcase
    endfunction
    function in_win(input integer l); in_win = (l >= w1a && l <= w1b) || (l >= w2a && l <= w2b); endfunction
    task line_done;
        integer x, tlc, n, base, kind, mono, ycnt;
        begin
            // classify the active line
            kind = 0;   // 0 black, 1 host, 2 other
            for (x = 0; x < 1440; x = x + 1) if (act[x] !== (x[0] ? 8'h10 : 8'h80)) kind = 2;
            tlc = -1; n = 0;
            if (kind == 2 && act[0] >= 8'h20 && act[0] < 8'ha0 && act[1] >= 8'h20 && act[2] >= 8'h20 && act[3] >= 8'h20) begin
                tlc = (act[0] - 8'h20) | ((act[1] - 8'h20) << 7) | ((act[2] - 8'h20) << 14) | ((act[3] - 8'h20) << 21);
                n = 4;
                while (n < 1440 && act[n] == exp_b(tlc, n)) n = n + 1;
                kind = 1;
                for (x = n; x < 1440; x = x + 1) if (act[x] !== (x[0] ? 8'h10 : 8'h80)) kind = 2;
            end
            if (!in_win(ln)) begin
                if (kind != 0) cerror("V = 0 line outside the content window not black");
            end else if (MODE == 2) begin   // luma ramp: monotonic Y from 16 to 235, Cb = Cr = 128
                mono = 1; ycnt = 0;
                for (x = 0; x < 1440; x = x + 1) begin
                    if (!x[0] && act[x] != 8'h80) mono = 0;
                    if (x[0] && x >= 3 && act[x] < act[x - 2]) mono = 0;
                end
                if (!mono || act[1] != 8'd16 || act[1439] != 8'd235) cerror("luma ramp not monotonic 16..235");
            end
            else if (MODE == 1) begin    // 75 % bars: bar 0 white 180, bar 7 black 16
                if (act[1] != 8'd180 || act[0] != 8'd128 || act[1439] != 8'd16 || act[180] != 8'd44 || act[182] != 8'd142)
                    cerror("colour bars");
            end
            $fwrite(fh, "L %0d %0d %0d %0d %0d %0d %0d\n", frm, ln, cf, cv, kind, tlc, n);
        end
    endtask
    always @(posedge llc) begin
        if (chk_en && dut_drv && vpo !== 8'hzz && ^vpo !== 1'bx) begin
            bytes_since = bytes_since + 1;
            if (cst == 0 && vpo == 8'hff) cst = 1;
            else if (cst == 1) cst = (vpo == 8'h00) ? 2 : 0;
            else if (cst == 2) cst = (vpo == 8'h00) ? 3 : 0;
            else if (cst == 3) begin
                cst = 0;
                cf = vpo[6]; cv = vpo[5]; ch = vpo[4];
                if (vpo[7] != 1 || vpo[3] != (cv ^ ch) || vpo[2] != (cf ^ ch) || vpo[1] != (cf ^ cv) || vpo[0] != (cf ^ cv ^ ch))
                    cerror("protection bits");
                if (ch) begin   // EAV: a new line
                    // line numbering: PAL line 1 = F 1 -> 0; NTSC line 4 = F 1 -> 0
                    if (seen_line1) ln = ln + 1;
                    if (first_sync && cf == 0 && b3[0] == 1) begin
                        if (seen_line1 && ln != (NT ? 4 : 626)) cerror("frame length");
                        seen_line1 = 1;
                        ln = NT ? 4 : 1;
                        frm = frm + 1;
                        if (run_frame < 0 && dut.u_video.playing) begin run_frame = frm; $fwrite(fh, "RUN %0d\n", frm); end
                    end
                    if (NT && ln == 526) ln = 1;
                    b3[0] = cf;
                    if (seen_line1 && (cf != exp_f(ln) || cv != exp_v(ln))) cerror("F/V vs line number");
                    if (first_sync && bytes_since != (NT ? 1716 : 1728)) cerror("line length");
                    bytes_since = 0; first_sync = 1; actn = -1;
                end else begin
                    if (first_sync && bytes_since != (NT ? 272 : 284)) cerror("EAV to SAV distance");
                    actn = 0;
                end
            end else begin
                if (actn >= 0 && actn < 1440) begin
                    if (vpo == 8'h00 || vpo == 8'hff) cerror("00/FF in active video");
                    act[actn] = vpo; actn = actn + 1;
                    if (actn == 1440) begin
                        if (seen_line1 && !cv) line_done;
                        actn = -1;
                    end
                end else if (actn < 0 && bytes_since > 4 && (bytes_since < (NT ? 268 : 280))) begin
                    if (vpo !== ((bytes_since % 2) ? 8'h80 : 8'h10)) cerror("blanking byte");
                end
            end
        end
    end

    // ------------------------------------------------------------------ status read
    task read_status;
        begin
            wr1(8'h25, 8'h02);
            #20000;
            i2c_read(8'h40, 48);
            $fwrite(ft, "STATUS");
            for (j = 0; j < 48; j = j + 1) $fwrite(ft, " %02x", rbuf[j]);
            $fwrite(ft, "\n");
        end
    endtask

    integer fstart_ms;
    initial begin
        fh = $fopen("aplay_lines.txt", "w");
        fa = $fopen("aplay_audio.txt", "w");
        ft = $fopen("aplay_tb.txt", "w");
        fx2.open_in("aplay_in.txt");
        if (HOST) fx2.load(".");
        #1;
        dut.u_video.ln = NT ? 520 : 620;      // start the raster near a frame end (sim time)
        #30000;
        i2c_read(8'h00, 4);
        if (rbuf[0] != 8'h4d || rbuf[1] != 8'h03 || rbuf[2] != 8'h01 || rbuf[3] != 8'h02) begin $display("ERROR identity %02x %02x %02x %02x", rbuf[0], rbuf[1], rbuf[2], rbuf[3]); fails = fails + 1; end
        i2c_read(8'h20, 5);
        if (rbuf[0] != 0 || rbuf[3] != 31 || rbuf[4] != 3) begin $display("ERROR power-up registers"); fails = fails + 1; end
        if (dut_drv) begin $display("ERROR pixel bus driven at power-up"); fails = fails + 1; end
        saa_oe = 0;                                     // host: SAA7113 0x11 = 0x04 (VPO off) before PIXOE
        #1000;
        if (HOST) begin
            wbuf[0] = 8'd23; wbuf[1] = 8'd0; wbuf[2] = 8'd30; wbuf[3] = 8'd0;
            if (NT) begin
                wbuf[4] = 8'h1d; wbuf[5] = 8'd1; wbuf[6] = 8'h24; wbuf[7] = 8'd1; // 285 = 0x11d, 292 = 0x124
            end else begin
                wbuf[4] = 8'd80; wbuf[5] = 8'd1; wbuf[6] = 8'd87; wbuf[7] = 8'd1; // 336 = 0x150, 343 = 0x157
            end
            i2c_write(8'h2c, 8);
            w1a = 23; w1b = 30; w2a = NT ? 285 : 336; w2b = NT ? 292 : 343;
            wr1(8'h23, CHUNK - 1);
            wr1(8'h04, 8'h01);                         // streams on
            wr1(8'h20, (SI ? 8'h1b : 8'h13) | (NT ? 8'h04 : 8'h00));   // RUN, PIXOE, STATIN, AC-link (+ NTSC)
            go = 1;                                    // records before RUN are discarded by design
            // AC'97 write 0x18 = 0x0808, then read it back
            wbuf[0] = 8'h18; wbuf[1] = 8'h08; wbuf[2] = 8'h08; i2c_write(8'h26, 3);
            wr1(8'h25, 8'h04);
            #300000;
            wr1(8'h26, 8'h98); wr1(8'h25, 8'h04);
            #400000;
            i2c_read(8'h29, 3);
            if (rbuf[0][0] != 0 || rbuf[0][1] != 1 || rbuf[1] != 8'h08 || rbuf[2] != 8'h08) begin
                $display("ERROR AC'97 read back: %02x %02x %02x", rbuf[0], rbuf[1], rbuf[2]); fails = fails + 1;
            end
            wait (dut.u_video.playing);
            t0 = 1;
            $fwrite(ft, "T0 %0t\n", $time);
            #((NFRAMES * (NT ? 33.4 : 40) + 2) * 1000000.0);
            read_status;
            $fwrite(ft, "IFCLK_PKTS %0d\n", fx2.inpk);
        end else if (MODE == 1) begin
            wr1(8'h21, 8'h01); wr1(8'h20, 8'h06);       // bars, PIXOE, NTSC
            #(NFRAMES * 33.4 * 1000000.0);
        end else begin
            wr1(8'h21, 8'h12); wr1(8'h20, 8'h12);       // ramp + tone, PIXOE, AC-link
            #(NFRAMES * 40 * 1000000.0);
            // release tests (review items 1-3): pads must let go with the LLC / BIT_CLK stopped
            chk_en = 0;
            llc_run = 0; #1000;
            wr1(8'h20, 8'h10); #2000;                  // PIXOE off with LLC stopped
            if (vpo !== 8'hzz) begin $display("ERROR pixel bus still driven with LLC stopped"); fails = fails + 1; end
            bclk_run = 0; #1000;
            wr1(8'h20, 8'h00); #2000;                  // AC-link off with BIT_CLK stopped
            if (ac_sync !== 1'b0 || ac_sdo !== 1'b0) begin $display("ERROR AC-link pads not low with BIT_CLK stopped"); fails = fails + 1; end
            llc_run = 1; bclk_run = 1; #5000;
            wr1(8'h20, 8'h13); #20000;                 // RUN, PIXOE, AC-link again
            if (vpo === 8'hzz) begin $display("ERROR pixel bus not driven after PIXOE"); fails = fails + 1; end
            pa3 = 1; #2000;                            // SET_CONFIGURATION / alt 0: PA3 high
            if (vpo !== 8'hzz || ac_sync !== 1'b0 || ac_sdo !== 1'b0) begin $display("ERROR PA3 high did not release the pads"); fails = fails + 1; end
            i2c_read(8'h20, 1);
            if (rbuf[0] != 8'h00) begin $display("ERROR reg 20 = %02x after PA3 high (want RUN, PIXOE, AC-link cleared)", rbuf[0]); fails = fails + 1; end
            pa3 = 0;
            i2c_read(8'h29, 1);
            if (rbuf[0][3] != 1'b1) begin $display("ERROR reg 29 b3 (PLL locked) = 0"); fails = fails + 1; end
        end
        $fwrite(ft, "FX2ERR %0d\nCHKERR %0d\nFAILS %0d\n", fx2.errors, cerr, fails);
        if (fx2.errors == 0 && cerr == 0 && fails == 0) $display("TB PASS (bench checks; run check_aplay.py)");
        else $display("ERROR tb_aplay: fx2 %0d checker %0d fails %0d", fx2.errors, cerr, fails);
        $fclose(fh); $fclose(fa); $fclose(ft);
        $finish;
    end
endmodule
