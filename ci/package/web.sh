#!/bin/sh
set -eu
mkdir -p "$1"
cd "$1"
# Use the same Node major for all targets, including Bookworm's older base.
case "$(printf '%s' "$TARGET_JSON" | jq -r .arch)" in
    amd64|x86_64) arch=x64; digest=d97f6cf3dcda8aac8401ffc168b0e6b6debb387a10816752e40e4bc88de33fa2 ;;
    arm64|aarch64) arch=arm64; digest=2c80687029b236cb3db838be270e061391b6cee0bf32ac9aa303a3f15c405152 ;;
    armhf) arch=armv7l; digest=94948a384274ed827f2c4cdb0e1c0a903fea0dd115d3b26b7118d40df06c6eb7 ;;
    *) echo "Unsupported Node architecture" >&2; exit 1 ;;
esac
node=node-v22.24.0-linux-$arch
curl -fsSL --retry 3 "https://nodejs.org/dist/v22.24.0/$node.tar.xz" -o node.tar.xz
printf '%s  node.tar.xz\n' "$digest" | sha256sum --check -
tar -xf node.tar.xz
export PATH="$PWD/$node/bin:$PATH" npm_config_cache="$PWD/npm"
cmake -S "$SOURCE_DIR/web/cmake" -B .
cmake --build . --target codexui-web-dependencies
npm --prefix web run build:app
npm --prefix web run test:packaging
