#!/usr/bin/env python3
"""Milestone 9 harness: byte-compare the --debug / --dump-passes
diagnostic trees of the Python tool and the C port.

For every input, the Python tool (production argument set plus
--debug --dump-passes) and the C binary run into the SAME output
directory path, one after the other, so absolute paths embedded in
diagnostics agree.  The tree is snapshotted after each run and the
snapshots are compared file by file; results are aggregated per
diagnostic category so remaining gaps are visible by kind.

Usage: check_debug_equivalence.py [--filter SUBSTR] [--keep DIR]
                                   [--list-only]
Exit status is 0 when every compared file matches (files the C side
does not produce yet are reported as MISSING, which fails the run).
"""

import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import traceback

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
PY_DIR = os.path.join(ROOT, 'py')
BIN = os.path.join(ROOT, 'c', 'msx_vgm2mml')
FIXTURES = os.path.join(ROOT, 'tests', 'fixtures', 'public')
EXTRA = [os.path.join(os.path.expanduser('~'), 'workspace', 'user',
                      'files', name)
         for name in ('FMPAC01.vgm', 'FMPAC02.vgm')]

sys.path.insert(0, ROOT)
import vgm2mml  # noqa: E402

PRODUCTION_ARGS = [
    '--output-format', 'both',
    '--normalization-ms', '8.0',
    '--fm-state-ms', '24.0',
    '--software-volume-curves',
    '--blueprint-score-normalize',
    '--score-tempo', '225',
    '--macro-definition-budget', '5500',
    '--macro-mode', 'v110',
    '--loop-mode', 'v110',
    '--nes-balance',
]


def categorize(rel):
    name = os.path.basename(rel)
    if re.search(r'\.native\.commands\.csv$', name):
        return 'native_commands'
    if re.search(r'\.native\.source\.json$', name):
        return 'native_source_json'
    if re.search(r'\.native\.(opm|opna|opn2|opn|dcsg|segapcm|msm6258|msm6295|c140)\.', name):
        return 'native_chip_traces'
    if re.search(r'\.native_music\.json$', name):
        return 'native_music_json'
    if re.search(r'\.(loop_structure|repeat_candidates)\.csv$', name):
        return 'native_loop_csv'
    if re.search(r'\.native_music\..*\.csv$', name):
        return 'native_music_csv'
    if re.search(r'\.mgs\.(force\.(json|csv)|source\.json)$', name):
        return 'force'
    if re.search(r'\.(native|accepted)\.performance\.', name) or \
            re.search(r'\.performance\.(json|csv)$', name):
        return 'performance'
    if re.search(r'\.volume_curves\.', name):
        return 'volume_curves'
    if re.search(r'\.musical_plan\.', name):
        return 'musical_plan'
    if re.search(r'\.execution\.json$', name):
        return 'execution_json'
    if re.search(r'\.score_guide\.', name):
        return 'score_guide'
    if rel.startswith('blueprint_score_timing/'):
        return 'blueprint_score_timing'
    if re.search(r'\.blueprint\.(json|notes\.csv|units\.csv)$', name):
        return 'blueprint_json'
    if rel.startswith('blueprint/'):
        return 'blueprint_products'
    if re.search(r'\.conversion\.json$', name):
        return 'conversion_json'
    if re.search(r'\.direct_vgm\.json$', name) or \
            re.search(r'\.vgm\.writes\.csv$', name) or \
            rel.startswith('tracks/'):
        return 'direct_vgm'
    if re.search(r'\.normalization\.json$', name) or \
            re.search(r'\.fm\.short_states\.', name) or \
            re.search(r'\.macro_selection\.json$', name) or \
            re.search(r'\.macros\.csv$', name):
        return 'convert_debug'
    if re.search(r'\.vgm\.(loop|timing)\.csv$', name):
        return 'vgm_dumps'
    if rel.startswith('native_legacy/'):
        return 'native_legacy'
    if re.search(r'_(trace|log)\.csv$', name):
        return 'root_traces'
    if re.search(r'\.(pass\d|segments|waveforms|melody|rhythm|performed|'
                 r'target_notes|source_loops|pre_envelope_counts)\b', name):
        return 'legacy_chip_debug'
    if name.endswith('.mml') or name.endswith('.mid'):
        return 'mml_products'
    return 'other'


def snapshot(root):
    out = {}
    for dirpath, _dirs, files in os.walk(root):
        for name in files:
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, root)
            with open(path, 'rb') as fh:
                out[rel] = hashlib.sha256(fh.read()).hexdigest()
    return out


def run_python(vgm, outdir):
    # A subprocess per input, like the real CLI: vgm2mml.py keeps
    # production-policy ContextVars whose reset is skipped when
    # _convert_mgs raises, so an in-process second main() call
    # would render blueprints with the previous input's macro
    # mode and contaminate the reference.
    proc = subprocess.run(
        [sys.executable, 'vgm2mml.py', vgm, '--outdir', outdir,
         *PRODUCTION_ARGS, '--debug', '--dump-passes'],
        capture_output=True, text=True, cwd=ROOT)
    if proc.returncode == 0:
        return 'ok rc=0'
    tail = (proc.stderr or '').strip().splitlines()
    return tail[-1] if tail else f'rc={proc.returncode}'


def run_c(vgm, outdir):
    proc = subprocess.run(
        [BIN, vgm, outdir, '--target', '--debug', '--dump-passes'],
        capture_output=True, text=True)
    return proc.returncode


def main():
    filt = ''
    keep = ''
    argv = sys.argv[1:]
    while argv:
        if argv[0] == '--filter':
            filt = argv[1]
            argv = argv[2:]
        elif argv[0] == '--keep':
            keep = argv[1]
            argv = argv[2:]
        else:
            print(f'unknown argument: {argv[0]}', file=sys.stderr)
            return 2
    inputs = []
    for dirpath, _dirs, files in os.walk(FIXTURES):
        for name in sorted(files):
            if name.endswith('.vgm'):
                inputs.append(os.path.join(dirpath, name))
    inputs += [p for p in EXTRA if os.path.exists(p)]
    inputs.sort()
    if filt:
        inputs = [p for p in inputs if filt in p]
    tmp = tempfile.mkdtemp(prefix='m9check_')
    totals = {}
    diffs = []
    outcomes = []
    for vgm in inputs:
        stem = os.path.splitext(os.path.basename(vgm))[0]
        label = os.path.relpath(vgm, FIXTURES) if vgm.startswith(FIXTURES) \
            else os.path.basename(vgm)
        case = os.path.join(tmp, 'case')
        shutil.rmtree(case, ignore_errors=True)
        os.makedirs(case)
        try:
            py_status = run_python(vgm, case)
        except BaseException:  # harness-level failure
            traceback.print_exc()
            py_status = 'harness-error'
        py_tree = snapshot(case)
        keep_name = label.replace(os.sep, '__')
        if keep:
            dest = os.path.join(keep, keep_name + '_py')
            shutil.rmtree(dest, ignore_errors=True)
            shutil.copytree(case, dest)
        shutil.rmtree(case)
        os.makedirs(case)
        c_rc = run_c(vgm, case)
        c_tree = snapshot(case)
        if keep:
            dest = os.path.join(keep, keep_name + '_c')
            shutil.rmtree(dest, ignore_errors=True)
            shutil.copytree(case, dest)
        outcomes.append((label, py_status, c_rc))
        for rel in sorted(set(py_tree) | set(c_tree)):
            cat = categorize(rel)
            slot = totals.setdefault(cat, [0, 0, 0, 0])
            if rel not in c_tree:
                slot[2] += 1
                diffs.append((label, rel, 'MISSING'))
            elif rel not in py_tree:
                slot[3] += 1
                diffs.append((label, rel, 'EXTRA'))
            elif py_tree[rel] == c_tree[rel]:
                slot[0] += 1
            else:
                slot[1] += 1
                diffs.append((label, rel, 'DIFFER'))
    print(f'inputs: {len(inputs)}')
    print(f'{"category":24} {"same":>6} {"differ":>6} {"missing":>7} {"extra":>6}')
    bad = 0
    for cat in sorted(totals):
        same, differ, missing, extra = totals[cat]
        bad += differ + missing + extra
        print(f'{cat:24} {same:6} {differ:6} {missing:7} {extra:6}')
    print(f'total compared: {sum(v[0] + v[1] for v in totals.values())}, '
          f'mismatches: {bad}')
    for stem, status, rc in outcomes:
        print(f'outcome {stem}: python={status!r} c_rc={rc}')
    for stem, rel, kind in diffs[:80]:
        print(f'{kind:8} {stem}: {rel}')
    if len(diffs) > 80:
        print(f'... and {len(diffs) - 80} more')
    shutil.rmtree(tmp, ignore_errors=True)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
