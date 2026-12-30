/*
 * Vacuula ESP32, map conversion
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of upstream server/src/vacuula_server/gen4/map_utils.py (Vacuula 1.1.1, unchanged since 1.1.0).
 */
#include "mapconv.h"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "config.h"
#include "jsonx.h"
#include "platform.h"

/* Floor map pixel classes, same constants as upstream map_utils.py:
   dark pixels are free floor, bright ones are walls, the grey in between
   is unexplored. */
static constexpr int BLACK_THRESHOLD = 60;
static constexpr int WHITE_THRESHOLD = 220;
static constexpr int CELL_UNKNOWN = 0, CELL_FREE = 1, CELL_WALL = 2;

static bool is_pgm_whitespace(uint8_t symbol) {
  return symbol == ' ' || symbol == '\t' || symbol == '\r' || symbol == '\n';
}

bool pgm_parse_header(const uint8_t* data, size_t length, PgmHeader& header) {
  if (length < 2 || data[0] != 'P' || data[1] != '5') return false;

  /* Three whitespace-separated numbers follow the magic, with '#' comment
     lines allowed anywhere in between (the robot puts its metadata in
     one): width, height, maxval. */
  size_t position = 2;
  long numbers[3];
  for (int number_index = 0; number_index < 3; number_index++) {
    for (;;) {
      while (position < length && is_pgm_whitespace(data[position])) position++;
      if (position < length && data[position] == '#') {
        while (position < length && data[position] != '\n') position++;
        if (position >= length) return false;
        position++;
      } else {
        break;
      }
    }
    size_t token_start = position;
    while (position < length && !is_pgm_whitespace(data[position])) position++;
    /* Need the delimiter after the token too, otherwise the number might
       continue in bytes we haven't received yet. */
    if (position >= length || position == token_start || position - token_start > 9) return false;
    std::string token(reinterpret_cast<const char*>(data + token_start), position - token_start);
    char* parse_end = nullptr;
    numbers[number_index] = strtol(token.c_str(), &parse_end, 10);
    if (!parse_end || *parse_end) return false;
  }
  position += 1;  /* exactly one whitespace byte separates maxval from the pixels */

  if (numbers[0] < 1 || numbers[0] > MAP_MAX_DIMENSION || numbers[1] < 1 || numbers[1] > MAP_MAX_DIMENSION ||
      numbers[2] < 1 || numbers[2] > 65535)
    return false;
  header.width = static_cast<int>(numbers[0]);
  header.height = static_cast<int>(numbers[1]);
  header.maxval = static_cast<int>(numbers[2]);
  header.bytes_per_pixel = header.maxval < 256 ? 1 : 2;
  header.pixel_offset = position;
  return true;
}

/* Python's int(text) for a metadata value, as normalized decimal text.
   Accepts what int() accepts: surrounding spaces, a sign, digits with
   single underscores between them. */
static bool python_int_text(const std::string& text, std::string& out) {
  size_t start = 0, end = text.size();
  while (start < end && isspace(static_cast<unsigned char>(text[start]))) start++;
  while (end > start && isspace(static_cast<unsigned char>(text[end - 1]))) end--;
  bool negative = false;
  if (start < end && (text[start] == '+' || text[start] == '-')) negative = text[start++] == '-';

  std::string digits;
  bool previous_was_underscore = true;  /* no leading underscore */
  for (size_t position = start; position < end; position++) {
    char symbol = text[position];
    if (symbol >= '0' && symbol <= '9') {
      digits += symbol;
      previous_was_underscore = false;
    } else if (symbol == '_' && !previous_was_underscore) {
      previous_was_underscore = true;
    } else {
      return false;
    }
  }
  if (digits.empty() || previous_was_underscore) return false;
  size_t first_nonzero = digits.find_first_not_of('0');
  digits = first_nonzero == std::string::npos ? "0" : digits.substr(first_nonzero);
  out = (negative && digits != "0" ? "-" : "") + digits;
  return true;
}

/* Python's float(text) for decimal forms, as repr text. */
static bool python_float_text(const std::string& text, std::string& out) {
  size_t start = 0, end = text.size();
  while (start < end && isspace(static_cast<unsigned char>(text[start]))) start++;
  while (end > start && isspace(static_cast<unsigned char>(text[end - 1]))) end--;
  std::string trimmed = text.substr(start, end - start);
  if (trimmed.empty()) return false;
  /* strtod also reads hex floats ("0x1p3"); Python's float() doesn't */
  for (char symbol : trimmed)
    if (symbol == 'x' || symbol == 'X' || symbol == 'p' || symbol == 'P') return false;
  char* parse_end = nullptr;
  double value = strtod(trimmed.c_str(), &parse_end);
  if (!parse_end || *parse_end) return false;
  /* Python reads "1.5e999" as inf and json.dumps() then writes Infinity,
     which isn't JSON: the browser can't parse the map at all. Such a
     value is skipped here like any other unreadable one. Robots never
     write one; the fuzzer found it. */
  if (!std::isfinite(value)) return false;
  out = python_float_repr(value);
  return true;
}

PgmMetadata pgm_extract_metadata(const uint8_t* data, size_t length) {
  PgmMetadata metadata;

  /* upstream: data.split(b'\n')[1].decode("utf-8").strip() */
  const uint8_t* first_newline = static_cast<const uint8_t*>(memchr(data, '\n', length));
  if (!first_newline) return metadata;
  size_t line_start = static_cast<size_t>(first_newline - data) + 1;
  const uint8_t* second_newline = static_cast<const uint8_t*>(memchr(data + line_start, '\n', length - line_start));
  size_t line_end = second_newline ? static_cast<size_t>(second_newline - data) : length;
  std::string line(reinterpret_cast<const char*>(data + line_start), line_end - line_start);
  for (auto& symbol : line)
    if (symbol == ',') symbol = ' ';

  size_t position = 0;
  while (position < line.size()) {
    while (position < line.size() && isspace(static_cast<unsigned char>(line[position]))) position++;
    size_t token_start = position;
    while (position < line.size() && !isspace(static_cast<unsigned char>(line[position]))) position++;
    if (position == token_start) break;

    std::string token = line.substr(token_start, position - token_start);
    size_t equals = token.find('=');
    if (equals == std::string::npos) continue;  /* "#", "Neato", "metadata:" */
    std::string key = token.substr(0, equals), value = token.substr(equals + 1), value_text;

    /* upstream: float(v) if "." in v else int(v); unparsable values are skipped */
    bool parsed = value.find('.') != std::string::npos ? python_float_text(value, value_text)
                                                       : python_int_text(value, value_text);
    if (!parsed) continue;

    /* A repeated key keeps its first position in a Python dict but takes
       the new value. */
    bool replaced = false;
    for (auto& entry : metadata) {
      if (entry.first == key) {
        entry.second = value_text;
        replaced = true;
      }
    }
    if (!replaced) metadata.push_back({key, value_text});
  }
  return metadata;
}

double pgm_metadata_number(const PgmMetadata& metadata, const char* key, bool* found) {
  for (auto& entry : metadata) {
    if (entry.first == key) {
      if (found) *found = true;
      return strtod(entry.second.c_str(), nullptr);
    }
  }
  if (found) *found = false;
  return 0;
}

/* ---- Row-by-row decompression ------------------------------------------------- */

namespace {

/* State shared with the inflate callback, which only gets a void*. */
struct RowReaderState {
  PgmRowReader* reader;
  std::string head;  /* bytes collected until the header is complete */
  bool have_header = false;
  PgmHeader header;
  std::unique_ptr<uint8_t, void (*)(void*)> row{nullptr, plat::big_free};
  size_t row_length = 0;
  size_t row_fill = 0;
  int row_index = 0;
  bool all_rows_done = false;  /* stopped on purpose after the last row */
  bool stopped = false;        /* stopped because of an error or a callback */
};

bool row_reader_sink(const uint8_t* data, size_t length, void* context) {
  auto* state = static_cast<RowReaderState*>(context);
  size_t position = 0;

  if (!state->have_header) {
    size_t head_before = state->head.size();
    state->head.append(reinterpret_cast<const char*>(data), length);
    const auto* head_bytes = reinterpret_cast<const uint8_t*>(state->head.data());
    if (!pgm_parse_header(head_bytes, state->head.size(), state->header)) {
      /* Real headers are ~100 bytes. Give up if 8 KB isn't enough. */
      if (state->head.size() > 8192) {
        state->stopped = true;
        return false;
      }
      return true;
    }
    state->have_header = true;
    if (state->header.pixel_offset > state->head.size()) {
      state->stopped = true;
      return false;
    }
    position = state->header.pixel_offset - head_before;  /* pixels start here in this chunk */
    state->head.resize(state->header.pixel_offset);
    state->row_length = static_cast<size_t>(state->header.width) * static_cast<size_t>(state->header.bytes_per_pixel);
    state->row.reset(static_cast<uint8_t*>(plat::big_alloc(state->row_length)));
    if (!state->row) {
      state->stopped = true;
      return false;
    }
    if (state->reader->on_header &&
        !state->reader->on_header(state->header, reinterpret_cast<const uint8_t*>(state->head.data()),
                                  state->head.size())) {
      state->stopped = true;
      return false;
    }
  }

  while (position < length && state->row_index < state->header.height) {
    size_t take = state->row_length - state->row_fill;
    if (take > length - position) take = length - position;
    memcpy(state->row.get() + state->row_fill, data + position, take);
    state->row_fill += take;
    position += take;
    if (state->row_fill == state->row_length) {
      if (state->reader->on_row && !state->reader->on_row(state->row_index, state->row.get())) {
        state->stopped = true;
        return false;
      }
      state->row_index++;
      state->row_fill = 0;
    }
  }
  /* Once the last row is out, stop. Bytes after it are ignored, as
     upstream does, and not decompressing them matters: a few KB of zlib
     can expand to gigabytes, which would keep the CPU busy for minutes. */
  if (state->row_index >= state->header.height) {
    state->all_rows_done = true;
    return false;
  }
  return true;
}

}  // namespace

bool PgmRowReader::run(const uint8_t* compressed, size_t compressed_length, std::string* error) {
  RowReaderState state;
  state.reader = this;
  bool inflated = plat::inflate_stream(compressed, compressed_length, row_reader_sink, &state);

  if (!state.have_header) {
    if (error) *error = "not a binary PGM (P5) map, or larger than allowed";
    return false;
  }
  if (state.all_rows_done) return true;
  if (!inflated && !state.stopped) {
    if (error) *error = "corrupt zlib data";
    return false;
  }
  if (state.row_index < state.header.height) {
    if (error && error->empty()) *error = state.stopped ? "conversion stopped" : "truncated pixel data";
    return false;
  }
  return true;
}

/* ---- JSON output --------------------------------------------------------------- */

namespace {

/* Collects small writes into ~4 KB chunks for the output sink, so the HTTP
   layer sends a few large pieces instead of thousands of tiny ones. */
class ChunkWriter {
 public:
  explicit ChunkWriter(const TextOut& out) : out_(out) { buffer_.reserve(4096); }

  bool put(const char* text, size_t length) {
    if (failed_) return false;
    buffer_.append(text, length);
    return buffer_.size() >= 4096 ? flush() : true;
  }
  bool put(const std::string& text) { return put(text.data(), text.size()); }
  bool put(const char* text) { return put(text, strlen(text)); }
  bool put_integer(long long value) {
    char digits[24];
    int length = snprintf(digits, sizeof(digits), "%lld", value);
    return put(digits, static_cast<size_t>(length));
  }
  bool flush() {
    if (failed_) return false;
    if (!buffer_.empty() && !out_(buffer_.data(), buffer_.size())) failed_ = true;
    buffer_.clear();
    return !failed_;
  }
  bool failed() const { return failed_; }

 private:
  const TextOut& out_;
  std::string buffer_;
  bool failed_ = false;
};

/* Writes json.dumps(_rle_encode(cells)) incrementally: runs of equal values
   as [value, count] pairs. Runs continue across row boundaries, exactly
   like upstream's flat cell list. */
class RunLengthWriter {
 public:
  explicit RunLengthWriter(ChunkWriter& writer) : writer_(writer) {}

  void add(int value) {
    if (have_run_ && value == run_value_) {
      run_count_++;
      return;
    }
    emit_run();
    run_value_ = value;
    run_count_ = 1;
    have_run_ = true;
  }
  void finish() { emit_run(); }

 private:
  void emit_run() {
    if (!have_run_) return;
    if (!first_run_) writer_.put(", ");
    first_run_ = false;
    char pair[48];
    int length = snprintf(pair, sizeof(pair), "[%d, %lld]", run_value_, run_count_);
    writer_.put(pair, static_cast<size_t>(length));
  }

  ChunkWriter& writer_;
  bool have_run_ = false;
  bool first_run_ = true;
  int run_value_ = 0;
  long long run_count_ = 0;
};

void write_metadata(ChunkWriter& writer, const PgmMetadata& metadata) {
  writer.put("{");
  bool first = true;
  for (auto& entry : metadata) {
    if (!first) writer.put(", ");
    first = false;
    writer.put(python_json_string(entry.first));
    writer.put(": ");
    writer.put(entry.second);
  }
  writer.put("}");
}

int pixel_value(const uint8_t* row, int x, int bytes_per_pixel) {
  return bytes_per_pixel == 1 ? row[x] : (row[2 * x] << 8) | row[2 * x + 1];
}

/* What Pillow's Image.open(...).convert("L") gives for one PGM sample
   (upstream reads floor maps through Pillow). 8-bit maps with maxval 255,
   which is what robots send, pass through unchanged. Other 8-bit maxvals
   are rescaled with rounding; 16-bit maps are rescaled to 0..65535 and
   then clipped to 255. Both rules were checked against Pillow itself. */
int pillow_l_value(int sample, const PgmHeader& header) {
  if (header.bytes_per_pixel == 1) {
    if (header.maxval == 255) return sample;
    long scaled = (static_cast<long>(sample) * 255 + header.maxval / 2) / header.maxval;
    return scaled > 255 ? 255 : static_cast<int>(scaled);
  }
  long scaled = header.maxval == 65535 ? sample
                                       : (static_cast<long>(sample) * 65535 + header.maxval / 2) / header.maxval;
  return scaled > 255 ? 255 : static_cast<int>(scaled);
}

int classify_floor_pixel(int value) {
  if (value < BLACK_THRESHOLD) return CELL_FREE;
  if (value > WHITE_THRESHOLD) return CELL_WALL;
  return CELL_UNKNOWN;
}

}  // namespace

bool map_to_json(MapKind kind, const uint8_t* compressed, size_t compressed_length, const TextOut& out,
                 const std::string& tail, std::string* error) {
  ChunkWriter writer(out);
  PgmHeader header;
  PgmMetadata metadata;

  /* The path map's legend lists every pixel value that occurs, and comes
     before the RLE in the JSON, so path maps take a first pass just to
     collect the values. Floor maps have a fixed legend. */
  std::vector<bool> value_seen;
  if (kind == MapKind::Path) {
    PgmRowReader first_pass;
    first_pass.on_header = [&](const PgmHeader& parsed, const uint8_t*, size_t) {
      header = parsed;
      value_seen.assign(parsed.bytes_per_pixel == 1 ? 256 : 65536, false);
      return true;
    };
    first_pass.on_row = [&](int, const uint8_t* row) {
      for (int x = 0; x < header.width; x++) value_seen[pixel_value(row, x, header.bytes_per_pixel)] = true;
      return true;
    };
    if (!first_pass.run(compressed, compressed_length, error)) return false;
  }

  RunLengthWriter runs(writer);
  PgmRowReader main_pass;
  main_pass.on_header = [&](const PgmHeader& parsed, const uint8_t* head, size_t head_length) {
    header = parsed;
    metadata = pgm_extract_metadata(head, head_length);
    writer.put("{\"width\": ");
    writer.put_integer(parsed.width);
    writer.put(", \"height\": ");
    writer.put_integer(parsed.height);
    writer.put(", \"downsample\": 1, \"map_type\": ");
    if (kind == MapKind::Floor) {
      writer.put("\"floor\", \"legend\": {\"0\": \"unknown\", \"1\": \"free\", \"2\": \"wall\"}");
    } else {
      writer.put("\"path\", \"legend\": {");
      bool first = true;
      for (size_t value = 0; value < value_seen.size(); value++) {
        if (!value_seen[value]) continue;
        if (!first) writer.put(", ");
        first = false;
        char entry[64];
        int length = snprintf(entry, sizeof(entry), "\"%u\": \"path_value_%u\"", static_cast<unsigned>(value),
                              static_cast<unsigned>(value));
        writer.put(entry, static_cast<size_t>(length));
      }
      writer.put("}");
    }
    writer.put(", \"rle\": [");
    return !writer.failed();
  };
  main_pass.on_row = [&](int, const uint8_t* row) {
    if (kind == MapKind::Floor) {
      for (int x = 0; x < header.width; x++)
        runs.add(classify_floor_pixel(pillow_l_value(pixel_value(row, x, header.bytes_per_pixel), header)));
    } else {
      for (int x = 0; x < header.width; x++) runs.add(pixel_value(row, x, header.bytes_per_pixel));
    }
    return !writer.failed();
  };
  if (!main_pass.run(compressed, compressed_length, error)) return false;
  runs.finish();

  writer.put("], \"metadata\": ");
  write_metadata(writer, metadata);
  writer.put(", \"img_size\": [");
  writer.put_integer(header.width);
  writer.put(", ");
  writer.put_integer(header.height);
  writer.put("]");
  if (kind == MapKind::Path) {
    writer.put(", \"source_maxval\": ");
    writer.put_integer(header.maxval);
    writer.put(", \"source_bytes_per_pixel\": ");
    writer.put_integer(header.bytes_per_pixel);
  }
  writer.put(tail);
  writer.put("}");
  if (!writer.flush()) {
    if (error) *error = "client went away";
    return false;
  }
  return true;
}

MapFacts map_facts(const uint8_t* compressed, size_t compressed_length) {
  MapFacts facts;
  uint8_t head[1024];
  size_t head_length = plat::inflate_prefix(compressed, compressed_length, head, sizeof(head));
  PgmHeader header;
  if (!pgm_parse_header(head, head_length, header)) return facts;
  facts.ok = true;
  facts.width = header.width;
  facts.height = header.height;
  facts.maxval = header.maxval;
  facts.metadata = pgm_extract_metadata(head, header.pixel_offset);
  return facts;
}
