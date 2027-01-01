# arcl_windows_pc98

PC-98 エミュレータ [Neko Project 21/W](https://simk98.github.io/np21w/) (ver0.86 rev104 beta10) に、
AI エージェントから操作・観測するための MCP サーバ機能 (ARCL) を組み込んだ**非公式の改変版**です。

**本家の開発者とは無関係です。この改変版の不具合を本家へ問い合わせないでください。**

## できること

`--mcp` を付けて起動すると、stdio の MCP サーバとして次の操作ができます。

- フレーム単位の実行、一時停止、リセット、ステート保存、巻き戻し
- 画面の取得、音声の録音、テキスト VRAM の読み取り
- キーボード、マウス、ジョイパッドの入力
- メモリ、レジスタ、逆アセンブル、ブレークポイント、GDC / EGC などの観測

詳細は [ARCL_MCP.md](np21w-src-rev104/ARCL_MCP.md)、共通仕様は [arcl_common_spec.md](arcl_common_spec.md) を参照してください。
共通仕様 v0.6 の統合型(12 章)に合わせてあり、`arcl_status` は `"arcl_spec": "0.6"` を返します。

## BIOS・ROM・ソフトウェアについて

**BIOS / ROM / フォント、OS、ゲームなどは一切同梱していません。配布や入手先の案内もしません。**
必要な場合は、ご自身が所有する実機から適法に取得したものを使ってください。

## ビルド (Windows x64)

必要なもの:

- Visual Studio 2022(C++ によるデスクトップ開発、v143 ツールセット)
- [Yasm](https://yasm.tortall.net/) の `yasm.exe` を `tools/yasm/yasm.exe` に置く

リポジトリのルートで実行します。

```powershell
& 'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe' `
  .\np21w-src-rev104\win9x\np21vs2019.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64
```

`np21w-src-rev104/bin/x64/Release/np21x64w.exe` ができます。

## MCP クライアントからの利用

ルートの `.mcp.json` は、このフォルダを作業ディレクトリにして起動するクライアント用です。
別の場所から使う場合は、`np21w-mcp.cmd` を絶対パスで指定してください。

```json
{
  "mcpServers": {
    "pc98": {
      "command": "cmd",
      "args": ["/c", "C:\\path\\to\\arcl_windows_pc98\\np21w-mcp.cmd"]
    }
  }
}
```

### 起動オプションと v0.6 での変更点

- `--mcp` はすべてのレイヤ(Control と L0〜L4)を有効にします。
  `--mcp-layers=control,l0,l1` のように、他機種の ARCL と同じカンマ区切りで選べます(`all` も可)。
  旧形式の数字ひとつ(`--mcp-layers=2` = L0〜L2)も使えます。読めない値を渡すと標準エラーに理由を出して終了します。
- MCP クライアントが接続(標準入力)を閉じると、エミュレータも終了します。
- 応答は JSON(テキストブロックと `structuredContent`)で、失敗は `isError` と `error.code` で返します。
  どの応答にも `machine` `frame` `state` `running` が付きます。
- `arcl_key` のキーは名前で指定します(大文字小文字は区別しません。例: `return` `space` `f1` `stop` `copy` `nfer` `xfer` `kana` `grph` `vf1`)。
  一覧は ARCL_MCP.md にあります。これまでのスキャンコード(0〜127 の数字)もそのまま使えます。
- 番地は整数か `"0x…"` などの 16 進文字列です。`"1000"` のような接頭辞のない文字列はエラーになります。
- `arcl_screenshot` は PNG の画像ブロックを返します。
- `arcl_joypad` は `{port, button, action, frames}`、`arcl_mouse` は `{action, dx, dy, button, frames}` です(旧形式も使えます)。
- `arcl_save_state` / `arcl_load_state` は名前付きの枠(`arcl-states/`)か、作業ディレクトリ内の `path` に保存します。フレーム番号も戻ります。

### `arcl_run` が遅いとき

`arcl_rewind` の巻き戻し用の保存は既定で 0(保存しない)なので、既定のままなら `arcl_run` は遅くなりません。
巻き戻しを使うときは、先に `arcl_rewind` を `{"action": "configure", "capacity": 120}` のように呼んで有効にします
(容量は 1〜600 フレーム)。有効にすると 1 フレームごとにステートをディスクへ保存するので、実行がとても遅くなります。
`{"action": "configure", "capacity": 0}` でまた止められます。

ブレークポイントかウォッチポイントがあるあいだは、`arcl_run {until_break: true}`・`arcl_step`・`arcl_resume` の自由実行を
1 命令ずつ実行するので、これも遅くなります。自由実行中に当たるとデバッガと同じく止まり、`arcl_status` と `arcl_pause`
に `break` が入ります。当たった位置の精度(exec は命令の前、ウォッチポイントはアクセスした命令の後で止まること、
DMA などウォッチポイントが見ないアクセス)は ARCL_MCP.md に書いてあります。

## ライセンス

自作部分は [BSD 3-Clause](LICENSE) です。本家と第三者のコードにはそれぞれのライセンスが適用されます。
適用範囲と改変したファイルの一覧は [NOTICE.md](NOTICE.md) を参照してください。
