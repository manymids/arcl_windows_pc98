# PC-98 ARCL 未対応 API 実装計画

## 目的

`ARCL_MCP.md` の現在実装を、`arcl_common_spec.md` の残りの共通 API と
PC-98 固有観測へ段階的に拡張する。各段階は Release x64 ビルドと stdio MCP
の自動疎通試験を通してから次へ進む。

本計画では「tool 名だけを公開して未実装エラーにする」ことはしない。公開した
tool は、少なくとも仕様で約束した観測または操作を実行できる状態にする。

## 現在の基盤

- MCP I/O、Win32 UI、エミュレーションは別スレッド。
- Control、画面取得、キー・ASCII text・マウス・入力状態・入力マクロ、媒体操作、
  コンソール VRAM 読取り、CPU/メモリ/GDC/EGC/DMA/IRQ 観測、状態保存を実装済み。
- `--mcp-layers` は tool の列挙と呼出しの両方を制限する(v0.6 からはカンマ区切りの
  `control,l0,...` / `all`。数字ひとつの `0..4` も別名として残す)。
- すべてのコア操作は `arcl_mcp_poll()` からエミュレーションスレッドで行う。

## 優先順位と段階

### Phase 1 — 入力と文字列観測の完成

対象:

- `arcl_joypad`
- `arcl_input_macro` の mouse / joypad step
- `arcl_type` の PC-98 文字コード入力
- `arcl_console_read` の PC-98 文字コードから UTF-8 への変換

実装方針:

1. MCP 専用の仮想ジョイパッド状態を追加し、既存のジョイパッド読取り経路へ
   合成する。ホストの物理ジョイパッド状態は上書きしない。
2. macro の step を `key`、`mouse`、`joypad`、`type`、`run`、`clear` に統一し、
   各 step のフレーム境界適用を維持する。
3. Unicode 入力を CP932 へ変換し、PC-98 の `key.txt` 定義にあるキー列を利用する。
   変換できない文字は、適用済み step 数を返して明示的に失敗させる。
4. テキスト VRAM の文字・属性面を読み、ASCII と JIS/Shift-JIS 相当の文字を UTF-8
   行配列へ変換する。グラフィック画面だけの状態は空配列と理由を返す。

受入試験:

- `press → input_state → release → input_state` で保持状態が一致する。
- macro の key / mouse / joypad / run 混在列が順番どおり適用される。
- DOS の ASCII と日本語表示を `console_read` で UTF-8 として取得できる。

### Phase 2 — L1 のシェル・媒体操作

対象:

- `arcl_host_dir`
- `arcl_command`
- `arcl_mount` の接続媒体・読み取り専用状態の完全な列挙

実装方針:

1. 共有ディレクトリが有効な構成だけを `arcl_host_dir` に公開する。列挙範囲は
   エミュレータで設定した共有ルートに固定し、任意ホストパスは受け取らない。
2. `arcl_command` は `type`、`run`、`console_read` を組み合わせる。プロンプトは
   引数で明示し、`text_match` 実装後に完了待ちを行う。
3. `arcl_mount` は FDD/HDD/CD の挿入・排出・接続済みパス・read-only を返す。

受入試験:

- DOS コマンドを送信し、プロンプト復帰と出力行を一つの MCP 応答で得られる。
- 許可外のホストパス列挙を拒否する。
- mount / run / screenshot の組合せで媒体差し替えが確認できる。

### Phase 3 — 実行停止・デバッガ API

対象:

- `arcl_write_registers`
- `arcl_step`
- `arcl_breakpoint`（exec / read / write / access）
- `arcl_run` の `text_match` と `until_break`

実装方針:

1. CPU コアの命令境界に ARCL 停止判定フックを追加する。命令実行中に MCP を
   呼び戻さず、停止理由だけを記録する。
2. メモリ read/write 関数に watchpoint 判定を追加する。範囲・アクセス種別・最初の
   命中アドレス・PC を記録し、再帰アクセスを抑止する。
3. `arcl_step` は CPU の既存 single-step 経路を使い、命令一つの後に必ず停止する。
   DMA/I/O 等が並行して進む場合の保証範囲を文書化する。
4. register 書込みは安全なフィールドだけを選択更新し、segment register は既存の
   セグメント再解決処理を通す。
5. `text_match` は UTF-8 console 行を各フレーム後に照合する。

受入試験:

- exec BP と各 watchpoint が最初の命中で停止し、理由・アドレス・PC を返す。
- `run(until_break)` と `run(text_match)` が指定停止理由で返る。
- step 前後で EIP と逆アセンブル結果が一命令分だけ進む。

### Phase 4 — 音声観測

対象:

- `arcl_audio_record`
- PC-98 固有の音源レジスタ観測 API

実装方針:

1. 再生リングバッファとは別に、エミュレーション側ミキサ出力へ録音タップを追加する。
   実時間再生デバイスを経由しない。
2. `frames` 実行中だけ PCM を収集し、peak、RMS、無音判定、最初の非無音サンプルを
   集計する。任意の `path` に WAV を保存する。
3. FM/SSG/PCM 等の既存レジスタをチャンネル単位でデコードし、PC-98 固有 tool として
   公開する。生レジスタの丸投げはしない。

受入試験:

- 無音状態とビープ/BGM 状態で peak/RMS/無音判定が異なる。
- 同じ state から同じ frame 数を録音すると PCM とメトリクスが一致する。
- WAV ヘッダ、チャンネル数、サンプル数が応答値と一致する。

### Phase 5 — 巻戻し・速度・高度な画面観測

対象:

- `arcl_rewind`
- `arcl_speed`
- `arcl_sprites`
- 画面レイヤ、VRAM、音源以外の PC-98 固有詳細

実装方針:

1. フレーム境界で差分または定期フル state を保存する巻戻し履歴を持つ。容量上限、
   キーフレーム間隔、ディスク I/O を設定化する。
2. speed は連続実行だけに適用し、`arcl_run` のフレーム決定性を変えない。
3. PC-98 にスプライトハードウェアが存在しない構成では `arcl_sprites` を公開しない。
   代わりに GDC/EGC、テキスト、グラフィック面を `arcl_video` / `pc98_gdc` で明示する。

受入試験:

- rewind 後に frame、画面、CPU レジスタ、入力状態が保存地点と一致する。
- speed 変更が連続実行の実時間だけを変え、`arcl_run(120)` の結果を変えない。

## 横断作業

### 応答契約

- tool 成功・失敗を問わず、可能な限り `machine`、`frame`、`state`、`running` を返す。
- 時間を進める tool は必ず `frames_used` を返す。
- 停止した tool は `stop_reason` を返す。
- save/load/rewind で frame 番号も復元する。

### レイヤ公開

- 各 tool に Control / L0 / L1 / L2 / L3 / L4 を割り当てる。
- `tools/list` と `tools/call` の判定を共通関数に集約する。
- 構成上利用不可な tool は公開しない。公開後に「未実装」だけを返さない。

### 安全性

- MCP worker はエミュレータ状態へ直接触れない。
- デバッガ書込み、媒体操作、ロード、巻戻しはエミュレーションスレッドで直列化する。
- host directory と媒体パスは明示された許可ルートに限定する。

## 主な変更予定ファイル

| ファイル | 役割 |
| --- | --- |
| `win9x/arcl_mcp.cpp` | MCP schema、JSON 処理、tool dispatch、非コア観測 |
| `win9x/arcl_mcp.h` | エミュレータ・デバッガ・音声フックの境界 |
| `win9x/np2.cpp` | フレーム境界、実行停止、速度、巻戻し管理 |
| `i386c/*` / `i286c/*` | 命令境界・breakpoint フック（最小限） |
| `i386c/cpumem.*` | watchpoint 判定フック |
| `sound/*` / `win9x/soundmng.*` | 再生と独立した録音タップ |
| `ARCL_MCP.md` | 公開 API、保証範囲、MCP 起動例 |

## 完了条件

1. `--mcp-layers=0..4` で正しい tool だけが列挙・実行される。
2. 各公開 tool に成功・異常系の stdio MCP 試験がある。
3. save → 操作 → load → 同一操作で画面・CPU・入力状態が一致する。
4. Release x64 ビルドが v143 と workspace-local YASM で再現可能である。
5. 音声、停止制御、巻戻しの決定性・制約を `ARCL_MCP.md` に明記する。

## v0.6 統合型への対応(2027-01-01)

共通仕様 v0.6 の 12 章に合わせた。応答の包み(12.1/12.2)、時間を進める tool の
`frames_used` / `stop_reason`(12.3)、番地の書き方(12.4)、入力の引数とキー名
(12.5/12.6)、マクロの `{tool, args}`(12.7)、PNG の画面と音声の欄(12.8)、名前付き
保存枠と `path`(12.9)、`break` の報告(12.10)、`arcl_status` の欄(12.11)。
JSON と JSON-RPC の処理は `win9x/arcl_proto.h` に分け、Windows なしで試験できるようにした。

仕様で未決だった 3 点は、2027-01-01 に案のとおり決まった(仕様 12.3 / 12.4 / 12.10 に追記)。
コードの注記も `ARCL v0.6 12.x` として決まった規則を書いている。

1. 自由実行中(`arcl_resume`)のブレークポイント: デバッガのように止める。ブレークポイントが
   あるあいだ、自由実行のフレームも 1 命令ずつ実行する。
2. レジスタの値: 番地と同じ `"0x…"` 文字列。入力は整数も受け付ける。
4. 停止時の PC: `ia32_arcl_step` が命令の頭で取る線形番地(CS のベース + EIP)で、命令単位で正確。

`arcl_rewind` の既定の容量は 0(保存しない)にした(2027-01-01 の決定)。巻き戻しが要るときは
`{"action": "configure", "capacity": 120}` などで有効にする。有効にすると 1 フレームごとに
ディスクへ保存するので `arcl_run` は遅くなる。
