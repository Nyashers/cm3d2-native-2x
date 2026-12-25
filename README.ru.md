# cm3d2.dll (x64) для COM3D2

[English](README.md) | **Русский** | [日本語](README.ja.md)

[![Release](https://img.shields.io/github/v/release/Nyashers/cm3d2-native-2x?style=flat-square)](https://github.com/Nyashers/cm3d2-native-2x/releases/latest)
[![Build](https://img.shields.io/github/actions/workflow/status/Nyashers/cm3d2-native-2x/build.yml?branch=main&style=flat-square)](https://github.com/Nyashers/cm3d2-native-2x/actions/workflows/build.yml)
[![Platform](https://img.shields.io/badge/Windows-x64-blue?style=flat-square)](#совместимость)

Замена оригинальной `COM3D2x64_Data\Plugins\cm3d2.dll` (x64) на базе открытой реконструкции [krypto5863](https://github.com/krypto5863), доработанная под COM3D2 2.x (проверено на 2.36.2).

В репозитории лежат полные исходники на C++17, контракт-тесты и CI-сборка через GitHub Actions. Готовые бинарники выкладываются во вкладке [Releases](https://github.com/Nyashers/cm3d2-native-2x/releases).

## Что изменено по сравнению с оригиналом и сборкой krypto5863

Исходная сборка от krypto5863 делалась под 2.5 и проверялась только на синтетических тестах. Эта сборка переделана под реальную COM3D2 2.x: дописаны недостающие экспорты 2.x, ускорено чтение архивов и `Mod\`, пофикшены проблемы с потоками и выходом из игры:

- Дописаны 5 отсутствующих экспортов `DLL_FileSystemDelegate_*` для 2.x (`CreateFile`, `DeleteFile`, `SetCallBackForIsExistent`, `SetCallBackForMallocFile`, `SetCallBackForCreateFile`), всего 220 экспортов (все 209 оригинальных 2.x + 11 из базы krypto5863).
- Ординалы `1..209` выровнены один в один с оригинальной `cm3d2.dll` (0 расхождений), 11 новых экспортов вынесены на `210..220`.
- Чтение `.arc` переведено на `MapViewOfFile` (read-only mmap), добавлены ленивый кэш имён и плоский O(1)-индекс `bare_index_` для поиска файлов по имени.
- Добавлен дисковый кэш для `Mod\` (`BepInEx\cache\cm3d2_folder_<hash>.cache`, v2) с проверкой `mtime` каждой папки. На тестовой сборке с 99 223 файлами в 14 005 папках `UpdateFileSystemPath() & Old` проходит за ~1.02 с на тёплом кэше.
- Для `.nei` сделаны пул ключей AES-128-CBC CNG и ограниченный кэш расшифрованных таблиц в памяти (до 2 048 таблиц / 64 МБ).
- Из `AddAutoPathForAllFolder(async)` убраны `detach`-потоки: теперь рабочие потоки отслеживаются и гарантированно дожидаются `join` перед изменениями и в деструкторах, доступ к таблицам архивов защищён мьютексами.
- Убраны вызовы `BCryptCloseAlgorithmProvider` и `BCryptDestroyKey` из статических и `thread_local` деструкторов, чтобы на выгрузке DLL не ловить дедлок на Windows Loader Lock.
- Модальные `MessageBox` из фонового потока `MenuDatabase` на битых `.menu` заменены на вывод в `OutputDebugStringW` (игра больше не висит на загрузке).
- Перед созданием временных `*_tmp` для `warp`-архивов заголовок `warc` проверяется в памяти, так что неконвертируемые патчи не дёргают диск при каждом старте.
- Для NTFS junction/symlink добавлены лимит глубины (64) и проверка циклов по каноническому пути, а валидация кэша смотрит реальный `mtime` целевой папки, а не самого junction.
- Ограничена история `MapSnapshot` (не больше 8 поколений) и добавлена чистка протухших `weak_ptr` в `g_shared_archives`.
- Исправлены возвратные метки KAG `@R_call` / `@R_return` и порядок вызова `on_rreturn` под оригинал `cm3d2.dll` (устранено зацикливание ивентов с шаблоном характера вроде `VIP_main_0001.ks`).
- Собрано в чистый `Release` x64 (`1.38 МБ`), CRT прилинкован статически (в импортах только 5 системных DLL Windows: `KERNEL32`, `bcrypt`, `SETUPAPI`, `HID`, `DINPUT8`), без `.pdb` и локальных путей сборки внутри файла.

| Параметр | Оригинал | krypto5863 (`4.09 МБ`) | Эта сборка (`1.38 МБ`) |
|---|---|---|---|
| Экспорты | 209 (2.x) | 215 (нет 5 шт. из 2.x) | 220 (все 209 из 2.x + 11 из базы) |
| Ординалы `1..209` | база | 209 сдвинуто | 209/209 точное совпадение |
| `.arc` mmap + O(1) индекс | нет | нет | да |
| Дисковый кэш `Mod\` | нет | нет | да (v2, целевой mtime junction) |
| `.nei` AES-пул + RAM-кэш | нет | нет | да (2 048 таблиц / 64 МБ) |
| Потоки async autopath | ваниль | detached | join + мьютексы |
| Битые `.menu` | висит на окне | модальный `MessageBox` | `OutputDebugStringW` |
| Проверка в игре | да | только синтетика | 39/39 CTest + живая COM3D2 2.36.2 |

## Установка

1. Сохраните копию оригинального файла:
   ```text
   COM3D2x64_Data\Plugins\cm3d2.dll -> COM3D2x64_Data\Plugins\###cm3d2.dll
   ```
2. Скачайте `cm3d2-native-v1.0.1-x64.zip` из [Releases](https://github.com/Nyashers/cm3d2-native-2x/releases/latest).
3. Распакуйте в корень игры (рядом с `COM3D2x64.exe`), чтобы новый файл попал в `COM3D2x64_Data\Plugins\cm3d2.dll`.
4. Запускайте игру как обычно. При первом старте с BepInEx создастся `BepInEx\cache\cm3d2_folder_<hash>.cache`, дальше он будет подхватываться сам и пересобираться при любых изменениях в папках.

Для отката удалите `cm3d2.dll`, переименуйте `###cm3d2.dll` обратно в `cm3d2.dll` и при желании удалите `BepInEx\cache\cm3d2_folder_*.cache`.

## Сборка из исходников

Нужны Windows x64, Visual Studio 2022 (MSVC C++17) и CMake 3.21+.

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Собранная библиотека появится в `build\Release\cm3d2_reconstructed.dll` (переименуйте её в `cm3d2.dll` перед копированием в `COM3D2x64_Data\Plugins\`). Также можно собирать через `.\build.ps1 -Config Release`.

## Совместимость

- Windows 10 / 11 (x64), отдельный VC++ Redistributable не нужен.
- Делалось и проверялось только под COM3D2 2.x (живые тесты на 2.36.2 с ~99k файлов в `Mod\`). На COM3D2 2.5 не тестировалось и поддержка 2.5 не заявляется.
- Проверено вместе с BepInEx 5, SybarisLoader, ShortStartLoader, ShortMenuLoader, ShortMenuVanillaDatabase, ModRefresh, MaidLoader, ExternalSaveData, StudioEx, AddBoneSlider, AddModsSlider, i18nEx и XUnity.AutoTranslator.
- Встроенный профилировщик по умолчанию выключен (накладных расходов нет). Если нужно снять замеры, создайте пустой файл `cm3d2_profile.enable` рядом с `cm3d2.dll`, отчёт запишется в `cm3d2_profile.txt`.

## Контрольные суммы

| Файл | Размер | SHA-256 |
|---|---:|---|
| `cm3d2-native-v1.0.1-x64.zip` | 673 032 Б | `0FCAE61DFC981502BDA234EECD421907E495EB3821440436026655FA95227BFB` |
| `COM3D2x64_Data/Plugins/cm3d2.dll` | 1 446 400 Б | `FF68A5D21989A9C9D1B147EE123D03569E77FBA19EC72C8F2D11F3BD989411E2` |

```powershell
Get-FileHash .\COM3D2x64_Data\Plugins\cm3d2.dll -Algorithm SHA256
```

## Поддержка

Если сборка пригодилась и хочется поддержать дальнейшую работу, можно закинуть на кофе через Ko-fi: https://ko-fi.com/nyashers

## Лицензии и авторы

Основано на публичной реконструкции [krypto5863](https://github.com/krypto5863) (The Unlicense). Внутри слинкованы Kirikiri Z (`tjs2`, `KAGParser`, BSD-3-Clause) и `stb_vorbis` / `stb_image` (MIT / Public Domain). Полные тексты уведомлений лежат в [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) и внутри архива релиза. Этот репозиторий и все доработки распространяются под [GNU GPL v3.0](LICENSE). История изменений: [CHANGELOG.md](CHANGELOG.md).
