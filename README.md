# msx_vgm2mml (C port)

[日本語](#日本語) | [English](#english)

## 日本語

VGMに記録されたレジスタ操作を解析し、音符・音価・音量・音色などの演奏情報を抽出して、MSX向けMML（MGSDRV用）を生成するツールです。

MMLに加え、VGMの生成や、編集用のMML・MIDI（SMF）を出力するBlueprint機能にも対応しています。また、複数のサウンドカートリッジの構成に合わせたVGMを生成することができます。

本リポジトリは [msx_vgm2mml（Python版）](https://github.com/emef2247/msx_vgm2mml) v2.7.1をベースに、C（C99）で再実装したものです。変換処理はCで完結するため、通常の実行にPythonは必要ありません。

Python版を仕様・変換結果の基準とし、演奏情報を保持する共通の中間表現（Musical Layer）を経由する構成も引き継いでいます。C版は独立した実装であり、Python版を置き換えるものではありません。

## ダウンロード

ビルド済みバイナリは [GitHub Releases](https://github.com/emef2247/msx_vgm2mml_c_port/releases) で提供予定です。

| OS | アーカイブ（`<tag>` はリリースタグ） | 実行ファイル |
| --- | --- | --- |
| Windows x64 | `msx_vgm2mml-<tag>-windows-x86_64.zip` | `msx_vgm2mml.exe` |
| Linux x86-64 | `msx_vgm2mml-<tag>-linux-x86_64.tar.gz` | `msx_vgm2mml` |

アーカイブを展開して、コマンドラインから実行してください。配布用Windows版はMinGW-w64とwin-iconvを使用してクロスビルドする構成で、別途iconvのDLLを用意する必要はありません。Linux版は実行環境に適合するバイナリを使用してください。

## 使い方

以下はLinux／WSLの例です。Windowsでは `./msx_vgm2mml` を `.\msx_vgm2mml.exe` に置き換えてください。出力ディレクトリがない場合は、PowerShellで `New-Item -ItemType Directory -Force OUTDIR` を実行してください。

### VGMファイルを指定して変換

MML・VGM・Blueprintの出力を試みます。出力できる形式は入力音源や演奏情報によって異なります。

```bash
mkdir -p OUTDIR
./msx_vgm2mml INPUT.vgm --outdir OUTDIR --debug
```

MGSDRV用MMLのみを生成したい場合は、`--target` を指定できます。

```bash
./msx_vgm2mml INPUT.vgm --outdir OUTDIR --target
```

### VGMファイルを含むディレクトリを指定して一括変換

```bash
./msx_vgm2mml INDIR --outdir OUTDIR --debug
```

入力ディレクトリを再帰的に探索し、相対ディレクトリ構造を維持して出力します。入力先と出力先は別々のディレクトリにしてください。変換に失敗したファイルがあっても他のファイルの変換を続け、最後に成功数を表示します。

C版ではMGSファイルのコンパイルや再生検証は行いません。生成したMMLをMGSにするには、別途MGSCなどのコンパイラを使用してください。詳細はPython版の [環境構築](https://github.com/emef2247/msx_vgm2mml/blob/main/docs/setup_mgs_tools.ja.md) を参照してください。

### Blueprintの出力

通常のMMLとは別に、演奏情報を編集用のMMLおよびMIDI（SMF）として出力するBlueprint機能を搭載しています。

また、対応する入力では `blueprint/ndp/` にMSX用PSGドライバ「NDP」形式のMMLが生成されます。

Blueprintでは、音色や音量の再現よりも、音符・音価・休符・繰り返しといった楽曲の構造を抽出することを重視しています。

詳細はPython版の [Blueprintの仕様](https://github.com/emef2247/msx_vgm2mml/blob/main/docs/musical_blueprint.md) を参照してください。

### 主なオプション

| オプション | 説明 |
| --- | --- |
| `--outdir OUTDIR` | 出力先ディレクトリ。ディレクトリ入力時は入力の相対構造を維持 |
| `--debug` | MML・VGM・Blueprintに加えて診断情報も出力 |
| `--target` | MGSDRV用MMLを生成 |
| `--vgm-variants` | サウンドカートリッジ構成別のVGMに加え、`tracks/`と`blueprint/`も生成 |
| `--force` | 未対応の処理を省略できる場合は変換を継続 |
| `--dump-passes` | `--debug` と併用して解析途中の情報を出力 |
| `--help` | コマンドラインの使い方を表示 |

`--vgm-variants` を指定した実行では、構成別VGMに加えて、通常の生成物である `tracks/`（MGSDRV用MMLと参照VGM）と `blueprint/`（編集用MML・MIDI）も同じ実行で生成されます（Python版 `scripts/export_mgs.py` の1回の実行と同じ構成です）。Blueprintは常設の生成物であり、debug専用の機能ではありません。C版ではMGSCコンパイルを行わないため `tracks/<曲名>.mgs` は生成されません。また、この実行では診断情報は出力されません。診断情報が必要な場合は `--debug` を個別に実行してください。`--target` はMMLのみを生成する単独ルートです。

オプションなしではVGMのヘッダー情報とコマンド統計を表示します。`--outdir` のみを指定した場合は解析用CSVなどを出力します。

`--force` を指定しても、すべての入力を変換できるわけではありません。生成結果と診断情報を確認してください。

## 対応する音源

以下は移植元であるPython版v2.7.1の対応範囲を示す表です。C版もこの範囲を移植対象としていますが、すべての入力・出力の組み合わせで同等性が確認済みという意味ではありません。MGS変換欄はC版ではMGSDRV用MMLの生成までに相当します。

| VGMの音源 | MGS変換 | Blueprint | vgm-variants |
| --- | :---: | :---: | :---: |
| PSG／SSG（AY系） | ○ | ○ | ○ |
| OPLL（YM2413） | ○ | ○ | ○ |
| SCC | ○ | ○ | ○ |
| SCC-I（K052539） | ○ | ○ | ○ |
| DCSG（SN76489） | ― | ○ | ○ |
| DCSGx2 | ― | ○ | ○ |
| HuC6280 | △ | ○ | ○ |
| NES APU | ○ | ○ | ○ |
| FDS | ○ | ○ | ○ |
| OPM（YM2151） | ― | ○ | ○ |
| OPM＋MSM6258 | ― | ― | ○ |
| OPNA（YM2608） | ― | ○ | ○ |
| OPN2（YM2612） | ― | ○ | ○ |
| OPN（YM2203） | ― | ○ | ○ |
| OPN＋SegaPCM | ― | ― | ○ |

○：対応　△：近似変換　―：非対応（Python版の仕様）

### MML生成

PSG／SSG、OPLL、SCC、SCC-Iの演奏情報をMGSDRV用MMLに変換します。NES APUやHuC6280についても、MSX向けの演奏情報に変換する経路を備えています。

## VGM出力

VGMから抽出した演奏情報をもとに、VGMファイルを生成できます。

```bash
./msx_vgm2mml INPUT.vgm --outdir OUTDIR --debug
```

## 変換と再生の注意点

VGMとMMLでは表現方法や制約が異なるため、元の演奏を完全に再現できるとは限りません。Blueprintについても、音源固有の制御やPCMなど、楽譜として表現できない情報があります。

また、MGSのコンパイルや実機プレーヤーにはバッファサイズの制約があります。MGSが大きすぎる場合は、生成されたMMLを編集または分割してください。

### Python版との違い

- C版ではMGSコンパイル、外部ツールの自動セットアップ、コンパイル後のKey-On検証は行いません。
- VGZ（gzip圧縮されたVGM）もそのまま入力できます。拡張子ではなく内容のマジックバイトで判定するため、gzip圧縮された `.vgm` ファイルも扱えます。
- Python版の `--output-format`、`--timeout` は未対応です。
- Python版との同等性は段階的に検証しています。各音源の変換結果や出力ファイルが常に完全に一致するとは限りません。

MGSのサイズ制限など、共通の注意点は [Python版README](https://github.com/emef2247/msx_vgm2mml#トラブルシューティング) を参照してください。

## いろんなサウンドカートリッジで鳴らしてみる

`--vgm-variants` を付けて実行すると、サウンドカートリッジの構成ごとのVGMを生成します。SFG-01（OPM）やMakoto（OPNA）といったカートリッジで、変換した曲を鳴らすための機能です。

```bash
./msx_vgm2mml INPUT.vgm --outdir OUTDIR --vgm-variants --force
./msx_vgm2mml INDIR --outdir OUTDIR --vgm-variants --force
```

生成物は `vgm-variants/<1本目のプロファイル名>/<曲名>.vgm` に出力されます。組み合わせは1本目のフォルダの下に、追加要素の名前のサブフォルダに入ります（例：`vgm-variants/sfg01/makoto/<曲名>.vgm`、`vgm-variants/layered/scc/<曲名>.vgm`）。変換不能な構成や、親プロファイルと同一のVGMは出力されません。同じ実行で `tracks/`（MMLと参照VGM）と `blueprint/` も出力されます。

以下はPython版のプロファイル対応表です。C版の移植目標の目安として掲載しています。

| プロファイル | psg | scc | scci | opll | dcsg | dcsgx2 | apu | apu_fds | huc6280 | opna | opm | opn2 | opm_msm6258 | opm_segapcm | opn | opn_segapcm |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| sfg01 | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ | △ | ○ | ○ | △ | △ | △ | ○ | △ |
| makoto | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ | △ | ○ | ○ | ○ | ○ | △ | ○ | △ |
| misato | ○ | ○ | ○ | ○ | ○ | ○ | △ | △ | △ | △ | ○ | △ | △ | △ | ○ | △ |
| msxaudio | ○ | — | — | ○ | ○ | ○ | ○ | △ | △ | — | — | — | — | — | — | — |
| opl3 | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ | △ | ○ | — | — | △ | — | — |

各プロファイルでは、入力VGMから抽出した演奏情報を、対応するサウンドカートリッジの音源へ割り当てます。複数の音源が混在する場合は、音源ごとの優先順位に従ってチャンネルを割り当てます。音源の仕様やチャンネル数の制約により、一部の演奏情報を再現できない場合があります。

各プロファイルの詳細は [--vgm-variantsの詳細（Python版）](https://github.com/emef2247/msx_vgm2mml/blob/main/README.vgm-variants.md) を参照してください。

## ソースコードからビルド

CMake 3.21以降とGNU系のCコンパイラが必要です。

```bash
git clone https://github.com/emef2247/msx_vgm2mml_c_port.git
cd msx_vgm2mml_c_port
```

### Linux／WSL（Debian・Ubuntu系）

```bash
./setup.sh              # 必要なツールの導入とLinux版のビルド
./setup.sh --windows    # Linux版に加えてWindows x64版もクロスビルド
./setup.sh --no-build   # 必要なツールの導入のみ
```

使用パッケージは `build-essential`、`cmake` です。Windows向けクロスビルドには `gcc-mingw-w64-x86-64` と `win-iconv-mingw-w64-dev` も使用します。

### Windows

`setup.bat` を実行するか、PowerShellで以下を実行してください。

```powershell
.\setup.ps1
.\setup.ps1 -NoBuild
```

不足している場合、wingetでCMake（`Kitware.CMake`）およびMinGW/WinLibs（`BrechtSanders.WinLibs.POSIX.UCRT`）を導入します。MSVCでのビルドには対応していません。ネイティブWindowsビルドでは、環境によってGNU libiconvが静的リンクされる場合があります。配布用のWindows版はLinux／WSLからwin-iconvを使用してクロスビルドすることを推奨します。詳しくは [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) を参照してください。

### CMakeで手動ビルド

| プリセット | ビルド環境 | 生成ファイル |
| --- | --- | --- |
| `linux` | Linux／WSL | `msx_vgm2mml` |
| `windows-cross` | Linux／WSL（MinGW-w64） | `msx_vgm2mml.exe` |
| `windows` | Windows（MinGW） | `msx_vgm2mml.exe` |

```bash
cmake --preset linux
cmake --build --preset linux
```

対象に合わせて、両方のコマンドの `linux` を `windows-cross` または `windows` に変更してください。Windows向けビルドに必要なiconvはセットアップスクリプトで導入します。

ビルド用ファイルは `build/<preset>/` に、実行ファイルはリポジトリのルートに生成されます。

## 構成

- `src/`：VGM解析、音源ごとの状態管理、Musical Layer、MML・VGM・Blueprint生成
- `tests/`：Python版との同等性検証用スクリプト
- `CMakeLists.txt`、`CMakePresets.json`：ビルド設定
- `setup.sh`、`setup.ps1`、`setup.bat`：環境構築とビルド
- `.github/workflows/release.yml`：Linux版とWindows版のビルド・リリース用ワークフロー

## ライセンス・謝辞

Copyright (c) 2026 emef2247.

本プロジェクトは [MIT License](LICENSE) で公開しています。第三者コンポーネントおよび参照資料には、それぞれのライセンスが適用されます。

本プロジェクトの開発・検証に関連する各プロジェクトの開発者、メンテナー、貢献者の皆様に感謝します。

| プロジェクト | 用途 |
| --- | --- |
| [MGSC／mgsc-js](https://github.com/digital-sound-antiques/mgsc) | MML→MGSコンパイル（外部ツール） |
| [MGSDRV](https://www.gigamix.jp/mgsdrv/) | 出力MMLの対象ドライバ |
| [libkss-js／libkss](https://github.com/digital-sound-antiques/libkss-js) | Python版でのMGS再生・検証 |
| [vgm-conv](https://github.com/digital-sound-antiques/vgm-conv) | Python版でのPSG→FMの音色・音量対応方式の参考 |

第三者コンポーネントの著作権表示、参照元、ライセンスおよびバイナリ配布時の注意事項については [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) を参照してください。

---

## English

A tool that analyzes register operations recorded in VGM files, extracts musical information such as notes, durations, volumes, and timbres, and generates MML for MSX systems (MGSDRV).

In addition to MML output, it supports VGM generation and a Blueprint feature that produces editable MML and MIDI (SMF) files. It can also generate VGM files for various combinations of sound cartridges.

This repository is a C99 reimplementation of [msx_vgm2mml (Python)](https://github.com/emef2247/msx_vgm2mml) v2.7.1. Python is not required to run the converter.

The Python implementation remains the reference for conversion behavior and the shared musical representation (Musical Layer). The C port is an independent implementation, not a replacement for the Python project.

## Download

Prebuilt binaries are planned for [GitHub Releases](https://github.com/emef2247/msx_vgm2mml_c_port/releases).

| OS | Archive (`<tag>` is the release tag) | Executable |
| --- | --- | --- |
| Windows x64 | `msx_vgm2mml-<tag>-windows-x86_64.zip` | `msx_vgm2mml.exe` |
| Linux x86-64 | `msx_vgm2mml-<tag>-linux-x86_64.tar.gz` | `msx_vgm2mml` |

Extract the archive and run the executable from the command line. The planned Windows release is cross-built with MinGW-w64 and win-iconv and does not require a separate iconv DLL. Use a Linux binary compatible with your system.

## Usage

The examples below use Linux/WSL. On Windows, replace `./msx_vgm2mml` with `.\msx_vgm2mml.exe`. If the output directory does not exist, create it with `New-Item -ItemType Directory -Force OUTDIR` in PowerShell.

### Convert a VGM file

Attempt to generate MML, VGM, and Blueprint output. The available output formats depend on the input sound chips and musical information.

```bash
mkdir -p OUTDIR
./msx_vgm2mml INPUT.vgm --outdir OUTDIR --debug
```

To generate only MGSDRV-compatible MML, use `--target`:

```bash
./msx_vgm2mml INPUT.vgm --outdir OUTDIR --target
```

### Batch conversion of a directory containing VGM files

```bash
./msx_vgm2mml INDIR --outdir OUTDIR --debug
```

The input directory is searched recursively, and its relative directory structure is preserved in the output. Keep the input and output directory trees separate. If an individual conversion fails, processing continues with the remaining files and reports the total number of successful conversions.

The C port does not compile MGS files or verify their playback. To compile the generated MML into MGS, use MGSC or another appropriate compiler separately. See [Tool Setup (Python project)](https://github.com/emef2247/msx_vgm2mml/blob/main/docs/setup_mgs_tools.md).

### Blueprint Output

In addition to standard MML output, the Blueprint feature generates editable MML and MIDI (SMF) files from the extracted musical information.

For applicable inputs, the `blueprint/ndp/` subfolder also receives MML in the format of NDP, a PSG driver for MSX.

Blueprint focuses on musical structure, such as notes, durations, rests, and repetitions, rather than reproducing the original timbres and volume characteristics. The generated files can be used for MML editing, arrangement, and further processing in DAWs.

For details, see the [Blueprint Specification (Python project)](https://github.com/emef2247/msx_vgm2mml/blob/main/docs/musical_blueprint.md).

### Main Options

| Option | Description |
| --- | --- |
| `--outdir OUTDIR` | Specify the output directory; preserve relative paths for directory inputs |
| `--debug` | Generate MML, VGM, and Blueprint output, plus diagnostic information |
| `--target` | Generate MGSDRV-compatible MML |
| `--vgm-variants` | Generate cartridge-configuration VGMs, plus `tracks/` and `blueprint/` |
| `--force` | Continue conversion where unsupported operations can be omitted |
| `--dump-passes` | Use with `--debug` to output intermediate analysis data |
| `--help` | Show command-line usage |

A run with `--vgm-variants` also generates the standing production outputs `tracks/` (MGSDRV MML and the reference VGM) and `blueprint/` (editable MML and MIDI) in the same run, matching a single run of the Python `scripts/export_mgs.py`. Blueprint is a standing production output, not a debug-only feature. The C port does not run the MGSC compile, so `tracks/<song>.mgs` is not generated, and this run does not emit diagnostic information; run `--debug` separately when diagnostics are needed. `--target` remains a standalone MML-only route.

With no options, the tool displays VGM header information and command statistics. Specifying only `--outdir` produces analysis CSVs and related data.

The `--force` option does not guarantee successful conversion of every input. Check the generated files and diagnostic output.

## Supported Sound Chips

The following table describes the support matrix of the upstream Python v2.7.1 implementation. It represents the scope of the C port, not a guarantee that every input/output combination has been verified for equivalence. For the C port, the MGS conversion column refers to MML generation only.

| VGM Sound Chip | MGS Conversion | Blueprint | VGM Variants |
| --- | :---: | :---: | :---: |
| PSG / SSG (AY family) | Yes | Yes | Yes |
| OPLL (YM2413) | Yes | Yes | Yes |
| SCC | Yes | Yes | Yes |
| SCC-I (K052539) | Yes | Yes | Yes |
| DCSG (SN76489) | No | Yes | Yes |
| DCSGx2 | No | Yes | Yes |
| HuC6280 | Approximate | Yes | Yes |
| NES APU | Yes | Yes | Yes |
| FDS | Yes | Yes | Yes |
| OPM (YM2151) | No | Yes | Yes |
| OPM + MSM6258 | No | No | Yes |
| OPNA (YM2608) | No | Yes | Yes |
| OPN2 (YM2612) | No | Yes | Yes |
| OPN (YM2203) | No | Yes | Yes |
| OPN + SegaPCM | No | No | Yes |

### MML Generation

Musical information from PSG/SSG, OPLL, SCC, and SCC-I is converted into MGSDRV-compatible MML. The port also includes projection paths for NES APU and HuC6280 sources.

## VGM Output

The tool can generate VGM files from musical information extracted from the source VGM.

```bash
./msx_vgm2mml INPUT.vgm --outdir OUTDIR --debug
```

## Conversion and Playback Limitations

Because VGM and MML have different representations and constraints, the original performance may not always be reproduced accurately. Blueprint files may omit chip-specific controls and PCM data that cannot be represented as a musical score.

MGS compilation and actual MSX players also have buffer-size limitations. Edit or split the generated MML if the resulting MGS data exceeds those limits.

### Differences from the Python Version

- MGS compilation, external tool setup, and post-compilation Key-On verification are not performed by the C port.
- VGZ files (gzip-compressed VGM) can be used directly as input. Detection is by the gzip magic bytes, not the file name, so a gzipped file named `.vgm` also works.
- The Python options `--output-format` and `--timeout` are not supported.
- Equivalence with the Python implementation is being verified incrementally. Identical conversion results and output files are not guaranteed for every input.

See the [Python README](https://github.com/emef2247/msx_vgm2mml#troubleshooting) for shared limitations, including MGS size limits.

## Playing on Various Sound Cartridges

Use `--vgm-variants` to generate VGM files for different sound cartridge configurations. This feature lets you play converted songs using cartridges such as SFG-01 (OPM) and Makoto (OPNA).

```bash
./msx_vgm2mml INPUT.vgm --outdir OUTDIR --vgm-variants --force
./msx_vgm2mml INDIR --outdir OUTDIR --vgm-variants --force
```

Output goes to `vgm-variants/<first cartridge profile>/<song>.vgm`. Combinations are placed in subfolders named after the additional elements (e.g. `vgm-variants/sfg01/makoto/<song>.vgm`, `vgm-variants/layered/scc/<song>.vgm`). Configurations that cannot be generated and files identical to the parent profile are omitted. The same run also writes `tracks/` (MML and reference VGM) and `blueprint/`.

The following is the Python implementation's profile matrix, provided as a reference for the scope of the C port.

| Profile | psg | scc | scci | opll | dcsg | dcsgx2 | apu | apu_fds | huc6280 | opna | opm | opn2 | opm_msm6258 | opm_segapcm | opn | opn_segapcm |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| sfg01 | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Approximate | Yes | Yes | Approximate | Approximate | Approximate | Yes | Approximate |
| makoto | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Approximate | Yes | Yes | Yes | Yes | Approximate | Yes | Approximate |
| misato | Yes | Yes | Yes | Yes | Yes | Yes | Approximate | Approximate | Approximate | Approximate | Yes | Approximate | Approximate | Approximate | Yes | Approximate |
| msxaudio | Yes | No | No | Yes | Yes | Yes | Yes | Approximate | Approximate | No | No | No | No | No | No | No |
| opl3 | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Approximate | Yes | No | No | Approximate | No | No |

Each profile maps the musical information extracted from the input VGM to the sound chips available in the corresponding MSX sound cartridge configuration. When multiple sound sources are present, channels are allocated according to source priorities. Some performance details may not be reproduced due to hardware limitations or the number of available channels.

For details on each profile, see [--vgm-variants details (Python project)](https://github.com/emef2247/msx_vgm2mml/blob/main/README.vgm-variants.md).

## Build from Source

Requires CMake 3.21 or later and a GNU-compatible C compiler.

```bash
git clone https://github.com/emef2247/msx_vgm2mml_c_port.git
cd msx_vgm2mml_c_port
```

### Linux / WSL (Debian / Ubuntu)

```bash
./setup.sh              # Install prerequisites and build the Linux binary
./setup.sh --windows    # Also cross-build the Windows x64 binary
./setup.sh --no-build   # Install prerequisites only
```

The required packages are `build-essential` and `cmake`. Windows cross-building also uses `gcc-mingw-w64-x86-64` and `win-iconv-mingw-w64-dev`.

### Windows

Run `setup.bat`, or from PowerShell:

```powershell
.\setup.ps1
.\setup.ps1 -NoBuild
```

The script installs CMake (`Kitware.CMake`) and MinGW/WinLibs (`BrechtSanders.WinLibs.POSIX.UCRT`) via winget when needed. MSVC builds are not supported. Native Windows builds may statically link GNU libiconv depending on the toolchain. Use the Linux/WSL cross-build with win-iconv for release binaries. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

### Manual CMake Build

| Preset | Build environment | Executable |
| --- | --- | --- |
| `linux` | Linux / WSL | `msx_vgm2mml` |
| `windows-cross` | Linux / WSL (MinGW-w64) | `msx_vgm2mml.exe` |
| `windows` | Windows (MinGW) | `msx_vgm2mml.exe` |

```bash
cmake --preset linux
cmake --build --preset linux
```

Replace `linux` in both commands with `windows-cross` or `windows` as appropriate. The setup scripts install the iconv dependency used by Windows builds.

Build files are placed under `build/<preset>/`. The executable is written to the repository root.

## Project Structure

- `src/`: VGM analysis, chip state tracking, Musical Layer, MML, VGM, and Blueprint generation
- `tests/`: Equivalence checks against the Python implementation
- `CMakeLists.txt`, `CMakePresets.json`: Build configuration
- `setup.sh`, `setup.ps1`, `setup.bat`: Environment setup and build scripts
- `.github/workflows/release.yml`: Linux and Windows binary release workflow

## License and Acknowledgments

Copyright (c) 2026 emef2247.

Licensed under the [MIT License](LICENSE). Third-party components and referenced materials retain their respective licenses.

Special thanks to the developers, maintainers, and contributors of the following related projects:

| Project | Purpose |
| --- | --- |
| [MGSC / mgsc-js](https://github.com/digital-sound-antiques/mgsc) | MML-to-MGS compilation (external tools) |
| [MGSDRV](https://www.gigamix.jp/mgsdrv/) | Target driver for generated MML |
| [libkss-js / libkss](https://github.com/digital-sound-antiques/libkss-js) | MGS playback and validation in the Python project |
| [vgm-conv](https://github.com/digital-sound-antiques/vgm-conv) | Reference for PSG-to-FM timbre and volume mapping in the Python project |

For third-party copyright notices, references, licenses and binary redistribution considerations, see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
