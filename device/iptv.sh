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
    "$BIN" --config "$CONF" >>"$BASE/iptv.log" 2>&1 &
    sleep 1
fi

/usrdata/opt/packages/plex/xreal_plex --iptv

# портал закрыт — гасим сервер (и кэш сегментов)
kill "$(pidof iptv)" 2>/dev/null
