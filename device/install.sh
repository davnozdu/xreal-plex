#!/bin/sh
# Installs XREAL Plex on the glasses (run there as root, files next to this script):
#   xreal_plex app.conf  ->  /usrdata/opt/packages/plex/
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
P=/usrdata/opt/packages/plex
mkdir -p "$P"
cp -f "$HERE/xreal_plex" "$P/xreal_plex.new" && chmod +x "$P/xreal_plex.new" && mv -f "$P/xreal_plex.new" "$P/xreal_plex"
cp -f "$HERE/app.conf" "$P/app.conf"
echo "XREAL Plex installed: launcher menu -> Plex"
