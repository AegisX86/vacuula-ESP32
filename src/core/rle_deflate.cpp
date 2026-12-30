/*
 * Vacuula ESP32, zlib compressor for run-length data
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * How a block is written (RFC 1951 section 3.2.7):
 *   1. Turn the buffered runs into symbols and count them: a literal for
 *      a run's first byte, then length codes for "repeat the previous
 *      byte" matches (distance 1), then up to two literals left over.
 *   2. Build Huffman code lengths from the counts, at most 15 bits.
 *   3. Write the block header: the code lengths, themselves run-length
 *      coded and Huffman coded with a third, small code.
 *   4. Write the symbols again, this time with their codes.
 *
 * Inflaters are picky about some details, and zlib's own encoder settles
 * them the same way as here: every code is complete (no unused bit
 * patterns), and the distance code always has two entries even though
 * only "distance 1" is ever used.
 */
#include "rle_deflate.h"

#include <algorithm>
#include <array>
#include <queue>
#include <utility>
#include <vector>

#include "platform.h"

namespace {

constexpr uint32_t ADLER_MODULUS = 65521;
constexpr size_t MAX_RUNS_PER_BLOCK = 16384;
constexpr int MAX_CODE_BITS = 15;              /* literal/length and distance codes */
constexpr int MAX_CODE_LENGTH_CODE_BITS = 7;   /* the code that codes the code lengths */
constexpr int LITERAL_LENGTH_SYMBOLS = 286;    /* 0..255 bytes, 256 end of block, 257..285 lengths */
constexpr int DISTANCE_SYMBOLS = 30;
constexpr int CODE_LENGTH_SYMBOLS = 19;
constexpr int END_OF_BLOCK = 256;
constexpr int MIN_MATCH = 3;
constexpr int MAX_MATCH = 258;

/* RFC 1951 3.2.5: the length codes 257..285 */
constexpr int LENGTH_BASE[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr int LENGTH_EXTRA_BITS[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                       2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};

/* RFC 1951 3.2.7: the order the code length code lengths are written in */
constexpr int CODE_LENGTH_ORDER[CODE_LENGTH_SYMBOLS] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

struct LengthCode {
  uint16_t symbol;
  uint8_t extra_bits;
  uint16_t extra_value;
};

/* Match length 3..258 to its symbol and extra bits, worked out once */
const LengthCode& length_code(int length) {
  static const std::array<LengthCode, MAX_MATCH + 1> table = [] {
    std::array<LengthCode, MAX_MATCH + 1> built{};
    for (int code = 0; code < 29; code++) {
      const int span = code == 28 ? 1 : (1 << LENGTH_EXTRA_BITS[code]);
      for (int offset = 0; offset < span; offset++) {
        int length = LENGTH_BASE[code] + offset;
        /* 258 also fits code 284 with all extra bits set, but RFC 1951
           gives it code 285, and zlib's inflater insists */
        if (length > MAX_MATCH || (length == MAX_MATCH && code != 28)) continue;
        built[length] = {static_cast<uint16_t>(257 + code), static_cast<uint8_t>(LENGTH_EXTRA_BITS[code]),
                         static_cast<uint16_t>(offset)};
      }
    }
    return built;
  }();
  return table[length];
}

/* Calls `literal(byte)` and `match(length)` for the symbols of one run.
   Every match copies the previous byte (distance 1), which after the
   run's first byte is the run's own value. */
template <typename OnLiteral, typename OnMatch>
void for_each_symbol(uint8_t value, uint32_t count, OnLiteral literal, OnMatch match) {
  if (count == 0) return;
  literal(value);
  uint32_t remaining = count - 1;
  while (remaining >= MIN_MATCH) {
    uint32_t length = remaining > MAX_MATCH ? MAX_MATCH : remaining;
    /* Never leave 1 or 2 bytes behind a full match when a shorter one
       lets the tail be a match too */
    if (remaining > MAX_MATCH && remaining - MAX_MATCH < MIN_MATCH) length = remaining - MIN_MATCH;
    match(static_cast<int>(length));
    remaining -= length;
  }
  while (remaining-- > 0) literal(value);
}

/* Huffman code lengths for `frequencies`, none longer than `max_bits`.
   Symbols with frequency 0 get length 0. With two or more used symbols
   the code is complete, which every inflater accepts. When the tree
   comes out too deep, the counts are halved and it is built again; a
   handful of rounds always flattens it. */
std::vector<uint8_t> code_lengths(std::vector<uint32_t> frequencies, int max_bits) {
  const int symbol_count = static_cast<int>(frequencies.size());
  std::vector<uint8_t> lengths(frequencies.size(), 0);
  for (;;) {
    /* Nodes 0..symbol_count-1 are the symbols, later ones are joins */
    std::vector<int> parent(frequencies.size() * 2, -1);
    using Entry = std::pair<uint64_t, int>;  /* (weight, node); ties go to the lower node */
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> queue;
    for (int symbol = 0; symbol < symbol_count; symbol++)
      if (frequencies[symbol]) queue.push({frequencies[symbol], symbol});
    if (queue.empty()) return lengths;
    if (queue.size() == 1) {
      lengths[queue.top().second] = 1;
      return lengths;
    }
    int next_node = symbol_count;
    while (queue.size() > 1) {
      Entry first = queue.top();
      queue.pop();
      Entry second = queue.top();
      queue.pop();
      parent[first.second] = next_node;
      parent[second.second] = next_node;
      queue.push({first.first + second.first, next_node});
      next_node++;
    }
    int deepest = 0;
    for (int symbol = 0; symbol < symbol_count; symbol++) {
      lengths[symbol] = 0;
      if (!frequencies[symbol]) continue;
      int depth = 0;
      for (int node = symbol; parent[node] != -1; node = parent[node]) depth++;
      lengths[symbol] = static_cast<uint8_t>(depth);
      deepest = std::max(deepest, depth);
    }
    if (deepest <= max_bits) return lengths;
    for (auto& frequency : frequencies)
      if (frequency) frequency = (frequency + 1) / 2;
  }
}

/* Canonical Huffman codes from lengths (RFC 1951 3.2.2), bit-reversed
   because deflate writes codes starting from their first bit while the
   bit writer fills bytes from the lowest bit up. */
std::vector<uint16_t> canonical_codes(const std::vector<uint8_t>& lengths) {
  int count_per_length[MAX_CODE_BITS + 1] = {0};
  for (uint8_t length : lengths)
    if (length) count_per_length[length]++;
  int next_code[MAX_CODE_BITS + 2] = {0};
  int code = 0;
  for (int bits = 1; bits <= MAX_CODE_BITS; bits++) {
    code = (code + count_per_length[bits - 1]) << 1;
    next_code[bits] = code;
  }
  std::vector<uint16_t> codes(lengths.size(), 0);
  for (size_t symbol = 0; symbol < lengths.size(); symbol++) {
    int length = lengths[symbol];
    if (!length) continue;
    int value = next_code[length]++;
    int reversed = 0;
    for (int bit = 0; bit < length; bit++) reversed |= ((value >> bit) & 1) << (length - 1 - bit);
    codes[symbol] = static_cast<uint16_t>(reversed);
  }
  return codes;
}

/* Gives a code at least two used symbols, so it is complete. Inflaters
   reject an incomplete code for the code lengths, and zlib's encoder
   does the same for the distance code. */
void use_at_least_two(std::vector<uint32_t>& frequencies) {
  int used = 0;
  for (uint32_t frequency : frequencies) used += frequency ? 1 : 0;
  for (size_t symbol = 0; used < 2 && symbol < frequencies.size(); symbol++) {
    if (!frequencies[symbol]) {
      frequencies[symbol] = 1;
      used++;
    }
  }
}

struct CodeLengthSymbol {
  uint8_t symbol;       /* 0..15 a length, 16 repeat previous, 17/18 runs of zeros */
  uint8_t extra_bits;
  uint8_t extra_value;
};

/* RFC 1951 3.2.7: the code lengths of both codes as one sequence, with
   repeats shortened */
std::vector<CodeLengthSymbol> run_length_code(const std::vector<uint8_t>& lengths) {
  std::vector<CodeLengthSymbol> out;
  size_t position = 0;
  while (position < lengths.size()) {
    const uint8_t length = lengths[position];
    size_t repeat = 1;
    while (position + repeat < lengths.size() && lengths[position + repeat] == length) repeat++;
    position += repeat;
    if (length == 0) {
      while (repeat >= 11) {
        size_t chunk = std::min<size_t>(repeat, 138);
        out.push_back({18, 7, static_cast<uint8_t>(chunk - 11)});
        repeat -= chunk;
      }
      if (repeat >= 3) {
        out.push_back({17, 3, static_cast<uint8_t>(repeat - 3)});
        repeat = 0;
      }
    } else {
      out.push_back({length, 0, 0});
      repeat--;
      while (repeat >= 3) {
        size_t chunk = std::min<size_t>(repeat, 6);
        out.push_back({16, 2, static_cast<uint8_t>(chunk - 3)});
        repeat -= chunk;
      }
    }
    while (repeat-- > 0) out.push_back({length, 0, 0});
  }
  return out;
}

}  // namespace

RunLengthDeflater::RunLengthDeflater() {
  out_ = std::string("\x78\x01", 2);  /* zlib header: deflate, 32 KB window, no dictionary; 0x7801 % 31 == 0 */
}

void RunLengthDeflater::update_checksum(uint8_t value, uint64_t count) {
  /* Adler-32 over `count` copies of `value` in one step:
     a += count * value, b += count * a + value * count * (count + 1) / 2 */
  const uint64_t count_mod = count % ADLER_MODULUS;
  const uint64_t triangle = (count % 2 == 0) ? ((count / 2) % ADLER_MODULUS) * ((count + 1) % ADLER_MODULUS)
                                             : (count % ADLER_MODULUS) * (((count + 1) / 2) % ADLER_MODULUS);
  adler_b_ = static_cast<uint32_t>((adler_b_ + count_mod * adler_a_ + value * (triangle % ADLER_MODULUS)) %
                                   ADLER_MODULUS);
  adler_a_ = static_cast<uint32_t>((adler_a_ + count_mod * value) % ADLER_MODULUS);
}

void RunLengthDeflater::put_bits(uint32_t bits, int bit_count) {
  bit_buffer_ |= static_cast<uint64_t>(bits) << bit_count_;
  bit_count_ += bit_count;
  while (bit_count_ >= 8) {
    out_.push_back(static_cast<char>(bit_buffer_ & 0xFF));
    bit_buffer_ >>= 8;
    bit_count_ -= 8;
  }
}

bool RunLengthDeflater::push_run(uint8_t value, uint64_t count) {
  update_checksum(value, count);
  try {
    while (count > 0) {
      /* A Run holds 32 bits of count; longer ones are stored in pieces */
      const uint32_t piece = static_cast<uint32_t>(std::min<uint64_t>(count, 0x7FFFFFFFu));
      runs_.push_back({value, piece});
      count -= piece;
      if (runs_.size() >= MAX_RUNS_PER_BLOCK && !flush_block(false)) return false;
    }
  } catch (...) {
    failed_ = true;
    return false;
  }
  return true;
}

bool RunLengthDeflater::write(const void* data, size_t size) {
  if (failed_) return false;
  const auto* bytes = static_cast<const uint8_t*>(data);
  size_t position = 0;
  while (position < size) {
    const uint8_t value = bytes[position];
    size_t run_end = position + 1;
    while (run_end < size && bytes[run_end] == value) run_end++;
    if (!add_run(value, run_end - position)) return false;
    position = run_end;
  }
  return true;
}

bool RunLengthDeflater::add_run(uint8_t value, uint64_t count) {
  if (failed_) return false;
  if (count == 0) return true;
  if (have_pending_ && pending_value_ == value) {
    pending_count_ += count;
    return true;
  }
  if (have_pending_ && !push_run(pending_value_, pending_count_)) return false;
  have_pending_ = true;
  pending_value_ = value;
  pending_count_ = count;
  return true;
}

bool RunLengthDeflater::flush_block(bool final_block) {
  plat::pause_if_busy();
  try {
    /* 1. Count the symbols */
    std::vector<uint32_t> literal_frequencies(LITERAL_LENGTH_SYMBOLS, 0);
    std::vector<uint32_t> distance_frequencies(DISTANCE_SYMBOLS, 0);
    literal_frequencies[END_OF_BLOCK] = 1;
    for (const Run& run : runs_) {
      for_each_symbol(
          run.value, run.count, [&](uint8_t byte) { literal_frequencies[byte]++; },
          [&](int length) {
            literal_frequencies[length_code(length).symbol]++;
            distance_frequencies[0]++;
          });
    }
    use_at_least_two(literal_frequencies);
    use_at_least_two(distance_frequencies);

    /* 2. Build the codes */
    const std::vector<uint8_t> literal_lengths = code_lengths(literal_frequencies, MAX_CODE_BITS);
    const std::vector<uint8_t> distance_lengths = code_lengths(distance_frequencies, MAX_CODE_BITS);
    const std::vector<uint16_t> literal_codes = canonical_codes(literal_lengths);
    const std::vector<uint16_t> distance_codes = canonical_codes(distance_lengths);

    int literal_count = LITERAL_LENGTH_SYMBOLS;
    while (literal_count > 257 && literal_lengths[literal_count - 1] == 0) literal_count--;
    int distance_count = DISTANCE_SYMBOLS;
    while (distance_count > 1 && distance_lengths[distance_count - 1] == 0) distance_count--;

    std::vector<uint8_t> all_lengths(literal_lengths.begin(), literal_lengths.begin() + literal_count);
    all_lengths.insert(all_lengths.end(), distance_lengths.begin(), distance_lengths.begin() + distance_count);
    const std::vector<CodeLengthSymbol> coded_lengths = run_length_code(all_lengths);

    std::vector<uint32_t> code_length_frequencies(CODE_LENGTH_SYMBOLS, 0);
    for (const CodeLengthSymbol& entry : coded_lengths) code_length_frequencies[entry.symbol]++;
    use_at_least_two(code_length_frequencies);
    const std::vector<uint8_t> code_length_lengths = code_lengths(code_length_frequencies, MAX_CODE_LENGTH_CODE_BITS);
    const std::vector<uint16_t> code_length_codes = canonical_codes(code_length_lengths);
    int code_length_count = CODE_LENGTH_SYMBOLS;
    while (code_length_count > 4 && code_length_lengths[CODE_LENGTH_ORDER[code_length_count - 1]] == 0)
      code_length_count--;

    /* 3. The block header */
    put_bits(final_block ? 1 : 0, 1);
    put_bits(2, 2);  /* dynamic Huffman codes */
    put_bits(static_cast<uint32_t>(literal_count - 257), 5);
    put_bits(static_cast<uint32_t>(distance_count - 1), 5);
    put_bits(static_cast<uint32_t>(code_length_count - 4), 4);
    for (int index = 0; index < code_length_count; index++)
      put_bits(code_length_lengths[CODE_LENGTH_ORDER[index]], 3);
    for (const CodeLengthSymbol& entry : coded_lengths) {
      put_bits(code_length_codes[entry.symbol], code_length_lengths[entry.symbol]);
      if (entry.extra_bits) put_bits(entry.extra_value, entry.extra_bits);
    }

    /* 4. The data */
    for (const Run& run : runs_) {
      for_each_symbol(
          run.value, run.count, [&](uint8_t byte) { put_bits(literal_codes[byte], literal_lengths[byte]); },
          [&](int length) {
            const LengthCode& code = length_code(length);
            put_bits(literal_codes[code.symbol], literal_lengths[code.symbol]);
            if (code.extra_bits) put_bits(code.extra_value, code.extra_bits);
            put_bits(distance_codes[0], distance_lengths[0]);
          });
    }
    put_bits(literal_codes[END_OF_BLOCK], literal_lengths[END_OF_BLOCK]);
    runs_.clear();
  } catch (...) {
    failed_ = true;
    return false;
  }
  return true;
}

bool RunLengthDeflater::finish(std::string& out) {
  if (failed_) return false;
  if (have_pending_) {
    if (!push_run(pending_value_, pending_count_)) return false;
    have_pending_ = false;
  }
  if (!flush_block(true)) return false;
  try {
    if (bit_count_ > 0) put_bits(0, 8 - bit_count_);  /* pad to a whole byte */
    const uint32_t adler = (adler_b_ << 16) | adler_a_;
    for (int shift = 24; shift >= 0; shift -= 8) out_.push_back(static_cast<char>((adler >> shift) & 0xFF));
  } catch (...) {
    return false;
  }
  out = std::move(out_);
  out_.clear();
  return true;
}
