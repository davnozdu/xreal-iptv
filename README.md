# xreal-iptv

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

IPTV-клиент для очков **XREAL One Pro**: плейлист, ТВ-программа, избранное,
недавние и поиск — отдельным пунктом **IPTV** в меню лаунчера, рядом с Plex,
YouTube и Torrents.

Один статический бинарник **284 КБ** (aarch64-musl). Видео играет штатный
плеер очков (`xreal_miniplay`) с аппаратным H.264; сервер только разбирает
плейлист/EPG и проксирует HLS.

## Зачем прокси

Провайдер отдаёт HLS с подписанными ссылками на сегменты, а `libavformat`
прошивки **не умеет TLS**. Поэтому плеер получает локальный адрес

    http://127.0.0.1:8131/live/<канал>.m3u8

а сервер сам ходит по http/https (BearSSL, корни вшиты), переписывает
плейлист на локальные сегменты и отдаёт их с `Range`/206. Заодно:

- **кэш сегментов в ОЗУ** (по умолчанию 64 МБ, `SEG_CACHE_MB`) — повторный
  вход в канал и перемотка идут из памяти;
- **подкачка** последних сегментов живого плейлиста, чтобы старт не ждал;
- ключи AES-128 (`EXT-X-KEY`) тоже идут через прокси, плееру TLS не нужен.

## Что умеет

- **M3U**: папка на очках (по умолчанию `/media_data/iptv`), конкретный
  файл или ссылка http/https; `#EXTGRP`, `group-title`, `tvg-id`, `tvg-logo`.
- **Импорт плейлиста папкой**: кладёте в `/media_data/iptv` любой
  `.m3u`/`.m3u8` (по USB, WebDAV или через файловый менеджер портала) —
  сервер берёт самый свежий по времени файл и перечитывает его без
  перезапуска (проверка раз в минуту, плюс `REFRESH_H`). Старый кэш остаётся,
  пока новый файл не разберётся успешно.
- **Категории**: «Все каналы» — папки по группам плейлиста.
- **ТВ-программа**: XMLTV `epg.one` (по умолчанию) или любой свой URL,
  в том числе `.gz` (распаковка на лету). Сопоставление каналов тремя
  ступенями, как в Smotrim: точное имя → имя со страной → свободное;
  сдвиг `+N` сохраняется отдельно, чтобы не подмешать чужую сетку.
  В списке — «сейчас» и «далее», в карточке — описание, кнопка
  **ПРОГРАММА** открывает передачи канала.
- **Избранное** и **недавние** — хранятся на очках
  (`/usrdata/iptv/cache/favorites.txt`, `recent.txt`).
- **Поиск** — штатная вкладка Search с аэромышкой портала.
- **Кэши**: `playlist.tsv` и `epg.tsv` на флеше, обновление в фоне
  (`REFRESH_H`, `EPG_REFRESH_H`).

## Память (150 МБ свободных на очках)

| что | сколько |
|---|---|
| плейлист 4084 канала | ~3,5 МБ |
| программа (6 передач/канал) | ~2,7 МБ |
| хеш имён EPG | ~1,7 МБ |
| кэш сегментов | до 64 МБ (`SEG_CACHE_MB`) |

Сервер в покое — ~12 МБ RSS. Кэш сегментов живёт только пока открыт пункт
IPTV: вышли — процесс завершается, память возвращается системе.

## Ограничения железа

- Аппаратный декодер — **H.264 до 1080p**. Каналы UHD/4K в тестовом
  плейлисте — это H.264 3840×2160, они могут не пойти; HD-каналы
  (1920×1080) играют штатно.
- HEVC/AV1 аппаратно не поддерживаются (прошивка).
- Звук в части потоков — MP2; плеер отдаёт его в аудиосервис как PCM.

## Установка

Готовый пакет собирается в CI (`dist/`), на очках:

    tar xzf iptv-pkg.tgz -C /tmp/iptv-pkg
    sh /tmp/iptv-pkg/install.sh

`install.sh` кладёт бинарник в `/usrdata/iptv/iptv`, обвязку
`/usrdata/opt/bin/iptv.sh`, пункт меню `/usrdata/opt/packages/iptv/app.conf`,
обновляет `/usrdata/opt/packages/plex/xreal_plex` (с бэкапом
`xreal_plex.bak-iptv`) и запускает `scan_apps.sh`.

Плейлист по умолчанию — папка `/media_data/iptv`: положите туда свой
`.m3u8` (файловый менеджер портала, WebDAV или USB), и он подхватится сам.
Ссылку http/https можно указать в `/usrdata/opt/var/iptv.conf`.

## Конфиг `/usrdata/opt/var/iptv.conf`

    M3U=/media_data/iptv                 # папка, файл или https://...
    M3U_DIR=/media_data/iptv             # откуда брать плейлисты, если M3U не папка
    EPG=http://epg.one/epg.xml           # или .gz
    PORT=8130                            # XML для портала
    STREAM_PORT=8131                     # HLS для плеера
    REFRESH_H=6
    EPG_REFRESH_H=12
    SEG_CACHE_MB=64
    DIR=/usrdata/iptv
    CACHE=/usrdata/iptv/cache

## Сборка

    python3 build.py          # aarch64-linux-musl, статический (zig cc)
    python3 build.py --host   # под Mac/Linux для тестов

`xreal_plex` с режимом `--iptv` собирается из соседнего проекта xreal-plex.

## Проверка без очков

    ./dist/iptv-host --m3u playlist.m3u8 --dir /tmp/iptv --epg-now
    curl localhost:8130/status
    ffmpeg -i http://127.0.0.1:8131/live/<id>.m3u8 -t 8 -f null -

`/status` показывает число каналов, каналов с программой, избранное и время
загрузки кэшей.

## Поддержать проект

Проект делается в свободное время и бесплатно. Если он сэкономил вам время — можно отблагодарить:

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Спонсорство по желанию: код и релизы остаются открытыми для всех.
