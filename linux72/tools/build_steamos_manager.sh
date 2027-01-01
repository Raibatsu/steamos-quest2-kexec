#!/bin/bash
# build_steamos_manager.sh <unpacked SteamOS folder> <output folder>
# Builds the steamos-manager that Steam's Performance tab talks to, for the headset (aarch64), from Valve's public source. The image's 26.4.1 tells Steam the old
# profile and GPU clock for ever ("Query CustomPlatformProfile value from root" fixed it). Rust goes into the output folder, nothing is installed on this PC.
# Put the results (steamos-manager, steamosctl) into the build's tools folder before the disk is made.
set -euo pipefail
R=$(realpath "$1"); O=$(realpath -m "$2"); REV=b82d00c; mkdir -p "$O"/{libs,pc}
export CARGO_HOME=$O/cargo RUSTUP_HOME=$O/rustup PATH=$O/cargo/bin:$PATH
[ -x "$CARGO_HOME/bin/cargo" ] || { curl -sSf --proto '=https' https://static.rust-lang.org/rustup/dist/x86_64-unknown-linux-gnu/rustup-init -o "$O/rustup-init"; chmod +x "$O/rustup-init"
  "$O/rustup-init" -y -q --no-modify-path --profile minimal -t aarch64-unknown-linux-gnu; }
[ -d "$O/src" ] || git clone -q https://gitlab.steamos.cloud/holo/steamos-manager.git "$O/src"
git -C "$O/src" checkout -q "$REV"
for l in speechd gio-2.0 gobject-2.0 glib-2.0 udev gmodule-2.0; do ln -sfn "$R/usr/lib/lib$l.so" "$O/libs/"; done
for p in "$R"/usr/{lib,share}/pkgconfig/*.pc; do sed "s#^prefix=.*#prefix=$R/usr#; s#-L[^ ]*##g; s#^libdir=.*#libdir=$O/libs#" "$p" > "$O/pc/${p##*/}"; done
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=aarch64-linux-gnu-gcc PKG_CONFIG_ALLOW_CROSS=1 PKG_CONFIG_LIBDIR=$O/pc BINDGEN_EXTRA_CLANG_ARGS="--sysroot=$R"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_RUSTFLAGS="-L $O/libs -C link-arg=-Wl,-rpath-link,$R/usr/lib -C link-arg=-Wl,--allow-shlib-undefined"
cd "$O/src"; nice cargo build -j "${JOBS:-4}" --locked --release --target aarch64-unknown-linux-gnu --config 'profile.release.lto="thin"'
cp target/aarch64-unknown-linux-gnu/release/{steamos-manager,steamosctl} "$O/"; ls -l "$O"/steamos*
