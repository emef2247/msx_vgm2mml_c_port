#!/usr/bin/env python3
"""Equivalence check for the C port (milestones 1-3, 5).

For every public OPLL fixture, in both variants (plain and
--vgmticks), this generates the Python pipeline's outputs -
the trace CSVs from py/vgm_reader.parse_vgm, the pass 1-4 dumps
from py/opll._build_segments(debug=True), a segment dump in
the C layout, and (milestone 5) the PSG/SCC pass 0-3 dumps and
segment dumps from py/psg.build_segments and py/scc.build_segments
- and compares them byte for byte with the files written by
c/msx_vgm2mml.

The segment dump layout mirrors c/src/segment.h (SEG_NAMES, in
_Segment.__slots__ order); the Python side of the comparison is
produced here from the _Segment objects _build_segments returns,
because the Python pipeline's own segment file (the pass0 CSV of
process_opll_csv) is written after _assign_voice_ids, a later
stage than segment construction.

Usage: python3 c/tests/check_equivalence.py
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
import opll as opll_mod  # noqa: E402
from psg import build_segments as build_psg  # noqa: E402
from scc import build_segments as build_scc  # noqa: E402

SEG_FIELDS = [
    "ev_type", "vgmticks", "vgmticks_end", "time", "ch", "ticks",
    "tick_start", "tick_end", "tempo", "onset", "key_on_edge", "ioi",
    "min_ioi", "mode_ioi", "l", "fl", "kl", "vl", "min_l",
    "beat_start", "beat_end", "beat_pos", "beat", "fb", "kb", "vb",
    "keyon", "is_legato", "is_vibrato", "is_portamento", "is_envelope",
    "fnum", "block", "inst", "vol", "sus", "scale", "voice_id",
    "odiff", "vdiff", "is_ryt", "r_tempo", "r_ioi", "r_mode_ioi",
    "r_hh_ioi", "r_hh_mode_ioi", "bd", "sd", "tom", "tc", "hh",
    "fnum_ch6", "vol_ch6", "sus_ch6", "block_ch6",
    "fnum_ch7", "vol_ch7", "sus_ch7", "block_ch7",
    "fnum_ch8", "vol_ch8", "sus_ch8", "block_ch8",
    "ms2_vol", "ms2_len", "beat_sz", "grid_sz", "at_token",
]

FILES = [
    "_trace.opll.csv", "_log.opll.csv", "_trace.opll_regs.csv",
    "_trace.opll_voice.csv", "_trace.opll.pass1.csv",
    "_trace.opll.pass2.csv", "_trace.opll.pass3.csv",
    "_trace.opll.pass4.csv", "_trace.opll.segments.csv",
    "_log.psg.csv", "_trace.psg.csv", "_log.scc.csv",
    "_trace.scc.csv",
    ".psg.pass0.csv", ".psg.pass1.csv", ".psg.pass2.csv",
    ".psg.pass3.csv", ".psg.segments.csv",
    ".scc.pass0.csv", ".scc.pass1.csv", ".scc.pass2.csv",
    ".scc.pass3.csv", ".scc.segments.csv", ".scc.waveforms.csv",
]


def fmt(v):
    if v is None:
        return ""
    if isinstance(v, float):
        return repr(v)
    return str(v)


def python_reference(vgm_path, outdir, include_vgmticks):
    (_psg_log, _scc_log, psg_trace, scc_trace,
     _opll_log, opll_trace, _opll_voice, _opll_regs) = parse_vgm(
        vgm_path, outdir, include_vgmticks=include_vgmticks)
    segments_by_ch, _bpm = opll_mod._build_segments(
        opll_trace, include_rhythm=True, debug=True)
    stem = os.path.splitext(os.path.basename(vgm_path))[0]
    build_psg(psg_trace, outdir, stem=stem, dump_passes=True)
    build_scc(scc_trace, outdir, dump_passes=True, stem=stem)
    seg_path = os.path.join(outdir, f"{stem}_trace.opll.segments.csv")
    with open(seg_path, "w", newline="") as f:
        f.write(",".join(SEG_FIELDS) + "\r\n")
        for ch in sorted(segments_by_ch):
            for seg in segments_by_ch[ch]:
                f.write(",".join(fmt(getattr(seg, name))
                                 for name in SEG_FIELDS) + "\r\n")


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
        for variant in ("plain", "vgmticks"):
            with tempfile.TemporaryDirectory() as refdir, \
                    tempfile.TemporaryDirectory() as cdir:
                python_reference(vgm, refdir, variant == "vgmticks")
                args = [BIN, vgm, cdir]
                if variant == "vgmticks":
                    args.append("--vgmticks")
                r = subprocess.run(args, capture_output=True, text=True)
                if r.returncode != 0:
                    diffs += 1
                    bad.append(f"{variant} {stem}: C run failed")
                    continue
                for suffix in FILES:
                    name = stem + suffix
                    total += 1
                    cp = os.path.join(cdir, name)
                    if not os.path.exists(cp):
                        diffs += 1
                        bad.append(f"{variant} {name}: C file missing")
                        continue
                    with open(os.path.join(refdir, name), "rb") as f:
                        rb = f.read()
                    with open(cp, "rb") as f:
                        cb = f.read()
                    if rb != cb:
                        diffs += 1
                        bad.append(f"{variant} {name}: differs "
                                   f"(ref {len(rb)} B, C {len(cb)} B)")
    print(f"{total} comparisons, {diffs} diffs")
    for b in bad:
        print("  DIFF:", b)
    return 1 if diffs else 0


if __name__ == "__main__":
    sys.exit(main())
