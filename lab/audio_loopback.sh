#!/bin/bash
set -eu
LAB_DIR="${RDP_LAB_DIR:-$(cd "$(dirname "$0")/../.." && pwd)}"
cd "$LAB_DIR"
probe=$(mktemp -d /dev/shm/rdp-audio-probe.XXXXXX)
server="rdp-audio-probe-$$"
cleanup() {
  docker logs "$server" > probe-audio-server.log 2>&1 || true
  docker rm -f "$server" >/dev/null 2>&1 || true
  rm -f "$probe"/{test.crt,test.key,token,client.sh,dummy.conf}
  rmdir "$probe"
}
trap cleanup EXIT
cp src/lab/dummy.conf "$probe/"
openssl rand -hex 18 > "$probe/token"
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost -out "$probe/test.crt" -keyout "$probe/test.key" 2>/dev/null
cat << "CSH" > "$probe/client.sh"
#!/bin/bash
set -eu
export DISPLAY=:78
Xorg :78 -config /probe/dummy.conf -noreset -nolisten tcp -logfile /tmp/xorg.log > /tmp/xorg.out 2>&1 &
sleep 1
XFR=$(command -v xfreerdp3 || command -v xfreerdp); timeout 10 "$XFR" /v:127.0.0.1:39390 /u:test /from-stdin:force /cert:ignore /sec:tls /gfx:AVC420:on /sound:sys:fake,format:1,rate:48000,channel:2 /audio-mode:0 -clipboard < /probe/token > /tmp/audio_client.log 2>&1 || true
cat /tmp/audio_client.log | tail -n 30
CSH
chmod +x "$probe/client.sh"
docker run -d --name "$server" --network none --cpus=1 --memory=768m -v "$probe:/probe:ro" -v "$PWD:/lab:ro" -e QT_QPA_PLATFORM=offscreen -e LANG=C.UTF-8 -e KRDP_DESKTOP_VIDEO=software -e KRDP_AUDIO=1 -e KRDP_AUDIO_CAPTURE=0 "${RDP_BUILD_IMAGE:-krdp-build:local}" /lab/build/audio_probe
sleep 1
docker run --rm --cpus=1 --memory=1g --network container:"$server" -v "$probe:/probe:ro" "${RDP_CLIENT_IMAGE:-krdp-client:local}" bash /probe/client.sh || true
docker logs "$server" 2>&1 | grep -E "RDPSND|AUDIO_PROBE_OK|Desktop H264|Warning|Error" || true
test "$(docker logs "$server" 2>&1 | grep -c "RDPSND activated:")" -ge 1
test "$(docker logs "$server" 2>&1 | grep -c "AUDIO_PROBE_OK")" -ge 1
echo "AUDIO_LOOPBACK_PASS"
