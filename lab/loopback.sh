#!/bin/bash
set -eu
LAB_DIR="${RDP_LAB_DIR:-$(cd "$(dirname "$0")/../.." && pwd)}"
cd "$LAB_DIR"
probe=$(mktemp -d /dev/shm/rdp-probe.XXXXXX)
server="rdp-probe-$$"
cleanup() {
  docker logs "$server" > probe-server.log 2>&1 || true
  docker rm -f "$server" >/dev/null 2>&1 || true
  rm -f "$probe"/{test.crt,test.key,token,dual.h264,client.sh,dummy.conf}
  rmdir "$probe"
}
trap cleanup EXIT
cp src/lab/{client.sh,dummy.conf} "$probe/"
openssl rand -hex 18 > "$probe/token"
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost -out "$probe/test.crt" -keyout "$probe/test.key" 2>/dev/null
docker run -d --name "$server" --network none --cpus=1 --memory=768m -v "$probe:/probe:ro" -v "$PWD:/lab:ro" -e QT_QPA_PLATFORM=offscreen -e LANG=C.UTF-8 -e KRDP_DESKTOP_VIDEO=software "${RDP_BUILD_IMAGE:-krdp-build:local}" /lab/build/probe
sleep 1
docker run --rm --cpus=1 --memory=1g --network container:"$server" -v "$probe:/probe:ro" "${RDP_CLIENT_IMAGE:-krdp-client:local}" timeout 38 bash /probe/client.sh
docker logs "$server" 2>&1 |grep -E 'Desktop H264|GFX monitors'
test "$(docker logs "$server" 2>&1 |grep -c 'GFX monitors 2 QSize(1600, 600)')" -ge 2
