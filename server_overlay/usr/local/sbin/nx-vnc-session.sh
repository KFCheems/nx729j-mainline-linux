#!/bin/bash
set -e
export HOME=/home/ai
export USER=ai
export DISPLAY=:1
export XDG_RUNTIME_DIR=/tmp/runtime-ai
export GTK_MODULES=gail:atk-bridge
export QT_ACCESSIBILITY=1
export NO_AT_BRIDGE=0

mkdir -p "$XDG_RUNTIME_DIR" "$HOME/.vnc" "$HOME/.config/openbox" "$HOME/.config/tint2"
chmod 700 "$XDG_RUNTIME_DIR"

rm -f /tmp/.X1-lock /tmp/.X11-unix/X1

/usr/bin/Xtigervnc :1 \
  -desktop "NX729J-AI-Desktop" \
  -geometry 1280x720 \
  -depth 24 \
  -rfbport 5901 \
  -localhost no \
  -rfbauth "$HOME/.vnc/passwd" \
  -AlwaysShared \
  -AcceptSetDesktopSize=1 &
VNC_PID=$!

trap 'kill "$VNC_PID" 2>/dev/null || true; exit 0' TERM INT

for i in $(seq 1 20); do
    [ -S /tmp/.X11-unix/X1 ] && break
    sleep 0.25
done

# Launch ultra-lightweight Openbox + tint2 + accessibility bus inside D-Bus session
dbus-run-session -- /bin/bash -c '
    xsetroot -solid "#181a20" 2>/dev/null || true
    /usr/libexec/at-spi-bus-launcher --launch-immediately >/dev/null 2>&1 &
    openbox &
    sleep 0.5
    tint2 >/dev/null 2>&1 &
    wait
' &

wait "$VNC_PID"
