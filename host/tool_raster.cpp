/*
 * Vacuula ESP32, Pillow port command-line tool
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Rasterizes shapes with the firmware's Pillow port, for
 * tests/compare_raster.py.
 *   tool_raster WIDTH HEIGHT < shapes.txt > out.bin
 * shapes.txt has one shape per line:
 *   polygon x y x y ...
 *   line WIDTH x y x y ...
 * The output is one byte per pixel, 0 or 255, row by row.
 */
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

#include "../src/core/pildraw.h"

int main(int argc, char** argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s WIDTH HEIGHT < shapes.txt > out.bin\n", argv[0]);
    return 2;
  }
  int width = atoi(argv[1]), height = atoi(argv[2]);
  Bitmap image(width, height);
  if (!image.ok()) {
    fprintf(stderr, "bad size\n");
    return 2;
  }
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream fields(line);
    std::string kind;
    fields >> kind;
    int line_width = 0;
    if (kind == "line") fields >> line_width;
    std::vector<PointF> points;
    double x, y;
    while (fields >> x >> y) points.push_back({x, y});
    if (kind == "polygon") pil::polygon(image, points);
    if (kind == "line") pil::line(image, points, line_width, true);
  }
  for (int row = 0; row < height; row++)
    for (int column = 0; column < width; column++) putchar(image.get(column, row) ? 255 : 0);
  return 0;
}
