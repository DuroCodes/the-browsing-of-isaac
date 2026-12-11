/* host_native.c -- native macOS (arm64) SDL3 + ANGLE Metal + POSIX FS host.
 *
 * Compiled only with -DISAAC_NATIVE=1 -DRECOMP_MEM_IDENTITY=0.
 * Provides:
 *   - 4 GiB PROT_NONE guest VA reservation via mmap() with committed guest arena
 *   - isaac.mem loader (bundle Resources/ fallback to local output/)
 *   - SDL3 window + Metal view + ANGLE EGL/GLES3 context (60 Hz vsync)
 *   - SDL3 audio backend implementing host_audio.c's weak hooks
 *   - SDL3 keyboard, mouse, and up to 4 SDL_Gamepad XInput controllers
 *   - POSIX lazy/ranged/persist filesystem hooks for saves and mods
 */
#ifdef ISAAC_NATIVE

#include "isaac_host.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef EGL_PLATFORM_ANGLE_ANGLE
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489
#endif

/* Externs from host_shims_win.c / host_shims_fs.c / host_shims_forward.c / host_boot.c */
extern void isaac_input_key(uint32_t vk, uint32_t scancode, int extended, int down);
extern void isaac_input_mouse_move(int32_t x, int32_t y);
extern void isaac_input_mouse_button(int button, int down);
extern void isaac_time_set_mode(int mode);

/* Helpers from host_native_mac.m */
extern void isaac_mac_early_init(const char *prefs_dir);
extern void isaac_mac_init(SDL_Window *win, const char *prefs_dir);
extern void isaac_mac_set_fullscreen(int on);
extern void isaac_mac_toggle_fullscreen(void);
extern void isaac_mac_toggle_metal_hud(void);
extern void isaac_mac_toggle_fill_screen(void);
extern int  isaac_mac_fill_screen(void);
extern void isaac_mac_set_cursor_visible(int visible);
extern void isaac_mac_sync_cursor(void);
extern void isaac_mac_poll(void);
extern void isaac_mac_shutdown(void);

typedef int (*isaac_fs_lazy_reader)(const char *src, uint8_t *dst, uint32_t len);
typedef int (*isaac_fs_lazy_preader)(const char *src, uint8_t *dst, uint32_t off, uint32_t len);
typedef int (*isaac_fs_persist_fn)(const char *key, const char *src, const uint8_t *data, uint32_t len);
typedef int (*isaac_fs_unlink_fn)(const char *key, const char *src);
typedef int (*isaac_fs_ranged_test)(const char *src);
extern void isaac_fs_set_lazy_reader(isaac_fs_lazy_reader fn);
extern void isaac_fs_set_lazy_preader(isaac_fs_lazy_preader fn);
extern void isaac_fs_set_persist_hooks(isaac_fs_persist_fn p, isaac_fs_unlink_fn u);
extern void isaac_fs_set_ranged_test(isaac_fs_ranged_test fn);
extern int  isaac_fs_seed_lazy_ranged(const char *path, uint32_t len);
extern int  isaac_fs_seed_dir(const char *path);

extern int  isaac_boot_init(const isaac_boot_opts *opts);
extern int  isaac_boot_call_main(int argc, char **argv);
extern void isaac_stub_report(void);

/* ---------------------------------------------------------------- memory -- */

static int g_image_loaded;
int isaac_image_is_loaded(void) { return g_image_loaded; }

void isaac_guard_arm(void) {}
uint32_t isaac_guard_check(void) { return 0; }

static char g_exe_dir[PATH_MAX];
static char g_res_dir[PATH_MAX];
static char g_app_support_dir[PATH_MAX];
static char g_mods_dir[PATH_MAX];

static void resolve_dirs(void) {
    uint32_t sz = sizeof g_exe_dir;
    if (_NSGetExecutablePath(g_exe_dir, &sz) == 0) {
        char realp[PATH_MAX];
        if (realpath(g_exe_dir, realp)) snprintf(g_exe_dir, sizeof g_exe_dir, "%s", realp);
        char *slash = strrchr(g_exe_dir, '/');
        if (slash) *slash = 0;
    } else {
        getcwd(g_exe_dir, sizeof g_exe_dir);
    }

    /* Check <App>.app/Contents/Resources first, then exe dir, then cwd */
    snprintf(g_res_dir, sizeof g_res_dir, "%s/../Resources", g_exe_dir);
    char probe[PATH_MAX];
    snprintf(probe, sizeof probe, "%s/isaac.mem", g_res_dir);
    if (access(probe, R_OK) != 0) {
        snprintf(g_res_dir, sizeof g_res_dir, "%s", g_exe_dir);
        snprintf(probe, sizeof probe, "%s/isaac.mem", g_res_dir);
        if (access(probe, R_OK) != 0) {
            snprintf(g_res_dir, sizeof g_res_dir, ".");
        }
    }
    char real_res[PATH_MAX];
    if (realpath(g_res_dir, real_res)) snprintf(g_res_dir, sizeof g_res_dir, "%s", real_res);

    const char *home = getenv("HOME");
    if (!home || !*home) home = ".";
    snprintf(g_app_support_dir, sizeof g_app_support_dir,
             "%s/Library/Application Support/The Binding of Isaac Repentance+", home);
    snprintf(g_mods_dir, sizeof g_mods_dir, "%s/Documents/Isaac/mods", home);
}

static int load_mem_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || (uint64_t)len > ISAAC_IMAGE_SIZE) { fclose(f); return 0; }
    size_t got = fread(isaac_g(ISAAC_IMAGE_BASE), 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) return 0;
    g_image_loaded = 1;
    isaac_log("[isaac][native] loaded %zu bytes from %s", got, path);
    return 1;
}

static int native_mem_init(void) {
    void *base = mmap(NULL, 0x100000000ULL, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) {
        fprintf(stderr, "FATAL: mmap 4 GiB guest space failed: %s\n", strerror(errno));
        return 0;
    }
    recomp_mem_base = (uint8_t *)base;
    if (mprotect(recomp_mem_base + ISAAC_IMAGE_BASE,
                 ISAAC_GUEST_LIMIT_VA - ISAAC_IMAGE_BASE,
                 PROT_READ | PROT_WRITE) != 0) {
        fprintf(stderr, "FATAL: mprotect guest arena failed: %s\n", strerror(errno));
        return 0;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/isaac.mem", g_res_dir);
    if (load_mem_file(path)) return 1;
    if (load_mem_file("output/recomp/host/isaac.mem")) return 1;
    fprintf(stderr, "FATAL: could not find isaac.mem in %s or output/recomp/host/\n", g_res_dir);
    return 0;
}

/* ------------------------------------------------------------ filesystem -- */

static int mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = 0;
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

static void ensure_symlink(const char *target, const char *linkpath) {
    struct stat st;
    if (lstat(linkpath, &st) == 0) {
        if (S_ISLNK(st.st_mode)) unlink(linkpath);
        else return; /* real dir/file exists, leave it */
    }
    (void)symlink(target, linkpath);
}

/* Map a guest key ("c:/isaac/...") or src ("resources/...") to a real path on disk. */
static int map_guest_path(const char *in, char *out, size_t cap) {
    if (!in || !*in) return 0;
    const char *rel = in;
    if ((rel[0] == 'c' || rel[0] == 'C') && rel[1] == ':' && rel[2] == '/') {
        rel += 3;
        if (strncasecmp(rel, "isaac/", 6) == 0) rel += 6;
        else if (strcasecmp(rel, "isaac") == 0) rel = "";
    }
    while (*rel == '/') ++rel;
    if (strstr(rel, "..")) return 0;
    snprintf(out, cap, "%s/%s", g_app_support_dir, rel);
    return 1;
}

/* Small open-FD cache for high-throughput pread() on archives and mods. */
#define FD_CACHE_N 16
static struct { char path[PATH_MAX]; int fd; uint32_t tick; } g_fdc[FD_CACHE_N];
static uint32_t g_fdc_tick;

static int fdc_open(const char *path) {
    for (int i = 0; i < FD_CACHE_N; ++i) {
        if (g_fdc[i].fd > 0 && strcmp(g_fdc[i].path, path) == 0) {
            g_fdc[i].tick = ++g_fdc_tick;
            return g_fdc[i].fd;
        }
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int slot = 0;
    uint32_t best = UINT32_MAX;
    for (int i = 0; i < FD_CACHE_N; ++i) {
        if (g_fdc[i].fd <= 0) { slot = i; break; }
        if (g_fdc[i].tick < best) { best = g_fdc[i].tick; slot = i; }
    }
    if (g_fdc[slot].fd > 0) close(g_fdc[slot].fd);
    snprintf(g_fdc[slot].path, sizeof g_fdc[slot].path, "%s", path);
    g_fdc[slot].fd = fd;
    g_fdc[slot].tick = ++g_fdc_tick;
    return fd;
}

static int native_lazy_read(const char *src, uint8_t *dst, uint32_t len) {
    char realp[PATH_MAX];
    if (!map_guest_path(src, realp, sizeof realp)) return 0;
    int fd = fdc_open(realp);
    if (fd < 0) return 0;
    uint32_t off = 0;
    while (off < len) {
        ssize_t n = pread(fd, dst + off, len - off, (off_t)off);
        if (n <= 0) break;
        off += (uint32_t)n;
    }
    return off == len;
}

static int native_lazy_pread(const char *src, uint8_t *dst, uint32_t off, uint32_t len) {
    char realp[PATH_MAX];
    if (!map_guest_path(src, realp, sizeof realp)) return -1;
    int fd = fdc_open(realp);
    if (fd < 0) return -1;
    uint32_t got = 0;
    while (got < len) {
        ssize_t n = pread(fd, dst + got, len - got, (off_t)(off + got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    return (int)got;
}

static int native_ranged_test(const char *src) { (void)src; return 1; }

static int native_persist(const char *key, const char *src, const uint8_t *data, uint32_t len) {
    char realp[PATH_MAX];
    const char *which = (src && *src) ? src : key;
    if (!map_guest_path(which, realp, sizeof realp)) return 0;
    struct stat lst;
    if (lstat(realp, &lst) == 0 && S_ISLNK(lst.st_mode)) unlink(realp);
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", realp);
    char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0; mkdir_p(dir); }
    FILE *f = fopen(realp, "wb");
    if (!f) return 0;
    size_t w = len ? fwrite(data, 1, len, f) : 0;
    fclose(f);
    return w == len;
}

static int native_unlink(const char *key, const char *src) {
    char realp[PATH_MAX];
    const char *which = (src && *src) ? src : key;
    if (!map_guest_path(which, realp, sizeof realp)) return 0;
    return unlink(realp) == 0;
}

static void seed_tree_walk(const char *disk_dir, const char *rel_prefix) {
    DIR *d = opendir(disk_dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char disk[PATH_MAX], rel[512];
        snprintf(disk, sizeof disk, "%s/%s", disk_dir, de->d_name);
        if (rel_prefix && rel_prefix[0]) snprintf(rel, sizeof rel, "%s/%s", rel_prefix, de->d_name);
        else snprintf(rel, sizeof rel, "%s", de->d_name);
        struct stat st;
        if (stat(disk, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            isaac_fs_seed_dir(rel);
            seed_tree_walk(disk, rel);
        } else if (S_ISREG(st.st_mode)) {
            uint32_t sz = (st.st_size > 0xFFFFFFFFLL) ? 0xFFFFFFFFu : (uint32_t)st.st_size;
            isaac_fs_seed_lazy_ranged(rel, sz);
        }
    }
    closedir(d);
}

static void native_fs_init(void) {
    mkdir_p(g_app_support_dir);
    char doc_dir[PATH_MAX], data_dir[PATH_MAX];
    snprintf(doc_dir, sizeof doc_dir, "%s/Documents/My Games/Binding of Isaac Repentance+", g_app_support_dir);
    snprintf(data_dir, sizeof data_dir, "%s/data", g_app_support_dir);
    mkdir_p(doc_dir);
    mkdir_p(data_dir);
    mkdir_p(g_mods_dir);

    /* Symlink bundle resources + savedatapath.txt + user mods into g_app_support_dir */
    char target[PATH_MAX], linkp[PATH_MAX];
    snprintf(target, sizeof target, "%s/resources", g_res_dir);
    snprintf(linkp, sizeof linkp, "%s/resources", g_app_support_dir);
    ensure_symlink(target, linkp);

    snprintf(target, sizeof target, "%s/savedatapath.txt", g_res_dir);
    snprintf(linkp, sizeof linkp, "%s/savedatapath.txt", g_app_support_dir);
    {
        struct stat st;
        if (lstat(linkp, &st) == 0 && S_ISLNK(st.st_mode)) unlink(linkp);
        if (lstat(linkp, &st) != 0) {
            FILE *srcf = fopen(target, "rb"), *dstf = srcf ? fopen(linkp, "wb") : NULL;
            if (srcf && dstf) {
                char buf[4096];
                size_t nr;
                while ((nr = fread(buf, 1, sizeof buf, srcf)) > 0) fwrite(buf, 1, nr, dstf);
            }
            if (dstf) fclose(dstf);
            if (srcf) fclose(srcf);
        }
    }

    snprintf(linkp, sizeof linkp, "%s/mods", g_app_support_dir);
    ensure_symlink(g_mods_dir, linkp);

    if (chdir(g_app_support_dir) != 0) {
        isaac_log("[isaac][fs] WARN: chdir(%s) failed: %s", g_app_support_dir, strerror(errno));
    }

    isaac_fs_set_lazy_reader(native_lazy_read);
    isaac_fs_set_lazy_preader(native_lazy_pread);
    isaac_fs_set_persist_hooks(native_persist, native_unlink);
    isaac_fs_set_ranged_test(native_ranged_test);

    /* Seed the 10 mounted archives + scripts + savedatapath.txt */
    static const char *archives[] = {
        "animations", "config", "fonts", "graphics", "music",
        "rooms", "sfx", "videos", "afterbirth", "afterbirthp"
    };
    for (unsigned i = 0; i < sizeof archives / sizeof archives[0]; ++i) {
        char rel[128], disk[PATH_MAX];
        snprintf(rel, sizeof rel, "resources/packed/%s.a", archives[i]);
        snprintf(disk, sizeof disk, "%s/%s", g_res_dir, rel);
        struct stat st;
        if (stat(disk, &st) == 0 && S_ISREG(st.st_mode))
            isaac_fs_seed_lazy_ranged(rel, (uint32_t)st.st_size);
    }
    char scripts_disk[PATH_MAX];
    snprintf(scripts_disk, sizeof scripts_disk, "%s/resources/scripts", g_res_dir);
    seed_tree_walk(scripts_disk, "resources/scripts");

    char savepath_disk[PATH_MAX];
    snprintf(savepath_disk, sizeof savepath_disk, "%s/savedatapath.txt", g_res_dir);
    struct stat st;
    if (stat(savepath_disk, &st) == 0 && S_ISREG(st.st_mode))
        isaac_fs_seed_lazy_ranged("savedatapath.txt", (uint32_t)st.st_size);

    /* Seed existing user saves, mod data, and mods */
    isaac_fs_seed_dir("Documents/My Games/Binding of Isaac Repentance+");
    isaac_fs_seed_dir("data");
    isaac_fs_seed_dir("mods");
    snprintf(doc_dir, sizeof doc_dir, "%s/Documents", g_app_support_dir);
    seed_tree_walk(doc_dir, "Documents");
    seed_tree_walk(data_dir, "data");
    seed_tree_walk(g_mods_dir, "mods");

    isaac_log("[isaac][fs] saves/data: %s", g_app_support_dir);
    isaac_log("[isaac][fs] mods:       %s", g_mods_dir);
}

/* ----------------------------------------------------- SDL3 + ANGLE/Metal -- */

static SDL_Window   *g_sdl_win;
static SDL_MetalView g_metal_view;
static EGLDisplay    g_egl_dpy = EGL_NO_DISPLAY;
static EGLSurface    g_egl_surf = EGL_NO_SURFACE;
static EGLContext    g_egl_ctx = EGL_NO_CONTEXT;
static int           g_sdl_inited;
static int           g_quit_requested;
static int           g_last_surf_w, g_last_surf_h;

void isaac_native_display_size(uint32_t *w, uint32_t *h) {
    uint32_t dw = 1920u, dh = 1080u;
    if (g_sdl_inited) {
        SDL_DisplayID did = g_sdl_win ? SDL_GetDisplayForWindow(g_sdl_win) : SDL_GetPrimaryDisplay();
        SDL_Rect r;
        if (did && SDL_GetDisplayBounds(did, &r) && r.w > 0 && r.h > 0) {
            dw = (uint32_t)r.w;
            dh = (uint32_t)r.h;
        }
    }
    if (w) *w = dw;
    if (h) *h = dh;
}

static void sync_drawable_size(void) {
    if (g_egl_dpy == EGL_NO_DISPLAY || g_egl_surf == EGL_NO_SURFACE || !g_sdl_win) return;
    EGLint ew = 0, eh = 0;
    eglQuerySurface(g_egl_dpy, g_egl_surf, EGL_WIDTH, &ew);
    eglQuerySurface(g_egl_dpy, g_egl_surf, EGL_HEIGHT, &eh);
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(g_sdl_win, &pw, &ph);
    int w = (ew > 0) ? (int)ew : pw;
    int h = (eh > 0) ? (int)eh : ph;
    if (w > 0 && h > 0 && (w != g_last_surf_w || h != g_last_surf_h)) {
        extern void isaac_gl_invalidate_viewport(void);
        g_last_surf_w = w;
        g_last_surf_h = h;
        isaac_gl_invalidate_viewport();
        isaac_log("[isaac][ui] drawable resized to %dx%d", w, h);
    }
}

void isaac_native_set_fullscreen(int on) {
    if (g_sdl_win) isaac_mac_set_fullscreen(on);
}

static int g_cursor_visible = 1;

void isaac_native_set_cursor_visible(int visible) {
    g_cursor_visible = visible ? 1 : 0;
    isaac_mac_set_cursor_visible(g_cursor_visible);
    if (!g_sdl_inited) return;
    if (g_cursor_visible) SDL_ShowCursor();
    else SDL_HideCursor();
}

float isaac_native_crop_hud_offset(void) {
    if (g_last_surf_w <= 0 || g_last_surf_h <= 0) return 1.0f;
    double dw = (double)g_last_surf_h * (16.0 / 9.0);
    if (dw <= (double)g_last_surf_w) return 1.0f;
    double crop_px = 240.0 * (1.0 - (double)g_last_surf_w / dw);
    double want = (crop_px > 8.0) ? (1.0 + (crop_px - 8.0) / 24.0) : 1.0;
    if (want < 1.0) want = 1.0;
    if (want > 2.02) want = 2.02;
    return (float)want;
}

void isaac_native_scale_viewport(int32_t *x, int32_t *y, uint32_t *w, uint32_t *h) {
    if (g_last_surf_w <= 0 || g_last_surf_h <= 0 || !*w || !*h) return;
    if (*x == 0 && *y == 0) {
        int32_t sw = g_last_surf_w, sh = g_last_surf_h;
        int mode = isaac_mac_fill_screen(); /* 0=fit 16:9, 1=crop unstretched, 2=stretch */
        if (mode == 2) {
            *x = 0; *y = 0; *w = (uint32_t)sw; *h = (uint32_t)sh;
            return;
        }
        uint32_t gw = *w, gh = *h;
        int scale_to_height = (mode == 0)
            ? ((uint64_t)sw * gh >= (uint64_t)sh * gw)
            : ((uint64_t)sw * gh <= (uint64_t)sh * gw);
        if (scale_to_height) {
            int32_t dw = (int32_t)(((uint64_t)sh * gw + gh / 2u) / gh);
            *x = (sw - dw) / 2;
            *y = 0;
            *w = (uint32_t)dw;
            *h = (uint32_t)sh;
        } else {
            int32_t dh = (int32_t)(((uint64_t)sw * gh + gw / 2u) / gw);
            *x = 0;
            *y = (sh - dh) / 2;
            *w = (uint32_t)sw;
            *h = (uint32_t)dh;
        }
    }
}

static int ensure_sdl_init(void) {
    if (g_sdl_inited) return 1;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        isaac_log("[isaac][native] SDL_Init failed: %s", SDL_GetError());
        return 0;
    }
    g_sdl_inited = 1;
    if (!g_cursor_visible) SDL_HideCursor();
    return 1;
}

int isaac_native_gl_ready(void) {
    if (g_egl_ctx != EGL_NO_CONTEXT) return 1;
    if (!ensure_sdl_init()) return 0;

    int init_w = 960, init_h = 540;
    {
        const char *ew = getenv("ISAAC_WIN_W"), *eh = getenv("ISAAC_WIN_H");
        if (ew && atoi(ew) > 0) init_w = atoi(ew);
        if (eh && atoi(eh) > 0) init_h = atoi(eh);
    }
    g_sdl_win = SDL_CreateWindow("The Binding of Isaac: Repentance+", init_w, init_h,
                                 SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!g_sdl_win) {
        isaac_log("[isaac][gl] SDL_CreateWindow failed: %s", SDL_GetError());
        return 0;
    }
    g_metal_view = SDL_Metal_CreateView(g_sdl_win);
    void *layer = g_metal_view ? SDL_Metal_GetLayer(g_metal_view) : NULL;
    if (!layer) {
        isaac_log("[isaac][gl] SDL_Metal_GetLayer failed");
        return 0;
    }

    PFNEGLGETPLATFORMDISPLAYEXTPROC get_plat =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLint disp_attrs[] = {
        EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE,
        EGL_NONE
    };
    g_egl_dpy = get_plat
        ? get_plat(EGL_PLATFORM_ANGLE_ANGLE, (void *)EGL_DEFAULT_DISPLAY, disp_attrs)
        : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_egl_dpy == EGL_NO_DISPLAY || !eglInitialize(g_egl_dpy, NULL, NULL)) {
        isaac_log("[isaac][gl] eglInitialize failed: 0x%x", eglGetError());
        return 0;
    }

    EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint ncfg = 0;
    if (!eglChooseConfig(g_egl_dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg == 0) {
        isaac_log("[isaac][gl] eglChooseConfig failed");
        return 0;
    }
    g_egl_surf = eglCreateWindowSurface(g_egl_dpy, cfg, (EGLNativeWindowType)layer, NULL);
    if (g_egl_surf == EGL_NO_SURFACE) {
        isaac_log("[isaac][gl] eglCreateWindowSurface failed: 0x%x", eglGetError());
        return 0;
    }
    EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    g_egl_ctx = eglCreateContext(g_egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (g_egl_ctx == EGL_NO_CONTEXT || !eglMakeCurrent(g_egl_dpy, g_egl_surf, g_egl_surf, g_egl_ctx)) {
        isaac_log("[isaac][gl] eglMakeCurrent failed: 0x%x", eglGetError());
        return 0;
    }
    eglSwapInterval(g_egl_dpy, 1);
    isaac_mac_init(g_sdl_win, g_app_support_dir);
    isaac_mac_set_cursor_visible(g_cursor_visible);
    eglQuerySurface(g_egl_dpy, g_egl_surf, EGL_WIDTH, &g_last_surf_w);
    eglQuerySurface(g_egl_dpy, g_egl_surf, EGL_HEIGHT, &g_last_surf_h);
    isaac_log("[isaac][gl] ANGLE Metal GLES3 (%dx%d): %s / %s",
              g_last_surf_w, g_last_surf_h,
              (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
    return 1;
}

void isaac_native_gl_make_current(void) {
    if (g_egl_dpy != EGL_NO_DISPLAY && g_egl_ctx != EGL_NO_CONTEXT)
        eglMakeCurrent(g_egl_dpy, g_egl_surf, g_egl_surf, g_egl_ctx);
}

void isaac_native_set_title(const char *title) {
    if (g_sdl_win && title && *title) SDL_SetWindowTitle(g_sdl_win, title);
}

static void native_audio_pump_loops(void);

void isaac_native_swap_buffers(void) {
    if (g_egl_dpy != EGL_NO_DISPLAY && g_egl_surf != EGL_NO_SURFACE) {
        eglSwapBuffers(g_egl_dpy, g_egl_surf);
        sync_drawable_size();
    }
    native_audio_pump_loops();
}

int isaac_native_quit_requested(void) { return g_quit_requested; }

/* ----------------------------------------------------- SDL3 audio backend -- */

#define NAT_MAX_BUFS 4096
#define NAT_MAX_SRCS 256

typedef struct {
    uint32_t id;
    uint8_t *data;
    uint32_t bytes;
    int      channels, bits, freq;
    int      used;
} nat_abuf;

typedef struct {
    uint32_t         id;
    SDL_AudioStream *stream;
    float            gain, pitch;
    int              looping, streaming, playing, paused;
    uint32_t         static_buf;
    uint32_t         queue[64];
    uint32_t         qn;
    int              used;
} nat_asrc;

static SDL_AudioDeviceID g_audio_dev;
static nat_abuf g_abufs[NAT_MAX_BUFS];
static nat_asrc g_asrcs[NAT_MAX_SRCS];

static void audio_ensure_dev(void) {
    if (g_audio_dev) return;
    if (!ensure_sdl_init()) return;
    g_audio_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
    if (!g_audio_dev) {
        isaac_log("[isaac][audio] SDL_OpenAudioDevice failed: %s", SDL_GetError());
    }
}

static nat_abuf *abuf_find(uint32_t id, int create) {
    nat_abuf *free_slot = NULL;
    for (int i = 0; i < NAT_MAX_BUFS; ++i) {
        if (g_abufs[i].used && g_abufs[i].id == id) return &g_abufs[i];
        if (!g_abufs[i].used && !free_slot) free_slot = &g_abufs[i];
    }
    if (create && free_slot) {
        memset(free_slot, 0, sizeof *free_slot);
        free_slot->used = 1;
        free_slot->id = id;
        return free_slot;
    }
    return NULL;
}

static nat_asrc *asrc_find(uint32_t id, int create) {
    nat_asrc *free_slot = NULL;
    for (int i = 0; i < NAT_MAX_SRCS; ++i) {
        if (g_asrcs[i].used && g_asrcs[i].id == id) return &g_asrcs[i];
        if (!g_asrcs[i].used && !free_slot) free_slot = &g_asrcs[i];
    }
    if (create && free_slot) {
        memset(free_slot, 0, sizeof *free_slot);
        free_slot->used = 1;
        free_slot->id = id;
        free_slot->gain = 1.0f;
        free_slot->pitch = 1.0f;
        return free_slot;
    }
    return NULL;
}

static void push_buf_to_stream(nat_asrc *s, const nat_abuf *b, uint32_t byte_off) {
    if (!s || !b || !b->data || byte_off >= b->bytes) return;
    audio_ensure_dev();
    if (!g_audio_dev) return;
    SDL_AudioSpec spec;
    spec.format = (b->bits == 8) ? SDL_AUDIO_U8 : SDL_AUDIO_S16;
    spec.channels = b->channels;
    spec.freq = b->freq;
    if (!s->stream) {
        s->stream = SDL_CreateAudioStream(&spec, NULL);
        if (!s->stream) return;
        SDL_BindAudioStream(g_audio_dev, s->stream);
    } else {
        SDL_SetAudioStreamFormat(s->stream, &spec, NULL);
    }
    SDL_SetAudioStreamGain(s->stream, s->gain);
    SDL_SetAudioStreamFrequencyRatio(s->stream, s->pitch > 0.01f ? s->pitch : 1.0f);
    SDL_PutAudioStreamData(s->stream, b->data + byte_off, (int)(b->bytes - byte_off));
}

void isaac_audio_backend_buffer(uint32_t id, const void *pcm, uint32_t bytes,
                                int channels, int bits, int freq) {
    nat_abuf *b = abuf_find(id, 1);
    if (!b) return;
    free(b->data);
    b->data = bytes ? (uint8_t *)malloc(bytes) : NULL;
    if (b->data && pcm) memcpy(b->data, pcm, bytes);
    b->bytes = b->data ? bytes : 0;
    b->channels = channels;
    b->bits = bits;
    b->freq = freq;
}

void isaac_audio_backend_queue(uint32_t src, uint32_t buffer) {
    nat_asrc *s = asrc_find(src, 1);
    if (!s || s->qn >= 64) return;
    s->queue[s->qn++] = buffer;
    if (s->playing && !s->paused) {
        nat_abuf *b = abuf_find(buffer, 0);
        if (b) push_buf_to_stream(s, b, 0);
    }
}

void isaac_audio_backend_unqueue(uint32_t src, uint32_t n) {
    nat_asrc *s = asrc_find(src, 0);
    if (!s || !n) return;
    if (n >= s->qn) s->qn = 0;
    else {
        memmove(s->queue, s->queue + n, (s->qn - n) * sizeof s->queue[0]);
        s->qn -= n;
    }
}

void isaac_audio_backend_play(uint32_t src, uint32_t buffer, float gain, float pitch,
                              int looping, int streaming, uint32_t head, float offset_sec) {
    nat_asrc *s = asrc_find(src, 1);
    if (!s) return;
    s->gain = gain;
    s->pitch = pitch;
    s->looping = looping;
    s->streaming = streaming;
    s->static_buf = streaming ? 0u : buffer;
    s->playing = 1;
    s->paused = 0;
    if (s->stream) SDL_ClearAudioStream(s->stream);
    if (streaming) {
        for (uint32_t i = head; i < s->qn; ++i) {
            nat_abuf *b = abuf_find(s->queue[i], 0);
            if (!b) continue;
            uint32_t frame_sz = (uint32_t)(b->channels * (b->bits / 8));
            uint32_t off = (i == head && offset_sec > 0.0f && frame_sz)
                ? (uint32_t)(offset_sec * (float)b->freq) * frame_sz
                : 0u;
            push_buf_to_stream(s, b, off);
        }
    } else {
        nat_abuf *b = abuf_find(buffer, 0);
        if (b) {
            uint32_t frame_sz = (uint32_t)(b->channels * (b->bits / 8));
            uint32_t off = (offset_sec > 0.0f && frame_sz)
                ? (uint32_t)(offset_sec * (float)b->freq) * frame_sz
                : 0u;
            if (off >= b->bytes && b->bytes) off %= b->bytes;
            push_buf_to_stream(s, b, off);
        }
    }
    if (s->stream) SDL_ResumeAudioStreamDevice(s->stream);
}

void isaac_audio_backend_stop(uint32_t src) {
    nat_asrc *s = asrc_find(src, 0);
    if (!s) return;
    s->playing = 0;
    s->paused = 0;
    if (s->stream) SDL_ClearAudioStream(s->stream);
}

void isaac_audio_backend_pause(uint32_t src) {
    nat_asrc *s = asrc_find(src, 0);
    if (!s || !s->playing) return;
    s->paused = 1;
}

void isaac_audio_backend_clear(uint32_t src) {
    nat_asrc *s = asrc_find(src, 0);
    if (!s) return;
    s->qn = 0;
    s->playing = 0;
    if (s->stream) SDL_ClearAudioStream(s->stream);
}

void isaac_audio_backend_delete(uint32_t src) {
    nat_asrc *s = asrc_find(src, 0);
    if (!s) return;
    if (s->stream) { SDL_DestroyAudioStream(s->stream); s->stream = NULL; }
    s->used = 0;
}

void isaac_audio_backend_gain(uint32_t src, float gain) {
    nat_asrc *s = asrc_find(src, 1);
    if (!s) return;
    s->gain = gain;
    if (s->stream) SDL_SetAudioStreamGain(s->stream, gain);
}

void isaac_audio_backend_pitch(uint32_t src, float pitch) {
    nat_asrc *s = asrc_find(src, 1);
    if (!s) return;
    s->pitch = pitch;
    if (s->stream) SDL_SetAudioStreamFrequencyRatio(s->stream, pitch > 0.01f ? pitch : 1.0f);
}

void isaac_audio_backend_drop_buffer(uint32_t id) {
    nat_abuf *b = abuf_find(id, 0);
    if (!b) return;
    free(b->data);
    b->data = NULL;
    b->used = 0;
}

static void native_audio_pump_loops(void) {
    for (int i = 0; i < NAT_MAX_SRCS; ++i) {
        nat_asrc *s = &g_asrcs[i];
        if (!s->used || !s->playing || s->paused || !s->looping || s->streaming || !s->stream)
            continue;
        nat_abuf *b = abuf_find(s->static_buf, 0);
        if (!b || !b->bytes) continue;
        int queued = SDL_GetAudioStreamQueued(s->stream);
        if (queued >= 0 && (uint32_t)queued < b->bytes)
            push_buf_to_stream(s, b, 0);
    }
}

/* ----------------------------------------------------- input + gamepads -- */

static SDL_Gamepad *g_pads[4];

static void refresh_gamepads(void) {
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int s = 0; s < 4; ++s) {
        if (g_pads[s] && !SDL_GamepadConnected(g_pads[s])) {
            SDL_CloseGamepad(g_pads[s]);
            g_pads[s] = NULL;
        }
    }
    if (ids) {
        for (int i = 0; i < count; ++i) {
            int already = 0;
            for (int s = 0; s < 4; ++s) {
                if (g_pads[s] && SDL_GetGamepadID(g_pads[s]) == ids[i]) { already = 1; break; }
            }
            if (already) continue;
            for (int s = 0; s < 4; ++s) {
                if (!g_pads[s]) { g_pads[s] = SDL_OpenGamepad(ids[i]); break; }
            }
        }
        SDL_free(ids);
    }
}

static void map_sdl_scancode(SDL_Scancode sc, uint32_t *vk, uint32_t *hw, int *ext) {
    *vk = 0; *hw = 0; *ext = 0;
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
        static const uint8_t hw_az[26] = {
            0x1e,0x30,0x2e,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,
            0x31,0x18,0x19,0x10,0x13,0x1f,0x14,0x16,0x2f,0x11,0x2d,0x15,0x2c
        };
        int idx = sc - SDL_SCANCODE_A;
        *vk = 0x41u + (uint32_t)idx;
        *hw = hw_az[idx];
        return;
    }
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) {
        static const uint8_t vk_10[10] = { '1','2','3','4','5','6','7','8','9','0' };
        static const uint8_t hw_10[10] = { 0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b };
        int idx = sc - SDL_SCANCODE_1;
        *vk = vk_10[idx]; *hw = hw_10[idx];
        return;
    }
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) {
        static const uint8_t hw_f[12] = { 0x3b,0x3c,0x3d,0x3e,0x3f,0x40,0x41,0x42,0x43,0x44,0x57,0x58 };
        int idx = sc - SDL_SCANCODE_F1;
        *vk = 0x70u + (uint32_t)idx; *hw = hw_f[idx];
        return;
    }
    switch (sc) {
    case SDL_SCANCODE_RETURN:       *vk = 0x0D; *hw = 0x1C; break;
    case SDL_SCANCODE_ESCAPE:       *vk = 0x1B; *hw = 0x01; break;
    case SDL_SCANCODE_BACKSPACE:    *vk = 0x08; *hw = 0x0E; break;
    case SDL_SCANCODE_TAB:          *vk = 0x09; *hw = 0x0F; break;
    case SDL_SCANCODE_SPACE:        *vk = 0x20; *hw = 0x39; break;
    case SDL_SCANCODE_MINUS:        *vk = 0xBD; *hw = 0x0C; break;
    case SDL_SCANCODE_EQUALS:       *vk = 0xBB; *hw = 0x0D; break;
    case SDL_SCANCODE_LEFTBRACKET:  *vk = 0xDB; *hw = 0x1A; break;
    case SDL_SCANCODE_RIGHTBRACKET: *vk = 0xDD; *hw = 0x1B; break;
    case SDL_SCANCODE_BACKSLASH:    *vk = 0xDC; *hw = 0x2B; break;
    case SDL_SCANCODE_SEMICOLON:    *vk = 0xBA; *hw = 0x27; break;
    case SDL_SCANCODE_APOSTROPHE:   *vk = 0xDE; *hw = 0x28; break;
    case SDL_SCANCODE_GRAVE:        *vk = 0xC0; *hw = 0x29; break;
    case SDL_SCANCODE_COMMA:        *vk = 0xBC; *hw = 0x33; break;
    case SDL_SCANCODE_PERIOD:       *vk = 0xBE; *hw = 0x34; break;
    case SDL_SCANCODE_SLASH:        *vk = 0xBF; *hw = 0x35; break;
    case SDL_SCANCODE_CAPSLOCK:     *vk = 0x14; *hw = 0x3A; break;
    case SDL_SCANCODE_LSHIFT:       *vk = 0x10; *hw = 0x2A; break;
    case SDL_SCANCODE_RSHIFT:       *vk = 0x10; *hw = 0x36; break;
    case SDL_SCANCODE_LCTRL:        *vk = 0x11; *hw = 0x1D; break;
    case SDL_SCANCODE_RCTRL:        *vk = 0x11; *hw = 0x1D; *ext = 1; break;
    case SDL_SCANCODE_LALT:         *vk = 0x12; *hw = 0x38; break;
    case SDL_SCANCODE_RALT:         *vk = 0x12; *hw = 0x38; *ext = 1; break;
    case SDL_SCANCODE_UP:           *vk = 0x26; *hw = 0x48; *ext = 1; break;
    case SDL_SCANCODE_DOWN:         *vk = 0x28; *hw = 0x50; *ext = 1; break;
    case SDL_SCANCODE_LEFT:         *vk = 0x25; *hw = 0x4B; *ext = 1; break;
    case SDL_SCANCODE_RIGHT:        *vk = 0x27; *hw = 0x4D; *ext = 1; break;
    case SDL_SCANCODE_INSERT:       *vk = 0x2D; *hw = 0x52; *ext = 1; break;
    case SDL_SCANCODE_DELETE:       *vk = 0x2E; *hw = 0x53; *ext = 1; break;
    case SDL_SCANCODE_HOME:         *vk = 0x24; *hw = 0x47; *ext = 1; break;
    case SDL_SCANCODE_END:          *vk = 0x23; *hw = 0x4F; *ext = 1; break;
    case SDL_SCANCODE_PAGEUP:       *vk = 0x21; *hw = 0x49; *ext = 1; break;
    case SDL_SCANCODE_PAGEDOWN:     *vk = 0x22; *hw = 0x51; *ext = 1; break;
    default: break;
    }
}

void isaac_native_poll_events(void) {
    if (!g_sdl_inited) return;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_EVENT_QUIT:
            g_quit_requested = 1;
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP: {
            if (ev.key.repeat) break;
            if (ev.key.mod & SDL_KMOD_GUI) {
                if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.scancode == SDL_SCANCODE_F) {
                    if (ev.key.mod & SDL_KMOD_ALT) isaac_mac_toggle_fill_screen();
                    else isaac_mac_toggle_fullscreen();
                }
                break;
            }
            if (ev.key.scancode == SDL_SCANCODE_F1 &&
                !(ev.key.mod & (SDL_KMOD_GUI | SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT))) {
                if (ev.type == SDL_EVENT_KEY_DOWN) isaac_mac_toggle_metal_hud();
                break;
            }
            uint32_t vk = 0, hw = 0; int ext = 0;
            map_sdl_scancode(ev.key.scancode, &vk, &hw, &ext);
            if (vk) isaac_input_key(vk, hw, ext, ev.type == SDL_EVENT_KEY_DOWN);
            break;
        }
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            sync_drawable_size();
            break;
        case SDL_EVENT_WINDOW_MOUSE_ENTER:
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            isaac_mac_sync_cursor();
            break;
        case SDL_EVENT_MOUSE_MOTION: {
            extern void isaac_win_client_size(uint32_t *w, uint32_t *h);
            int lw = 0, lh = 0;
            SDL_GetWindowSize(g_sdl_win, &lw, &lh);
            int32_t mx = (int32_t)ev.motion.x, my = (int32_t)ev.motion.y;
            if (lw > 0 && lh > 0) {
                int32_t vx = 0, vy = 0; uint32_t vw = 960u, vh = 540u;
                isaac_native_scale_viewport(&vx, &vy, &vw, &vh);
                uint32_t cw = 960u, ch = 540u;
                isaac_win_client_size(&cw, &ch);
                if (g_last_surf_w > 0 && g_last_surf_h > 0 && vw > 0 && vh > 0) {
                    double sx = (double)lw / (double)g_last_surf_w;
                    double sy = (double)lh / (double)g_last_surf_h;
                    double lx = (double)vx * sx;
                    double lw_vp = (double)vw * sx;
                    double ly_top = (double)(g_last_surf_h - (vy + (int32_t)vh)) * sy;
                    double lh_vp = (double)vh * sy;
                    mx = (int32_t)(((double)ev.motion.x - lx) * (double)cw / lw_vp);
                    my = (int32_t)(((double)ev.motion.y - ly_top) * (double)ch / lh_vp);
                    if (getenv("ISAAC_LOG_VP")) {
                        static int mdbg = 0;
                        if (mdbg < 10) {
                            ++mdbg;
                            isaac_log("[isaac][mouse] ev=(%.1f,%.1f) win=(%d,%d) surf=(%d,%d) vp=(%d,%d,%u,%u) cli=(%u,%u) -> (%d,%d)",
                                      ev.motion.x, ev.motion.y, lw, lh, g_last_surf_w, g_last_surf_h,
                                      vx, vy, vw, vh, cw, ch, mx, my);
                        }
                    }
                }
            }
            isaac_input_mouse_move(mx, my);
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (ev.button.button == SDL_BUTTON_LEFT || ev.button.button == SDL_BUTTON_RIGHT) {
                isaac_input_mouse_button(ev.button.button == SDL_BUTTON_RIGHT ? 1 : 0,
                                         ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
            }
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
        case SDL_EVENT_GAMEPAD_REMOVED:
            refresh_gamepads();
            break;
        default:
            break;
        }
    }
    isaac_mac_poll();
}

int isaac_native_xinput_state(int slot, uint8_t *out) {
    if (slot < 0 || slot >= 4) return 0;
    if (!g_pads[slot]) refresh_gamepads();
    SDL_Gamepad *gp = g_pads[slot];
    if (!gp || !SDL_GamepadConnected(gp)) return 0;

    uint16_t btns = 0;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP))       btns |= 0x0001u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_DOWN))     btns |= 0x0002u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_LEFT))     btns |= 0x0004u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))    btns |= 0x0008u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_START))         btns |= 0x0010u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK))          btns |= 0x0020u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_STICK))    btns |= 0x0040u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_STICK))   btns |= 0x0080u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) btns |= 0x0100u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER))btns |= 0x0200u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_SOUTH))         btns |= 0x1000u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_EAST))          btns |= 0x2000u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_WEST))          btns |= 0x4000u;
    if (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_NORTH))         btns |= 0x8000u;

    uint8_t lt = (uint8_t)((uint32_t)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
    uint8_t rt = (uint8_t)((uint32_t)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);
    int16_t lx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
    int32_t raw_ly = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
    int16_t ly = (int16_t)(raw_ly == -32768 ? 32767 : -raw_ly);
    int16_t rx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX);
    int32_t raw_ry = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY);
    int16_t ry = (int16_t)(raw_ry == -32768 ? 32767 : -raw_ry);

    static uint32_t pkt;
    ++pkt;
    memcpy(out + 0, &pkt, 4);
    memcpy(out + 4, &btns, 2);
    out[6] = lt;
    out[7] = rt;
    memcpy(out + 8, &lx, 2);
    memcpy(out + 10, &ly, 2);
    memcpy(out + 12, &rx, 2);
    memcpy(out + 14, &ry, 2);
    return 1;
}

void isaac_native_xinput_rumble(int slot, int left, int right) {
    if (slot < 0 || slot >= 4 || !g_pads[slot]) return;
    SDL_RumbleGamepad(g_pads[slot], (uint16_t)left, (uint16_t)right, 250);
}

/* ------------------------------------------------------------------ main -- */

int main(int argc, char **argv) {
    resolve_dirs();
    isaac_mac_early_init(g_app_support_dir);
    if (!native_mem_init()) return 1;
    native_fs_init();
    isaac_time_set_mode(1); /* wall clock */

    isaac_boot_opts opts = {
        .apply_relocations = 0,
        .run_tls_callbacks = 1,
        .run_initterms = 1,
        .verbose = 1,
    };
    if (!isaac_boot_init(&opts)) {
        fprintf(stderr, "FATAL: isaac_boot_init failed\n");
        return 1;
    }
    int rc = isaac_boot_call_main(argc, argv);
    isaac_stub_report();

    for (int s = 0; s < 4; ++s) {
        if (g_pads[s]) { SDL_CloseGamepad(g_pads[s]); g_pads[s] = NULL; }
    }
    if (g_audio_dev) { SDL_CloseAudioDevice(g_audio_dev); g_audio_dev = 0; }
    if (g_egl_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_egl_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_egl_dpy, g_egl_ctx);
        if (g_egl_surf != EGL_NO_SURFACE) eglDestroySurface(g_egl_dpy, g_egl_surf);
        eglTerminate(g_egl_dpy);
    }
    if (g_metal_view) SDL_Metal_DestroyView(g_metal_view);
    isaac_mac_shutdown();
    if (g_sdl_win) SDL_DestroyWindow(g_sdl_win);
    if (g_sdl_inited) SDL_Quit();
    return rc;
}

#endif /* ISAAC_NATIVE */
