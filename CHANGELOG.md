# Changelog

[English](#english) | [Русский](#русский) | [日本語](#日本語)

---

## English

### v1.0.1 (2026-12-25)

#### Fixes
- Fixed infinite event loops on personality-templated `@R_call` / `@R_return` scenarios (e.g. `VIP_main_0001.ks` calling `@R_call file="?_VIP_08000"` and failing to find `*RET_C1_VIP_08000`): `tagRCall` now pushes the unreplaced base name onto the record stack so `@R_return` jumps to `*RET_?_VIP_08000` and save serialization matches original `cm3d2.dll` byte-for-byte.
- Fixed `on_rreturn` callback timing and arguments: fires `("", "")` before popping the `R_call` stack (including when empty), matching original `cm3d2.dll` and `ScriptManager.OnRReturnEvent`.
- Added regression tests for both in `tests/kag_script_contract.cpp`.

### v1.0.0 (2026-12-18)

First public release based on [krypto5863](https://github.com/krypto5863)'s x64 `cm3d2.dll` source reconstruction.

#### ABI & Compatibility
- Implemented the 5 legacy 2.x `DLL_FileSystemDelegate_*` exports (`CreateFile`, `DeleteFile`, `SetCallBackForIsExistent`, `SetCallBackForMallocFile`, `SetCallBackForCreateFile`) needed by 2.x `Assembly-CSharp-firstpass` (220 total exports vs 215 upstream; targeted and tested on COM3D2 2.x only).
- Matched PE ordinals `1..209` exactly against the original `cm3d2.dll`; moved the 11 extra exports to `210..220`.
- Built as a stripped x64 `Release` DLL with static CRT (no VC++ Redistributable required, no `.pdb` or local build paths embedded).

#### Performance
- Added read-only `MapViewOfFile` views for `.arc` archives, single-open `warc`/`warp` detection with `ArchiveDirectoryIndex`, a weak-pointer shared archive cache, lazy tag-3 name decoding, and a `shared_mutex`-backed O(1) bare-filename index (`bare_index_`).
- Added a persistent disk cache (`BepInEx\cache\cm3d2_folder_<hash>.cache`, v2) for `FileSystemWindows::AddFolder` validated by per-directory `mtime`.
- Added an AES-128-CBC CNG key pool (`AesCbcKeyPool`) and a bounded RAM cache (2,048 tables / 64 MB) for decoded `.nei` files.

#### Stability & Fixes
- Replaced detached worker threads in `ArchiveFolderSet` and `WindowsFolderSet` `AddAutoPathForAllFolder(async)` with joinable threads and per-archive locking.
- Removed `BCryptCloseAlgorithmProvider` and `BCryptDestroyKey` calls from static and `thread_local` destructors so process/thread detach cannot deadlock on Windows Loader Lock.
- Replaced blocking `MessageBox` dialogs on broken `.menu` files inside `MenuDatabase` with `OutputDebugStringW`.
- Checked decrypted `warc` magic in memory before creating `*_tmp` files on non-convertible `warp` archives.
- Added depth limit (64) and canonical-path cycle checks (`GetFinalPathNameByHandleW`) for NTFS junctions/symlinks, plus real target-directory `mtime` validation for the folder cache.
- Capped retained `MapSnapshot` entries to 8 and pruned expired `weak_ptr` records in `g_shared_archives`.
- Kept the built-in profiler off by default (zero overhead without `cm3d2_profile.enable`), switched stats keys to `std::string`, and moved file flushing outside the main stats mutex.

---

## Русский

### v1.0.1 (2026-12-25)

#### Исправления
- Исправлено зацикливание ивентов с шаблоном характера в `@R_call` / `@R_return` (например `VIP_main_0001.ks` с `@R_call file="?_VIP_08000"` и ошибкой отсутствующей метки `*RET_C1_VIP_08000`): в стек `R_call` теперь записывается исходное имя до подстановки (`?_VIP_08000`), возврат идёт на `*RET_?_VIP_08000`, а сериализация в сейв совпадает с оригинальной `cm3d2.dll` байт-в-байт.
- Исправлен порядок вызова и аргументы `on_rreturn`: коллбек вызывается с `("", "")` до снятия записи со стека (включая пустой стек), как в оригинальной `cm3d2.dll` и как ожидает `ScriptManager.OnRReturnEvent`.
- Добавлены регрессионные тесты в `tests/kag_script_contract.cpp`.

### v1.0.0 (2026-12-18)

Первый публичный релиз на базе x64-реконструкции `cm3d2.dll` от [krypto5863](https://github.com/krypto5863).

#### ABI и совместимость
- Добавлены 5 недостающих экспортов `DLL_FileSystemDelegate_*` из 2.x (`CreateFile`, `DeleteFile`, `SetCallBackForIsExistent`, `SetCallBackForMallocFile`, `SetCallBackForCreateFile`), нужных для `Assembly-CSharp-firstpass` в 2.x (итого 220 экспортов против 215 в базе; сборка делалась и проверялась только под COM3D2 2.x).
- Ординалы `1..209` выровнены 1 в 1 с оригинальной `cm3d2.dll`, 11 дополнительных экспортов вынесены на `210..220`.
- Собран чистый x64 `Release` со статическим CRT (VC++ Redistributable не нужен, `.pdb` и локальные пути сборки вырезаны).

#### Производительность
- Добавлено чтение `.arc` через `MapViewOfFile` (read-only mmap), однопроходное определение `warc`/`warp` с кэшем директорий `ArchiveDirectoryIndex`, разделяемый `weak_ptr`-кэш архивов, ленивое чтение имён (tag 3) и O(1)-индекс имён `bare_index_` под `shared_mutex`.
- Добавлен дисковый кэш для `FileSystemWindows::AddFolder` (`BepInEx\cache\cm3d2_folder_<hash>.cache`, v2) с проверкой `mtime` каждой папки.
- Добавлены пул ключей AES-128-CBC CNG (`AesCbcKeyPool`) и ограниченный RAM-кэш расшифрованных `.nei` (до 2 048 таблиц / 64 МБ).

#### Стабильность и исправления
- В `ArchiveFolderSet` и `WindowsFolderSet` (`AddAutoPathForAllFolder(async)`) убраны `detach`-потоки: рабочие потоки отслеживаются и гарантированно завершаются через `join`, доступ к таблицам архивов защищён мьютексами.
- Убраны вызовы `BCryptCloseAlgorithmProvider` и `BCryptDestroyKey` из статических и `thread_local` деструкторов (исключён риск дедлока на Loader Lock при выходе).
- В `MenuDatabase` модальные `MessageBox` на битых `.menu` заменены на `OutputDebugStringW`.
- Для `warp`-архивов проверка заголовка `warc` выполняется в памяти до создания `*_tmp` на диске.
- Для NTFS junction/symlink добавлены лимит глубины (64) и проверка циклов через `GetFinalPathNameByHandleW`; валидация кэша проверяет реальный `mtime` целевой папки.
- История `MapSnapshot` ограничена 8 поколениями, в `g_shared_archives` добавлена очистка протухших `weak_ptr`.
- Профилировщик по умолчанию выключен (активируется только файлом `cm3d2_profile.enable`), ключи переведены на `std::string`, запись на диск вынесена из-под основного мьютекса.

---

## 日本語

### v1.0.1 (2026-12-25)

#### 修正
- 性格プレフィックス置換を含む `@R_call` / `@R_return` シナリオでイベントがループする不具合を修正 (`VIP_main_0001.ks` の `@R_call file="?_VIP_08000"` で `*RET_C1_VIP_08000` が見つからず先頭から繰り返される問題)。`tagRCall` が置換前のベース名をスタックに保存するようにし、`*RET_?_VIP_08000` への復帰とセーブシリアライズをオリジナル `cm3d2.dll` と完全一致させました。
- `on_rreturn` コールバックの呼び出し順と引数を修正し、スタック pop 前（空スタック時も含む）に `("", "")` で発火するようオリジナル `cm3d2.dll` および `ScriptManager.OnRReturnEvent` に合わせました。
- `tests/kag_script_contract.cpp` に回帰テストを追加。

### v1.0.0 (2026-12-18)

[krypto5863](https://github.com/krypto5863) 氏の x64 `cm3d2.dll` 再構築ソースをベースにした初回リリースです。

#### ABI・互換性
- 2.x の `Assembly-CSharp-firstpass` が使用する `DLL_FileSystemDelegate_*` の 5 関数 (`CreateFile`, `DeleteFile`, `SetCallBackForIsExistent`, `SetCallBackForMallocFile`, `SetCallBackForCreateFile`) を実装 (計 220 エクスポート、ベース版は 215。本ビルドは COM3D2 2.x のみを対象・検証済み)。
- PE オーディナル `1..209` をオリジナルの `cm3d2.dll` と完全一致させ、追加 11 関数を `210..220` に配置。
- 静的 CRT の x64 `Release` ビルド (VC++ ランタイム不要、デバッグ情報およびローカルパス除去済み)。

#### パフォーマンス
- `.arc` 読み込みに読み取り専用 `MapViewOfFile`、`ArchiveDirectoryIndex` 付きの単一オープン `warc`/`warp` 判定、`weak_ptr` 共有アーカイブキャッシュ、tag 3 名前の遅延読み込み、`shared_mutex` 保護の O(1) インデックス (`bare_index_`) を追加。
- `FileSystemWindows::AddFolder` 向けにフォルダごとの `mtime` を検証するディスクキャッシュ (`BepInEx\cache\cm3d2_folder_<hash>.cache`, v2) を追加。
- `.nei` 復号用に AES-128-CBC CNG キープール (`AesCbcKeyPool`) とメモリキャッシュ (最大 2,048 件 / 64 MB) を追加。

#### 安定性・修正
- `ArchiveFolderSet` / `WindowsFolderSet` の `AddAutoPathForAllFolder(async)` で `detach` スレッドを廃止し、`join` 管理とアーカイブ単位のロックを追加。
- 静的 / `thread_local` デストラクタからの `BCryptCloseAlgorithmProvider` / `BCryptDestroyKey` 呼び出しを削除し、DLL 解放時の Loader Lock デッドロックを回避。
- `MenuDatabase` ワーカースレッドでの破損 `.menu` 向けモーダル `MessageBox` を `OutputDebugStringW` に変更。
- 変換できない `warp` アーカイブで `*_tmp` を書く前にメモリ上で `warc` マジックを確認するよう修正。
- NTFS ジャンクション / シンボリックリンク向けに深度上限 (64) と `GetFinalPathNameByHandleW` による循環検出を追加し、キャッシュ検証時はリンク先の `mtime` を見るよう修正。
- `MapSnapshot` 保持数を最大 8 に制限し、`g_shared_archives` の期限切れ `weak_ptr` を掃除するよう修正。
- 内蔵プロファイラはデフォルト無効 (`cm3d2_profile.enable` がある場合のみ有効)、統計キーを `std::string` 化しファイル書き出しをロック外へ移動。
