# ライセンスの適用範囲 / Licensing

このリポジトリは Neko Project 21/W (NP21/W) ver0.86 rev104 beta10 のソースを改変したもので、
**全体に単一のライセンスは適用されません。**

## ルートの LICENSE(BSD 3-Clause, manymids)が適用されるもの

- `np21w-src-rev104/win9x/arcl_mcp.cpp`, `arcl_mcp.h`, `arcl_proto.h`
- `np21w-src-rev104/win9x/atlbase.h`, `afxres.h`(ATL/MFC なしでビルドするための自作の互換ヘッダ)
- `np21w-src-rev104/ARCL_MCP.md`, `ARCL_IMPLEMENTATION_PLAN.md`
- `arcl_common_spec.md`、ルートのファイル、`tools/`
- 下記「改変した本家ファイル」への manymids による変更部分

## それ以外

原著作者のライセンスがそのまま適用されます。全文は `np21w-src-rev104/LICENSES/` と各ソースの冒頭にあります。

| 対象 | ライセンス |
|---|---|
| NP2 / NP21/W 本体 | 修正 BSD (NP2 developer team ほか) |
| `sound/fmgen` | cisc 氏の独自条件(下記) |
| `sound/mame` | GPL-2.0-or-later |
| `i386c/ia32/instructions/fpu/fpemul_dosbox*.c` | GPL-2.0-or-later |
| `wab/tgui9680*` | GPL(`LICENSE-TGUI9680.TXT` を参照) |
| その他の部品 | `LICENSES/` を参照 |

- **fmgen**: 配布時はフリーソフトとすること、由来と改変内容を明示すること、付属文書を改変せず添付することが条件です。
  商用ソフト(シェアウェア含む)への組み込みには、事前に作者の合意が必要です。本リポジトリでは rev104 の fmgen を変更していません。
- **GPL のコード**: ソースには含まれますが、`np21vs2019.vcxproj` の x64 Release 構成では無効です
  (`USE_MAME_BSD` を定義し、`SUPPORT_FPU_DOSBOX` / `SUPPORT_FPU_DOSBOX2` / `SUPPORT_TRIDENT_TGUI` は未定義)。
  これらを有効にしたバイナリは全体のライセンスが変わり、fmgen の条件と両立しない可能性があります。

## 改変した本家ファイル(rev104 beta10 との差分)

`np21w-src-rev104/` 以下:

- `i386c/cpumem.c`, `i386c/ia32/cpu.h`, `i386c/ia32/interface.c`
- `keystat.c`, `keystat.h`, `pccore.c`, `pccore.h`
- `sound/sound.c`
- `win9x/np2.cpp`, `win9x/np2arg.cpp`, `win9x/np2arg.h`, `win9x/mousemng.cpp`
- `win9x/np21vs2019.vcxproj`, `win9x/np21vs2019.vcxproj.filters`, `win9x/x64/vs2010/x64.props`

本家の `.gitignore` と、`np2tool/` 以下のビルド済みフロッピーイメージ(`*.hdm`、6 個)は含めていません。
イメージが必要な場合は本家の配布物から入手してください。
