#!/bin/sh
# IPTV для очков: поднимает локальный сервер и открывает нативный портал.
# Сервер живёт только пока открыт пункт меню: вышли — память вернулась системе.
BASE=/usrdata/iptv
BIN=$BASE/iptv
CONF=/usrdata/opt/var/iptv.conf
export XREAL_IPTV_CONF=$CONF

# у lo на очках нет адреса после загрузки
/usrdata/opt/bin/setlo >/dev/null 2>&1

# DNS: телефон/хост иногда оставляет нерабочий nameserver — ставим 1.1.1.1 первым
if [ -f /etc/resolv.conf ] && ! head -n 3 /etc/resolv.conf | grep -q '^nameserver 1.1.1.1'; then
    { echo 'nameserver 1.1.1.1'; cat /etc/resolv.conf; } > /etc/resolv.conf.new 2>/dev/null &&
        mv /etc/resolv.conf.new /etc/resolv.conf 2>/dev/null
fi

mkdir -p "$BASE/cache"
if ! pidof iptv >/dev/null 2>&1; then
    # iptv.c writes directly to /usrdata/iptv/iptv.log; redirecting stderr there too duplicated every line.
    "$BIN" --config "$CONF" >/dev/null 2>&1 &
fi

# Ждём готовности сервера. Порты он открывает сразу, а плейлист (4084 канала)
# грузит и разбирает в фоне; пока это не готово, библиотека отдаёт пустой
# список, а пока тянется программа (epg.one, 11 МБ) — запрос висит. UI в этот
# момент рисует "Невозможно загрузить библиотеку" и пустые вкладки. Поэтому
# портал запускаем только когда та самая ручка отдаёт непустой totalSize.
ready=0
i=0
while [ $i -lt 150 ]; do
    if wget -q -T 2 -O /tmp/iptv-ready.xml "http://127.0.0.1:8130/library/sections/all/all" 2>/dev/null &&
       grep -q 'totalSize="[1-9]' /tmp/iptv-ready.xml; then
        ready=1
        break
    fi
    sleep 0.4
    i=$((i + 1))
done
rm -f /tmp/iptv-ready.xml
[ "$ready" = "1" ] || echo "$(date '+%H:%M:%S') сервер не отдал каналы за 60 с, открываю портал как есть" >>"$BASE/iptv.log"

/usrdata/opt/packages/plex/xreal_plex --iptv

# портал закрыт — гасим сервер (и кэш сегментов)
kill "$(pidof iptv)" 2>/dev/null
