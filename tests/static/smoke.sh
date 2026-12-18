#!/bin/sh
# Checks a static Linux build where it is meant to run: on this machine, and, with Docker, in a container with
# nothing but the binary (busybox: no libraries, no certificates) and in one with the system's certificates (alpine).
#   tests/static/smoke.sh build-linux-x86_64/pikachu
# Needs network access: TLS is checked against api.openai.com (a wrong key must get HTTP 401, so the certificate
# was trusted) and self-signed.badssl.com (which must fail, so certificates are checked at all).
set -u

bin=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
failures=0
base=""  # OPENAI_BASE_URL for the next run, empty for the default

# pk <where> <args...>: the binary on this machine (where=host), or in that container image.
pk() {
  where=$1
  shift
  if [ "$where" = host ]; then
    env OPENAI_API_KEY=wrong ${base:+OPENAI_BASE_URL=$base} "$bin" "$@"
  else
    docker run --rm -i -e HOME=/tmp -e OPENAI_API_KEY=wrong ${base:+-e OPENAI_BASE_URL=$base} \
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
  base="https://self-signed.badssl.com/v1"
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
