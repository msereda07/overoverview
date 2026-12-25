// Pure geometry for the map: springs, rows of tiles and drop slots. No Wayland, no GL.
#pragma once
#include <math.h>
#include <stdbool.h>

// Critically damped spring, stepped exactly, so it can be retargeted mid-flight at any frame rate.
typedef struct {
  double x, v, to;
} Spring;

static inline void spring_snap(Spring *s, double x) { *s = (Spring){x, 0, x}; }

static inline void spring_step(Spring *s, double omega, double dt) {
  double y = s->x - s->to, c = s->v + omega * y, e = exp(-omega * dt);
  s->x = s->to + (y + c * dt) * e;
  s->v = (s->v - c * omega * dt) * e;
}

static inline bool spring_moving(const Spring *s, double eps) {
  return fabs(s->x - s->to) > eps || fabs(s->v) > eps * 10;
}

typedef struct {
  double x, y, w, h;
} Rect;

// A window. Those of one block share a column: they stay stacked, in order. A negative block keeps its arrangement.
typedef struct {
  int block;
  double x, y, w, h; // on its workspace
  double px, py;     // in its row on the map
} Tile;

// A workspace on the map. Its tiles are sorted by block; without any, w and h are those of its placeholder.
typedef struct {
  Tile *tiles;
  int n;
  double w, h;
} Row;

#define MAX_CELLS 64

// Lays a workspace's tiles side by side with `pad` between them.
static inline void pack_row(Row *row, double pad) {
  if (!row->n) return;
  row->w = -pad, row->h = 0;
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0, end; i < row->n; i = end) {
      Tile *t = row->tiles;
      double left = 1e9, right = -1e9, top = 1e9, y = 0, height = 0;
      for (end = i; end < row->n && t[end].block == t[i].block; end++)
        left = fmin(left, t[end].x), right = fmax(right, t[end].x + t[end].w), top = fmin(top, t[end].y);
      if (pass) { // every column is known now, so center the shorter ones
        for (int k = i; k < end; k++) height = fmax(height, t[k].py + t[k].h);
        for (int k = i; k < end; k++) t[k].py += (row->h - height) / 2;
        continue;
      }
      for (int k = i; k < end; k++) {
        t[k].px = row->w + pad + t[k].x - left;
        t[k].py = t[k].block < 0 ? t[k].y - top : y;
        y += t[k].h + pad;
        row->h = fmax(row->h, t[k].py + t[k].h);
      }
      row->w += pad + right - left;
    }
  }
}

// Places n workspaces top to bottom like the compositor's overview, in up to max_cols columns, whichever count keeps
// them largest: `pad` pixels between everything, `side` pixels free on both sides of a row. Packs the rows, writes the
// cell each one is centered in, and returns the scale.
static inline double map_fit(Row *rows, int n, int max_cols, double pad, double side, double area_w, double area_h, double max_scale,
                             Rect *cells) {
  double best = 0;
  for (int per = n; per > 0 && (n + per - 1) / per <= max_cols; per--) {
    for (double lo = 0, hi = max_scale, s = hi; hi - lo > 1e-5; s = (lo + hi) / 2) {
      double cw[MAX_CELLS] = {0}, rh[MAX_CELLS] = {0}, w = -pad, h = -pad;
      for (int i = 0; i < n; i++) {
        pack_row(&rows[i], pad / s);
        cw[i / per] = fmax(cw[i / per], rows[i].w * s + 2 * side), rh[i % per] = fmax(rh[i % per], rows[i].h * s);
      }
      for (int c = 0; c * per < n; c++) w += cw[c] + pad;
      for (int r = 0; r < per; r++) h += rh[r] + pad;
      bool fits = w <= area_w && h <= area_h;
      *(fits ? &lo : &hi) = s;
      if (!fits || s <= best * 1.001) continue; // on a tie the taller map reads more like the overview
      best = s;
      double x = 0, spare = (area_w - w) / ((n + per - 1) / per); // side by side, the cells fill the whole width
      for (int c = 0; c * per < n; c++) {
        double y = (area_h - h) / 2;
        for (int r = 0; r < per && c * per + r < n; r++) {
          cells[c * per + r] = (Rect){x, y, cw[c] + spare, rh[r]};
          y += rh[r] + pad;
        }
        x += cw[c] + spare + pad;
      }
    }
  }
  for (int i = 0; i < n && best > 0; i++) pack_row(&rows[i], pad / best);
  return best;
}

// How many of the n column centers lie left of x: the slot a window dropped at x goes into.
static inline int drop_slot(const double *centers, int n, double x) {
  int slot = 0;
  for (int i = 0; i < n; i++) slot += centers[i] < x;
  return slot;
}

// How far the compositor's overview has zoomed out t seconds after it started opening, 0 to 1.
static inline double overview_progress(double t) {
  const double omega = 22;
  return t < 0 ? 0 : 1 - (1 + omega * t) * exp(-omega * t);
}
