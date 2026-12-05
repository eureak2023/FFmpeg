/*
 * AMD FidelityFX Super Resolution 1.0 (EASU + RCAS) display path for ffplay.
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

#ifndef FFTOOLS_FFPLAY_FSR_H
#define FFTOOLS_FFPLAY_FSR_H

#include <SDL.h>

/*
 * FSR runs as two raw OpenGL fragment passes (EASU upscale, RCAS sharpen)
 * interleaved with an SDL_Renderer that must use the "opengl" backend.
 * The decoded frame is first converted to RGB at native size by SDL itself
 * (render-target copy), so every pixel format ffplay can display flows
 * through the FSR path unchanged.
 */

/* Probe the renderer and build the GL pipeline. Returns 0 on success,
 * a negative value if FSR is unavailable (non-GL renderer, old GL, ...). */
int  fsr_init(SDL_Renderer *renderer);

/* Raise the OS timer resolution so short sleeps in the refresh loop are
 * accurate (Windows: timeBeginPeriod(1)); call once at startup. */
void fsr_timer_init(void);

/* Sleep with sub-millisecond accuracy (high-resolution waitable timer on
 * Windows, av_usleep elsewhere). Main-thread only. */
void fsr_precise_sleep(int64_t usec);

/* Drop the process console when it is ours alone (double-click launch),
 * so no empty terminal window shows behind the video. */
void fsr_detach_console(void);

/* Register (1) or remove (0) current-user .mp4/.mkv file associations
 * pointing at this executable. Windows only; returns 0 on success. */
int  fsr_register_associations(int install);

/* Draw vid_texture upscaled into rect through EASU+RCAS.
 * Returns 1 if the frame was drawn, 0 if the caller must draw the stock
 * way (FSR unavailable, or no upscaling needed for this rect). */
int  fsr_draw(SDL_Renderer *renderer, SDL_Texture *vid_texture,
              int frame_width, int frame_height,
              const SDL_Rect *rect, int flip_v, float sharpness);

int  fsr_available(void);

/* Enable/disable the RCAS denoise term (reduces sharpening of noise and
 * film grain). Safe to call any time from the main thread. */
void fsr_set_denoise(SDL_Renderer *renderer, int enable);

/* Exposure of the HDR10 -> SDR tone map, as a 0..2 factor:
 *   0   BT.2446-A by the book - the signal is referred to the content peak,
 *       which is faithful but lands well below a studio SDR grade;
 *   1   diffuse white (203 nits, BT.2408) is exposed to SDR white, i.e. the
 *       brightness an SDR release of the same title would show (default);
 *   >1  brighter still.
 * Highlights roll off instead of clipping, so raising it trades highlight
 * separation for midtone brightness. No effect on SDR sources. Takes effect
 * on the next frame; safe to call from the main thread at any time. */
void fsr_set_hdr_brightness(float level);
/* Nonzero while the displayed stream is being tone-mapped from HDR10. */
int  fsr_hdr_active(void);

/* Colour intensity as a factor: 1 leaves the picture alone, 0 is
 * greyscale, 2 is twice as colourful. Luma-preserving, so it moves colour
 * without moving brightness, and it rides along in the shaders that
 * already write the final pixel - no pass of its own. Display side only,
 * like the rest of this file: the decoded frame is never touched. Takes
 * effect on the next frame; safe to call from the main thread any time. */
void  fsr_set_saturation(float v);
float fsr_saturation(void);

/* Zero-copy display of AV_PIX_FMT_D3D11 hardware frames: the decoded NV12
 * texture is converted to RGBA by the D3D11 VideoProcessor on the GPU and
 * shared into GL via WGL_NV_DX_interop2, then flows through the FSR passes
 * (or a passthrough blit when FSR is off/bypassed). Returns 1 if the frame
 * was drawn, 0 if the caller must fall back to copy-back display. */
struct AVFrame;
int  fsr_hw_draw(SDL_Renderer *renderer, struct AVFrame *frame,
                 const SDL_Rect *rect, int fsr_on, float sharpness);
/* Nonzero once zero-copy interop is known to be unusable; decoder threads
 * should then copy hardware frames back to system memory. */
int  fsr_hw_interop_failed(void);

/* DXGI adapter index matching the GL context's GPU (so the D3D11 decode
 * device can be created on the same adapter), or -1 if unknown. */
int  fsr_d3d11_adapter_index(void);

/* Nonzero if the D3D11 device inside hw_device_ctx can hardware-decode
 * codec_id. Only AV1 is actually probed (its native hw decoder has no
 * software fallback); all other codecs return 1. Used to avoid swapping to a
 * hardware-only decoder on a GPU that cannot decode the codec. */
struct AVBufferRef;
int  fsr_d3d11_supports_codec(struct AVBufferRef *hw_device_ctx, int codec_id);

/* Frame generation: draw an interpolated midpoint frame between two
 * consecutive D3D11 hardware frames using NVIDIA hardware optical flow.
 * Returns 1 if the frame was drawn (present it), 0 otherwise. */
int  fsr_fg_draw(SDL_Renderer *renderer, struct AVFrame *prev, struct AVFrame *next,
                 const SDL_Rect *rect, int fsr_on, float sharpness, float phase);
/* Precompute the optical flow for a frame pair (cached, cheap to repeat);
 * call while waiting for a presentation slot so fsr_fg_draw is fast. */
int  fsr_fg_prepare(SDL_Renderer *renderer, struct AVFrame *prev, struct AVFrame *next);
int  fsr_fg_available(void);

/* DLSS frame generation: the NGX generator replaces the optical-flow warp,
 * on the same flow field. Needs what DLSS-NR needs plus nvngx_dlssg.dll, and
 * only produces the midpoint of a pair, so a multiplier above 2x still uses
 * the warp for the other phases. fsr_fg_nv_possible() reports whether it is
 * worth offering at all; fsr_fg_nv_active() whether it is actually running. */
void fsr_fg_nv_set(int on);
int  fsr_fg_nv_active(void);
int  fsr_fg_nv_possible(void);
void fsr_fg_nv_reset(void);

/* RIFE frame generation: a learned per-pixel alternative to the block-grid
 * optical flow, used in place of the warp while it is on and the frame is
 * small enough to fit the time budget (see ffplay_rife.h). fsr_rife_active()
 * reports whether it is both requested and actually usable. */
void fsr_rife_set(int on);
/* Nonzero if a source of this size will actually be interpolated by RIFE
 * rather than the flow warp (requested, available, and small enough). */
int  fsr_rife_active(int w, int h);
/* Create the Vulkan device. Call BEFORE SDL_CreateRenderer: bringing ncnn's
 * Vulkan device up after the SDL OpenGL renderer exists corrupts the renderer
 * and the next SDL_CreateTexture() crashes. Returns 0 if RIFE is usable. */
int  fsr_rife_boot(void);

/* Load driver libraries and create the CUDA context; call at startup,
 * before decoding begins (device probing races with active decode). */
int  fsr_fg_boot(void);

/* DLSS 5 neural rendering: NVIDIA's detail-synthesis model run over each
 * decoded frame before it reaches the display path, which is what a
 * low-bitrate source needs - it puts texture back rather than sharpening what
 * survived. Needs an RTX 50 series GPU, the D3D11 zero-copy path, and
 * nvngx_dlssnr.dll beside the executable; without any of those it reports
 * inactive and nothing else changes. See ffplay_ngx.c.
 *
 * fsr_nr_set() takes -1 (auto: on at or below ~1080p), 0 (off) or 1 (on
 * regardless of size). fsr_nr_active() reports whether it is actually
 * running. */
void  fsr_nr_set(int on);
int   fsr_nr_setting(void);
int   fsr_nr_active(void);
/* How far the frame moves toward the model's answer, 0 to 1.5; 0.6 by
 * default. Above ~1 the synthesised grain starts to show. */
void  fsr_nr_set_strength(float v);
float fsr_nr_strength(void);
/* 0 keeps the source hue and takes only the model's brightness verdict (the
 * default, and what keeps a film's grade intact); 1 lets the model's own
 * colour through. */
void  fsr_nr_set_colour(float v);
float fsr_nr_colour(void);
/* Drop the model's temporal history: seek, stream change, discontinuity. */
void  fsr_nr_reset(void);

/* NVIDIA RTX Video Super Resolution, run by the D3D11 VideoProcessor that
 * already does our colour conversion - so it costs one driver call on the
 * existing zero-copy path rather than a pass of its own. When on, the
 * processor renders the frame at 2x and the FSR passes take it from there;
 * EASU then only has whatever is left between 2x and the window.
 *
 * On by default. Only sources up to 1080p are eligible: above that the pass
 * is refused outright, since the source already carries the detail and the
 * slot textures would have to grow to 8K.
 *
 * fsr_vsr_set() takes 0 (off) or 1 (on). fsr_vsr_active() reports whether the
 * driver actually accepted it - it needs an RTX card and a recent driver, and
 * says so once if not. fsr_vsr_scale() is the factor in use, 1 when the pass
 * is not running.
 *
 * fsr_vsr_set_scale() asks for 2x, 3x or 4x. What a source actually gets is
 * capped so the processor never outputs more than 4K, which leaves a small
 * source free to take the whole factor and settles 1080p at 2x by itself. */
void  fsr_vsr_set(int on);
void  fsr_vsr_set_scale(int scale);
int   fsr_vsr_setting(void);
int   fsr_vsr_active(void);
int   fsr_vsr_scale(void);

/* Small on-screen toast (built-in bitmap font, uppercase letters only).
 * Shown top-left for ~1.8s with a fade-out; draw it right before
 * SDL_RenderPresent(). fsr_toast_draw()/fsr_toast_active() return whether
 * the toast is still live (callers use this to force refreshes). */
/* 360 viewer for dual-fisheye footage (two circles side by side in a 2:1
 * frame, the raw output of a Samsung Gear 360 and friends). The sphere is
 * sampled straight from the decoded frame by a shader - nothing is stitched
 * to an intermediate equirectangular picture. */
void  fsr_sphere_set(int on);
/* How the source frame lays the sphere out. All three are 2:1 frames, so the
 * shape cannot tell them apart and the layout has to be chosen - see the 360
 * viewer notes in ffplay_fsr.c. */
#define FSR_VR_DFISHEYE 0    /* two fisheye circles, a Gear 360            */
#define FSR_VR_SBS180   1    /* two 180x180 equirect eyes, left one shown  */
#define FSR_VR_EQUI360  2    /* one 2:1 equirect panorama                  */
#define FSR_VR_PROJ_N   3

int   fsr_sphere_setting(void);
int   fsr_sphere_active(void);
int   fsr_sphere_fits(int w, int h);      /* frame can carry a sphere (2:1) */
int   fsr_sphere_proj(void);
void  fsr_sphere_set_proj(int proj);
const char *fsr_sphere_proj_name(int proj);
void  fsr_sphere_look(float dyaw, float dpitch);  /* radians, relative */
void  fsr_sphere_zoom(int steps);
void  fsr_sphere_reset(void);
float fsr_sphere_fov_deg(void);
float fsr_sphere_yaw_deg(void);
float fsr_sphere_pitch_deg(void);

void fsr_toast_show(SDL_Renderer *renderer, const char *text);
int  fsr_toast_draw(SDL_Renderer *renderer);
int  fsr_toast_active(void);

/* Persistent top-right HUD (FPS display). NULL/empty text hides it. */
void fsr_hud_set(SDL_Renderer *renderer, const char *text);
int  fsr_hud_draw(SDL_Renderer *renderer);

/* Persistent top-left HUD (lada status). NULL/empty text hides it. */
void fsr_hud_left_set(SDL_Renderer *renderer, const char *text);
int  fsr_hud_left_draw(SDL_Renderer *renderer);

/* Bottom edge of the left HUD's plate as of the last draw, so the media info
 * block can start under it; 0 when that HUD is not up. */
int  fsr_hud_left_bottom(void);

/* Name of the GPU the display path runs on, for the info overlay. The D3D11
 * adapter description once the zero-copy path is up, the GL renderer string
 * before that; never NULL. */
const char *fsr_gpu_name(void);

/* Album-art "now playing" visualizer for audio-only playback (a port of
 * WinVibe's LPPlayerView): an animated rainbow-blob background with the cover
 * art laid flat and a vinyl LP spinning out from behind it. Drawn with the
 * plain SDL_Renderer, so it works on any backend.
 *
 * fsr_album_set_cover() feeds the cover pixels once (BGRA byte order, i.e.
 * AV_PIX_FMT_BGRA); with no cover a blank record still spins. fsr_album_draw()
 * renders one frame (playing = advance the spin, 0 = frozen while paused).
 * fsr_album_reset() drops the current cover/disc when a new file loads. */
void fsr_album_set_cover(SDL_Renderer *renderer, const uint8_t *bgra, int w, int h);
void fsr_album_draw(SDL_Renderer *renderer, int playing);
void fsr_album_reset(void);
/* Install a generated placeholder cover (gradient + music note) when the file
 * has no embedded art, so a real image shows instead of a blank disc. No-op
 * once any cover is present. */
void fsr_album_ensure_default(SDL_Renderer *renderer);

/* Bottom FFT-spectrum bar visualizer (a port of WinVibe's LineBarVisualizer2):
 * a horizontally-mirrored rainbow bar spectrum with a triangle-wave centre
 * line, drawn as a band across the bottom over the album view. Feed the newest
 * mono samples in [-1,1] each frame (nsamp must be >= the internal FFT size);
 * playing = 0 lets the bars decay while paused. fsr_vis_reset() clears the bar
 * state on a new file. */
void fsr_vis_draw(SDL_Renderer *renderer, const float *mono, int nsamp, int playing);
void fsr_vis_reset(void);

/* 8x8 bitmap for a pixel-font character (uppercase letters, digits,
 * ':', '/', '.'), or NULL for characters rendered as blanks. */
const uint8_t *fsr_glyph(char c);

/* Single-instance support (Windows). fsr_single_instance_begin() creates the
 * named mutex and returns 1 for the first (primary) instance, 0 if another is
 * already running. A secondary instance hands its file to the primary with
 * fsr_single_instance_forward(path) (WM_COPYDATA) and then exits. The primary
 * calls fsr_single_instance_setup(window) once its window exists (tags the
 * window and installs the message hook), and polls fsr_single_instance_take_
 * path() from the event loop for an incoming path (av_malloc'd, caller frees),
 * or NULL. Non-Windows builds are single-instance no-ops. */
int   fsr_single_instance_begin(void);
int   fsr_single_instance_forward(const char *path);
void  fsr_single_instance_setup(SDL_Window *window);
char *fsr_single_instance_take_path(void);

/* Return an av_malloc'd path to the next (dir=+1) or previous (dir=-1)
 * playable media file in the same directory as cur_path, sorted
 * case-insensitively by name and wrapping around at the ends. NULL if there
 * is no other media file or on error. Used by the PgUp/PgDn playlist hotkeys.
 * Non-Windows builds return NULL. */
char *fsr_sibling_media_path(const char *cur_path, int dir);

/* Delete the (already-closed) file at utf8_path, returning 0 on success.
 * Anything named after it goes too - .nfo, .jpg and the numbered
 * screenshots _1.jpg to _20.jpg - in either of the two usual spellings
 * (movie.nfo and movie.mp4.nfo). Permanent - none of it goes to
 * the Recycle Bin - and silent: the Delete hotkey asks nothing first, so
 * there is no prompt on either side of it. Non-Windows builds are
 * no-ops. */
int   fsr_delete_file(const char *utf8_path);

/* Lift a modal dialog above a fullscreen (topmost) player window. The call
 * that shows such a dialog blocks, so a helper thread does it: call begin()
 * with the owner HWND before the blocking call and end() with its return value
 * right after. Both tolerate NULL. Non-Windows builds are no-ops. */
void *fsr_raise_modal_begin(void *owner_hwnd);
void  fsr_raise_modal_end(void *handle);

/* Destroy GL programs and intermediate textures. Call before the renderer
 * is destroyed. */
void fsr_uninit(void);

#endif /* FFTOOLS_FFPLAY_FSR_H */
