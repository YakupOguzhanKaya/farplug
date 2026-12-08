#!/bin/sh
# Install the farplug client. Linux, macOS, or Windows from Git Bash; needs
# no Rust toolchain.
#
#   curl -fsSL .../install-client.sh | sh
#
# Uninstall (devices are detached first; remembered servers and devices stay
# unless you pass --purge):
#
#   curl -fsSL .../install-client.sh | sh -s -- --uninstall [--purge]
#
# On Windows without Git Bash, use install-client.ps1 from PowerShell instead.
#
# For a private repository, export a token with 'repo' scope first:
#   export GITHUB_TOKEN=ghp_...
set -eu

REPO="${FARPLUG_REPO:-YakupOguzhanKaya/farplug}"
PREFIX="${PREFIX:-/usr/local}"

fetch() {
    if [ -n "${GITHUB_TOKEN:-}" ]; then
        curl -fsSL -H "Authorization: Bearer $GITHUB_TOKEN" "$@"
    else
        curl -fsSL "$@"
    fi
}

UNINSTALL=0 PURGE=0
for arg in "$@"; do
    case "$arg" in
        --uninstall) UNINSTALL=1 ;;
        --purge) UNINSTALL=1 PURGE=1 ;;
        *) echo "unknown option: $arg" >&2; exit 1 ;;
    esac
done

as_root() {
    if [ -w "$PREFIX/bin" ]; then "$@"; else sudo "$@"; fi
}

# launchctl bootout returns before the old job is gone, and a bootstrap in that
# window fails with "5: Input/output error", leaving the service unloaded.
relaunch() { # <domain> <plist> [sudo]
    domain=$1 plist=$2 run=${3:-}
    label=$(basename "$plist" .plist)
    $run launchctl bootout "$domain/$label" 2>/dev/null || true
    i=0
    while $run launchctl print "$domain/$label" >/dev/null 2>&1 && [ $i -lt 50 ]; do
        sleep 0.2; i=$((i + 1))
    done
    i=0
    until $run launchctl bootstrap "$domain" "$plist"; do
        i=$((i + 1))
        [ $i -lt 5 ] || { echo "could not start $label; run: ${run:+$run }launchctl bootstrap $domain $plist" >&2; exit 1; }
        sleep 1
    done
}

uninstall_macos() {
    launchctl bootout "gui/$(id -u)/com.farplug.tray" 2>/dev/null || true
    rm -f "$HOME/Library/LaunchAgents/com.farplug.tray.plist"
    # Stopping the agent detaches its devices. Versions before 0.3.6 ran it per user.
    sudo launchctl bootout system/com.farplug.agent 2>/dev/null || true
    sudo rm -f /Library/LaunchDaemons/com.farplug.agent.plist
    launchctl bootout "gui/$(id -u)/com.farplug.agent" 2>/dev/null || true
    rm -f "$HOME/Library/LaunchAgents/com.farplug.agent.plist"
    pkill -x farplug-gui 2>/dev/null || true
    rm -rf "$HOME/Applications/farplug.app"
    if [ -d /Applications/farplug.app ]; then
        rm -rf /Applications/farplug.app 2>/dev/null || sudo rm -rf /Applications/farplug.app
    fi
    as_root rm -f "$PREFIX/bin/farplug" "$PREFIX/bin/farplug-gui"
    if [ "$PURGE" = 1 ]; then
        sudo rm -rf "/Library/Application Support/farplug" /Library/Logs/farplug-agent.log
        rm -rf "$HOME/Library/Application Support/farplug" "$HOME/Library/Logs/farplug-agent.log" \
            "$HOME/Library/Logs/farplug-tray.log"
        if dscl . -read /Groups/farplug >/dev/null 2>&1; then sudo dseditgroup -o delete farplug; fi
    fi
}

uninstall_linux() {
    pkill -f 'farplug-gui --tray' 2>/dev/null || true
    systemctl --user disable farplug-tray 2>/dev/null || true
    sudo rm -f /etc/systemd/user/farplug-tray.service /usr/share/applications/farplug.desktop \
        /usr/share/icons/hicolor/scalable/apps/farplug.svg
    systemctl --user daemon-reload 2>/dev/null || true
    rm -f "$HOME/.config/autostart/farplug-tray.desktop"
    # Stopping the agent detaches every device it holds.
    if [ -d /run/systemd/system ]; then
        sudo systemctl disable --now farplug-agent 2>/dev/null || true
        sudo rm -f /etc/systemd/system/farplug-agent.service
        sudo systemctl daemon-reload
    else
        sudo pkill -TERM -f 'farplug agent' 2>/dev/null || true
    fi
    sudo rm -f "$PREFIX/bin/farplug" "$PREFIX/bin/farplug-gui"
    if [ "$PURGE" = 1 ]; then
        sudo rm -rf /var/lib/farplug
        if getent group farplug >/dev/null; then sudo groupdel farplug; fi
    fi
}

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        # Git Bash and friends: the PowerShell installer does the Windows work.
        PS1="$(mktemp -d)/install-client.ps1"
        fetch -o "$PS1" "https://raw.githubusercontent.com/$REPO/${FARPLUG_BRANCH:-master}/install/install-client.ps1"
        if [ "$UNINSTALL" = 1 ]; then
            if [ "$PURGE" = 1 ]; then
                exec powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$PS1")" -Uninstall -Purge
            fi
            exec powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$PS1")" -Uninstall
        fi
        exec powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$PS1")"
        ;;
    Darwin) TARGET=universal-apple-darwin ;;
    Linux)
        case "$(uname -m)" in
            x86_64|amd64)  TARGET=x86_64-unknown-linux-musl ;;
            aarch64|arm64) TARGET=aarch64-unknown-linux-musl ;;
            *) echo "unsupported architecture: $(uname -m)" >&2; exit 1 ;;
        esac ;;
    *) echo "unsupported system: $(uname -s)" >&2; exit 1 ;;
esac

if [ "$UNINSTALL" = 1 ]; then
    if [ "$(uname -s)" = Darwin ]; then uninstall_macos; else uninstall_linux; fi
    if [ "$PURGE" = 1 ]; then
        echo "farplug removed, with its saved servers and devices"
    else
        echo "farplug removed; kept its saved servers and devices (add --purge to delete them)"
    fi
    exit 0
fi

TAG="${FARPLUG_VERSION:-$(fetch "https://api.github.com/repos/$REPO/releases/latest" \
    | sed -n 's/.*"tag_name": *"\([^"]*\)".*/\1/p' | head -1)}"
[ -n "$TAG" ] || { echo "could not determine latest release; is the repo private? set GITHUB_TOKEN" >&2; exit 1; }

ASSET="farplug-$TARGET.tar.gz"
echo "installing farplug $TAG ($TARGET)"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# download ASSET: fetches a release asset into $TMP.
download() {
    if [ -n "${GITHUB_TOKEN:-}" ]; then
        ID=$(fetch "https://api.github.com/repos/$REPO/releases/tags/$TAG" \
            | tr ',' '\n' | grep -B5 "\"name\": *\"$1\"" | sed -n 's/.*"id": *\([0-9]*\).*/\1/p' | head -1)
        [ -n "$ID" ] || { echo "asset $1 not found in $TAG" >&2; return 1; }
        curl -fsSL -H "Authorization: Bearer $GITHUB_TOKEN" -H "Accept: application/octet-stream" \
            -o "$TMP/$1" "https://api.github.com/repos/$REPO/releases/assets/$ID"
    else
        curl -fsSL -o "$TMP/$1" "https://github.com/$REPO/releases/download/$TAG/$1"
    fi
}

download "$ASSET" || exit 1
tar xzf "$TMP/$ASSET" -C "$TMP"
SRC="$TMP/farplug-$TARGET"

if [ -w "$PREFIX/bin" ]; then
    install -d "$PREFIX/bin" && install -m0755 "$SRC/farplug" "$PREFIX/bin/farplug"
else
    # mkdir, not install -D: macOS's install has no -D.
    sudo mkdir -p "$PREFIX/bin" && sudo install -m0755 "$SRC/farplug" "$PREFIX/bin/farplug"
fi

# Gatekeeper quarantines anything fetched by curl; the binary is unsigned.
[ "$(uname -s)" = "Darwin" ] && xattr -d com.apple.quarantine "$PREFIX/bin/farplug" 2>/dev/null || true

echo
echo "installed $PREFIX/bin/farplug"

if [ "$(uname -s)" = "Darwin" ]; then
    ME=$(id -un)
    # The agent runs as root; members of the farplug group may control it.
    if ! dscl . -read /Groups/farplug >/dev/null 2>&1; then
        sudo dseditgroup -o create farplug
    fi
    sudo dseditgroup -o edit -a "$ME" -t user farplug

    # Versions before 0.3.6 ran the agent per user: stop it, keep its devices.
    launchctl bootout "gui/$(id -u)/com.farplug.agent" 2>/dev/null || true
    rm -f "$HOME/Library/LaunchAgents/com.farplug.agent.plist"
    OLD="$HOME/Library/Application Support/farplug/state.json"
    NEW="/Library/Application Support/farplug/state.json"
    if [ -f "$OLD" ] && ! sudo test -f "$NEW"; then
        sudo mkdir -p "$(dirname "$NEW")" && sudo cp "$OLD" "$NEW"
    fi

    DAEMON=/Library/LaunchDaemons/com.farplug.agent.plist
    sed "s|/usr/local/bin/farplug|$PREFIX/bin/farplug|" "$SRC/com.farplug.agent.plist" \
        | sudo tee "$DAEMON" >/dev/null
    sudo chown root:wheel "$DAEMON" && sudo chmod 644 "$DAEMON"
    relaunch system "$DAEMON" sudo

    APPS=/Applications
    [ -w "$APPS" ] || APPS="$HOME/Applications"
    mkdir -p "$APPS"
    pkill -x farplug-gui 2>/dev/null || true
    rm -rf "$APPS/farplug.app"
    cp -R "$SRC/farplug.app" "$APPS/"
    xattr -dr com.apple.quarantine "$APPS/farplug.app" 2>/dev/null || true
    as_root ln -sf "$APPS/farplug.app/Contents/MacOS/farplug-gui" "$PREFIX/bin/farplug-gui"

    # The menu-bar icon, which also types for remote keyboards and mice.
    TRAY="$HOME/Library/LaunchAgents/com.farplug.tray.plist"
    mkdir -p "$HOME/Library/LaunchAgents" "$HOME/Library/Logs"
    sed -e "s|@APP@|$APPS/farplug.app|g" -e "s|@HOME@|$HOME|g" "$SRC/com.farplug.tray.plist" > "$TRAY"
    relaunch "gui/$(id -u)" "$TRAY"

    echo "installed $APPS/farplug.app; the farplug agent and menu-bar icon are running"
    echo "serial adapters attach as serial ports linked at /var/run/farplug/serial/<id>;"
    echo "keyboards and mice are typed by the menu-bar app, which asks once for the"
    echo "Accessibility permission. Other device types are not supported on macOS."
    echo "try:   farplug --server <server-host> list"
    exit 0
fi

if ! sudo modprobe vhci-hcd 2>/dev/null; then
    echo "warning: the vhci-hcd kernel module is missing. On Debian/Ubuntu install" >&2
    echo "         linux-modules-extra-\$(uname -r) (or your distro's equivalent)." >&2
fi
if [ -d /run/systemd/system ]; then
    getent group farplug >/dev/null || sudo groupadd --system farplug
    sudo usermod -aG farplug "$(id -un)"
    sudo install -D -m0644 "$SRC/farplug-agent.service" /etc/systemd/system/farplug-agent.service
    sudo systemctl daemon-reload
    sudo systemctl enable farplug-agent
    # An agent left running from an older version would not understand the new CLI.
    sudo systemctl restart farplug-agent
    echo "started farplug-agent"
else
    echo "no systemd detected; run 'sudo farplug agent' yourself"
fi

# On a desktop, also install the GUI and start its tray icon at login.
if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] || [ "${FARPLUG_GUI:-}" = 1 ]; then
    GUI="farplug-gui-$(echo "$TARGET" | sed 's/musl$/gnu/')"
    if download "$GUI.tar.gz" 2>/dev/null; then
        tar xzf "$TMP/$GUI.tar.gz" -C "$TMP"
        sudo install -D -m0755 "$TMP/$GUI/farplug-gui" "$PREFIX/bin/farplug-gui"
        sudo install -D -m0644 "$TMP/$GUI/farplug.desktop" /usr/share/applications/farplug.desktop
        if [ -f "$TMP/$GUI/farplug.svg" ]; then
            sudo install -D -m0644 "$TMP/$GUI/farplug.svg" /usr/share/icons/hicolor/scalable/apps/farplug.svg
        fi
        install -D -m0644 "$TMP/$GUI/farplug-tray.desktop" "$HOME/.config/autostart/farplug-tray.desktop"
        if [ -f "$TMP/$GUI/farplug-tray.service" ]; then
            sed "s|/usr/local/bin/farplug-gui|$PREFIX/bin/farplug-gui|" "$TMP/$GUI/farplug-tray.service" \
                | sudo tee /etc/systemd/user/farplug-tray.service >/dev/null
            systemctl --user daemon-reload 2>/dev/null || true
            systemctl --user enable farplug-tray 2>/dev/null || true
        fi
        # Start it now rather than at the next login; a second copy exits on its own.
        pkill -f 'farplug-gui --tray' 2>/dev/null || true
        if ! { systemctl --user is-active -q graphical-session.target 2>/dev/null \
                && systemctl --user restart farplug-tray 2>/dev/null; }; then
            (setsid "$PREFIX/bin/farplug-gui" --tray >/dev/null 2>&1 &)
        fi
        echo "installed farplug-gui and started its tray icon; it also starts at every login"
        echo "(the tray icon needs a panel with StatusNotifierItem support; on GNOME, the AppIndicator extension)"
    else
        echo "warning: could not download $GUI.tar.gz; skipping the GUI" >&2
    fi
fi

echo "try:   farplug --server <server-host> list"
echo "then:  farplug --server <server-host> attach <device-id>   (or open farplug-gui)"
