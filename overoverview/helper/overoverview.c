// OverOverview's renderer: one full-output layer surface showing every Umbriel workspace as a row of live windows.
//
// It stays hidden and idle until the compositor's overview is toggled twice in quick succession, or until
// `overoverview send toggle`. The compositor's IPC socket is the only source of truth: a drop just sends actions, and
// the next snapshot moves things to where they really ended up.
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <cJSON.h>
#include <cairo.h>
#include <errno.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <librsvg/rsvg.h>
#include <linux/input-event-codes.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <xkbcommon/xkbcommon.h>

#include "cursor-shape-v1.h"
#include "ext-background-effect-v1.h"
#include "ext-foreign-toplevel-list-v1.h"
#include "ext-image-capture-source-v1.h"
#include "ext-image-copy-capture-v1.h"
#include "layout.h"
#include "linux-dmabuf-v1.h"
#include "umbriel-capture-scale-v1.h"
#include "viewporter.h"
#include "wlr-layer-shell-unstable-v1.h"

#define OMEGA 20.0      // zoom and slide speed
#define OMEGA_FADE 45.0 // cross-fade and hover speed
#define ROW_GAP 0.1     // Umbriel's kPreviewRowGapFraction
#define TAKE_OVER 0.07   // seconds to fade over Umbriel's overview before leaving it behind
// ponytail: seconds Umbriel's own slide below takes to finish, for springs near omega 22; read its [animation] if others show
#define SETTLE 0.45
#define DRAG_THRESHOLD 8.0
#define MARGIN 24.0
#define XR24 0x34325258 // DRM_FORMAT_XRGB8888

typedef struct Cap Cap;

typedef struct {
  GLuint tex;
  int w, h; // in pixels
} Tag;

typedef struct {
  char id[128];
  cairo_surface_t *icon;
} App;

typedef struct {
  char id[64], name[64], output[64], focused_window[64];
  int index, windows;
  bool active, focused, scrolling, alive;
  bool spare;  // empty and without a name of its own, like the one a dynamic list ends in
  double w, h; // logical size of its output
  Spring x, y, s, hover;
  Rect cell, row; // on the map: its share of the screen, and its tiles relative to the viewport's origin
  Tag label;
  int place, tiles; // its position among the workspaces, and how many windows it shows
} Ws;

typedef struct {
  char id[64], ws_id[64], title[256];
  Ws *ws;
  int column, app;
  bool floating, fullscreen, focused, alive; // focused: the one its workspace gives the focus to
  Spring x, y, w, h, hover; // relative to the workspace viewport
  Spring dx, dy;            // how far its place on the map is from there
  Tag tag;
  double tag_max; // the width the tag was made for, or -1 to make it again
} Win;

typedef struct {
  char name[64];
  double x, y, w, h, scale;
  Rect usable; // what the bar leaves free, relative to the output
} Out;

// A picture of a window. The compositor draws straight into the texture, or into `data` where it cannot.
typedef struct {
  struct wl_buffer *wl;
  GLuint tex;
  void *data;
  uint32_t w, h, format;
} Buf;

struct Cap {
  struct wl_list link;
  struct ext_foreign_toplevel_handle_v1 *handle;
  struct umbriel_capture_scale_v1 *scale;
  struct ext_image_copy_capture_session_v1 *session;
  struct ext_image_copy_capture_frame_v1 *frame;
  Buf bufs[2]; // one to show while the other is drawn into
  int front;   // the one to show, or -1
  char id[64];
  uint32_t want_w, want_h, want_format; // what the session asks for
  uint64_t modifiers[32];               // GPU memory layouts it can draw into
  int n_modifiers;
  bool has_format, constrained;
  int failures;
};

typedef struct {
  struct wl_list link;
  char connector[64], path[1024];
  GLuint tex;
  double aspect;
} Wallpaper;

typedef struct {
  struct wl_list link;
  struct wl_output *output;
  uint32_t global;
  char name[64];
} WlOut;

typedef enum { VIEW_DESKTOP, VIEW_OVERVIEW, VIEW_MAP } View;
typedef enum { OUTSIDE_LAST, OUTSIDE_EMPTY, OUTSIDE_STAY } Outside;
typedef struct {
  float r, g, b, a;
} Color;

// Options
static Outside opt_outside = OUTSIDE_LAST;
static bool opt_grid; // otherwise one vertical column, like Umbriel's own workspaces
static double opt_double_tap = 0.5, opt_padding = 16, opt_corner, opt_speed = 1;
static bool opt_numbers = true, opt_titles = true, opt_icons = true, opt_edges = true;
static const char *opt_font = "sans-serif";

// Wayland
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct xkb_context *xkb;
static struct xkb_state *xkb_state;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wp_viewporter *viewporter;
static struct wp_cursor_shape_manager_v1 *cursor_manager;
static struct wp_cursor_shape_device_v1 *cursor_device;
static struct ext_foreign_toplevel_list_v1 *toplevel_list;
static struct ext_foreign_toplevel_image_capture_source_manager_v1 *source_manager;
static struct ext_image_copy_capture_manager_v1 *copy_manager;
static struct umbriel_capture_scale_manager_v1 *scale_manager;
static struct zwp_linux_dmabuf_v1 *dmabuf;
static struct ext_background_effect_manager_v1 *effect_manager;
static struct wl_list caps, wallpapers, wl_outs;
static uint32_t pointer_serial;

// The surface. It outlives the map, because surfaces of one layer stack in the order they were made in, and it has to
// stay below the bar.
static struct wl_surface *surface;
static struct ext_background_effect_surface_v1 *effect;
static bool shown, configured, above_all, raise_bar, restack_bar;
static struct zwlr_layer_surface_v1 *layer_surface;
static struct wp_viewport *viewport;
static struct wl_egl_window *egl_window;
static struct wl_callback *frame_callback, *unmapping;
static EGLSurface egl_surface;
static int sw, sh; // logical size
static Out screen; // the output it is on
static PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC export_query;
static PFNEGLEXPORTDMABUFIMAGEMESAPROC export_image;

// Rendering
static EGLDisplay egl_display;
static EGLConfig egl_config;
static EGLContext egl_context;
static EGLSurface egl_idle; // keeps the context current while hidden
static GLuint program;
static struct {
  GLint res, rect, quad, uv, color, use_tex, radius, border, soft, alpha;
} loc;

// Theme, from Umbriel's `theme` event
static Color col_accent = {.48f, .64f, 1, 1}, col_border = {.16f, .16f, .2f, 1}, col_text = {.91f, .91f, .92f, 1},
             col_bg = {.08f, .08f, .1f, 1}, col_tint = {0, 0, 0, .5f};
static double corner = 10;
static bool overview_blur = true;

// Model
static Ws *spaces[MAX_CELLS];
static Win *wins[256];
static Out outs[16];
static App apps[128];
static int n_spaces, n_wins, n_outs, n_apps;

// State
static View view;
static bool leaving, taking_over, drawn, dirty, warm; // taking_over: drawn exactly on top of Umbriel's overview
static Ws *anchor; // the workspace the desktop and overview views are centered on
static Spring fade;   // the finished picture
static Spring chrome; // from the desktop's arrangement (0) to the map's (1)
static Spring tint;   // from the bare desktop (0) to the overview's dimmed background (1)
static double last_draw, first_drawn, first_draw_deadline, warm_until, left_at;
static double overview_zoom = 0.5;
static bool overview_open, overview_known, overview_awaited; // awaited: a change of ours that is not reported yet
static double overview_changed_at, overview_from; // when the overview last turned around, and from what progress
static double first_tap; // when the overview was toggled in a way that could begin a double tap, or 0
static char last_window[64], last_space[64];
static struct {
  char window[64], ws[64];
  int slot;
  double since;
} pending; // a window that was dropped, and where it should turn up

// Pointer
static double px, py, press_x, press_y, grab_x, grab_y;
static bool pressed, dragging, has_keys; // has_keys: the keyboard is ours
static Win *press_win, *hover_win;
static Ws *press_ws, *hover_ws;

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

// Umbriel's own overview progress at a time, so the map's first frame continues from the picture on screen.
// ponytail: assumes a spring near omega 22; read animation.overview from the config if other curves visibly jump
static double overview_at(double t) {
  return overview_from + (overview_open - overview_from) * overview_progress(fmax(0, t - overview_changed_at));
}

static void overview_turned(bool open) {
  double t = now();
  overview_from = overview_at(t), overview_changed_at = t;
  overview_known = true, overview_open = open;
}

static void die(const char *what) {
  fprintf(stderr, "fatal: %s\n", what);
  exit(1);
}

static void copy_str(char *dst, size_t size, const char *src) { snprintf(dst, size, "%s", src ? src : ""); }

static void request_draw(void);
static void ask_shell(const char *what);
static void relayout(void);
static void leave(View to, Ws *ws);
static void hide(void);
static void close_surface(void);

// -: compositor IPC

static int ipc_connect(void) {
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  const char *path = getenv("UMBRIEL_SOCKET");
  if (path && *path)
    copy_str(addr.sun_path, sizeof addr.sun_path, path);
  else
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s/umbriel-%s.sock", getenv("XDG_RUNTIME_DIR"), getenv("WAYLAND_DISPLAY"));
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// Sends one request and waits for the line that answers it.
static bool ask(const char *request, char *reply, size_t size) {
  int fd = ipc_connect();
  if (fd < 0) return false;
  struct timeval timeout = {.tv_usec = 500000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
  size_t len = strlen(request), used = 0;
  ssize_t got = write(fd, request, len) == (ssize_t)len;
  while (got > 0 && !memchr(reply, '\n', used) && used + 1 < size)
    if ((got = read(fd, reply + used, size - used - 1)) > 0) used += got;
  close(fd);
  reply[used] = 0;
  return used;
}

// Runs one action and waits for its reply, so a sequence of actions applies in order. `fields` is raw JSON.
static bool act(const char *action, const char *fields) {
  char request[512], reply[1024];
  snprintf(request, sizeof request, "{\"cmd\":\"action\",\"action\":\"%s\"%s%s}\n", action, *fields ? "," : "", fields);
  if (!ask(request, reply, sizeof reply)) return false;
  bool ok = !strncmp(reply, "{\"ok\"", 5);
  if (!ok) fprintf(stderr, "overoverview: %s: %s", action, reply);
  return ok;
}

// Notes the change itself, so that the events about it are not taken for taps.
static void set_overview(bool open) {
  bool change = open != overview_open;
  if (!act(open ? "overview-open" : "overview-close", "")) return;
  overview_awaited |= change;
  overview_turned(open);
}

static void act_window(const char *action, const char *id) {
  char fields[128];
  snprintf(fields, sizeof fields, "\"window\":\"%s\"", id);
  act(action, fields);
}

static void act_workspace(const char *action, const Ws *ws) {
  char fields[128];
  snprintf(fields, sizeof fields, "\"workspace\":%d,\"output\":\"%s\"", ws->index, ws->output);
  act(action, fields);
}

static void act_times(const char *forward, const char *back, int n) {
  for (; n > 0; n--) act(forward, "");
  for (; n < 0; n++) act(back, "");
}

// -: model

static const char *js(const cJSON *o, const char *key) {
  const char *s = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, key));
  return s ? s : "";
}
static double jnum(const cJSON *o, const char *key) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
  return cJSON_IsNumber(v) ? v->valuedouble : 0;
}
static bool jb(const cJSON *o, const char *key) { return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, key)); }

static Ws *find_ws(const char *id) {
  for (int i = 0; i < n_spaces; i++)
    if (!strcmp(spaces[i]->id, id)) return spaces[i];
  return NULL;
}
static Win *find_win(const char *id) {
  for (int i = 0; *id && i < n_wins; i++)
    if (!strcmp(wins[i]->id, id)) return wins[i];
  return NULL;
}
static Out *find_out(const char *name) {
  for (int i = 0; i < n_outs; i++)
    if (!strcmp(outs[i].name, name)) return &outs[i];
  return NULL;
}
static Cap *find_cap(const char *id) {
  Cap *c;
  wl_list_for_each(c, &caps, link) if (!strcmp(c->id, id)) return c;
  return NULL;
}
static Ws *active_ws(void) {
  Ws *found = NULL;
  for (int i = 0; i < n_spaces; i++) {
    if (spaces[i]->focused) return spaces[i];
    if (spaces[i]->active && !found) found = spaces[i];
  }
  return found ? found : n_spaces ? spaces[0] : NULL;
}

static void draw_text(cairo_t *cr, PangoLayout *text, double x, double y, Color c) {
  cairo_set_source_rgba(cr, c.r, c.g, c.b, c.a);
  cairo_move_to(cr, x, y);
  pango_cairo_show_layout(cr, text);
}

// Writes `text` into a texture, at most `max` wide: bare and bold, or in a pill behind an icon. No room, no texture.
static void render_tag(Tag *tag, const char *text, cairo_surface_t *icon, bool pill, double max) {
  double k = screen.scale > 0 ? screen.scale : 1, pad = pill ? 9 * k : 1, height = 26 * k, size = icon ? 18 * k : 0, x = pad;
  static cairo_t *probe;
  if (!probe) {
    cairo_surface_t *nothing = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    probe = cairo_create(nothing);
    cairo_surface_destroy(nothing);
  }
  glDeleteTextures(1, &tag->tex);
  tag->tex = 0, max *= k;
  PangoLayout *layout = pango_cairo_create_layout(probe);
  PangoFontDescription *font = pango_font_description_from_string(opt_font);
  pango_font_description_set_absolute_size(font, (pill ? 13 : 15) * k * PANGO_SCALE);
  if (!pill) pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
  pango_layout_set_font_description(layout, font);
  pango_layout_set_single_paragraph_mode(layout, TRUE);
  pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
  pango_layout_set_text(layout, text, -1);
  int tw = 0, th = 0;
  double room = max - 2 * pad - (icon ? size + 7 * k : 0);
  if (*text && room >= 24 * k) {
    pango_layout_get_pixel_size(layout, &tw, &th);
    if (tw > room) pango_layout_set_width(layout, room * PANGO_SCALE), pango_layout_get_pixel_size(layout, &tw, &th);
  }
  tag->w = ceil(2 * pad + size + tw + (icon && tw ? 7 * k : 0)), tag->h = pill ? ceil(height) : th + 2;
  if ((icon || tw) && tag->w <= max) {
    cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tag->w, tag->h);
    cairo_t *cr = cairo_create(image);
    if (pill) {
      double rad = tag->h / 2.0;
      cairo_arc(cr, rad, rad, rad, M_PI / 2, M_PI * 1.5), cairo_arc(cr, tag->w - rad, rad, rad, -M_PI / 2, M_PI / 2);
      cairo_set_source_rgba(cr, col_bg.r, col_bg.g, col_bg.b, .88);
      cairo_fill(cr);
    }
    if (icon) {
      double z = size / cairo_image_surface_get_width(icon);
      cairo_save(cr);
      cairo_translate(cr, x, (tag->h - size) / 2), cairo_scale(cr, z, z);
      cairo_set_source_surface(cr, icon, 0, 0);
      cairo_paint(cr);
      cairo_restore(cr);
      x += size + 7 * k;
    }
    if (tw) draw_text(cr, layout, x, (tag->h - th) / 2.0, col_text);
    cairo_destroy(cr);
    cairo_surface_flush(image);
    glGenTextures(1, &tag->tex);
    glBindTexture(GL_TEXTURE_2D, tag->tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tag->w, tag->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, cairo_image_surface_get_data(image));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE); // cairo stores BGRA
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
    cairo_surface_destroy(image);
  }
  pango_font_description_free(font);
  g_object_unref(layout);
}

static void render_label(Ws *ws) {
  if (opt_numbers) render_tag(&ws->label, ws->name, NULL, false, 160);
}

static void rerender(void) { // after a change of theme or scale
  for (int i = 0; i < n_spaces; i++) render_label(spaces[i]);
  for (int i = 0; i < n_wins; i++) wins[i]->tag_max = -1;
}

// The shell knows the icon themes, so the plugin's service answers these lines with `send icon N PATH`.
static int find_app(const char *id) {
  for (int i = 0; i < n_apps; i++)
    if (!strcmp(apps[i].id, id)) return i;
  if (n_apps == 128 || !*id) return -1;
  copy_str(apps[n_apps].id, sizeof apps[0].id, id);
  if (opt_icons) printf("icon %d %s\n", n_apps, id), fflush(stdout);
  return n_apps++;
}

static void set_icon(int app, const char *path) {
  if (app < 0 || app >= n_apps) return;
  int size = 64;
  cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
  RsvgHandle *svg = rsvg_handle_new_from_file(path, NULL);
  if (svg) {
    cairo_t *cr = cairo_create(image);
    rsvg_handle_render_document(svg, cr, &(RsvgRectangle){0, 0, size, size}, NULL);
    cairo_destroy(cr);
    g_object_unref(svg);
  } else {
    GdkPixbuf *file = gdk_pixbuf_new_from_file_at_scale(path, size, size, FALSE, NULL), *pb = file ? gdk_pixbuf_add_alpha(file, FALSE, 0, 0, 0) : NULL;
    for (int y = 0; pb && y < size; y++) {
      const guchar *from = gdk_pixbuf_get_pixels(pb) + y * gdk_pixbuf_get_rowstride(pb);
      uint32_t *to = (uint32_t *)(cairo_image_surface_get_data(image) + y * cairo_image_surface_get_stride(image));
      for (int x = 0; x < size; x++, from += 4) {
        uint32_t a = from[3];
        to[x] = a << 24 | from[0] * a / 255 << 16 | from[1] * a / 255 << 8 | from[2] * a / 255;
      }
    }
    if (pb) g_object_unref(pb);
    if (file) g_object_unref(file);
    cairo_surface_mark_dirty(image);
    if (!pb) cairo_surface_destroy(image), image = NULL;
  }
  if (apps[app].icon) cairo_surface_destroy(apps[app].icon);
  apps[app].icon = image;
  for (int i = 0; i < n_wins; i++)
    if (wins[i]->app == app) wins[i]->tag_max = -1;
}

static void parse_outputs(const cJSON *data) {
  const cJSON *o;
  n_outs = 0;
  cJSON_ArrayForEach(o, data) {
    if (!jb(o, "enabled") || n_outs == 16) continue;
    const cJSON *pos = cJSON_GetObjectItem(o, "position"), *size = cJSON_GetObjectItem(o, "logical_size"),
                *area = cJSON_GetObjectItem(o, "usable_area");
    Out *out = &outs[n_outs++];
    copy_str(out->name, sizeof out->name, js(o, "name"));
    out->x = jnum(pos, "x"), out->y = jnum(pos, "y"), out->scale = jnum(o, "scale");
    out->w = jnum(size, "width"), out->h = jnum(size, "height");
    out->usable = (Rect){jnum(area, "x") - out->x, jnum(area, "y") - out->y, jnum(area, "width"), jnum(area, "height")};
    if (!strcmp(out->name, screen.name)) screen = *out;
  }
}

static Rect win_rect(const Win *w);

// Moves a window to where it is on screen right now, from where it can glide to its place.
static void put_window(Win *w, Rect r) {
  double s = w->ws->s.x;
  w->x.x = (r.x - w->ws->x.x) / s - w->dx.x, w->y.x = (r.y - w->ws->y.x) / s - w->dy.x;
  w->w.x = r.w / s, w->h.x = r.h / s;
}

// Hooks windows to their workspaces, keeping a window where it is on screen when it changes workspace.
static void link_windows(void) {
  for (int i = 0; i < n_spaces; i++) {
    const Out *out = find_out(spaces[i]->output);
    if (out) spaces[i]->w = out->w, spaces[i]->h = out->h;
  }
  for (int i = 0; i < n_wins; i++) {
    Win *w = wins[i];
    Ws *to = find_ws(w->ws_id);
    if (!to || to == w->ws) continue;
    Rect r = w->ws ? win_rect(w) : (Rect){0};
    bool moved = w->ws;
    w->ws = to;
    if (moved) put_window(w, r);
  }
}

static void parse_spaces(const cJSON *data) {
  const cJSON *o;
  Ws *next[MAX_CELLS];
  int n = 0;
  for (int i = 0; i < n_spaces; i++) spaces[i]->alive = false;
  cJSON_ArrayForEach(o, data) {
    Out *out = find_out(js(o, "output"));
    if (n == MAX_CELLS || !out) continue;
    Ws *ws = find_ws(js(o, "id"));
    bool fresh = !ws;
    if (fresh) {
      ws = calloc(1, sizeof *ws);
      copy_str(ws->id, sizeof ws->id, js(o, "id"));
    }
    if (fresh || strcmp(ws->name, js(o, "name"))) {
      copy_str(ws->name, sizeof ws->name, js(o, "name"));
      render_label(ws);
    }
    copy_str(ws->output, sizeof ws->output, out->name);
    copy_str(ws->focused_window, sizeof ws->focused_window, js(o, "focused_window"));
    ws->index = jnum(o, "index"), ws->windows = jnum(o, "window_count");
    ws->active = jb(o, "active"), ws->focused = jb(o, "focused");
    ws->scrolling = !strcmp(js(o, "layout"), "scrolling");
    ws->spare = !jb(o, "occupied") && !jb(o, "named");
    ws->w = out->w, ws->h = out->h;
    ws->alive = true;
    next[n++] = ws;
    if (fresh) { // slides in from the workspace before it instead of from the corner
      Ws *prev = n > 1 ? next[n - 2] : NULL;
      spring_snap(&ws->s, prev ? prev->s.x : 1);
      spring_snap(&ws->x, prev ? prev->x.x : 0);
      spring_snap(&ws->y, prev ? prev->y.x : 0);
    }
  }
  for (int i = 0; i < n_spaces; i++) {
    Ws *ws = spaces[i];
    if (ws->alive) continue;
    if (press_ws == ws) press_ws = NULL, dragging = pressed = false;
    if (hover_ws == ws) hover_ws = NULL;
    if (anchor == ws) anchor = NULL;
    for (int j = 0; j < n_wins; j++)
      if (wins[j]->ws == ws) wins[j]->ws = NULL;
    glDeleteTextures(1, &ws->label.tex);
    free(ws);
  }
  memcpy(spaces, next, sizeof next[0] * n);
  n_spaces = n;
  if (!anchor) anchor = active_ws();
}

static void parse_windows(const cJSON *data) {
  const cJSON *o;
  Win *next[256];
  int n = 0;
  for (int i = 0; i < n_wins; i++) wins[i]->alive = false;
  for (int floating = 0; floating < 2; floating++) { // floating windows last, so they draw on top
    cJSON_ArrayForEach(o, data) {
      if (jb(o, "floating") != floating || n == 256) continue;
      if (jb(o, "tab_hidden") || jb(o, "minimized") || *js(o, "scratchpad")) continue;
      const Out *out = find_out(js(o, "output"));
      if (!out) continue;
      Win *w = find_win(js(o, "id"));
      bool fresh = !w;
      if (fresh) {
        w = calloc(1, sizeof *w);
        copy_str(w->id, sizeof w->id, js(o, "id"));
        w->app = -1, w->tag_max = -1;
      }
      int app = find_app(js(o, "app_id"));
      const char *title = *js(o, "title") ? js(o, "title") : js(o, "app_id");
      if (app != w->app || strcmp(w->title, title)) w->tag_max = -1;
      w->app = app, copy_str(w->title, sizeof w->title, title);
      w->fullscreen = jb(o, "fullscreen"), w->focused = jb(o, "focused");
      copy_str(w->ws_id, sizeof w->ws_id, js(o, "workspace"));
      w->x.to = jnum(o, "x") - out->x, w->y.to = jnum(o, "y") - out->y;
      w->w.to = jnum(o, "w"), w->h.to = jnum(o, "h");
      w->column = jnum(o, "column"), w->floating = floating, w->alive = true;
      if (fresh || !shown) {
        w->x.x = w->x.to, w->y.x = w->y.to, w->w.x = w->w.to, w->h.x = w->h.to;
        w->x.v = w->y.v = w->w.v = w->h.v = 0;
        if (!shown) w->ws = NULL;
      }
      next[n++] = w;
    }
  }
  for (int i = 0; i < n_wins; i++) {
    if (wins[i]->alive) continue;
    if (press_win == wins[i]) press_win = NULL, dragging = pressed = false;
    if (hover_win == wins[i]) hover_win = NULL;
    glDeleteTextures(1, &wins[i]->tag.tex);
    free(wins[i]);
  }
  memcpy(wins, next, sizeof next[0] * n);
  n_wins = n;
}

// Finishes a drop once the compositor reports the window on its new workspace: puts it in the column it was dropped on.
static void finish_drop(void) {
  Win *w = find_win(pending.window);
  if (!w || !w->ws || strcmp(w->ws_id, pending.ws)) return;
  if (w->ws->scrolling && w->column >= 0) {
    act_window("window-focus", w->id);
    act_times("column-move-right", "column-move-left", pending.slot - w->column);
  }
  *pending.window = 0;
}

static void parse_color(const cJSON *o, const char *key, Color *out) {
  unsigned r, g, b, a = 255;
  if (sscanf(js(o, key), "#%2x%2x%2x%2x", &r, &g, &b, &a) >= 3) *out = (Color){r / 255.f, g / 255.f, b / 255.f, a / 255.f};
}

// -: window capture

static void capture_next(Cap *c);
static void capture_stop(Cap *c);

static void buf_free(Buf *b) {
  if (b->wl) wl_buffer_destroy(b->wl);
  if (b->data) munmap(b->data, (size_t)b->w * b->h * 4);
  glDeleteTextures(1, &b->tex);
  *b = (Buf){0};
}

static void buf_texture(Buf *b, bool bgr, bool opaque) {
  glGenTextures(1, &b->tex);
  glBindTexture(GL_TEXTURE_2D, b->tex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, b->w, b->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  if (bgr) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE), glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
  if (opaque) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
}

// Hands the compositor one of our textures, so pictures never leave the GPU.
static bool buf_share(Buf *b, const Cap *c) {
  if (!dmabuf || !export_image || !c->n_modifiers) return false;
  buf_texture(b, true, true);
  EGLImage image = eglCreateImage(egl_display, egl_context, EGL_GL_TEXTURE_2D, (EGLClientBuffer)(uintptr_t)b->tex, NULL);
  int fourcc, planes = 0, fd = -1;
  EGLuint64KHR modifier;
  EGLint stride, offset;
  bool known = false;
  if (image && export_query(egl_display, image, &fourcc, &planes, &modifier) && planes == 1)
    for (int i = 0; i < c->n_modifiers; i++) known |= c->modifiers[i] == modifier;
  if (known && export_image(egl_display, image, &fd, &stride, &offset) && fd >= 0) {
    struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(dmabuf);
    zwp_linux_buffer_params_v1_add(params, fd, 0, offset, stride, modifier >> 32, modifier & 0xffffffff);
    b->wl = zwp_linux_buffer_params_v1_create_immed(params, b->w, b->h, XR24, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    close(fd);
  }
  if (image) eglDestroyImage(egl_display, image);
  if (!b->wl) glDeleteTextures(1, &b->tex), b->tex = 0;
  return b->wl;
}

static bool buf_alloc(Buf *b, const Cap *c) {
  if (b->wl && b->w == c->want_w && b->h == c->want_h) return true;
  buf_free(b);
  if (!c->want_w || !c->want_h) return false;
  b->w = c->want_w, b->h = c->want_h, b->format = c->want_format;
  if (buf_share(b, c)) return true;
  if (!c->has_format) return false;
  size_t size = (size_t)b->w * b->h * 4;
  int fd = memfd_create("overoverview", MFD_CLOEXEC);
  if (fd < 0) return false;
  void *data = ftruncate(fd, size) == 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
  if (data != MAP_FAILED) {
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    b->data = data, b->wl = wl_shm_pool_create_buffer(pool, 0, b->w, b->h, b->w * 4, b->format);
    wl_shm_pool_destroy(pool);
    buf_texture(b, b->format == WL_SHM_FORMAT_ARGB8888 || b->format == WL_SHM_FORMAT_XRGB8888,
                b->format == WL_SHM_FORMAT_XRGB8888 || b->format == WL_SHM_FORMAT_XBGR8888);
  }
  close(fd);
  return b->wl;
}

static void frame_drop(Cap *c) {
  if (c->frame) ext_image_copy_capture_frame_v1_destroy(c->frame);
  c->frame = NULL;
}

static void on_frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *f) {
  (void)f;
  Cap *c = data;
  frame_drop(c);
  c->failures = 0, c->front = !c->front;
  const Buf *b = &c->bufs[c->front];
  if (b->data) {
    glBindTexture(GL_TEXTURE_2D, b->tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, b->w, b->h, GL_RGBA, GL_UNSIGNED_BYTE, b->data);
  }
  request_draw();
  capture_next(c); // the compositor answers this one when the window next changes
}

static void on_frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
  (void)f;
  Cap *c = data;
  frame_drop(c);
  if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED)
    capture_stop(c);
  else if (++c->failures < 5)
    capture_next(c);
}

static void ignore_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) { (void)d, (void)f, (void)t; }
static void ignore_damage(void *d, struct ext_image_copy_capture_frame_v1 *f, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)d, (void)f, (void)x, (void)y, (void)w, (void)h;
}
static void ignore_time(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c) {
  (void)d, (void)f, (void)a, (void)b, (void)c;
}
static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
    .transform = ignore_transform,
    .damage = ignore_damage,
    .presentation_time = ignore_time,
    .ready = on_frame_ready,
    .failed = on_frame_failed,
};

static void capture_next(Cap *c) {
  if (!c->session || c->frame || !c->constrained) return;
  Buf *back = &c->bufs[!c->front];
  if (!buf_alloc(back, c)) return;
  c->frame = ext_image_copy_capture_session_v1_create_frame(c->session);
  ext_image_copy_capture_frame_v1_add_listener(c->frame, &frame_listener, c);
  ext_image_copy_capture_frame_v1_attach_buffer(c->frame, back->wl);
  ext_image_copy_capture_frame_v1_damage_buffer(c->frame, 0, 0, back->w, back->h); // it is two pictures old
  ext_image_copy_capture_frame_v1_capture(c->frame);
}

// A new batch of constraints replaces the last one.
static void session_begins(Cap *c) {
  if (c->constrained) c->has_format = false, c->n_modifiers = 0;
  c->constrained = false;
}

static void on_session_size(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h) {
  (void)s;
  Cap *c = data;
  session_begins(c);
  c->want_w = w, c->want_h = h;
}

static void on_session_format(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t format) {
  (void)s;
  Cap *c = data;
  static const uint32_t order[] = {WL_SHM_FORMAT_ARGB8888, WL_SHM_FORMAT_ABGR8888, WL_SHM_FORMAT_XRGB8888, WL_SHM_FORMAT_XBGR8888};
  session_begins(c);
  for (int i = 0; i < 4; i++) {
    if (c->has_format && c->want_format == order[i]) return;
    if (format == order[i]) {
      c->want_format = format, c->has_format = true;
      return;
    }
  }
}

static void on_session_done(void *data, struct ext_image_copy_capture_session_v1 *s) {
  (void)s;
  Cap *c = data;
  c->constrained = true;
  const Buf *back = &c->bufs[!c->front];
  if (c->frame && (back->w != c->want_w || back->h != c->want_h)) frame_drop(c);
  capture_next(c);
}

static void on_session_stopped(void *data, struct ext_image_copy_capture_session_v1 *s) {
  (void)s;
  capture_stop(data);
}
static void ignore_device(void *d, struct ext_image_copy_capture_session_v1 *s, struct wl_array *a) { (void)d, (void)s, (void)a; }
static void on_session_dmabuf(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t format, struct wl_array *modifiers) {
  (void)s;
  Cap *c = data;
  session_begins(c);
  if (format != XR24) return;
  c->n_modifiers = fmin(modifiers->size / 8, 32);
  memcpy(c->modifiers, modifiers->data, c->n_modifiers * 8);
}
static const struct ext_image_copy_capture_session_v1_listener session_listener = {
    .buffer_size = on_session_size,
    .shm_format = on_session_format,
    .dmabuf_device = ignore_device,
    .dmabuf_format = on_session_dmabuf,
    .done = on_session_done,
    .stopped = on_session_stopped,
};

static void ignore_scale_closed(void *d, struct umbriel_capture_scale_v1 *s) { (void)d, (void)s; }
static const struct umbriel_capture_scale_v1_listener scale_listener = {.closed = ignore_scale_closed};

// Streams a window at `factor` of its size, or changes the size of a running stream.
static void capture_start(Cap *c, double factor) {
  // Umbriel announces a window before it is mapped, and hangs up on whoever asks for its picture that early. Once it lists
  // the window among the others, it is safe.
  if (!source_manager || !copy_manager || !find_win(c->id)) return;
  if (c->scale) {
    umbriel_capture_scale_v1_set_scale(c->scale, wl_fixed_from_double(factor));
  } else if (scale_manager) {
    c->scale = umbriel_capture_scale_manager_v1_get_toplevel_scale(scale_manager, c->handle, wl_fixed_from_double(factor));
    umbriel_capture_scale_v1_add_listener(c->scale, &scale_listener, c);
  }
  if (c->session) return;
  struct ext_image_capture_source_v1 *source =
      ext_foreign_toplevel_image_capture_source_manager_v1_create_source(source_manager, c->handle);
  c->session = ext_image_copy_capture_manager_v1_create_session(copy_manager, source, 0);
  c->constrained = c->has_format = false, c->failures = c->n_modifiers = 0;
  ext_image_copy_capture_session_v1_add_listener(c->session, &session_listener, c);
  ext_image_capture_source_v1_destroy(source);
}

static void capture_stop(Cap *c) {
  frame_drop(c);
  if (c->session) ext_image_copy_capture_session_v1_destroy(c->session);
  c->session = NULL;
  buf_free(&c->bufs[0]), buf_free(&c->bufs[1]);
  c->front = -1;
}

static void capture_all(bool on) {
  Cap *c;
  wl_list_for_each(c, &caps, link) {
    if (on)
      capture_start(c, overview_zoom);
    else
      capture_stop(c);
  }
}

static void on_toplevel_closed(void *data, struct ext_foreign_toplevel_handle_v1 *handle) {
  Cap *c = data;
  capture_stop(c);
  if (c->scale) umbriel_capture_scale_v1_destroy(c->scale);
  ext_foreign_toplevel_handle_v1_destroy(handle);
  wl_list_remove(&c->link);
  free(c);
}
static void on_toplevel_identifier(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *id) {
  (void)h;
  Cap *c = data;
  copy_str(c->id, sizeof c->id, id);
}
// Starts on the windows that opened while the overview or the map is up.
static void capture_new(void) {
  Cap *c;
  if (!shown && !warm) return;
  wl_list_for_each(c, &caps, link) if (!c->session) capture_start(c, overview_zoom);
}

static void on_toplevel_done(void *data, struct ext_foreign_toplevel_handle_v1 *h) {
  (void)data, (void)h;
  capture_new(); // when the list of windows was faster than this
}
static void ignore_toplevel_str(void *d, struct ext_foreign_toplevel_handle_v1 *h, const char *s) { (void)d, (void)h, (void)s; }
static const struct ext_foreign_toplevel_handle_v1_listener toplevel_listener = {
    .closed = on_toplevel_closed,
    .done = on_toplevel_done,
    .title = ignore_toplevel_str,
    .app_id = ignore_toplevel_str,
    .identifier = on_toplevel_identifier,
};
static void on_toplevel(void *data, struct ext_foreign_toplevel_list_v1 *l, struct ext_foreign_toplevel_handle_v1 *handle) {
  (void)data, (void)l;
  Cap *c = calloc(1, sizeof *c);
  c->handle = handle, c->front = -1;
  wl_list_insert(&caps, &c->link);
  ext_foreign_toplevel_handle_v1_add_listener(handle, &toplevel_listener, c);
}
static void ignore_finished(void *d, struct ext_foreign_toplevel_list_v1 *l) { (void)d, (void)l; }
static const struct ext_foreign_toplevel_list_v1_listener toplevel_list_listener = {.toplevel = on_toplevel, .finished = ignore_finished};

// -: wallpaper

// ponytail: always crops to fill; read Noctalia's fill mode here if someone uses fit or stretch
static void set_wallpaper(const char *connector, const char *path) {
  Wallpaper *wp = NULL, *it;
  wl_list_for_each(it, &wallpapers, link) if (!strcmp(it->connector, connector)) wp = it;
  if (!wp) {
    wp = calloc(1, sizeof *wp);
    copy_str(wp->connector, sizeof wp->connector, connector);
    wl_list_insert(&wallpapers, &wp->link);
  }
  copy_str(wp->path, sizeof wp->path, path);
  glDeleteTextures(1, &wp->tex);
  wp->tex = 0;
  int w, h;
  if (!gdk_pixbuf_get_file_info(path, &w, &h)) return;
  const Out *out = find_out(connector);
  double fill = out ? fmax(out->w * out->scale / w, out->h * out->scale / h) : 1;
  if (fill < 1) w = ceil(w * fill), h = ceil(h * fill);
  GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, w, h, FALSE, NULL);
  if (!pb) return;
  wp->aspect = (double)w / h;
  GLenum format = gdk_pixbuf_get_has_alpha(pb) ? GL_RGBA : GL_RGB; // rows are padded to 4 bytes, GL's default
  glGenTextures(1, &wp->tex);
  glBindTexture(GL_TEXTURE_2D, wp->tex);
  glTexImage2D(GL_TEXTURE_2D, 0, format == GL_RGBA ? GL_RGBA8 : GL_RGB8, w, h, 0, format, GL_UNSIGNED_BYTE, gdk_pixbuf_get_pixels(pb));
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  g_object_unref(pb);
}

static const Wallpaper *wallpaper_for(const char *connector) {
  const Wallpaper *wp;
  wl_list_for_each(wp, &wallpapers, link) if (!strcmp(wp->connector, connector)) return wp;
  return NULL;
}

// -: drawing

static const char *vertex_source = "#version 300 es\n"
                                   "uniform vec2 res; uniform vec4 quad, rect, uv; out vec2 p, t;\n"
                                   "void main() {\n"
                                   "  vec2 c = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
                                   "  p = quad.xy + c * quad.zw;\n"
                                   "  t = uv.xy + (p - rect.xy) / rect.zw * uv.zw;\n"
                                   "  gl_Position = vec4(p / res * vec2(2, -2) + vec2(-1, 1), 0, 1);\n"
                                   "}\n";
// One rounded box: a texture, a flat color, a ring of width `border`, or a shadow `soft` pixels wide.
static const char *fragment_source = "#version 300 es\n"
                                     "precision highp float;\n"
                                     "uniform sampler2D tex; uniform vec4 rect, color; uniform bool use_tex;\n"
                                     "uniform float radius, border, soft, alpha; in vec2 p, t; out vec4 o;\n"
                                     "vec4 picture() {\n" // four taps while shrunk, exact at full size
                                     "  vec2 d = max(fwidth(t) - 1. / vec2(textureSize(tex, 0)), 0.) * .33, e = vec2(d.x, -d.y);\n"
                                     "  return (texture(tex, t + d) + texture(tex, t - d) + texture(tex, t + e) + texture(tex, t - e)) * .25;\n"
                                     "}\n"
                                     "void main() {\n"
                                     "  vec2 h = rect.zw * .5, q = abs(p - rect.xy - h) - h + radius;\n"
                                     "  float d = length(max(q, 0.)) + min(max(q.x, q.y), 0.) - radius;\n"
                                     "  float m = soft > 0. ? pow(1. - smoothstep(-soft, soft, d), 2.) : clamp(.5 - d, 0., 1.);\n"
                                     "  if (border > 0.) m *= clamp(d + border + .5, 0., 1.);\n"
                                     "  o = (use_tex ? picture() : color) * m * alpha;\n"
                                     "}\n";

typedef struct {
  GLuint tex;
  Color color;
  double radius, border, soft, alpha;
  double uv[4]; // all zero means the whole texture
} Style;

// `r` is in logical surface coordinates.
static void draw_rect(Rect r, Style st) {
  double k = screen.scale, pad = st.soft + 1;
  if (r.x > sw + st.soft || r.y > sh + st.soft || r.x + r.w < -st.soft || r.y + r.h < -st.soft || st.alpha <= 0.002) return;
  bool whole = st.uv[2] == 0;
  float a = st.color.a;
  glUniform4f(loc.rect, r.x * k, r.y * k, r.w * k, r.h * k);
  glUniform4f(loc.quad, (r.x - pad) * k, (r.y - pad) * k, (r.w + 2 * pad) * k, (r.h + 2 * pad) * k);
  glUniform4f(loc.uv, whole ? 0 : st.uv[0], whole ? 0 : st.uv[1], whole ? 1 : st.uv[2], whole ? 1 : st.uv[3]);
  glUniform4f(loc.color, st.color.r * a, st.color.g * a, st.color.b * a, a);
  glUniform1i(loc.use_tex, st.tex != 0);
  glUniform1f(loc.radius, fmin(st.radius, fmin(r.w, r.h) / 2) * k);
  glUniform1f(loc.border, st.border * k);
  glUniform1f(loc.soft, st.soft * k);
  glUniform1f(loc.alpha, st.alpha);
  if (st.tex) glBindTexture(GL_TEXTURE_2D, st.tex);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static Color with_alpha(Color c, double a) { return (Color){c.r, c.g, c.b, c.a * a}; }

static void draw_ring(Rect r, double radius, double width, Color color, double alpha) {
  Rect out = {r.x - width, r.y - width, r.w + 2 * width, r.h + 2 * width};
  draw_rect(out, (Style){.color = color, .radius = radius + width, .border = width, .alpha = alpha});
}

static Rect ws_rect(const Ws *ws) { return (Rect){ws->x.x, ws->y.x, ws->w * ws->s.x, ws->h * ws->s.x}; }

static bool dragged(const Win *w) { return dragging && press_win == w; }

static Rect win_rect(const Win *w) {
  const Ws *ws = w->ws;
  if (dragged(w)) return (Rect){px - grab_x * w->w.x * ws->s.x, py - grab_y * w->h.x * ws->s.x, w->w.x * ws->s.x, w->h.x * ws->s.x};
  return (Rect){ws->x.x + (w->x.x + w->dx.x) * ws->s.x, ws->y.x + (w->y.x + w->dy.x) * ws->s.x, w->w.x * ws->s.x, w->h.x * ws->s.x};
}

// The tiles of a workspace, or the placeholder of an empty one, with `grow` pixels around them.
static Rect row_rect(const Ws *ws, double grow) {
  double s = ws->s.x;
  return (Rect){ws->x.x + ws->row.x * s - grow, ws->y.x + ws->row.y * s - grow, ws->row.w * s + 2 * grow, ws->row.h * s + 2 * grow};
}

static Rect label_rect(const Ws *ws) {
  double k = screen.scale, w = ws->label.w / k, h = ws->label.h / k;
  Rect r = row_rect(ws, 0);
  return (Rect){round((r.x - w - 12) * k) / k, round((r.y + (r.h - h) / 2) * k) / k, w, h};
}

// The part of the wallpaper that `r` covers when the wallpaper is cropped to fill `ws`.
static void wallpaper_uv(const Wallpaper *wp, const Ws *ws, Rect r, double uv[4]) {
  Rect full = ws_rect(ws);
  double aspect = ws->w / ws->h, u = 1, v = 1;
  if (wp->aspect > aspect)
    u = aspect / wp->aspect;
  else
    v = wp->aspect / aspect;
  uv[0] = (1 - u) / 2 + (r.x - full.x) / full.w * u, uv[1] = (1 - v) / 2 + (r.y - full.y) / full.h * v;
  uv[2] = r.w / full.w * u, uv[3] = r.h / full.h * v;
}

static void draw_window(Win *w) {
  const Ws *ws = w->ws;
  Rect r = win_rect(w);
  double a = dragged(w) ? 0.85 : 1, s = ws->s.x, radius = corner * (s + (1 - s) * chrome.x * .5), k = screen.scale;
  const Cap *c = find_cap(w->id);
  GLuint tex = c && c->front >= 0 ? c->bufs[c->front].tex : 0;
  draw_rect(r, (Style){.color = {0, 0, 0, .35}, .radius = radius, .soft = 24 * s, .alpha = a});
  if (tex)
    draw_rect(r, (Style){.tex = tex, .radius = radius, .alpha = a});
  else
    draw_rect(r, (Style){.color = with_alpha(col_bg, .8), .radius = radius, .alpha = a});
  draw_ring(r, radius, fmax(1, 2 * s), col_border, a);
  // Umbriel's marks: the active window, and fainter the one each other workspace would focus. (Umbriel calls no window
  // active while the map has the keyboard.)
  bool active = w->focused && ws->focused;
  draw_ring(r, radius, 2, col_accent, a * chrome.x * (active || dragged(w) ? 1 : w->focused ? .35 : 0));
  draw_ring(r, radius, 2, col_text, a * chrome.x * w->hover.x * (active ? 0 : .8));

  double max = (opt_titles || opt_icons) ? floor(w->w.to * ws->s.to - 16) : 0;
  if (view != VIEW_DESKTOP && w->tag_max != max)
    render_tag(&w->tag, opt_titles ? w->title : "", opt_icons && w->app >= 0 ? apps[w->app].icon : NULL, true, max), w->tag_max = max;
  double tw = w->tag.w / k, th = w->tag.h / k;
  Rect tag = {round((r.x + (r.w - tw) / 2) * k) / k, round((r.y + r.h - th - 8) * k) / k, tw, th};
  if (w->tag.tex) draw_rect(tag, (Style){.tex = w->tag.tex, .alpha = a * tint.x});
}

static int column_centers(const Ws *ws, const Win *skip, double *centers, double *edges);
static Ws *edge_at(double x, double y);

// On the desktop a workspace is a screen with its wallpaper. On the map only its tiles are left.
static void draw_space(const Ws *ws) {
  Rect r = ws_rect(ws);
  double away = fmin(1, (1 - ws->s.x) * 8), radius = corner * away, screen_alpha = fmax(0, 1 - chrome.x), map = chrome.x;
  const Wallpaper *wp = wallpaper_for(ws->output);
  Style tile = {.color = with_alpha(col_bg, .9), .radius = radius, .alpha = screen_alpha};
  draw_rect(r, (Style){.color = {0, 0, 0, .5}, .radius = radius, .soft = 28 * away, .alpha = away > 0.01 ? screen_alpha : 0});
  if (wp && wp->tex) {
    tile.tex = wp->tex;
    wallpaper_uv(wp, ws, r, tile.uv);
  }
  draw_rect(r, tile);
  double grow = fmax(opt_padding / 2, 4);
  draw_rect(row_rect(ws, grow), (Style){.color = with_alpha(col_text, .1), .radius = corner * .6 + grow, .alpha = map * ws->hover.x});
  if (!ws->tiles) {
    draw_rect(row_rect(ws, 0), (Style){.color = with_alpha(col_text, .06), .radius = corner * .6, .alpha = map});
    draw_ring(row_rect(ws, 0), corner * .6, ws->focused ? 2 : 1, ws->focused ? col_accent : col_border, map);
  }
  if (ws->label.tex) draw_rect(label_rect(ws), (Style){.tex = ws->label.tex, .alpha = map * (ws->active ? 1 : .6)});
  for (int i = 0; i < n_wins; i++)
    if (wins[i]->ws == ws && !dragged(wins[i])) draw_window(wins[i]);
}

// Marks the gap between columns that a tiled window would drop into, or the edge a new workspace would appear on.
static void draw_drop_slot(void) {
  const Ws *ws = hover_ws, *edge = edge_at(px, py);
  double centers[256], edges[257];
  if (edge) {
    Rect c = edge->cell;
    double w = edge->w * edge->s.x;
    draw_rect((Rect){c.x + (c.w - w) / 2, c.y - opt_padding / 2 - 2, w, 4}, (Style){.color = col_accent, .radius = 2, .alpha = 1});
    return;
  }
  if (!ws || !ws->scrolling || press_win->floating) return;
  int n = column_centers(ws, press_win, centers, edges), slot = drop_slot(centers, n, (px - ws->x.x) / ws->s.x);
  Rect r = row_rect(ws, 0), line = {ws->x.x + edges[slot] * ws->s.x - 2, r.y + 6, 4, r.h - 12};
  if (n) draw_rect(line, (Style){.color = col_accent, .radius = 2, .alpha = 1});
}

static bool animating(void) {
  if (spring_moving(&fade, .002) || spring_moving(&chrome, .002) || spring_moving(&tint, .002)) return true;
  for (int i = 0; i < n_spaces; i++) {
    const Ws *ws = spaces[i];
    if (spring_moving(&ws->x, .1) || spring_moving(&ws->y, .1) || spring_moving(&ws->s, .00005) || spring_moving(&ws->hover, .005))
      return true;
  }
  for (int i = 0; i < n_wins; i++) {
    const Win *w = wins[i];
    if (spring_moving(&w->x, .2) || spring_moving(&w->y, .2) || spring_moving(&w->w, .2) || spring_moving(&w->h, .2)
        || spring_moving(&w->dx, .2) || spring_moving(&w->dy, .2) || spring_moving(&w->hover, .005))
      return true;
  }
  return false;
}

// Asks for the blur Umbriel's overview has. Leaves out the screen's round corners, which the shell draws below us.
static void set_blur(bool on) {
  if (!effect) return;
  struct wl_region *region = wl_compositor_create_region(compositor);
  int n = ceil(opt_corner);
  wl_region_add(region, 0, n, sw, sh - 2 * n);
  for (int y = 0; y < n; y++) {
    int in = ceil(opt_corner - sqrt(fmax(0, opt_corner * opt_corner - pow(opt_corner - y - .5, 2))));
    wl_region_add(region, in, y, sw - 2 * in, 1), wl_region_add(region, in, sh - 1 - y, sw - 2 * in, 1);
  }
  ext_background_effect_surface_v1_set_blur_region(effect, on ? region : NULL);
  wl_region_destroy(region);
}

static void land(void) {
  if (fade.to == 0) return;
  fade.to = 0;
  set_blur(false);
}

static void on_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
  (void)data, (void)time;
  wl_callback_destroy(cb);
  frame_callback = NULL;
  if (leaving && fade.to == 0 && !spring_moving(&fade, .002)) {
    hide();
    // An overview that opens again while it is closing does not take the keyboard back, except from a surface that is gone.
    if (has_keys && overview_open) close_surface();
    return;
  }
  // Landed, give or take a pixel. Captures lose a window's translucency, so ease into the real thing.
  if (leaving && now() - left_at > SETTLE && !spring_moving(&anchor->x, 1) && !spring_moving(&anchor->y, 1)
      && !spring_moving(&anchor->s, 1 / anchor->w))
    land();
  if (dirty || leaving || taking_over || animating()) request_draw();
}
static const struct wl_callback_listener frame_done_listener = {.done = on_frame_done};

// Waits for pictures of the windows, so the map never starts with empty frames.
static bool ready_to_show(void) {
  for (int i = 0; i < n_wins; i++) {
    const Cap *c = find_cap(wins[i]->id);
    if (c && c->session && c->front < 0) return false;
  }
  return true;
}

static void follow(Spring *s, double x, double dt) { s->v = dt > 0 ? (x - s->x) / dt : 0, s->x = x; }

// Puts every workspace where Umbriel's overview has it at this moment, and keeps the speed for what comes after.
static void mirror_overview(double dt) {
  double p = overview_at(now() + dt); // this frame is on screen when the compositor draws its next one
  Rect desktop[MAX_CELLS];
  view = VIEW_DESKTOP;
  relayout();
  for (int i = 0; i < n_spaces; i++) desktop[i] = (Rect){spaces[i]->x.to, spaces[i]->y.to, spaces[i]->s.to, 0};
  view = VIEW_OVERVIEW;
  relayout();
  for (int i = 0; i < n_spaces; i++) {
    Ws *ws = spaces[i];
    follow(&ws->x, desktop[i].x + (ws->x.to - desktop[i].x) * p, dt);
    follow(&ws->y, desktop[i].y + (ws->y.to - desktop[i].y) * p, dt);
    follow(&ws->s, desktop[i].w + (ws->s.to - desktop[i].w) * p, dt);
  }
  spring_snap(&tint, p);
}

// Nothing shows through any more: brings up the background, and zooms on out to the map.
static void take_over(void) {
  taking_over = false, view = VIEW_MAP;
  chrome.to = tint.to = 1;
  spring_snap(&fade, 1);
  set_blur(true);
  relayout();
  if (overview_open) set_overview(false); // finishes out of sight, below this surface
}

static void draw(void) {
  double t = now(), dt = fmin(t - last_draw, 1 / 30.0);
  last_draw = t, dirty = false;
  if (!drawn) {
    drawn = taking_over = true, first_drawn = t, dt = 0;
    for (int i = 0; i < n_wins; i++) spring_snap(&wins[i]->dx, 0), spring_snap(&wins[i]->dy, 0);
    spring_snap(&chrome, 0);
  }
  if (taking_over) {
    mirror_overview(dt);
    spring_snap(&fade, fmin(1, (t - first_drawn) / TAKE_OVER));
    if (fade.x == 1) take_over();
    dt = 0;
  }
  spring_step(&fade, OMEGA_FADE, dt); // blends pictures and moves nothing, so it would only pop when it is faster
  dt *= opt_speed;
  spring_step(&chrome, OMEGA, dt), spring_step(&tint, OMEGA, dt);
  for (int i = 0; i < n_spaces; i++) {
    Ws *ws = spaces[i];
    spring_step(&ws->s, OMEGA, dt), spring_step(&ws->hover, OMEGA_FADE, dt);
    if (dragging && press_ws == ws && !press_win) {
      spring_snap(&ws->x, px - grab_x), spring_snap(&ws->y, py - grab_y);
      relayout(); // the slot it left keeps its target
    } else {
      spring_step(&ws->x, OMEGA, dt), spring_step(&ws->y, OMEGA, dt);
    }
  }
  for (int i = 0; i < n_wins; i++) {
    Win *w = wins[i];
    // Stays where it was dropped until the compositor reports it on its new workspace, instead of setting off for home.
    if (!strcmp(w->id, pending.window) && strcmp(w->ws_id, pending.ws) && t - pending.since < .3) continue;
    spring_step(&w->x, OMEGA, dt), spring_step(&w->y, OMEGA, dt), spring_step(&w->w, OMEGA, dt), spring_step(&w->h, OMEGA, dt);
    spring_step(&w->dx, OMEGA, dt), spring_step(&w->dy, OMEGA, dt), spring_step(&w->hover, OMEGA_FADE, dt);
  }

  int bw = lround(sw * screen.scale), bh = lround(sh * screen.scale);
  glViewport(0, 0, bw, bh);
  glClearColor(0, 0, 0, 0);
  glClear(GL_COLOR_BUFFER_BIT);
  glUseProgram(program);
  glUniform2f(loc.res, bw, bh);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

  Rect all = {0, 0, sw, sh};
  const Wallpaper *wp = wallpaper_for(screen.name);
  bool below = taking_over || (fade.to == 0 && view == VIEW_OVERVIEW); // Umbriel's own background shows through already
  if (!(effect && overview_blur) && wp) {
    Style plain = {.tex = wp->tex, .alpha = !below};
    wallpaper_uv(wp, &(Ws){.w = sw, .h = sh, .s = {1, 0, 1}}, all, plain.uv);
    draw_rect(all, plain);
  }
  draw_rect(all, (Style){.color = col_tint, .alpha = below ? 0 : tint.x});
  const Ws *top = dragging && !press_win ? press_ws : leaving ? anchor : NULL;
  for (int i = 0; i < n_spaces; i++)
    if (spaces[i] != top) draw_space(spaces[i]);
  if (top) draw_space(top);
  if (dragging && press_win) draw_window(press_win), draw_drop_slot();
  if (fade.x < .999 || opt_corner > 0) { // fades the finished frame as one picture, and uncovers the screen's round corners
    glBlendFunc(GL_ZERO, GL_SRC_ALPHA);
    draw_rect(all, (Style){.color = {0, 0, 0, 1}, .radius = opt_corner, .alpha = fmax(fade.x, .003)});
  }

  frame_callback = wl_surface_frame(surface);
  wl_callback_add_listener(frame_callback, &frame_done_listener, NULL);
  eglSwapBuffers(egl_display, egl_surface);
  if (raise_bar) ask_shell("raise");
}

static void request_draw(void) {
  dirty = true;
  if (!egl_surface || frame_callback) return;
  if (!drawn && !ready_to_show() && now() < first_draw_deadline) return;
  draw();
}

// -: views

static int by_place(const void *a, const void *b) {
  const Win *v = *(Win *const *)a, *w = *(Win *const *)b;
  if (v->ws != w->ws) return v->ws->place - w->ws->place;
  if (v->floating != w->floating) return v->floating - w->floating;
  if (v->floating) return v->x.to < w->x.to ? -1 : v->x.to > w->x.to;
  if (v->column != w->column) return v->column - w->column;
  return v->y.to < w->y.to ? -1 : v->y.to > w->y.to;
}

// On the map every workspace is a row of tiles: its columns, then its floating windows.
static void relayout_map(void) {
  Win *order[256];
  Tile tiles[256];
  Row rows[MAX_CELLS];
  Rect cells[MAX_CELLS];
  double side = MARGIN;
  int n = 0;
  for (int i = 0; i < n_spaces; i++) {
    const Out *out = find_out(spaces[i]->output);
    Rect u = out ? out->usable : (Rect){0, 0, spaces[i]->w, spaces[i]->h};
    spaces[i]->place = i, spaces[i]->tiles = 0;
    spaces[i]->row = (Rect){u.x + 10, u.y + 10, u.w - 20, u.h - 20}; // the placeholder: as large as a maximized window
    rows[i] = (Row){NULL, 0, spaces[i]->row.w, spaces[i]->row.h};
    if (spaces[i]->label.tex) side = fmax(side, spaces[i]->label.w / screen.scale + 12 + MARGIN);
  }
  for (int i = 0; i < n_wins; i++)
    if (wins[i]->ws) order[n++] = wins[i];
  qsort(order, n, sizeof *order, by_place);
  for (int i = 0; i < n; i++) {
    const Win *w = order[i];
    Row *row = &rows[w->ws->place];
    if (!row->n++) row->tiles = &tiles[i];
    w->ws->tiles = row->n;
    tiles[i] = (Tile){.block = w->floating ? 1000 + i : w->column, .x = w->x.to, .y = w->y.to, .w = w->w.to, .h = w->h.to};
  }
  Rect area = {0, screen.usable.y + MARGIN, sw, screen.usable.h - 2 * MARGIN};
  double s = map_fit(rows, n_spaces, opt_grid ? n_spaces : 1, opt_padding, side, area.w, area.h, fmin(overview_zoom, .45), cells);
  for (int i = 0, k = 0; i < n_spaces; k += rows[i++].n) {
    Ws *ws = spaces[i];
    // The focused window stays put in its screen while the others line up beside it.
    for (int j = 0, found = -1; j < rows[i].n; j++) {
      if (found >= 0 && !order[k + j]->focused) continue;
      found = j, ws->row.x = tiles[k + j].x - tiles[k + j].px, ws->row.y = tiles[k + j].y - tiles[k + j].py;
    }
    ws->row.w = rows[i].w, ws->row.h = rows[i].h;
    for (int j = k; j < k + rows[i].n; j++) {
      order[j]->dx.to = ws->row.x + tiles[j].px - tiles[j].x, order[j]->dy.to = ws->row.y + tiles[j].py - tiles[j].y;
    }
    ws->cell = (Rect){area.x + cells[i].x, area.y + cells[i].y, cells[i].w, cells[i].h};
    ws->s.to = s;
    ws->x.to = ws->cell.x + (ws->cell.w - ws->row.w * s) / 2 - ws->row.x * s;
    ws->y.to = ws->cell.y + (ws->cell.h - ws->row.h * s) / 2 - ws->row.y * s;
  }
}

static void relayout(void) {
  if (!n_spaces || !anchor) return;
  if (view == VIEW_MAP) {
    relayout_map();
    return;
  }
  int row = 0;
  for (int i = 0; i < n_spaces; i++)
    if (spaces[i] == anchor) row = i;
  for (int i = 0; i < n_spaces; i++) {
    // Umbriel's filmstrip. ponytail: assumes the vertical workspace axis; a horizontal one only jumps for a frame
    Ws *ws = spaces[i];
    double z = view == VIEW_OVERVIEW ? overview_zoom : 1;
    ws->s.to = z;
    ws->x.to = (screen.w - ws->w * z) / 2;
    ws->y.to = (screen.h - ws->h * z) / 2 + (i - row) * screen.h * (1 + ROW_GAP) * z;
  }
  for (int i = 0; i < n_wins; i++) wins[i]->dx.to = wins[i]->dy.to = 0;
}

static void open_canvas(void) {
  if (!shown || !configured || egl_window) return;
  egl_window = wl_egl_window_create(surface, lround(sw * screen.scale), lround(sh * screen.scale));
  egl_surface = eglCreateWindowSurface(egl_display, egl_config, (EGLNativeWindowType)egl_window, NULL);
  if (!egl_surface || !eglMakeCurrent(egl_display, egl_surface, egl_surface, egl_context)) die("cannot create the EGL surface");
  eglSwapInterval(egl_display, 0); // paced by frame callbacks instead
  wp_viewport_set_destination(viewport, sw, sh);
  set_blur(false);
  relayout();
  request_draw();
}

static void on_unmapped(void *data, struct wl_callback *cb, uint32_t time) {
  (void)data, (void)time;
  wl_callback_destroy(cb);
  unmapping = NULL;
}
static const struct wl_callback_listener unmapped_listener = {.done = on_unmapped};

static void on_layer_configure(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h) {
  (void)data;
  if (unmapping) return; // sent before the compositor hid the surface, which made it forget this serial
  zwlr_layer_surface_v1_ack_configure(ls, serial);
  if (!w || !h) return;
  bool resized = sw != (int)w || sh != (int)h;
  sw = w, sh = h, configured = true;
  if (egl_window && resized) {
    wl_egl_window_resize(egl_window, lround(sw * screen.scale), lround(sh * screen.scale), 0, 0);
    wp_viewport_set_destination(viewport, sw, sh);
    set_blur(drawn && !taking_over && fade.to == 1);
    relayout();
    request_draw();
  }
  open_canvas();
}

static void close_surface(void) {
  if (!surface) return;
  hide();
  if (effect) ext_background_effect_surface_v1_destroy(effect);
  wp_viewport_destroy(viewport);
  zwlr_layer_surface_v1_destroy(layer_surface);
  wl_surface_destroy(surface);
  surface = NULL, effect = NULL, configured = above_all = false;
}
static void on_layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
  (void)data, (void)ls;
  close_surface();
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {.configure = on_layer_configure, .closed = on_layer_closed};

// Asks for the configure event that has to come before the surface can show anything, so that opening waits for nothing.
static void arm_surface(void) {
  configured = false;
  zwlr_layer_surface_v1_set_anchor(layer_surface, 15);
  zwlr_layer_surface_v1_set_exclusive_zone(layer_surface, -1); // the bar floats above the map, as it does above the overview
  zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  wl_surface_set_input_region(surface, NULL);
  wl_surface_commit(surface);
}

// The plugin's service answers `restack` by moving the bar and the dock to the top of their layer again, and `raise` by
// moving the bar to the layer above.
static void ask_shell(const char *what) {
  wl_display_flush(display);
  puts(what);
  fflush(stdout);
  raise_bar = false;
}

static bool open_surface(const char *name) {
  WlOut *o;
  struct wl_output *output = NULL;
  Out *out = find_out(name);
  wl_list_for_each(o, &wl_outs, link) if (!strcmp(o->name, name)) output = o->output;
  if (!output || !out) return false;
  if (surface && !strcmp(screen.name, name)) {
    screen = *out;
    return true;
  }
  close_surface(); // ponytail: one surface, so with several monitors the bar is restacked each time the map changes monitor
  bool rescaled = screen.scale != out->scale;
  screen = *out;
  if (rescaled) rerender();
  surface = wl_compositor_create_surface(compositor);
  viewport = wp_viewporter_get_viewport(viewporter, surface);
  if (effect_manager) effect = ext_background_effect_manager_v1_get_background_effect(effect_manager, surface);
  layer_surface = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surface, output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "overoverview");
  zwlr_layer_surface_v1_add_listener(layer_surface, &layer_listener, NULL);
  arm_surface();
  ask_shell("restack");
  return true;
}

// A fullscreen window covers the layer the bar is on, so on its workspace the map moves up one, and takes the bar along
// unless it is about to land there.
static void stack_for(const Ws *ws) {
  bool covered = false;
  for (int i = 0; ws && i < n_wins; i++) covered |= wins[i]->ws == ws && wins[i]->fullscreen;
  if (covered == above_all) return;
  above_all = covered, raise_bar = covered && !leaving, restack_bar = true;
  zwlr_layer_surface_v1_set_layer(layer_surface, covered ? ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY : ZWLR_LAYER_SHELL_V1_LAYER_TOP);
}

static void show(void) {
  Ws *ws = active_ws();
  if (!ws || (shown && !leaving)) return;
  if (shown && (fade.to == 0 || strcmp(ws->output, screen.name))) hide(); // as good as gone, so start over
  bool again = shown;
  if (!again && !open_surface(ws->output)) return;
  anchor = ws, view = VIEW_MAP, shown = true;
  leaving = dragging = pressed = false;
  hover_win = press_win = NULL, hover_ws = press_ws = NULL;
  *pending.window = 0;
  copy_str(last_window, sizeof last_window, ws->focused_window);
  copy_str(last_space, sizeof last_space, ws->id);
  capture_all(true);
  stack_for(ws);
  wl_surface_set_input_region(surface, NULL);
  zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
  if (again) { // turns around on its way out
    chrome.to = tint.to = 1;
    relayout();
    request_draw();
    if (overview_open) set_overview(false);
    return;
  }
  drawn = taking_over = false;
  first_draw_deadline = now() + .15;
  set_overview(true); // zooming out starts there, and goes on from there
  open_canvas();
}

static void hide(void) {
  if (!shown) return;
  if ((!drawn || taking_over) && overview_open) set_overview(false); // show() opened it
  if (frame_callback) wl_callback_destroy(frame_callback);
  eglMakeCurrent(egl_display, egl_idle, egl_idle, egl_context);
  if (egl_surface) eglDestroySurface(egl_display, egl_surface);
  if (egl_window) wl_egl_window_destroy(egl_window);
  frame_callback = NULL, egl_surface = NULL, egl_window = NULL;
  shown = leaving = drawn = taking_over = dragging = pressed = false;
  capture_all(false);
  stack_for(NULL);
  wl_surface_attach(surface, NULL, 0, 0);
  wl_surface_commit(surface);
  if (unmapping) wl_callback_destroy(unmapping);
  unmapping = wl_display_sync(display);
  wl_callback_add_listener(unmapping, &unmapped_listener, NULL);
  arm_surface();
  if (restack_bar) ask_shell("restack");
  restack_bar = false;
}

// Zooms back into `ws`, handing input over at once so nothing typed or clicked on the way in is lost.
static void leave(View to, Ws *ws) {
  if (!shown) return;
  if (!drawn || !ws) {
    hide();
    return;
  }
  if (taking_over) take_over();
  anchor = ws, view = to, leaving = true, left_at = now();
  dragging = pressed = false, press_win = NULL, press_ws = NULL;
  chrome.to = 0, tint.to = to == VIEW_OVERVIEW;
  if (strcmp(ws->output, screen.name)) land(); // it lives on another monitor, so there is nothing here to land on
  else fade.to = 1, stack_for(to == VIEW_DESKTOP ? ws : NULL);
  struct wl_region *none = wl_compositor_create_region(compositor);
  wl_surface_set_input_region(surface, none);
  wl_region_destroy(none);
  zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  if (to == VIEW_DESKTOP) {
    for (int i = 0; i < n_wins; i++) {
      Cap *c = wins[i]->ws == ws ? find_cap(wins[i]->id) : NULL;
      if (c) capture_start(c, 1);
    }
  }
  relayout();
  request_draw();
}

static void go_to_window(const Win *w) {
  act_window("window-focus", w->id);
  leave(VIEW_DESKTOP, w->ws);
}

static void go_to_space(Ws *ws) {
  if (!ws->focused) act_workspace("workspace-switch", ws);
  leave(VIEW_DESKTOP, ws);
}

static void go_back(void) {
  Win *w = find_win(last_window);
  Ws *ws = find_ws(last_space);
  if (w && w->ws && !(w->ws->focused && !strcmp(w->ws->focused_window, w->id)))
    go_to_window(w);
  else if (w && w->ws)
    leave(VIEW_DESKTOP, w->ws);
  else if (ws)
    go_to_space(ws);
  else
    leave(VIEW_DESKTOP, active_ws());
}

static void click_outside(void) {
  if (opt_outside == OUTSIDE_STAY) return;
  if (opt_outside == OUTSIDE_EMPTY)
    for (int i = 0; i < n_spaces; i++)
      if (!spaces[i]->windows && !strcmp(spaces[i]->output, screen.name)) {
        go_to_space(spaces[i]);
        return;
      }
  go_back();
}

static void toggle(void) {
  if (!shown || leaving)
    show();
  else
    go_back();
}

// -: drag and drop

// Column centers and the gaps around them, without the column `skip` is in.
static int column_centers(const Ws *ws, const Win *skip, double *centers, double *edges) {
  int n = 0, drop = skip && skip->ws == ws ? skip->column : -1;
  double lo[256], hi[256];
  for (int i = 0; i < n_wins; i++) lo[i] = 1e9, hi[i] = -1e9;
  for (int i = 0; i < n_wins; i++) {
    const Win *w = wins[i];
    if (w->ws != ws || w->floating || w->column < 0 || w->column >= n_wins) continue;
    double x = w->x.to + w->dx.to;
    lo[w->column] = fmin(lo[w->column], x), hi[w->column] = fmax(hi[w->column], x + w->w.to);
  }
  for (int c = 0; c < n_wins; c++) {
    if (hi[c] < lo[c] || c == drop) continue;
    double beside = fmax(opt_padding / 2, 4) / ws->s.x;
    edges[n] = n ? (edges[n] - beside + lo[c]) / 2 : lo[c] - beside;
    centers[n++] = (lo[c] + hi[c]) / 2;
    edges[n] = hi[c] + beside;
  }
  return n;
}

static void send_window(const Win *w, const Ws *to, int slot) {
  copy_str(pending.window, sizeof pending.window, w->id);
  copy_str(pending.ws, sizeof pending.ws, to->id);
  pending.slot = slot, pending.since = now();
  if (to == w->ws) return;
  act_window("window-focus", w->id);
  act_workspace("window-move-to-workspace", to);
}

static void drop_window(Win *w, Ws *to) {
  double centers[256], edges[257];
  int slot = drop_slot(centers, column_centers(to, w, centers, edges), (px - to->x.x) / to->s.x);
  put_window(w, win_rect(w)); // let go where it is; the next snapshot gives it somewhere to glide to
  if (w->floating && to == w->ws) return;
  send_window(w, to, slot);
  if (to == w->ws) finish_drop();
}

// The empty workspace a new one can be made from.
static Ws *spare_ws(const char *output) {
  for (int i = n_spaces - 1; i >= 0; i--)
    if (spaces[i]->spare && !strcmp(spaces[i]->output, output)) return spaces[i];
  return NULL;
}

// The workspace that a new one would come before, if the dragged window is held on the edge above it.
static Ws *edge_at(double x, double y) {
  if (!opt_edges || !dragging || !press_win) return NULL;
  const Ws *from = press_win->ws;
  for (int i = 0; i < n_spaces; i++) {
    Rect c = spaces[i]->cell;
    if (x < c.x || x >= c.x + c.w || fabs(y - (c.y - opt_padding / 2)) > opt_padding / 2 + fmin(12, c.h / 6)) continue;
    bool beside = spaces[i] == from || (i && spaces[i - 1] == from && !strcmp(from->output, spaces[i]->output));
    if (beside && from->windows == 1) return NULL; // it has that place to itself already
    return spare_ws(spaces[i]->output) ? spaces[i] : NULL;
  }
  return NULL;
}

// How many places `ws` is below `other` right now, or 0 when one of them is gone.
static int places_below(const char *ws, const char *other) {
  static char reply[65536];
  int at = 0, other_at = 0;
  if (!ask("{\"cmd\":\"workspaces\"}\n", reply, sizeof reply)) return 0;
  cJSON *root = cJSON_Parse(reply);
  const cJSON *o;
  cJSON_ArrayForEach(o, cJSON_GetObjectItem(root, "ok")) {
    if (!strcmp(js(o, "id"), ws)) at = jnum(o, "index");
    if (!strcmp(js(o, "id"), other)) other_at = jnum(o, "index");
  }
  cJSON_Delete(root);
  return at && other_at ? at - other_at : 0;
}

// Umbriel cannot insert a workspace through its IPC. So the window goes to the empty one at the end, which then moves up
// to the edge, one place at a time: the workspace the window came from can disappear on the way.
static void drop_on_edge(Win *w, const Ws *below) {
  const Ws *to = spare_ws(below->output);
  put_window(w, win_rect(w));
  send_window(w, to, 0);
  for (int left = MAX_CELLS + 1, n; (n = places_below(to->id, below->id)) > 0 && n < left; left = n) act("workspace-move-up", "");
}

// The slot a dragged workspace is over: the cell whose center is nearest.
static void reorder_preview(void) {
  Ws *ws = press_ws;
  int from = -1, to = -1;
  double best = 1e18;
  for (int i = 0; i < n_spaces; i++) {
    Ws *o = spaces[i];
    if (o == ws) from = i;
    double d = hypot(o->cell.x + o->cell.w / 2 - px, o->cell.y + o->cell.h / 2 - py);
    if (d < best) best = d, to = i;
  }
  if (from == to || from < 0) return;
  memmove(&spaces[from], &spaces[from + 1], sizeof spaces[0] * (n_spaces - from - 1));
  memmove(&spaces[to + 1], &spaces[to], sizeof spaces[0] * (n_spaces - 1 - to));
  spaces[to] = ws;
  relayout();
}

static void drop_space(Ws *ws) {
  int at = 0;
  while (spaces[at] != ws) at++;
  const Ws *near = at > 0 ? spaces[at - 1] : n_spaces > 1 ? spaces[1] : ws;
  if (at > 0 && at + 1 < n_spaces && strcmp(near->output, ws->output) && !strcmp(spaces[at + 1]->output, ws->output)) near = ws;
  int slot = 1;
  for (int i = 0; i < at; i++) slot += !strcmp(spaces[i]->output, ws->output);
  if (strcmp(near->output, ws->output)) { // ponytail: Umbriel picks the place on the other monitor
    char fields[256];
    snprintf(fields, sizeof fields, "\"destination\":\"%s\",\"workspace\":%d,\"output\":\"%s\"", near->output, ws->index, ws->output);
    act("workspace-move-to-output", fields);
  } else if (slot != ws->index) {
    act_workspace("workspace-switch", ws);
    act_times("workspace-move-down", "workspace-move-up", slot - ws->index);
  }
}

static bool inside(Rect r, double x, double y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

static Win *win_at(double x, double y) {
  for (int i = n_wins - 1; i >= 0; i--) {
    if (!wins[i]->ws || dragged(wins[i])) continue;
    if (inside(win_rect(wins[i]), x, y)) return wins[i];
  }
  return NULL;
}

// A workspace's whole row counts: its number, its tiles, and the empty space beside them.
static Ws *ws_at(double x, double y) {
  for (int i = 0; i < n_spaces; i++) {
    Rect c = spaces[i]->cell;
    if (inside((Rect){c.x, c.y - opt_padding / 2, c.w, c.h + opt_padding}, x, y)) return spaces[i];
  }
  return NULL;
}

static void set_cursor(uint32_t shape) {
  if (cursor_device) wp_cursor_shape_device_v1_set_shape(cursor_device, pointer_serial, shape);
}

static void update_hover(void) {
  Win *w = win_at(px, py);
  Ws *ws = ws_at(px, py);
  hover_win = dragging ? NULL : w, hover_ws = edge_at(px, py) ? NULL : ws ? ws : w ? w->ws : NULL;
  for (int i = 0; i < n_wins; i++) wins[i]->hover.to = wins[i] == hover_win;
  for (int i = 0; i < n_spaces; i++) spaces[i]->hover.to = spaces[i] == hover_ws && (dragging ? press_win != NULL : !hover_win);
  set_cursor(dragging ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING
             : w      ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
             : ws     ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB
                      : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
  request_draw();
}

static void pointer_moved(double x, double y) {
  px = x, py = y;
  if (!drawn || taking_over || leaving) return;
  if (pressed && !dragging && hypot(px - press_x, py - press_y) > DRAG_THRESHOLD && (press_win || press_ws)) {
    Rect r = press_win ? win_rect(press_win) : ws_rect(press_ws);
    grab_x = press_x - r.x, grab_y = press_y - r.y; // on a window as a fraction, because it can change size on the way
    if (press_win) grab_x /= r.w, grab_y /= r.h;
    dragging = true;
  }
  if (dragging && !press_win) reorder_preview();
  update_hover();
}

static void pointer_button(uint32_t button, bool down) {
  if (button != BTN_LEFT || !drawn || taking_over || leaving) return;
  if (down) {
    pressed = true, dragging = false;
    press_x = px, press_y = py;
    press_win = win_at(px, py);
    press_ws = press_win ? press_win->ws : ws_at(px, py);
    return;
  }
  if (!pressed) return;
  Win *w = press_win;
  Ws *ws = press_ws;
  if (dragging) {
    Ws *to = ws_at(px, py), *edge = edge_at(px, py);
    if (edge)
      drop_on_edge(w, edge);
    else if (w && to)
      drop_window(w, to);
    else if (w) // dropped on nothing: glides home
      put_window(w, win_rect(w));
    else if (ws)
      drop_space(ws);
  }
  bool clicked = !dragging;
  pressed = dragging = false, press_win = NULL, press_ws = NULL;
  if (clicked && w)
    go_to_window(w);
  else if (clicked && ws && (inside(label_rect(ws), px, py) || (!ws->tiles && inside(row_rect(ws, 0), px, py))))
    go_to_space(ws);
  else if (clicked)
    click_outside();
  else
    update_hover();
}

// -: input devices

static void on_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
  (void)d, (void)p, (void)s;
  pointer_serial = serial;
  set_cursor(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
  pointer_moved(wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void on_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) { (void)d, (void)p, (void)serial, (void)s; }
static void on_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
  (void)d, (void)p, (void)t;
  pointer_moved(wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void on_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state) {
  (void)d, (void)p, (void)serial, (void)t;
  pointer_button(button, state == WL_POINTER_BUTTON_STATE_PRESSED);
}
static void on_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v) { (void)d, (void)p, (void)t, (void)axis, (void)v; }
static const struct wl_pointer_listener pointer_listener = {
    .enter = on_enter, .leave = on_leave, .motion = on_motion, .button = on_button, .axis = on_axis};

static void on_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t size) {
  (void)d, (void)k, (void)f;
  char *text = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (text == MAP_FAILED) return;
  struct xkb_keymap *map = xkb_keymap_new_from_string(xkb, text, XKB_KEYMAP_FORMAT_TEXT_V1, 0);
  munmap(text, size);
  if (!map) return;
  xkb_state_unref(xkb_state);
  xkb_state = xkb_state_new(map);
  xkb_keymap_unref(map);
}
static void on_kb_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {
  (void)d, (void)k, (void)serial, (void)s, (void)keys;
  has_keys = true;
}
static void on_kb_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
  (void)d, (void)k, (void)serial, (void)s;
  has_keys = false;
}
static void on_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t, uint32_t key, uint32_t state) {
  (void)d, (void)k, (void)serial, (void)t;
  if (!xkb_state || state != WL_KEYBOARD_KEY_STATE_PRESSED || !shown || leaving) return;
  if (xkb_state_key_get_one_sym(xkb_state, key + 8) == XKB_KEY_Escape) go_back();
}
static void on_modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t a, uint32_t b, uint32_t c, uint32_t g) {
  (void)d, (void)k, (void)serial;
  if (xkb_state) xkb_state_update_mask(xkb_state, a, b, c, 0, 0, g);
}
static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = on_keymap, .enter = on_kb_enter, .leave = on_kb_leave, .key = on_key, .modifiers = on_modifiers};

// A device that is gone takes its object with it, so one that is plugged in again needs a new one.
static void on_seat_caps(void *d, struct wl_seat *s, uint32_t caps_mask) {
  (void)d;
  bool has_pointer = caps_mask & WL_SEAT_CAPABILITY_POINTER, has_keyboard = caps_mask & WL_SEAT_CAPABILITY_KEYBOARD;
  if (has_pointer && !pointer) {
    pointer = wl_seat_get_pointer(s);
    wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    if (cursor_manager) cursor_device = wp_cursor_shape_manager_v1_get_pointer(cursor_manager, pointer);
  } else if (!has_pointer && pointer) {
    if (cursor_device) wp_cursor_shape_device_v1_destroy(cursor_device);
    wl_pointer_destroy(pointer);
    pointer = NULL, cursor_device = NULL;
  }
  if (has_keyboard && !keyboard) {
    keyboard = wl_seat_get_keyboard(s);
    wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
  } else if (!has_keyboard && keyboard) {
    wl_keyboard_destroy(keyboard);
    keyboard = NULL, has_keys = false;
  }
}
static const struct wl_seat_listener seat_listener = {.capabilities = on_seat_caps};

// -: globals

static void on_output_name(void *data, struct wl_output *o, const char *name) {
  (void)o;
  WlOut *out = data;
  copy_str(out->name, sizeof out->name, name);
}
static void ignore_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t s, const char *mk,
                            const char *md, int32_t t) {
  (void)d, (void)o, (void)x, (void)y, (void)pw, (void)ph, (void)s, (void)mk, (void)md, (void)t;
}
static void ignore_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {
  (void)d, (void)o, (void)f, (void)w, (void)h, (void)r;
}
static void ignore_output_done(void *d, struct wl_output *o) { (void)d, (void)o; }
static void ignore_output_scale(void *d, struct wl_output *o, int32_t s) { (void)d, (void)o, (void)s; }
static void ignore_description(void *d, struct wl_output *o, const char *s) { (void)d, (void)o, (void)s; }
static const struct wl_output_listener output_listener = {
    .geometry = ignore_geometry,
    .mode = ignore_mode,
    .done = ignore_output_done,
    .scale = ignore_output_scale,
    .name = on_output_name,
    .description = ignore_description,
};

static void on_global(void *data, struct wl_registry *reg, uint32_t name, const char *interface, uint32_t version) {
  (void)data;
#define BIND(var, iface, v)                                                                                                      \
  else if (!strcmp(interface, iface.name)) var = wl_registry_bind(reg, name, &iface, version < (v) ? version : (v))
  if (!strcmp(interface, wl_output_interface.name)) {
    WlOut *o = calloc(1, sizeof *o);
    o->global = name, o->output = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
    wl_output_add_listener(o->output, &output_listener, o);
    wl_list_insert(&wl_outs, &o->link);
  }
  BIND(compositor, wl_compositor_interface, 4);
  BIND(shm, wl_shm_interface, 1);
  BIND(seat, wl_seat_interface, 1);
  BIND(layer_shell, zwlr_layer_shell_v1_interface, 4);
  BIND(viewporter, wp_viewporter_interface, 1);
  BIND(cursor_manager, wp_cursor_shape_manager_v1_interface, 1);
  BIND(toplevel_list, ext_foreign_toplevel_list_v1_interface, 1);
  BIND(source_manager, ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1);
  BIND(copy_manager, ext_image_copy_capture_manager_v1_interface, 1);
  BIND(scale_manager, umbriel_capture_scale_manager_v1_interface, 1);
  BIND(dmabuf, zwp_linux_dmabuf_v1_interface, 3);
  BIND(effect_manager, ext_background_effect_manager_v1_interface, 1);
#undef BIND
}
static void on_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
  (void)data, (void)reg;
  WlOut *o, *tmp;
  wl_list_for_each_safe(o, tmp, &wl_outs, link) {
    if (o->global != name) continue;
    wl_list_remove(&o->link);
    wl_output_destroy(o->output);
    free(o);
  }
}
static void ignore_format(void *d, struct zwp_linux_dmabuf_v1 *b, uint32_t f) { (void)d, (void)b, (void)f; }
static void ignore_modifier(void *d, struct zwp_linux_dmabuf_v1 *b, uint32_t f, uint32_t hi, uint32_t lo) {
  (void)d, (void)b, (void)f, (void)hi, (void)lo;
}
static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {.format = ignore_format, .modifier = ignore_modifier};
static void ignore_capabilities(void *d, struct ext_background_effect_manager_v1 *m, uint32_t flags) { (void)d, (void)m, (void)flags; }
static const struct ext_background_effect_manager_v1_listener effect_listener = {.capabilities = ignore_capabilities};

static const struct wl_registry_listener registry_listener = {.global = on_global, .global_remove = on_global_remove};

// -: setup

static GLuint compile(GLenum type, const char *source) {
  GLuint s = glCreateShader(type);
  GLint ok;
  glShaderSource(s, 1, &source, NULL);
  glCompileShader(s);
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    die(log);
  }
  return s;
}

static void init_gl(void) {
  static const EGLint config[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                  EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
  static const EGLint context[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE}, idle[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  EGLint n = 0;
  egl_display = eglGetDisplay((EGLNativeDisplayType)display);
  if (!eglInitialize(egl_display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API)) die("EGL is not available");
  if (!eglChooseConfig(egl_display, config, &egl_config, 1, &n) || !n) die("no usable EGL config");
  egl_context = eglCreateContext(egl_display, egl_config, EGL_NO_CONTEXT, context);
  egl_idle = eglCreatePbufferSurface(egl_display, egl_config, idle);
  if (!eglMakeCurrent(egl_display, egl_idle, egl_idle, egl_context)) die("cannot create an OpenGL ES 3 context");
  const char *has = eglQueryString(egl_display, EGL_EXTENSIONS);
  if (has && strstr(has, "EGL_MESA_image_dma_buf_export")) {
    export_query = (PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC)eglGetProcAddress("eglExportDMABUFImageQueryMESA");
    export_image = (PFNEGLEXPORTDMABUFIMAGEMESAPROC)eglGetProcAddress("eglExportDMABUFImageMESA");
  }
  program = glCreateProgram();
  glAttachShader(program, compile(GL_VERTEX_SHADER, vertex_source));
  glAttachShader(program, compile(GL_FRAGMENT_SHADER, fragment_source));
  glLinkProgram(program);
#define LOC(name) loc.name = glGetUniformLocation(program, #name)
  LOC(res), LOC(rect), LOC(quad), LOC(uv), LOC(color), LOC(use_tex), LOC(radius), LOC(border), LOC(soft), LOC(alpha);
#undef LOC
}

static void read_config(void) {
  FILE *f = popen("umbriel config get overview.zoom; umbriel config get overview.background_blur; umbriel config get appearance.blur.enabled", "r");
  double z;
  char blur[8] = "", enabled[8] = "";
  if (f && fscanf(f, "%lf %7s %7s", &z, blur, enabled) >= 1 && z >= .1 && z <= .75) overview_zoom = z;
  overview_blur = strcmp(blur, "false") && strcmp(enabled, "false");
  if (f) pclose(f);
}

// -: events

static void on_overview(bool open) {
  double t = now();
  bool first = !overview_known;
  if (overview_awaited) {
    overview_awaited = open != overview_open; // until the last of them is in
    return;
  }
  if (!first && open == overview_open) return;
  overview_turned(open);
  if (first) return;
  bool second = t - first_tap < opt_double_tap;
  first_tap = second || (shown && !leaving) ? 0 : t; // on the open map a tap only takes a step back
  if (second) {
    show();
    return;
  }
  if (shown && leaving && fade.to == 0) hide(); // landed, and only fading: the blur is off, so it cannot go on from here
  if (shown) {
    if (!drawn) return;
    if (open)
      leave(VIEW_OVERVIEW, active_ws()); // one tap from the map goes back a step
    else if (leaving && view == VIEW_OVERVIEW)
      leave(VIEW_DESKTOP, active_ws());
    return;
  }
  warm = true, warm_until = open ? INFINITY : t + opt_double_tap;
  capture_all(true);
}

// The overview also closes when a window in it is clicked, and says nothing about why. But then the focus moves with it,
// so what looked like a second tap was none.
static bool was_a_click(void) {
  const Ws *ws = active_ws();
  return shown && (!drawn || taking_over) && ws && (strcmp(ws->id, last_space) || strcmp(ws->focused_window, last_window));
}

static void on_ipc_line(const char *line) {
  cJSON *root = cJSON_Parse(line);
  const char *event = js(root, "event");
  const cJSON *data = cJSON_GetObjectItem(root, "data");
  if (!strcmp(event, "overview")) {
    on_overview(jb(data, "open") && strcmp(js(data, "mode"), "spread"));
  } else if (!strcmp(event, "theme")) {
    const cJSON *border = cJSON_GetObjectItem(data, "border");
    parse_color(data, "accent_primary", &col_accent), parse_color(data, "text_primary", &col_text);
    parse_color(data, "background", &col_bg), parse_color(border, "unfocused", &col_border);
    parse_color(cJSON_GetObjectItem(data, "overview"), "background_tint", &col_tint);
    corner = jnum(data, "corner_radius");
    read_config();
    rerender();
  } else if (!strcmp(event, "outputs")) {
    parse_outputs(data);
  } else if (!strcmp(event, "workspaces")) {
    // A workspace held by the pointer keeps its previewed place until it is dropped.
    // ponytail: a workspace that changes during such a drag shows up with the next event
    if (!(dragging && !press_win)) parse_spaces(data);
  } else if (!strcmp(event, "windows")) {
    parse_windows(data);
    capture_new();
  }
  cJSON_Delete(root);
  link_windows();
  if (*pending.window) finish_drop();
  if (was_a_click()) hide();
  if (shown) {
    for (int i = 0; !leaving && i < n_spaces; i++) // dropping a window can bring up a workspace with a fullscreen one
      if (spaces[i]->active && !strcmp(spaces[i]->output, screen.name)) stack_for(spaces[i]);
    if (configured) relayout();
    request_draw();
  } else if (!surface && active_ws()) {
    open_surface(active_ws()->output);
  }
}

static void on_command(char *msg) {
  char connector[64];
  int at = 0, app;
  if (!strcmp(msg, "toggle"))
    toggle();
  else if (sscanf(msg, "wallpaper %63s %n", connector, &at) == 1 && at)
    set_wallpaper(connector, msg + at);
  else if (sscanf(msg, "icon %d %n", &app, &at) == 1 && at)
    set_icon(app, msg + at);
}

static struct sockaddr_un control_address(void) {
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  snprintf(a.sun_path, sizeof a.sun_path, "%s/overoverview-%s.sock", getenv("XDG_RUNTIME_DIR"), getenv("WAYLAND_DISPLAY"));
  return a;
}

int main(int argc, char **argv) {
  if (!getenv("XDG_RUNTIME_DIR") || !getenv("WAYLAND_DISPLAY")) die("needs a Wayland session");
  struct sockaddr_un addr = control_address();
  int control = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (argc > 2 && !strcmp(argv[1], "send")) {
    char msg[2048] = "";
    for (int i = 2; i < argc; i++) {
      size_t len = strlen(msg);
      snprintf(msg + len, sizeof msg - len, "%s%s", i > 2 ? " " : "", argv[i]);
    }
    if (sendto(control, msg, strlen(msg), 0, (struct sockaddr *)&addr, sizeof addr) < 0) die("not running");
    return 0;
  }
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--outside"))
      opt_outside = !strcmp(argv[i + 1], "empty") ? OUTSIDE_EMPTY : !strcmp(argv[i + 1], "stay") ? OUTSIDE_STAY : OUTSIDE_LAST;
    else if (!strcmp(argv[i], "--layout"))
      opt_grid = !strcmp(argv[i + 1], "grid");
    else if (!strcmp(argv[i], "--double-tap"))
      opt_double_tap = atoi(argv[i + 1]) / 1000.0;
    else if (!strcmp(argv[i], "--speed"))
      opt_speed = fmax(10, atoi(argv[i + 1])) / 100.0;
    else if (!strcmp(argv[i], "--padding"))
      opt_padding = fmax(0, atoi(argv[i + 1]));
    else if (!strcmp(argv[i], "--edges"))
      opt_edges = !strcmp(argv[i + 1], "new");
    else if (!strcmp(argv[i], "--corner"))
      opt_corner = fmax(0, atoi(argv[i + 1]));
    else if (!strcmp(argv[i], "--font"))
      opt_font = argv[i + 1];
    else if (!strcmp(argv[i], "--labels")) // a list of numbers, titles and icons
      opt_numbers = strstr(argv[i + 1], "numbers"), opt_titles = strstr(argv[i + 1], "titles"), opt_icons = strstr(argv[i + 1], "icons");
    else
      die("usage: overoverview [--layout vertical|grid] [--outside last|empty|stay] [--double-tap MS] [--speed PERCENT] "
          "[--padding PX] [--edges new|off] [--labels numbers,titles,icons] [--corner PX] [--font NAME] | send toggle");
  }
  unlink(addr.sun_path);
  if (bind(control, (struct sockaddr *)&addr, sizeof addr) < 0) die("cannot open the control socket");

  wl_list_init(&caps), wl_list_init(&wallpapers), wl_list_init(&wl_outs);
  display = wl_display_connect(NULL);
  if (!display) die("cannot connect to the compositor");
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  wl_display_roundtrip(display);
  if (!compositor || !shm || !seat || !layer_shell || !viewporter) die("the compositor lacks a required protocol");
  if (!toplevel_list || !source_manager || !copy_manager) die("the compositor cannot capture windows");
  wl_seat_add_listener(seat, &seat_listener, NULL);
  if (dmabuf) zwp_linux_dmabuf_v1_add_listener(dmabuf, &dmabuf_listener, NULL);
  if (effect_manager) ext_background_effect_manager_v1_add_listener(effect_manager, &effect_listener, NULL);
  ext_foreign_toplevel_list_v1_add_listener(toplevel_list, &toplevel_list_listener, NULL);
  xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  init_gl();
  read_config();
  wl_display_roundtrip(display);

  int ipc = ipc_connect();
  // Outputs first: the other snapshots are placed on them.
  static const char subscribe[] = "{\"cmd\":\"subscribe\",\"events\":[\"outputs\"]}\n"
                                  "{\"cmd\":\"subscribe\",\"events\":[\"theme\",\"workspaces\",\"windows\",\"overview\"]}\n";
  if (ipc < 0 || write(ipc, subscribe, sizeof subscribe - 1) < 0) die("OverOverview needs the Umbriel compositor");
  puts("ready");
  fflush(stdout);

  size_t used = 0, size = 1 << 16;
  char *input = malloc(size);
  for (;;) {
    while (wl_display_prepare_read(display) != 0) wl_display_dispatch_pending(display);
    wl_display_flush(display);
    int timeout = -1;
    if (shown && !drawn)
      timeout = 20;
    else if (warm && isfinite(warm_until))
      timeout = fmax(0, (warm_until - now()) * 1000) + 1;
    struct pollfd fds[] = {{wl_display_get_fd(display), POLLIN, 0}, {ipc, POLLIN, 0}, {control, POLLIN, 0}};
    int ready = poll(fds, 3, timeout);
    if (ready > 0 && fds[0].revents & POLLIN)
      wl_display_read_events(display);
    else
      wl_display_cancel_read(display);
    if (ready < 0 && errno != EINTR) break;
    if (ready < 0) continue;
    if (wl_display_dispatch_pending(display) < 0 || fds[0].revents & (POLLHUP | POLLERR)) break;
    if (fds[1].revents) {
      if (size - used < 1 << 15) input = realloc(input, size *= 2);
      ssize_t got = read(ipc, input + used, size - used - 1);
      if (got <= 0) break;
      used += got;
      char *start = input, *end;
      while ((end = memchr(start, '\n', input + used - start))) {
        *end = 0;
        on_ipc_line(start);
        start = end + 1;
      }
      used -= start - input;
      memmove(input, start, used);
    }
    if (fds[2].revents & POLLIN) {
      char msg[2048];
      ssize_t got = recv(control, msg, sizeof msg - 1, 0);
      if (got > 0) {
        msg[got] = 0;
        on_command(msg);
      }
    }
    if (shown && !drawn && egl_surface) request_draw();
    if (warm && now() > warm_until) {
      warm = false;
      if (!shown) capture_all(false);
    }
  }
  // Umbriel hung up. When it is still there, for example because a window closed at just the wrong moment, start over.
  unlink(addr.sun_path);
  sleep(1);
  execv("/proc/self/exe", argv);
  return 1;
}
