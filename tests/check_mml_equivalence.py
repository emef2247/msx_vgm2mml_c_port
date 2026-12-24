#!/usr/bin/env python3
"""Equivalence check for the C port, milestone 5 (MML stage).

For every public OPLL fixture this generates the Python per-chip
compress MML files - the two files each of py/opll_mml.py's
process_opll_csv, py/psg_mml.py's write_psg_mml and
py/scc_mml.py's write_scc_mml always writes, in their
debug=False form, from the plain (non-vgmticks) segment builds
the production route uses - and compares them byte for byte with
the files written by c/msx_vgm2mml.

Out of scope (later stages of the export route): the target MML
files (envelope bank / shared-plan acceptance), the merged MML,
and the export option layer (normalization, software volume
curves, score handling, drum enhancement).

Usage: python3 c/tests/check_mml_equivalence.py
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

from vgm_reader import parse_vgm  # noqa: E402
from opll_mode import mode_from_trace  # noqa: E402
from opll_mml import process_opll_csv  # noqa: E402
from psg import build_segments as build_psg  # noqa: E402
from scc import build_segments as build_scc  # noqa: E402
from psg_mml import write_psg_mml  # noqa: E402
from scc_mml import write_scc_mml  # noqa: E402

FILES = [
    ".opll.pass3.compress.MGS_pct.mml",
    ".opll.pass3.compress.MGS.mml",
    ".psg.pass3.compress.MGS_pct.mml",
    ".psg.pass3.compress.MGS.mml",
    ".scc.pass3.compress.MGS_pct.mml",
    ".scc.pass3.compress.MGS.mml",
]


def python_reference(vgm_path, outdir):
    stem = os.path.splitext(os.path.basename(vgm_path))[0]
    (_psg_log, _scc_log, psg_trace, scc_trace,
     _opll_log, opll_trace, opll_voice, _opll_regs) = parse_vgm(
        vgm_path, outdir)
    process_opll_csv(opll_trace, outdir, stem=stem, dump_passes=False,
                     debug=False, voice_csv_path=opll_voice,
                     opll_mode=mode_from_trace(opll_trace))
    psg_segments = build_psg(psg_trace, outdir, stem=stem,
                             dump_passes=False)
    write_psg_mml(psg_segments, outdir, stem, debug=False)
    scc_analysis = build_scc(scc_trace, outdir, dump_passes=False,
                             stem=stem)
    write_scc_mml(scc_analysis, outdir, stem, debug=False)


def main():
    if not os.path.exists(BIN):
        print(f"C binary not found: {BIN} (build in c/ first: ./setup.sh or cmake --preset linux)")
        return 2
    fixtures = sorted(glob.glob(os.path.join(
        REPO, "tests/fixtures/public/opll/*/*.vgm")))
    total = diffs = 0
    bad = []
    for vgm in fixtures:
        stem = os.path.splitext(os.path.basename(vgm))[0]
        with tempfile.TemporaryDirectory() as refdir, \
                tempfile.TemporaryDirectory() as cdir:
            python_reference(vgm, refdir)
            r = subprocess.run([BIN, vgm, cdir],
                               capture_output=True, text=True)
            if r.returncode != 0:
                diffs += 1
                bad.append(f"{stem}: C run failed")
                continue
            for suffix in FILES:
                name = stem + suffix
                total += 1
                cp = os.path.join(cdir, name)
                if not os.path.exists(cp):
                    diffs += 1
                    bad.append(f"{name}: C file missing")
                    continue
                with open(os.path.join(refdir, name), "rb") as f:
                    rb = f.read()
                with open(cp, "rb") as f:
                    cb = f.read()
                if rb != cb:
                    diffs += 1
                    bad.append(f"{name}: differs "
                               f"(ref {len(rb)} B, C {len(cb)} B)")
    print(f"{total} comparisons, {diffs} diffs")
    for b in bad:
        print("  DIFF:", b)
    return 1 if diffs else 0


if __name__ == "__main__":
    sys.exit(main())
