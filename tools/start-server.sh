#!/bin/sh
# ручной запуск сервера без UI (для проверки по сети)
/usrdata/opt/bin/setlo >/dev/null 2>&1
mkdir -p /usrdata/iptv/cache
cd /usrdata/iptv || exit 1
if pidof iptv >/dev/null 2>&1; then
    kill "$(pidof iptv)" 2>/dev/null
    sleep 1
fi
setsid /usrdata/iptv/iptv --config /usrdata/opt/var/iptv.conf >>/usrdata/iptv/iptv.log 2>&1 &
sleep 2
echo "pid=$(pidof iptv)"
tail -n 8 /usrdata/iptv/iptv.log
