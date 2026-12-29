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
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.Looper;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.view.View;
import android.view.inputmethod.EditorInfo;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.Switch;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.function.BooleanSupplier;

/**
 * The options, behind the gear: TV standard, the output format per kind (analog, DV, HDV)
 * with the format's own settings, aspect, file name, scene split, the two automatic stops, the
 * analog picture and audio-gain controls, screen and performance options, about. In place of the
 * status panel, so the preview stays visible (useful for the picture controls). Every list,
 * label, help text and warning comes from the core (pin_formats, pin_format_options,
 * pin_format_warning, pin_format_title_help, pin_format_aspect_help, pin_get_control,
 * pin_std_name); the values are stored by Settings. Locked
 * while a capture runs (pin_state_is_capturing), except the picture controls, which are live.
 */
final class OptionsPanel extends LinearLayout {
    interface Host {
        CaptureService service();
        void closeOptions();
        void showAbout();
        void optionsChanged();
        void inputPicked(int input);
        boolean canAskNotifications();
        void backgroundCaptureToggled(boolean on);
    }

    private static final int[] IDLE_PRESETS = { 0, 1, 2, 3, 5, 10, 15, 30, 60 };
    private static final int[] DURATION_PRESETS = { 0, 5, 10, 15, 30, 45, 60, 90, 120, 180, 240, 360, 480 };

    private final Host host;
    private final LinearLayout content;
    private final TextView lockedNote;
    private Switch bgSwitch;
    private TextView bgHelp;
    private boolean bgLoading;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ArrayList<View> lockable = new ArrayList<>();
    private final ArrayList<BooleanSupplier> lockableCond = new ArrayList<>();
    private final ArrayList<Slider> sliders = new ArrayList<>();
    private LinearLayout analogBlock, dvBlock, pictureRows, perfBlock, updateBox;
    private TextView pictureNote, analogNameHelp, dvNameHelp;
    private Glyphs.Button closeButton;
    private Ui.Segmented inputSeg;
    private TextView inputHelp;
    private boolean locked;
    private int builtFormatsReady = -1;

    OptionsPanel(Context c, Host host) {
        super(c);
        this.host = host;
        setOrientation(VERTICAL);

        LinearLayout bar = Ui.row(c);
        bar.setPadding(Ui.dp(c, 16), Ui.dp(c, 8), Ui.dp(c, 12), Ui.dp(c, 4));   // 8 dp above the close button; the status text on the controls is 16 dp down to match the title
        TextView title = Ui.text(c, "Options", 20, Ui.TEXT);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        bar.addView(title, Ui.weight(1));
        closeButton = new Glyphs.Button(c, Glyphs.CLOSE, 44);
        closeButton.setContentDescription("Close the options");
        closeButton.setOnClickListener(v -> host.closeOptions());
        bar.addView(closeButton);
        addView(bar, Ui.fillWidth());

        lockedNote = Ui.help(c, "A capture is running: the options are locked until it ends. The picture "
                + "controls stay live.");
        lockedNote.setTextColor(Ui.WARN);
        lockedNote.setPadding(Ui.dp(c, 16), 0, Ui.dp(c, 16), Ui.dp(c, 4));
        lockedNote.setVisibility(GONE);
        addView(lockedNote, Ui.fillWidth());

        ScrollView scroll = new ScrollView(c);
        content = Ui.column(c);
        content.setPadding(Ui.dp(c, 16), 0, Ui.dp(c, 16), Ui.dp(c, 32));
        scroll.addView(content);
        // A dropdown's background (its arrow) is a ripple drawn on the nearest ancestor with a background,
        // unclipped by the ScrollView: without one here, scrolled-away arrows show over the title bar.
        content.setBackgroundColor(Color.TRANSPARENT);
        // the keyboard came up and made the list smaller: keep the field being typed in on screen
        scroll.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            View f = content.findFocus();
            if (b - t < ob - ot && f instanceof EditText)
                v.post(() -> f.requestRectangleOnScreen(new Rect(0, 0, f.getWidth(), f.getHeight()), true));
        });
        addView(scroll, new LayoutParams(LayoutParams.MATCH_PARENT, 0, 1));
        build();
        UpdateCheck.onChange = this::showUpdate;   // a check finishing while the panel exists
        Formats.whenReady(this::build);   // the format lists exist once the encoder probe finished
    }

    // ---- locking --------------------------------------------------------------------------------

    private <T extends View> T lock(T v) { return lock(v, () -> true); }

    private <T extends View> T lock(T v, BooleanSupplier also) {
        lockable.add(v);
        lockableCond.add(also);
        v.setEnabled(!locked && also.getAsBoolean());
        return v;
    }

    void setLocked(boolean l) {
        if (l == locked) return;
        locked = l;
        lockedNote.setVisibility(l ? VISIBLE : GONE);
        applyEnables();
    }

    private void applyEnables() {
        for (int i = 0; i < lockable.size(); i++) {
            lockable.get(i).setEnabled(!locked && lockableCond.get(i).getAsBoolean());
        }
    }

    // ---- building ---------------------------------------------------------------------------------

    /** Builds the lists again (storage volumes may have come and gone). */
    void rebuild() {
        builtFormatsReady = -1;
        build();
    }

    private void build() {
        int ready = Formats.isReady() ? 1 : 0;
        if (ready == builtFormatsReady) return;
        builtFormatsReady = ready;
        Context c = getContext();
        content.removeAllViews();
        lockable.clear();
        lockableCond.clear();
        sliders.clear();

        // "update available": the core's last check found a newer version (UpdateCheck); at most one check a week
        updateBox = Ui.column(c);
        content.addView(updateBox, Ui.fillWidth());
        showUpdate();

        // the input: DV / HDV, S-Video or composite (locked while capturing)
        content.addView(Ui.header(c, "Input"));
        inputSeg = new Ui.Segmented(c, new String[] { "DV / HDV", "S-Video", "Composite" }, Settings.input(),
                host::inputPicked);
        inputSeg.setContentDescription("Input");
        content.addView(lock(inputSeg), Ui.fillWidth());
        inputHelp = Ui.help(c, "");
        content.addView(inputHelp);
        refreshInputs();

        storageSection();

        // analog
        analogBlock = Ui.column(c);
        analogBlock.addView(Ui.header(c, "Analog"));
        analogBlock.addView(Ui.label(c, "TV standard"));
        List<String> stds = new ArrayList<>();
        int[] stdIds = Core.stdList();
        int stdPos = 0;
        for (int i = 0; i < stdIds.length; i++) {
            stds.add(Core.stdName(stdIds[i]));
            if (stdIds[i] == Settings.standard()) stdPos = i;
        }
        analogBlock.addView(lock(Ui.spinner(c, stds, stdPos, i -> {
            CaptureService svc = host.service();
            if (svc != null) svc.setStandard(stdIds[i]);
            else Settings.setInt("gui.std", stdIds[i]);
            handler.postDelayed(this::refreshControls, 300);   // hue is NTSC-only
        })), Ui.fillWidth());
        nameField(analogBlock, true);
        kindBlock(analogBlock, Core.KIND_ANALOG);
        analogBlock.addView(Ui.header(c, "Picture and sound"));
        pictureNote = Ui.help(c, "The picture and audio controls appear once the device is open on an analog input.");
        analogBlock.addView(pictureNote);
        pictureRows = Ui.column(c);
        analogBlock.addView(pictureRows, Ui.fillWidth());
        for (int ctl = 0; ctl < Core.CTL_COUNT; ctl++) {
            Slider s = new Slider(c, ctl);
            sliders.add(s);
            pictureRows.addView(s.row, Ui.fillWidth());
        }
        content.addView(analogBlock, Ui.fillWidth());

        // DV / HDV
        dvBlock = Ui.column(c);
        dvBlock.addView(Ui.header(c, "DV and HDV"));
        // like the desktop apps' "File options for" tab: one kind's settings at a time. The file name and the
        // deck controls below are shared by both.
        dvBlock.addView(Ui.label(c, "Show settings for"));
        LinearLayout dvKind = Ui.column(c), hdvKind = Ui.column(c);
        int tab = Settings.clamp(Settings.getInt("gui.kind_tab", 0), 0, 1);
        Ui.Segmented kindTab = new Ui.Segmented(c, new String[] { "DV", "HDV" }, tab, i -> {
            Settings.setInt("gui.kind_tab", i);
            dvKind.setVisibility(i == 0 ? VISIBLE : GONE);
            hdvKind.setVisibility(i == 1 ? VISIBLE : GONE);
        });
        kindTab.setContentDescription("Show settings for DV or HDV");
        dvBlock.addView(kindTab, Ui.fillWidth());
        dvBlock.addView(Ui.help(c, "DV and HDV tapes have their own settings; the ones that match the tape are used."));
        dvBlock.addView(toggle(c, "Use deck controls",
                "Show tape transport controls (Play, FF, RW, Stop) for DV inputs. The capture button does an "
                        + "automatic rewind and whole-tape capture, or long press to just capture. With this off, "
                        + "capture button just captures any input.",
                "gui.deck_controls", Settings.deckControls(), on -> host.optionsChanged(), false));
        nameField(dvBlock, false);
        kindBlock(dvKind, Core.KIND_DV);
        kindBlock(hdvKind, Core.KIND_HDV);
        dvKind.setVisibility(tab == 0 ? VISIBLE : GONE);
        hdvKind.setVisibility(tab == 1 ? VISIBLE : GONE);
        dvBlock.addView(dvKind, Ui.fillWidth());
        dvBlock.addView(hdvKind, Ui.fillWidth());
        content.addView(dvBlock, Ui.fillWidth());

        // background: capture on when the app is left (needs the notifications)
        content.addView(Ui.header(c, "Background"));
        bgSwitch = new Switch(c);
        bgSwitch.setText("Capture in background");
        bgSwitch.setTextSize(15);
        bgSwitch.setTextColor(Ui.TEXT);
        bgSwitch.setPadding(0, Ui.dp(c, 8), 0, 0);
        bgSwitch.setOnCheckedChangeListener((b, on) -> { if (!bgLoading) host.backgroundCaptureToggled(on); });
        content.addView(bgSwitch, Ui.fillWidth());
        bgHelp = Ui.help(c, "");
        content.addView(bgHelp);
        refreshBackground();
        // screen: for every input
        content.addView(Ui.header(c, "Screen"));
        content.addView(toggle(c, "Keep the screen on during a capture",
                "Otherwise the screen turns off as usual and the capture carries on. With Capture in background off, "
                        + "the screen stays on during a capture.",
                "gui.keep_screen_on", Settings.keepScreenOn(), on -> host.optionsChanged(), false));
        // performance: analog capture only (DV and HDV do not need them); both off by default
        perfBlock = Ui.column(c);
        perfBlock.addView(Ui.header(c, "Performance (analog)"));
        perfBlock.addView(toggle(c, "Keep a CPU core busy during analog capture",
                "Keeps the processor out of its deep power-saving states, whose slow wake-ups can make analog "
                        + "captures lose frames. Costs battery and heat. Applies from the next capture. Try it "
                        + "if frames are dropped.",
                "gui.cpu_keep_busy", Settings.cpuKeepBusy(),
                on -> Core.setCpuKeepBusy(on ? Core.KEEP_BUSY_AUTO : Core.KEEP_BUSY_OFF), true));
        perfBlock.addView(toggle(c, "Silent low-latency audio during analog capture",
                "Runs the audio output in low-latency mode (silent while muted) during an analog capture. On "
                        + "some phones (Pixels among them) that makes the system keep the processor quick to respond, "
                        + "which can help analog captures not to lose frames. Device dependent: on others it does "
                        + "nothing.",
                "gui.audio_keepalive", Settings.audioKeepAlive(), on -> {}, true));
        content.addView(perfBlock, Ui.fillWidth());

        TextView aboutHeader = Ui.header(c, "About");
        aboutHeader.setPadding(0, Ui.dp(c, 40), 0, Ui.dp(c, 6));
        content.addView(aboutHeader);
        content.addView(Ui.help(c, "MarvinCapture " + Core.appVersion() + " · " + Core.versionString()
                + "\nFree software under the GNU AGPL v3."));
        Button about = new Button(c);
        about.setText("About and licences");
        about.setOnClickListener(v -> host.showAbout());
        LinearLayout.LayoutParams ap = Ui.wrap();
        ap.topMargin = Ui.dp(c, 10);
        content.addView(about, ap);

        updateInputVisibility();
        refreshControls();
        applyEnables();
    }

    /** The notice at the top while the core knows of a newer version; nothing otherwise. */
    private void showUpdate() {
        if (updateBox == null) return;
        Context c = getContext();
        updateBox.removeAllViews();
        String[] u = UpdateCheck.known();
        if (u == null) return;
        updateBox.addView(Ui.header(c, "Update available"));
        updateBox.addView(Ui.text(c, u[0], 15, Ui.TEXT));
        String notes = u[3].trim();
        if (!notes.isEmpty()) {
            updateBox.addView(Ui.label(c, "What's new"));
            updateBox.addView(Ui.help(c, notes));
        }
        if (!u[2].isEmpty()) {
            Button download = new Button(c);
            download.setText("Download");
            download.setOnClickListener(v -> UpdateCheck.openDownload(c, u[2]));
            LinearLayout.LayoutParams lp = Ui.wrap();
            lp.topMargin = Ui.dp(c, 6);
            updateBox.addView(download, lp);
        }
    }

    /** "Save to": the phone's storage, an SD card, a USB drive (Storage). */
    private void storageSection() {
        Context c = getContext();
        List<Storage.Volume> vols = Storage.volumes();
        Storage.Volume cur = Storage.current();
        content.addView(Ui.header(c, "Save to"));
        List<String> labels = new ArrayList<>();
        int sel = 0;
        for (int i = 0; i < vols.size(); i++) {
            labels.add(vols.get(i).label);
            if (vols.get(i).id.equals(cur.id)) sel = i;
        }
        TextView where = Ui.help(c, "");
        Runnable show = () -> {
            Storage.Volume v = Storage.current();
            where.setText("Captures are saved in " + v.where()
                    + (v.shared ? "." : ", this folder is removed when the app is uninstalled.")
                    + " The library shows the files in the selected folder.");
        };
        show.run();
        if (vols.size() > 1) {
            content.addView(lock(Ui.spinner(c, labels, sel, i -> {
                Settings.set("gui.storage", vols.get(i).id);
                show.run();
                pushHint();
                host.optionsChanged();
            })), Ui.fillWidth());
        }
        content.addView(where);
    }

    /** The input changed elsewhere (a launcher shortcut). */
    void setInput(int i) {
        if (inputSeg != null) inputSeg.setChosen(i);
    }

    /** Greys out the inputs the core cannot bring up (pin_input_available), with its reason as the
     *  line under the selector; asked each time, so the analog inputs come back by themselves. */
    void refreshInputs() {
        if (inputSeg == null) return;
        String hint = null;
        for (int i = Core.INPUT_SVIDEO; i <= Core.INPUT_COMPOSITE; i++) {
            String why = Core.inputUnavailable(i);
            inputSeg.setItemEnabled(i, why == null);
            if (why != null && hint == null) hint = why;
        }
        inputSeg.setChosen(Settings.input());
        inputHelp.setText(hint != null ? hint : "");
        inputHelp.setVisibility(hint != null ? VISIBLE : GONE);
    }

    /** The options stay on screen (a tablet): no close button. */
    void setPermanent(boolean on) {
        closeButton.setVisibility(on ? GONE : VISIBLE);
    }

    /** The background switch and its line: on only while the notifications allow it. */
    void refreshBackground() {
        if (bgSwitch == null) return;
        Context c = getContext();
        bgLoading = true;
        bgSwitch.setChecked(Settings.backgroundCapture(c));
        bgLoading = false;
        bgHelp.setText(Settings.notificationsEnabled(c)
                ? "Keeps capturing when you leave the app, with a notification. When off, leaving the app stops a capture."
                : host.canAskNotifications() ? "This will prompt to allow notifications"
                : "You'll need to allow notifications for MarvinCapture before turning this on");
    }

    private interface BoolSink { void set(boolean on); }

    private View toggle(Context c, String title, String helpText, String key, boolean value, BoolSink after,
                        boolean lockWhileCapturing) {
        LinearLayout col = Ui.column(c);
        Switch sw = new Switch(c);
        sw.setText(title);
        sw.setTextSize(15);
        sw.setTextColor(Ui.TEXT);
        sw.setChecked(value);
        sw.setPadding(0, Ui.dp(c, 8), 0, 0);
        sw.setOnCheckedChangeListener((b, on) -> {
            Settings.setBool(key, on);
            after.set(on);
        });
        if (lockWhileCapturing) lock(sw);
        col.addView(sw, Ui.fillWidth());
        col.addView(Ui.help(c, helpText));
        return col;
    }

    private void nameField(LinearLayout parent, boolean analog) {
        Context c = getContext();
        parent.addView(Ui.label(c, "File name"));
        EditText e = new EditText(c);
        e.setSingleLine(true);
        e.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        e.setImeOptions(EditorInfo.IME_ACTION_DONE);
        e.setText(Settings.name(analog));
        String key = analog ? "gui.name_analog" : "gui.name_dv";
        Runnable save = () -> {
            Settings.set(key, e.getText().toString().trim());
            pushHint();
        };
        e.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int a, int b, int d) {}
            @Override public void onTextChanged(CharSequence s, int a, int b, int d) {}
            @Override public void afterTextChanged(Editable s) {
                handler.removeCallbacks(save);
                handler.postDelayed(save, 400);
            }
        });
        parent.addView(lock(e), Ui.fillWidth());
        TextView help = Ui.help(c, nameHelpText(analog));
        if (analog) analogNameHelp = help;
        else dvNameHelp = help;
        parent.addView(help);
    }

    /** The file name's help, from the core. */
    private static String nameHelpText(boolean analog) {
        return analog
                ? Core.formatTitleHelp(Core.INPUT_SVIDEO, Settings.format(Core.KIND_ANALOG), -1)
                : Core.formatTitleHelp(Core.INPUT_DV, Settings.format(Core.KIND_DV), Settings.format(Core.KIND_HDV));
    }

    /** A format changed: the name fields' help names the formats. */
    private void refreshNameHelp() {
        if (analogNameHelp != null) analogNameHelp.setText(nameHelpText(true));
        if (dvNameHelp != null) dvNameHelp.setText(nameHelpText(false));
    }

    /** Format (+ its settings and display aspect ratio), scene split (DV / HDV), the two automatic stops. */
    private void kindBlock(LinearLayout parent, int kind) {
        Context c = getContext();
        String kk = Settings.kindKey(kind);
        int[] formats = Formats.list(kind);
        parent.addView(Ui.label(c, "Format"));
        LinearLayout optionsBlock = Ui.column(c);
        Switch[] split = new Switch[1];
        Spinner[] aspect = new Spinner[1];
        LinearLayout aspectBlock = Ui.column(c);
        LinearLayout movBlock = Ui.column(c);
        // what scene split does, or why it is always on for this format (the core's text)
        TextView splitHelp = Ui.help(c, Core.formatSceneSplitHelp(Settings.format(kind)));
        // what the display aspect ratio does for the format (the core's text)
        TextView aspectHelp = Ui.help(c, Core.formatAspectHelp(Settings.format(kind)));
        if (formats.length == 0) {
            parent.addView(Ui.help(c, "Looking for the phone's video encoders…"));
        } else {
            List<String> labels = new ArrayList<>();
            int sel = 0, cur = Settings.format(kind);
            for (int i = 0; i < formats.length; i++) {
                labels.add(Core.formatLabel(formats[i]));
                if (formats[i] == cur) sel = i;
            }
            parent.addView(lock(Ui.spinner(c, labels, sel, i -> {
                Settings.setInt("gui.format_" + kk, formats[i]);
                fillFormatOptions(optionsBlock, kind, formats[i]);
                fillMovOptions(movBlock, formats[i]);
                if (split[0] != null) {
                    // on while the format forces it; the user's own choice is kept and comes back
                    split[0].setChecked(Settings.split(kind) || splitForced(kind));
                    split[0].setEnabled(!locked && splitAllowed(kind));
                }
                splitHelp.setText(Core.formatSceneSplitHelp(formats[i]));
                if (aspect[0] != null) aspect[0].setEnabled(!locked && Settings.aspectAllowed(kind));
                aspectBlock.setVisibility(Settings.aspectAllowed(kind) ? VISIBLE : GONE);
                aspectHelp.setText(Core.formatAspectHelp(formats[i]));
                refreshNameHelp();
                CaptureService svc = host.service();
                if (svc != null) svc.applyAspect();   // a format without an aspect makes it Auto
                pushHint();
            })), Ui.fillWidth());
            fillFormatOptions(optionsBlock, kind, cur);
            fillMovOptions(movBlock, cur);
            // the core's note on the formats of this kind (AVI / MOV need a clean finish; HDV: MOV / MKV are not truly lossless)
            String formatHelp = Core.formatKindHelp(kind);
            if (!formatHelp.isEmpty())
                parent.addView(Ui.help(c, formatHelp));
        }
        parent.addView(optionsBlock, Ui.fillWidth());

        // with the format's settings; hidden for a format that stores no aspect (raw .dv / .m2t): the choice
        // is kept, Auto applies
        aspectBlock.addView(Ui.label(c, "Display aspect ratio"));
        aspect[0] = lock(Ui.spinner(c, Arrays.asList("Auto", "4:3", "16:9"), Settings.aspect(kind), i -> {
            Settings.setInt("gui.aspect_" + kk, i);
            CaptureService svc = host.service();
            if (svc != null) svc.applyAspect();
            pushHint();
        }), () -> Settings.aspectAllowed(kind));
        aspectBlock.addView(aspect[0], Ui.fillWidth());
        aspectBlock.addView(aspectHelp);
        aspectBlock.setVisibility(Settings.aspectAllowed(kind) ? VISIBLE : GONE);
        parent.addView(aspectBlock, Ui.fillWidth());
        parent.addView(movBlock, Ui.fillWidth());

        if (kind != Core.KIND_ANALOG) {
            Switch sw = new Switch(c);
            sw.setText("Split into scenes");
            sw.setTextSize(15);
            sw.setTextColor(Ui.TEXT);
            sw.setPadding(0, Ui.dp(c, 12), 0, Ui.dp(c, 4));
            sw.setChecked(Settings.split(kind) || splitForced(kind));
            sw.setOnCheckedChangeListener((b, on) -> {
                if (!splitForced(kind)) Settings.setBool("gui.split_" + kk, on);
            });
            split[0] = lock(sw, () -> splitAllowed(kind));
            parent.addView(sw, Ui.fillWidth());
            parent.addView(splitHelp);
        }

        // The stop fields' labels differ between the three GUIs on purpose: each is as long as its space allows.
        parent.addView(Ui.label(c, "Stop after no signal for"));
        parent.addView(lock(minutesSpinner(IDLE_PRESETS, Settings.idleStop(kind), m -> Settings.setInt("gui.idle_" + kk, m))),
                Ui.fillWidth());
        parent.addView(Ui.label(c, "Stop after"));
        parent.addView(lock(minutesSpinner(DURATION_PRESETS, Settings.maxDuration(kind),
                m -> Settings.setInt("gui.duration_" + kk, m))), Ui.fillWidth());
    }

    /** The format has scene split and leaves it to the user (HDV MOV / MKV always split). */
    private static boolean splitAllowed(int kind) {
        int f = Settings.format(kind);
        return f >= 0 && (Core.formatFlags(f) & Core.FMT_SPLIT) != 0 && !splitForced(kind);
    }

    /** The format always splits into scenes (the core's scene_split_forced). */
    private static boolean splitForced(int kind) {
        int f = Settings.format(kind);
        return f >= 0 && (Core.formatFlags(f) & Core.FMT_SPLIT_FORCED) != 0;
    }

    private interface IntSink { void set(int v); }

    private Spinner minutesSpinner(int[] presets, int value, IntSink sink) {
        ArrayList<Integer> vals = new ArrayList<>();
        for (int p : presets) vals.add(p);
        if (!vals.contains(value)) { vals.add(value); vals.sort(Integer::compare); }
        List<String> labels = new ArrayList<>();
        for (int v : vals) labels.add(Ui.minutes(v));
        return Ui.spinner(getContext(), labels, vals.indexOf(value), i -> {
            sink.set(vals.get(i));
            pushHint();
        });
    }

    /** Below the display aspect ratio of format f: PCM audio (HDV MOV / MKV), the timecode (MOV, HDV MKV). */
    private void fillMovOptions(LinearLayout block, int f) {
        block.removeAllViews();
        if (f < 0) return;
        int[] oi = Core.formatOptionInts(f);
        String[] ot = Core.formatOptionTexts(f);
        if (oi == null || ot == null) return;
        if (oi[Core.FO_HAS_PCM_AUDIO] != 0)
            addFormatSwitch(block, ot[Core.FT_PCM_AUDIO_LABEL], ot[Core.FT_PCM_AUDIO_HELP],
                    Settings.pcmAudioKey(f), Settings.pcmAudio(f), oi[Core.FO_PCM_AUDIO_DEFAULT]);
        if (oi[Core.FO_HAS_TIMECODE] != 0)
            addFormatSwitch(block, ot[Core.FT_TIMECODE_LABEL], ot[Core.FT_TIMECODE_HELP], "gui.timecode_track",
                    Settings.timecodeTrack(), oi[Core.FO_TIMECODE_DEFAULT]);
    }

    private void addFormatSwitch(LinearLayout block, String label, String help, String key, int stored, int def) {
        Context c = getContext();
        Switch sw = new Switch(c);
        sw.setText(label);
        sw.setTextSize(15);
        sw.setTextColor(Ui.TEXT);
        sw.setPadding(0, Ui.dp(c, 12), 0, Ui.dp(c, 4));
        sw.setChecked((stored < 0 ? def : stored) != 0);
        sw.setOnCheckedChangeListener((b, on) -> {
            Settings.setInt(key, on ? 1 : 0);
            pushHint();
        });
        lock(sw);
        block.addView(sw, Ui.fillWidth());
        block.addView(Ui.help(c, help));
    }

    /** The core's warning, note and settings (deinterlace, quality) of format f. */
    private void fillFormatOptions(LinearLayout block, int kind, int f) {
        Context c = getContext();
        block.removeAllViews();
        if (f < 0) return;
        String warning = Core.formatWarning(f);
        if (!warning.isEmpty()) {
            TextView w = Ui.help(c, warning);
            w.setTextColor(Ui.WARN);
            block.addView(w);
        }
        int[] oi = Core.formatOptionInts(f);
        String[] ot = Core.formatOptionTexts(f);
        if (oi == null || ot == null) return;
        // the panel note says much the same as the warning: one of them
        if (warning.isEmpty() && !ot[Core.FT_NOTE].isEmpty()) block.addView(Ui.help(c, ot[Core.FT_NOTE]));
        int encKind = kind == Core.KIND_ANALOG ? Core.KIND_ANALOG : Core.KIND_DV;
        String ek = Settings.kindKey(encKind);
        int[] deint = { Settings.deinterlace(encKind) < 0 ? oi[Core.FO_DEINTERLACE_DEFAULT] : Settings.deinterlace(encKind) };
        // the slider's range here is 0 to 35 (the core accepts up to 51: beyond 35 the picture is poor)
        int qlo = Math.max(0, oi[Core.FO_QUALITY_MIN]), qhi = Math.min(Settings.QUALITY_MAX, oi[Core.FO_QUALITY_MAX]);
        int[] quality = { Settings.quality(encKind) < 0 ? Settings.clamp(oi[Core.FO_QUALITY_DEFAULT], qlo, qhi)
                : Settings.clamp(Settings.quality(encKind), qlo, qhi) };

        if (oi[Core.FO_HAS_DEINTERLACE] != 0) {
            block.addView(Ui.label(c, ot[Core.FT_DEINT_LABEL]));
            RadioGroup g = new RadioGroup(c);
            RadioButton keep = new RadioButton(c), dbl = new RadioButton(c);
            keep.setText(ot[Core.FT_DEINT_KEEP]);
            dbl.setText(ot[Core.FT_DEINT_DOUBLE]);
            keep.setId(View.generateViewId());
            dbl.setId(View.generateViewId());
            g.addView(dbl);   // the default first
            g.addView(keep);
            lock(keep);
            lock(dbl);
            (deint[0] == Core.DEINTERLACE_KEEP_FIELDS ? keep : dbl).setChecked(true);
            TextView help = Ui.help(c, "");
            Runnable showHelp = () -> {
                boolean k = deint[0] == Core.DEINTERLACE_KEEP_FIELDS;
                help.setText(k ? ot[Core.FT_DEINT_KEEP_HELP] + " OK to use if your camera is set to progressive."
                        : ot[Core.FT_DEINT_DOUBLE_HELP]);
                help.setTextColor(k ? Ui.WARN : Ui.TEXT2);
            };
            showHelp.run();
            g.setOnCheckedChangeListener((gr, id) -> {
                deint[0] = id == keep.getId() ? Core.DEINTERLACE_KEEP_FIELDS : 1 - Core.DEINTERLACE_KEEP_FIELDS;
                Settings.setInt("gui.deinterlace_" + ek, deint[0]);
                showHelp.run();
                pushHint();
            });
            block.addView(g, Ui.fillWidth());
            block.addView(help);
        }

        if (oi[Core.FO_HAS_QUALITY] != 0) {
            int lo = qlo, hi = qhi;
            TextView label = Ui.label(c, ot[Core.FT_QUALITY_LABEL] + ": " + quality[0]);
            block.addView(label);
            SeekBar bar = new SeekBar(c);
            bar.setMax(hi - lo);
            bar.setProgress(quality[0] - lo);
            bar.setContentDescription(ot[Core.FT_QUALITY_LABEL]);
            lock(bar);
            block.addView(bar, Ui.fillWidth());
            bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                @Override public void onProgressChanged(SeekBar s, int p, boolean user) {
                    quality[0] = lo + p;
                    label.setText(ot[Core.FT_QUALITY_LABEL] + ": " + quality[0]);
                }
                @Override public void onStartTrackingTouch(SeekBar s) {}
                @Override public void onStopTrackingTouch(SeekBar s) {
                    Settings.setInt("gui.quality_" + ek, quality[0]);
                    pushHint();
                }
            });
        }

    }

    private void pushHint() {
        CaptureService svc = host.service();
        if (svc != null) svc.pushOutputHint();
    }

    // ---- input dependent parts -----------------------------------------------------------------

    void updateInputVisibility() {
        boolean analog = Settings.input() != Core.INPUT_DV;
        if (analogBlock != null) analogBlock.setVisibility(analog ? VISIBLE : GONE);
        if (dvBlock != null) dvBlock.setVisibility(analog ? GONE : VISIBLE);
        if (perfBlock != null) perfBlock.setVisibility(analog ? VISIBLE : GONE);
    }

    /** Re-reads the analog controls from the core (ranges, values, hue enabled for NTSC only). */
    void refreshControls() {
        CaptureService svc = host.service();
        long s = svc != null ? svc.session() : 0;
        boolean any = false;
        for (Slider sl : sliders) any |= sl.load(s);
        if (pictureRows != null) pictureRows.setVisibility(any ? VISIBLE : GONE);
        if (pictureNote != null) pictureNote.setVisibility(any ? GONE : VISIBLE);
    }

    /** One analog control: label, value, slider, reset (port of SliderRow; live while capturing). */
    private final class Slider {
        final int control;
        final LinearLayout row;
        final TextView label, value;
        final SeekBar bar;
        final Button reset;
        int min, step = 1, def;
        boolean loading;

        Slider(Context c, int control) {
            this.control = control;
            row = Ui.column(c);
            LinearLayout top = Ui.row(c);
            label = Ui.text(c, "", 15, Ui.TEXT);
            value = Ui.text(c, "", 13, Ui.TEXT2);
            value.setFontFeatureSettings("tnum");
            top.addView(label, Ui.weight(1));
            top.addView(value);
            top.setPadding(0, Ui.dp(c, 8), 0, 0);
            row.addView(top, Ui.fillWidth());
            LinearLayout bottom = Ui.row(c);
            bar = new SeekBar(c);
            bottom.addView(bar, Ui.weight(1));
            reset = new Button(c, null, android.R.attr.borderlessButtonStyle);
            reset.setText("Reset");
            reset.setTextSize(13);
            bottom.addView(reset);
            row.addView(bottom, Ui.fillWidth());
            bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                @Override public void onProgressChanged(SeekBar s, int p, boolean user) {
                    if (loading) return;
                    int v = min + p * step;
                    showValue(v);
                    CaptureService svc = host.service();
                    if (svc != null) svc.setControl(control, v);
                }
                @Override public void onStartTrackingTouch(SeekBar s) {}
                @Override public void onStopTrackingTouch(SeekBar s) {}
            });
            reset.setOnClickListener(v -> bar.setProgress((def - min) / step));
        }

        void showValue(int v) {
            value.setText(control == Core.CTL_AUDIO_GAIN ? String.format(java.util.Locale.ROOT, "%.1f dB", v / 10.0)
                    : Integer.toString(v));
        }

        /** Takes what the core reports without echoing it back; false if the control is unknown. */
        boolean load(long session) {
            int[] info = session != 0 ? Core.getControl(session, control) : null;
            if (info == null) {
                row.setVisibility(GONE);
                return false;
            }
            loading = true;
            min = info[Core.CT_MIN];
            step = Math.max(1, info[Core.CT_STEP]);
            def = info[Core.CT_DEF];
            String l = Core.controlLabel(session, control);
            label.setText(control == Core.CTL_AUDIO_GAIN ? "Audio gain" : l);
            bar.setContentDescription(label.getText());
            bar.setMax(Math.max(1, (info[Core.CT_MAX] - min) / step));
            bar.setProgress((info[Core.CT_VALUE] - min) / step);
            showValue(info[Core.CT_VALUE]);
            boolean en = info[Core.CT_ENABLED] != 0;
            bar.setEnabled(en);
            reset.setEnabled(en);
            row.setAlpha(en ? 1f : 0.5f);
            row.setVisibility(VISIBLE);
            loading = false;
            return true;
        }
    }
}
