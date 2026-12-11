/* host_native_mac.m -- macOS Cocoa menu & notch/top-bar fullscreen support. */
#import <Cocoa/Cocoa.h>
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void isaac_gl_invalidate_viewport(void);

@interface IsaacViewDelegate : NSObject
- (void)toggleFullscreen:(id)sender;
- (void)toggleCoverTopBar:(id)sender;
- (void)toggleFillScreen:(id)sender;
- (void)toggleMetalHud:(id)sender;
@end

static SDL_Window *g_sdl_win;
static int g_fullscreen;
static int g_cover_top_bar = 1; /* cover notch / top bar area by default */
static int g_fill_screen;       /* 0 = 16:9 aspect-fit, 1 = stretch to screen */
static int g_metal_hud = 1;     /* enable Apple Metal Performance HUD by default */
static int g_saved_frame_valid;
static NSRect g_saved_frame;
static char g_prefs_path[1024];

static NSMenuItem *g_mi_fullscreen;
static NSMenuItem *g_mi_top_bar;
static NSMenuItem *g_mi_fill;
static NSMenuItem *g_mi_metal_hud;
static IsaacViewDelegate *g_delegate;

static void prefs_save(void) {
    if (!g_prefs_path[0]) return;
    FILE *f = fopen(g_prefs_path, "w");
    if (!f) return;
    fprintf(f, "fullscreen=%d\ncover_top_bar=%d\nfill_screen=%d\nmetal_hud=%d\n",
            g_fullscreen, g_cover_top_bar, g_fill_screen, g_metal_hud);
    fclose(f);
}

static void prefs_load(void) {
    if (!g_prefs_path[0]) return;
    FILE *f = fopen(g_prefs_path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        int v = 0;
        if (sscanf(line, "fullscreen=%d", &v) == 1) g_fullscreen = (v != 0);
        else if (sscanf(line, "cover_top_bar=%d", &v) == 1) g_cover_top_bar = (v != 0);
        else if (sscanf(line, "fill_screen=%d", &v) == 1) g_fill_screen = (v != 0);
        else if (sscanf(line, "metal_hud=%d", &v) == 1) g_metal_hud = (v != 0);
    }
    fclose(f);
}

static void sync_menu_states(void) {
    if (g_mi_fullscreen) [g_mi_fullscreen setState:g_fullscreen ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_top_bar)    [g_mi_top_bar setState:g_cover_top_bar ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_fill)       [g_mi_fill setState:g_fill_screen ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_metal_hud)  [g_mi_metal_hud setState:g_metal_hud ? NSControlStateValueOn : NSControlStateValueOff];
}

static NSWindow *get_nswin(void) {
    if (!g_sdl_win) return nil;
    return (__bridge NSWindow *)SDL_GetPointerProperty(
        SDL_GetWindowProperties(g_sdl_win),
        SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, NULL);
}

static void apply_fullscreen_state(void) {
    NSWindow *nsw = get_nswin();
    if (!nsw || !g_sdl_win) return;

    SDL_WindowFlags flags = SDL_GetWindowFlags(g_sdl_win);
    int spaces_active = (flags & SDL_WINDOW_FULLSCREEN) != 0;

    if (g_fullscreen) {
        if (!g_saved_frame_valid && !spaces_active) {
            g_saved_frame = nsw.frame;
            g_saved_frame_valid = 1;
        }
        SDL_SetWindowAspectRatio(g_sdl_win, 0.0f, 0.0f);
        if (g_cover_top_bar) {
            if (spaces_active) SDL_SetWindowFullscreen(g_sdl_win, false);
            NSScreen *scr = nsw.screen ?: [NSScreen mainScreen];
            NSRect sf = scr.frame;
            SDL_SetWindowResizable(g_sdl_win, false);
            SDL_SetWindowBordered(g_sdl_win, false);
            [nsw setStyleMask:NSWindowStyleMaskBorderless];
            [nsw setHasShadow:NO];
            [nsw setOpaque:YES];
            [nsw setBackgroundColor:[NSColor blackColor]];
            [NSApp setPresentationOptions:NSApplicationPresentationAutoHideMenuBar | NSApplicationPresentationAutoHideDock];
            [nsw setFrame:sf display:YES];
            SDL_SyncWindow(g_sdl_win);
        } else {
            [NSApp setPresentationOptions:NSApplicationPresentationDefault];
            [nsw setHasShadow:YES];
            SDL_SetWindowBordered(g_sdl_win, true);
            SDL_SetWindowResizable(g_sdl_win, true);
            SDL_SetWindowFullscreen(g_sdl_win, true);
            SDL_SyncWindow(g_sdl_win);
        }
    } else {
        if (spaces_active) SDL_SetWindowFullscreen(g_sdl_win, false);
        [NSApp setPresentationOptions:NSApplicationPresentationDefault];
        [nsw setHasShadow:YES];
        SDL_SetWindowBordered(g_sdl_win, true);
        SDL_SetWindowResizable(g_sdl_win, true);
        if (g_saved_frame_valid) {
            [nsw setFrame:g_saved_frame display:YES];
        } else {
            SDL_SetWindowSize(g_sdl_win, 960, 540);
            SDL_SetWindowPosition(g_sdl_win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        }
        SDL_SetWindowAspectRatio(g_sdl_win, 16.0f / 9.0f, 16.0f / 9.0f);
        SDL_SyncWindow(g_sdl_win);
    }
    isaac_gl_invalidate_viewport();
    sync_menu_states();
    prefs_save();
}

@implementation IsaacViewDelegate
- (void)toggleFullscreen:(id)sender {
    (void)sender;
    g_fullscreen = !g_fullscreen;
    apply_fullscreen_state();
}
- (void)toggleCoverTopBar:(id)sender {
    (void)sender;
    g_cover_top_bar = !g_cover_top_bar;
    if (g_fullscreen) apply_fullscreen_state();
    else { sync_menu_states(); prefs_save(); }
}
- (void)toggleFillScreen:(id)sender {
    (void)sender;
    g_fill_screen = !g_fill_screen;
    isaac_gl_invalidate_viewport();
    sync_menu_states();
    prefs_save();
}
- (void)toggleMetalHud:(id)sender {
    (void)sender;
    g_metal_hud = !g_metal_hud;
    sync_menu_states();
    prefs_save();
}
@end

static void setup_view_menu(void) {
    NSMenu *mainMenu = [NSApp mainMenu];
    if (!mainMenu) return;
    g_delegate = [[IsaacViewDelegate alloc] init];

    NSMenuItem *viewTop = [[NSMenuItem alloc] initWithTitle:@"View" action:nil keyEquivalent:@""];
    NSMenu *viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
    [viewTop setSubmenu:viewMenu];

    g_mi_fullscreen = [[NSMenuItem alloc] initWithTitle:@"Fullscreen (Cmd+F)"
                                                 action:@selector(toggleFullscreen:)
                                          keyEquivalent:@""];
    [g_mi_fullscreen setTarget:g_delegate];
    [viewMenu addItem:g_mi_fullscreen];

    g_mi_top_bar = [[NSMenuItem alloc] initWithTitle:@"Include Top Bar / Notch in Fullscreen (Cmd+Shift+F)"
                                              action:@selector(toggleCoverTopBar:)
                                       keyEquivalent:@""];
    [g_mi_top_bar setTarget:g_delegate];
    [viewMenu addItem:g_mi_top_bar];

    g_mi_fill = [[NSMenuItem alloc] initWithTitle:@"Fill Screen (Stretch Past 16:9) (Cmd+Opt+F)"
                                           action:@selector(toggleFillScreen:)
                                    keyEquivalent:@""];
    [g_mi_fill setTarget:g_delegate];
    [viewMenu addItem:g_mi_fill];

    [viewMenu addItem:[NSMenuItem separatorItem]];

    g_mi_metal_hud = [[NSMenuItem alloc] initWithTitle:@"Metal Performance HUD (Next Launch)"
                                                action:@selector(toggleMetalHud:)
                                         keyEquivalent:@""];
    [g_mi_metal_hud setTarget:g_delegate];
    [viewMenu addItem:g_mi_metal_hud];

    NSInteger insertAt = ([mainMenu numberOfItems] > 1) ? 1 : [mainMenu numberOfItems];
    [mainMenu insertItem:viewTop atIndex:insertAt];
    sync_menu_states();
}

void isaac_mac_early_init(const char *prefs_dir) {
    if (prefs_dir && prefs_dir[0])
        snprintf(g_prefs_path, sizeof g_prefs_path, "%s/mac_prefs.ini", prefs_dir);
    prefs_load();
    if (!getenv("MTL_HUD_ENABLED")) {
        setenv("MTL_HUD_ENABLED", g_metal_hud ? "1" : "0", 1);
    } else {
        g_metal_hud = atoi(getenv("MTL_HUD_ENABLED")) != 0;
    }
}

void isaac_mac_init(SDL_Window *win, const char *prefs_dir) {
    g_sdl_win = win;
    if (prefs_dir && prefs_dir[0])
        snprintf(g_prefs_path, sizeof g_prefs_path, "%s/mac_prefs.ini", prefs_dir);
    prefs_load();
    setup_view_menu();
    SDL_SetWindowAspectRatio(g_sdl_win, 16.0f / 9.0f, 16.0f / 9.0f);
    if (g_fullscreen && !getenv("ISAAC_MAX_FRAMES")) {
        apply_fullscreen_state();
    } else {
        g_fullscreen = 0;
        sync_menu_states();
    }
}

void isaac_mac_set_fullscreen(int on) {
    int want = on ? 1 : 0;
    if (g_fullscreen == want) return;
    g_fullscreen = want;
    apply_fullscreen_state();
}

void isaac_mac_toggle_fullscreen(void) { isaac_mac_set_fullscreen(!g_fullscreen); }

void isaac_mac_toggle_cover_top_bar(void) {
    [g_delegate toggleCoverTopBar:nil];
}

void isaac_mac_toggle_fill_screen(void) {
    [g_delegate toggleFillScreen:nil];
}

int isaac_mac_is_fullscreen(void) { return g_fullscreen; }
int isaac_mac_fill_screen(void)   { return g_fill_screen; }

void isaac_mac_shutdown(void) {
    [NSApp setPresentationOptions:NSApplicationPresentationDefault];
}
