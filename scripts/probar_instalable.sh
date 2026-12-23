#!/bin/bash
# Prueba de punta a punta para el CI: instala desde el .dmg, abre la app como desde el Finder
# (en modo demo, sin placa) y comprueba que el control web responda. Deja capturas de pantalla.
# No correr en la Mac de uso diario: pisa la app instalada en Aplicaciones.
set -euo pipefail
DMG=$1
SHOTS=$2
APP="/Applications/DSP Server.app"
mkdir -p "$SHOTS"
MNT=$(mktemp -d)
hdiutil attach "$DMG" -nobrowse -readonly -mountpoint "$MNT"
rm -rf "$APP"
ditto "$MNT/DSP Server.app" "$APP"
hdiutil detach "$MNT"

wait_port() {
  for _ in $(seq 90); do
    curl -fs "http://localhost:$1/" -o /dev/null && return 0
    sleep 1
  done
  echo "El control web no responde en el puerto $1"
  screencapture -x "$SHOTS/error.png" || true
  return 1
}

open "$APP" --args --demo
sleep 2
screencapture -x "$SHOTS/arranque.png"
wait_port 8080
# También por la IP de red, que es la que muestra la ventana.
IP=$(ipconfig getifaddr en0)
curl -fs "http://$IP:8080/" -o /dev/null
sleep 3
screencapture -x "$SHOTS/conexion.png"

# Una segunda copia encuentra el puerto ocupado y tiene que preguntar, no cerrarse sin decir nada.
open -n "$APP" --args --demo
sleep 12
screencapture -x "$SHOTS/puerto-ocupado.png"
test "$(pgrep -fx "$APP/Contents/MacOS/DSP Server --demo" | wc -l)" -eq 2

pkill -f "$APP/Contents/MacOS/DSP Server"
echo "Instalable OK"
