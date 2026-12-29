#!/bin/bash
# Builds the x64 Linux devkit in Docker with Ubuntu 24.04, into the folder given as the first argument, on Linux or on
# an Apple computer. There Docker's translation of Intel programs cannot run the Intel versions of Hutch and Zig, so Bun
# runs the build and the ARM version of Zig compiles for Intel.
set -euo pipefail
target=${1:?Give the folder for the devkit.}
package=$(cd "$(dirname "$0")/.." && pwd)
name=electrobun-linux-build
case $(uname -m) in arm64 | aarch64) zig_host=arm64 ;; *) zig_host=x64 ;; esac

# Docker would compress the image, although it never leaves this computer.
docker build --quiet --output type=image,compression=uncompressed --platform linux/amd64 -t $name - <<'DOCKERFILE'
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
# The last two lines are what Chromium's library needs when the helper program is linked with it.
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \
  build-essential cmake pkg-config curl lbzip2 xz-utils unzip rsync ca-certificates \
  libgtk-3-dev libwebkit2gtk-4.1-dev libayatana-appindicator3-dev libpipewire-0.3-dev librsvg2-dev fuse libfuse2t64 \
  libnss3 libasound2t64 libgbm1 libcups2t64 libxcomposite1 libxdamage1 libxrandr2 libxkbcommon0 \
  libatk-bridge2.0-0t64
RUN curl -fsSL https://github.com/oven-sh/bun/releases/download/bun-v1.5.0/bun-linux-x64-baseline.zip -o /tmp/bun.zip \
  && unzip -q /tmp/bun.zip -d /tmp && mv /tmp/bun-linux-x64-baseline/bun /usr/local/bin/bun && rm -r /tmp/bun*
# Bun stands in for Node.js, and lbzip2, which uses every core, for the bzip2 that tar calls.
RUN ln -s bun /usr/local/bin/node && ln -s /usr/bin/lbzip2 /usr/local/bin/bzip2
DOCKERFILE

# The volume keeps the downloads for the next build.
docker run -d --rm --name $name --platform linux/amd64 -v $name:/work $name sleep infinity >/dev/null
trap 'docker rm -f $name >/dev/null' EXIT
docker exec $name find /work -mindepth 1 -maxdepth 1 ! -name vendors -exec rm -rf {} +
(cd "$package" && git ls-files -z --cached --others --exclude-standard | tar -c --null -T -) |
  docker exec -i $name tar -x -C /work
docker exec -w /work $name bash -euc "
  # Zig first compiles its own build program, by default with every optimization, which takes a minute and saves nothing.
  export ZIG_DEBUG_CMD=1 ELECTROBUN_ZIG_HOST=$zig_host
  bun build.ts --release --core-only --webview-only"
rm -rf "$target" && mkdir -p "$target"
docker exec $name tar -c -C /work/dist . | tar -x -C "$target"
