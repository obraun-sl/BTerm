#!/bin/bash
# Installs BTermAgent on this machine. Run it as root on the device.
#
#   sudo ./install.sh [--fresh] [path/to/BTermAgent]
#
# Without a path it looks for the binary next to this script and in the usual
# build directories. An edited unit or PAM file is kept (the new one is put
# next to it as .new) unless --fresh is given.
set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "This script must run as root (the agent authenticates users and starts their shell)." >&2
    exit 1
fi

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fresh=0
binary=""
for arg in "$@"; do
    case "$arg" in
        --fresh) fresh=1 ;;
        -*) echo "unknown option: $arg" >&2; exit 2 ;;
        *) binary="$arg" ;;
    esac
done

if [[ -z "$binary" ]]; then
    for candidate in \
        "$here/BTermAgent" \
        "$here/../build/agent/BTermAgent" \
        "$here/../build/BTermAgent"
    do
        if [[ -x "$candidate" ]]; then binary="$candidate"; break; fi
    done
fi

if [[ ! -x "${binary:-}" ]]; then
    echo "BTermAgent binary not found. Build it first:" >&2
    echo "  cmake -S . -B build -DBTERM_BUILD_UI=OFF && cmake --build build -j" >&2
    exit 1
fi

echo "Installing $(basename "$binary") from $binary"
# Same layout as the .run installer (see package_agent.sh), so a device installed
# either way behaves identically and switching between them leaves no duplicates.
unit=/etc/systemd/system/bterm-agent.service

# The unit doubles as the configuration file - agent options live on its
# ExecStart line - so an edited one is kept, the way dpkg treats a conffile.
install_config() {
    local src="$1" dest="$2" label="$3"
    if [[ -f "$dest" && $fresh -eq 0 ]] && ! cmp -s "$src" "$dest"; then
        install -m 0644 "$src" "$dest.new"
        echo "Kept your edited $label; the new one is at $dest.new"
    else
        install -m 0644 "$src" "$dest"
    fi
}

install -m 0755 "$binary" /usr/sbin/BTermAgent
install_config "$here/packaging/bterm" /etc/pam.d/bterm "PAM stack"
install_config "$here/packaging/bterm-agent.service" "$unit" "unit file"
rm -f /usr/local/bin/BTermAgent /lib/systemd/system/bterm-agent.service

# The host key - the device's identity for clients - is created before the
# service starts, so the fingerprint printed at the end is the one it presents.
key_args=()
key_path="$(sed -n 's/^ExecStart=.*--host-key[= ]\([^ ]*\).*/\1/p' "$unit" | head -1)"
[[ -n "$key_path" ]] && key_args=(--host-key "$key_path")
fingerprint="$(/usr/sbin/BTermAgent --fingerprint "${key_args[@]}")"

# The agent needs Bluetooth up at boot; on a freshly flashed device it may be off.
if ! systemctl is-enabled --quiet bluetooth; then
    systemctl enable bluetooth || true
fi
systemctl start bluetooth || true

systemctl daemon-reload
systemctl enable bterm-agent.service
# restart, not "enable --now": on an upgrade the old binary would keep running.
systemctl restart bterm-agent.service
sleep 2

echo
systemctl --no-pager --lines=12 status bterm-agent.service || true
echo
echo "Done. The device now advertises itself over Bluetooth:"
hciconfig 2>/dev/null | sed -n '1,4p' || true
echo
echo "Host key fingerprint (clients show it on their first connection):"
echo "    $fingerprint"
echo "Check that BTerm shows exactly this before you sign in."
echo "Print it again any time with: sudo BTermAgent --fingerprint"
