#!/bin/bash
# build_mesa.sh SYSROOT OUT [VERSION SHA256] - the open graphics driver (Mesa's Turnip) from Mesa's own release, without changes, for SteamVR and Steam's menus.
#   SYSROOT  folder with SteamOS' files (for example the mounted disk image); only read
#   OUT      folder for libvulkan_freedreno.so; on the headset it replaces /opt/q2gpu/lib/libvulkan_freedreno.so (keep the old one), then: q2picture restart
# Needs: gcc and g++ for aarch64, ninja, pkg-config, glslangValidator, wayland-scanner, bison, flex, and uv or python3-venv (meson comes from PyPI)
# To update Mesa: give the new version and the SHA256 from its release notes (docs.mesa3d.org/relnotes)
set -euo pipefail
[ -z "${MESA_TAR:-}" ] || MESA_TAR=$(readlink -f "$MESA_TAR")    # an archive that is already here
R=$(readlink -f "${1:?SYSROOT}"); mkdir -p "${2:?OUT}"; O=$(readlink -f "$2"); V=${3:-26.3.3}; SUM=${4:-36d5dd6f96244ceb3ab27e93cd20da63c8c57800151d032955d4d7adc81df025}
[ -e "$R/usr/lib/libc.so.6" ] && [ -e "$R/usr/include/xf86drm.h" ] || { echo "$R does not contain SteamOS' files"; exit 1; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; cd "$T"
if [ -n "${MESA_TAR:-}" ]; then cp "$MESA_TAR" m.tar.xz; else curl -fsSL --retry 5 -o m.tar.xz "https://archive.mesa3d.org/mesa-$V.tar.xz"; fi; echo "$SUM  m.tar.xz" | sha256sum -c -
mkdir src lib; tar xf m.tar.xz -C src --strip-components=1
if command -v uv >/dev/null; then uv venv -q venv; uv pip install -q -p venv/bin/python meson mako pyyaml packaging; else python3 -m venv venv; venv/bin/pip -q install meson mako pyyaml packaging; fi
export PATH=$T/venv/bin:$PATH
ln -s "$(aarch64-linux-gnu-gcc -print-file-name=libatomic.a)" lib/libatomic.a
cat > cross.ini <<I
[binaries]
c = ['aarch64-linux-gnu-gcc', '--sysroot=$R']
cpp = ['aarch64-linux-gnu-g++', '--sysroot=$R']
ar = 'aarch64-linux-gnu-ar'
strip = 'aarch64-linux-gnu-strip'
pkg-config = 'pkg-config'
[properties]
sys_root = '$R'
pkg_config_libdir = '$R/usr/lib/pkgconfig:$R/usr/share/pkgconfig'
needs_exe_wrapper = true
[built-in options]
c_args = ['-mcpu=cortex-a77+crypto']
cpp_args = ['-mcpu=cortex-a77+crypto']
c_link_args = ['-L$R/usr/lib', '-B$R/usr/lib', '-L$T/lib', '-static-libgcc']
cpp_link_args = ['-L$R/usr/lib', '-B$R/usr/lib', '-L$T/lib', '-static-libgcc', '-static-libstdc++']
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
I
meson setup b src --cross-file cross.ini --prefix=/opt/q2mesa --libdir=lib -Dbuildtype=release -Db_ndebug=true -Dvulkan-drivers=freedreno -Dfreedreno-kmds=msm \
  -Dgallium-drivers= -Dplatforms=x11,wayland -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled \
  -Dvalgrind=disabled -Dtools= -Dlibunwind=disabled -Dbuild-tests=false -Dvideo-codecs= -Dwerror=false > setup.log 2>&1 || { tail -20 setup.log; exit 1; }
ninja -C b > build.log 2>&1 || { tail -30 build.log; exit 1; }
aarch64-linux-gnu-strip -o "$O/libvulkan_freedreno.so" b/src/freedreno/vulkan/libvulkan_freedreno.so; ls -l "$O/libvulkan_freedreno.so"
