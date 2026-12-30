/*
 * Vacuula ESP32, exact JSON handling
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * ArduinoJson parses numbers into doubles and prints them back its own
 * way, which is fine for most things. It isn't fine where a value must come
 * out exactly as upstream (Python) writes it, or where it feeds geometry
 * that has to match Pillow pixel for pixel. These helpers leave the JSON
 * text alone: a JsonSpan points at a value inside the original text, and
 * numbers are only parsed (with correctly rounded strtod, like Python's
 * float()) when needed.
 *
 * They expect text that is already known to be valid JSON (callers check
 * with ArduinoJson first). On malformed text they stop early and return
 * empty results; they never read outside the span they were given.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

/* A view of one JSON value inside a larger text. Doesn't own the text. */
struct JsonSpan {
  const char* text = nullptr;
  size_t length = 0;
  bool ok() const { return text != nullptr; }
  std::string str() const { return text ? std::string(text, length) : std::string(); }
};

/* Strict RFC 8259 check of a complete document, the way Python's
   json.loads() would accept it (minus NaN/Infinity, which robots never
   send). ArduinoJson is more forgiving: it takes single quotes and stops
   quietly at the end of the first value, so `{"a":1} junk` passes there.
   Text that is forwarded anywhere (to the robot, into an event stream, to
   the /esp page) must pass this check first.
   If `compact` is given it receives the same document with the whitespace
   between tokens removed, which also guarantees it is a single line. */
bool json_validate(const char* text, size_t length, std::string* compact = nullptr, int max_depth = 32);

/* The whole document, leading and trailing whitespace trimmed. */
JsonSpan json_span(const char* text, size_t length);
/* Value of `key` in an object span, or an empty span. */
JsonSpan json_member(JsonSpan object, const char* key);
/* All (key, value) pairs of an object span, keys unescaped, in order. */
std::vector<std::pair<std::string, JsonSpan>> json_members(JsonSpan object);
/* Elements of an array span, in order. */
std::vector<JsonSpan> json_items(JsonSpan array);

bool json_is_string(JsonSpan value);
bool json_is_number(JsonSpan value);
bool json_is_null(JsonSpan value);
bool json_is_bool(JsonSpan value);
bool json_is_object(JsonSpan value);
bool json_is_array(JsonSpan value);
/* An integer literal: no '.', 'e' or 'E'. Python keeps those as int. */
bool json_is_int_literal(JsonSpan value);

/* Unescaped string value ("" if the span isn't a string). */
std::string json_string(JsonSpan value);
bool json_bool(JsonSpan value, bool fallback = false);
/* Number value, or `fallback` if the span isn't a number. */
double json_number(JsonSpan value, double fallback = 0);

/* ---- Python-compatible output ---- */

/* Python's repr() of a float: 40.0, 0.02, 1e-05, -0.0 */
std::string python_float_repr(double value);
/* How Python's json.dumps writes a number it read from JSON: integer
   literals stay as they are, everything else is a float repr. "null" if
   the span isn't a number. One deliberate difference: a literal too large
   for a double stays as written instead of becoming "Infinity". */
std::string python_number(JsonSpan value);
/* json.dumps of a string with the default ensure_ascii=True. */
std::string python_json_string(const std::string& text);
/* json.dumps(json.loads(text)) for a validated value: ", " and ": "
   separators, strings re-escaped, numbers as Python prints them, and a
   repeated key keeping its first position with its last value, as a dict
   does. Upstream passes robot messages on this way, so the web app sees
   the same bytes. The output never contains a line break. */
std::string python_json_dumps(JsonSpan value);
