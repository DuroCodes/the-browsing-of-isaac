/* host_native_mac.m -- macOS Cocoa menu & notch/top-bar fullscreen support. */
#import <Cocoa/Cocoa.h>
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void isaac_gl_invalidate_viewport(void);
extern void isaac_discord_init(void);
extern void isaac_discord_poll(int enabled);
extern void isaac_discord_shutdown(void);
extern int  isaac_win_is_in_game(void);
extern void isaac_win_sync_hud_offset(int crop_active, float want_val);
extern float isaac_native_crop_hud_offset(void);

@interface IsaacViewDelegate : NSObject
- (void)toggleFullscreen:(id)sender;
- (void)toggleCoverTopBar:(id)sender;
- (void)selectAspectMode:(id)sender;
- (void)toggleMetalHud:(id)sender;
- (void)toggleDiscordRpc:(id)sender;
@end

static SDL_Window *g_sdl_win;
static int g_fullscreen;
static int g_cover_top_bar = 1; /* cover notch / top bar area by default */
static int g_aspect_mode;       /* 0 = 16:9 fit, 1 = crop-to-fill, 2 = stretch, 3 = fill menus + stretch game */
static int g_metal_hud = 1;     /* enable Apple Metal Performance HUD by default */
static int g_discord_rpc = 1;   /* broadcast Discord Rich Presence over IPC */
static int g_saved_frame_valid;
static NSRect g_saved_frame;
static char g_prefs_path[1024];

static NSMenuItem *g_mi_fullscreen;
static NSMenuItem *g_mi_top_bar;
static NSMenuItem *g_mi_fit;
static NSMenuItem *g_mi_crop;
static NSMenuItem *g_mi_stretch;
static NSMenuItem *g_mi_auto;
static NSMenuItem *g_mi_metal_hud;
static NSMenuItem *g_mi_discord;
static IsaacViewDelegate *g_delegate;
static id g_fn_f_monitor;
static NSMutableArray *g_cursor_observers;
static int g_want_cursor_visible = 1;
static int g_cocoa_cursor_hidden;
static int g_in_cocoa_menu;

static void remove_system_fullscreen_menu_items(NSMenu *menu) {
    if (!menu) return;
    for (NSInteger i = [menu numberOfItems] - 1; i >= 0; --i) {
        NSMenuItem *item = [menu itemAtIndex:i];
        if ([item action] == @selector(toggleFullScreen:)) {
            [menu removeItemAtIndex:i];
        } else if ([item hasSubmenu]) {
            remove_system_fullscreen_menu_items([item submenu]);
        }
    }
}

static void prefs_save(void) {
    if (!g_prefs_path[0] || getenv("ISAAC_MAX_FRAMES")) return;
    FILE *f = fopen(g_prefs_path, "w");
    if (!f) return;
    fprintf(f, "fullscreen=%d\ncover_top_bar=%d\naspect_mode=%d\nmetal_hud=%d\ndiscord_rpc=%d\n",
            g_fullscreen, g_cover_top_bar, g_aspect_mode, g_metal_hud, g_discord_rpc);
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
        else if (sscanf(line, "aspect_mode=%d", &v) == 1) g_aspect_mode = (v >= 0 && v <= 3) ? v : 0;
        else if (sscanf(line, "metal_hud=%d", &v) == 1) g_metal_hud = (v != 0);
        else if (sscanf(line, "discord_rpc=%d", &v) == 1) g_discord_rpc = (v != 0);
    }
    fclose(f);
}

static void sync_menu_states(void) {
    if (g_mi_fullscreen) [g_mi_fullscreen setState:g_fullscreen ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_top_bar)    [g_mi_top_bar setState:g_cover_top_bar ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_fit)        [g_mi_fit setState:(g_aspect_mode == 0) ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_crop)       [g_mi_crop setState:(g_aspect_mode == 1) ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_stretch)    [g_mi_stretch setState:(g_aspect_mode == 2) ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_auto)       [g_mi_auto setState:(g_aspect_mode == 3) ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_metal_hud)  [g_mi_metal_hud setState:g_metal_hud ? NSControlStateValueOn : NSControlStateValueOff];
    if (g_mi_discord)    [g_mi_discord setState:g_discord_rpc ? NSControlStateValueOn : NSControlStateValueOff];
}

static NSWindow *get_nswin(void) {
    if (!g_sdl_win) return nil;
    return (__bridge NSWindow *)SDL_GetPointerProperty(
        SDL_GetWindowProperties(g_sdl_win),
        SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, NULL);
}

static void sync_cocoa_cursor(void) {
    int should_hide = 0;
    if (!g_want_cursor_visible && !g_in_cocoa_menu && g_sdl_win && [NSApp isActive]) {
        NSWindow *nsw = get_nswin();
        int has_focus = nsw && ([nsw isKeyWindow] || (SDL_GetWindowFlags(g_sdl_win) & SDL_WINDOW_INPUT_FOCUS) != 0);
        if (nsw && [nsw isVisible] && has_focus) {
            NSPoint pt = [NSEvent mouseLocation];
            NSView *cv = [nsw contentView];
            NSRect cr = cv ? [nsw convertRectToScreen:[cv bounds]] : [nsw contentLayoutRect];
            if (g_fullscreen && g_cover_top_bar) {
                should_hide = (pt.x >= NSMinX(cr) && pt.x <= NSMaxX(cr) &&
                               pt.y >= NSMinY(cr) && pt.y <= NSMaxY(cr));
            } else {
                should_hide = NSPointInRect(pt, cr) ? 1 : 0;
            }
        }
    }
    if (should_hide && !g_cocoa_cursor_hidden) {
        [NSCursor hide];
        g_cocoa_cursor_hidden = 1;
    } else if (!should_hide && g_cocoa_cursor_hidden) {
        [NSCursor unhide];
        g_cocoa_cursor_hidden = 0;
    }
}

void isaac_mac_set_cursor_visible(int visible) {
    g_want_cursor_visible = visible ? 1 : 0;
    sync_cocoa_cursor();
}

void isaac_mac_sync_cursor(void) {
    sync_cocoa_cursor();
}

static void apply_fullscreen_state(void) {
    NSWindow *nsw = get_nswin();
    if (!nsw || !g_sdl_win) return;

    /* Never touch AppKit styleMask while a native Spaces fullscreen mask is active. */
    if (([nsw styleMask] & NSWindowStyleMaskFullScreen) != 0) {
        [nsw toggleFullScreen:nil];
        return;
    }

    [nsw setCollectionBehavior:NSWindowCollectionBehaviorFullScreenNone];

    if (g_fullscreen) {
        if (!g_saved_frame_valid && ([nsw styleMask] & NSWindowStyleMaskTitled)) {
            g_saved_frame = nsw.frame;
            g_saved_frame_valid = 1;
        }
        SDL_SetWindowAspectRatio(g_sdl_win, 0.0f, 0.0f);
        NSScreen *scr = nsw.screen ?: [NSScreen mainScreen];
        NSRect sf = scr.frame;
        NSRect targetFrame = sf;
        NSApplicationPresentationOptions pres = NSApplicationPresentationAutoHideDock;
        if (g_cover_top_bar) {
            pres |= NSApplicationPresentationAutoHideMenuBar;
        } else {
            NSRect vf = scr.visibleFrame;
            CGFloat top = NSMaxY(vf);
            CGFloat h = top - NSMinY(sf);
            if (h > 100.0) targetFrame = NSMakeRect(sf.origin.x, sf.origin.y, sf.size.width, h);
        }
        SDL_SetWindowResizable(g_sdl_win, false);
        SDL_SetWindowBordered(g_sdl_win, false);
        [nsw setStyleMask:NSWindowStyleMaskBorderless];
        [nsw setHasShadow:NO];
        [nsw setOpaque:YES];
        [nsw setBackgroundColor:[NSColor blackColor]];
        [NSApp setPresentationOptions:pres];
        [nsw setFrame:targetFrame display:YES];
        SDL_SyncWindow(g_sdl_win);
    } else {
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
        isaac_discord_init();
    SDL_SetWindowAspectRatio(g_sdl_win, 16.0f / 9.0f, 16.0f / 9.0f);
        SDL_SyncWindow(g_sdl_win);
    }
    isaac_gl_invalidate_viewport();
    if ([nsw contentView]) [nsw invalidateCursorRectsForView:[nsw contentView]];
    sync_cocoa_cursor();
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
- (void)selectAspectMode:(id)sender {
    NSInteger mode = [sender isKindOfClass:[NSMenuItem class]] ? [(NSMenuItem *)sender tag] : ((g_aspect_mode + 1) % 4);
    g_aspect_mode = (mode >= 0 && mode <= 3) ? (int)mode : 0;
    isaac_gl_invalidate_viewport();
    int eff = (g_aspect_mode == 3) ? (isaac_win_is_in_game() ? 2 : 1) : g_aspect_mode;
    isaac_win_sync_hud_offset(eff == 1 && isaac_win_is_in_game(), isaac_native_crop_hud_offset());
    sync_menu_states();
    prefs_save();
}
- (void)toggleMetalHud:(id)sender {
    (void)sender;
    g_metal_hud = !g_metal_hud;
    sync_menu_states();
    prefs_save();
}
- (void)toggleDiscordRpc:(id)sender {
    (void)sender;
    g_discord_rpc = !g_discord_rpc;
    isaac_discord_poll(g_discord_rpc);
    sync_menu_states();
    prefs_save();
}
@end

static NSMenuItem *add_aspect_item(NSMenu *menu, NSString *title, NSInteger tag) {
    NSMenuItem *mi = [[NSMenuItem alloc] initWithTitle:title
                                                action:@selector(selectAspectMode:)
                                         keyEquivalent:@""];
    [mi setTag:tag];
    [mi setTarget:g_delegate];
    [menu addItem:mi];
    return mi;
}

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

    [viewMenu addItem:[NSMenuItem separatorItem]];

    g_mi_fit     = add_aspect_item(viewMenu, @"Aspect Fit: 16:9 (Unstretched, Full HUD)", 0);
    g_mi_crop    = add_aspect_item(viewMenu, @"Aspect Fill: Crop to Screen (Unstretched)", 1);
    g_mi_stretch = add_aspect_item(viewMenu, @"Stretch to Screen", 2);
    g_mi_auto    = add_aspect_item(viewMenu, @"Auto: Aspect Fill (Menus) / Stretch (In-Game) (Cmd+Opt+F Cycles)", 3);

    [viewMenu addItem:[NSMenuItem separatorItem]];

    g_mi_metal_hud = [[NSMenuItem alloc] initWithTitle:@"Metal Performance HUD (Next Launch)"
                                                action:@selector(toggleMetalHud:)
                                         keyEquivalent:@""];
    [g_mi_metal_hud setTarget:g_delegate];
    [viewMenu addItem:g_mi_metal_hud];

    g_mi_discord = [[NSMenuItem alloc] initWithTitle:@"Discord Rich Presence"
                                              action:@selector(toggleDiscordRpc:)
                                       keyEquivalent:@""];
    [g_mi_discord setTarget:g_delegate];
    [viewMenu addItem:g_mi_discord];

    NSInteger insertAt = ([mainMenu numberOfItems] > 1) ? 1 : [mainMenu numberOfItems];
    [mainMenu insertItem:viewTop atIndex:insertAt];
    remove_system_fullscreen_menu_items(mainMenu);
    sync_menu_states();
}

void isaac_mac_early_init(const char *prefs_dir) {
    /* Disable macOS Spaces / Fn+F native fullscreen so only Borderless / 'f' is used. */
    SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0");
    [[NSUserDefaults standardUserDefaults] setBool:NO forKey:@"NSFullScreenMenuItemEverywhere"];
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
    NSWindow *nsw = get_nswin();
    if (nsw) {
        [nsw setCollectionBehavior:NSWindowCollectionBehaviorFullScreenNone];
    }
    if (!g_cursor_observers) {
        g_cursor_observers = [[NSMutableArray alloc] init];
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        [g_cursor_observers addObject:[nc addObserverForName:NSApplicationDidResignActiveNotification
                                                      object:NSApp queue:nil
                                                  usingBlock:^(NSNotification *n) { (void)n; sync_cocoa_cursor(); }]];
        [g_cursor_observers addObject:[nc addObserverForName:NSApplicationDidBecomeActiveNotification
                                                      object:NSApp queue:nil
                                                  usingBlock:^(NSNotification *n) { (void)n; sync_cocoa_cursor(); }]];
        [g_cursor_observers addObject:[nc addObserverForName:NSMenuDidBeginTrackingNotification
                                                      object:nil queue:nil
                                                  usingBlock:^(NSNotification *n) { (void)n; g_in_cocoa_menu = 1; sync_cocoa_cursor(); }]];
        [g_cursor_observers addObject:[nc addObserverForName:NSMenuDidEndTrackingNotification
                                                      object:nil queue:nil
                                                  usingBlock:^(NSNotification *n) { (void)n; g_in_cocoa_menu = 0; sync_cocoa_cursor(); }]];
        if (nsw) {
            [g_cursor_observers addObject:[nc addObserverForName:NSWindowDidResignKeyNotification
                                                          object:nsw queue:nil
                                                      usingBlock:^(NSNotification *n) { (void)n; sync_cocoa_cursor(); }]];
            [g_cursor_observers addObject:[nc addObserverForName:NSWindowDidBecomeKeyNotification
                                                          object:nsw queue:nil
                                                      usingBlock:^(NSNotification *n) { (void)n; sync_cocoa_cursor(); }]];
        }
    }
    if (!g_fn_f_monitor) {
        g_fn_f_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
                                                               handler:^NSEvent *(NSEvent *ev) {
            NSEventModifierFlags mods = [ev modifierFlags];
            if ((mods & NSEventModifierFlagFunction) &&
                !(mods & (NSEventModifierFlagCommand | NSEventModifierFlagControl | NSEventModifierFlagOption))) {
                NSString *ch = [[ev charactersIgnoringModifiers] lowercaseString];
                if ([ch isEqualToString:@"f"]) return nil;
            }
            return ev;
        }];
    }
    isaac_discord_init();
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
    [g_delegate selectAspectMode:nil];
}

int isaac_mac_is_fullscreen(void) { return g_fullscreen; }
int isaac_mac_fill_screen(void) {
    if (g_aspect_mode == 3) return isaac_win_is_in_game() ? 2 : 1;
    return g_aspect_mode;
}

void isaac_mac_poll(void) {
    static int last_eff = -1;
    isaac_discord_poll(g_discord_rpc);
    int in_game = isaac_win_is_in_game();
    int eff = (g_aspect_mode == 3) ? (in_game ? 2 : 1) : g_aspect_mode;
    if (eff != last_eff) {
        last_eff = eff;
        isaac_gl_invalidate_viewport();
    }
    isaac_win_sync_hud_offset(eff == 1 && in_game, isaac_native_crop_hud_offset());
    sync_cocoa_cursor();
}

void isaac_mac_shutdown(void) {
    g_want_cursor_visible = 1;
    g_in_cocoa_menu = 0;
    sync_cocoa_cursor();
    if (g_cursor_observers) {
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        for (id obs in g_cursor_observers) [nc removeObserver:obs];
        [g_cursor_observers removeAllObjects];
        g_cursor_observers = nil;
    }
    isaac_win_sync_hud_offset(0, 1.0f);
    isaac_discord_shutdown();
    if (g_fn_f_monitor) {
        [NSEvent removeMonitor:g_fn_f_monitor];
        g_fn_f_monitor = nil;
    }
    [NSApp setPresentationOptions:NSApplicationPresentationDefault];
}
