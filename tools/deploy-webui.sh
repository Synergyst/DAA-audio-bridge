#!/usr/bin/env bash

cd /media/3TB-HGST-0/CH1817LM_WebBridge/DAA-audio-bridge/webUI-files

set -euo pipefail
IP="${1:-}"
if [[ -z "$IP" ]]; then
  echo "usage: $0 <device-ip>" >&2
  exit 1
fi
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
for f in index.html styles.css app.js file-manager.js GPIOInterface.js favicon.png; do
  echo "Uploading $f"
  curl -f -X POST --data-binary "@$ROOT/main/$f" "http://$IP/api/fs/upload?path=/$f&overwrite=1"
  echo
done
