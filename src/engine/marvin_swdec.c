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

#include "marvin_swdec.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "marvin_log.h"

#if defined(_WIN32)
#define LIB_PREFIX ""
#define LIB_SUFFIX ".dll"
#define DIR_SEP "\\"
#elif defined(__APPLE__)
#define LIB_PREFIX "lib"
#define LIB_SUFFIX ".dylib"
#define DIR_SEP "/"
#else
#define LIB_PREFIX "lib"
#define LIB_SUFFIX ".so"
#define DIR_SEP "/"
#endif

int marvin_swdec_cpu_levels(const char **out, int cap)
{
    int n = 0;
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__GNUC__) || defined(__clang__)
    __builtin_cpu_init();
    int v3 = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") &&
             __builtin_cpu_supports("bmi2") && __builtin_cpu_supports("f16c") &&
             __builtin_cpu_supports("movbe");
    int v2 = __builtin_cpu_supports("sse4.2") && __builtin_cpu_supports("popcnt") &&
             __builtin_cpu_supports("ssse3");
#else
    int v3 = 0, v2 = 1;
#endif
    if (v3 && n < cap) out[n++] = "x86-64-v3";
    if (v2 && n < cap) out[n++] = "x86-64-v2";
#else
    if (n < cap) out[n++] = "";
#endif
    return n;
}

void marvin_swdec_file_name(const char *level, char *out, size_t cap)
{
    if (level && level[0])
        snprintf(out, cap, LIB_PREFIX "marvindecode-%s" LIB_SUFFIX, level);
    else
        snprintf(out, cap, LIB_PREFIX "marvindecode" LIB_SUFFIX);
}

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static marvin_swdec_t g_lib;
static int g_loaded;
static char g_why[512];

static void *open_lib(const char *path)
{
#if defined(_WIN32)
    wchar_t w[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1024))
        return NULL;
    return (void *)LoadLibraryExW(w, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#else
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
}

static void *sym(void *lib, const char *name)
{
#if defined(_WIN32)
    return (void *)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

static void close_lib(void *lib)
{
#if defined(_WIN32)
    FreeLibrary((HMODULE)lib);
#else
    dlclose(lib);
#endif
}

static int swdec_bind(void *lib, marvin_swdec_t *t)
{
#define B(field, name) if (!(*(void **)&t->field = sym(lib, name))) return -1
    B(abi_version, "mcd_abi_version");
    B(cpu_level, "mcd_cpu_level");
    B(config_defaults, "mcd_config_defaults");
    B(create, "mcd_create");
    B(destroy, "mcd_destroy");
    B(set_config, "mcd_set_config");
    B(push, "mcd_push");
    B(pull_frame, "mcd_pull_frame");
    B(get_status, "mcd_get_status");
    B(gain_changed, "mcd_gain_changed");
    B(benchmark, "mcd_benchmark");
    B(wait, "mcd_wait");
#undef B
    return 0;
}

/* 1 loaded into g_lib, 0 not there, -1 there but unusable (why says so) */
static int try_path(const char *path)
{
    void *lib = open_lib(path);
    if (!lib)
        return 0;
    marvin_swdec_t t;
    memset(&t, 0, sizeof(t));
    if (swdec_bind(lib, &t) != 0) {
        snprintf(g_why, sizeof(g_why), "%s is not a decoder library of this version", path);
        close_lib(lib);
        return -1;
    }
    if (t.abi_version() != MCD_ABI_VERSION) {
        snprintf(g_why, sizeof(g_why), "%s has interface version %u, this program needs %u", path,
                 (unsigned)t.abi_version(), (unsigned)MCD_ABI_VERSION);
        close_lib(lib);
        return -1;
    }
    snprintf(t.path, sizeof(t.path), "%s", path);
    g_lib = t;
    marvin_logf(MARVIN_LOG_INFO, "software decoder: %s (%s)\n", path, t.cpu_level());
    return 1;
}

const marvin_swdec_t *marvin_swdec_load(const char *dir, char *why, size_t why_cap)
{
    pthread_mutex_lock(&g_mtx);
    if (!g_loaded) {
        g_why[0] = 0;
        const char *env = getenv("MARVIN_DECODER_LIB");
        if (env && env[0]) {
            if (try_path(env) == 1)
                g_loaded = 1;
            else if (!g_why[0])
                snprintf(g_why, sizeof(g_why), "cannot load %s (MARVIN_DECODER_LIB)", env);
        } else {
            const char *levels[4];
            int n = marvin_swdec_cpu_levels(levels, 4);
            for (int pass = 0; pass < 2 && !g_loaded; pass++) {
                for (int i = 0; i < n && !g_loaded; i++) {
                    char name[128], path[1024];
                    marvin_swdec_file_name(levels[i], name, sizeof(name));
                    if (pass == 0 && dir && dir[0])
                        snprintf(path, sizeof(path), "%s" DIR_SEP "%s", dir, name);
                    else if (pass == 1)
                        snprintf(path, sizeof(path), "%s", name);
                    else
                        continue;
                    if (try_path(path) == 1)
                        g_loaded = 1;
                }
            }
            if (!g_loaded && !g_why[0]) {
                char name[128];
                marvin_swdec_file_name(n > 0 ? levels[n - 1] : "", name, sizeof(name));
                if (n == 0)
                    snprintf(g_why, sizeof(g_why), "this CPU is too old for the software decoder (it needs x86-64-v2)");
                else
                    snprintf(g_why, sizeof(g_why), "the software decoder (%s) is not installed", name);
            }
        }
    }
    const marvin_swdec_t *r = g_loaded ? &g_lib : NULL;
    if (!r && why && why_cap)
        snprintf(why, why_cap, "%s", g_why);
    pthread_mutex_unlock(&g_mtx);
    return r;
}
