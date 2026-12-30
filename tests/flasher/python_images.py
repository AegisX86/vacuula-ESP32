#!/usr/bin/env python3
"""
Settings images from tools/make_settings.py, the reference writer, for
tests/flasher/settings.test.mjs.

  python3 python_images.py <output-dir> < settings.json

Reads a JSON list of {key: value} objects and writes 0.bin, 1.bin, ...
with build_image(), keys in the order given.
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
from make_settings import build_image  # noqa: E402

output_dir = sys.argv[1]
for index, settings in enumerate(json.load(sys.stdin)):
    with open(os.path.join(output_dir, "%d.bin" % index), "wb") as image:
        image.write(build_image(settings))
