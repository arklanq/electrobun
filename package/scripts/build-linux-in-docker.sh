#!/bin/bash
# Builds the x64 Linux devkit in Docker with Ubuntu 24.04, into the folder given as the first argument, on Linux or on
# an Apple computer. There Docker's translation of Intel programs cannot run the Intel versions of Hutch and Zig, so Bun
# runs the build and the ARM version of Zig compiles for Intel.
set -euo pipefail
target=${1:?Give the folder for the devkit.}
package=$(cd "$(dirname "$0")/.." && pwd)
name=electrobun-linux-build
case $(uname -m) in arm64 | aarch64) zig_host=aarch64 ;; *) zig_host=x86_64 ;; esac
zig=$(sed -n 's/^export const ZIG_VERSION = "\(.*\)";/\1/p' "$package/src/shared/build-dependencies.ts")

docker build --quiet --platform linux/amd64 -t $name - <<'DOCKERFILE'
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
# The last two lines are what Chromium's library needs when the helper program is linked with it.
RUN apt-get update -qq && apt-get install -y -qq build-essential cmake pkg-config curl bzip2 xz-utils unzip rsync \
  ca-certificates nodejs npm libgtk-3-dev libwebkit2gtk-4.1-dev libayatana-appindicator3-dev libpipewire-0.3-dev \
  librsvg2-dev fuse libfuse2t64 \
  libnss3 libasound2t64 libgbm1 libcups2t64 libxcomposite1 libxdamage1 libxrandr2 libxkbcommon0 \
  libatk-bridge2.0-0t64
RUN curl -fsSL https://github.com/oven-sh/bun/releases/download/bun-v1.5.0/bun-linux-x64-baseline.zip -o /tmp/bun.zip \
  && unzip -q /tmp/bun.zip -d /tmp && mv /tmp/bun-linux-x64-baseline/bun /usr/local/bin/bun && rm -r /tmp/bun*
DOCKERFILE

# The volume keeps the downloads for the next build.
docker run -d --rm --name $name --platform linux/amd64 -v $name:/work $name sleep infinity >/dev/null
trap 'docker rm -f $name >/dev/null' EXIT
docker exec $name find /work -mindepth 1 -maxdepth 1 ! -name vendors -exec rm -rf {} +
(cd "$package" && git ls-files -z --cached --others --exclude-standard | tar -c --null -T -) |
  docker exec -i $name tar -x -C /work
docker exec -w /work $name bash -euc "
  if [ ! -x vendors/zig/zig ]; then
    mkdir -p vendors/zig
    curl -fsSL https://ziglang.org/download/$zig/zig-$zig_host-linux-$zig.tar.xz | tar -xJ --strip-components=1 -C vendors/zig
  fi
  bun build.ts --release --core-only
  # Chromium's library comes with its symbols, 200 MB that nothing needs at run time.
  strip --strip-unneeded dist/cef/libcef.so"
rm -rf "$target" && mkdir -p "$target"
docker exec $name tar -c -C /work/dist . | tar -x -C "$target"
