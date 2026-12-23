# KRdp isolated test lab

Base is the KDE KRdp 6.6.4 export. Run inside a disposable Ubuntu 26.04 build container. Mount the lab directory at /lab, working directory /lab, repository at /lab/src. No host graphical sockets, GPU or home-directory mounts. No externally published ports.

- bootstrap.sh provisions the Ubuntu build image from source-package dependencies and builds the full tree. Set RDP_BUILD_IMAGE (e.g. krdp-build:26.04).
- bash src/lab/verify.sh runs deterministic controller and geometry tests and builds krdpserver.
- bash src/lab/probe_build.sh builds a test-only video source linked to the same KRdp library.
- Run bash src/lab/loopback.sh from the lab host. Set RDP_CLIENT_IMAGE to a client image (Ubuntu 26.04 with freerdp-x11, xserver-xorg-video-dummy, xserver-xorg-core, x11-xserver-utils, x11-utils, ffmpeg, python3-pil). The client and test server share a private network namespace with only loopback. A fresh credential and certificate live in tmpfs for each test. The client only accepts a self-signed certificate for this isolated probe.
- The probe sends one repeating synthetic AVC420 frame with red and blue halves. Validate decoded pixels plus the negotiated monitor count. This exercises the wire path only. Real KWin capture/input, mixed DPI mapping, Windows clients, Android, WAN latency, NVENC and reconnect all require separate acceptance tests.

Do not install this experimental build system-wide. The library and executable must stay paired because the private frame representation differs from the distribution package.
