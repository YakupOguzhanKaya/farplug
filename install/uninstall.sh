#!/bin/sh
# Remove farplug from this machine, whatever is installed: the server (Linux),
# the client with its agent and tray icon (Linux, macOS), or the client on
# Windows. Only the parts that are present are touched, so the same command
# works on a server, on a client, and on a machine that has both.
#
#   curl -fsSL .../install/uninstall.sh | sh
#
# Devices are given back to this machine (server) or detached (client) first.
# Config and remembered servers/devices are kept unless you pass --purge:
#
#   curl -fsSL .../install/uninstall.sh | sh -s -- --purge
#
# On Windows without Git Bash, use install/uninstall.ps1 from PowerShell
# instead. The installers' own --uninstall flags still work.
set -eu

REPO="${FARPLUG_REPO:-YakupOguzhanKaya/farplug}"
PREFIX="${PREFIX:-/usr/local}"
CONFDIR="${CONFDIR:-/etc/farplug}"

PURGE=0
for arg in "$@"; do
    case "$arg" in
        --purge) PURGE=1 ;;
        *) echo "unknown option: $arg" >&2; exit 1 ;;
    esac
done

REMOVED=""
note() { REMOVED="$REMOVED $1"; }

fetch() {
    if [ -n "${GITHUB_TOKEN:-}" ]; then
        curl -fsSL -H "Authorization: Bearer $GITHUB_TOKEN" "$@"
    else
        curl -fsSL "$@"
    fi
}

as_root() {
    if [ -w "$PREFIX/bin" ]; then "$@"; else sudo "$@"; fi
}

have_systemd() { [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; }

# The unit is known to systemd, whether or not it is running.
unit_known() { systemctl cat "$1" >/dev/null 2>&1; }

uninstall_server() {
    if have_systemd && unit_known farplugd; then
        sudo systemctl disable --now farplugd 2>/dev/null || true
        note farplugd.service
    fi
    if [ -f /etc/systemd/system/farplugd.service ]; then
        sudo rm -f /etc/systemd/system/farplugd.service
        if have_systemd; then sudo systemctl daemon-reload; fi
    fi
    if [ -x "$PREFIX/bin/farplugd" ]; then
        # Stopping the server leaves devices bound to usbip-host on purpose;
        # give them back to this machine's own drivers. Interface symlinks
        # (busid:config) come and go with their device.
        for d in /sys/bus/usb/drivers/usbip-host/*-*; do
            [ -e "$d" ] || continue
            busid=$(basename "$d")
            case "$busid" in *:*) continue ;; esac
            sudo "$PREFIX/bin/farplugd" release "$busid" >/dev/null 2>&1 || true
        done
        as_root rm -f "$PREFIX/bin/farplugd"
        note farplugd
    fi
    if [ "$PURGE" = 1 ] && [ -d "$CONFDIR" ]; then
        sudo rm -rf "$CONFDIR"
    fi
}

uninstall_client_linux() {
    pkill -f 'farplug-gui --tray' 2>/dev/null || true
    if systemctl --user cat farplug-tray >/dev/null 2>&1; then
        systemctl --user disable farplug-tray 2>/dev/null || true
        systemctl --user daemon-reload 2>/dev/null || true
        note farplug-tray
    fi
    for f in /etc/systemd/user/farplug-tray.service \
        /usr/share/applications/farplug.desktop \
        /usr/share/icons/hicolor/scalable/apps/farplug.svg; do
        if [ -f "$f" ]; then sudo rm -f "$f"; note "$(basename "$f")"; fi
    done
    rm -f "$HOME/.config/autostart/farplug-tray.desktop"

    # Stopping the agent detaches every device it holds.
    if have_systemd && unit_known farplug-agent; then
        sudo systemctl disable --now farplug-agent 2>/dev/null || true
        note farplug-agent.service
    fi
    if [ -f /etc/systemd/system/farplug-agent.service ]; then
        sudo rm -f /etc/systemd/system/farplug-agent.service
        if have_systemd; then sudo systemctl daemon-reload; fi
    fi
    if ! have_systemd; then sudo pkill -TERM -f 'farplug agent' 2>/dev/null || true; fi

    for f in "$PREFIX/bin/farplug" "$PREFIX/bin/farplug-gui"; do
        if [ -e "$f" ] || [ -L "$f" ]; then as_root rm -f "$f"; note "$(basename "$f")"; fi
    done
    if [ "$PURGE" = 1 ]; then
        if [ -d /var/lib/farplug ]; then sudo rm -rf /var/lib/farplug; fi
        if getent group farplug >/dev/null 2>&1; then sudo groupdel farplug; fi
    fi
}

uninstall_macos() {
    if launchctl print "gui/$(id -u)/com.farplug.tray" >/dev/null 2>&1; then
        launchctl bootout "gui/$(id -u)/com.farplug.tray" 2>/dev/null || true
        note farplug-tray
    fi
    rm -f "$HOME/Library/LaunchAgents/com.farplug.tray.plist"
    # Stopping the agent detaches its devices. Versions before 0.3.6 ran it per user.
    sudo launchctl bootout system/com.farplug.agent 2>/dev/null || true
    sudo rm -f /Library/LaunchDaemons/com.farplug.agent.plist
    launchctl bootout "gui/$(id -u)/com.farplug.agent" 2>/dev/null || true
    rm -f "$HOME/Library/LaunchAgents/com.farplug.agent.plist"
    pkill -x farplug-gui 2>/dev/null || true
    for app in "$HOME/Applications/farplug.app" /Applications/farplug.app; do
        if [ -d "$app" ]; then
            rm -rf "$app" 2>/dev/null || sudo rm -rf "$app"
            note farplug.app
        fi
    done
    for f in "$PREFIX/bin/farplug" "$PREFIX/bin/farplug-gui"; do
        if [ -e "$f" ] || [ -L "$f" ]; then as_root rm -f "$f"; note "$(basename "$f")"; fi
    done
    if [ "$PURGE" = 1 ]; then
        sudo rm -rf "/Library/Application Support/farplug" /Library/Logs/farplug-agent.log /var/run/farplug
        rm -rf "$HOME/Library/Application Support/farplug" "$HOME/Library/Logs/farplug-agent.log" \
            "$HOME/Library/Logs/farplug-tray.log"
        if dscl . -read /Groups/farplug >/dev/null 2>&1; then sudo dseditgroup -o delete farplug; fi
    fi
}

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        # Git Bash and friends: the PowerShell uninstaller does the Windows work.
        PS1="$(mktemp -d)/uninstall.ps1"
        fetch -o "$PS1" "https://raw.githubusercontent.com/$REPO/${FARPLUG_BRANCH:-master}/install/uninstall.ps1"
        if [ "$PURGE" = 1 ]; then
            exec powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$PS1")" -Purge
        fi
        exec powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$PS1")"
        ;;
    Darwin)
        uninstall_macos
        if [ -z "$REMOVED" ]; then
            echo "nothing to remove: farplug is not installed here"
        elif [ "$PURGE" = 1 ]; then
            echo "removed:$REMOVED"
            echo "and the saved servers and devices"
        else
            echo "removed:$REMOVED"
            echo "kept the saved servers and devices (add --purge to delete them)"
        fi
        ;;
    Linux)
        uninstall_server
        uninstall_client_linux
        if [ -z "$REMOVED" ]; then
            echo "nothing to remove: farplug is not installed here"
        elif [ "$PURGE" = 1 ]; then
            echo "removed:$REMOVED"
            echo "and the server config, saved servers and devices"
        else
            echo "removed:$REMOVED"
            echo "kept the server config ($CONFDIR) and saved servers and devices"
            echo "(add --purge to delete them)"
        fi
        ;;
    *)
        echo "unsupported system: $(uname -s)" >&2
        exit 1
        ;;
esac
