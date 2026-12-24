#!/usr/bin/env python3
"""Equivalence check for the C port, milestone 6 (export route).

For every public OPLL fixture this runs the Python production
route - vgm2mml.main with the scripts/export_mgs.py argument set
(both output formats, 8 ms normalization bound, 24 ms FM state
threshold, software volume curves, v110 macros and loops, macro
definition budget 5500) plus --debug --dump-passes so the per-chip
target files are retained - and compares, byte for byte, the four
files the C port's --target mode writes:

    <stem>.mml                  (final merged MML)
    <stem>.psg.target.mml
    <stem>.scc.target.mml
    <stem>.opll.target.mml

It also checks that the Python final MML of a plain production run
(no --debug) is identical to the --debug one, pinning the C output
to what export_mgs actually publishes.

Out of scope: MGSC compilation, the batch/publication layer
(manifests, results rows), blueprint and direct-VGM products, and
the diagnostic JSON/CSV evidence files.

Usage: python3 c/tests/check_target_equivalence.py
Exit status is 0 when every comparison matches.
"""
import glob
import os
import subprocess
import sys
import tempfile

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
C_DIR = os.path.dirname(SCRIPT_DIR)
REPO = os.path.dirname(C_DIR)
BIN = os.path.join(C_DIR, "msx_vgm2mml")

sys.path.insert(0, os.path.join(REPO, "py"))
sys.path.insert(0, os.path.join(REPO, "scripts"))
sys.path.insert(0, REPO)

PRODUCTION_ARGS = [
    "--output-format", "both",
    "--normalization-ms", "8.0",
    "--fm-state-ms", "24.0",
    "--software-volume-curves",
    "--blueprint-score-normalize",
    "--score-tempo", "225",
    "--macro-definition-budget", "5500",
    "--macro-mode", "v110",
    "--loop-mode", "v110",
    "--nes-balance",
]

FILES = [".mml", ".psg.target.mml", ".scc.target.mml",
         ".opll.target.mml"]


def python_reference(vgm_path, outdir, debug):
    import vgm2mml
    argv = ["vgm2mml.py", os.path.abspath(vgm_path), "--outdir", outdir]
    argv += PRODUCTION_ARGS
    if debug:
        argv += ["--debug", "--dump-passes"]
    old_argv = sys.argv
    sys.argv = argv
    try:
        vgm2mml.main()
    except SystemExit as error:
        if error.code not in (0, None):
            raise
    finally:
        sys.argv = old_argv


def read_bytes(path):
    with open(path, "rb") as stream:
        return stream.read()


def main():
    fixtures = sorted(glob.glob(os.path.join(
        REPO, "tests", "fixtures", "public", "opll", "*", "*.vgm")))
    if not fixtures:
        print("no fixtures found")
        return 1
    compared = 0
    mismatches = []
    with tempfile.TemporaryDirectory(prefix="m6_target_") as tmp:
        for vgm_path in fixtures:
            stem = os.path.splitext(os.path.basename(vgm_path))[0]
            ref_dir = os.path.join(tmp, stem + "_ref")
            plain_dir = os.path.join(tmp, stem + "_plain")
            c_dir = os.path.join(tmp, stem + "_c")
            for directory in (ref_dir, plain_dir, c_dir):
                os.makedirs(directory)
            python_reference(vgm_path, ref_dir, debug=True)
            python_reference(vgm_path, plain_dir, debug=False)
            result = subprocess.run(
                [BIN, vgm_path, c_dir, "--target"],
                capture_output=True, text=True)
            if result.returncode != 0:
                mismatches.append(f"{stem}: C conversion failed: "
                                  f"{result.stderr.strip()}")
                continue
            # The plain production run must publish the same MML.
            compared += 1
            if read_bytes(os.path.join(plain_dir, stem + ".mml")) != \
                    read_bytes(os.path.join(ref_dir, stem + ".mml")):
                mismatches.append(f"{stem}: plain vs debug MML differs")
            for suffix in FILES:
                compared += 1
                expected = os.path.join(ref_dir, stem + suffix)
                actual = os.path.join(c_dir, stem + suffix)
                if not os.path.exists(expected):
                    mismatches.append(f"{stem}{suffix}: missing reference")
                    continue
                if not os.path.exists(actual):
                    mismatches.append(f"{stem}{suffix}: missing C output")
                    continue
                if read_bytes(expected) != read_bytes(actual):
                    mismatches.append(f"{stem}{suffix}: byte mismatch")
    print(f"{compared} comparisons, {len(mismatches)} mismatches")
    for mismatch in mismatches:
        print("MISMATCH:", mismatch)
    return 1 if mismatches else 0


if __name__ == "__main__":
    raise SystemExit(main())
