#undef NDEBUG
#include "layout.h"
#include <assert.h>
#include <stdio.h>

static bool apart(Rect a, Rect b, double gap) {
  gap -= 0.01;
  return a.x + a.w + gap <= b.x || b.x + b.w + gap <= a.x || a.y + a.h + gap <= b.y || b.y + b.h + gap <= a.y;
}

// Every tile lies inside the area, at least `pad` away from every other tile.
static void check_map(Row *rows, int n, int max_cols, double pad, double w, double h) {
  Rect cells[MAX_CELLS], all[256];
  double s = map_fit(rows, n, max_cols, pad, 30, w, h, 0.45, cells);
  int m = 0;
  assert(s > 0 && s <= 0.45);
  for (int i = 0; i < n; i++) {
    double x = cells[i].x + (cells[i].w - rows[i].w * s) / 2, y = cells[i].y + (cells[i].h - rows[i].h * s) / 2;
    if (max_cols == 1) assert(cells[i].x == 0 && fabs(cells[i].w - w) < 0.01 && (!i || cells[i].y > cells[i - 1].y));
    if (!rows[i].n) all[m++] = (Rect){x, y, rows[i].w * s, rows[i].h * s};
    for (int k = 0; k < rows[i].n; k++) {
      const Tile *t = &rows[i].tiles[k];
      all[m++] = (Rect){x + t->px * s, y + t->py * s, t->w * s, t->h * s};
    }
  }
  for (int i = 0; i < m; i++) {
    assert(all[i].x >= 29.9 && all[i].y >= -0.01 && all[i].x + all[i].w <= w - 29.9 && all[i].y + all[i].h <= h + 0.01);
    for (int k = 0; k < i; k++) assert(apart(all[i], all[k], pad));
  }
}

int main(void) {
  Spring s = {0, 0, 100};
  double prev = 0;
  for (int i = 0; i < 200; i++) {
    spring_step(&s, 20, 1 / 170.0);
    assert(s.x >= prev && s.x <= 100.0001); // no overshoot
    prev = s.x;
  }
  assert(!spring_moving(&s, 0.1));
  Spring a = {0, 0, 1}, b = a; // same path at any frame rate
  spring_step(&a, 20, 0.1);
  for (int i = 0; i < 10; i++) spring_step(&b, 20, 0.01);
  assert(fabs(a.x - b.x) < 1e-9);

  Row empty[MAX_CELLS];
  for (int i = 0; i < MAX_CELLS; i++) empty[i] = (Row){NULL, 0, 2540, 1376};
  for (int n = 1; n <= MAX_CELLS; n++) check_map(empty, n, n, 8, 2512, 1380);
  for (int n = 1; n <= 20; n++) check_map(empty, n, 1, 8, 2512, 1380);

  // A scrolled strip of three, one column of two, a floating window on top of a tiled one, and nothing.
  Tile strip[] = {{0, -2542, 54, 2540, 1376, 0, 0}, {1, 10, 54, 2540, 1376, 0, 0}, {2, 2562, 54, 1264, 1376, 0, 0}};
  Tile stack[] = {{0, 10, 54, 1264, 684, 0, 0}, {0, 10, 746, 1264, 684, 0, 0}, {1, 1286, 54, 1264, 1376, 0, 0}};
  Tile floats[] = {{0, 10, 54, 2540, 1376, 0, 0}, {1000, 700, 300, 900, 650, 0, 0}};
  Row rows[] = {{strip, 3, 0, 0}, {stack, 3, 0, 0}, {floats, 2, 0, 0}, {NULL, 0, 2540, 1376}};
  for (int pad = 0; pad <= 64; pad += 16) check_map(rows, 4, 1, pad, 2512, 1380), check_map(rows, 4, 4, pad, 2512, 1380);
  pack_row(&rows[2], 10);
  assert(rows[2].w == 2540 + 10 + 900 && floats[1].px == 2550 && floats[1].py == (1376 - 650) / 2.0);
  Tile split[] = {{-1, 10, 54, 1264, 1376, 0, 0}, {-1, 1286, 54, 1264, 600, 0, 0}}; // other layouts keep their arrangement
  Row natural = {split, 2, 0, 0};
  pack_row(&natural, 50);
  assert(split[1].px == 1276 && split[1].py == 0 && natural.h == 1376);

  double centers[] = {100, 300, 500};
  assert(drop_slot(centers, 3, 50) == 0 && drop_slot(centers, 3, 301) == 2 && drop_slot(centers, 3, 900) == 3);
  assert(drop_slot(centers, 0, 10) == 0);
  assert(overview_progress(-1) == 0 && overview_progress(1) > 0.999);
  puts("layout ok");
}
