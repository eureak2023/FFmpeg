/*
 * On-screen player controls (seek bar + control bar) for ffplay.
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#ifndef FFTOOLS_FFPLAY_UI_H
#define FFTOOLS_FFPLAY_UI_H

#include <SDL.h>

/*
 * A PotPlayer-style overlay: a seek bar row and a control bar docked to the
 * bottom of the window. Shown on mouse activity, auto-hidden after a short
 * idle period. The module keeps all hover/drag/visibility state internally;
 * the caller feeds it mouse events and draws it right before presenting.
 */

/* Actions returned by ui_handle_event(). Nonzero means the event was
 * consumed and must not reach ffplay's default mouse handling. */
enum {
    UI_ACT_NONE = 0,      /* not consumed */
    UI_ACT_CONSUMED,      /* consumed, nothing further to do */
    UI_ACT_TOGGLE_PAUSE,
    UI_ACT_STOP,          /* seek to start + pause */
    UI_ACT_SEEK_BACK,     /* seek backward (short jump) */
    UI_ACT_SEEK_FWD,      /* seek forward (short jump) */
    UI_ACT_SEEK_FRAC,     /* seek to *seek_frac of the duration */
    UI_ACT_MINIMIZE,
    UI_ACT_MAXIMIZE,      /* toggle maximize/restore */
    UI_ACT_CLOSE,
    UI_ACT_SET_VOLUME,    /* set volume to *seek_frac (0..1) */
    UI_ACT_OPEN,          /* open-file button pressed */
};

void ui_init(SDL_Renderer *renderer);

/* Attach the window: enables the title bar (uppercased basename of title),
 * grab-anywhere window dragging and resize borders for borderless mode. */
void ui_set_window(SDL_Window *window, const char *title);

/* Feed a mouse event (motion/button); win_w/win_h are the current window
 * size. Returns a UI_ACT_* value; for UI_ACT_SEEK_FRAC the target position
 * fraction (0..1) is stored in *seek_frac. */
int  ui_handle_event(const SDL_Event *event, int win_w, int win_h,
                     double *seek_frac);

/* Draw the overlay (no-op while hidden). pos/dur in seconds,
 * volume 0..1. */
void ui_draw(SDL_Renderer *renderer, int win_w, int win_h,
             double pos, double dur, int paused, double volume);

/* Stream info badges shown at the right of the control bar. hw is the
 * highlighted decode badge ("H/W"), hdr the dynamic-range badge ("SDR",
 * "HDR10", "HLG", "DV" — tinted unless it is "SDR"), the rest are boxed
 * labels; NULL keeps a slot unchanged. Callable from the stream-open
 * thread (textures are built lazily on the render thread). */
void ui_set_badges(const char *hw, const char *vcodec, const char *hdr,
                   const char *acodec, const char *chans);

/* Chapter start positions as 0..1 fractions of the duration. */
void ui_set_chapters(const double *fracs, int n);

/* Keep the overlay visible (counts as user activity); used by the
 * idle "no file loaded" screen. */
void ui_ping(void);

/* Native "open media file" dialog (blocks). Returns an av_strdup'ed
 * UTF-8 path, or NULL if cancelled/unavailable. */
char *ui_open_file_dialog(void);

/* Audio tracks offered by the "소리 선택" submenu. name[] holds the UTF-8
 * display labels, cur is the index of the track being played (-1 if none).
 * A list with fewer than two entries hides the submenu, since there is
 * nothing to choose between. */
#define UI_MAX_ATRACKS 32
typedef struct UIAudioTracks {
    int  nb;
    int  cur;
    char name[UI_MAX_ATRACKS][96];
} UIAudioTracks;

/* Right-click context menu (blocks until dismissed). The fsr/nr/fg/lada/
 * jasna/dlss flags set the checkmarks on the video-effects submenu;
 * fg_mult (2/3/4) checks the
 * matching "FG 프레임 생성 배수" item; sub_on checks the "자막 보이기" item;
 * atracks (may be NULL) fills the audio-track submenu. Returns the chosen
 * UI_MENU_* command, or UI_MENU_ATRACK_BASE + i when audio track i was picked,
 * or 0 if dismissed. Main thread only.
 *
 * on_idle (may be NULL) is called ~every 15ms while the menu is open so
 * the caller can keep presenting video frames — the menu runs a modal
 * message loop that would otherwise freeze playback. */
enum { UI_MENU_OPEN = 1, UI_MENU_CLOSE, UI_MENU_FSR, UI_MENU_NR, UI_MENU_FG,
       UI_MENU_LADA, UI_MENU_JASNA,
       UI_MENU_AOUT_ORIG, UI_MENU_AOUT_STEREO, UI_MENU_AOUT_SURROUND,
       UI_MENU_SCALE_FIT, UI_MENU_SCALE_FILL, UI_MENU_SCALE_STRETCH,
       UI_MENU_SUB_SHOW,
       UI_MENU_FGMULT_2X, UI_MENU_FGMULT_3X, UI_MENU_FGMULT_4X,
       UI_MENU_DLSSNR,
       /* everything else the hotkeys reach, so none of them has to be
        * remembered: the player maps each of these back to its own key. */
       UI_MENU_SHARP_UP, UI_MENU_SHARP_DOWN,
       UI_MENU_FG_FLOW, UI_MENU_FG_RIFE, UI_MENU_FG_DLSS, UI_MENU_FG_DEBUG,
       UI_MENU_VSR, UI_MENU_VSR_2X, UI_MENU_VSR_3X, UI_MENU_VSR_4X,
       UI_MENU_VR360, UI_MENU_VR360_RESET,
       UI_MENU_VR_DFISH, UI_MENU_VR_SBS180, UI_MENU_VR_EQUI360,
       UI_MENU_COLOUR_UP, UI_MENU_COLOUR_DOWN,
       UI_MENU_HDR_UP, UI_MENU_HDR_DOWN,
       UI_MENU_WIN_50, UI_MENU_WIN_100, UI_MENU_WIN_150, UI_MENU_WIN_200,
       UI_MENU_FULLSCREEN, UI_MENU_VIS, UI_MENU_STATUS, UI_MENU_SUB_NEXT,
       UI_MENU_FILE_PREV, UI_MENU_FILE_NEXT, UI_MENU_FILE_DELETE,
       /* audio track i is UI_MENU_ATRACK_BASE + i */
       UI_MENU_ATRACK_BASE = 100 };

/* What the menu shows: which items are ticked, which are greyed, and the
 * figures printed beside the ones that step through a range. It is a struct
 * rather than a parameter list because the menu now mirrors every option the
 * hotkeys reach, and that list only ever grows. */
typedef struct UIMenuState {
    int fsr, nr, fg, fg_mult, fg_rife, fg_debug;
    int fg_dlss;        /* DLSS-G is the chosen frame-generation engine */
    int fg_dlss_ok;     /* ... and it could actually run here */
    int lada, jasna, dlss;
    int vsr, vsr_scale;           /* vsr: the setting; vsr_scale: 2, 3 or 4 */
    int vr360, vr360_ok;          /* on; and whether this frame can take it */
    int vr_proj;                  /* FSR_VR_* source layout                 */
    int vis, status;
    int aout_mode, scale_mode, sub_on;
    int sharp_pct, colour_pct;    /* shown in the item's own label */
    int hdr_pct, hdr_active;      /* hdr_active greys the HDR items out */
    int fullscreen;
    const UIAudioTracks *atracks;
} UIMenuState;
int  ui_context_menu(const UIMenuState *st,
                     void (*on_idle)(void *), void *idle_ctx);

/* Text subtitles (SRT/SMI/ASS), rendered bottom-center with the system
 * font. Events may be added from decode threads; drawing and clearing
 * happen on the render thread. Times in seconds. */
void ui_sub_add(double start, double end, const char *text);

/* Rasterize UTF-8 text (newlines allowed) with the same system font the
 * subtitles use, at px_h pixels tall. The caller owns the texture. NULL on
 * failure, so callers can fall back to the built-in pixel font. */
SDL_Texture *ui_render_text(SDL_Renderer *r, const char *utf8, int px_h,
                            int *out_w, int *out_h);
void ui_sub_add_ass(double start, double end, const char *ass);
void ui_sub_clear(void);
void ui_sub_draw(SDL_Renderer *renderer, int win_w, int win_h, double now);

/* Returns 1 once whenever visibility or hover changed since the last draw,
 * so a paused player knows to redraw. Poll from the refresh loop. */
int  ui_wants_refresh(void);

/* Returns 1 while a grab-anywhere window move is in progress (the user is
 * dragging the borderless window). Used to freeze playback during the drag so
 * the lada restored-frame stream can't desync from the master clock. */
int  ui_window_dragging(void);

/* Give up a window drag that was armed by a press in the video area. The 360
 * viewer calls this when it decides the same drag is a look-around instead:
 * the press has already been seen by the time that is known. */
void ui_cancel_window_drag(void);

void ui_uninit(void);

/* Media info overlay (the TAB block in the top-left corner). ffplay.c builds
 * the text - one "Label: value" per line, leading spaces indent - and these
 * lay it out. ui_info_draw() returns the height it occupied, or 0. */
void ui_info_set(SDL_Renderer *r, const char *text);
int  ui_info_draw(SDL_Renderer *r, int top);

#endif /* FFTOOLS_FFPLAY_UI_H */
