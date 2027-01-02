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
 * A tiny INI-format settings store: [section] headers, key=value lines,
 * ';' or '#' comments (only recognised at the start of a line, after
 * optional whitespace). Round-tripping comments/formatting is not
 * attempted -- a save rewrites the file from the in-memory key/value
 * pairs, sections in first-seen order.
 *
 * Keys and values cannot hold line breaks; see the setters.
 *
 * Saving is atomic: write to a temp file next to it ("<path>.tmp.<pid>.<n>"), fsync it,
 * then rename it over the real file, so a crash or power loss mid-save never leaves a
 * half-written settings file. On Windows the rename is MoveFileExW with
 * MOVEFILE_REPLACE_EXISTING (POSIX rename() already replaces atomically).
 * Paths are accepted as UTF-8 everywhere, including on Windows, where they
 * are converted to UTF-16 (MultiByteToWideChar) before any Win32 file
 * call, so a config directory under a non-ASCII user name works.
 */

#ifndef MARVIN_SETTINGS_H
#define MARVIN_SETTINGS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char *section;
    char *key;
    char *value;
} marvin_settings_entry_t;

typedef struct {
    marvin_settings_entry_t *entries;
    size_t count;
    size_t capacity;
} marvin_settings_t;

void marvin_settings_init(marvin_settings_t *s);
void marvin_settings_free(marvin_settings_t *s);

/* Loads path (UTF-8) into s (which must already be initialised; existing
 * entries are cleared first). A missing file (ENOENT) is not an error: s ends up
 * empty and this returns 0, so first-run works with no special case.
 * Returns -1 if the file exists but can't be opened or read (permissions, a sharing
 * violation, an I/O error). A caller that goes on to save must skip the save then,
 * or it overwrites the real file with a near-empty one.
 * A UTF-8 BOM is skipped; "[Section] ; comment" is a header; a line over 1 MiB is
 * ignored as a whole. */
int marvin_settings_load(marvin_settings_t *s, const char *path);

/* Atomically writes s to path (UTF-8). Returns 0 on success, -1 on
 * failure (path's directory doesn't exist, no permission, etc). */
int marvin_settings_save(const marvin_settings_t *s, const char *path);

const char *marvin_settings_get_string(const marvin_settings_t *s, const char *section, const char *key,
                                     const char *default_value);
int marvin_settings_get_int(const marvin_settings_t *s, const char *section, const char *key,
                          int default_value);
double marvin_settings_get_double(const marvin_settings_t *s, const char *section, const char *key,
                                double default_value);
/* Accepts (case-insensitively) 1/0, true/false, yes/no, on/off. Anything
 * else falls back to default_value. */
int marvin_settings_get_bool(const marvin_settings_t *s, const char *section, const char *key,
                           int default_value);

/* The setters return 0, or -1 (and change nothing) if the file format cannot hold the entry:
 * a line break in a value, key or section, an empty key or one starting with ';' '#' or '['
 * or containing '=', edge whitespace in a key, a nan / inf
 * double, or no memory. */
int marvin_settings_set_string(marvin_settings_t *s, const char *section, const char *key,
                             const char *value);
int marvin_settings_set_int(marvin_settings_t *s, const char *section, const char *key, int value);
int marvin_settings_set_double(marvin_settings_t *s, const char *section, const char *key, double value);
int marvin_settings_set_bool(marvin_settings_t *s, const char *section, const char *key, int value);

/* [USB] deluxe_i2c_khz: the MovieBox Deluxe's I2C bus speed override, the fallback if a box
 * misbehaves at the default 400 kHz (marvin_hw_bringup_t.deluxe_i2c_khz; docs/reference/fx2-firmware.md#i2c-speed).
 * 100 or 400 when set to one of them; 0 (the policy) when absent or anything else.
 * s may be NULL (0). */
#define MARVIN_SETTINGS_DELUXE_I2C_KHZ "deluxe_i2c_khz"
unsigned marvin_settings_deluxe_i2c_khz(const marvin_settings_t *s);

/* [Analog] loop_through: during an analog capture with the hardware decoder, the input also goes to the
 * unit's composite and S-video outputs (units with a video encoder: 700, 710, MovieBox Deluxe;
 * marvin_asrc_open_t.loop_through). 1 (on) when absent; 0 = the outputs stay dark. s may be NULL (1). */
#define MARVIN_SETTINGS_LOOP_THROUGH "loop_through"
int marvin_settings_loop_through(const marvin_settings_t *s);

/* 1 if section / key can be stored (the rules above). */
int marvin_settings_key_valid(const char *section, const char *key);

/* ---- whole-file operations, serialised by a process-wide lock ----------------------------
 * marvin_settings_load() and marvin_settings_save() lock too, but a load-modify-save done with them
 * can still interleave with another one and lose its key: use marvin_settings_update(). */

#define MARVIN_SETTINGS_SECTION_MAX 64  /* a section name must be shorter than this */

enum {
    MARVIN_SETTINGS_TRUNCATED = 1, /* marvin_settings_read(): the value was cut to fit */
    MARVIN_SETTINGS_IO = -1,       /* the file could not be read or written */
    MARVIN_SETTINGS_BAD_KEY = -2   /* the key / value cannot be stored (or the section is too long) */
};

typedef struct {
    const char *key;     /* "section.key", or just "key" for section "General" */
    const char *value;
} marvin_settings_kv_t;

/* Sets all n entries in one load and one atomic save, under the lock. Nothing is written if the
 * load fails or any entry is invalid. Returns 0, MARVIN_SETTINGS_IO or MARVIN_SETTINGS_BAD_KEY. */
int marvin_settings_update(const char *path, const marvin_settings_kv_t *kv, size_t n);

/* Makes kv[] (keys without a section) all that `section` holds. Of the sections with a key age_key, whose values sort by age as
 * text ("2026-12-30 18:46:47"), only the `keep` latest stay (this one always; 0: all). One load, one atomic save; the
 * same results as marvin_settings_update(). */
int marvin_settings_replace_section(const char *path, const char *section, const marvin_settings_kv_t *kv, size_t n,
                                    const char *age_key, size_t keep);

/* Renames section `from` to `to` in the file if `from` has entries and `to` has none (one load,
 * one atomic save). Returns 0 (also when there was nothing to do), MARVIN_SETTINGS_IO or
 * MARVIN_SETTINGS_BAD_KEY. */
int marvin_settings_migrate_section(const char *path, const char *from, const char *to);

/* Reads "section.key" from path into out (UTF-8, "" if not set; a missing file is not an
 * error). Returns 0, MARVIN_SETTINGS_TRUNCATED (out holds the value cut at a character boundary),
 * MARVIN_SETTINGS_IO (the file exists but cannot be read; out is "") or MARVIN_SETTINGS_BAD_KEY. */
int marvin_settings_read(const char *path, const char *key, char *out, size_t cap);

/* Builds the per-device settings key "dev_<ID>.<key>" (section "dev_<ID>"), so
 * every unit keeps its own independent settings in the shared INI. <ID> is the
 * unit's 1394 GUID (serial, 16 hex chars, upper-cased) when known, else the
 * device id (USB port path) with every character other than [A-Za-z0-9_-]
 * replaced by '_' (a '.' would split the section). key NULL or "" yields just
 * the prefix "dev_<ID>." to concatenate keys onto. Returns 0, or -1 if neither
 * serial nor id is usable or out_size is too small. */
int marvin_settings_device_key(const char *serial, const char *id, const char *key, char *out,
                               size_t out_size);

/* Fills out (UTF-8, out_size bytes) with this platform's default settings
 * file path and makes sure its containing directory exists (best-effort;
 * marvin_settings_save will still fail cleanly if that didn't work):
 *   Windows: %APPDATA%\PinnacleOSS\settings.ini
 *   Linux:   $XDG_CONFIG_HOME/pinnacle-oss/settings.ini, or
 *            ~/.config/pinnacle-oss/settings.ini if that's unset
 *   macOS:   ~/Library/Application Support/PinnacleOSS/settings.ini
 * or <dir>/settings.ini after marvin_settings_set_dir(dir).
 * Returns 0 on success, -1 if out_size was too small or no usable home/
 * config directory could be found in the environment. */
int marvin_settings_default_path(char *out, size_t out_size);
/* The same for another file of that directory ("cameras.ini"). */
int marvin_settings_file_path(const char *name, char *out, size_t out_size);

/* The file that opening path really opens, for messages. Windows gives a program started from a
 * packaged (MSIX) app that app's private copy of a file in AppData, under the same path; this is where
 * that copy is. path itself when it cannot be opened, and on other systems. 0, or -1 if it does not fit. */
int marvin_settings_opened_path(const char *path, char *out, size_t out_size);

/* 1 if opened (marvin_settings_opened_path(path)) is a packaged app's private copy of path, with the
 * package's name ("Claude_pzs8sxrjxfjjc") in package; else 0 and "". */
int marvin_settings_private_copy(const char *path, const char *opened, char *package, size_t cap);

/* Puts settings.ini straight into dir (created if missing) instead of the
 * platform directory above; NULL or "" goes back to that. For an app whose
 * process has no usable $HOME / $XDG_CONFIG_HOME (Android: the app's files
 * directory). Process-wide, meant to be called once at startup. -1 if dir is
 * too long. */
int marvin_settings_set_dir(const char *dir);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SETTINGS_H */
