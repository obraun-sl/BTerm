#!/bin/bash
# Builds the BTermAgent installer for aarch64 (arm64) Linux devices: a
# self-extracting .run that installs the Qt/BlueZ/OpenSSL runtime first, then
# the agent itself.
#
#   ./package_agent.sh                            cross-build in Docker, then package
#   ./package_agent.sh --binary path/to/BTermAgent
#                                                 package a binary built elsewhere,
#                                                 for instance by
#                                                 scripts/deploy_agent.sh on a real
#                                                 device, or a CI artifact
#
# A .run rather than a .deb because the agent pulls in a good part of the Qt
# runtime: the installer can install those packages, report exactly what is
# missing when it cannot, and still succeed offline on a device that already has
# them - where `dpkg -i` would simply refuse.
#
# On x86_64 the Docker route needs qemu-user-static registered with binfmt;
# the script registers it when it is missing.
#
# CI-safe: no sudo when CI is set (GitLab CI and GitHub Actions both set it),
# and any failed step fails the script so a broken build cannot leave the job
# green with no installer.
set -e

SUDO_CMD=
if [[ -z ${CI:-} ]]; then
    SUDO_CMD=sudo
fi

PREBUILT=
while [[ $# -gt 0 ]]; do
    case "$1" in
        --binary) PREBUILT="$2"; shift 2 ;;
        -h|--help) sed -n '2,23p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$here"

APP_VERSION=$(sed -n 's/^project(BTerm VERSION \([0-9.]*\).*/\1/p' ./CMakeLists.txt)
[[ -n "$APP_VERSION" ]] || { echo "cannot read the version from CMakeLists.txt" >&2; exit 1; }
INSTALLER="$here/bterm-agent-${APP_VERSION}-arm64.run"

STAGE_DIR="$(mktemp -d)"
trap 'rm -rf "$STAGE_DIR"' EXIT

# --- the agent binary -------------------------------------------------------
if [[ -n "$PREBUILT" ]]; then
    [[ -x "$PREBUILT" ]] || { echo "no such binary: $PREBUILT" >&2; exit 1; }
    file -b "$PREBUILT" | grep -q aarch64 \
        || echo "WARNING: $PREBUILT does not look like an aarch64 binary"
    echo "==> Packaging prebuilt $PREBUILT"
    install -m 0755 "$PREBUILT" "$STAGE_DIR/BTermAgent"
else
    if [[ "$(uname -m)" == "x86_64" && ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]]; then
        # Only when aarch64 emulation is not already registered: on a developer
        # machine that is usually the case, and asking for sudo every build is
        # both annoying and impossible in some setups.
        echo "==> Registering qemu-aarch64 for the cross-build..."
        $SUDO_CMD env DEBIAN_FRONTEND=noninteractive apt-get install -y \
            qemu binfmt-support qemu-user-static
        docker run --rm --privileged multiarch/qemu-user-static --reset -p yes
    fi

    echo "==> Building BTermAgent for arm64 (version ${APP_VERSION})..."
    docker rmi -f btermagent-build:latest >/dev/null 2>&1 || true
    DOCKER_BUILDKIT=1 docker build -t btermagent-build --network host \
        --file deploy/Dockerfile .
    container_id=$(docker create btermagent-build)
    docker cp "$container_id":/BTermAgent "$STAGE_DIR/BTermAgent"
    docker rm -f "$container_id" >/dev/null 2>&1 || true
    chmod 0755 "$STAGE_DIR/BTermAgent"
fi

# The OpenSSL runtime package follows what the binary was linked against:
# libssl3 on Ubuntu 22.04 (JetPack 6), libssl1.1 on 20.04 (JetPack 5).
SSL_PACKAGE=libssl3
if command -v readelf >/dev/null; then
    case "$(readelf -d "$STAGE_DIR/BTermAgent" | grep -o 'libcrypto\.so\.[0-9.]*' | head -1)" in
        libcrypto.so.3)   SSL_PACKAGE=libssl3 ;;
        libcrypto.so.1.1) SSL_PACKAGE=libssl1.1 ;;
        *) echo "WARNING: cannot tell which libcrypto BTermAgent needs, assuming libssl3" ;;
    esac
else
    echo "WARNING: readelf not found, assuming the binary needs libssl3"
fi

# The unit and the PAM stack are the files install.sh uses, so there is one
# source of truth and the two installation routes cannot drift apart.
install -m 0644 ./agent/packaging/bterm-agent.service "$STAGE_DIR/"
install -m 0644 ./agent/packaging/bterm               "$STAGE_DIR/"
echo "$APP_VERSION" > "$STAGE_DIR/VERSION"

# ---------------------------------------------------------------------------
# The installer: a shell header, then a tar.gz appended after the marker.
# ---------------------------------------------------------------------------
cat > "$INSTALLER" << 'INSTALLER_HEADER'
#!/bin/bash
# Self-extracting installer for BTermAgent - a login shell over Bluetooth.
#
#   sudo ./bterm-agent-<version>-arm64.run              install or upgrade
#   sudo ./bterm-agent-<version>-arm64.run --fresh      also replace an edited
#                                                       unit or PAM file
#   sudo ./bterm-agent-<version>-arm64.run --uninstall  keeps the host key
#   sudo ./bterm-agent-<version>-arm64.run --purge      removes it too
set -e

BIN_PATH="/usr/sbin/BTermAgent"
UNIT_PATH="/etc/systemd/system/bterm-agent.service"
PAM_PATH="/etc/pam.d/bterm"
STATE_DIR="/var/lib/bterm"
RUNTIME_PACKAGES="libqt5core5a libqt5bluetooth5 libqt5dbus5 libqt5network5 libpam0g bluez @SSL_PACKAGE@"

if [ "$(id -u)" -ne 0 ]; then
    echo "This installer needs root privileges, re-running with sudo..."
    exec sudo "$0" "$@"
fi

uninstall() {
    echo ">> Removing BTermAgent"
    systemctl stop bterm-agent 2>/dev/null || true
    systemctl disable bterm-agent 2>/dev/null || true
    rm -f "$BIN_PATH" "$UNIT_PATH" "$PAM_PATH"
    systemctl daemon-reload 2>/dev/null || true
    if [ "$1" = purge ]; then
        rm -rf "$STATE_DIR"
        echo ">> Removed the host key: clients that knew this device will warn that"
        echo "   its identity changed if the agent is installed again."
    elif [ -d "$STATE_DIR" ]; then
        echo ">> Kept the host key in $STATE_DIR, so a reinstall keeps the same"
        echo "   identity. --purge removes it."
    fi
    echo ">> Done. The Qt, BlueZ and OpenSSL packages were left installed."
    exit 0
}

case "$1" in
    --uninstall|-u) uninstall keep ;;
    --purge)        uninstall purge ;;
esac

FRESH=0
[ "$1" = "--fresh" ] && FRESH=1

# --- the device must be the right architecture -----------------------------
if [ "$(uname -m)" != "aarch64" ]; then
    echo "ERROR: this installer carries an aarch64 binary, but this machine is $(uname -m)." >&2
    exit 1
fi

# --- runtime dependencies ---------------------------------------------------
# Checked before anything is touched, and apt is only called for what is
# actually missing: a device with the runtime already in place then installs with
# no network at all, which is exactly the situation BTerm exists for.
missing=""
for pkg in $RUNTIME_PACKAGES; do
    if ! dpkg-query -W -f='${Status}' "$pkg" 2>/dev/null | grep -q "install ok installed"; then
        missing="$missing $pkg"
    fi
done

if [ -n "$missing" ]; then
    echo ">> Installing the runtime:$missing"
    apt-get update -qq 2>/dev/null || true
    if ! DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends $missing; then
        echo "" >&2
        echo "ERROR: could not install:$missing" >&2
        echo "       The agent cannot start without them. If this device has no" >&2
        echo "       network yet, install them from a local mirror or a USB" >&2
        echo "       copy of the .deb files, then run this installer again." >&2
        exit 1
    fi
else
    echo ">> Runtime already present, nothing to install from apt"
fi

# --- extract the payload ----------------------------------------------------
ARCHIVE_LINE=$(awk '/^__PAYLOAD_BELOW__$/{print NR + 1; exit 0;}' "$0")
TMP_EXTRACT="$(mktemp -d)"
trap 'rm -rf "$TMP_EXTRACT"' EXIT
tail -n +"$ARCHIVE_LINE" "$0" | tar xz -C "$TMP_EXTRACT"
VERSION="$(cat "$TMP_EXTRACT/VERSION" 2>/dev/null || echo unknown)"

# --- stop the old one, including installs made by hand before the packaging --
systemctl stop bterm-agent 2>/dev/null || true
rm -f /usr/local/bin/BTermAgent /lib/systemd/system/bterm-agent.service

echo ">> Installing BTermAgent ${VERSION}"
install -m 0755 "$TMP_EXTRACT/BTermAgent" "$BIN_PATH"

# The unit doubles as the configuration file - agent options live on its
# ExecStart line - so an edited one is kept, the way dpkg treats a conffile.
install_config() {
    src="$1"; dest="$2"; label="$3"
    if [ -f "$dest" ] && [ "$FRESH" -eq 0 ] && ! cmp -s "$src" "$dest"; then
        install -m 0644 "$src" "$dest.new"
        echo ">> Kept your edited $label; the new one is at $dest.new"
    else
        install -m 0644 "$src" "$dest"
    fi
}
install_config "$TMP_EXTRACT/bterm-agent.service" "$UNIT_PATH" "unit file"
install_config "$TMP_EXTRACT/bterm"               "$PAM_PATH"  "PAM stack"

# --- Bluetooth and the service ---------------------------------------------
systemctl enable bluetooth >/dev/null 2>&1 || true
systemctl start bluetooth  >/dev/null 2>&1 || true

# Proof that the runtime really is complete: a missing library shows up here
# rather than as a service that quietly fails to come back after a reboot.
if ! "$BIN_PATH" --version >/dev/null 2>&1; then
    echo "ERROR: $BIN_PATH does not run on this device - a shared library is missing:" >&2
    ldd "$BIN_PATH" 2>/dev/null | grep -i "not found" >&2 || true
    exit 1
fi

# The host key - the device's identity for clients - is created before the
# service starts, so the fingerprint printed below is the one it will present.
# An edited unit may point the agent at another key file.
KEY_ARGS=""
key_path="$(sed -n 's/^ExecStart=.*--host-key[= ]\([^ ]*\).*/\1/p' "$UNIT_PATH" | head -1)"
[ -n "$key_path" ] && KEY_ARGS="--host-key $key_path"
if ! FINGERPRINT="$("$BIN_PATH" --fingerprint $KEY_ARGS)"; then
    echo "ERROR: could not create or read the host key." >&2
    exit 1
fi

systemctl daemon-reload
systemctl enable bterm-agent >/dev/null 2>&1 || true
systemctl restart bterm-agent

sleep 1
if ! systemctl is-active --quiet bterm-agent; then
    echo "ERROR: the service did not start. Last lines of its log:" >&2
    journalctl -u bterm-agent -n 20 --no-pager >&2 || true
    exit 1
fi

alias_name="$(hciconfig -a 2>/dev/null | sed -n 's/^\s*Name: .\(.*\).$/\1/p' | head -1)"
echo ""
echo ">> BTermAgent ${VERSION} is running."
echo "   Binary : $BIN_PATH"
echo "   Unit   : $UNIT_PATH   (agent options live on the ExecStart line)"
echo "   PAM    : $PAM_PATH"
[ -n "$alias_name" ] && echo "   Reachable over Bluetooth as \"$alias_name\""
echo ""
echo "   Host key fingerprint (clients show it on their first connection):"
echo "       $FINGERPRINT"
echo "   Check that BTerm shows exactly this before you sign in."
exit 0

__PAYLOAD_BELOW__
INSTALLER_HEADER

sed -i "s/@SSL_PACKAGE@/$SSL_PACKAGE/" "$INSTALLER"
tar czf - -C "$STAGE_DIR" . >> "$INSTALLER"
chmod +x "$INSTALLER"

echo
echo "Done: $INSTALLER"
echo "Install on the device with:  sudo ./$(basename "$INSTALLER")"
