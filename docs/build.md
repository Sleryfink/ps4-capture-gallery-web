# Сборка из исходников

[← Назад к README](../README.md)

Актуальный пейлоад `ps4-gallery.elf` публикуется ассетами GitHub Release вместе с `SHA256SUMS.txt` — в git бинарь не трекается, в репозитории только исходники. Инструкция ниже нужна для пересборки из исходников и публикации нового релиза.

## macOS

```bash
brew install llvm@21 lld xxd ffmpeg
make sdk
make page
make ps4
```

## Linux

```bash
sudo apt install build-essential clang lld xxd ffmpeg curl unzip python3
make sdk
make page
make ps4
```

Если `llvm-config` не находится автоматически, укажите его явно:

```bash
LLVM_CONFIG=/usr/bin/llvm-config-18 make ps4
```

SDK версии `ps4-payload-dev` v0.9 скачивается командой `make sdk` в локальную папку `.sdk/`; она не входит в git.

## Цели Makefile

| Команда | Результат |
|---|---|
| `make sdk` | Скачать SDK в `.sdk/` |
| `make page` | Сгенерировать `src/gallery_page.h` из `webroot/index.html` |
| `make ps4` | Основной пейлоад `payload/ps4-gallery.elf` на порту `8880` |
| `make ps4-test PORT_TEST=7780` | Тестовый пейлоад на отдельном порту |
| `make release` | Собрать пейлоад и `SHA256SUMS.txt` для GitHub Release |
| `make host` | Десктопная тестовая сборка на порту `18880` |
| `make clean` | Убрать тестовые артефакты |

Перед проверкой новой сборки на основной консоли рекомендуется сначала запустить тестовый вариант на отдельном порту:

```bash
rm -f payload/ps4-gallery-test.elf
make ps4-test PORT_TEST=7780
```

Затем отправить его через BinLoader и проверить, что консоль не падает и не перезагружается, а список отдаётся корректно. Только после этого собирайте и устанавливайте основную версию.

> Пересборка другой версией LLVM может дать байты, отличающиеся от релизной сборки. Для релиза всегда прикладывайте `SHA256SUMS.txt`, сгенерированный `make release` из того же бинаря, — установщик сверяет хэш скачанного файла с ним.

## Публикация релиза

```bash
make release                                  # payload/ps4-gallery.elf + SHA256SUMS.txt
make ps4-test PORT_TEST=7780                  # перед публикацией проверить на тестовом порту
gh release create vX.Y.Z payload/ps4-gallery.elf SHA256SUMS.txt --title "vX.Y.Z" --notes "..."
```

После публикации установщик скачивает свежий бинарь именно из последнего релиза (`releases/latest/download`) и сверяет его SHA-256 с `SHA256SUMS.txt`.

## Хост-тест без консоли

Makefile умеет собирать тот же сервер для macOS/Linux:

```bash
make host
/tmp/gallery_host
```

После запуска откройте `http://127.0.0.1:18880/`. Для фикстур нужен `ffmpeg`; демо-данные можно подготовить скриптом `tools/demo_fixtures.py`, который только читает записи с консоли по FTP и складывает выборку в локальную папку `fixtures/`.

[← Назад к README](../README.md)
