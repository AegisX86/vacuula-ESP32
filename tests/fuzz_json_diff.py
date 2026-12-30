#!/usr/bin/env python3
"""
Vacuula ESP32, JSON differential test

Author: Aigis (P.R_Aigis), 2026

Checks the firmware's strict JSON validator and its python_json_dumps()
against Python's own json module, which is what upstream uses. Generates
random and slightly broken JSON documents, runs them through
`fuzz_core json-diff`, and compares:
  * accepted by the firmware  <->  accepted by json.loads()
  * python_json_dumps(text)   ==   json.dumps(json.loads(text))

Known, intended differences are skipped (see is_expected_difference).

  python3 tests/fuzz_json_diff.py <build-dir>/fuzz_core [count] [seed]
"""
import base64
import json
import math
import random
import subprocess
import sys

FUZZ, COUNT, SEED = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 20000, int(sys.argv[3]) if len(sys.argv) > 3 else 1
rng = random.Random(SEED)

STRINGS = ["", "a", "serial", "é", "日本", "😀", "\u0000", "\n", "\\", '"', "\ud800", "/"]
NUMBERS = ["0", "-0", "1", "-1", "0.1", "1e5", "1E-7", "2.5e+3", "40.0", "0.02", "1e22", "1e16", "1e-5",
           "123456789012345678901234567890", "3.141592653589793", "5e-324", "1.7976931348623157e308"]


def make_value(depth):
    pick = rng.randrange(7 if depth > 0 else 4)
    if pick == 0:
        return json.dumps(rng.choice(STRINGS), ensure_ascii=rng.random() < 0.5)
    if pick in (1, 3):
        return rng.choice(NUMBERS)
    if pick == 2:
        return rng.choice(["true", "false", "null"])
    if pick in (4, 5):
        members = []
        for _ in range(rng.randrange(5)):
            key = json.dumps("id" if rng.random() < 0.3 else rng.choice(STRINGS))
            members.append(key + rng.choice([":", ": ", " : "]) + make_value(depth - 1))
        return "{" + rng.choice([",", ", ", ",\n"]).join(members) + "}"
    return "[" + rng.choice([",", ", "]).join(make_value(depth - 1) for _ in range(rng.randrange(5))) + "]"


def mutate(text):
    chars = list(text)
    for _ in range(rng.randrange(1, 4)):
        position = rng.randrange(len(chars) + 1)
        action = rng.randrange(4)
        if action == 0 and chars and position < len(chars):
            chars[position] = rng.choice('{}[]",:\\0123456789eE.-+ntfa \t')
        elif action == 1:
            chars.insert(position, rng.choice('{}[]",:\\0123456789eE.-+ntf'))
        elif action == 2 and position < len(chars):
            del chars[position]
        else:
            chars = chars[:position]
    return "".join(chars)


def python_parse(text):
    """json.loads as upstream calls it, minus NaN/Infinity (the firmware refuses those on purpose)."""
    def refuse(name):
        raise ValueError(name)
    return json.loads(text, parse_constant=refuse)


def has_huge_number(value):
    if isinstance(value, float):
        return math.isinf(value)
    if isinstance(value, dict):
        return any(has_huge_number(v) for v in value.values())
    if isinstance(value, list):
        return any(has_huge_number(v) for v in value)
    return False


def is_expected_difference(text, parsed):
    # 1e400 stays a literal instead of turning into the non-JSON "Infinity"
    return parsed is not None and has_huge_number(parsed)


def main():
    inputs = []
    for _ in range(COUNT):
        text = make_value(rng.randrange(1, 5))
        if rng.random() < 0.5:
            text = mutate(text)
        if rng.random() < 0.1:
            text = " \n" + text + "\t "
        inputs.append(text)

    lines = "\n".join(base64.b64encode(t.encode("utf-8", "surrogatepass")).decode() for t in inputs) + "\n"
    result = subprocess.run([FUZZ, "json-diff"], input=lines.encode(), capture_output=True, check=True)
    outputs = result.stdout.decode("utf-8", "surrogateescape").split("\n")

    mismatches = 0
    for text, output in zip(inputs, outputs):
        try:
            parsed = python_parse(text)
            python_ok = True
        except (ValueError, RecursionError):
            parsed, python_ok = None, False
        firmware_ok = output.startswith("1 ")
        if is_expected_difference(text, parsed):
            continue
        if firmware_ok != python_ok:
            mismatches += 1
            print("ACCEPT MISMATCH firmware=%s python=%s: %r" % (firmware_ok, python_ok, text))
        elif python_ok and output[2:] != json.dumps(parsed):
            mismatches += 1
            print("DUMPS MISMATCH %r\n  firmware: %s\n  python:   %s" % (text, output[2:], json.dumps(parsed)))
        if mismatches > 20:
            break
    print("json diff: %d inputs, %d mismatch(es)" % (len(inputs), mismatches))
    return 1 if mismatches else 0


if __name__ == "__main__":
    sys.exit(main())
