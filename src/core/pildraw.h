/*
 * Vacuula ESP32, Pillow drawing port
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Ported from Pillow 12.2.0 (src/libImaging/Draw.c, src/_imaging.c and
 * src/PIL/ImageDraw.py), MIT-CMU licence, see the notice in pildraw.cpp.
 *
 * When a floor plan is promoted, upstream rasterizes the no-go lines and
 * cleaning zones with Pillow's ImageDraw and sends the images to the
 * robot. The robot obeys those pixels, so they have to come out exactly
 * the same here. This file carries over only the drawing paths upstream
 * uses: filled polygons, wide lines and the round joints between line
 * segments. tests/compare_raster.py checks it against real Pillow.
 *
 * Drawing goes into a 1-bit canvas: upstream only ever paints one ink
 * value onto a blank image, so one bit per pixel holds the same result in
 * an eighth of the memory (500 KB instead of 4 MB for a 2000 x 2000 map).
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

class Bitmap {
 public:
  /* Allocates a blank canvas; check ok() before drawing. */
  Bitmap(int width, int height);
  ~Bitmap();
  Bitmap(const Bitmap&) = delete;
  Bitmap& operator=(const Bitmap&) = delete;

  bool ok() const { return bits_ != nullptr; }
  int width() const { return width_; }
  int height() const { return height_; }

  /* Caller keeps x and y inside the canvas. */
  bool get(int x, int y) const {
    size_t bit_index = static_cast<size_t>(y) * static_cast<size_t>(width_) + static_cast<size_t>(x);
    return (bits_[bit_index >> 3] >> (bit_index & 7)) & 1;
  }
  /* Pillow's hline8(): clips to the canvas, then sets x_start..x_end
     inclusive on row y. */
  void hline(int x_start, int y, int x_end);
  /* Sets one pixel; ignored outside the canvas. */
  void point(int x, int y);
  /* True when nothing is set on row y (0 <= y < height). Most rows of a
     no-go or zone image are empty, and this checks one byte per eight
     pixels instead of each pixel. */
  bool row_is_empty(int y) const;

 private:
  int width_, height_;
  uint8_t* bits_;
};

using PointF = std::pair<double, double>;

namespace pil {

/* Coordinates beyond this are refused before drawing. The real ones are
   map pixels (0..4096). Without the limit, NaN or 1e300 would hit
   double-to-int conversions, which C++ leaves undefined. */
constexpr double MAX_COORDINATE = 1e6;

/* ImageDraw.polygon(xy, fill=ink, outline=ink), which is what upstream
   calls for cleaning zones and no-go areas. */
void polygon(Bitmap& image, const std::vector<PointF>& points);
/* ImageDraw.line(xy, fill=ink, width=width, joint="curve" or None), used
   for no-go lines. */
void line(Bitmap& image, const std::vector<PointF>& points, int width, bool joint_curve);

}  // namespace pil
