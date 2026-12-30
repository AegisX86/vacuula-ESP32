/*
 * Vacuula ESP32, zlib compressor for run-length data
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Promote sends the robot a no-go image, one image per cleaning zone and a
 * patched path map, each a 2000 x 2000 map of 4 to 8 MB that is almost
 * entirely long runs of one byte value. A general-purpose compressor
 * looks at every byte, which took the ESP32 about 2 seconds per image
 * (0.3.4 logs), so every extra zone made promote 2 seconds slower.
 *
 * This compressor only finds runs: each run becomes its first byte,
 * then "repeat the previous byte" matches of up to 258 bytes. The work
 * is per run, not per byte, and an image's runs are known straight from
 * the drawing without looking at its bytes at all (add_run).
 *
 * The output is a standard zlib stream (RFC 1950 / 1951) that any
 * inflater reads: dynamic Huffman blocks whose codes are built from the
 * runs actually seen, so a 1-bit code says "258 more of the same".
 * An empty 2000 x 2000 image comes out at about 8 KB.
 *
 * References:
 *   RFC 1950 (zlib format), RFC 1951 (deflate format)
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "psram.h"

class RunLengthDeflater {
 public:
  RunLengthDeflater();

  /* Append bytes. Consecutive equal bytes are joined into runs,
     including across calls. */
  bool write(const void* data, size_t size);
  /* Append `count` copies of `value`, without touching them one by one. */
  bool add_run(uint8_t value, uint64_t count);
  /* End the stream and move the zlib bytes into `out`. False if memory
     ran out at any point. */
  bool finish(std::string& out);

 private:
  struct Run {
    uint8_t value;
    uint32_t count;
  };

  bool push_run(uint8_t value, uint64_t count);
  bool flush_block(bool final_block);
  void update_checksum(uint8_t value, uint64_t count);
  void put_bits(uint32_t bits, int bit_count);

  pvector<Run> runs_;           /* runs waiting for the next block */
  bool have_pending_ = false;   /* a run that may still grow */
  uint8_t pending_value_ = 0;
  uint64_t pending_count_ = 0;

  uint32_t adler_a_ = 1, adler_b_ = 0;  /* Adler-32 of everything written */

  std::string out_;
  uint64_t bit_buffer_ = 0;
  int bit_count_ = 0;
  bool failed_ = false;
};
