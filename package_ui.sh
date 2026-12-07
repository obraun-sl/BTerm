#!/bin/bash
# Builds BTermUI as a desktop AppImage (x86_64).
#
#   ./package_ui.sh
#
# The build happens in an Ubuntu 20.04 container, so the result runs on
# Ubuntu 20.04 and newer (glibc 2.31) without installing Qt on the machine.
# Only the UI is packaged; the agent ships as a .run (see package_agent.sh).
#
# Prerequisites: docker (sudo apt-get install docker.io, then add yourself to
# the docker group).
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
APP_NAME="BTermUI"
APP_VERSION=$(sed -n 's/^project(BTerm VERSION \([0-9.]*\).*/\1/p' "${SCRIPT_DIR}/CMakeLists.txt")
if [[ -z "$APP_VERSION" ]]; then
    echo "ERROR: could not read the version from CMakeLists.txt" >&2
    exit 1
fi
UBUNTU_VERSION="20.04"
IMAGE_NAME="bterm-ui-builder"
OUTPUT_NAME="BTermUI-${APP_VERSION}-x86_64.AppImage"
HOST_UID="$(id -u)"
HOST_GID="$(id -g)"

if ! command -v docker &>/dev/null; then
    echo "ERROR: Docker is required. Install it with:"
    echo "  sudo apt-get install docker.io && sudo usermod -aG docker \$USER"
    echo "  (then log out and back in so the group takes effect)"
    exit 1
fi

# ---------------------------------------------------------------------------
# 1. Builder image: Qt 5 with QtBluetooth, plus the AppImage tooling.
#    Cached after the first run.
# ---------------------------------------------------------------------------
echo "==> Building the Docker image (${IMAGE_NAME} / Ubuntu ${UBUNTU_VERSION})..."
docker build -t "${IMAGE_NAME}" - << 'DOCKERFILE'
FROM ubuntu:20.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y \
        build-essential cmake pkg-config \
        qtbase5-dev qtbase5-dev-tools qtconnectivity5-dev libqt5bluetooth5-bin \
        libssl-dev libgl1-mesa-dev \
        wget file binutils \
        libglib2.0-0 libdbus-1-3 libfontconfig1 libfreetype6 \
    && rm -rf /var/lib/apt/lists/*

# linuxdeployqt pulls in Qt and its plugins; appimagetool turns the AppDir
# into the single file. Both are AppImages themselves, and
# APPIMAGE_EXTRACT_AND_RUN lets them work in a container with no FUSE.
RUN wget -q -O /usr/local/bin/linuxdeployqt \
        "https://github.com/probonopd/linuxdeployqt/releases/download/continuous/linuxdeployqt-continuous-x86_64.AppImage" \
    && chmod +x /usr/local/bin/linuxdeployqt
RUN wget -q -O /usr/local/bin/appimagetool \
        "https://github.com/AppImage/AppImageKit/releases/download/continuous/appimagetool-x86_64.AppImage" \
    && chmod +x /usr/local/bin/appimagetool
DOCKERFILE

# ---------------------------------------------------------------------------
# 2. The inner script, written to a temp file so there is no quoting puzzle:
#    unescaped variables are expanded here, escaped ones inside the container.
# ---------------------------------------------------------------------------
BUILD_SCRIPT="$(mktemp /tmp/bterm_appimage_XXXXX.sh)"
trap 'rm -f "$BUILD_SCRIPT"' EXIT

cat > "$BUILD_SCRIPT" << INNERSCRIPT
#!/bin/bash
set -e

APP_NAME="${APP_NAME}"
APP_DIR="/src/build_appimage/\${APP_NAME}.AppDir"
ICON_PNG="/src/ui/resources/bterm.png"
DESKTOP_FILE="\${APP_DIR}/usr/share/applications/\${APP_NAME}.desktop"

echo "==> Compiling \${APP_NAME} (Release)..."
rm -rf /src/build_appimage
cmake -S /src -B /src/build_appimage -DCMAKE_BUILD_TYPE=Release \\
      -DBTERM_BUILD_AGENT=OFF -DBTERM_BUILD_UI=ON
cmake --build /src/build_appimage -j\$(nproc)

BINARY="/src/build_appimage/ui/\${APP_NAME}"
if [ ! -f "\${BINARY}" ]; then
    echo "ERROR: \${BINARY} not found after the build." >&2
    exit 1
fi

echo "--- glibc versions the binary needs ---"
objdump -T "\${BINARY}" 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -3 || true

echo "==> Building the AppDir..."
mkdir -p "\${APP_DIR}/usr/bin" \\
         "\${APP_DIR}/usr/share/applications" \\
         "\${APP_DIR}/usr/share/icons/hicolor/256x256/apps"
cp "\${BINARY}" "\${APP_DIR}/usr/bin/"
chmod +x "\${APP_DIR}/usr/bin/\${APP_NAME}"

cat > "\${DESKTOP_FILE}" << 'EOF'
[Desktop Entry]
Type=Application
Name=BTerm
GenericName=Bluetooth terminal
Comment=Get a shell on an aarch64 Linux device over Bluetooth
Exec=BTermUI
Icon=BTermUI
Categories=System;TerminalEmulator;
Terminal=false
EOF

cp "\${ICON_PNG}" "\${APP_DIR}/usr/share/icons/hicolor/256x256/apps/\${APP_NAME}.png"
cp "\${ICON_PNG}" "\${APP_DIR}/\${APP_NAME}.png"

echo "==> Bundling Qt with linuxdeployqt..."
export APPIMAGE_EXTRACT_AND_RUN=1
# The offscreen platform plugin is bundled on purpose: without it the finished
# AppImage cannot be started on a machine with no display, which is the only
# way to smoke-test the bundle in CI or over SSH.
linuxdeployqt "\${DESKTOP_FILE}" -bundle-non-qt-libs -no-translations \\
              -extra-plugins=platforms/libqoffscreen.so

# Qt does not read SDP service records itself: it runs a helper binary,
# sdpscanner, shipped separately in libqt5bluetooth5-bin. Being an executable
# and not a library, linuxdeployqt never sees it, and without it every service
# query fails - the box list then shows every device as unreachable while
# connecting to a box still works, because that path uses BlueZ's cached
# records instead. Qt looks for it in QLibraryInfo::BinariesPath, which qt.conf
# pins to usr/bin inside the bundle.
SDPSCANNER="\$(ls /usr/lib/*/qt5/bin/sdpscanner 2>/dev/null | head -1)"
if [ -z "\${SDPSCANNER}" ]; then
    echo "ERROR: sdpscanner is missing from the builder image." >&2
    exit 1
fi
cp "\${SDPSCANNER}" "\${APP_DIR}/usr/bin/"
mkdir -p "\${APP_DIR}/usr/libexec"
cp "\${SDPSCANNER}" "\${APP_DIR}/usr/libexec/"
# sdpscanner links libbluetooth directly; no Qt library does, so linuxdeployqt
# had no reason to bring it along.
cp /usr/lib/x86_64-linux-gnu/libbluetooth.so.3* "\${APP_DIR}/usr/lib/"
# The session encryption needs libcrypto 1.1 from this 20.04 image; newer hosts
# only have libcrypto 3, so it must travel inside the bundle.
if ! ls "\${APP_DIR}"/usr/lib/libcrypto.so.1.1 >/dev/null 2>&1; then
    cp /usr/lib/x86_64-linux-gnu/libcrypto.so.1.1 "\${APP_DIR}/usr/lib/"
fi
printf 'Binaries = bin\nLibraryExecutables = libexec\n' >> "\${APP_DIR}/usr/bin/qt.conf"

# The host's libstdc++ is always newer than the builder's and backward
# compatible, while the host's own libGL and xcb drivers are built against it;
# letting them resolve to a bundled older copy through LD_LIBRARY_PATH is what
# makes AppImages crash on recent distributions.
find "\${APP_DIR}/usr/lib" -name "libstdc++.so*" -delete 2>/dev/null || true
find "\${APP_DIR}/usr/lib" -name "libgcc_s.so*"  -delete 2>/dev/null || true

# BlueZ is reached over D-Bus and QtBluetooth is bundled, but the bus itself
# and its libraries belong to the host: bundling libdbus would make the app
# talk to the wrong bus implementation on some distributions.
find "\${APP_DIR}/usr/lib" -name "libdbus-1.so*" -delete 2>/dev/null || true

# linuxdeployqt leaves AppRun as a symlink to the binary, and writing through
# a symlink would overwrite the binary itself.
rm -f "\${APP_DIR}/AppRun"
cat > "\${APP_DIR}/AppRun" << 'APPRUN'
#!/bin/bash
# APPDIR is set by the AppImage runtime to the squashfs mount point.
export LD_LIBRARY_PATH="\${APPDIR}/usr/lib:\${APPDIR}/usr/lib/x86_64-linux-gnu:\${LD_LIBRARY_PATH}"
export QT_PLUGIN_PATH="\${APPDIR}/usr/plugins\${QT_PLUGIN_PATH:+:\${QT_PLUGIN_PATH}}"
exec "\${APPDIR}/usr/bin/BTermUI" "\$@"
APPRUN
chmod +x "\${APP_DIR}/AppRun"

echo "==> Packing the AppImage..."
rm -f "/src/${OUTPUT_NAME}"
appimagetool "\${APP_DIR}" "/src/${OUTPUT_NAME}"

# The container runs as root; hand the result back to the caller.
chown ${HOST_UID}:${HOST_GID} "/src/${OUTPUT_NAME}" 2>/dev/null || true
rm -rf /src/build_appimage
INNERSCRIPT

chmod +x "$BUILD_SCRIPT"

echo "==> Building and packaging inside the Ubuntu ${UBUNTU_VERSION} container..."
docker run --rm \
    -v "${SCRIPT_DIR}:/src:rw" \
    -v "${BUILD_SCRIPT}:/build.sh:ro" \
    -e APPIMAGE_EXTRACT_AND_RUN=1 \
    "${IMAGE_NAME}" \
    bash /build.sh

if [ ! -f "${SCRIPT_DIR}/${OUTPUT_NAME}" ]; then
    echo "ERROR: the AppImage is missing - check the log above." >&2
    exit 1
fi

echo ""
echo "Done: ${SCRIPT_DIR}/${OUTPUT_NAME}"
echo "Run it with:  ./${OUTPUT_NAME}"
