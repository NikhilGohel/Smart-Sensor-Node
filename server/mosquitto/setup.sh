#!/usr/bin/env bash
#
# Generates everything mosquitto.conf references but that cannot be committed:
#   mosquitto/passwd     - the password file for the drugnode user
#   mosquitto/certs/     - a private CA, a server certificate for the broker
#
# Run once before `docker compose up`. Safe to re-run: existing files are kept.
#
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CERTS="$HERE/certs"
PASSWD="$HERE/passwd"
USER_NAME="${MQTT_USER:-drugnode}"
USER_PASS="${MQTT_PASS:-ChangeMeMqttPass}"

mkdir -p "$CERTS"

# ---------------------------------------------------------------- password file
if [ ! -f "$PASSWD" ]; then
  echo "==> creating password file for user '$USER_NAME'"
  # mosquitto_passwd is available in the eclipse-mosquitto image, so use it
  # rather than hand-hashing: the hash format must match the broker version.
  docker run --rm -v "$HERE:/work" eclipse-mosquitto:2 \
      mosquitto_passwd -b -c /work/passwd "$USER_NAME" "$USER_PASS"
  echo "    note: the default password is public knowledge. Change it before"
  echo "          deploying anywhere reachable, and update MQTT_PASS to match."
else
  echo "==> password file already exists, leaving it alone"
fi

# ---------------------------------------------------------------- certificates
if [ ! -f "$CERTS/ca.crt" ]; then
  echo "==> creating a private CA"
  openssl genrsa -out "$CERTS/ca.key" 2048 2>/dev/null
  openssl req -x509 -new -nodes -key "$CERTS/ca.key" -sha256 -days 3650 \
      -subj "/CN=DrugNode Local CA/O=DrugNode" \
      -out "$CERTS/ca.crt"
else
  echo "==> CA already exists, leaving it alone"
fi

if [ ! -f "$CERTS/server.crt" ]; then
  echo "==> creating the broker certificate"
  # The SAN must contain the address the node actually connects to.
  BROKER_HOST="${BROKER_HOST:-192.168.1.100}"
  openssl genrsa -out "$CERTS/server.key" 2048 2>/dev/null
  openssl req -new -key "$CERTS/server.key" \
      -subj "/CN=$BROKER_HOST/O=DrugNode" \
      -out "$CERTS/server.csr"
  cat > "$CERTS/server.ext" <<EOF
subjectAltName = IP:$BROKER_HOST, DNS:mosquitto, DNS:localhost
EOF
  openssl x509 -req -in "$CERTS/server.csr" -CA "$CERTS/ca.crt" -CAkey "$CERTS/ca.key" \
      -CAcreateserial -out "$CERTS/server.crt" -days 3650 -sha256 \
      -extfile "$CERTS/server.ext"
  rm -f "$CERTS/server.csr" "$CERTS/server.ext"
  echo "    certificate issued for $BROKER_HOST"
else
  echo "==> broker certificate already exists, leaving it alone"
fi

chmod 644 "$CERTS/ca.crt" "$CERTS/server.crt"
chmod 600 "$CERTS/ca.key" "$CERTS/server.key" 2>/dev/null || true

cat <<EOF

Done. Two things remain, and neither can be done for you:

1. The ESP32 does not trust a private CA by default. esp_crt_bundle_attach
   validates against the public Mozilla root store, which will reject the
   certificate just generated. Paste the contents of

       $CERTS/ca.crt

   into menuconfig -> "MQTT TLS Uplink" -> "CA certificate PEM (optional)".
   When that field is empty the firmware falls back to the public bundle,
   which only works with a certificate from a public CA.

2. Change the default password. It is in this repository, so it protects
   nothing. Update MQTT_PASS in docker-compose.yml and re-run this script.

EOF
