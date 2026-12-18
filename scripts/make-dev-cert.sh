#!/bin/sh
# Makes a self-signed certificate for trying the server's HTTPS locally:
#
#   scripts/make-dev-cert.sh            # writes dev-cert/cert.pem and key.pem
#   build/release/app/cpp_http_server --tls-cert dev-cert/cert.pem --tls-key dev-cert/key.pem
#   curl --cacert dev-cert/cert.pem https://localhost:8080/
#
# Valid for localhost and 127.0.0.1, for 30 days. For local testing only:
# browsers will warn about it, as they should.
#
# The key is ECDSA P-256, with the curve named in the certificate. macOS's
# own openssl (LibreSSL) otherwise writes the curve out as explicit
# parameters, which RFC 5480 forbids and Go's TLS (h2spec) rejects.
set -eu

dir=${1:-dev-cert}
mkdir -p "$dir"
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 \
    -pkeyopt ec_param_enc:named_curve -nodes \
    -keyout "$dir/key.pem" -out "$dir/cert.pem" -days 30 \
    -subj "/CN=localhost" \
    -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" 2>/dev/null
chmod 600 "$dir/key.pem"
echo "wrote $dir/cert.pem and $dir/key.pem"
