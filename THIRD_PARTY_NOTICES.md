# Сторонние компоненты Rewind

Собственный код Rewind лицензирован под [GPL‑3.0-only](LICENSE). Сторонние компоненты сохраняют свои лицензии. NSIS кладёт их тексты и уведомления в подпапку `licenses`. Текст лицензии libmpv находится рядом с DLL в `mpv/LICENSE.LGPL`.

| Компонент | Версия и исходники | Лицензия и примечания |
| --- | --- | --- |
| NAudio.Core и NAudio.Wasapi | [3.3.0, коммит 4f8889e](https://github.com/naudio/NAudio/tree/4f8889e2bd34c3978a25652c6c172fa1502ccba3) | MIT |
| WPF UI и WPF UI.Abstractions | [4.3.0, коммит 153baad](https://github.com/lepoco/wpfui/tree/153baadeaf275875a81a4605881ca5c2dbe53972) | MIT. В пакет входят уведомления из обоих NuGet-пакетов. |
| System.Numerics.Tensors | [9.0.0](https://github.com/dotnet/runtime/tree/v9.0.0/src/libraries/System.Numerics.Tensors) | MIT. В пакет входят уведомления NuGet. |
| .NET Runtime и Windows Desktop Runtime | [dotnet/runtime](https://github.com/dotnet/runtime), [dotnet/wpf](https://github.com/dotnet/wpf), [dotnet/winforms](https://github.com/dotnet/winforms). Точные версии сборки в `Rewind.runtimeconfig.json`. | Тексты лицензий и уведомлений берутся из пакетов runtime, использованных при сборке. |
| NSIS | [NSIS](https://nsis.sourceforge.io/Download) | Файл `COPYING` берётся из использованного комплекта компилятора. |
| NVIDIA nvEncodeAPI | [nv-codec-headers n13.0.19.0](https://github.com/FFmpeg/nv-codec-headers/tree/n13.0.19.0) | MIT для заголовка. Сам кодировщик предоставляет драйвер NVIDIA. |

## FFmpeg и FFprobe

Rewind запускает [FFmpeg](https://ffmpeg.org/) и FFprobe версии 9.1 или новее как отдельные процессы. Пакет NSIS не содержит их бинарники. Если подходящей пары нет, окно установки загружает [Gyan.FFmpeg 9.1](https://github.com/GyanD/codexffmpeg/releases/tag/9.1) (или актуальную версию >= 9.1) через WinGet. [Условия FFmpeg](https://www.ffmpeg.org/legal.html)

## libmpv

Пакет использует `libmpv-2.dll` из [LGPL-артефакта mpv для Windows x64](https://github.com/mpv-player/mpv/releases/download/git-release/libmpv-v0.42.0-dev-gaf4a2cd74-50751117642-x86_64-w64-mingw32-lgpl.zip). [Исходники mpv](https://github.com/mpv-player/mpv/tree/af4a2cd74959d5f734f3d772dae7362c661cf740) и [скрипт сборки](https://github.com/mpv-player/mpv/blob/af4a2cd74959d5f734f3d772dae7362c661cf740/ci/build-mingw64-full.sh) соответствуют сборке `50751117642` (21 декабря 2026).

- SHA‑256 ZIP `48310097458c69cb83cd7eff55434db3ab5d72bebc0d5ef83e0458afa2fb87ad`
- SHA‑256 DLL `1e001191606f0926eac409464673c162f376d767a64d190184a7f0957538f633`

В `build-details.md` артефакта указаны [FFmpeg `a6e9c950d7ca`](https://github.com/FFmpeg/FFmpeg/tree/a6e9c950d7ca1bba1d137795ffaf3d63366a5a95), libplacebo `7.396.0` и образ сборки `ghcr.io/ffmpeg-builds/ffmpeg-builds/win64-lgpl@sha256:ec3b4185fc56c59e0469ff7584f583a579a7b6f43bb8bdb8a29c52b3f5e24783`.

Перед публикацией бинарников нужен комплект исходников для точных ревизий встроенных библиотек libmpv (включая статические зависимости контейнера сборки). Одного архива исходников mpv для этой сборки недостаточно.
