#!/bin/sh
# Установка IPTV на очки. Запускать на самих очках из распакованного каталога:
#   sh install.sh [путь-к-testlist.m3u8]
set -e
D=$(cd "$(dirname "$0")" && pwd)

mkdir -p /usrdata/iptv/cache /media_data/iptv /usrdata/opt/packages/iptv /usrdata/opt/bin /usrdata/opt/var

cp "$D/iptv" /usrdata/iptv/iptv
chmod 755 /usrdata/iptv/iptv

cp "$D/iptv.sh" /usrdata/opt/bin/iptv.sh
chmod 755 /usrdata/opt/bin/iptv.sh

if [ ! -f /usrdata/opt/var/iptv.conf ]; then
    cp "$D/iptv.conf" /usrdata/opt/var/iptv.conf
fi

cp "$D/app.conf" /usrdata/opt/packages/iptv/app.conf

if [ -f "$D/xreal_plex" ]; then
    if [ -f /usrdata/opt/packages/plex/xreal_plex ] && [ ! -f /usrdata/opt/packages/plex/xreal_plex.bak-iptv ]; then
        cp /usrdata/opt/packages/plex/xreal_plex /usrdata/opt/packages/plex/xreal_plex.bak-iptv
    fi
    cp "$D/xreal_plex" /usrdata/opt/packages/plex/xreal_plex
    chmod 755 /usrdata/opt/packages/plex/xreal_plex
fi

# тестовый плейлист: копируем, если ещё нет (свою замену не трогаем)
if [ -f "$D/testlist.m3u8" ] && [ ! -f /media_data/iptv/testlist.m3u8 ]; then
    cp "$D/testlist.m3u8" /media_data/iptv/testlist.m3u8
fi

[ -x /usrdata/opt/lib/scan_apps.sh ] && /usrdata/opt/lib/scan_apps.sh
sync
echo "IPTV установлен: /usrdata/iptv/iptv, пункт меню IPTV"
