#!/usr/bin/env python3
"""Regenerate c/src/hucpresets.h from py/data/huc_opll_presets.json.

The HuC6280 OPLL spill catalog (huc6280_extended.catalog()) is a
generated table in the C port, in the style of gen_variant_tables.py.
"""
import json
import os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))


def main():
    with open(os.path.join(ROOT, 'py', 'data',
                           'huc_opll_presets.json')) as fh:
        d = json.load(fh)
    f = repr
    lines = [
        '/* Generated from py/data/huc_opll_presets.json (schema 1);',
        ' * see c/tests/gen_huc_presets.py. Do not edit by hand. */',
        '#ifndef VGM2MML_HUCPRESETS_H',
        '#define VGM2MML_HUCPRESETS_H',
        '',
        '#define HUC_N_PRESETS 15',
        '#define HUC_N_PROFILES 3',
        '#define HUC_N_HARMONICS 16',
        '',
        'static const double HUC_SCC_RMS_PER_WAVE_UNIT = %s;'
        % f(d['scc_rms_per_wave_unit']),
        '',
        'static const double HUC_PRESET_HARMONICS[HUC_N_PRESETS]'
        '[HUC_N_PROFILES][HUC_N_HARMONICS] = {',
    ]
    for p in d['presets']:
        lines.append('    {')
        for pr in p['profiles']:
            lines.append('        {%s},'
                         % ', '.join(f(x) for x in pr['harmonics']))
        lines.append('    },')
    lines.append('};')
    lines.append('')
    for name, key in (('HUC_PRESET_FREQ_HZ', 'frequency_hz'),
                      ('HUC_PRESET_LATE_RMS', 'late_rms'),
                      ('HUC_PRESET_SUSTAIN', 'sustain_ratio')):
        lines.append('static const double %s[HUC_N_PRESETS]'
                     '[HUC_N_PROFILES] = {' % name)
        for p in d['presets']:
            lines.append('    {%s},' % ', '.join(f(pr[key])
                                                 for pr in p['profiles']))
        lines.append('};')
        lines.append('')
    lines.append('#endif')
    with open(os.path.join(ROOT, 'c', 'src', 'hucpresets.h'),
              'w') as fh:
        fh.write('\n'.join(lines) + '\n')


if __name__ == '__main__':
    main()
