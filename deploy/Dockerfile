# Cross-builds BTermAgent for an aarch64 (arm64) Linux device. The build
# context is the repository root (see package_agent.sh); only the shared
# protocol and the agent sources are copied in.
#
# Ubuntu 22.04 arm64, e.g. JetPack 6 on a Jetson: the same glibc and the same
# Qt 5.15 as the device, so the binary runs there as is. The agent needs no
# GPU stack, only Qt5, BlueZ, PAM and OpenSSL. For a 20.04-based device
# (e.g. JetPack 5), build from ubuntu:20.04 instead.
FROM --platform=linux/arm64 ubuntu:22.04 AS builder

RUN apt-get update -y && \
    DEBIAN_FRONTEND=noninteractive apt-get install -y \
        cmake build-essential qtbase5-dev qtconnectivity5-dev libpam0g-dev libssl-dev && \
    rm -rf /var/lib/apt/lists/* && apt-get autoremove -y && apt-get clean

COPY ./CMakeLists.txt /home/BTerm/
COPY ./common/        /home/BTerm/common/
COPY ./agent/         /home/BTerm/agent/

WORKDIR /home/BTerm
RUN cmake -S . -B build -DBTERM_BUILD_UI=OFF -DCMAKE_BUILD_TYPE=Release && \
    cmake --build build -j"$(nproc)" && \
    mv build/agent/BTermAgent /
WORKDIR /
