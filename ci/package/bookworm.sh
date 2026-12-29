#!/bin/sh
# Build the isolated desktop SDK on a Bookworm ARM64 runner.
set -eu
mkdir -p "$1"
cd "$1"
sdk="$PWD/6.7.3/gcc_arm64"

fetch() {
    curl -fsSL --retry 3 "$1" -o "$2"
    printf '%s  %s\n' "$3" "$2" | sha256sum --check -
}

# The Debian 11 ARM64 binaries run on Bookworm. Later Linux ARM64 kits
# built on Ubuntu 24.04 require a newer libc. Never install a system Qt.
qt=https://download.qt.io/online/qtsdkrepository/linux_arm64/desktop/qt6_673/qt.qt6.673.linux_gcc_arm64
while read -r module digest; do
    archive="$module-Linux-Debian_11_6-GCC-Linux-Debian_11_6-AARCH64.7z"
    if [ "$module" = icu ]; then
        archive=icu-linux-Debian11.6-arm64.7z
    fi
    fetch "$qt/6.7.3-0-202409200836$archive" "$archive" "$digest"
    bsdtar -xf "$archive"
done <<'QT'
qtbase 850f7d2b73c958ce80ef47a81c18f64d03d3be606637278d14acb8959e6dfe8c
qttools d2d6ba127dd241b29c2a1ba1fa980df24abe429408b3508fe20011423e016112
qtsvg 9fba19d091fe024d5b8dbad454951d201e2f6f57b48ae8ac915ab51f642768b9
qtwayland c2855707f2a3763a5002018f314a5067f11124e0f7e003935650f4f681266867
icu 8058b9ddf965fc9acf4134e66aa62a405600b18d45ad02d0b38672d4bde1456a
QT

kde=https://download.kde.org/stable/frameworks/6.13
fetch "$kde/extra-cmake-modules-6.13.0.tar.xz" ecm.tar.xz 7006017c00c817ff4c056995146d271791d1487a398d39ea6cac1cd59a8bf402
fetch "$kde/sonnet-6.13.0.tar.xz" sonnet.tar.xz d47465a9d623257cfb0192c3a4dc24733490aa8952310422e402d828ad461eee
tar -xf ecm.tar.xz
tar -xf sonnet.tar.xz
cmake -S extra-cmake-modules-6.13.0 -B ecm -DCMAKE_INSTALL_PREFIX="$sdk" -DBUILD_TESTING=OFF -DBUILD_DOC=OFF
cmake --install ecm

# Only SonnetCore and the runtime dictionary plugin are used by CodexUI.
cmake -S sonnet-6.13.0 -B sonnet -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$sdk" \
    -DCMAKE_INSTALL_PREFIX=/usr/lib/codexui -DKDE_INSTALL_LIBDIR=lib -DKDE_INSTALL_PLUGINDIR=plugins \
    -DCMAKE_SKIP_INSTALL_RPATH=ON -DBUILD_TESTING=OFF -DSONNET_USE_QML=OFF -DSONNET_USE_WIDGETS=OFF \
    -DCMAKE_REQUIRE_FIND_PACKAGE_HUNSPELL=ON
cmake --build sonnet --parallel "$(nproc)"
cmake --install sonnet --prefix "$sdk"

mkdir -p "$sdk/notices"
cp -r sonnet-6.13.0/LICENSES "$sdk/notices/sonnet-6.13.0"
fetch https://raw.githubusercontent.com/unicode-org/icu/release-73-2/icu4c/LICENSE "$sdk/notices/ICU-73.2" f3005e195ff74d8812cc1f182a1c446fab678d70a10e3dada497585befee5416
while read -r module digest; do
    archive="$module-everywhere-src-6.7.3.tar.xz"
    fetch "https://download.qt.io/archive/qt/6.7/6.7.3/submodules/$archive" "$archive" "$digest"
    tar -tf "$archive" | grep -E '/(LICENSES/|src/.*(LICEN[CS]E|COPYING|COPYRIGHT|ijg-license|qt_attribution[.]json))' > notices.list
    tar -xf "$archive" -C "$sdk/notices" --no-recursion -T notices.list
done <<'LICENSES'
qtbase 8ccbb9ab055205ac76632c9eeddd1ed6fc66936fc56afc2ed0fd5d9e23da3097
qtsvg 40142cb71fb1e07ad612bc361b67f5d54cd9367f9979ae6b86124a064deda06b
qtwayland e326c7ceb628f503bfc20577d5d2df9690ee10db08eb940cb80c759a6972b2b5
LICENSES
