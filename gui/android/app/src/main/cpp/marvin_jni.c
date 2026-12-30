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

/*
 * The JNI layer over marvin_api.h: thin wrappers, one per call the app needs, as static
 * native methods of jonascz.marvincapture.Core. Sessions travel as jlong handles. The
 * status snapshot goes to Java as a few int / long / double arrays plus the core's
 * ready-made strings (the Java side only shows them), so no struct is mirrored in Java;
 * the index constants are in Core.java (ST_*, SL_*, SD_*, SS_*, OPT_*) and must match the
 * order below. The preview renderer and the audio monitor live in preview.c and audio.c.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jni_util.h"
#include "marvin_api.h"

/* ---- strings ------------------------------------------------------------------------ */

jstring mj_string(JNIEnv *env, const char *s)
{
    if (!s)
        s = "";
    size_t n = strlen(s);
    jchar stackbuf[512];
    jchar *u = n <= 512 ? stackbuf : malloc(n * sizeof(jchar));
    if (!u)
        return (*env)->NewStringUTF(env, "");
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)s, *end = p + n;
    while (p < end) {
        unsigned c = *p;
        unsigned cp;
        int len;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xe0) == 0xc0) { cp = c & 0x1f; len = 2; }
        else if ((c & 0xf0) == 0xe0) { cp = c & 0x0f; len = 3; }
        else if ((c & 0xf8) == 0xf0) { cp = c & 0x07; len = 4; }
        else { u[o++] = 0xfffd; p++; continue; }
        if (p + len > end) { u[o++] = 0xfffd; break; }
        int ok = 1;
        for (int i = 1; i < len; i++) {
            if ((p[i] & 0xc0) != 0x80) { ok = 0; break; }
            cp = (cp << 6) | (p[i] & 0x3f);
        }
        if (!ok) { u[o++] = 0xfffd; p++; continue; }
        p += len;
        if (cp >= 0x10000 && cp <= 0x10ffff) {
            cp -= 0x10000;
            u[o++] = (jchar)(0xd800 | (cp >> 10));
            u[o++] = (jchar)(0xdc00 | (cp & 0x3ff));
        } else if (cp < 0x10000) {
            u[o++] = (jchar)cp;
        } else {
            u[o++] = 0xfffd;
        }
    }
    jstring r = (*env)->NewString(env, u, (jsize)o);
    if (u != stackbuf)
        free(u);
    return r;
}

int mj_utf8(JNIEnv *env, jstring s, char *out, size_t cap)
{
    if (!out || cap == 0)
        return -1;
    out[0] = 0;
    if (!s)
        return 0;
    jsize n = (*env)->GetStringLength(env, s);
    const jchar *u = (*env)->GetStringChars(env, s, NULL);
    if (!u)
        return -1;
    size_t o = 0;
    int fit = 0;
    for (jsize i = 0; i < n; i++) {
        unsigned cp = u[i];
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < n && u[i + 1] >= 0xdc00 && u[i + 1] <= 0xdfff) {
            cp = 0x10000 + ((cp - 0xd800) << 10) + (u[i + 1] - 0xdc00);
            i++;
        } else if (cp >= 0xd800 && cp <= 0xdfff) {
            cp = 0xfffd;
        }
        char b[4];
        size_t len;
        if (cp < 0x80) { b[0] = (char)cp; len = 1; }
        else if (cp < 0x800) { b[0] = (char)(0xc0 | (cp >> 6)); b[1] = (char)(0x80 | (cp & 0x3f)); len = 2; }
        else if (cp < 0x10000) {
            b[0] = (char)(0xe0 | (cp >> 12)); b[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
            b[2] = (char)(0x80 | (cp & 0x3f)); len = 3;
        } else {
            b[0] = (char)(0xf0 | (cp >> 18)); b[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
            b[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); b[3] = (char)(0x80 | (cp & 0x3f)); len = 4;
        }
        if (o + len >= cap) { fit = -1; break; }
        memcpy(out + o, b, len);
        o += len;
    }
    out[o] = 0;
    (*env)->ReleaseStringChars(env, s, u);
    return fit;
}

static marvin_session_t *S(jlong h) { return (marvin_session_t *)(intptr_t)h; }

/* ---- process-wide ------------------------------------------------------------------- */

MJ_FN(jint, apiVersion)(JNIEnv *env, jclass c) { (void)env; (void)c; return (jint)marvin_api_version(); }
MJ_FN(jstring, versionString)(JNIEnv *env, jclass c) { (void)c; return mj_string(env, marvin_version_string()); }
MJ_FN(jstring, appVersion)(JNIEnv *env, jclass c) { (void)c; return mj_string(env, marvin_app_version()); }
MJ_FN(jstring, appAbout)(JNIEnv *env, jclass c) { (void)c; return mj_string(env, marvin_app_about()); }
MJ_FN(jstring, errorText)(JNIEnv *env, jclass c, jint st) { (void)c; return mj_string(env, marvin_error_text((marvin_status_t)st)); }
MJ_FN(jstring, strerror)(JNIEnv *env, jclass c, jint st) { (void)c; return mj_string(env, marvin_strerror((marvin_status_t)st)); }
MJ_FN(jstring, noDevicesHint)(JNIEnv *env, jclass c) { (void)c; return mj_string(env, marvin_no_devices_hint()); }

MJ_FN(jint, setAppDirs)(JNIEnv *env, jclass c, jstring config, jstring runtime, jstring temp)
{
    (void)c;
    char a[MARVIN_PATH_MAX], b[MARVIN_PATH_MAX], t[MARVIN_PATH_MAX];
    mj_utf8(env, config, a, sizeof(a));
    mj_utf8(env, runtime, b, sizeof(b));
    mj_utf8(env, temp, t, sizeof(t));
    return (jint)marvin_set_app_dirs(a, b, t);
}

MJ_FN(jint, setFirmwareDir)(JNIEnv *env, jclass c, jstring dir)
{
    (void)c;
    char d[MARVIN_PATH_MAX];
    mj_utf8(env, dir, d, sizeof(d));
    return (jint)marvin_set_firmware_dir(d);
}

MJ_FN(jint, encodersProbe)(JNIEnv *env, jclass c) { (void)env; (void)c; return marvin_encoders_probe(); }
MJ_FN(void, setCpuKeepBusy)(JNIEnv *env, jclass c, jint mode) { (void)env; (void)c; marvin_set_cpu_keep_busy(mode); }
/* The core's log file in dir (the app's cache directory, which Android clears when space runs
 * low; the core deletes ours after 7 days): its path, or null. */
MJ_FN(jstring, logFileStart)(JNIEnv *env, jclass c, jstring dir)
{
    (void)c;
    char d[MARVIN_PATH_MAX], path[MARVIN_PATH_MAX];
    mj_utf8(env, dir, d, sizeof(d));
    if (marvin_log_file_start(d, "MarvinCapture", path, sizeof(path)) != MARVIN_OK)
        return NULL;
    return mj_string(env, path);
}

MJ_FN(void, uiHeartbeat)(JNIEnv *env, jclass c, jboolean alive) { (void)env; (void)c; marvin_ui_heartbeat(alive ? 1 : 0); }

MJ_FN(void, setReplayFile)(JNIEnv *env, jclass c, jstring path)
{
    (void)c;
    char p[MARVIN_PATH_MAX];
    mj_utf8(env, path, p, sizeof(p));
    marvin_set_replay_file(p);
}

/* What the app needs to know about a USB device UsbManager found, all from the core's model
 * table: {display name, marvin_device_fd_problem() text, the open problem of an unsupported
 * sibling, the open problem without USB permission}; "" where nothing applies. null for a
 * vid / pid the core does not know. */
MJ_FN(jobjectArray, usbModel)(JNIEnv *env, jclass c, jint vid, jint pid)
{
    (void)c;
    marvin_device_info_t d;
    memset(&d, 0, sizeof(d));
    d.size = sizeof(d);
    if (marvin_usb_model((uint16_t)vid, (uint16_t)pid, &d) != MARVIN_OK)
        return NULL;
    char name[MARVIN_NAME_MAX * 2], fd[MARVIN_TEXT_MAX * 2], unsup[MARVIN_TEXT_MAX * 2] = "", perm[MARVIN_TEXT_MAX * 2];
    marvin_device_display_name(&d, name, sizeof(name));
    marvin_device_fd_problem(&d, fd, sizeof(fd));
    if (d.state == MARVIN_DEV_UNSUPPORTED)
        marvin_device_open_problem(&d, unsup, sizeof(unsup));
    marvin_device_info_t np = d;
    np.state = MARVIN_DEV_NO_DRIVER;  /* what a missing permission maps to on Android */
    marvin_device_open_problem(&np, perm, sizeof(perm));

    jobjectArray r = (*env)->NewObjectArray(env, 4, (*env)->FindClass(env, "java/lang/String"), NULL);
    if (!r)
        return NULL;
    const char *v[4] = { name, fd, unsup, perm };
    for (int i = 0; i < 4; i++) {
        jstring js = mj_string(env, v[i]);
        (*env)->SetObjectArrayElement(env, r, i, js);
        (*env)->DeleteLocalRef(env, js);
    }
    return r;
}

MJ_FN(jstring, settingsGet)(JNIEnv *env, jclass c, jstring key)
{
    (void)c;
    char k[256], v[MARVIN_PATH_MAX];
    mj_utf8(env, key, k, sizeof(k));
    if (marvin_settings_get(k, v, sizeof(v)) != MARVIN_OK)
        v[0] = 0;
    return mj_string(env, v);
}

MJ_FN(jboolean, settingsSet)(JNIEnv *env, jclass c, jstring key, jstring value)
{
    (void)c;
    char k[256], v[MARVIN_PATH_MAX];
    mj_utf8(env, key, k, sizeof(k));
    mj_utf8(env, value, v, sizeof(v));
    return marvin_settings_set(k, v) == MARVIN_OK;
}

/* ---- update check: the app downloads the VERSION file, the core decides ---------------- */

#define UPDATE_MAX_BYTES (64 * 1024)

MJ_FN(jstring, updateUrl)(JNIEnv *env, jclass c) { (void)c; return mj_string(env, marvin_update_url()); }

MJ_FN(jboolean, updateDue)(JNIEnv *env, jclass c, jlong now)
{
    (void)env; (void)c;
    return marvin_update_due((int64_t)now) ? JNI_TRUE : JNI_FALSE;
}

/* The downloaded file and the current time (seconds since 1970); true when the file was a valid
 * VERSION file and the check is recorded (marvin_update_check_json). */
MJ_FN(jboolean, updateCheck)(JNIEnv *env, jclass c, jbyteArray json, jlong now)
{
    (void)c;
    jsize n = json ? (*env)->GetArrayLength(env, json) : 0;
    if (n <= 0 || n > UPDATE_MAX_BYTES)
        return JNI_FALSE;
    char *buf = malloc((size_t)n);
    if (!buf)
        return JNI_FALSE;
    (*env)->GetByteArrayRegion(env, json, 0, n, (jbyte *)buf);
    marvin_update_info_t info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    marvin_status_t st = marvin_update_check_json(buf, (size_t)n, (int64_t)now, &info);
    free(buf);
    return st == MARVIN_OK ? JNI_TRUE : JNI_FALSE;
}

/* {the notice ("MarvinCapture 1.1 is available (you have 1.0)."), latest version, download
 * address or "", release notes (plain text, may contain newlines) or ""} when the last check found a newer version, else null. */
MJ_FN(jobjectArray, updateKnown)(JNIEnv *env, jclass c)
{
    (void)c;
    marvin_update_info_t info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (!marvin_update_known(&info))
        return NULL;
    char text[MARVIN_TEXT_MAX];
    marvin_format_update(&info, text, sizeof(text));
    jobjectArray r = (*env)->NewObjectArray(env, 4, (*env)->FindClass(env, "java/lang/String"), NULL);
    if (!r)
        return NULL;
    const char *v[4] = { text, info.latest, info.download_url, info.notes };
    for (int i = 0; i < 4; i++) {
        jstring js = mj_string(env, v[i]);
        (*env)->SetObjectArrayElement(env, r, i, js);
        (*env)->DeleteLocalRef(env, js);
    }
    return r;
}

MJ_FN(jstring, stdName)(JNIEnv *env, jclass c, jint std) { (void)c; return mj_string(env, marvin_std_name((marvin_std_t)std)); }

/* the standards the app offers, in display order (Auto first) */
MJ_FN(jintArray, stdList)(JNIEnv *env, jclass c)
{
    (void)c;
    marvin_std_t list[MARVIN_STD_COUNT];
    jint v[MARVIN_STD_COUNT];
    int n = marvin_std_list(list, MARVIN_STD_COUNT);
    for (int i = 0; i < n; i++)
        v[i] = (jint)list[i];
    jintArray r = (*env)->NewIntArray(env, n);
    if (r)
        (*env)->SetIntArrayRegion(env, r, 0, n, v);
    return r;
}

/* ---- formats -------------------------------------------------------------------------- */

MJ_FN(jintArray, formats)(JNIEnv *env, jclass c, jint kind)
{
    (void)c;
    marvin_format_info_t f[MARVIN_FMT_COUNT];
    for (int i = 0; i < MARVIN_FMT_COUNT; i++)
        f[i].size = sizeof(f[i]);
    int n = marvin_formats((marvin_kind_t)kind, f, MARVIN_FMT_COUNT);
    if (n < 0)
        n = 0;
    if (n > MARVIN_FMT_COUNT)
        n = MARVIN_FMT_COUNT;
    jint ids[MARVIN_FMT_COUNT];
    for (int i = 0; i < n; i++)
        ids[i] = (jint)f[i].format;
    jintArray r = (*env)->NewIntArray(env, n);
    if (r)
        (*env)->SetIntArrayRegion(env, r, 0, n, ids);
    return r;
}

static int format_info(jint f, marvin_format_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    return marvin_format_info((marvin_format_t)f, out) == MARVIN_OK;
}

MJ_FN(jstring, formatLabel)(JNIEnv *env, jclass c, jint f)
{
    (void)c;
    marvin_format_info_t i;
    return mj_string(env, format_info(f, &i) ? i.label : "");
}

/* Core.FMT_*: 1 title, 2 scene split, 4 multi-pass, 8 default of its kind, 16 aspect, 32 scene split
 * always on (HDV MOV / MKV); the kind << 8. */
MJ_FN(jint, formatFlags)(JNIEnv *env, jclass c, jint f)
{
    (void)env; (void)c;
    marvin_format_info_t i;
    if (!format_info(f, &i))
        return 0;
    return (i.supports_title ? 1 : 0) | (i.supports_scene_split ? 2 : 0) |
           (i.supports_retry ? 4 : 0) | (i.is_default ? 8 : 0) | (i.supports_aspect ? 16 : 0) |
           (i.scene_split_forced ? 32 : 0) | ((jint)i.kind << 8);
}

MJ_FN(jstring, formatWarning)(JNIEnv *env, jclass c, jint f)
{
    (void)c;
    char w[1024];
    marvin_format_warning((marvin_format_t)f, w, sizeof(w));
    return mj_string(env, w);
}

/* The name field's help: which of the formats store the title (input Core.INPUT_DV: format the DV
 * one, formatHdv the HDV one; an analog input: format the analog one). A negative format (no list
 * yet) is left out. */
MJ_FN(jstring, formatTitleHelp)(JNIEnv *env, jclass c, jint input, jint format, jint formatHdv)
{
    (void)c;
    char w[512];
    marvin_format_title_help((marvin_input_t)input, format >= 0 ? (marvin_format_t)format : MARVIN_FMT_COUNT,
                             formatHdv >= 0 ? (marvin_format_t)formatHdv : MARVIN_FMT_COUNT, w, sizeof(w));
    return mj_string(env, w);
}

/* The aspect setting's help for format f: what it does, or why it is off and which formats store one. */
MJ_FN(jstring, formatAspectHelp)(JNIEnv *env, jclass c, jint f)
{
    (void)c;
    char w[512];
    marvin_format_aspect_help(f >= 0 ? (marvin_format_t)f : MARVIN_FMT_COUNT, w, sizeof(w));
    return mj_string(env, w);
}

/* The format setting's help for a kind (Core.KIND_*): AVI / MOV need a clean finish, HDV MOV / MKV are not truly lossless; "" none. */
MJ_FN(jstring, formatKindHelp)(JNIEnv *env, jclass c, jint kind)
{
    (void)c;
    char w[1024];
    marvin_format_kind_help((marvin_kind_t)kind, w, sizeof(w));
    return mj_string(env, w);
}

/* The scene split setting's help for format f: what it does, or why it is always on. */
MJ_FN(jstring, formatSceneSplitHelp)(JNIEnv *env, jclass c, jint f)
{
    (void)c;
    char w[512];
    marvin_format_scene_split_help(f >= 0 ? (marvin_format_t)f : MARVIN_FMT_COUNT, w, sizeof(w));
    return mj_string(env, w);
}

static int format_options(jint f, marvin_format_options_t *o)
{
    memset(o, 0, sizeof(*o));
    o->size = sizeof(*o);
    return marvin_format_options((marvin_format_t)f, o) == MARVIN_OK;
}

/* {has_quality, has_deinterlace, has_ffv1_compression, quality_min, quality_max,
 *  quality_default, deinterlace_default, ffv1_default, has_pcm_audio, pcm_audio_default,
 *  has_timecode_track, timecode_track_default} (Core.FO_*) */
MJ_FN(jintArray, formatOptionInts)(JNIEnv *env, jclass c, jint f)
{
    (void)c;
    marvin_format_options_t o;
    if (!format_options(f, &o))
        return NULL;
    jint v[12] = { o.has_quality, o.has_deinterlace, o.has_ffv1_compression, o.quality_min,
                  o.quality_max, o.quality_default, o.deinterlace_default, o.ffv1_default,
                  o.has_pcm_audio, o.pcm_audio_default, o.has_timecode_track, o.timecode_track_default };
    jintArray r = (*env)->NewIntArray(env, 12);
    if (r)
        (*env)->SetIntArrayRegion(env, r, 0, 12, v);
    return r;
}

/* The labels and help texts, in marvin_format_options_t order (Core.FT_*). */
MJ_FN(jobjectArray, formatOptionTexts)(JNIEnv *env, jclass c, jint f)
{
    (void)c;
    marvin_format_options_t o;
    if (!format_options(f, &o))
        return NULL;
    const char *v[] = {
        o.quality_label, o.quality_low_label, o.quality_high_label, o.quality_help,
        o.deinterlace_label, o.deinterlace_keep_label, o.deinterlace_double_label,
        o.deinterlace_keep_help, o.deinterlace_double_help,
        o.ffv1_label, o.ffv1_fast_label, o.ffv1_smaller_label, o.ffv1_smallest_label, o.ffv1_help,
        o.note, o.pcm_audio_label, o.pcm_audio_help, o.timecode_track_label, o.timecode_track_help,
    };
    int n = (int)(sizeof(v) / sizeof(v[0]));
    jobjectArray r = (*env)->NewObjectArray(env, n, (*env)->FindClass(env, "java/lang/String"), NULL);
    if (!r)
        return NULL;
    for (int i = 0; i < n; i++) {
        jstring js = mj_string(env, v[i]);
        (*env)->SetObjectArrayElement(env, r, i, js);
        (*env)->DeleteLocalRef(env, js);
    }
    return r;
}

MJ_FN(jstring, formatBytes)(JNIEnv *env, jclass c, jlong bytes)
{
    (void)c;
    char b[64];
    marvin_format_bytes((uint64_t)bytes, b, sizeof(b));
    return mj_string(env, b);
}

MJ_FN(jint, nextFileNumber)(JNIEnv *env, jclass c, jstring path)
{
    (void)c;
    char p[MARVIN_PATH_MAX];
    mj_utf8(env, path, p, sizeof(p));
    return (jint)marvin_next_file_number(p);
}

/* "" if the name is usable, else the reason. */
MJ_FN(jstring, validateOutputName)(JNIEnv *env, jclass c, jstring name)
{
    (void)c;
    char n[MARVIN_PATH_MAX], why[256] = "";
    mj_utf8(env, name, n, sizeof(n));
    if (marvin_validate_output_name(n, why, sizeof(why)))
        why[0] = 0;
    return mj_string(env, why);
}

MJ_FN(jboolean, stopReasonAbnormal)(JNIEnv *env, jclass c, jint r)
{
    (void)env; (void)c;
    return marvin_stop_reason_abnormal((marvin_stop_reason_t)r) != 0;
}

static void log_event(const marvin_event_t *e)
{
    int prio = ANDROID_LOG_INFO;
    if (e->kind == MARVIN_EVT_LOG) {
        prio = e->a >= 3 ? ANDROID_LOG_ERROR : e->a == 2 ? ANDROID_LOG_WARN
             : e->a == 1 ? ANDROID_LOG_INFO : ANDROID_LOG_DEBUG;
        __android_log_print(prio, "marvin-core", "%s", e->text);
        return;   /* the core has written it to the log file itself */
    }
    char line[MARVIN_EVENT_LINE_MAX];
    if (!marvin_format_event(e, line, sizeof(line)))
        return;
    __android_log_print(e->kind == MARVIN_EVT_ERROR ? ANDROID_LOG_ERROR : ANDROID_LOG_DEBUG,
                        "marvin-core", "%s", line);
    marvin_log_file_write(line);
}

/* The process-wide log lines (marvin_poll_event(NULL)) go to logcat only. */
MJ_FN(void, drainProcessLog)(JNIEnv *env, jclass c)
{
    (void)env; (void)c;
    marvin_event_t e;
    e.size = sizeof(e);
    while (marvin_poll_event(NULL, &e) == 1) {
        log_event(&e);
        e.size = sizeof(e);
    }
}

/* ---- session --------------------------------------------------------------------------- */

MJ_FN(jlong, open)(JNIEnv *env, jclass c, jstring id, jintArray status)
{
    (void)c;
    char d[MARVIN_PATH_MAX];
    mj_utf8(env, id, d, sizeof(d));
    marvin_session_t *s = NULL;
    jint st = (jint)marvin_open(d, &s);
    if (status && (*env)->GetArrayLength(env, status) > 0)
        (*env)->SetIntArrayRegion(env, status, 0, 1, &st);
    return st == MARVIN_OK ? (jlong)(intptr_t)s : 0;
}

MJ_FN(void, close)(JNIEnv *env, jclass c, jlong s) { (void)env; (void)c; marvin_close(S(s)); }
MJ_FN(jint, setInput)(JNIEnv *env, jclass c, jlong s, jint in) { (void)env; (void)c; return (jint)marvin_set_input(S(s), (marvin_input_t)in); }
/* Whether this build can bring up the input at all (marvin_input_available): null when it can,
 * otherwise the reason for the user (the analog inputs need the core's analog source: acap on phones). */
MJ_FN(jstring, inputUnavailable)(JNIEnv *env, jclass c, jint in)
{
    (void)c;
    char why[256];
    if (marvin_input_available((marvin_input_t)in, why, sizeof(why)))
        return NULL;
    return mj_string(env, why[0] ? why : marvin_error_text(MARVIN_ERR_UNSUPPORTED));
}
MJ_FN(jint, setStandard)(JNIEnv *env, jclass c, jlong s, jint std) { (void)env; (void)c; return (jint)marvin_set_standard(S(s), (marvin_std_t)std); }
MJ_FN(jint, setControl)(JNIEnv *env, jclass c, jlong s, jint ctl, jint v) { (void)env; (void)c; return (jint)marvin_set_control(S(s), (marvin_control_t)ctl, v); }
MJ_FN(void, setAspect)(JNIEnv *env, jclass c, jlong s, jint a) { (void)env; (void)c; marvin_set_aspect(S(s), (marvin_aspect_t)a); }
MJ_FN(void, monitorEnable)(JNIEnv *env, jclass c, jlong s, jboolean on) { (void)env; (void)c; marvin_monitor_enable(S(s), on ? 1 : 0); }
/* cmd = marvin_deck_cmd_t (Core.DECK_*). Non-blocking. */
MJ_FN(jint, deck)(JNIEnv *env, jclass c, jlong s, jint cmd)
{
    (void)env; (void)c;
    return (jint)marvin_deck(S(s), (marvin_deck_cmd_t)cmd);
}

MJ_FN(jint, deckSpeedCount)(JNIEnv *env, jclass c) { (void)env; (void)c; return marvin_deck_speed_count(); }
/* With what is known of the connected deck: "Slow play 1 (fastest, 0.5x)". */
MJ_FN(jstring, deckSpeedLabel)(JNIEnv *env, jclass c, jlong s, jint i)
{
    (void)c;
    marvin_status_snapshot_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    const int have = marvin_get_status(S(s), &st) == MARVIN_OK;
    char label[64];
    marvin_format_deck_speed_label(have ? &st : NULL, i, label, sizeof(label));
    return mj_string(env, label);
}
MJ_FN(jboolean, deckSpeedStartsGroup)(JNIEnv *env, jclass c, jint i)
{
    (void)env; (void)c;
    return marvin_deck_speed_starts_group(i) != 0;
}
/* The menu opens only from its enabled button, so a deck is there (deck_available 1). */
MJ_FN(jboolean, deckSpeedAllowed)(JNIEnv *env, jclass c, jint state, jint deck, jint missing, jint i)
{
    (void)env; (void)c;
    return marvin_deck_speed_allowed((marvin_state_t)state, 1, (marvin_deck_state_t)deck, (uint32_t)missing, i) != 0;
}
MJ_FN(jint, deckSpeed)(JNIEnv *env, jclass c, jlong s, jint i)
{
    (void)env; (void)c;
    return (jint)marvin_deck_speed(S(s), i);
}
MJ_FN(jint, captureStop)(JNIEnv *env, jclass c, jlong s) { (void)env; (void)c; return (jint)marvin_capture_stop(S(s)); }

/* {min, max, step, def, value, enabled} (Core.CT_*), or null. */
MJ_FN(jintArray, getControl)(JNIEnv *env, jclass c, jlong s, jint ctl)
{
    (void)c;
    marvin_control_info_t i;
    memset(&i, 0, sizeof(i));
    i.size = sizeof(i);
    if (marvin_get_control(S(s), (marvin_control_t)ctl, &i) != MARVIN_OK)
        return NULL;
    jint v[6] = { i.min, i.max, i.step, i.def, i.value, i.enabled };
    jintArray r = (*env)->NewIntArray(env, 6);
    if (r)
        (*env)->SetIntArrayRegion(env, r, 0, 6, v);
    return r;
}

MJ_FN(jstring, controlLabel)(JNIEnv *env, jclass c, jlong s, jint ctl)
{
    (void)c;
    marvin_control_info_t i;
    memset(&i, 0, sizeof(i));
    i.size = sizeof(i);
    if (marvin_get_control(S(s), (marvin_control_t)ctl, &i) != MARVIN_OK)
        i.label[0] = 0;
    return mj_string(env, i.label);
}

/* Capture options from Java: path, title and the Core.OPT_* ints. One pass; deck commands only when
 * OPT_START_DECK is set ("rewind, play and capture"). */
static int build_opts(JNIEnv *env, jstring path, jstring title, jintArray opts, marvin_capture_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->size = sizeof(*o);
    marvin_capture_opts_defaults(o);
    if (mj_utf8(env, path, o->path, sizeof(o->path)) != 0)
        return 0;
    mj_utf8(env, title, o->title, sizeof(o->title));
    jint v[16];
    if (!opts || (*env)->GetArrayLength(env, opts) < 16)
        return 0;
    (*env)->GetIntArrayRegion(env, opts, 0, 16, v);
    /* a negative format or format setting keeps the core's default */
    if (v[0] >= 0) o->format_analog = (marvin_format_t)v[0];
    if (v[1] >= 0) o->format_dv = (marvin_format_t)v[1];
    if (v[2] >= 0) o->format_hdv = (marvin_format_t)v[2];
    o->aspect = (marvin_aspect_t)v[3];
    o->scene_split = v[4];
    o->idle_stop_minutes = v[5];
    o->max_duration_minutes = v[6];
    o->first_number = (unsigned)v[7];
    if (v[8] >= 0) o->deinterlace = v[8];
    if (v[9] >= 0) o->video_quality = v[9];
    if (v[10] >= 0) o->ffv1_compression = v[10];
    o->retry = 0;   /* a manual capture: no deck control, no retry of bad sections */
    o->start_deck = v[11] != 0;
    o->rewind_first = v[12] != 0;
    o->aspect_hdv = (marvin_aspect_t)v[13];  /* HDV files; aspect (v[3]) is analog and DV files' */
    if (v[14] >= 0) o->pcm_audio = v[14];
    if (v[15] >= 0) o->timecode_track = v[15];
    return 1;
}

/* nums: {free_bytes, minutes_left, fat32, collision, low_space}; strs: {first_path, message, and what to ask
 * before the capture (marvin_format_output_question()): title, text, "" for nothing}. */
MJ_FN(jint, checkOutput)(JNIEnv *env, jclass c, jlong s, jstring path, jstring title, jintArray opts,
                         jlongArray nums, jobjectArray strs)
{
    (void)c;
    marvin_capture_opts_t o;
    if (!build_opts(env, path, title, opts, &o))
        return MARVIN_ERR_ARG;
    marvin_output_check_t chk;
    memset(&chk, 0, sizeof(chk));
    chk.size = sizeof(chk);
    marvin_status_t st = marvin_check_output(S(s), &o, &chk);
    jlong n[5] = { (jlong)chk.free_bytes, (jlong)chk.minutes_left, chk.fat32, chk.collision, chk.low_space };
    if (nums && (*env)->GetArrayLength(env, nums) >= 5)
        (*env)->SetLongArrayRegion(env, nums, 0, 5, n);
    if (strs && (*env)->GetArrayLength(env, strs) >= 4) {
        char title[64] = "", text[512] = "";
        marvin_format_output_question(&chk, title, sizeof(title), text, sizeof(text));
        const char *v[4] = { chk.first_path, chk.message, title, text };
        for (int i = 0; i < 4; i++) {
            jstring js = mj_string(env, v[i]);
            (*env)->SetObjectArrayElement(env, strs, i, js);
            (*env)->DeleteLocalRef(env, js);
        }
    }
    return (jint)st;
}

MJ_FN(jint, setOutputHint)(JNIEnv *env, jclass c, jlong s, jstring path, jstring title, jintArray opts)
{
    (void)c;
    marvin_capture_opts_t o;
    if (!build_opts(env, path, title, opts, &o))
        return MARVIN_ERR_ARG;
    return (jint)marvin_set_output_hint(S(s), &o);
}

MJ_FN(jint, captureStart)(JNIEnv *env, jclass c, jlong s, jstring path, jstring title, jintArray opts,
                          jboolean overwrite)
{
    (void)c;
    marvin_capture_opts_t o;
    if (!build_opts(env, path, title, opts, &o))
        return MARVIN_ERR_ARG;
    return (jint)marvin_capture_start(S(s), &o, overwrite ? 1 : 0);
}

/* Returns the event kind, or -1 when none is pending; a[0] = the event's a, text[0] its text.
 * Log lines are also written to logcat. */
MJ_FN(jint, pollEvent)(JNIEnv *env, jclass c, jlong s, jintArray a, jobjectArray text)
{
    (void)c;
    marvin_event_t e;
    memset(&e, 0, sizeof(e));
    e.size = sizeof(e);
    if (marvin_poll_event(S(s), &e) != 1)
        return -1;
    log_event(&e);
    jint av = e.a;
    if (a && (*env)->GetArrayLength(env, a) > 0)
        (*env)->SetIntArrayRegion(env, a, 0, 1, &av);
    if (text && (*env)->GetArrayLength(env, text) > 0) {
        jstring t = mj_string(env, e.text);
        (*env)->SetObjectArrayElement(env, text, 0, t);
        (*env)->DeleteLocalRef(env, t);
    }
    return (jint)e.kind;
}

/* The status snapshot plus everything derived from it by the core's text and enable rules.
 * Index order = Core.ST_* (ints), SL_* (longs), SD_* (doubles), SS_* (strings). */
#define N_INTS 34
#define N_LONGS 7
#define N_DOUBLES 11
#define N_STRS 24

MJ_FN(jint, getStatus)(JNIEnv *env, jclass c, jlong h, jintArray ints, jlongArray longs,
                       jdoubleArray dbls, jobjectArray strs)
{
    (void)c;
    marvin_status_snapshot_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    marvin_status_t r = marvin_get_status(S(h), &st);
    if (r != MARVIN_OK)
        return (jint)r;

    int deck_available = st.input != MARVIN_INPUT_DV || st.camera_present != 0;
    int eject_ok = 0;
    int eject_shown = marvin_deck_eject_button(st.state, deck_available, st.deck, st.deck_can_eject, &eject_ok);
    char short_text[MARVIN_PATH_MAX + 128];
    int hub = marvin_format_status_short(&st, 0, short_text, sizeof(short_text));

    jint iv[N_INTS] = {
        st.state, st.input, st.stream_kind, st.signal, st.is_60hz, st.dar_num, st.dar_den,
        st.deck, st.camera_present, st.progress_percent, st.disk_low, st.stop_reason,
        st.stop_no_video, st.retry_attempt, st.retry_attempts, st.last_error,
        marvin_state_is_capturing(st.state),
        marvin_manual_capture_allowed(st.state, deck_available, st.deck, st.signal),
        marvin_capture_action_allowed(st.state, deck_available, MARVIN_CAPTURE_STOP),
        st.deck_busy, st.width, st.height, st.video_interlaced,
        marvin_stop_reason_abnormal(st.stop_reason), hub,
        marvin_deck_cmd_allowed(st.state, deck_available, st.deck, MARVIN_DECK_CMD_REW),
        marvin_deck_cmd_allowed(st.state, deck_available, st.deck, MARVIN_DECK_CMD_PLAY),
        marvin_deck_cmd_allowed(st.state, deck_available, st.deck, MARVIN_DECK_CMD_STOP),
        marvin_deck_cmd_allowed(st.state, deck_available, st.deck, MARVIN_DECK_CMD_FF),
        marvin_capture_action_allowed(st.state, deck_available, MARVIN_CAPTURE_START_AUTO),
        eject_shown, eject_ok,
        marvin_deck_speed_button(st.state, deck_available, st.deck), (jint)st.deck_speed_missing,
    };
    jlong lv[N_LONGS] = {
        (jlong)st.frames, (jlong)st.frames_error, (jlong)st.frames_dropped, (jlong)st.bytes_written,
        (jlong)st.total_bytes_written, (jlong)st.disk_free_bytes, (jlong)st.write_dropped,
    };
    jdouble dv[N_DOUBLES] = {
        st.elapsed_s, st.idle_stop_remaining_s, st.duration_remaining_s,
        st.audio_peak_db[0], st.audio_peak_db[1], st.est_seconds_left,
        st.audio_rms_db[0], st.audio_rms_db[1], st.capture_idle_stop_s, st.capture_duration_s,
        st.idle_s,
    };
    if (ints && (*env)->GetArrayLength(env, ints) >= N_INTS)
        (*env)->SetIntArrayRegion(env, ints, 0, N_INTS, iv);
    if (longs && (*env)->GetArrayLength(env, longs) >= N_LONGS)
        (*env)->SetLongArrayRegion(env, longs, 0, N_LONGS, lv);
    if (dbls && (*env)->GetArrayLength(env, dbls) >= N_DOUBLES)
        (*env)->SetDoubleArrayRegion(env, dbls, 0, N_DOUBLES, dv);
    if (!strs || (*env)->GetArrayLength(env, strs) < N_STRS)
        return MARVIN_OK;

    char state[128], signal[128], frames[256], frames_detail[MARVIN_FRAMES_DETAIL_MAX], capture_info[MARVIN_FRAMES_DETAIL_MAX], sizes[128], free_text[256],
         storage_detail[1024], line[512], countdown[96], stop_line[96];
    marvin_format_state(&st, state, sizeof(state));
    marvin_format_signal(&st, signal, sizeof(signal));
    marvin_format_frames(&st, frames, sizeof(frames));
    marvin_format_frames_detail(&st, frames_detail, sizeof(frames_detail));
    marvin_preview_capture_info(&st, capture_info, sizeof(capture_info));
    marvin_format_sizes(&st, sizes, sizeof(sizes));
    marvin_format_storage_free(&st, free_text, sizeof(free_text));
    marvin_format_storage_detail(&st, storage_detail, sizeof(storage_detail));
    marvin_format_status_line(&st, line, sizeof(line));
    marvin_format_stop_countdown(&st, countdown, sizeof(countdown));
    marvin_format_stop_line(&st, stop_line, sizeof(stop_line));

    char deck_tip[160], deck_state[160];
    marvin_format_deck_tip(st.deck, st.deck_busy, deck_tip, sizeof(deck_tip));
    marvin_format_deck_state(st.deck, st.camera_name, deck_state, sizeof(deck_state));
    char saved[MARVIN_TEXT_MAX];
    marvin_format_saved_file(&st, saved, sizeof(saved));
    char preview_text[MARVIN_TEXT_MAX + 64];
    marvin_preview_message(&st, 0, 0, preview_text, sizeof(preview_text));
    const char *sv[N_STRS] = {
        short_text, state, signal, frames, frames_detail, sizes, free_text, storage_detail,
        st.detail, st.error_text, st.stop_text, st.current_file, st.video_label, st.timecode,
        line, marvin_manual_capture_block_text(deck_available, st.deck, st.signal), countdown, stop_line,
        deck_state, deck_tip, capture_info, st.saved_file, saved, preview_text,
    };
    for (int i = 0; i < N_STRS; i++) {
        jstring js = mj_string(env, sv[i]);
        (*env)->SetObjectArrayElement(env, strs, i, js);
        (*env)->DeleteLocalRef(env, js);
    }
    return MARVIN_OK;
}

/* marvin_preview_message(): whether the box shows, on the snapshot fields that decide it (the activity
 * has them from getStatus and knows the picture and the box). Its text is getStatus's SS_PREVIEW_TEXT. */
MJ_FN(jboolean, previewBoxShows)(JNIEnv *env, jclass c, jint signal, jdouble idle_s,
                                 jboolean has_picture, jboolean shown)
{
    (void)env;
    (void)c;
    marvin_status_snapshot_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    st.signal = signal;
    st.idle_s = idle_s;
    return marvin_preview_message(&st, has_picture, shown, NULL, 0) ? JNI_TRUE : JNI_FALSE;
}

/* ---- playback of captured files (the library) -------------------------------------------- */

static marvin_player_t *PL(jlong h) { return (marvin_player_t *)(intptr_t)h; }

/* {duration, playable, has_video, has_audio, width, height, dar_num, dar_den, frame_rate} into
 * out (Core.MI_*); returns the marvin_status_t. */
MJ_FN(jint, mediaProbe)(JNIEnv *env, jclass c, jstring path, jdoubleArray out)
{
    (void)c;
    char p[MARVIN_PATH_MAX];
    mj_utf8(env, path, p, sizeof(p));
    marvin_media_info_t mi;
    memset(&mi, 0, sizeof(mi));
    mi.size = sizeof(mi);
    marvin_status_t st = marvin_media_probe(p, &mi);
    if (st == MARVIN_OK && out && (*env)->GetArrayLength(env, out) >= 9) {
        jdouble d[9] = { mi.duration, mi.playable, mi.has_video, mi.has_audio, mi.width, mi.height,
                         mi.dar_num, mi.dar_den, mi.frame_rate };
        (*env)->SetDoubleArrayRegion(env, out, 0, 9, d);
    }
    return (jint)st;
}

/* The still for the file list: ARGB pixels (as Bitmap.setPixels wants them) into argb
 * (maxW * maxH values), its size into wh[0..1]. Returns the marvin_status_t. */
MJ_FN(jint, mediaThumbnail)(JNIEnv *env, jclass c, jstring path, jint maxW, jint maxH, jintArray argb,
                            jintArray wh)
{
    (void)c;
    if (!argb || !wh || maxW < 1 || maxH < 1 || (*env)->GetArrayLength(env, argb) < maxW * maxH ||
        (*env)->GetArrayLength(env, wh) < 2)
        return (jint)MARVIN_ERR_ARG;
    char p[MARVIN_PATH_MAX];
    mj_utf8(env, path, p, sizeof(p));
    uint32_t *px = malloc((size_t)maxW * (size_t)maxH * 4);
    if (!px)
        return (jint)MARVIN_ERR_NOMEM;
    int w = 0, h = 0;
    marvin_status_t st = marvin_media_thumbnail(p, maxW, maxH, px, &w, &h);
    if (st == MARVIN_OK) {
        (*env)->SetIntArrayRegion(env, argb, 0, w * h, (const jint *)px);
        jint d[2] = { w, h };
        (*env)->SetIntArrayRegion(env, wh, 0, 2, d);
    }
    free(px);
    return (jint)st;
}

/* Opens a player (paused at the start): handle into out[0]. Returns the marvin_status_t;
 * MARVIN_ERR_CODEC means "the phone's own player has to". */
MJ_FN(jint, playerOpen)(JNIEnv *env, jclass c, jstring path, jlongArray out)
{
    (void)c;
    char p[MARVIN_PATH_MAX];
    mj_utf8(env, path, p, sizeof(p));
    marvin_player_t *pl = NULL;
    marvin_status_t st = marvin_player_open(p, &pl);
    jlong h = (jlong)(intptr_t)pl;
    if (out && (*env)->GetArrayLength(env, out) >= 1)
        (*env)->SetLongArrayRegion(env, out, 0, 1, &h);
    else if (pl)
        marvin_player_close(pl);
    return (jint)st;
}

/* After previewDetach and audioDetach. Blocks briefly (the decode thread ends). */
MJ_FN(void, playerClose)(JNIEnv *env, jclass c, jlong h) { (void)env; (void)c; marvin_player_close(PL(h)); }
MJ_FN(void, playerPlay)(JNIEnv *env, jclass c, jlong h) { (void)env; (void)c; marvin_player_play(PL(h)); }
MJ_FN(void, playerPause)(JNIEnv *env, jclass c, jlong h) { (void)env; (void)c; marvin_player_pause(PL(h)); }
MJ_FN(void, playerSeek)(JNIEnv *env, jclass c, jlong h, jdouble s) { (void)env; (void)c; marvin_player_seek(PL(h), s); }

/* {position, duration, playing, ended, seeking, error} into out (Core.PS_*). */
MJ_FN(jint, playerStatus)(JNIEnv *env, jclass c, jlong h, jdoubleArray out)
{
    (void)c;
    marvin_player_status_t st;
    memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    marvin_status_t r = marvin_player_get_status(PL(h), &st);
    if (r == MARVIN_OK && out && (*env)->GetArrayLength(env, out) >= 6) {
        jdouble d[6] = { st.position, st.duration, st.playing, st.ended, st.seeking, st.error };
        (*env)->SetDoubleArrayRegion(env, out, 0, 6, d);
    }
    return (jint)r;
}

MJ_FN(jstring, formatPlayTime)(JNIEnv *env, jclass c, jdouble seconds, jdouble total)
{
    (void)c;
    char b[32];
    marvin_format_play_time(seconds, total, b, sizeof(b));
    return mj_string(env, b);
}
