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

#include "marvin_settings.h"
#include "../core/marvin_fs.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#include <shlobj.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static int ieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static char *marvin_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

void marvin_settings_init(marvin_settings_t *s)
{
    memset(s, 0, sizeof(*s));
}

static void free_entries(marvin_settings_t *s)
{
    for (size_t i = 0; i < s->count; i++) {
        free(s->entries[i].section);
        free(s->entries[i].key);
        free(s->entries[i].value);
    }
    free(s->entries);
    s->entries = NULL;
    s->count = 0;
    s->capacity = 0;
}

void marvin_settings_free(marvin_settings_t *s)
{
    free_entries(s);
}

static marvin_settings_entry_t *find_entry(const marvin_settings_t *s, const char *section,
                                         const char *key)
{
    for (size_t i = 0; i < s->count; i++) {
        if (strcmp(s->entries[i].section, section) == 0 && strcmp(s->entries[i].key, key) == 0)
            return &s->entries[i];
    }
    return NULL;
}

/* Process-wide: a load-modify-save of the file must not interleave with another one, or the
 * later save writes back the older copy and loses the other's key. */
static pthread_mutex_t g_file_lock = PTHREAD_MUTEX_INITIALIZER;

static int has_line_break(const char *s)
{
    return strpbrk(s, "\r\n") != NULL;
}

/* What the file format can hold and read back unchanged: a line break would start a new line (a
 * value could inject a key or section), a key starting with ';' '#' or '[' reads back as a
 * comment or header, a '=' in a key ends it early, and trim() drops a key's edge whitespace. */
int marvin_settings_key_valid(const char *section, const char *key)
{
    if (!section || !key || !*key)
        return 0;
    if (has_line_break(section) || has_line_break(key) || strchr(key, '='))
        return 0;
    if (*key == ';' || *key == '#' || *key == '[')
        return 0;
    if (isspace((unsigned char)key[0]) || isspace((unsigned char)key[strlen(key) - 1]))
        return 0;
    return 1;
}

static int set_entry(marvin_settings_t *s, const char *section, const char *key, const char *value)
{
    if (!value || has_line_break(value) || !marvin_settings_key_valid(section, key))
        return -1;
    marvin_settings_entry_t *e = find_entry(s, section, key);
    if (e) {
        char *nv = marvin_strdup(value);
        if (!nv)
            return -1;
        free(e->value);
        e->value = nv;
        return 0;
    }
    if (s->count == s->capacity) {
        size_t new_cap = s->capacity ? s->capacity * 2 : 16;
        marvin_settings_entry_t *ne = realloc(s->entries, new_cap * sizeof(*ne));
        if (!ne)
            return -1;
        s->entries = ne;
        s->capacity = new_cap;
    }
    char *sec = marvin_strdup(section), *k = marvin_strdup(key), *v = marvin_strdup(value);
    if (!sec || !k || !v) {
        free(sec);
        free(k);
        free(v);
        return -1;
    }
    s->entries[s->count].section = sec;
    s->entries[s->count].key = k;
    s->entries[s->count].value = v;
    s->count++;
    return 0;
}

/* Trims leading/trailing ASCII whitespace in place, returns the trimmed
 * start (the buffer itself is mutated: a NUL is written after the last
 * non-space character). */
static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[len - 1] = '\0';
        len--;
    }
    return s;
}

/* Reads one line of any length into *buf (grown as needed). Returns its length, or -1 at EOF.
 * A line past MAX_LINE is consumed and dropped whole (*dropped = 1) so that its tail is never
 * parsed as an entry of its own. */
#define MAX_LINE (1u << 20)

static long read_line(FILE *f, char **buf, size_t *cap, int *dropped)
{
    size_t n = 0;
    int c;
    *dropped = 0;
    while ((c = getc(f)) != EOF && c != '\n') {
        if (n + 1 >= MAX_LINE) {
            *dropped = 1;
            continue;
        }
        if (n + 2 > *cap) {
            size_t nc = *cap ? *cap * 2 : 256;
            char *nb = realloc(*buf, nc);
            if (!nb) {
                *dropped = 1;
                continue;
            }
            *buf = nb;
            *cap = nc;
        }
        (*buf)[n++] = (char)c;
    }
    if (c == EOF && n == 0 && !*dropped)
        return -1;
    if (*buf)
        (*buf)[n] = '\0';
    return (long)n;
}

/* True if p is blank or starts a ; / # comment: what may follow a [Section] header. */
static int rest_is_comment(const char *p)
{
    while (*p && isspace((unsigned char)*p))
        p++;
    return *p == '\0' || *p == ';' || *p == '#';
}

/* Returns the ']' that closes a header line, or NULL if the line is not a header. */
static char *header_end(char *l)
{
    if (l[0] != '[')
        return NULL;
    char *r = strchr(l, ']');
    if (r && rest_is_comment(r + 1))
        return r;
    /* a section name may itself contain ']': fall back to the last character */
    size_t len = strlen(l);
    return l[len - 1] == ']' ? l + len - 1 : NULL;
}

static int load_unlocked(marvin_settings_t *s, const char *path)
{
    free_entries(s);

    FILE *f = marvin_fs_fopen(path, "rb");
    if (!f) {
        /* Only a missing file means "empty settings". Any other failure (EACCES, a Windows
         * sharing violation) must not look like an empty file: the caller would save it back
         * and wipe the real one. */
        return errno == ENOENT ? 0 : -1;
    }

    /* a UTF-8 BOM (Notepad) would otherwise become part of the first section name */
    unsigned char bom[3];
    size_t nb = fread(bom, 1, 3, f);
    if (!(nb == 3 && bom[0] == 0xEF && bom[1] == 0xBB && bom[2] == 0xBF))
        rewind(f);

    char section[256] = "";
    char *line = NULL;
    size_t cap = 0;
    int dropped;
    long len;
    while ((len = read_line(f, &line, &cap, &dropped)) >= 0) {
        if (dropped || !line)
            continue;
        char *l = trim(line);
        if (*l == '\0' || *l == ';' || *l == '#')
            continue;
        char *he = header_end(l);
        if (he) {
            *he = '\0';
            snprintf(section, sizeof(section), "%s", l + 1);
            continue;
        }
        char *eq = strchr(l, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = trim(l);
        char *value = trim(eq + 1);
        (void)set_entry(s, section, key, value);   /* a line it cannot hold is skipped */
    }
    free(line);
    int err = ferror(f);
    fclose(f);
    if (err) {
        free_entries(s);
        return -1;
    }
    return 0;
}

int marvin_settings_load(marvin_settings_t *s, const char *path)
{
    pthread_mutex_lock(&g_file_lock);
    int rc = load_unlocked(s, path);
    pthread_mutex_unlock(&g_file_lock);
    return rc;
}

/* Flushes the file's data to disk before it replaces the real one: without it a power loss
 * after the rename can leave a zero-length settings file. */
static int sync_file(FILE *f)
{
    if (fflush(f) != 0)
        return -1;
#ifdef _WIN32
    return _commit(_fileno(f)) == 0 ? 0 : -1;
#else
    return fsync(fileno(f)) == 0 ? 0 : -1;
#endif
}

/* Makes the rename itself durable. Best effort: the data is already safe in either file. */
static void sync_parent_dir(const char *path)
{
#ifndef _WIN32
    char dir[4096];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash == dir)
        dir[1] = '\0';
    else if (slash)
        *slash = '\0';
    else
        snprintf(dir, sizeof(dir), ".");
    int fd = open(dir, O_RDONLY);
    if (fd >= 0) {
        (void)fsync(fd);
        close(fd);
    }
#else
    (void)path;
#endif
}

static unsigned next_tmp_serial(void)
{
    static unsigned serial;
#ifdef _WIN32
    return (unsigned)InterlockedIncrement((volatile LONG *)&serial);
#else
    return __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
#endif
}

static int save_unlocked(const marvin_settings_t *s, const char *path)
{
    /* A name of its own per process and call: the CLI and a GUI (or two threads) saving at the
     * same time must not write into one temp file. */
    char tmp_path[4096];
#ifdef _WIN32
    unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%lu.%u", path, pid, next_tmp_serial());
    if (n < 0 || (size_t)n >= sizeof(tmp_path))
        return -1;

    FILE *f = marvin_fs_fopen(tmp_path, "wb");
    if (!f)
        return -1;

    /* Sections in first-seen order, keys in insertion order within each. */
    int ok = 1;

    for (size_t i = 0; i < s->count && ok; i++) {
        const char *section = s->entries[i].section;
        int already = 0;
        for (size_t j = 0; j < i; j++) {
            if (strcmp(s->entries[j].section, section) == 0) {
                already = 1;
                break;
            }
        }
        if (already)
            continue;

        if (fprintf(f, "[%s]\n", section) < 0)
            ok = 0;
        for (size_t j = 0; j < s->count && ok; j++) {
            if (strcmp(s->entries[j].section, section) != 0)
                continue;
            if (fprintf(f, "%s=%s\n", s->entries[j].key, s->entries[j].value) < 0)
                ok = 0;
        }
    }

    if (ok && sync_file(f) != 0)
        ok = 0;
    if (fclose(f) != 0)
        ok = 0;
    if (!ok) {
        marvin_fs_remove(tmp_path);
        return -1;
    }
    if (marvin_fs_rename(tmp_path, path) != 0) {
        marvin_fs_remove(tmp_path);
        return -1;
    }
    sync_parent_dir(path);
    return 0;
}

int marvin_settings_save(const marvin_settings_t *s, const char *path)
{
    pthread_mutex_lock(&g_file_lock);
    int rc = save_unlocked(s, path);
    pthread_mutex_unlock(&g_file_lock);
    return rc;
}

const char *marvin_settings_get_string(const marvin_settings_t *s, const char *section, const char *key,
                                     const char *default_value)
{
    marvin_settings_entry_t *e = find_entry(s, section, key);
    return e ? e->value : default_value;
}

int marvin_settings_get_int(const marvin_settings_t *s, const char *section, const char *key,
                          int default_value)
{
    marvin_settings_entry_t *e = find_entry(s, section, key);
    if (!e)
        return default_value;
    char *end;
    errno = 0;
    long v = strtol(e->value, &end, 10);
    /* "12abc" and a number that does not fit an int are not a setting: use the default */
    if (end == e->value || *end != '\0' || errno == ERANGE || v < INT_MIN || v > INT_MAX)
        return default_value;
    return (int)v;
}

double marvin_settings_get_double(const marvin_settings_t *s, const char *section, const char *key,
                                double default_value)
{
    marvin_settings_entry_t *e = find_entry(s, section, key);
    if (!e)
        return default_value;
    char *end;
    errno = 0;
    double v = strtod(e->value, &end);
    if (end == e->value || *end != '\0' || errno == ERANGE || !isfinite(v))
        return default_value;
    return v;
}

int marvin_settings_get_bool(const marvin_settings_t *s, const char *section, const char *key,
                           int default_value)
{
    marvin_settings_entry_t *e = find_entry(s, section, key);
    if (!e)
        return default_value;
    if (strcmp(e->value, "1") == 0 || ieq(e->value, "true") || ieq(e->value, "yes") ||
        ieq(e->value, "on"))
        return 1;
    if (strcmp(e->value, "0") == 0 || ieq(e->value, "false") || ieq(e->value, "no") ||
        ieq(e->value, "off"))
        return 0;
    return default_value;
}

int marvin_settings_set_string(marvin_settings_t *s, const char *section, const char *key,
                             const char *value)
{
    return set_entry(s, section, key, value);
}

int marvin_settings_set_int(marvin_settings_t *s, const char *section, const char *key, int value)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    return set_entry(s, section, key, buf);
}

int marvin_settings_set_double(marvin_settings_t *s, const char *section, const char *key, double value)
{
    if (!isfinite(value))
        return -1;   /* "nan" / "inf" would not be read back */
    char buf[64];
    snprintf(buf, sizeof(buf), "%.17g", value);
    return set_entry(s, section, key, buf);
}

int marvin_settings_set_bool(marvin_settings_t *s, const char *section, const char *key, int value)
{
    return set_entry(s, section, key, value ? "true" : "false");
}

/* "section.key" -> section and key. No dot: section "General". */
static int split_key(const char *full, char *section, size_t cap, const char **key)
{
    const char *dot = strchr(full, '.');
    if (!dot) {
        snprintf(section, cap, "General");
        *key = full;
        return 0;
    }
    size_t n = (size_t)(dot - full);
    if (n >= cap)
        return -1;
    memcpy(section, full, n);
    section[n] = '\0';
    *key = dot + 1;
    return 0;
}

int marvin_settings_update(const char *path, const marvin_settings_kv_t *kv, size_t n)
{
    if (!path || (n && !kv))
        return MARVIN_SETTINGS_BAD_KEY;
    pthread_mutex_lock(&g_file_lock);
    marvin_settings_t st;
    marvin_settings_init(&st);
    int rc = load_unlocked(&st, path);
    if (rc != 0) {   /* saving now would wipe the real file */
        rc = MARVIN_SETTINGS_IO;
    } else {
        for (size_t i = 0; i < n && rc == 0; i++) {
            char section[MARVIN_SETTINGS_SECTION_MAX];
            const char *k;
            if (!kv[i].key || !kv[i].value || split_key(kv[i].key, section, sizeof(section), &k) != 0 ||
                set_entry(&st, section, k, kv[i].value) != 0)
                rc = MARVIN_SETTINGS_BAD_KEY;
        }
        if (rc == 0 && save_unlocked(&st, path) != 0)
            rc = MARVIN_SETTINGS_IO;
    }
    marvin_settings_free(&st);
    pthread_mutex_unlock(&g_file_lock);
    return rc;
}

static void remove_section(marvin_settings_t *s, const char *section)
{
    size_t k = 0;
    for (size_t i = 0; i < s->count; i++) {
        if (strcmp(s->entries[i].section, section) != 0) {
            s->entries[k++] = s->entries[i];
            continue;
        }
        free(s->entries[i].section);
        free(s->entries[i].key);
        free(s->entries[i].value);
    }
    s->count = k;
}

int marvin_settings_replace_section(const char *path, const char *section, const marvin_settings_kv_t *kv, size_t n,
                                    const char *age_key, size_t keep)
{
    if (!path || !section || strlen(section) >= MARVIN_SETTINGS_SECTION_MAX || (n && !kv))
        return MARVIN_SETTINGS_BAD_KEY;
    pthread_mutex_lock(&g_file_lock);
    marvin_settings_t st;
    marvin_settings_init(&st);
    int rc = load_unlocked(&st, path);
    if (rc != 0) {   /* saving now would wipe the real file */
        rc = MARVIN_SETTINGS_IO;
    } else {
        remove_section(&st, section);
        for (;;) {
            const marvin_settings_entry_t *oldest = NULL;
            size_t have = 1;
            for (size_t i = 0; keep && age_key && i < st.count; i++) {
                const marvin_settings_entry_t *e = &st.entries[i];
                if (strcmp(e->key, age_key) != 0)
                    continue;
                have++;
                if (!oldest || strcmp(e->value, oldest->value) < 0)
                    oldest = e;
            }
            if (!oldest || have <= keep)
                break;
            char name[256];     /* (the entry goes with its section) */
            snprintf(name, sizeof(name), "%s", oldest->section);
            remove_section(&st, name);
        }
        for (size_t i = 0; i < n && rc == 0; i++)
            if (set_entry(&st, section, kv[i].key, kv[i].value) != 0)
                rc = MARVIN_SETTINGS_BAD_KEY;
        if (rc == 0 && save_unlocked(&st, path) != 0)
            rc = MARVIN_SETTINGS_IO;
    }
    marvin_settings_free(&st);
    pthread_mutex_unlock(&g_file_lock);
    return rc;
}

int marvin_settings_migrate_section(const char *path, const char *from, const char *to)
{
    if (!path || !from || !to || strcmp(from, to) == 0)
        return MARVIN_SETTINGS_BAD_KEY;
    pthread_mutex_lock(&g_file_lock);
    marvin_settings_t st;
    marvin_settings_init(&st);
    int rc = load_unlocked(&st, path);
    if (rc != 0) {
        rc = MARVIN_SETTINGS_IO;
    } else {
        int have_from = 0, have_to = 0;
        for (size_t i = 0; i < st.count; i++) {
            have_from |= strcmp(st.entries[i].section, from) == 0;
            have_to |= strcmp(st.entries[i].section, to) == 0;
        }
        if (have_from && !have_to) {
            /* rename in place: the entries keep their order, the file is written once */
            for (size_t i = 0; i < st.count && rc == 0; i++) {
                if (strcmp(st.entries[i].section, from) != 0)
                    continue;
                char *ns = marvin_strdup(to);
                if (!ns) {
                    rc = MARVIN_SETTINGS_IO;
                    break;
                }
                free(st.entries[i].section);
                st.entries[i].section = ns;
            }
            if (rc == 0 && save_unlocked(&st, path) != 0)
                rc = MARVIN_SETTINGS_IO;
        }
    }
    marvin_settings_free(&st);
    pthread_mutex_unlock(&g_file_lock);
    return rc;
}

int marvin_settings_read(const char *path, const char *key, char *out, size_t cap)
{
    if (!path || !key || !out || cap == 0)
        return MARVIN_SETTINGS_BAD_KEY;
    char section[MARVIN_SETTINGS_SECTION_MAX];
    const char *k;
    if (split_key(key, section, sizeof(section), &k) != 0)
        return MARVIN_SETTINGS_BAD_KEY;
    marvin_settings_t st;
    marvin_settings_init(&st);
    pthread_mutex_lock(&g_file_lock);
    int lrc = load_unlocked(&st, path);   /* a missing file is empty settings, not an error */
    pthread_mutex_unlock(&g_file_lock);
    if (lrc != 0) {
        marvin_settings_free(&st);
        out[0] = '\0';
        return MARVIN_SETTINGS_IO;
    }
    const char *v = marvin_settings_get_string(&st, section, k, "");
    size_t len = strlen(v);
    int rc = 0;
    if (len >= cap) {
        /* cut on a character boundary, so the caller never gets half a UTF-8 sequence */
        len = cap - 1;
        while (len > 0 && ((unsigned char)v[len] & 0xC0) == 0x80)
            len--;
        rc = MARVIN_SETTINGS_TRUNCATED;
    }
    memcpy(out, v, len);
    out[len] = '\0';
    marvin_settings_free(&st);
    return rc;
}

int marvin_settings_device_key(const char *serial, const char *id, const char *key, char *out,
                               size_t out_size)
{
    const char *src = (serial && *serial) ? serial : id;
    if (!src || !*src || !out || out_size < 8)
        return -1;
    int upper = (serial && *serial) ? 1 : 0;
    size_t n = (size_t)snprintf(out, out_size, "dev_");
    for (; *src; src++) {
        unsigned char ch = (unsigned char)*src;
        char o = (isalnum(ch) || ch == '-' || ch == '_') ? (char)(upper ? toupper(ch) : ch) : '_';
        if (n + 2 >= out_size)
            return -1;
        out[n++] = o;
    }
    out[n++] = '.';
    out[n] = '\0';
    if (key && *key) {
        if (n + strlen(key) + 1 > out_size)
            return -1;
        memcpy(out + n, key, strlen(key) + 1);
    }
    return 0;
}

static int ensure_dir(const char *path)
{
    if (marvin_fs_mkdir(path, 0700) == 0)
        return 0;
    return (errno == EEXIST) ? 0 : -1;
}

/* Creates every missing component of path (on Windows with either separator: a directory
 * from marvin_set_app_dirs() may be several levels below one that exists). */
static int ensure_dir_recursive(const char *path)
{
    char buf[2048];
    snprintf(buf, sizeof(buf), "%s", path);
    for (char *p = buf + 1; *p; p++) {
#ifdef _WIN32
        if (*p == '/' || *p == '\\') {
#else
        if (*p == '/') {
#endif
            char sep = *p;
            *p = '\0';
            ensure_dir(buf);
            *p = sep;
        }
    }
    return ensure_dir(buf);
}

/* marvin_settings_set_dir(): "" = the platform default. */
static char g_settings_dir[1024];

int marvin_settings_set_dir(const char *dir)
{
    if (!dir || !dir[0]) {
        g_settings_dir[0] = '\0';
        return 0;
    }
    if (strlen(dir) >= sizeof(g_settings_dir))
        return -1;
    snprintf(g_settings_dir, sizeof(g_settings_dir), "%s", dir);
    return 0;
}

int marvin_settings_default_path(char *out, size_t out_size)
{
    if (g_settings_dir[0]) {
        ensure_dir_recursive(g_settings_dir);
#ifdef _WIN32
        int n = snprintf(out, out_size, "%s\\settings.ini", g_settings_dir);
#else
        int n = snprintf(out, out_size, "%s/settings.ini", g_settings_dir);
#endif
        return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
    }
#ifdef _WIN32
    /* _wgetenv: getenv() would give the ANSI code page's spelling of a non-ASCII user name */
    const wchar_t *wappdata = _wgetenv(L"APPDATA");
    char appdata[2048];
    char buf[2048];
    if (wappdata && WideCharToMultiByte(CP_UTF8, 0, wappdata, -1, appdata, sizeof(appdata), NULL, NULL) > 0) {
        int bn = snprintf(buf, sizeof(buf), "%s\\PinnacleOSS", appdata);
        if (bn < 0 || (size_t)bn >= sizeof(buf))
            return -1;
    } else {
        PWSTR wpath = NULL;
        if (SHGetKnownFolderPath(&FOLDERID_RoamingAppData, 0, NULL, &wpath) != S_OK)
            return -1;
        char narrow[2048];
        int n = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, narrow, sizeof(narrow), NULL, NULL);
        CoTaskMemFree(wpath);
        if (n <= 0)
            return -1;
        int bn = snprintf(buf, sizeof(buf), "%s\\PinnacleOSS", narrow);
        if (bn < 0 || (size_t)bn >= sizeof(buf))
            return -1;
    }
    ensure_dir(buf);
    int n = snprintf(out, out_size, "%s\\settings.ini", buf);
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    if (!home)
        return -1;
    char buf[2048];
    snprintf(buf, sizeof(buf), "%s/Library/Application Support/PinnacleOSS", home);
    ensure_dir_recursive(buf);
    int n = snprintf(out, out_size, "%s/settings.ini", buf);
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
#else
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char buf[2048];
    if (xdg && *xdg) {
        snprintf(buf, sizeof(buf), "%s/pinnacle-oss", xdg);
    } else {
        const char *home = getenv("HOME");
        if (!home)
            return -1;
        snprintf(buf, sizeof(buf), "%s/.config/pinnacle-oss", home);
    }
    ensure_dir_recursive(buf);
    int n = snprintf(out, out_size, "%s/settings.ini", buf);
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
#endif
}

int marvin_settings_file_path(const char *name, char *out, size_t out_size)
{
    char path[4096];
    if (!name || !out || marvin_settings_default_path(path, sizeof(path)) != 0)
        return -1;
    path[strlen(path) - strlen("settings.ini")] = 0;
    int n = snprintf(out, out_size, "%s%s", path, name);
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
}

int marvin_settings_opened_path(const char *path, char *out, size_t out_size)
{
    int n = snprintf(out, out_size, "%s", path);
#ifdef _WIN32
    wchar_t *w = marvin_fs_wpath(path), fin[2048];
    HANDLE h = w ? CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE;
    free(w);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD len = GetFinalPathNameByHandleW(h, fin, sizeof(fin) / sizeof(fin[0]), FILE_NAME_NORMALIZED);
        CloseHandle(h);
        char real[4096];
        if (len > 0 && len < sizeof(fin) / sizeof(fin[0]) &&
            WideCharToMultiByte(CP_UTF8, 0, fin, -1, real, sizeof(real), NULL, NULL) > 0) {
            if (strncmp(real, "\\\\?\\UNC\\", 8) == 0)
                n = snprintf(out, out_size, "\\\\%s", real + 8);
            else
                n = snprintf(out, out_size, "%s", strncmp(real, "\\\\?\\", 4) == 0 ? real + 4 : real);
        }
    }
#endif
    return (n < 0 || (size_t)n >= out_size) ? -1 : 0;
}

/* The package name in "...\AppData\Local\Packages\<name>\LocalCache\...", its length in *len; NULL if p is no such path. */
static const char *package_in_path(const char *p, size_t *len)
{
    static const char dir[] = "\\AppData\\Local\\Packages\\", cache[] = "\\LocalCache\\";
    for (; *p; p++) {
        if (strncasecmp(p, dir, sizeof(dir) - 1) != 0)
            continue;
        const char *name = p + sizeof(dir) - 1;
        *len = strcspn(name, "\\");
        if (*len && strncasecmp(name + *len, cache, sizeof(cache) - 1) == 0)
            return name;
    }
    return NULL;
}

int marvin_settings_private_copy(const char *path, const char *opened, char *package, size_t cap)
{
    size_t len;
    const char *name = package_in_path(opened, &len);
    if (cap)
        package[0] = 0;
    if (!name || package_in_path(path, &(size_t){ 0 }))
        return 0;
    snprintf(package, cap, "%.*s", (int)len, name);
    return 1;
}

int marvin_settings_loop_through(const marvin_settings_t *s)
{
    return s ? marvin_settings_get_bool(s, "Analog", MARVIN_SETTINGS_LOOP_THROUGH, 1) != 0 : 1;
}

unsigned marvin_settings_deluxe_i2c_khz(const marvin_settings_t *s)
{
    if (!s)
        return 0;
    int v = marvin_settings_get_int(s, "USB", MARVIN_SETTINGS_DELUXE_I2C_KHZ, 0);
    return v == 100 || v == 400 ? (unsigned)v : 0;
}
