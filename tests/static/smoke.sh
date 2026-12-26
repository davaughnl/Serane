#!/bin/sh
# Checks a static Linux build where it is meant to run: on this machine, and, with Docker, in a container with
# nothing but the binary (busybox: no libraries, no certificates) and in one with the system's certificates (alpine).
#   tests/static/smoke.sh build-linux-x86_64/serane
# TLS is checked against api.openai.com (a wrong key must get HTTP 401, so its certificate was trusted: needs network
# access) and against a server with a self-signed certificate started here (which must fail, so certificates are
# checked at all). Needs python3 and openssl.
set -u

bin=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
failures=0

die() {
  echo "FAIL $1"
  exit 1
}

fail() {
  echo "FAIL $1"
  failures=$((failures + 1))
}

# The untrusted server: HTTPS on 127.0.0.1 with a certificate nobody trusts. Containers reach it on the host network.
# Sets $untrusted to its address, and stops it when the script exits.
start_untrusted_server() {
  tmp=$(mktemp -d)
  openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=localhost -days 1 -keyout "$tmp/key.pem" -out "$tmp/cert.pem" \
    >/dev/null 2>&1 || die "openssl couldn't make a certificate"
  python3 - "$tmp" <<'PY' &
import http.server, pathlib, ssl, sys

folder = pathlib.Path(sys.argv[1])
context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
context.load_cert_chain(folder / "cert.pem", folder / "key.pem")
server = http.server.HTTPServer(("127.0.0.1", 0), http.server.BaseHTTPRequestHandler)
server.socket = context.wrap_socket(server.socket, server_side=True)
partial = folder / "port.tmp"
partial.write_text(str(server.server_address[1]))
partial.rename(folder / "port")  # appears only once it is complete
server.serve_forever()
PY
  server=$!
  trap '{ kill $server; wait $server; } 2>/dev/null; rm -rf "$tmp"' EXIT
  tries=0
  until [ -f "$tmp/port" ]; do
    [ $tries -lt 100 ] || die "the untrusted test server didn't start"
    sleep 0.1
    tries=$((tries + 1))
  done
  untrusted="https://127.0.0.1:$(cat "$tmp/port")/v1"
}

# serane <where> <base URL or ""> <args...>: the binary on this machine (where=host), or in that container image.
serane() {
  where=$1 base=$2
  shift 2
  if [ "$where" = host ]; then
    env OPENAI_API_KEY=wrong ${base:+OPENAI_BASE_URL=$base} "$bin" "$@"
  else
    docker run --rm -i --network host -e HOME=/tmp -e OPENAI_API_KEY=wrong ${base:+-e OPENAI_BASE_URL=$base} \
      -v "$bin:/serane:ro" "$where" /serane "$@"
  fi
}

acp_initialize() {
  request='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientCapabilities":{}}}'
  printf '%s\n' "$request" | serane "$1" "" acp
}

# expect <name> <text in the output> <command...>
expect() {
  name=$1 want=$2
  shift 2
  out=$("$@" 2>&1)
  case $out in
    *"$want"*) echo "ok   $name" ;;
    *) fail "$name: wanted \"$want\", got: $out" ;;
  esac
}

suite() {
  expect "$1: version" "serane " serane "$1" "" --version
  expect "$1: acp initialize" '"agentInfo":{"name":"serane"' acp_initialize "$1"
  expect "$1: TLS to a trusted host" "HTTP 401" serane "$1" "" models -s openai
  expect "$1: TLS to an untrusted host" "certificate" serane "$1" "$untrusted" models -s openai
}

has_docker() {
  command -v docker >/dev/null && docker info >/dev/null 2>&1
}

start_untrusted_server
file "$bin" | grep -q "statically linked" || fail "$bin isn't statically linked: $(file "$bin")"

if [ "$(uname -s)" = Linux ]; then
  suite host
else
  echo "skip host: not Linux"
fi
if has_docker; then
  suite busybox:stable  # no certificates: the embedded bundle
  suite alpine:3        # the system's /etc/ssl/certs/ca-certificates.crt
else
  echo "skip containers: no Docker"
fi

[ "$failures" -eq 0 ] && echo "all passed" || echo "$failures failed"
exit "$failures"
