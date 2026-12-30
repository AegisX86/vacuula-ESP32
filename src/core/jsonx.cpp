/*
 * Vacuula ESP32, exact JSON handling
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "jsonx.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

/* ---- Scanning ------------------------------------------------------------ */

static bool is_whitespace(char symbol) {
  return symbol == ' ' || symbol == '\t' || symbol == '\r' || symbol == '\n';
}

static size_t skip_whitespace(const char* text, size_t position, size_t end) {
  while (position < end && is_whitespace(text[position])) position++;
  return position;
}

/* Index just past the JSON value starting at `position`, or end + 1 if the
   value runs off the end. Objects and arrays are skipped by counting
   brackets (strings inside them are skipped whole, so brackets in string
   values don't count). No recursion into nested containers, so deeply
   nested input can't overflow the stack. */
static size_t skip_value(const char* text, size_t position, size_t end) {
  if (position >= end) return end + 1;
  char first = text[position];

  if (first == '"') {
    position++;
    while (position < end && text[position] != '"') {
      if (text[position] == '\\') position++;
      position++;
    }
    return position < end ? position + 1 : end + 1;
  }

  if (first == '{' || first == '[') {
    int depth = 0;
    while (position < end) {
      char symbol = text[position];
      if (symbol == '"') {
        position = skip_value(text, position, end);  /* a string: one level only */
        if (position > end) return end + 1;
        continue;
      }
      if (symbol == '{' || symbol == '[') depth++;
      if (symbol == '}' || symbol == ']') {
        depth--;
        if (depth == 0) return position + 1;
      }
      position++;
    }
    return end + 1;
  }

  /* number, true, false or null: runs to the next delimiter */
  while (position < end && !is_whitespace(text[position]) && text[position] != ',' && text[position] != '}' &&
         text[position] != ']')
    position++;
  return position;
}

/* ---- Strict validation ----------------------------------------------------- */

namespace {

/* End of the string token starting at text[position] (which is '"'), or 0
   if it isn't a valid JSON string: raw control characters and unknown
   escapes are refused, like Python does. */
size_t scan_string(const char* text, size_t position, size_t end) {
  position++;
  while (position < end) {
    unsigned char symbol = static_cast<unsigned char>(text[position]);
    if (symbol == '"') return position + 1;
    if (symbol < 0x20) return 0;
    if (symbol != '\\') {
      position++;
      continue;
    }
    if (++position >= end) return 0;
    char escaped = text[position];
    if (escaped == 'u') {
      if (position + 4 >= end) return 0;
      for (int digit = 1; digit <= 4; digit++)
        if (!isxdigit(static_cast<unsigned char>(text[position + digit]))) return 0;
      position += 5;
    } else if (strchr("\"\\/bfnrt", escaped) && escaped != 0) {
      position++;
    } else {
      return 0;
    }
  }
  return 0;
}

bool is_digit(char symbol) { return symbol >= '0' && symbol <= '9'; }

/* End of the number token at text[position], or 0 if it isn't one:
   -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)? */
size_t scan_number(const char* text, size_t position, size_t end) {
  if (position < end && text[position] == '-') position++;
  if (position >= end || !is_digit(text[position])) return 0;
  if (text[position] == '0') {
    position++;
  } else {
    while (position < end && is_digit(text[position])) position++;
  }
  if (position < end && text[position] == '.') {
    position++;
    if (position >= end || !is_digit(text[position])) return 0;
    while (position < end && is_digit(text[position])) position++;
  }
  if (position < end && (text[position] == 'e' || text[position] == 'E')) {
    position++;
    if (position < end && (text[position] == '+' || text[position] == '-')) position++;
    if (position >= end || !is_digit(text[position])) return 0;
    while (position < end && is_digit(text[position])) position++;
  }
  return position;
}

size_t scan_literal(const char* text, size_t position, size_t end, const char* literal) {
  size_t literal_length = strlen(literal);
  if (end - position < literal_length || memcmp(text + position, literal, literal_length) != 0) return 0;
  return position + literal_length;
}

}  // namespace

bool json_validate(const char* text, size_t length, std::string* compact_out, int max_depth) {
  /* An explicit stack of open containers instead of recursion, so nesting
     depth costs no thread stack. */
  enum class Expect { Value, ValueOrClose, Key, KeyOrClose, Colon, CommaOrClose, Nothing };
  std::string open_containers;  /* '{' or '[' per nesting level */
  Expect expect = Expect::Value;
  /* Without an output string the tokens go to a scratch string that is
     cleared as we go, so validation alone stays cheap for big packets. */
  std::string scratch;
  std::string& compact = compact_out ? *compact_out : scratch;
  compact.clear();
  if (compact_out) compact.reserve(length);

  auto after_value = [&]() { return open_containers.empty() ? Expect::Nothing : Expect::CommaOrClose; };

  size_t position = 0;
  while (true) {
    if (!compact_out) scratch.clear();
    position = skip_whitespace(text, position, length);
    if (position >= length) break;
    const char symbol = text[position];

    switch (expect) {
      case Expect::Nothing:
        return false;  /* something after the end of the document */

      case Expect::Colon:
        if (symbol != ':') return false;
        compact += ':';
        position++;
        expect = Expect::Value;
        continue;

      case Expect::CommaOrClose: {
        char closing = open_containers.back() == '{' ? '}' : ']';
        if (symbol == ',') {
          compact += ',';
          position++;
          expect = open_containers.back() == '{' ? Expect::Key : Expect::Value;
        } else if (symbol == closing) {
          compact += closing;
          position++;
          open_containers.pop_back();
          expect = after_value();
        } else {
          return false;
        }
        continue;
      }

      case Expect::KeyOrClose:
        if (symbol == '}') {
          compact += '}';
          position++;
          open_containers.pop_back();
          expect = after_value();
          continue;
        }
        /* not the end, so it must be a key */
        [[fallthrough]];
      case Expect::Key: {
        if (symbol != '"') return false;
        size_t token_end = scan_string(text, position, length);
        if (!token_end) return false;
        compact.append(text + position, token_end - position);
        position = token_end;
        expect = Expect::Colon;
        continue;
      }

      case Expect::ValueOrClose:
        if (symbol == ']') {
          compact += ']';
          position++;
          open_containers.pop_back();
          expect = after_value();
          continue;
        }
        /* not the end, so it must be a value */
        [[fallthrough]];
      case Expect::Value: {
        if (symbol == '{' || symbol == '[') {
          if (static_cast<int>(open_containers.size()) >= max_depth) return false;
          open_containers += symbol;
          compact += symbol;
          position++;
          expect = symbol == '{' ? Expect::KeyOrClose : Expect::ValueOrClose;
          continue;
        }
        size_t token_end = 0;
        if (symbol == '"') {
          token_end = scan_string(text, position, length);
        } else if (symbol == '-' || is_digit(symbol)) {
          token_end = scan_number(text, position, length);
        } else if (symbol == 't') {
          token_end = scan_literal(text, position, length, "true");
        } else if (symbol == 'f') {
          token_end = scan_literal(text, position, length, "false");
        } else if (symbol == 'n') {
          token_end = scan_literal(text, position, length, "null");
        }
        if (!token_end) return false;
        compact.append(text + position, token_end - position);
        position = token_end;
        expect = after_value();
        continue;
      }
    }
  }
  return expect == Expect::Nothing;
}

/* ---- Spans ------------------------------------------------------------------ */

JsonSpan json_span(const char* text, size_t length) {
  size_t start = skip_whitespace(text, 0, length);
  size_t end = length;
  while (end > start && is_whitespace(text[end - 1])) end--;
  JsonSpan span;
  if (end > start) {
    span.text = text + start;
    span.length = end - start;
  }
  return span;
}

std::vector<std::pair<std::string, JsonSpan>> json_members(JsonSpan object) {
  std::vector<std::pair<std::string, JsonSpan>> members;
  if (!json_is_object(object)) return members;
  const char* text = object.text;
  const size_t end = object.length - 1;  /* stop before the closing brace */
  size_t position = 1;

  for (;;) {
    position = skip_whitespace(text, position, end);
    if (position >= end || text[position] != '"') break;
    size_t key_end = skip_value(text, position, end);
    if (key_end > end) break;
    std::string key = json_string(JsonSpan{text + position, key_end - position});

    position = skip_whitespace(text, key_end, end);
    if (position >= end || text[position] != ':') break;
    position = skip_whitespace(text, position + 1, end);
    size_t value_end = skip_value(text, position, end);
    if (value_end > end) break;
    members.push_back({key, JsonSpan{text + position, value_end - position}});

    position = skip_whitespace(text, value_end, end);
    if (position < end && text[position] == ',') {
      position++;
      continue;
    }
    break;
  }
  return members;
}

JsonSpan json_member(JsonSpan object, const char* key) {
  for (auto& member : json_members(object))
    if (member.first == key) return member.second;
  return JsonSpan{};
}

std::vector<JsonSpan> json_items(JsonSpan array) {
  std::vector<JsonSpan> items;
  if (!json_is_array(array)) return items;
  const char* text = array.text;
  const size_t end = array.length - 1;  /* stop before the closing bracket */
  size_t position = 1;

  for (;;) {
    position = skip_whitespace(text, position, end);
    if (position >= end) break;
    size_t value_end = skip_value(text, position, end);
    if (value_end > end) break;
    items.push_back(JsonSpan{text + position, value_end - position});
    position = skip_whitespace(text, value_end, end);
    if (position < end && text[position] == ',') {
      position++;
      continue;
    }
    break;
  }
  return items;
}

/* ---- Value types ---------------------------------------------------------- */

static bool span_equals(JsonSpan value, const char* literal) {
  size_t literal_length = strlen(literal);
  return value.ok() && value.length == literal_length && memcmp(value.text, literal, literal_length) == 0;
}

bool json_is_string(JsonSpan value) { return value.ok() && value.length >= 2 && value.text[0] == '"'; }
bool json_is_null(JsonSpan value) { return span_equals(value, "null"); }
bool json_is_bool(JsonSpan value) { return span_equals(value, "true") || span_equals(value, "false"); }
bool json_is_object(JsonSpan value) { return value.ok() && value.length >= 2 && value.text[0] == '{'; }
bool json_is_array(JsonSpan value) { return value.ok() && value.length >= 2 && value.text[0] == '['; }
bool json_is_number(JsonSpan value) {
  return value.ok() && value.length > 0 && (value.text[0] == '-' || (value.text[0] >= '0' && value.text[0] <= '9'));
}

bool json_is_int_literal(JsonSpan value) {
  if (!json_is_number(value)) return false;
  for (size_t index = 0; index < value.length; index++)
    if (value.text[index] == '.' || value.text[index] == 'e' || value.text[index] == 'E') return false;
  return true;
}

bool json_bool(JsonSpan value, bool fallback) { return json_is_bool(value) ? value.text[0] == 't' : fallback; }

double json_number(JsonSpan value, double fallback) {
  if (!json_is_number(value)) return fallback;
  std::string literal(value.text, value.length);
  char* parse_end = nullptr;
  double number = strtod(literal.c_str(), &parse_end);
  return parse_end && *parse_end == 0 ? number : fallback;
}

/* Append a Unicode code point to `out` as UTF-8. */
static void append_utf8(std::string& out, uint32_t code_point) {
  if (code_point < 0x80) {
    out += static_cast<char>(code_point);
  } else if (code_point < 0x800) {
    out += static_cast<char>(0xC0 | (code_point >> 6));
    out += static_cast<char>(0x80 | (code_point & 0x3F));
  } else if (code_point < 0x10000) {
    out += static_cast<char>(0xE0 | (code_point >> 12));
    out += static_cast<char>(0x80 | ((code_point >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (code_point & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (code_point >> 18));
    out += static_cast<char>(0x80 | ((code_point >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((code_point >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (code_point & 0x3F));
  }
}

static uint32_t parse_hex4(const char* text) {
  char digits[5] = {text[0], text[1], text[2], text[3], 0};
  return static_cast<uint32_t>(strtoul(digits, nullptr, 16));
}

std::string json_string(JsonSpan value) {
  if (!json_is_string(value)) return {};
  std::string out;
  const size_t closing_quote = value.length - 1;
  for (size_t position = 1; position < closing_quote; position++) {
    char symbol = value.text[position];
    if (symbol != '\\') {
      out += symbol;
      continue;
    }
    if (++position >= closing_quote) break;  /* backslash right before the closing quote */
    char escaped = value.text[position];
    switch (escaped) {
      case 'n': out += '\n'; break;
      case 't': out += '\t'; break;
      case 'r': out += '\r'; break;
      case 'b': out += '\b'; break;
      case 'f': out += '\f'; break;
      case 'u': {
        if (position + 4 >= closing_quote) return out;  /* truncated \u escape */
        uint32_t code_point = parse_hex4(value.text + position + 1);
        position += 4;
        /* A UTF-16 surrogate pair spells one code point above U+FFFF. */
        if (code_point >= 0xD800 && code_point < 0xDC00 && position + 6 < closing_quote && value.text[position + 1] == '\\' &&
            value.text[position + 2] == 'u') {
          uint32_t low = parse_hex4(value.text + position + 3);
          if (low >= 0xDC00 && low < 0xE000) {
            code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low - 0xDC00);
            position += 6;
          }
        }
        append_utf8(out, code_point);
        break;
      }
      default: out += escaped;  /* \" \\ \/ */
    }
  }
  return out;
}

/* ---- Python-compatible output ---------------------------------------------- */

std::string python_float_repr(double value) {
  if (std::isnan(value)) return "NaN";  /* json.dumps spellings */
  if (std::isinf(value)) return value > 0 ? "Infinity" : "-Infinity";
  if (value == 0) return std::signbit(value) ? "-0.0" : "0.0";

  /* Python's repr() picks the shortest decimal that reads back as the same
     double. printf's %e rounds correctly, so trying 1, 2, 3... significant
     digits and stopping at the first that round-trips gives the same
     digits. */
  char scientific[40];
  int precision = 1;
  for (; precision <= 17; precision++) {
    snprintf(scientific, sizeof(scientific), "%.*e", precision - 1, value);
    if (strtod(scientific, nullptr) == value) break;
  }

  /* scientific = [-]d.dddde[+-]XX; pull out the digits and the exponent */
  bool negative = scientific[0] == '-';
  const char* mantissa = scientific + (negative ? 1 : 0);
  const char* exponent_marker = strchr(mantissa, 'e');
  std::string digits;
  for (const char* symbol = mantissa; symbol < exponent_marker; symbol++)
    if (*symbol != '.') digits += *symbol;
  while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
  /* value = 0.DIGITS x 10^point_position */
  int point_position = atoi(exponent_marker + 1) + 1;

  std::string out = negative ? "-" : "";
  if (point_position <= -4 || point_position > 16) {
    /* CPython's float_repr_style 'short' switches to exponent form here */
    out += digits[0];
    if (digits.size() > 1) out += "." + digits.substr(1);
    int exponent = point_position - 1;
    char exponent_text[16];
    snprintf(exponent_text, sizeof(exponent_text), "e%c%02d", exponent < 0 ? '-' : '+',
             exponent < 0 ? -exponent : exponent);
    out += exponent_text;
  } else if (point_position <= 0) {
    out += "0." + std::string(static_cast<size_t>(-point_position), '0') + digits;
  } else if (static_cast<size_t>(point_position) >= digits.size()) {
    out += digits + std::string(static_cast<size_t>(point_position) - digits.size(), '0') + ".0";
  } else {
    out += digits.substr(0, static_cast<size_t>(point_position)) + "." +
           digits.substr(static_cast<size_t>(point_position));
  }
  return out;
}

std::string python_number(JsonSpan value) {
  if (!json_is_number(value)) return "null";
  if (json_is_int_literal(value)) {
    /* Python ints have no negative zero */
    if (value.length == 2 && value.text[0] == '-' && value.text[1] == '0') return "0";
    return std::string(value.text, value.length);
  }
  double number = json_number(value);
  /* Python reads 1e400 as inf and writes it back as Infinity, which is not
     JSON: the browser's JSON.parse() rejects the whole message. Passing the
     literal through keeps the message readable (JavaScript reads it as
     Infinity too). Robots don't send such numbers; this is for safety. */
  if (!std::isfinite(number)) return std::string(value.text, value.length);
  return python_float_repr(number);
}

/* Decode one UTF-8 sequence starting at text[position]; returns its length.
   Invalid bytes come back as themselves (length 1), as Python would have
   refused them earlier anyway. */
static size_t decode_utf8(const std::string& text, size_t position, uint32_t& code_point) {
  unsigned char lead = static_cast<unsigned char>(text[position]);
  auto continuation = [&](size_t offset) { return static_cast<uint32_t>(text[position + offset] & 0x3F); };
  if (lead >= 0x80) {
    if ((lead & 0xE0) == 0xC0 && position + 1 < text.size()) {
      code_point = ((lead & 0x1F) << 6) | continuation(1);
      return 2;
    }
    if ((lead & 0xF0) == 0xE0 && position + 2 < text.size()) {
      code_point = ((lead & 0x0F) << 12) | (continuation(1) << 6) | continuation(2);
      return 3;
    }
    if ((lead & 0xF8) == 0xF0 && position + 3 < text.size()) {
      code_point = ((lead & 0x07) << 18) | (continuation(1) << 12) | (continuation(2) << 6) | continuation(3);
      return 4;
    }
  }
  code_point = lead;
  return 1;
}

std::string python_json_string(const std::string& text) {
  std::string out = "\"";
  size_t position = 0;
  while (position < text.size()) {
    uint32_t code_point;
    position += decode_utf8(text, position, code_point);
    switch (code_point) {
      case '"': out += "\\\""; continue;
      case '\\': out += "\\\\"; continue;
      case '\n': out += "\\n"; continue;
      case '\r': out += "\\r"; continue;
      case '\t': out += "\\t"; continue;
      case '\b': out += "\\b"; continue;
      case '\f': out += "\\f"; continue;
      default: break;
    }
    char escape[16];
    if (code_point >= 0x20 && code_point < 0x7F) {
      out += static_cast<char>(code_point);
    } else if (code_point >= 0x10000) {
      uint32_t offset = code_point - 0x10000;
      snprintf(escape, sizeof(escape), "\\u%04x\\u%04x", 0xD800 + (offset >> 10), 0xDC00 + (offset & 0x3FF));
      out += escape;
    } else {
      snprintf(escape, sizeof(escape), "\\u%04x", code_point);
      out += escape;
    }
  }
  return out + "\"";
}

std::string python_json_dumps(JsonSpan value) {
  if (json_is_string(value)) return python_json_string(json_string(value));
  if (json_is_number(value)) return python_number(value);
  if (json_is_array(value)) {
    std::string out = "[";
    bool first = true;
    for (JsonSpan item : json_items(value)) {
      if (!first) out += ", ";
      first = false;
      out += python_json_dumps(item);
    }
    return out + "]";
  }
  if (json_is_object(value)) {
    /* A dict keeps one entry per key: first position, last value */
    std::vector<std::pair<std::string, JsonSpan>> unique_members;
    std::map<std::string, size_t> index_of_key;
    for (auto& member : json_members(value)) {
      auto found = index_of_key.find(member.first);
      if (found != index_of_key.end()) {
        unique_members[found->second].second = member.second;
      } else {
        index_of_key[member.first] = unique_members.size();
        unique_members.push_back(member);
      }
    }
    std::string out = "{";
    bool first = true;
    for (auto& member : unique_members) {
      if (!first) out += ", ";
      first = false;
      out += python_json_string(member.first) + ": " + python_json_dumps(member.second);
    }
    return out + "}";
  }
  /* true, false, null */
  return value.ok() ? value.str() : std::string("null");
}
