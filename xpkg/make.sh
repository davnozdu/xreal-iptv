#!/bin/sh
# make.sh VERSION OUT.tar.gz - пакет iptv для xreal-installer (раскладка от /usrdata).
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd); S=$(mktemp -d); P=$S/root
mkdir -p "$P/pkg" "$P/iptv" "$P/opt/bin" "$P/opt/var" "$P/opt/packages/iptv"
echo iptv > "$P/pkg/ID"; echo "$1" > "$P/pkg/VERSION"
echo opt/var/iptv.conf > "$P/pkg/conffiles"
printf '#!/bin/sh\nmkdir -p "$U/iptv/cache" "${XPKG_ROOT:-}/media_data/iptv" 2>/dev/null\nexit 0\n' > "$P/pkg/postinst.sh"
install -m 755 "$HERE/dist/iptv" "$P/iptv/iptv"
install -m 755 "$HERE/device/iptv.sh" "$P/opt/bin/iptv.sh"
install -m 644 "$HERE/device/iptv.conf" "$P/opt/var/iptv.conf"
install -m 644 "$HERE/device/app.conf" "$P/opt/packages/iptv/app.conf"
( cd "$P" && tar czf "$2" --owner=0 --group=0 pkg iptv opt ); rm -rf "$S"
