#!/bin/bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
project_root=$PWD
target_arch=${1:-amd64}
case "$target_arch" in
    amd64|arm64) ;;
    *) echo "Usage: bash build.sh [amd64|arm64]" >&2; exit 1 ;;
esac
builder_image="babeld-builder:debian13-$target_arch"
mkdir -p dist
docker build --platform "linux/$target_arch" -t "$builder_image" - <<'DOCKERFILE'
FROM debian:13-slim
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/debian.sources \
    && apt-get update \
    && apt-get install -y --no-install-recommends build-essential debhelper libb2-dev
DOCKERFILE
docker run --rm --platform "linux/$target_arch" --user "$(id -u):$(id -g)" -v "$project_root:/work" \
    "$builder_image" bash -euc '
    mkdir /tmp/babeld-build
    cd /tmp/babeld-build
    apt-get source babeld
    cd babeld-*/
    for patch_file in /work/patches/*.patch; do
        patch -p1 < "$patch_file"
    done
    cat /work/debian/changelog debian/changelog > /tmp/owd-changelog
    mv /tmp/owd-changelog debian/changelog
    bash /work/tests/run.sh "$PWD"
    dpkg-buildpackage -b -us -uc
    package_version=$(dpkg-parsechangelog -S Version)
    package_arch=$(dpkg --print-architecture)
    cp "../babeld_${package_version}_${package_arch}.deb" /work/dist/
'
