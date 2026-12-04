#!/bin/sh
# IPTV для очков: поднимает локальный сервер и открывает нативный портал.
# Сервер живёт только пока открыт пункт меню: вышли — память вернулась системе.
BASE=/usrdata/iptv
BIN=$BASE/iptv
CONF=/usrdata/opt/var/iptv.conf
export XREAL_IPTV_CONF=$CONF

# у lo на очках нет адреса после загрузки
/usrdata/opt/bin/setlo >/dev/null 2>&1

mkdir -p "$BASE/cache"
if ! pidof iptv >/dev/null 2>&1; then
    "$BIN" --config "$CONF" >>"$BASE/iptv.log" 2>&1 &
    sleep 1
fi

/usrdata/opt/packages/plex/xreal_plex --iptv

# портал закрыт — гасим сервер (и кэш сегментов)
kill "$(pidof iptv)" 2>/dev/null
