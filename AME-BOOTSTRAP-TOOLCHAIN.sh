#!/bin/sh
# Rebuild the toolchain after a sandbox recycle (apt + /usr/local do not
# survive; the workspace does). Run with sudo for the install steps.
set -e
sudo apt-get update -qq
sudo apt-get install -y -qq cmake ninja-build pkg-config \
    libegl-dev libgl-dev libgles-dev libgl1-mesa-dri \
    libopusfile-dev libfyaml-dev libfreetype-dev clang-19
if ! pkg-config --exists sdl3; then
    cd /tmp
    [ -d sdl3-src ] || git clone --quiet --depth 1 -b release-3.2.x \
        https://github.com/libsdl-org/SDL.git sdl3-src
    cmake -S /tmp/sdl3-src -B /tmp/sdl3-build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DSDL_TEST_LIBRARY=OFF \
        -DSDL_EXAMPLES=OFF -DSDL_STATIC=ON -DSDL_UNIX_CONSOLE_BUILD=ON
    ninja -C /tmp/sdl3-build -j"$(nproc)"
    sudo ninja -C /tmp/sdl3-build install
fi
echo "toolchain ready: $(clang-19 --version | head -1), sdl3 $(pkg-config --modversion sdl3)"
