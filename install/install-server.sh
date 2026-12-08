#!/bin/sh
# Install the farplug server. Linux only; needs no Rust toolchain.
#
#   curl -fsSL .../install-server.sh | sh
#
# Uninstall (exported devices go back to this machine; the config stays
# unless you pass --purge):
#
#   curl -fsSL .../install-server.sh | sh -s -- --uninstall [--purge]
#
# For a private repository, export a token with 'repo' scope first:
#   export GITHUB_TOKEN=ghp_...
set -eu

REPO="${FARPLUG_REPO:-YakupOguzhanKaya/farplug}"
PREFIX="${PREFIX:-/usr/local}"
CONFDIR="${CONFDIR:-/etc/farplug}"

[ "$(uname -s)" = "Linux" ] || { echo "the server runs on Linux only" >&2; exit 1; }

UNINSTALL=0 PURGE=0
for arg in "$@"; do
    case "$arg" in
        --uninstall) UNINSTALL=1 ;;
        --purge) UNINSTALL=1 PURGE=1 ;;
        *) echo "unknown option: $arg" >&2; exit 1 ;;
    esac
done

if [ "$UNINSTALL" = 1 ]; then
    if [ -d /run/systemd/system ]; then
        sudo systemctl disable --now farplugd 2>/dev/null || true
        sudo rm -f /etc/systemd/system/farplugd.service
        sudo systemctl daemon-reload
    fi
    # Stopping the server leaves devices bound to usbip-host on purpose;
    # give them back to this machine's own drivers.
    if [ -x "$PREFIX/bin/farplugd" ]; then
        for d in /sys/bus/usb/drivers/usbip-host/*-*; do
            [ -e "$d" ] || continue
            busid=$(basename "$d")
            case "$busid" in *:*) continue ;; esac
            sudo "$PREFIX/bin/farplugd" release "$busid" || true
        done
    fi
    sudo rm -f "$PREFIX/bin/farplugd"
    if [ "$PURGE" = 1 ]; then
        sudo rm -rf "$CONFDIR"
        echo "farplugd removed, and $CONFDIR with it"
    else
        echo "farplugd removed; kept $CONFDIR (add --purge to delete it)"
    fi
    exit 0
fi

case "$(uname -m)" in
    x86_64|amd64)  TARGET=x86_64-unknown-linux-musl ;;
    aarch64|arm64) TARGET=aarch64-unknown-linux-musl ;;
    *) echo "unsupported architecture: $(uname -m)" >&2; exit 1 ;;
esac

fetch() {
    if [ -n "${GITHUB_TOKEN:-}" ]; then
        curl -fsSL -H "Authorization: Bearer $GITHUB_TOKEN" "$@"
    else
        curl -fsSL "$@"
    fi
}

TAG="${FARPLUG_VERSION:-$(fetch "https://api.github.com/repos/$REPO/releases/latest" \
    | sed -n 's/.*"tag_name": *"\([^"]*\)".*/\1/p' | head -1)}"
[ -n "$TAG" ] || { echo "could not determine latest release; is the repo private? set GITHUB_TOKEN" >&2; exit 1; }

ASSET="farplugd-$TARGET.tar.gz"
echo "installing farplugd $TAG ($TARGET)"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

if [ -n "${GITHUB_TOKEN:-}" ]; then
    # Private releases are only downloadable through the API, with the octet-stream
    # Accept header; the browser_download_url returns HTML for unauthenticated callers.
    ID=$(fetch "https://api.github.com/repos/$REPO/releases/tags/$TAG" \
        | tr ',' '\n' | grep -B5 "\"name\": *\"$ASSET\"" | sed -n 's/.*"id": *\([0-9]*\).*/\1/p' | head -1)
    [ -n "$ID" ] || { echo "asset $ASSET not found in $TAG" >&2; exit 1; }
    curl -fsSL -H "Authorization: Bearer $GITHUB_TOKEN" -H "Accept: application/octet-stream" \
        -o "$TMP/$ASSET" "https://api.github.com/repos/$REPO/releases/assets/$ID"
else
    curl -fsSL -o "$TMP/$ASSET" "https://github.com/$REPO/releases/download/$TAG/$ASSET"
fi

tar xzf "$TMP/$ASSET" -C "$TMP"
SRC="$TMP/farplugd-$TARGET"

sudo install -D -m0755 "$SRC/farplugd" "$PREFIX/bin/farplugd"

if [ ! -f "$CONFDIR/config.toml" ]; then
    sudo install -D -m0644 "$SRC/config.example.toml" "$CONFDIR/config.toml"
    echo "wrote starter config to $CONFDIR/config.toml"
else
    echo "keeping existing $CONFDIR/config.toml"
fi

if ! sudo modprobe usbip-host 2>/dev/null; then
    echo "warning: the usbip-host kernel module is missing. On Debian/Ubuntu install" >&2
    echo "         linux-modules-extra-\$(uname -r) (or your distro's equivalent)." >&2
fi

if [ -d /run/systemd/system ]; then
    sudo install -D -m0644 "$SRC/farplugd.service" /etc/systemd/system/farplugd.service
    sudo systemctl daemon-reload
    sudo systemctl enable farplugd
    # Clients drop for a moment and re-attach on their own.
    sudo systemctl restart farplugd
    echo
    echo "farplugd is running. Next, pick the devices to export:"
    echo "       sudo farplugd add"
    echo "Config changes apply on their own; 'sudo farplugd check' shows what matched."
else
    echo "no systemd detected; run $PREFIX/bin/farplugd --config $CONFDIR/config.toml yourself"
fi

# The installer does not change firewall rules, but a silently closed port
# is the most common reason clients cannot connect, so say what to run.
check_firewall() {
    if command -v ufw >/dev/null 2>&1 &&
        sudo ufw status 2>/dev/null | grep -q '^Status: active'; then
        if ! sudo ufw status 2>/dev/null | grep -q '^3240/tcp'; then
            echo
            echo "warning: ufw is active and does not allow the USB/IP port. Run:"
            echo "       sudo ufw allow 3240/tcp"
        fi
        return
    fi
    if command -v firewall-cmd >/dev/null 2>&1 &&
        [ "$(sudo firewall-cmd --state 2>/dev/null)" = running ]; then
        if ! sudo firewall-cmd --query-port=3240/tcp >/dev/null 2>&1; then
            echo
            echo "warning: firewalld is running and does not allow the USB/IP port. Run:"
            echo "       sudo firewall-cmd --permanent --add-port=3240/tcp && sudo firewall-cmd --reload"
        fi
    fi
}
check_firewall
