#!/bin/bash
# Runs an HRPC test client against its server and exits with the client's
# exit code. Usage:
#   run_client_server.sh <server> <client> [tcp|h2|h2c|h3|quic] [port] [seconds]
#
# The server listens on the transport's port (tcp 3145, h2 3146, h2c 3147,
# h3 3148, quic 3149; HTTP/3 also listens on TCP there, quic on UDP only) and
# exits after the client's session ends; it is stopped once the client
# finishes. For h2, h3 and quic the server makes the certificates in a temporary directory that the client
# trusts. Each program runs under `timeout` (100 s, or `seconds`), with stdin
# from /dev/null. A port given overrides the transport's.

set -u

server="$1"
client="$2"
transport="${3:-tcp}"

case "$transport" in
    tcp) port=3145 ;;
    h2) port=3146 ;;
    h2c) port=3147 ;;
    h3) port=3148 ;;
    quic) port=3149 ;;
    *) echo "unknown transport $transport" >&2; exit 2 ;;
esac
port="${4:-$port}"
limit="${5:-100}"

pki=$(mktemp -d "${TMPDIR:-/tmp}/memoria-hrpc-tests-XXXXXX")
args=(--transport "$transport" --port "$port" --pki "$pki")

timeout "$limit" "$server" "${args[@]}" < /dev/null &
server_pid=$!
trap 'kill "$server_pid" 2>/dev/null; wait "$server_pid" 2>/dev/null; rm -rf "$pki"' EXIT

# Wait until the server listens on its TCP port (its UDP port for quic). The
# check reads /proc/net/tcp or /proc/net/udp instead of connecting: the
# server serves a single session, and a probe connection would take it (TCP)
# or count as one.
hex_port=$(printf '%04X' "$port")
listening() {
    if [ "$transport" = quic ]; then
        awk -v p=":$hex_port\$" '$2 ~ p && $4 == "07" { found = 1 } END { exit !found }' /proc/net/udp
    else
        awk -v p=":$hex_port\$" '$2 ~ p && $4 == "0A" { found = 1 } END { exit !found }' /proc/net/tcp
    fi
}

for _ in $(seq 1 100); do
    if listening; then
        break
    fi
    if ! kill -0 "$server_pid" 2>/dev/null; then
        echo "HRPC server exited before accepting connections" >&2
        exit 1
    fi
    sleep 0.1
done

timeout "$limit" "$client" "${args[@]}" < /dev/null
