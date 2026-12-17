# Copy of build/wpt_test.bzl's WPT_ENTRYPOINT_SCRIPT_TEMPLATE, pointed at a local WPT checkout.
export PATH="$PATH:/usr/sbin"
cd "${WPT_DIR:-/tmp/wpt-race/src/wpt-8ae17e423}"
${PYTHON:-/opt/homebrew/bin/python3.13} -B wpt.py serve --no-h2 --config /dev/stdin <<JSON
{
  "server_host": "$SIDECAR_HOSTNAME",
  "check_subdomains": false,
  "ports": {
    "http": [$HTTP_PORT, $HTTP_PORT_2],
    "https": [$HTTPS_PORT, $HTTPS_PORT_2],
    "http-public": [$HTTP_PUBLIC_PORT],
    "https-public": [$HTTPS_PUBLIC_PORT],
    "http-local": [$HTTP_LOCAL_PORT],
    "https-local": [$HTTPS_LOCAL_PORT],
    "wss": [$WSS_PORT],
    "ws": [$WS_PORT]
  }
}
JSON
