# Image to run tt-system-firmware CI tests.
# Includes python dependencies and base copy of repos

# Start from ci-base, which has every CI tool except the Zephyr SDK. The
# zephyr-build image adds the full SDK (all toolchains, ~2 GB compressed) as
# one layer, and a later "rm" cannot shrink a layer that is already pulled.
# Install only the toolchains this repository builds with instead.
ARG ZEP_CONTAINER=v0.29.1
FROM ghcr.io/zephyrproject-rtos/ci-base:${ZEP_CONTAINER} AS base

USER root

# Patch APT urls to use https, since the container can't connect via HTTP
RUN sed -i -e 's/http/https/g' /etc/apt/sources.list && \
    apt-get update

# Install dependencies for openocd. usbutils and xz-utils came with the
# zephyr-build image and are kept for the CI jobs.
RUN apt install -y libusb-1.0-0-dev usbutils xz-utils

# Start a new stage- the openocd build artifacts are not needed
# in the final stage
FROM base AS openocd_build

ARG OPENOCD_REV=riscv-and-arc-rtt-20250213
ARG OPENOCD_URL=https://github.com/danieldegrasse/openocd.git

# Clone openocd and build it
RUN git clone ${OPENOCD_URL} -b ${OPENOCD_REV} openocd && \
    cd openocd && \
    ./bootstrap && \
    ./configure --prefix=/opt/openocd && \
    make -j$(nproc) &&  \
    make install

# Start a new stage, and copy openocd build artifacts
FROM base
LABEL org.opencontainers.image.source=https://github.com/tenstorrent/tt-system-firmware

# Keep in sync with zephyr/SDK_VERSION
ARG ZSDK_VERSION=1.0.1
ENV ZSDK_VERSION=${ZSDK_VERSION}
ENV ZEPHYR_TOOLCHAIN_VARIANT=zephyr

# Zephyr SDK: the minimal SDK, the host tools (-h) and only the toolchains we
# use: arm (DMC, STM32), arc (BH SMC), riscv64 (Grendel). Add a toolchain here
# if a new board needs one. -c registers the SDK CMake package for root.
RUN mkdir -p /opt/toolchains && cd /opt/toolchains && \
    wget -q https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v${ZSDK_VERSION}/zephyr-sdk-${ZSDK_VERSION}_linux-$(uname -m)_minimal.tar.xz && \
    tar xf zephyr-sdk-${ZSDK_VERSION}_linux-$(uname -m)_minimal.tar.xz && \
    rm zephyr-sdk-${ZSDK_VERSION}_linux-$(uname -m)_minimal.tar.xz && \
    zephyr-sdk-${ZSDK_VERSION}/setup.sh -h -c \
        -t arm-zephyr-eabi -t arc-zephyr-elf -t riscv64-zephyr-elf && \
    cp -r /root/.cmake /home/user/.cmake && chown -R user:user /home/user/.cmake

COPY --from=openocd_build /opt/openocd/ /opt/toolchains/zephyr-sdk-$ZSDK_VERSION/sysroots/x86_64-pokysdk-linux/usr/

ENV ZEPHYR_BASE=/tt-zephyr/zephyr

ARG REPO_REV=main
ARG REPO_URL=https://github.com/tenstorrent/tt-system-firmware

# Clone the tt-system-firmware repo and install dependencies
RUN pip install west && \
    west init -m ${REPO_URL} --mr ${REPO_REV} /tt-zephyr && \
    cd /tt-zephyr/tt-system-firmware && \
    west update && \
    west packages pip --install && \
    pyocd pack install STM32G0B1CEUx STM32U375VEIx
