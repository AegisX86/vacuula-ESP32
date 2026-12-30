#!/usr/bin/env python3
"""
Vacuula ESP32, check the map converter against your own data

Author: Aigis (P.R_Aigis), 2026

For each run folder of an existing Vacuula server
(uploads/maps/<serial>/<run>/) this sends rank_binary.pgm.nz and
real_binary.pgm.nz to the ESP32 on your network and compares what comes
back with upstream's floormap.json and runmap.json. Only pass/fail and
sizes are printed; nothing leaves your network.

  python3 check_maps.py http://vacuula-esp.local /path/to/uploads/maps/<serial>

Standard library only.
"""
import os
import sys
import urllib.request


def convert(base_url, kind, compressed_map):
    """Run the board's converter on one map file (POST /api/debug/convert)."""
    request = urllib.request.Request(base_url.rstrip("/") + "/api/debug/convert?kind=" + kind,
                                     data=compressed_map, method="POST")
    with urllib.request.urlopen(request, timeout=60) as response:
        return response.read()


def read_bytes(path):
    with open(path, "rb") as file:
        return file.read()


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    base_url, robot_folder = sys.argv[1], sys.argv[2]
    runs = sorted(name for name in os.listdir(robot_folder) if os.path.isdir(os.path.join(robot_folder, name)))
    passed = failed = skipped = 0
    for run in runs:
        run_folder = os.path.join(robot_folder, run)
        for kind, map_name, reference_name in (("floor", "rank_binary.pgm.nz", "floormap.json"),
                                               ("path", "real_binary.pgm.nz", "runmap.json")):
            map_path = os.path.join(run_folder, map_name)
            reference_path = os.path.join(run_folder, reference_name)
            if not (os.path.exists(map_path) and os.path.exists(reference_path)):
                skipped += 1
                continue
            expected = read_bytes(reference_path)
            received = convert(base_url, kind, read_bytes(map_path))
            identical = received == expected
            passed += identical
            failed += not identical
            print("%-38s %-5s %7d bytes  %s" % (run, kind, len(expected), "IDENTICAL" if identical else "DIFFERENT"))
    print("\n%d identical, %d different, %d skipped" % (passed, failed, skipped))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
