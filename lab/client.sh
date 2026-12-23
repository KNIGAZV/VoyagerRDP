#!/bin/bash
set -eu
export DISPLAY=:77
Xorg :77 -config /probe/dummy.conf -noreset -nolisten tcp -logfile /tmp/xorg.log > /tmp/xorg.out 2>&1 &
sleep 1
xdpyinfo >/dev/null || { tail -20 /tmp/xorg.out; exit 1; }
xrandr --addmode DUMMY1 800x600 || true
xrandr --output DUMMY0 --mode 800x600 --primary --pos 0x0 --output DUMMY1 --mode 800x600 --pos 800x0
xrandr --listmonitors
xfreerdp3 /list:monitor || true
for iteration in 1 2; do
xfreerdp3 /v:127.0.0.1:39389 /u:test /from-stdin:force /cert:ignore /sec:tls /multimon /gfx:AVC420:on -clipboard /audio-mode:2 -mouse-motion < /probe/token > /tmp/client.log 2>&1 &
client=$!
sleep 4
kill -0 "$client" || { tail -10 /tmp/client.log; exit 1; }
xwininfo -root -tree |head -12
python3 - <<'PY'
from PIL import ImageGrab
im=ImageGrab.grab(xdisplay=':77').convert('RGB')
a,b=im.getpixel((785,300)), im.getpixel((815,300))
print('decoded',im.size,a,b)
assert a[0]>180 and a[2]<70 and b[0]<70 and b[2]>180
PY
kill "$client"
wait "$client" || :
sleep 1
done
