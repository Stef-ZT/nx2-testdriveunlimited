# Build environment for nx2-testdriveunlimited: everything comes from public sources.
#  - devkitPro's devkitA64 image (compiler, libnx, switch-tools, ffmpeg/vorbis/mpg123 portlibs)
#  - the ounce devkit for the Switch 2 (libounce, OunceVK, libkaihen) from https://pkg.ouncebrew.org
#  - Debian's Python/capstone/LLVM/mingw-w64 headers for the translator (tools/)
#  - vkd3d 1.19 (shader translation, LGPL-2.1) with this port's patch, cross-built for the Switch 2
FROM docker.io/devkitpro/devkita64:20260219 AS devkit
ARG REPO=https://pkg.ouncebrew.org
ARG SIGNER=DFEAE7FA965D1E6C0D41D4D75DB9FDBFA4A4DE29
# OunceVK 20261123.1 (ZCULL, compressed render targets, NAK compiler work) on libounce 20261125 (the last libounce
# built with GCC 15, the compiler of this devkitA64 image); libkaihen 20261117.1
ARG PACKAGES="libounce-20261125-1 ouncevk-20261123.1-1 libkaihen-20261117.1-1"
RUN apt-get update && apt-get install -y --no-install-recommends curl ca-certificates && rm -rf /var/lib/apt/lists/*
RUN set -eu; cd /tmp; \
    curl -fsSL -o ounce.gpg "$REPO/ounce.gpg"; \
    dkp-pacman-key --add ounce.gpg; \
    dkp-pacman-key --lsign-key "$SIGNER"; \
    for f in $PACKAGES; do \
        curl -fsSL -o "$f-any.pkg.tar.zst" "$REPO/$f-any.pkg.tar.zst"; \
        curl -fsSL -o "$f-any.pkg.tar.zst.sig" "$REPO/$f-any.pkg.tar.zst.sig"; \
    done; \
    dkp-pacman -U --noconfirm --overwrite '/opt/devkitpro/libounce/*' --overwrite '/opt/devkitpro/portlibs/switch2/*' \
        --overwrite /opt/devkitpro/switch2vars.sh \
        $(for f in $PACKAGES; do printf '%s-any.pkg.tar.zst ' "$f"; done); \
    rm -f /tmp/*.pkg.tar.zst* /tmp/ounce.gpg

FROM docker.io/library/debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends \
      python3 python3-capstone python3-pefile llvm mingw-w64 make patch xz-utils curl ca-certificates git \
      autoconf automake libtool pkg-config bison flex libjson-perl && \
    rm -rf /var/lib/apt/lists/*
COPY --from=devkit /opt/devkitpro /opt/devkitpro
ENV DEVKITPRO=/opt/devkitpro
ENV PATH=/opt/devkitpro/devkitA64/bin:/opt/devkitpro/tools/bin:$PATH

ARG VKD3D_SHA256=034613605baab8ba84674f8d272cf22b5e86bc6bc03fc5728ef9bce07308baa6
ARG SPIRV_HEADERS=fb1379425b16e58dcbdda7be0f8604a7f5cdce78
COPY third_party/vkd3d-1.19-tdu.patch /opt/
RUN set -eu; cd /opt; \
    curl -fsSL -o vkd3d.tar.xz https://dl.winehq.org/vkd3d/source/vkd3d-1.19.tar.xz; \
    echo "$VKD3D_SHA256  vkd3d.tar.xz" | sha256sum -c -; \
    tar xf vkd3d.tar.xz && rm vkd3d.tar.xz; \
    patch -p0 < vkd3d-1.19-tdu.patch; \
    git init -q SPIRV-Headers && cd SPIRV-Headers && \
    git fetch -q --depth 1 https://github.com/KhronosGroup/SPIRV-Headers.git "$SPIRV_HEADERS" && git checkout -q FETCH_HEAD; \
    mkdir /opt/vkd3d-switch2 && cd /opt/vkd3d-switch2; \
    ../vkd3d-1.19/configure --host=aarch64-none-elf --disable-shared --enable-static --disable-tests \
        --disable-doxygen-doc --without-ncurses --without-xcb --without-opengl --without-spirv-tools \
        ac_cv_lib_soname_vulkan=libvulkan.so ac_cv_lib_soname_vulkan_1=libvulkan.so \
        AR=aarch64-none-elf-gcc-ar RANLIB=aarch64-none-elf-gcc-ranlib NM=aarch64-none-elf-gcc-nm \
        "CPPFLAGS=-D__SWITCH__ -D__SWITCH2__ -I/opt/devkitpro/portlibs/switch2/include -I/opt/devkitpro/portlibs/switch/include -isystem /opt/devkitpro/libounce/include -I/opt/SPIRV-Headers/include" \
        "CFLAGS=-mcpu=cortex-a78c+crypto -mtp=soft -fPIC -ftls-model=local-exec -O2 -ffunction-sections -fdata-sections -fPIE -w" \
        > /dev/null; \
    make include/private/spirv_grammar.h include/private/vkd3d_version.h libs/vkd3d-shader/hlsl.tab.h libs/vkd3d-shader/preproc.tab.h > /dev/null; \
    make -j"$(nproc)" libvkd3d-shader.la > /dev/null; \
    ls -la .libs/libvkd3d-shader.a
ENV VKD3D=/opt/vkd3d-switch2 VKD3D_INC=/opt/vkd3d-1.19/include
WORKDIR /work
