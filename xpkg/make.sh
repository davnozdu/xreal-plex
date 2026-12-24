#!/bin/sh
# make.sh VERSION OUT.tar.gz - пакет plex для xreal-installer (раскладка от /usrdata):
# клиент Plex + пункты меню YouTube Cloud и Torsher (тот же бинарник с --youtube / --torsher).
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd); S=$(mktemp -d); P=$S/root
mkdir -p "$P/pkg" "$P/opt/packages/plex" "$P/opt/packages/youtube" "$P/opt/packages/torsher" "$P/opt/var"
echo plex > "$P/pkg/ID"; echo "$1" > "$P/pkg/VERSION"
printf 'opt/var/youtube.conf\nopt/var/torsher.conf\n' > "$P/pkg/conffiles"
install -m 755 "$HERE/dist/xreal_plex" "$P/opt/packages/plex/xreal_plex"
mkdir -p "$P/opt/bin"
install -m 755 "$HERE/dist/xreal_jpegd" "$P/opt/bin/xreal_jpegd"   # hardware JPEG for posters
install -m 644 "$HERE/device/app.conf" "$P/opt/packages/plex/app.conf"
install -m 644 "$HERE/device/youtube.conf" "$P/opt/packages/youtube/app.conf"
install -m 644 "$HERE/device/torsher.conf" "$P/opt/packages/torsher/app.conf"
install -m 644 "$HERE/device/youtube-service.conf" "$P/opt/var/youtube.conf"
install -m 644 "$HERE/device/torsher-service.conf" "$P/opt/var/torsher.conf"
( cd "$P" && tar czf "$2" --owner=0 --group=0 pkg opt ); rm -rf "$S"
