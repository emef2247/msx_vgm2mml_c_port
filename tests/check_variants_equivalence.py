#!/usr/bin/env python3
"""Equivalence check for the C port, milestone 8 (variants route).

For every public fixture (and any extra VGM paths given on the
command line) this builds the Python shared musical representation
with build_native_performance and publishes the cartridge variants
with musical_variants.export_variants under the export_mgs
--vgm-variants --force option set (dcsg gain 0.25, OPL3 key-on
wait 0, no OPNA law, no SoundCore levels, default volume
offsets, no writes CSVs), then compares the published
vgm-variants/<profile>/<stem>.vgm files - the set of profiles and
their bytes - against the files written by c/msx_vgm2mml
--vgm-variants --force.

Usage: python3 c/tests/check_variants_equivalence.py [--no-force]
       [--inventory] [extra.vgm ...]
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
from musical_variants import export_variants  # noqa: E402


def collect(root):
    out = {}
    for dirpath, _dirs, files in os.walk(root):
        for name in files:
            if name.endswith(".vgm"):
                path = os.path.join(dirpath, name)
                with open(path, "rb") as stream:
                    out[os.path.relpath(path, root)] = stream.read()
    return out


def python_variants(vgm_path, root, stem, force):
    native_dir = os.path.join(root, "native")
    performance = build_native_performance(vgm_path, native_dir, stem)
    stage = os.path.join(root, "py")
    summaries = export_variants(performance, stage, stem, force=force,
                                write_writes_csv=False)
    return performance, summaries, collect(stage)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    force = "--no-force" not in sys.argv
    inventory_only = "--inventory" in sys.argv
    if not os.path.exists(BIN) and not inventory_only:
        print(f"C binary not found: {BIN} (build in c/ first: ./setup.sh or cmake --preset linux)")
        return 2
    fixtures = sorted(glob.glob(os.path.join(
        REPO, "tests/fixtures/public/**/*.vgm"), recursive=True))
    fixtures += [os.path.abspath(a) for a in args]
    compared = diffs = 0
    profile_totals = {}
    profile_diffs = {}
    bad = []
    for vgm_path in fixtures:
        stem = os.path.splitext(os.path.basename(vgm_path))[0]
        label = os.path.relpath(vgm_path, REPO)
        with tempfile.TemporaryDirectory(prefix="m8_var_") as tmp:
            try:
                performance, summaries, expected = python_variants(
                    vgm_path, tmp, stem, force)
            except Exception as error:  # Python itself cannot build it
                expected = None
                py_error = f"{type(error).__name__}: {error}"
            if inventory_only:
                if expected is None:
                    print(f"{label}: BUILD FAILED {py_error}")
                    continue
                chips = sorted({d.chip for d in performance.devices})
                ok = sorted(p for p, r in summaries.items()
                            if r["status"] == "success")
                print(f"{label}: chips={chips} "
                      f"units={len(performance.units)} "
                      f"perc={len(performance.percussion)} "
                      f"assets={len(performance.pcm_assets)} "
                      f"packets={len(performance.pcm_packets)} "
                      f"profiles={ok}")
                continue
            if expected is None:
                # The C side must fail the build the same way (no
                # variant files at all).
                expected = {}
            outdir = os.path.join(tmp, "cout")
            os.makedirs(outdir)
            cmd = [BIN, vgm_path, "--outdir", outdir, "--vgm-variants"]
            if force:
                cmd.append("--force")
            result = subprocess.run(cmd, capture_output=True, text=True)
            actual = collect(os.path.join(outdir, "vgm-variants"))
            compared += 1
            names = sorted(set(expected) | set(actual))
            failed = []
            for name in names:
                profile = name.split("/")[0]
                profile_totals[profile] = profile_totals.get(profile, 0) + 1
                if expected.get(name) != actual.get(name):
                    profile_diffs[profile] = profile_diffs.get(profile, 0) + 1
                    failed.append(name)
            if failed or (expected and result.returncode != 0):
                diffs += 1
                bad.append(f"{label}: rc={result.returncode} "
                           f"diffs={failed} "
                           f"stderr={result.stderr.strip()[:200]}")
    if inventory_only:
        return 0
    print(f"{compared} fixtures compared, {diffs} fixtures with "
          f"differences")
    for profile in sorted(profile_totals):
        print(f"  profile {profile}: {profile_totals[profile]} files, "
              f"{profile_diffs.get(profile, 0)} differing")
    for line in bad:
        print("DIFF:", line)
    return 1 if diffs else 0


if __name__ == "__main__":
    sys.exit(main())
