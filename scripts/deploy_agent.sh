#!/bin/bash
# Builds BTermAgent on a device over SSH and installs it as a service.
#
#   scripts/deploy_agent.sh --host <device-address> [--user NAME] [--ask-password]
#                           [--deps] [--build-only] [--no-host-check]
#
# Uses your SSH key by default; sudo on the device then asks for its password
# on this terminal if it needs one. With --ask-password (or BTERM_SSH_PASSWORD
# set) the password is asked once and used for both SSH (through sshpass) and
# sudo. It never appears on a command line, here or on the device.
#
# The device's SSH host key is recorded on first contact and checked after
# that; after a reflash, drop the old one with ssh-keygen -R <device-address>.
# --no-host-check turns checking off - only on a network you trust, since the
# password could then go to anyone.
#
# The device needs build-essential, cmake, qtbase5-dev, qtconnectivity5-dev,
# libpam0g-dev and libssl-dev; --deps installs them.
set -euo pipefail

HOST=""
USER_NAME="" # empty: whatever ssh would use (~/.ssh/config, then the local name)
ASK_PASSWORD=0
INSTALL_DEPS=0
RUN_INSTALL=1
HOST_CHECK=1
REMOTE_DIR="BTerm" # relative to the remote home directory

usage() { sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --host)          HOST="${2:?--host needs a value}"; shift 2 ;;
        --user)          USER_NAME="${2:?--user needs a value}"; shift 2 ;;
        --ask-password)  ASK_PASSWORD=1; shift ;;
        --password)
            echo "--password was removed: it leaked the password to ps and the shell history." >&2
            echo "Use --ask-password, or set BTERM_SSH_PASSWORD." >&2
            exit 2 ;;
        --deps)          INSTALL_DEPS=1; shift ;;
        --build-only)    RUN_INSTALL=0; shift ;;
        --no-host-check) HOST_CHECK=0; shift ;;
        -h|--help)       usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "$HOST" ]]; then
    echo "--host is required" >&2
    exit 2
fi

PASSWORD="${BTERM_SSH_PASSWORD:-}"
if [[ $ASK_PASSWORD -eq 1 && -z "$PASSWORD" ]]; then
    read -r -s -p "Password for ${USER_NAME:+$USER_NAME@}$HOST: " PASSWORD
    echo
fi

here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

SSH_BASE=(ssh -o ConnectTimeout=10)
if [[ $HOST_CHECK -eq 1 ]]; then
    SSH_BASE+=(-o StrictHostKeyChecking=accept-new)
else
    echo "WARNING: SSH host key checking is off." >&2
    SSH_BASE+=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null)
fi

if [[ -n "$PASSWORD" ]]; then
    command -v sshpass >/dev/null || { echo "sshpass is needed for a password login" >&2; exit 1; }
    export SSHPASS="$PASSWORD" # sshpass -e reads it from the environment
    SSH=(sshpass -e "${SSH_BASE[@]}")
else
    SSH=("${SSH_BASE[@]}")
fi
RSH="${SSH[*]}"

target="${USER_NAME:+$USER_NAME@}$HOST"

# Runs a command as root on the device, from a directory relative to the
# remote home (sudo keeps the working directory but may reset HOME). With a
# password, sudo reads it from stdin (-S), fed by this side of the pipe;
# without one, a terminal is allocated so sudo can prompt. stdin is closed
# before the command runs: under NOPASSWD sudo never reads the password, and
# it must not be left for the command to read.
remote_sudo() {
    local directory="$1" command="$2"
    if [[ "$command" == *"'"* ]]; then
        echo "internal error: remote command must not contain a single quote" >&2
        exit 1
    fi
    if [[ -n "$PASSWORD" ]]; then
        printf '%s\n' "$PASSWORD" \
            | "${SSH[@]}" "$target" "cd $directory && sudo -S -p '' sh -c 'exec </dev/null; $command'"
    else
        "${SSH[@]}" -t "$target" "cd $directory && sudo sh -c '$command'"
    fi
}

echo ">>> Copying sources to $target:$REMOTE_DIR"
RSYNC_RSH="$RSH" rsync -a --delete \
    --exclude build --exclude 'build-*' --exclude .git \
    "$here/CMakeLists.txt" "$here/common" "$here/agent" "$target:$REMOTE_DIR/"

if [[ $INSTALL_DEPS -eq 1 ]]; then
    echo ">>> Installing build dependencies"
    remote_sudo . "apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y \
        build-essential cmake qtbase5-dev qtconnectivity5-dev libpam0g-dev libssl-dev"
fi

echo ">>> Building on the device"
"${SSH[@]}" "$target" "cd $REMOTE_DIR && cmake -S . -B build -DBTERM_BUILD_UI=OFF \
    -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build build -j\$(nproc)"

if [[ $RUN_INSTALL -eq 1 ]]; then
    echo ">>> Installing the service"
    remote_sudo "$REMOTE_DIR" "bash agent/install.sh"
fi

echo ">>> Done"
