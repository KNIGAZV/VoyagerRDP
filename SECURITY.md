# Security Policy

## Deployment recommendations

- **Do not expose the raw RDP port directly to the public internet.** Always put Enhanced KRdp behind a VPN such as WireGuard or Tailscale, or restrict access to a trusted LAN via `ufw` / `firewalld` and `--address`.
- **Keep NLA/CredSSP enabled.** `install.sh` configures `KRDP_SAM_FILE` (`~/.local/share/krdp/sam.db`, mode `600`) by default so connections authenticate before starting a desktop session. Use a strong, unique password.
- **Self-signed TLS certificate:** `install.sh` generates a 4096-bit RSA self-signed certificate (`~/.local/share/krdp/server.key`, mode `600`). Verify the fingerprint on first connection when connecting across untrusted networks.
- **Local takeover (`input` group):** adding a user to the `input` group allows reading `/dev/input/event*` devices. Disable it with `--no-input-group` (and set `KRDP_LOCAL_TAKEOVER=0` in `krdp-enhanced.service`) if you do not want that privilege.
- **Password handling:** never pass passwords on the command line; `contrib/krdp-setup-sam` reads interactively or via `--stdin`.

## Reporting a vulnerability

Please do **not** open a public GitHub issue with exploit details, credentials, or logs containing private data. Instead, report security issues privately through GitHub's *Security Advisories* tab (when enabled on the repository) or directly to the repository maintainer.
