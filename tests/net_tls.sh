#!/bin/bash
# Which servers have their certificate checked. A local server, no real network.
#
#   bash tests/net_tls.sh
set -eu
cd "$(dirname "$0")/.."
TMP=$(mktemp -d); trap 'kill $SRV 2>/dev/null || true; rm -rf "$TMP"' EXIT
SRV=
openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=localhost \
  -addext subjectAltName=DNS:localhost -keyout "$TMP/key.pem" -out "$TMP/cert.pem" 2>/dev/null
cat > "$TMP/server.py" <<'PY'
import http.server, ssl, sys
class H(http.server.BaseHTTPRequestHandler):
    def answer(self):
        self.rfile.read(int(self.headers.get("Content-Length") or 0))
        self.send_response(200); self.send_header("Content-Length", "5"); self.end_headers()
        self.wfile.write(b"hello")
    do_GET = do_POST = answer
    def log_message(self, *a): pass
s = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); c.load_cert_chain(sys.argv[1] + "/cert.pem", sys.argv[1] + "/key.pem")
s.socket = c.wrap_socket(s.socket, server_side=True)
open(sys.argv[1] + "/port", "w").write(str(s.server_port))
s.serve_forever()
PY
python3 "$TMP/server.py" "$TMP" & SRV=$!
for _ in $(seq 50); do [ -s "$TMP/port" ] && break; sleep 0.1; done
cc -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1 -w \
  tests/net_tls.c src/neturl.c -Isrc -lpthread -ldl -o "$TMP/t"
no_proxy=localhost NO_PROXY=localhost "$TMP/t" "$(cat "$TMP/port")" "$TMP/cert.pem"
