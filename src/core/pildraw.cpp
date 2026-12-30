/*
 * Vacuula ESP32, Pillow drawing port
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Design notes:
 *   The functions inside the anonymous namespace are Pillow's C code,
 *   carried over line by line. They keep Pillow's names (polygon_generic,
 *   ImagingDrawWideLine, quarter_next...), its short variable names and
 *   its exact mix of float and double, so they can be read side by side
 *   with Draw.c and so the rounding is the same. "Cleaning up" this code
 *   would change which pixels get drawn. The only changes are the target
 *   (a Bitmap instead of an Imaging struct) and leaving out what upstream
 *   never reaches (other image modes, alpha, outlines).
 *
 *   Fused multiply-add must stay off: it rounds differently from Pillow's
 *   own build. platformio.ini passes -ffp-contract=off for the whole
 *   firmware, and the pragma below makes sure of it for this file.
 *
 * References:
 *   https://github.com/python-pillow/Pillow/blob/12.2.0/src/libImaging/Draw.c
 *   https://github.com/python-pillow/Pillow/blob/12.2.0/src/PIL/ImageDraw.py
 *
 * Licence of the ported code:
 *
 * The Python Imaging Library (PIL) is
 *     Copyright (c) 1997-2011 by Secret Labs AB
 *     Copyright (c) 1995-2011 by Fredrik Lundh and contributors
 * Pillow is the friendly PIL fork. It is
 *     Copyright (c) 2010 by Jeffrey 'Alex' Clark and contributors
 *
 * Like PIL, Pillow is licensed under the open source MIT-CMU License:
 *
 * By obtaining, using, and/or copying this software and/or its associated
 * documentation, you agree that you have read, understood, and will comply
 * with the following terms and conditions:
 *
 * Permission to use, copy, modify and distribute this software and its
 * documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies, and that
 * both that copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Secret Labs AB or the author not be
 * used in advertising or publicity pertaining to distribution of the software
 * without specific, written prior permission.
 *
 * SECRET LABS AB AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS
 * SOFTWARE, INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS.
 * IN NO EVENT SHALL SECRET LABS AB OR THE AUTHOR BE LIABLE FOR ANY SPECIAL,
 * INDIRECT OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#pragma GCC optimize("fp-contract=off")

#include "pildraw.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "platform.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

Bitmap::Bitmap(int width, int height) : width_(width), height_(height), bits_(nullptr) {
  if (width <= 0 || height <= 0) return;
  size_t byte_count = (static_cast<size_t>(width) * static_cast<size_t>(height) + 7) / 8;
  bits_ = static_cast<uint8_t*>(plat::big_alloc(byte_count));
  if (bits_) memset(bits_, 0, byte_count);
}

Bitmap::~Bitmap() { plat::big_free(bits_); }

void Bitmap::point(int x, int y) {
  if (x < 0 || x >= width_ || y < 0 || y >= height_) return;
  size_t bit_index = static_cast<size_t>(y) * static_cast<size_t>(width_) + static_cast<size_t>(x);
  bits_[bit_index >> 3] |= static_cast<uint8_t>(1u << (bit_index & 7));
}

void Bitmap::hline(int x_start, int y, int x_end) {
  if (y < 0 || y >= height_) return;
  if (x_start < 0) {
    x_start = 0;
  } else if (x_start >= width_) {
    return;
  }
  if (x_end < 0) {
    return;
  } else if (x_end >= width_) {
    x_end = width_ - 1;
  }
  size_t row_start = static_cast<size_t>(y) * static_cast<size_t>(width_);
  for (int x = x_start; x <= x_end; x++) {
    size_t bit_index = row_start + static_cast<size_t>(x);
    bits_[bit_index >> 3] |= static_cast<uint8_t>(1u << (bit_index & 7));
  }
}

bool Bitmap::row_is_empty(int y) const {
  if (width_ <= 0) return true;
  /* Bits are numbered from the lowest bit of each byte, as in get() */
  const size_t first_bit = static_cast<size_t>(y) * static_cast<size_t>(width_);
  const size_t last_bit = first_bit + static_cast<size_t>(width_) - 1;
  const size_t first_byte = first_bit >> 3, last_byte = last_bit >> 3;
  const uint8_t first_byte_mask = static_cast<uint8_t>(0xFFu << (first_bit & 7));  /* bits from first_bit up */
  const uint8_t last_byte_mask = static_cast<uint8_t>(0xFFu >> (7 - (last_bit & 7)));  /* bits up to last_bit */
  if (first_byte == last_byte) return (bits_[first_byte] & first_byte_mask & last_byte_mask) == 0;
  if (bits_[first_byte] & first_byte_mask) return false;
  for (size_t byte_index = first_byte + 1; byte_index < last_byte; byte_index++)
    if (bits_[byte_index]) return false;
  return (bits_[last_byte] & last_byte_mask) == 0;
}

/* ---- Pillow's C code (names and types kept, see the design notes) ---- */

namespace {

#define ROUND_UP(f) ((int)((f) >= 0.0 ? floor((f) + 0.5F) : -floor(fabs(f) + 0.5F)))
#define ROUND_DOWN(f) ((int)((f) >= 0.0 ? ceil((f) - 0.5F) : -ceil(fabs(f) - 0.5F)))

struct Edge {
  int d;
  int x0, y0;
  int xmin, ymin, xmax, ymax;
  float dx;
};

int x_cmp(const void* x0, const void* x1) {
  float diff = *((const float*)x0) - *((const float*)x1);
  if (diff < 0) {
    return -1;
  } else if (diff > 0) {
    return 1;
  } else {
    return 0;
  }
}

/* polygon_generic() for 8-bit images without alpha (hasAlpha == 0) */
int polygon_generic(Bitmap& im, int n, Edge* e) {
  int edge_count = 0;
  int ymin = im.height() - 1;
  int ymax = 0;
  int i, j, k;
  float adjacent_line_x, adjacent_line_x_other_edge;

  if (n <= 0) {
    return 0;
  }

  Edge** edge_table = (Edge**)calloc(n, sizeof(Edge*));
  if (!edge_table) {
    return -1;
  }

  for (i = 0; i < n; i++) {
    if (ymin > e[i].ymin) {
      ymin = e[i].ymin;
    }
    if (ymax < e[i].ymax) {
      ymax = e[i].ymax;
    }
    if (e[i].ymin == e[i].ymax) {
      im.hline(e[i].xmin, e[i].ymin, e[i].xmax);
      continue;
    }
    edge_table[edge_count++] = (e + i);
  }
  if (ymin < 0) {
    ymin = 0;
  }
  if (ymax > im.height()) {
    ymax = im.height();
  }

  float* xx = (float*)calloc(edge_count * 2 > 0 ? edge_count * 2 : 1, sizeof(float));
  if (!xx) {
    free(edge_table);
    return -1;
  }
  for (; ymin <= ymax; ymin++) {
    j = 0;
    for (i = 0; i < edge_count; i++) {
      Edge* current = edge_table[i];
      if (ymin >= current->ymin && ymin <= current->ymax) {
        xx[j++] = (ymin - current->y0) * current->dx + current->x0;

        if (ymin == current->ymax && ymin < ymax) {
          /* Needed to draw consistent polygons */
          xx[j] = xx[j - 1];
          j++;
        } else if ((ymin == current->ymin || ymin == current->ymax) && current->dx != 0) {
          /* Connect discontiguous corners */
          for (k = 0; k < i; k++) {
            Edge* other_edge = edge_table[k];
            if ((ymin != other_edge->ymin && ymin != other_edge->ymax) || other_edge->dx == 0) {
              continue;
            }
            /* Check if the two edges join to make a corner */
            if (roundf(xx[j - 1]) == roundf((ymin - other_edge->y0) * other_edge->dx + other_edge->x0)) {
              /* Determine points from the edges on the next row */
              /* Or if this is the last row, check the previous row */
              int offset = ymin == current->ymax ? -1 : 1;
              adjacent_line_x = (ymin + offset - current->y0) * current->dx + current->x0;
              if (ymin + offset >= other_edge->ymin && ymin + offset <= other_edge->ymax) {
                adjacent_line_x_other_edge = (ymin + offset - other_edge->y0) * other_edge->dx + other_edge->x0;
                if (xx[j - 1] > adjacent_line_x + 1 && xx[j - 1] > adjacent_line_x_other_edge + 1) {
                  xx[j - 1] = roundf((float)fmax((double)adjacent_line_x, (double)adjacent_line_x_other_edge)) + 1;
                } else if (xx[j - 1] < adjacent_line_x - 1 && xx[j - 1] < adjacent_line_x_other_edge - 1) {
                  xx[j - 1] = roundf((float)fmin((double)adjacent_line_x, (double)adjacent_line_x_other_edge)) - 1;
                }
                break;
              }
            }
          }
        }
      }
    }
    qsort(xx, j, sizeof(float), x_cmp);
    for (i = 1; i < j; i += 2) {
      im.hline(ROUND_UP(xx[i - 1]), ymin, ROUND_DOWN(xx[i]));
    }
  }

  free(xx);
  free(edge_table);
  return 0;
}

void add_edge(Edge* e, int x0, int y0, int x1, int y1) {
  if (x0 <= x1) {
    e->xmin = x0, e->xmax = x1;
  } else {
    e->xmin = x1, e->xmax = x0;
  }

  if (y0 <= y1) {
    e->ymin = y0, e->ymax = y1;
  } else {
    e->ymin = y1, e->ymax = y0;
  }

  if (y0 == y1) {
    e->d = 0;
    e->dx = 0.0;
  } else {
    e->dx = ((float)(x1 - x0)) / (y1 - y0);
    if (y0 == e->ymin) {
      e->d = 1;
    } else {
      e->d = -1;
    }
  }

  e->x0 = x0;
  e->y0 = y0;
}

int ImagingDrawWideLine(Bitmap& im, int x0, int y0, int x1, int y1, int width) {
  int dx, dy;
  double big_hypotenuse, small_hypotenuse, ratio_max, ratio_min;
  int dxmin, dxmax, dymin, dymax;
  Edge e[4];

  dx = x1 - x0;
  dy = y1 - y0;
  if (dx == 0 && dy == 0) {
    im.point(x0, y0);
    return 0;
  }

  big_hypotenuse = hypot(dx, dy);
  small_hypotenuse = (width - 1) / 2.0;
  ratio_max = ROUND_UP(small_hypotenuse) / big_hypotenuse;
  ratio_min = ROUND_DOWN(small_hypotenuse) / big_hypotenuse;

  dxmin = ROUND_DOWN(ratio_min * dy);
  dxmax = ROUND_DOWN(ratio_max * dy);
  dymin = ROUND_DOWN(ratio_min * dx);
  dymax = ROUND_DOWN(ratio_max * dx);
  {
    int vertices[4][2] = {
        {x0 - dxmin, y0 + dymax}, {x1 - dxmin, y1 + dymax}, {x1 + dxmax, y1 - dymin}, {x0 + dxmax, y0 - dymin}};

    add_edge(e + 0, vertices[0][0], vertices[0][1], vertices[1][0], vertices[1][1]);
    add_edge(e + 1, vertices[1][0], vertices[1][1], vertices[2][0], vertices[2][1]);
    add_edge(e + 2, vertices[2][0], vertices[2][1], vertices[3][0], vertices[3][1]);
    add_edge(e + 3, vertices[3][0], vertices[3][1], vertices[0][0], vertices[0][1]);

    polygon_generic(im, 4, e);
  }
  return 0;
}

/* ImagingDrawPolygon(..., fill=1, width=0) */
int ImagingDrawPolygonFill(Bitmap& im, int count, const int* xy) {
  int i, n, x0, y0, x1, y1;
  if (count <= 0) {
    return 0;
  }
  Edge* e = (Edge*)calloc(count, sizeof(Edge));
  if (!e) {
    return -1;
  }
  for (i = n = 0; i < count - 1; i++) {
    x0 = xy[i * 2];
    y0 = xy[i * 2 + 1];
    x1 = xy[i * 2 + 2];
    y1 = xy[i * 2 + 3];
    if (y0 == y1 && i != 0 && y0 == xy[i * 2 - 1]) {
      /* This is a horizontal line, */
      /* that immediately follows another horizontal line */
      Edge* last_e = &e[n - 1];
      if (x1 > x0 && x0 > xy[i * 2 - 2]) {
        /* They are both increasing in x */
        last_e->xmax = x1;
        continue;
      } else if (x1 < x0 && x0 < xy[i * 2 - 2]) {
        /* They are both decreasing in x */
        last_e->xmin = x1;
        continue;
      }
    }
    add_edge(&e[n++], x0, y0, x1, y1);
  }
  if (xy[i * 2] != xy[0] || xy[i * 2 + 1] != xy[1]) {
    add_edge(&e[n++], xy[i * 2], xy[i * 2 + 1], xy[0], xy[1]);
  }
  polygon_generic(im, n, e);
  free(e);
  return 0;
}

/* ---- ellipse / pie ------------------------------------------------------- */

struct quarter_state {
  int32_t a, b, cx, cy, ex, ey;
  int64_t a2, b2, a2b2;
  int8_t finished;
};

void quarter_init(quarter_state* s, int32_t a, int32_t b) {
  if (a < 0 || b < 0) {
    s->finished = 1;
  } else {
    s->a = a;
    s->b = b;
    s->cx = a;
    s->cy = b % 2;
    s->ex = a % 2;
    s->ey = b;
    s->a2 = a * a;
    s->b2 = b * b;
    s->a2b2 = s->a2 * s->b2;
    s->finished = 0;
  }
}

int64_t quarter_delta(quarter_state* s, int64_t x, int64_t y) { return llabs(s->a2 * y * y + s->b2 * x * x - s->a2b2); }

int8_t quarter_next(quarter_state* s, int32_t* ret_x, int32_t* ret_y) {
  if (s->finished) {
    return -1;
  }
  *ret_x = s->cx;
  *ret_y = s->cy;
  if (s->cx == s->ex && s->cy == s->ey) {
    s->finished = 1;
  } else {
    int32_t nx = s->cx;
    int32_t ny = s->cy + 2;
    int64_t ndelta = quarter_delta(s, nx, ny);
    if (nx > 1) {
      int64_t newdelta = quarter_delta(s, s->cx - 2, s->cy + 2);
      if (ndelta > newdelta) {
        nx = s->cx - 2;
        ny = s->cy + 2;
        ndelta = newdelta;
      }
      newdelta = quarter_delta(s, s->cx - 2, s->cy);
      if (ndelta > newdelta) {
        nx = s->cx - 2;
        ny = s->cy;
      }
    }
    s->cx = nx;
    s->cy = ny;
  }
  return 0;
}

struct ellipse_state {
  quarter_state st_o, st_i;
  int32_t py, pl, pr;
  int32_t cy[4], cl[4], cr[4];
  int8_t bufcnt;
  int8_t finished;
  int8_t leftmost;
};

void ellipse_init(ellipse_state* s, int32_t a, int32_t b, int32_t w) {
  s->bufcnt = 0;
  s->leftmost = a % 2;
  quarter_init(&s->st_o, a, b);
  if (w < 1 || quarter_next(&s->st_o, &s->pr, &s->py) == -1) {
    s->finished = 1;
  } else {
    s->finished = 0;
    quarter_init(&s->st_i, a - 2 * (w - 1), b - 2 * (w - 1));
    s->pl = s->leftmost;
  }
}

int8_t ellipse_next(ellipse_state* s, int32_t* ret_x0, int32_t* ret_y, int32_t* ret_x1) {
  if (s->bufcnt == 0) {
    if (s->finished) {
      return -1;
    }
    int32_t y = s->py;
    int32_t l = s->pl;
    int32_t r = s->pr;
    int32_t cx = 0, cy = 0;
    int8_t next_ret;
    while ((next_ret = quarter_next(&s->st_o, &cx, &cy)) != -1 && cy <= y) {
    }
    if (next_ret == -1) {
      s->finished = 1;
    } else {
      s->pr = cx;
      s->py = cy;
    }
    while ((next_ret = quarter_next(&s->st_i, &cx, &cy)) != -1 && cy <= y) {
      l = cx;
    }
    s->pl = next_ret == -1 ? s->leftmost : cx;

    if ((l > 0 || l < r) && y > 0) {
      s->cl[s->bufcnt] = l == 0 ? 2 : l;
      s->cy[s->bufcnt] = y;
      s->cr[s->bufcnt] = r;
      ++s->bufcnt;
    }
    if (y > 0) {
      s->cl[s->bufcnt] = -r;
      s->cy[s->bufcnt] = y;
      s->cr[s->bufcnt] = -l;
      ++s->bufcnt;
    }
    if (l > 0 || l < r) {
      s->cl[s->bufcnt] = l == 0 ? 2 : l;
      s->cy[s->bufcnt] = -y;
      s->cr[s->bufcnt] = r;
      ++s->bufcnt;
    }
    s->cl[s->bufcnt] = -r;
    s->cy[s->bufcnt] = -y;
    s->cr[s->bufcnt] = -l;
    ++s->bufcnt;
  }
  --s->bufcnt;
  *ret_x0 = s->cl[s->bufcnt];
  *ret_y = s->cy[s->bufcnt];
  *ret_x1 = s->cr[s->bufcnt];
  return 0;
}

enum clip_type { CT_AND, CT_OR, CT_CLIP };

struct clip_node {
  clip_type type;
  double a, b, c;
  clip_node* l;
  clip_node* r;
};

struct event_list {
  int32_t x;
  int8_t type;
  event_list* next;
};

int clip_tree_do_clip(clip_node* root, int32_t x0, int32_t y, int32_t x1, event_list** ret) {
  if (root == nullptr) {
    event_list* start = new event_list;
    event_list* end = new event_list;
    start->x = x0;
    start->type = 1;
    start->next = end;
    end->x = x1;
    end->type = -1;
    end->next = nullptr;
    *ret = start;
    return 0;
  }
  if (root->type == CT_CLIP) {
    double eps = 1e-9;
    double A = root->a;
    double B = root->b;
    double C = root->c;
    if (fabs(A) < eps) {
      if (B * y + C < -eps) {
        x0 = 1;
        x1 = 0;
      }
    } else {
      /* X of intersection */
      double ix = -(B * y + C) / A;
      if (A * x0 + B * y + C < eps) {
        x0 = lround(fmax(x0, ix));
      }
      if (A * x1 + B * y + C < eps) {
        x1 = lround(fmin(x1, ix));
      }
    }
    if (x0 <= x1) {
      event_list* start = new event_list;
      event_list* end = new event_list;
      start->x = x0;
      start->type = 1;
      start->next = end;
      end->x = x1;
      end->type = -1;
      end->next = nullptr;
      *ret = start;
    } else {
      *ret = nullptr;
    }
    return 0;
  }
  if (root->type == CT_OR || root->type == CT_AND) {
    event_list* l1;
    event_list* l2;
    clip_tree_do_clip(root->l, x0, y, x1, &l1);
    clip_tree_do_clip(root->r, x0, y, x1, &l2);
    *ret = nullptr;
    event_list* tail = nullptr;
    int32_t k1 = 0;
    int32_t k2 = 0;
    while (l1 != nullptr || l2 != nullptr) {
      event_list* t;
      if (l2 == nullptr || (l1 != nullptr && (l1->x < l2->x || (l1->x == l2->x && l1->type > l2->type)))) {
        t = l1;
        k1 += t->type;
        l1 = l1->next;
      } else {
        t = l2;
        k2 += t->type;
        l2 = l2->next;
      }
      t->next = nullptr;
      if ((root->type == CT_OR &&
           ((t->type == 1 && (tail == nullptr || tail->type == -1)) || (t->type == -1 && k1 == 0 && k2 == 0))) ||
          (root->type == CT_AND && ((t->type == 1 && (tail == nullptr || tail->type == -1) && k1 > 0 && k2 > 0) ||
                                    (t->type == -1 && tail != nullptr && tail->type == 1 && (k1 == 0 || k2 == 0))))) {
        if (tail == nullptr) {
          *ret = t;
        } else {
          tail->next = t;
        }
        tail = t;
      } else {
        delete t;
      }
    }
    return 0;
  }
  *ret = nullptr;
  return 0;
}

struct clip_ellipse_state {
  ellipse_state st;
  clip_node* root;
  clip_node nodes[7];
  int32_t node_count;
  event_list* head;
  int32_t y;
};

void normalize_angles(float* al, float* ar) {
  if (*ar - *al >= 360) {
    *al = 0;
    *ar = 360;
  } else {
    /* Same promotions as the C original: float subtractions, double fmod. */
    *al = (float)fmod(*al < 0 ? 360 - (fmod((double)(-*al), 360.0)) : (double)*al, 360.0);
    *ar = (float)(*al + fmod(*ar < *al ? 360 - fmod((double)(*al - *ar), 360.0) : (double)(*ar - *al), 360.0));
  }
}

void pie_init(clip_ellipse_state* s, int32_t a, int32_t b, int32_t w, float al, float ar) {
  ellipse_init(&s->st, a, b, w);

  s->head = nullptr;
  s->node_count = 0;

  /* line equations for pie sides */
  double xl = a * cos(al * M_PI / 180.0), xr = a * cos(ar * M_PI / 180.0);
  double yl = b * sin(al * M_PI / 180.0), yr = b * sin(ar * M_PI / 180.0);

  clip_node* lc = s->nodes + s->node_count++;
  clip_node* rc = s->nodes + s->node_count++;
  lc->l = lc->r = rc->l = rc->r = nullptr;
  lc->type = rc->type = CT_CLIP;
  lc->a = -yl;
  lc->b = xl;
  lc->c = 0;
  rc->a = yr;
  rc->b = -xr;
  rc->c = 0;

  s->root = s->nodes + s->node_count++;
  s->root->l = lc;
  s->root->r = rc;
  s->root->type = ar - al < 180 ? CT_AND : CT_OR;

  /* add one more semiplane to avoid spikes */
  if (ar - al < 90) {
    clip_node* old_root = s->root;
    clip_node* spike_clipper = s->nodes + s->node_count++;
    s->root = s->nodes + s->node_count++;
    s->root->l = old_root;
    s->root->r = spike_clipper;
    s->root->type = CT_AND;

    spike_clipper->l = spike_clipper->r = nullptr;
    spike_clipper->type = CT_CLIP;
    spike_clipper->a = (xl + xr) / 2.0;
    spike_clipper->b = (yl + yr) / 2.0;
    spike_clipper->c = 0;
  }
}

void clip_ellipse_free(clip_ellipse_state* s) {
  while (s->head != nullptr) {
    event_list* t = s->head;
    s->head = s->head->next;
    delete t;
  }
}

int8_t clip_ellipse_next(clip_ellipse_state* s, int32_t* ret_x0, int32_t* ret_y, int32_t* ret_x1) {
  int32_t x0, y, x1;
  while (s->head == nullptr && ellipse_next(&s->st, &x0, &y, &x1) >= 0) {
    clip_tree_do_clip(s->root, x0, y, x1, &s->head);
    s->y = y;
  }
  if (s->head != nullptr) {
    *ret_y = s->y;
    event_list* t = s->head;
    s->head = s->head->next;
    *ret_x0 = t->x;
    delete t;
    t = s->head;
    s->head = s->head->next;
    *ret_x1 = t->x;
    delete t;
    return 0;
  }
  return -1;
}

int ellipseNew(Bitmap& im, int x0, int y0, int x1, int y1, int fill, int width) {
  int a = x1 - x0;
  int b = y1 - y0;
  if (a < 0 || b < 0) {
    return 0;
  }
  if (fill) {
    width = a + b;
  }
  ellipse_state st;
  ellipse_init(&st, a, b, width);
  int32_t X0, Y, X1;
  while (ellipse_next(&st, &X0, &Y, &X1) != -1) {
    im.hline(x0 + (X0 + a) / 2, y0 + (Y + b) / 2, x0 + (X1 + a) / 2);
  }
  return 0;
}

int pieNew(Bitmap& im, int x0, int y0, int x1, int y1, float start, float end, int width) {
  int a = x1 - x0;
  int b = y1 - y0;
  if (a < 0 || b < 0) {
    return 0;
  }
  clip_ellipse_state st;
  pie_init(&st, a, b, width, start, end);
  int32_t X0, Y, X1;
  while (clip_ellipse_next(&st, &X0, &Y, &X1) >= 0) {
    im.hline(x0 + (X0 + a) / 2, y0 + (Y + b) / 2, x0 + (X1 + a) / 2);
  }
  clip_ellipse_free(&st);
  return 0;
}

/* ImagingDrawPieslice(..., fill=1, width=0) */
int ImagingDrawPiesliceFill(Bitmap& im, int x0, int y0, int x1, int y1, float start, float end) {
  normalize_angles(&start, &end);
  if (start + 360 == end) {
    return ellipseNew(im, x0, y0, x1, y1, 1, 0);
  }
  if (start == end) {
    return 0;
  }
  return pieNew(im, x0, y0, x1, y1, start, end, x1 + y1 - x0 - y0);
}

/* ---- _imaging.c argument handling ----------------------------------------- */

void draw_lines(Bitmap& im, const std::vector<PointF>& xy, int width) {
  /* width > 1 branch of _draw_lines (upstream always uses 9 or 3) */
  for (size_t i = 0; i + 1 < xy.size(); i++) {
    if (width <= 1) {
      /* not used by Vacuula; Pillow would use Bresenham lines here */
      ImagingDrawWideLine(im, (int)xy[i].first, (int)xy[i].second, (int)xy[i + 1].first, (int)xy[i + 1].second, 1);
      continue;
    }
    ImagingDrawWideLine(im, (int)xy[i].first, (int)xy[i].second, (int)xy[i + 1].first, (int)xy[i + 1].second, width);
  }
}

void draw_pieslice(Bitmap& im, const PointF& p0, const PointF& p1, double start, double end) {
  if (p1.first < p0.first || p1.second < p0.second) return;  /* Pillow raises ValueError */
  ImagingDrawPiesliceFill(im, (int)p0.first, (int)p0.second, (int)p1.first, (int)p1.second, (float)start, (float)end);
}

/* ---- ImageDraw.py helpers ------------------------------------------------- */

/* Python's float % (sign follows the divisor) */
double py_mod(double x, double y) {
  double mod = fmod(x, y);
  if (mod != 0) {
    if ((y < 0) != (mod < 0)) mod += y;
  } else {
    mod = copysign(0.0, y);
  }
  return mod;
}

const double kRadToDeg = 180.0 / M_PI;  /* CPython math.degrees */
const double kDegToRad = M_PI / 180.0;  /* CPython math.radians */

}  /* namespace */

/* True when every coordinate is a finite number inside MAX_COORDINATE,
   so the int conversions in Pillow's code are well defined. */
static bool points_are_drawable(const std::vector<PointF>& points) {
  for (const PointF& point : points) {
    if (!std::isfinite(point.first) || !std::isfinite(point.second)) return false;
    if (fabs(point.first) > pil::MAX_COORDINATE || fabs(point.second) > pil::MAX_COORDINATE) return false;
  }
  return true;
}

namespace pil {

void polygon(Bitmap& image, const std::vector<PointF>& points) {
  /* Pillow raises for fewer than 2 points; there is nothing to draw */
  if (!image.ok() || points.size() < 2 || !points_are_drawable(points)) return;
  std::vector<int> integer_points(points.size() * 2);
  for (size_t i = 0; i < points.size(); i++) {
    /* _imaging.c truncates toward zero, like this cast */
    integer_points[2 * i] = static_cast<int>(points[i].first);
    integer_points[2 * i + 1] = static_cast<int>(points[i].second);
  }
  ImagingDrawPolygonFill(image, static_cast<int>(points.size()), integer_points.data());
}

void line(Bitmap& image, const std::vector<PointF>& points, int width, bool joint_curve) {
  if (!image.ok() || points.empty() || width < 1 || width > 1000 || !points_are_drawable(points)) return;
  draw_lines(image, points, width);
  if (!(joint_curve && width > 4)) return;

  /* ImageDraw.line(joint="curve"): a pie slice at every corner rounds off
     the gap that two wide segments leave between them. */
  for (size_t i = 1; i + 1 < points.size(); i++) {
    const PointF& point = points[i];
    double angles[2];
    const PointF* segments[2][2] = {{&points[i - 1], &point}, {&point, &points[i + 1]}};
    for (int segment = 0; segment < 2; segment++) {
      const PointF& start = *segments[segment][0];
      const PointF& end = *segments[segment][1];
      angles[segment] = py_mod(atan2(end.first - start.first, start.second - end.second) * kRadToDeg, 360.0);
    }
    if (angles[0] == angles[1]) {
      /* This is a straight line, so no joint is required */
      continue;
    }

    auto coord_at_angle = [&](const PointF& coord, double angle) {
      angle -= 90;
      double distance = width / 2.0 - 1;
      double offset_x = distance * cos(angle * kDegToRad);
      double offset_y = distance * sin(angle * kDegToRad);
      return PointF(coord.first + (offset_x > 0 ? floor(offset_x) : ceil(offset_x)),
                    coord.second + (offset_y > 0 ? floor(offset_y) : ceil(offset_y)));
    };

    bool flipped = (angles[1] > angles[0] && angles[1] - 180 > angles[0]) ||
                   (angles[1] < angles[0] && angles[1] + 180 > angles[0]);
    PointF corner_top_left(point.first - width / 2.0 + 1, point.second - width / 2.0 + 1);
    PointF corner_bottom_right(point.first + width / 2.0 - 1, point.second + width / 2.0 - 1);
    double start, end;
    if (flipped) {
      start = angles[1] + 90;
      end = angles[0] + 90;
    } else {
      start = angles[0] - 90;
      end = angles[1] - 90;
    }
    draw_pieslice(image, corner_top_left, corner_bottom_right, start - 90, end - 90);

    if (width > 8) {
      /* Cover potential gaps between the line and the joint */
      std::vector<PointF> gap;
      if (flipped) {
        gap = {coord_at_angle(point, angles[0] + 90), point, coord_at_angle(point, angles[1] + 90)};
      } else {
        gap = {coord_at_angle(point, angles[0] - 90), point, coord_at_angle(point, angles[1] - 90)};
      }
      line(image, gap, 3, false);
    }
  }
}

}  /* namespace pil */
