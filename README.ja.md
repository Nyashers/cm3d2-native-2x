# cm3d2.dll (x64) for COM3D2

[English](README.md) | [Русский](README.ru.md) | **日本語**

[![Release](https://img.shields.io/github/v/release/Nyashers/cm3d2-native-2x?style=flat-square)](https://github.com/Nyashers/cm3d2-native-2x/releases/latest)
[![Build](https://img.shields.io/github/actions/workflow/status/Nyashers/cm3d2-native-2x/build.yml?branch=main&style=flat-square)](https://github.com/Nyashers/cm3d2-native-2x/actions/workflows/build.yml)
[![Platform](https://img.shields.io/badge/Windows-x64-blue?style=flat-square)](#動作環境と互換性)

[krypto5863](https://github.com/krypto5863) 氏の再構築ソースをベースに、COM3D2 2.x 実機向けに修正・高速化した `COM3D2x64_Data\Plugins\cm3d2.dll` (x64) 差し替え版です (2.36.2 で動作確認済み)。

このリポジトリには C++17 ソースコード一式、コントラクトテスト、GitHub Actions ビルド設定が含まれています。ビルド済みバイナリは [Releases](https://github.com/Nyashers/cm3d2-native-2x/releases) からダウンロードできます。

## オリジナル版および krypto5863 版からの変更点

元の krypto5863 版は 2.5 向けで合成テストのみの確認でした。本ビルドは COM3D2 2.x 環境向けに 2.x 用の不足エクスポートを補い、読み込み処理の高速化とスレッド周りの不具合修正を行っています。

- 2.x の `Assembly-CSharp-firstpass` が呼ぶ `DLL_FileSystemDelegate_*` の 5 関数 (`CreateFile`, `DeleteFile`, `SetCallBackForIsExistent`, `SetCallBackForMallocFile`, `SetCallBackForCreateFile`) を追加し、計 220 エクスポート (2.x 公式 209 関数 + ベース由来の 11 関数) に対応。
- オーディナル `1..209` をオリジナルの `cm3d2.dll` と完全一致 (不一致 0 件) に戻し、追加 11 関数を `210..220` に配置。
- `.arc` 読み込みを読み取り専用の `MapViewOfFile` に変更し、名前テーブルの遅延キャッシュとファイル名検索用の O(1) インデックス (`bare_index_`) を追加。
- `Mod\` フォルダ用のディスクキャッシュ (`BepInEx\cache\cm3d2_folder_<hash>.cache`, v2) を追加。各フォルダの `mtime` を確認するため更新に自動追従します。99,223 ファイル / 14,005 フォルダの環境でキャッシュ利用時の `UpdateFileSystemPath() & Old` は約 1.02 秒でした。
- `.nei` 読み込み用に AES-128-CBC CNG のキープールと復号済みテーブルのメモリキャッシュ (最大 2,048 件 / 64 MB) を追加。
- `AddAutoPathForAllFolder(async)` の `detach` スレッドをやめ、終了待ち (`join`) とアーカイブ単位のロックを入れて `rebuildBareIndexLocked` との競合を解消。
- 静的変数や `thread_local` のデストラクタから `BCryptCloseAlgorithmProvider` / `BCryptDestroyKey` を呼ばないようにし、終了時の Windows Loader Lock によるハングを防止。
- `MenuDatabase` のワーカースレッドで破損 `.menu` を踏んだ際に出るモーダル `MessageBox` を `OutputDebugStringW` に変更 (起動フリーズ防止)。
- 変換できない `warp` パッチで毎回 `*_tmp` を作り直す挙動をやめ、メモリ上で `warc` ヘッダを確認してから書き出すように修正。
- NTFS ジャンクション / シンボリックリンク向けに再帰深度上限 (64) と正規化パスでの循環チェックを追加。キャッシュ検証時もジャンクション自体ではなくリンク先の `mtime` を見るように修正。
- `MapSnapshot` の保持世代数を最大 8 に制限し、`g_shared_archives` に残る期限切れの `weak_ptr` を掃除するように修正。
- 余計なデバッグ情報やローカルパスを抜いた `Release` x64 ビルド (`1.38 MB`)。CRT 静的リンクのため依存 DLL は Windows 標準の 5 個 (`KERNEL32`, `bcrypt`, `SETUPAPI`, `HID`, `DINPUT8`) のみです。

| 項目 | オリジナル | krypto5863 (`4.09 MB`) | 本ビルド (`1.38 MB`) |
|---|---|---|---|
| エクスポート数 | 209 (2.x) | 215 (2.x 用 5 件不足) | 220 (2.x 全 209 件 + ベース 11 件) |
| オーディナル `1..209` | 基準 | 209 件ずれ | 209/209 完全一致 |
| `.arc` mmap + O(1) 検索 | なし | なし | あり |
| `Mod\` ディスクキャッシュ | なし | なし | あり (v2, リンク先 mtime 対応) |
| `.nei` AES プール + キャッシュ | なし | なし | あり (2,048 件 / 64 MB) |
| 非同期 AutoPath スレッド | 標準 | detach | join + ロック |
| 破損 `.menu` の挙動 | ダイアログ停止 | モーダル `MessageBox` | `OutputDebugStringW` |
| 実機検証 | あり | 合成テストのみ | CTest 39/39 + COM3D2 2.36.2 実機 |

## 導入方法

1. 元の DLL をバックアップしておきます:
   ```text
   COM3D2x64_Data\Plugins\cm3d2.dll -> COM3D2x64_Data\Plugins\###cm3d2.dll
   ```
2. [Releases](https://github.com/Nyashers/cm3d2-native-2x/releases/latest) から `cm3d2-native-v1.0.0-x64.zip` をダウンロードします。
3. ゲームのルートフォルダ (`COM3D2x64.exe` と同じ場所) に展開し、`COM3D2x64_Data\Plugins\cm3d2.dll` に配置します。
4. そのまま起動します。BepInEx が入っていれば初回起動時に `BepInEx\cache\cm3d2_folder_<hash>.cache` が作られ、次回から自動でキャッシュが使われます。

元に戻すときは `cm3d2.dll` を消して `###cm3d2.dll` の名前を戻してください (必要なら `BepInEx\cache\cm3d2_folder_*.cache` も削除)。

## ソースからのビルド

Windows x64、Visual Studio 2022 (MSVC C++17)、CMake 3.21+ が必要です。

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

出力先は `build\Release\cm3d2_reconstructed.dll` です (`COM3D2x64_Data\Plugins\cm3d2.dll` にリネームして配置します)。`.\build.ps1 -Config Release` でもビルドできます。

## 動作環境と互換性

- Windows 10 / 11 (x64)、VC++ ランタイムの追加インストール不要。
- COM3D2 2.x 専用として作成・検証済み (2.36.2・Mod 約 9.9 万ファイル環境で確認)。COM3D2 2.5 では未検証・サポート対象外です。
- 併用確認済み: BepInEx 5, SybarisLoader, ShortStartLoader, ShortMenuLoader, ShortMenuVanillaDatabase, ModRefresh, MaidLoader, ExternalSaveData, StudioEx, AddBoneSlider, AddModsSlider, i18nEx, XUnity.AutoTranslator。
- 内蔵プロファイラはデフォルト無効です (負荷なし)。計測したいときだけ `cm3d2.dll` の横に空の `cm3d2_profile.enable` を置くと `cm3d2_profile.txt` が出力されます。

## チェックサム

| ファイル | サイズ | SHA-256 |
|---|---:|---|
| `cm3d2-native-v1.0.0-x64.zip` | 673,117 B | `7F1E76643C01EED4E51F381E11139B5DB7798621326D4EEED6D06181ECCDC87A` |
| `COM3D2x64_Data/Plugins/cm3d2.dll` | 1,446,400 B | `F980408026F74F0D8BBFA17CE717E1E22D38E849CC1A735C841CACFACEAF4291` |

VirusTotal (`cm3d2.dll`): https://www.virustotal.com/gui/file/f980408026f74f0d8bbfa17ce717e1e22d38e849cc1a735c841cacfaceaf4291/detection

```powershell
Get-FileHash .\COM3D2x64_Data\Plugins\cm3d2.dll -Algorithm SHA256
```

## サポート

役に立った、今後の開発を応援したいという場合は Ko-fi から支援していただけると励みになります: https://ko-fi.com/nyashers

## クレジット・ライセンス

[krypto5863](https://github.com/krypto5863) 氏のパブリックドメイン再構築ソース (The Unlicense) をベースにし、吉里吉里 Z (`tjs2`, `KAGParser`, BSD-3-Clause) と `stb_vorbis` / `stb_image` (MIT / Public Domain) を含んでいます。ライセンス全文は [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) およびリリース zip に同梱しています。本リポジトリおよび改変部分は [GNU GPL v3.0](LICENSE) で公開しています。変更履歴は [CHANGELOG.md](CHANGELOG.md) を参照してください。
