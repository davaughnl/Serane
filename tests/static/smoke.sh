#!/bin/sh
# Checks a static Linux build where it is meant to run: on this machine, and, with Docker, in a container with
# nothing but the binary (busybox: no libraries, no certificates) and in one with the system's certificates (alpine).
#   tests/static/smoke.sh build-linux-x86_64/pikachu
# TLS is checked against api.openai.com (a wrong key must get HTTP 401, so its certificate was trusted: needs network
# access) and against a server with a self-signed certificate started here (which must fail, so certificates are
# checked at all). Needs python3 and openssl.
set -u

bin=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
failures=0
base=""  # OPENAI_BASE_URL for the next run, empty for the default

# The untrusted server: HTTPS on 127.0.0.1 with a certificate nobody trusts. Containers reach it on the host network.
tmp=$(mktemp -d)
openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=localhost -days 1 -keyout "$tmp/key.pem" -out "$tmp/cert.pem" \
  >/dev/null 2>&1 || { echo "FAIL openssl couldn't make a certificate"; exit 1; }
python3 - "$tmp" <<'PY' &
import http.server, os, ssl, sys
d = sys.argv[1]
srv = http.server.HTTPServer(("127.0.0.1", 0), http.server.BaseHTTPRequestHandler)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(os.path.join(d, "cert.pem"), os.path.join(d, "key.pem"))
srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
open(os.path.join(d, "port.tmp"), "w").write(str(srv.server_address[1]))
os.rename(os.path.join(d, "port.tmp"), os.path.join(d, "port"))
srv.serve_forever()
PY
server=$!
trap '{ kill $server; wait $server; } 2>/dev/null; rm -rf "$tmp"' EXIT
i=0
while [ ! -f "$tmp/port" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
[ -f "$tmp/port" ] || { echo "FAIL the untrusted test server didn't start"; exit 1; }
untrusted="https://127.0.0.1:$(cat "$tmp/port")/v1"

# pk <where> <args...>: the binary on this machine (where=host), or in that container image.
pk() {
  where=$1
  shift
  if [ "$where" = host ]; then
    env OPENAI_API_KEY=wrong ${base:+OPENAI_BASE_URL=$base} "$bin" "$@"
  else
    docker run --rm -i --network host -e HOME=/tmp -e OPENAI_API_KEY=wrong ${base:+-e OPENAI_BASE_URL=$base} \
      -v "$bin:/pikachu:ro" "$where" /pikachu "$@"
  fi
}

acp_initialize() {
  printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientCapabilities":{}}}' |
    pk "$1" acp
}

check() {  # check <name> <expected text> <command...>
  name=$1 want=$2
  shift 2
  out=$("$@" 2>&1)
  if printf '%s' "$out" | grep -q -- "$want"; then
    echo "ok   $name"
  else
    echo "FAIL $name: wanted \"$want\", got: $out"
    failures=$((failures + 1))
  fi
}

suite() {
  check "$1: version" "pikachu " pk "$1" --version
  check "$1: acp initialize" '"agentInfo":{"name":"pikachu"' acp_initialize "$1"
  base=""
  check "$1: TLS to a trusted host" "HTTP 401" pk "$1" models -p openai
  base=$untrusted
  check "$1: TLS to an untrusted host" "certificate" pk "$1" models -p openai
  base=""
}

if ! file "$bin" | grep -q "statically linked"; then
  echo "FAIL $bin isn't statically linked: $(file "$bin")"
  failures=$((failures + 1))
fi

case "$(uname -s)" in
  Linux) suite host ;;
  *) echo "skip host: not Linux" ;;
esac
if command -v docker >/dev/null && docker info >/dev/null 2>&1; then
  suite busybox:stable  # no certificates: the embedded bundle
  suite alpine:3        # the system's /etc/ssl/certs/ca-certificates.crt
else
  echo "skip containers: no Docker"
fi

if [ "$failures" -eq 0 ]; then echo "all passed"; else echo "$failures failed"; fi
exit "$failures"
