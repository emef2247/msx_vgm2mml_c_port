# Third-party attribution and notices

Copyright (c) 2026 emef2247.

The original project source in this repository is licensed under the MIT
License (see [LICENSE](LICENSE)). This is the C port of
[msx_vgm2mml](https://github.com/emef2247/msx_vgm2mml), based on the Python
v2.7.0 implementation. Third-party components and referenced materials retain
their own copyright notices and licensing conditions.

This notice distinguishes inherited reference material, external
development/validation tools, and components used in native binary builds.
It does not grant any rights to third-party music or input data.

## Inherited attribution from msx_vgm2mml

### vgm-conv

Project: [digital-sound-antiques/vgm-conv](https://github.com/digital-sound-antiques/vgm-conv)

Reference revision: `780a20ed505e23eb21aa9c6ce3f349029718b5a0`

Reference source:
[ay8910-to-opm-coverter.ts](https://github.com/digital-sound-antiques/vgm-conv/blob/780a20ed505e23eb21aa9c6ce3f349029718b5a0/src/converter/ay8910-to-opm-coverter.ts)

The upstream Python project references the published AY8910-to-OPM voice
parameters and volume-to-TL mapping in its PSG FM projection
(`py/psg_opm_fm.py`). This attribution is carried forward for provenance.
The C converter is an independent implementation of the upstream conversion
pipeline and does not link to or invoke vgm-conv.

Upstream [LICENSE.md](https://github.com/digital-sound-antiques/vgm-conv/blob/780a20ed505e23eb21aa9c6ce3f349029718b5a0/LICENSE.md):

```text
ISC License

Copyright (c) 2023 Mitsutaka Okazaki and Contributors

Permission to use, copy, modify, and/or distribute this software for any purpose with or without fee is hereby granted, provided that the above copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
```

### Instrument parameter datasets and reference simulation

The preset data embedded in `src/variant_tables.c` derives from the
Python project's `data/presets/` datasets. Their metadata identifies the
copyright holder as emef2247 and the license as MIT. Preserve the embedded
copyright, license and fitting provenance.

The upstream project developed these parameter sets by analyzing output
waveforms from reference simulations and by listening to hardware
recordings. The fitted parameters are not a distribution of the simulator
implementations. The recorded references include:

- [IKAOPLL-verilator](https://github.com/emef2247/IKAOPLL-verilator) and
  [IKAOPM-verilator](https://github.com/emef2247/IKAOPM-verilator):
  RTL-based reference renders used during instrument parameter fitting.
- [ymfm](https://github.com/aaronsgiles/ymfm): candidate renders and
  comparisons during parameter fitting.
- [libvgm](https://github.com/ValleyBell/libvgm): reference rendering,
  source-behavior comparisons, and PCM stream timing.
  The C source `src/natmsm6258.c` records the PCM stream reference revision
  `70e1d1fad8c03df2ce4bfb13f8599c56920dcdc8`. The Python project's optional
  HuC6280 and other validation wrappers use a separate pinned revision
  `bad50c571db45b872304bdcd0603dd2214f0663e`.
- The upstream fit metadata also records comparisons against Nuked
  reference renders.

No simulator core or reference WAV is required to run the C converter.
If separately distributing any reference implementation or binary, retain
its own copyright, license and dependency notices.

### MGSC / mgsc-js / MGSDRV

Projects: [mgsc](https://github.com/digital-sound-antiques/mgsc),
[mgsc-js](https://github.com/digital-sound-antiques/mgsc-js),
[MGSDRV](https://www.gigamix.jp/mgsdrv/).

MGSDRV is the target driver for generated MML. MGSC and mgsc-js are
external compilers. The C port does not include these components or invoke
them for MGS compilation. The Python reference pipeline and the separate
equivalence/validation workflow may use them.

The upstream Python notice identifies mgsc-js 2.0.0 (ISC) and its underlying
mgsc revision `079de8c3ef24189d0b12f14151a3af71658ae6b5`. The following
notice is retained from the underlying mgsc
[LICENSE](https://github.com/digital-sound-antiques/mgsc/blob/079de8c3ef24189d0b12f14151a3af71658ae6b5/LICENSE):

```text
Copyright (c) 2015, Digital Sound Antiques

Permission to use, copy, modify, and/or distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
```

MGSC.COM and MGSDRV have separate historical distribution terms; they are
not covered by the wrapper's ISC license. See the original
[MGSC 1.11 documentation](https://p.gigamix.jp/mgsdrv/MGSC111.TXT) and
[MGSDRV 3.20 documentation](https://p.gigamix.jp/mgsdrv/MGSDR320.TXT).
Use their original distributions and preserve their accompanying notices.

### libkss-js / libkss

Projects: [libkss-js](https://github.com/digital-sound-antiques/libkss-js),
[libkss](https://github.com/digital-sound-antiques/libkss).

The Python reference pipeline uses these external tools for MGS playback
and verification. They are not linked to or bundled with the C converter.
The upstream Python notice records libkss-js 3.1.0 (ISC), registry revision
`30c8c14c50e3b639c17a8ecc4f3ac432ac22b9b3`, and the underlying libkss
revision `15fb77fbb949d9d679df7e9652723b2c41b9f46e`.

The following is the underlying libkss
[LICENSE.md](https://github.com/digital-sound-antiques/libkss/blob/15fb77fbb949d9d679df7e9652723b2c41b9f46e/LICENSE.md),
including its driver exception:

```text
## Caveat
[kss-drivers] submodule that libkss depends on are not compliant with this license.

[kss-drivers]: https://github.com/digital-sound-antiques/kss-drivers

## libkss License 

Copyright (c) 2015 Mitsutaka Okazaki

Permission to use, copy, modify, and/or distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
```

The bundled driver materials in libkss have separate conditions.
For the complete inherited development-tool notices, including additional
libvgm reference cores, see the upstream
[THIRD_PARTY_NOTICES.md](https://github.com/emef2247/msx_vgm2mml/blob/main/THIRD_PARTY_NOTICES.md).

## Native builds and binary redistribution

### win-iconv (Windows release cross-build)

Project: [win-iconv](https://github.com/win-iconv/win-iconv)

Author: Yukihiro Nakadaira

License: public-domain dedication, as stated in the upstream
[readme.txt](https://github.com/win-iconv/win-iconv/blob/master/readme.txt).

The upstream readme states: "win_iconv is placed in the public domain."

The Windows cross-build workflow installs Ubuntu's
`win-iconv-mingw-w64-dev` package and links its static iconv archive for
CP932 text conversion in `src/merge.c`. This package is distinct from
GNU libiconv. See [Ubuntu source package information](https://packages.ubuntu.com/source/noble/win-iconv).
The release runner determines the installed package version; record the
actual version and archive path for each published binary.

### MinGW-w64 and GCC runtime

Projects: [MinGW-w64](https://www.mingw-w64.org/),
[GCC](https://gcc.gnu.org/).

The Windows build uses MinGW-w64 and static linking; the executable may
contain runtime/startup code from the toolchain. The MinGW-w64 project
licenses differ by component. See its [COPYING](https://github.com/mingw-w64/mingw-w64/blob/master/COPYING)
and the copyright and license files shipped with the exact runtime packages.

Applicable GCC runtime files are distributed under GPL with the
[GCC Runtime Library Exception 3.1](https://www.gnu.org/licenses/gcc-exception-3.1.en.html)
where the file's notice specifies that exception. The exception applies to
eligible compilations, not to every third-party library linked by GCC.

Preserve the applicable notices from the actual linked runtime packages in
binary distributions. Record the package versions and verify the link result
before publishing artifacts.

### GNU libiconv (alternative Windows native build)

Project: [GNU libiconv](https://www.gnu.org/software/libiconv/)

The native Windows setup uses WinLibs/MinGW. Depending on the installed
toolchain, CMake may find GNU libiconv instead of win-iconv. GNU libiconv
is a different library; its library code is subject to the LGPL terms of
the corresponding release. Native Windows builds made with GNU libiconv
are intended for local use unless the distributor has addressed the
applicable license obligations, including any required source and
relinking arrangements for static linking.

Use the Linux/WSL cross-build with win-iconv for the planned official
Windows release. Do not assume a native WinLibs executable has the same
dependency or redistribution conditions merely because the binary has the
same name.

### Linux system libraries and build tools

The Linux build uses the system C library, its iconv implementation, and
the mathematics library (`libm`). GCC and CMake are build tools. The
standard Linux release is not intended to bundle separate copies of the
system libraries or toolchain executables. Check the actual linked
dependencies and any embedded runtime code when preparing a binary release.

## Distribution checklist

- Include this notice and the project `LICENSE` in source and binary
  distributions.
- Use the stated cross-build workflow for the Windows release and confirm
  the actual iconv library selected by CMake.
- Retain the exact licensing and copyright documentation of any
  third-party runtime components embedded in the distributed executable,
  along with their versions and any applicable redistribution materials.
- Do not bundle MGSC, MGSDRV, libkss, reference cores, or other external
  tools unless their own terms have been checked and met.
- Music, VGM inputs, sample data, and recordings are not licensed by
  the converter's MIT license. Use and redistribute them only with
  appropriate permissions.

This document records the identified source references and build
configuration. It is not a complete audit of a specific release binary.
