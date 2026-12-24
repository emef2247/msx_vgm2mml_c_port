#!/usr/bin/env python3
"""Equivalence check for the C port, milestones 4-7 (native stage).

For every public fixture this builds the Python shared
musical representation with py/native_source_music.py's
build_native_performance (the call scripts/export_mgs.py makes,
with default arguments) and compares the seven CSV files of
NativePerformance.dump byte for byte with the files written by
c/msx_vgm2mml.

Milestone 7 extends the fixture set from the OPLL directory to
every public fixture (opm, opn, opna, psg and the mixed-chip
directories included) as the input-side families land; the
per-family subtotals in the output show which families are
covered.

The comparison is the plain variant only: the native route walks
the stream with py/native_imports' command_times on the integer
sample clock and never consults the --vgmticks trace variant, so
there is no second variant to check.

Milestone 5 removed the milestone-4 projection: the legacy
PSG/SCC gate construction (py/psg_scc_performance, fed through
_legacy_units) is ported as-is, so every fixture - including
ym2413_3ch_test and ym2413_chords_mix, whose sounding SCC
boilerplate produces legacy SCC units - is compared in full,
with no rows projected out.

Usage: python3 c/tests/check_native_equivalence.py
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

from native_source_music import build_native_performance  # noqa: E402

FILES = ["devices", "units", "controls", "voices", "percussion",
         "pcm_packets", "pcm_assets"]


def main():
    if not os.path.exists(BIN):
        print(f"C binary not found: {BIN} (build in c/ first: ./setup.sh or cmake --preset linux)")
        return 2
    fixtures = sorted(glob.glob(os.path.join(
        REPO, "tests/fixtures/public/**/*.vgm"), recursive=True))
    total = diffs = 0
    bad = []
    fam_total = {}
    fam_diffs = {}
    pubdir = os.path.join(REPO, "tests/fixtures/public")
    for vgm in fixtures:
        family = os.path.relpath(vgm, pubdir).split(os.sep)[0]
        stem = os.path.splitext(os.path.basename(vgm))[0]
        with tempfile.TemporaryDirectory() as refdir, \
                tempfile.TemporaryDirectory() as cdir:
            build_native_performance(vgm, refdir, stem)
            r = subprocess.run([BIN, vgm, cdir],
                               capture_output=True, text=True)
            if r.returncode != 0:
                diffs += 1
                fam_diffs[family] = fam_diffs.get(family, 0) + 1
                bad.append(f"{stem}: C run failed")
                continue
            for name in FILES:
                total += 1
                fam_total[family] = fam_total.get(family, 0) + 1
                fname = f"{stem}.native_music.{name}.csv"
                cp = os.path.join(cdir, fname)
                if not os.path.exists(cp):
                    diffs += 1
                    fam_diffs[family] = fam_diffs.get(family, 0) + 1
                    bad.append(f"{stem} {name}: C file missing")
                    continue
                with open(os.path.join(refdir, fname), "rb") as f:
                    rb = f.read()
                with open(cp, "rb") as f:
                    cb = f.read()
                if rb != cb:
                    diffs += 1
                    fam_diffs[family] = fam_diffs.get(family, 0) + 1
                    bad.append(f"{stem} {name}: differs "
                               f"(ref {len(rb)} B, C {len(cb)} B)")
    print(f"{total} comparisons, {diffs} diffs")
    for family in sorted(fam_total):
        print(f"  {family}: {fam_total[family]} comparisons, "
              f"{fam_diffs.get(family, 0)} diffs")
    for b in bad:
        print("  DIFF:", b)
    return 1 if diffs else 0


if __name__ == "__main__":
    sys.exit(main())
