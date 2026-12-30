#!/bin/sh
set -eu
family=$(printf '%s' "$TARGET_JSON" | jq -r .family)
build=/tmp/codex/build/codexui/wave
mkdir -m 700 -p "$build/r" "$OUTPUT_DIR"
export TMPDIR="$build" XDG_RUNTIME_DIR="$build/r" QT_QPA_PLATFORM=offscreen
sh "$CI_DIR/package/web.sh" "$build/browser"
set --
if [ "$(printf '%s' "$TARGET_JSON" | jq -r .id)" = raspberrypios-bookworm-arm64 ]; then
    sh "$CI_DIR/package/bookworm.sh" "$build/desktop"
    set -- "-DCODEXUI_BOOKWORM_SDK=$build/desktop/6.7.3/gcc_arm64"
fi
cmake -S "$SOURCE_DIR" -B "$build" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_PACKAGING_TESTS=ON -DBUILD_DEVELOPMENT_TESTS=OFF \
    -DCMAKE_INSTALL_PREFIX=/usr -DCODEXUI_NODEGRAPH_ONLY=OFF -DCMAKE_REQUIRE_FIND_PACKAGE_snodec=ON \
    -DCODEXUI_INSTALL_WEB=ON -DCODEXUI_WEB_DIST_DIR="$build/browser/web/app-dist" "$@"
# A frozen source revision must implement the selected test suite.
grep -qx 'BUILD_PACKAGING_TESTS:BOOL=ON' "$build/CMakeCache.txt" || {
    echo 'Source revision does not support packaging tests' >&2
    exit 1
}
cmake --build "$build" --parallel "$(nproc)"
xvfb-run -a ctest --test-dir "$build" --no-tests=error --output-on-failure --verbose
case "$family" in
    deb) set -- -G DEB -D "CPACK_PACKAGE_VERSION=$PACKAGE_VERSION-$PACKAGE_RELEASE" ;;
    rpm) set -- -G RPM -D "CPACK_PACKAGE_VERSION=$PACKAGE_VERSION" \
                -D "CPACK_RPM_PACKAGE_RELEASE=$PACKAGE_RELEASE" ;;
esac
cpack --config "$build/CPackConfig.cmake" -B "$build" -D "CPACK_OUTPUT_FILE_PREFIX=$OUTPUT_DIR" \
    -D "CPACK_PROJECT_CONFIG_FILE=$CI_DIR/package/config.cmake" "$@"
LC_ALL=C python3 "$CI_DIR/package/check.py" "$OUTPUT_DIR"/*."$family"
