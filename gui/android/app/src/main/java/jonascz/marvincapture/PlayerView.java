/*
 * Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

package jonascz.marvincapture;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.VideoView;

import java.io.File;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * The library's player: one screen and one set of controls (back and title at the top; play /
 * pause, position, slider and length at the bottom; always shown in portrait when the picture
 * leaves room for them, otherwise a tap shows or hides them) over either of two
 * engines:
 * <ul>
 * <li>the core's player (pin_player_*): every format a capture writes except the H.264 / HEVC
 *     ones, drawn by a renderer of its own (preview.c) on a SurfaceView, with an AAudio output
 *     of its own (audio.c);</li>
 * <li>Android's VideoView for what the core does not decode (H.264 / HEVC, which the phone
 *     decodes in hardware).</li>
 * </ul>
 * pin_player_open() decides: PIN_ERR_CODEC means the phone's player. Opening and closing a core
 * player run on a worker thread (the core reads the file's header, and closing joins its decode
 * thread).
 */
final class PlayerView extends FrameLayout {
    /** What the controls drive. Main thread. */
    private interface Engine {
        void play();
        void pause();
        void seekTo(double seconds);
        /** Fills st (Core.PS_*); false while there is nothing to tell yet. */
        boolean status(double[] st);
        void release();
    }

    private static final ExecutorService WORKER = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "Player open/close");
        t.setPriority(Thread.NORM_PRIORITY - 1);
        return t;
    });
    private static final int SLIDER_STEPS = 10000;
    private static final long HIDE_AFTER_MS = 3000;

    private final Handler ui = new Handler(Looper.getMainLooper());
    private final FrameLayout screen;
    private final TextView title, message, time;
    private final LinearLayout top, bottom;
    private final Glyphs.Button playPause;
    private final SeekBar slider;
    private final double[] st = new double[Core.PS_COUNT];
    private Engine engine;
    private int openToken;
    private boolean dragging, wasEnded, controlsShown = true;
    /** Portrait with room above and below the picture for the bars: the controls stay up. */
    private boolean pinned;
    private long hideAt;
    private double duration;

    PlayerView(Context c, Runnable onBack) {
        super(c);
        setBackgroundColor(Color.BLACK);
        setClickable(true);
        setOnClickListener(v -> { if (!pinned) setControlsShown(!controlsShown); });

        screen = new FrameLayout(c);
        addView(screen, new LayoutParams(-1, -1));

        message = Ui.text(c, "", 15, 0xffe8e8ec);
        message.setGravity(Gravity.CENTER);
        message.setPadding(Ui.dp(c, 32), 0, Ui.dp(c, 32), 0);
        message.setVisibility(GONE);
        addView(message, new LayoutParams(-1, -1));

        top = Ui.row(c);
        top.setBackgroundColor(0x99000000);
        top.setClickable(true);
        Glyphs.Button back = new Glyphs.Button(c, Glyphs.BACK, 44);
        back.setColors(0x66000000, 0xffffffff);
        back.setContentDescription("Back to the library");
        back.setOnClickListener(v -> onBack.run());
        top.addView(back);
        title = Ui.text(c, "", 15, 0xffffffff);
        title.setSingleLine(true);
        title.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);
        title.setPadding(Ui.dp(c, 12), 0, Ui.dp(c, 12), 0);
        top.addView(title, Ui.weight(1));
        addView(top, new LayoutParams(-1, -2, Gravity.TOP));

        bottom = Ui.row(c);
        bottom.setBackgroundColor(0x99000000);
        bottom.setClickable(true);
        bottom.setGravity(Gravity.CENTER_VERTICAL);
        playPause = new Glyphs.Button(c, Glyphs.PLAY, 44);
        playPause.setColors(0x66000000, 0xffffffff);
        playPause.setContentDescription("Play");
        playPause.setOnClickListener(v -> togglePlay());
        bottom.addView(playPause);
        slider = new SeekBar(c);
        slider.setMax(SLIDER_STEPS);
        slider.setProgressTintList(ColorStateList.valueOf(0xffffffff));
        slider.setThumbTintList(ColorStateList.valueOf(0xffffffff));
        slider.setProgressBackgroundTintList(ColorStateList.valueOf(0x80ffffff));
        slider.setContentDescription("Position");
        slider.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar s, int p, boolean fromUser) {
                if (!fromUser || engine == null || duration <= 0) return;
                double t = duration * p / SLIDER_STEPS;
                engine.seekTo(t);
                time.setText(timeText(t));
                keepControls();
            }
            @Override public void onStartTrackingTouch(SeekBar s) { dragging = true; keepControls(); }
            @Override public void onStopTrackingTouch(SeekBar s) { dragging = false; keepControls(); }
        });
        bottom.addView(slider, Ui.weight(1));
        time = Ui.text(c, "", 13, 0xffffffff);
        time.setSingleLine(true);
        time.setPadding(0, 0, Ui.dp(c, 12), 0);
        time.setFontFeatureSettings("tnum");
        bottom.addView(time);
        addView(bottom, new LayoutParams(-1, -2, Gravity.BOTTOM));
        setVisibility(GONE);
    }

    /** The system bar and cutout insets (pixels). */
    void setInsets(int l, int t, int r, int b) {
        top.setPadding(l, t, r, 0);
        bottom.setPadding(l + Ui.dp(getContext(), 4), 0, r, b);
    }

    boolean isOpen() { return getVisibility() == VISIBLE; }

    void open(File f) {
        close();
        setVisibility(VISIBLE);
        title.setText(f.getName());
        showMessage("");
        duration = 0;
        slider.setProgress(0);
        slider.setEnabled(false);
        playPause.setEnabled(false);
        time.setText("");
        setControlsShown(true);
        int token = ++openToken;
        String path = f.getPath();
        WORKER.execute(() -> {
            long[] h = new long[1];
            int r = Core.playerOpen(path, h);
            ui.post(() -> {
                if (token != openToken) {   // closed or another file opened meanwhile
                    if (h[0] != 0) WORKER.execute(() -> Core.playerClose(h[0]));
                    return;
                }
                if (r == Core.OK) engine = new CoreEngine(h[0]);
                else if (r == Core.ERR_CODEC) engine = new PhoneEngine(path);
                else {
                    showMessage("Cannot open this file: " + Core.strerror(r) + ".");
                    return;
                }
                slider.setEnabled(true);
                playPause.setEnabled(true);
                engine.play();
                tick.run();
            });
        });
    }

    void close() {
        openToken++;
        ui.removeCallbacks(tick);
        if (engine != null) {
            engine.release();
            engine = null;
        }
        screen.removeAllViews();
        setKeepScreenOn(false);
        setVisibility(GONE);
    }

    void pause() {
        if (engine != null) engine.pause();
    }

    private void togglePlay() {
        if (engine == null) return;
        if (engine.status(st) && st[Core.PS_PLAYING] != 0) engine.pause();
        else engine.play();
        keepControls();
        update();
    }

    private void showMessage(String text) {
        message.setText(text);
        message.setVisibility(text.isEmpty() ? GONE : VISIBLE);
    }

    private String timeText(double pos) {
        return Core.formatPlayTime(pos, duration) + " / " + Core.formatPlayTime(duration, duration);
    }

    // ---- controls ------------------------------------------------------------------------------

    @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
        super.onLayout(changed, l, t, r, b);
        int w = r - l, h = b - t;
        // The narrowest picture a capture has is 4:3; fitted to the width it is centred, so each
        // bar needs half of what is left over.
        boolean room = h > w && (h - w * 3 / 4) / 2 >= Math.max(top.getHeight(), bottom.getHeight());
        if (room != pinned) {
            pinned = room;
            if (pinned && !controlsShown) ui.post(() -> setControlsShown(true));
        }
    }

    private void setControlsShown(boolean on) {
        controlsShown = on;
        top.animate().alpha(on ? 1f : 0f).setDuration(180)
                .withStartAction(() -> { if (on) top.setVisibility(VISIBLE); })
                .withEndAction(() -> { if (!controlsShown) top.setVisibility(INVISIBLE); });
        bottom.animate().alpha(on ? 1f : 0f).setDuration(180)
                .withStartAction(() -> { if (on) bottom.setVisibility(VISIBLE); })
                .withEndAction(() -> { if (!controlsShown) bottom.setVisibility(INVISIBLE); });
        if (on) keepControls();
    }

    /** The controls stay up a while longer (they were just used). */
    private void keepControls() {
        hideAt = android.os.SystemClock.uptimeMillis() + HIDE_AFTER_MS;
    }

    private final Runnable tick = new Runnable() {
        @Override public void run() {
            update();
            ui.postDelayed(this, 100);
        }
    };

    private void update() {
        if (engine == null || !engine.status(st)) return;
        boolean playing = st[Core.PS_PLAYING] != 0;
        duration = st[Core.PS_DURATION];
        playPause.setGlyph(playing ? Glyphs.PAUSE : Glyphs.PLAY);
        playPause.setContentDescription(playing ? "Pause" : "Play");
        if (!dragging) {
            double pos = st[Core.PS_POSITION];
            slider.setProgress(duration > 0 ? (int) Math.round(pos / duration * SLIDER_STEPS) : 0);
            time.setText(timeText(pos));
        }
        setKeepScreenOn(playing);
        boolean ended = st[Core.PS_ENDED] != 0;
        if ((pinned || ended && !wasEnded) && !controlsShown) setControlsShown(true);   // reached the end: show Play
        wasEnded = ended;
        if (!playing || dragging || pinned) keepControls();   // paused: the controls stay
        else if (controlsShown && android.os.SystemClock.uptimeMillis() > hideAt) setControlsShown(false);
        if (st[Core.PS_ERROR] != Core.OK) showMessage("Playback stopped: " + Core.strerror((int) st[Core.PS_ERROR]) + ".");
    }

    // ---- the core's player -------------------------------------------------------------------

    private final class CoreEngine implements Engine {
        private final long player;
        private final long renderer = MarvinApp.playerRenderer(), monitor = MarvinApp.playerMonitor();
        private boolean audioOn;

        CoreEngine(long player) {
            this.player = player;
            SurfaceView sv = new SurfaceView(getContext());
            sv.getHolder().addCallback(new SurfaceHolder.Callback() {
                @Override public void surfaceCreated(SurfaceHolder h) {}
                @Override public void surfaceChanged(SurfaceHolder h, int format, int w, int hh) {
                    Core.previewSetSurface(renderer, h.getSurface());
                }
                @Override public void surfaceDestroyed(SurfaceHolder h) {
                    Core.previewSetSurface(renderer, null);
                }
            });
            screen.addView(sv, new LayoutParams(-1, -1));
            Core.previewSetVisible(renderer, true);
            Core.previewAttachPlayer(renderer, player);
            Core.audioAttachPlayer(monitor, player);
        }

        @Override public void play() { Core.playerPlay(player); setAudio(true); }
        @Override public void pause() { Core.playerPause(player); setAudio(false); }
        @Override public void seekTo(double s) { Core.playerSeek(player, s); }

        @Override public boolean status(double[] out) {
            if (Core.playerStatus(player, out) != Core.OK) return false;
            if (out[Core.PS_PLAYING] == 0) setAudio(false);   // the end, or paused
            return true;
        }

        /** The output runs only while playing (it plays silence otherwise). */
        private void setAudio(boolean on) {
            if (on == audioOn) return;
            audioOn = on;
            Core.audioSetRunning(monitor, on);
        }

        @Override public void release() {
            setAudio(false);
            Core.previewDetach(renderer);   // both synchronous: out of the core when they return
            Core.audioDetach(monitor);
            long p = player;
            WORKER.execute(() -> Core.playerClose(p));
        }
    }

    // ---- the phone's player ------------------------------------------------------------------

    private final class PhoneEngine implements Engine {
        private final VideoView video;
        private boolean prepared, ended, failed, wantPlay;

        PhoneEngine(String path) {
            video = new VideoView(getContext());
            screen.addView(video, new LayoutParams(-1, -1, Gravity.CENTER));
            video.setOnPreparedListener(mp -> {
                prepared = true;
                mp.setLooping(false);
                if (wantPlay) video.start();
            });
            video.setOnCompletionListener(mp -> ended = true);
            video.setOnErrorListener((mp, what, extra) -> {
                failed = true;
                video.stopPlayback();
                video.setVisibility(INVISIBLE);
                showMessage("This phone cannot play this file.");
                return true;
            });
            video.setVideoPath(path);
        }

        @Override public void play() {
            wantPlay = true;
            if (!prepared) return;
            if (ended) video.seekTo(0);
            ended = false;
            video.start();
        }

        @Override public void pause() {
            wantPlay = false;
            if (prepared) video.pause();
        }

        @Override public void seekTo(double s) {
            if (!prepared) return;
            ended = false;
            video.seekTo((int) Math.round(s * 1000));
        }

        @Override public boolean status(double[] out) {
            if (!prepared || failed) return false;
            out[Core.PS_POSITION] = ended ? video.getDuration() / 1000.0 : video.getCurrentPosition() / 1000.0;
            out[Core.PS_DURATION] = Math.max(0, video.getDuration()) / 1000.0;
            out[Core.PS_PLAYING] = video.isPlaying() ? 1 : 0;
            out[Core.PS_ENDED] = ended ? 1 : 0;
            out[Core.PS_SEEKING] = 0;
            out[Core.PS_ERROR] = Core.OK;
            return true;
        }

        @Override public void release() { video.stopPlayback(); }
    }
}
