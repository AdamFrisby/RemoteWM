#!/usr/bin/env bash
# Creates the prototype's key material under $REMOTEWM_STREAM_DIR/keys (default /mnt/data/RemoteWM/stream/keys), all 0600:
#   psk                 32-byte UDP session secret (hex)           - stands in for the companion-derived session key
#   host.{crt,key}      sender QUIC identity (self-signed Ed25519)  - stands in for the companion's pinned endpoint cert
#   client.{crt,key}    worker QUIC identity                        - stands in for the controller's pinned cert
#   lab-password        password of the RDP/VNC comparison endpoints in the lab container (test only)
# Run inside the remotewm-stream image (needs openssl). Never prints a secret.
set -euo pipefail
D="${REMOTEWM_STREAM_DIR:-/mnt/data/RemoteWM/stream}/keys"
umask 077
mkdir -p "$D"
[ -f "$D/psk" ] || head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$D/psk"
for n in host client; do
  [ -f "$D/$n.key" ] || openssl req -x509 -newkey ed25519 -nodes -days 3650 -subj "/CN=remotewm-stream-$n" \
      -keyout "$D/$n.key" -out "$D/$n.crt" 2>/dev/null
  openssl x509 -in "$D/$n.crt" -outform DER | sha256sum | cut -d' ' -f1 > "$D/$n.fp"
done
[ -f "$D/lab-password" ] || head -c 9 /dev/urandom | base64 | tr -d '/+=' | head -c 10 > "$D/lab-password"
chmod 600 "$D"/*
echo "keys in $D (host fp $(cat "$D/host.fp"), client fp $(cat "$D/client.fp"))"
