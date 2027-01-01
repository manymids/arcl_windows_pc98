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

### `arcl_run` が遅いとき

既定では 1 フレームごとに巻き戻し用のステートをディスクへ保存するため、実行が非常に遅くなります。
巻き戻しが不要なら、最初に `arcl_rewind` を `{"action": "configure", "capacity": 0}` で呼んでください。

## ライセンス

自作部分は [BSD 3-Clause](LICENSE) です。本家と第三者のコードにはそれぞれのライセンスが適用されます。
適用範囲と改変したファイルの一覧は [NOTICE.md](NOTICE.md) を参照してください。
