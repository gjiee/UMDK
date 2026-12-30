/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) Huawei Technologies Co., Ltd. 2024-2026. All rights reserved.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "perftest_gdrcopy_loader.h"

#include <dlfcn.h>
#include "perftest_metax_loader.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GDR_LOG(fmt, ...) \
    (void)fprintf(stderr, "[gdrcopy] %s: " fmt "\n", __func__, ##__VA_ARGS__)

/* Minimal ABI mirror of gdrapi.h (v2.x). */
typedef struct gdr *gdr_t;

typedef struct gdr_mh_s {
    unsigned long h;
} gdr_mh_t;

typedef struct gdr_info_v2 {
    uint64_t va;
    uint64_t mapped_size;
    uint32_t page_size;
    uint64_t tm_cycles;
    uint32_t cycles_per_ms;
    unsigned mapped : 1;
    unsigned wc_mapping : 1;
    int mapping_type; /* gdr_mapping_type_t */
} gdr_info_t;

typedef gdr_t (*pfn_gdr_open)(void);
typedef int (*pfn_gdr_close)(gdr_t g);
typedef int (*pfn_gdr_pin_buffer)(gdr_t g, unsigned long addr, size_t size,
                                  uint64_t p2p_token, uint32_t va_space,
                                  gdr_mh_t *handle);
typedef int (*pfn_gdr_unpin_buffer)(gdr_t g, gdr_mh_t handle);
typedef int (*pfn_gdr_get_info)(gdr_t g, gdr_mh_t handle, gdr_info_t *info);
typedef int (*pfn_gdr_map)(gdr_t g, gdr_mh_t handle, void **va, size_t size);
typedef int (*pfn_gdr_unmap)(gdr_t g, gdr_mh_t handle, void *va, size_t size);

static void *g_lib;
static gdr_t g_gdr;
static perftest_gpu_runtime_t g_runtime;
static int g_refcnt;

static pfn_gdr_open g_open;
static pfn_gdr_close g_close;
static pfn_gdr_pin_buffer g_pin_buffer;
static pfn_gdr_unpin_buffer g_unpin_buffer;
static pfn_gdr_get_info g_get_info;
static pfn_gdr_map g_map;
static pfn_gdr_unmap g_unmap;

static int env_disabled(void)
{
    const char *e = getenv("PERFTEST_DISABLE_GDRCOPY");

    return (e != NULL && e[0] == '1' && e[1] == '\0');
}

static int gdrapi_is_maca(const char *path)
{
    const char *root = getenv("MACA_PATH");
    size_t root_len = root == NULL ? 0 : strlen(root);

    while (root_len > 0 && root[root_len - 1] == '/')
        root_len--;
    return strstr(path, "metax_lib") != NULL || strstr(path, "/maca/") != NULL ||
        strstr(path, "/maca-") != NULL ||
        (root_len > 0 && strncmp(path, root, root_len) == 0 && path[root_len] == '/');
}

static void *open_gdrapi(const char *path, perftest_gpu_runtime_t runtime)
{
    Dl_info info;
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    void *open_symbol;
    int maca;

    if (lib == NULL)
        return NULL;

    open_symbol = dlsym(lib, "gdr_open");
    if (open_symbol != NULL && dladdr(open_symbol, &info) != 0 && info.dli_fname != NULL) {
        path = info.dli_fname;
    }
    maca = gdrapi_is_maca(path) || dlsym(lib, "mcMemRemap") != NULL;
    if (open_symbol == NULL || maca != (runtime == PERFTEST_GPU_RUNTIME_MACA)) {
        GDR_LOG("skip %s: does not match %s BAR runtime", path,
                runtime == PERFTEST_GPU_RUNTIME_MACA ? "MACA" : "CUDA");
        dlclose(lib);
        return NULL;
    }
    return lib;
}

static void *try_dlopen_gdrapi(perftest_gpu_runtime_t runtime)
{
    /*
     * Default linker path often omits /usr/local/lib (common gdrcopy
     * prefix install). Try sonames first, then absolute fallbacks.
     */
    static const char *const candidates[] = {
        "libgdrapi.so.2",
        "libgdrapi.so",
        "/usr/local/lib/libgdrapi.so.2",
        "/usr/local/lib/libgdrapi.so",
        "/usr/local/lib64/libgdrapi.so.2",
        "/usr/local/lib64/libgdrapi.so",
        "/usr/lib64/libgdrapi.so.2",
        "/usr/lib64/libgdrapi.so",
        "/usr/lib/libgdrapi.so.2",
        "/usr/lib/libgdrapi.so",
        "/usr/lib/x86_64-linux-gnu/libgdrapi.so.2",
        "/usr/lib/x86_64-linux-gnu/libgdrapi.so",
        "/usr/lib/aarch64-linux-gnu/libgdrapi.so.2",
        "/usr/lib/aarch64-linux-gnu/libgdrapi.so",
        NULL,
    };
    static const char *const maca_dirs[] = { "/opt/maca", "/usr/local/maca" };
    static const char *const maca_libs[] = { "lib64", "lib" };
    const char *env = getenv("PERFTEST_GDRCOPY_LIB");
    const char *maca_root = getenv("MACA_PATH");
    void *lib;

    if (env != NULL && env[0] != '\0') {
        lib = open_gdrapi(env, runtime);
        if (lib != NULL)
            return lib;
        GDR_LOG("PERFTEST_GDRCOPY_LIB=%s not usable", env);
    }

    if (runtime == PERFTEST_GPU_RUNTIME_MACA) {
        for (size_t i = 0; i <= sizeof(maca_dirs) / sizeof(maca_dirs[0]); i++) {
            const char *root = i == 0 ? maca_root : maca_dirs[i - 1];

            if (root == NULL || root[0] == '\0')
                continue;
            for (size_t j = 0; j < sizeof(maca_libs) / sizeof(maca_libs[0]); j++) {
                for (size_t k = 0; k < 2; k++) {
                    char path[512];
                    int n = snprintf(path, sizeof(path), "%s/%s/%s", root, maca_libs[j], candidates[k]);

                    if (n < 0 || (size_t)n >= sizeof(path))
                        continue;
                    lib = open_gdrapi(path, runtime);
                    if (lib != NULL)
                        return lib;
                }
            }
        }
    }

    for (size_t i = 0; candidates[i] != NULL; i++) {
        lib = open_gdrapi(candidates[i], runtime);
        if (lib != NULL)
            return lib;
    }
    return NULL;
}

static int perftest_gdrcopy_loader_init(perftest_gpu_runtime_t runtime)
{
    if (env_disabled()) {
        GDR_LOG("disabled by PERFTEST_DISABLE_GDRCOPY=1");
        return -1;
    }
    if (runtime != PERFTEST_GPU_RUNTIME_CUDA && runtime != PERFTEST_GPU_RUNTIME_MACA)
        return -1;
    if (g_refcnt > 0) {
        if (g_runtime != runtime)
            return -1;
        g_refcnt++;
        return 0;
    }
    if (runtime == PERFTEST_GPU_RUNTIME_MACA && perftest_metax_enable_bar_symbols() != 0) {
        GDR_LOG("MACA mcMemRemap unavailable");
        return -1;
    }

    g_lib = try_dlopen_gdrapi(runtime);
    if (g_lib == NULL) {
        GDR_LOG("no matching %s libgdrapi (check PERFTEST_GDRCOPY_LIB)",
                runtime == PERFTEST_GPU_RUNTIME_MACA ? "MACA" : "CUDA");
        return -1;
    }

#define LOAD(sym, name)                                                        \
    do {                                                                       \
        g_##sym = (pfn_gdr_##sym)dlsym(g_lib, name);                           \
        if (g_##sym == NULL) {                                                 \
            GDR_LOG("FAIL: dlsym %s: %s", name, dlerror());                    \
            dlclose(g_lib);                                                    \
            g_lib = NULL;                                                      \
            return -1;                                                         \
        }                                                                      \
    } while (0)

    LOAD(open, "gdr_open");
    LOAD(close, "gdr_close");
    LOAD(pin_buffer, "gdr_pin_buffer");
    LOAD(unpin_buffer, "gdr_unpin_buffer");
    /* Prefer v2 info; fall back to historical gdr_get_info symbol. */
    g_get_info = (pfn_gdr_get_info)dlsym(g_lib, "gdr_get_info_v2");
    if (g_get_info == NULL) {
        g_get_info = (pfn_gdr_get_info)dlsym(g_lib, "gdr_get_info");
    }
    if (g_get_info == NULL) {
        GDR_LOG("FAIL: dlsym gdr_get_info(_v2): %s", dlerror());
        dlclose(g_lib);
        g_lib = NULL;
        return -1;
    }
    LOAD(map, "gdr_map");
    LOAD(unmap, "gdr_unmap");
#undef LOAD

    g_gdr = g_open();
    if (g_gdr == NULL) {
        GDR_LOG("FAIL: gdr_open for %s", runtime == PERFTEST_GPU_RUNTIME_MACA ? "MACA" : "CUDA");
        dlclose(g_lib);
        g_lib = NULL;
        return -1;
    }

    g_runtime = runtime;
    g_refcnt = 1;
    GDR_LOG("OK: %s BAR backend loaded", runtime == PERFTEST_GPU_RUNTIME_MACA ? "MACA" : "CUDA");
    return 0;
}

static void perftest_gdrcopy_loader_fini(void)
{
    if (g_refcnt == 0 || --g_refcnt > 0)
        return;
    if (g_gdr != NULL && g_close != NULL) {
        (void)g_close(g_gdr);
        g_gdr = NULL;
    }
    if (g_lib != NULL) {
        dlclose(g_lib);
        g_lib = NULL;
    }
    g_runtime = PERFTEST_GPU_RUNTIME_AUTO;
    g_open = NULL;
    g_close = NULL;
    g_pin_buffer = NULL;
    g_unpin_buffer = NULL;
    g_get_info = NULL;
    g_map = NULL;
    g_unmap = NULL;
}

int perftest_gdrcopy_map(perftest_gpu_runtime_t runtime, void *gpu_va, size_t size,
                         void **out_map_raw, void **out_cpu_base, perftest_gdr_mh_t *out_mh)
{
    gdr_mh_t mh = { 0 };
    gdr_info_t info;
    void *map_va = NULL;
    uint64_t dptr, offset;
    int rc;

    if (out_map_raw == NULL || out_cpu_base == NULL || out_mh == NULL ||
        gpu_va == NULL || size == 0) {
        return -1;
    }
    if (perftest_gdrcopy_loader_init(runtime) != 0) {
        return -1;
    }

    dptr = (uint64_t)(uintptr_t)gpu_va;
    rc = g_pin_buffer(g_gdr, (unsigned long)dptr, size, 0, 0, &mh);
    if (rc != 0) {
        GDR_LOG("FAIL: gdr_pin_buffer dptr=%p size=%zu rc=%d", gpu_va, size, rc);
        goto err_close;
    }

    rc = g_map(g_gdr, mh, &map_va, size);
    if (rc != 0 || map_va == NULL) {
        GDR_LOG("FAIL: gdr_map dptr=%p size=%zu rc=%d (need GPU-page align)",
                gpu_va, size, rc);
        goto err_unpin;
    }

    memset(&info, 0, sizeof(info));
    rc = g_get_info(g_gdr, mh, &info);
    if (rc != 0) {
        GDR_LOG("FAIL: gdr_get_info rc=%d", rc);
        goto err_unmap;
    }

    if (dptr < info.va)
        goto err_unmap;
    offset = dptr - info.va;
    /* MACA does not report a compatible mapped_size. Use the requested range
     * only when the returned mapping starts at the allocation address. */
    if ((runtime == PERFTEST_GPU_RUNTIME_MACA && offset != 0) ||
        (runtime == PERFTEST_GPU_RUNTIME_CUDA &&
         (offset > info.mapped_size || size > info.mapped_size - offset))) {
        GDR_LOG("FAIL: dptr=%#llx size=%zu outside supported BAR range",
                (unsigned long long)dptr, size);
        goto err_unmap;
    }

    *out_map_raw = map_va;
    *out_cpu_base = (char *)map_va + (size_t)offset;
    out_mh->h = mh.h;

    GDR_LOG("OK: dptr=%p -> cpu=%p map_raw=%p size=%zu info.va=%#llx "
            "mapped_size=%#llx page=%u wc=%u",
            gpu_va, *out_cpu_base, map_va, size,
            (unsigned long long)info.va,
            (unsigned long long)info.mapped_size, info.page_size,
            (unsigned)info.wc_mapping);
    return 0;
err_unmap:
    (void)g_unmap(g_gdr, mh, map_va, size);
err_unpin:
    (void)g_unpin_buffer(g_gdr, mh);
err_close:
    perftest_gdrcopy_loader_fini();
    return -1;
}

int perftest_gdrcopy_unmap(void *map_raw, size_t size, perftest_gdr_mh_t mh_in)
{
    gdr_mh_t mh;

    if (g_refcnt == 0 || g_gdr == NULL) {
        return -1;
    }
    mh.h = mh_in.h;
    if (map_raw != NULL && g_unmap != NULL) {
        (void)g_unmap(g_gdr, mh, map_raw, size);
    }
    if (g_unpin_buffer != NULL) {
        (void)g_unpin_buffer(g_gdr, mh);
    }
    perftest_gdrcopy_loader_fini();
    return 0;
}
