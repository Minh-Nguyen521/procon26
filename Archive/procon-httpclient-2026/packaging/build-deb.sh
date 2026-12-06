#!/usr/bin/env bash
# ============================================================
# procon-client の .deb を作るスクリプト
#
# 使い方(Debian の上で実行する):
#   cd procon-httpclient-2026-main
#   bash packaging/build-deb.sh
#
# できるもの:
#   packaging/procon-client_<版>_<CPU>.deb
#
# 入れ方:
#   sudo apt install ./packaging/procon-client_*.deb
#
# 環境変数:
#   VERSION=1.0.1   … 版番号(既定 1.0.0)
#   SKIP_DEPS=1     … ビルド用パッケージの apt install を省く
#
# 注意: .deb は「それを作った Debian と同じ版」用になる。
#       Debian 13 で作ったものは Debian 13 に入れる。
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PKG="procon-client"
VERSION="${VERSION:-1.0.0}"
BUILD="$ROOT/packaging/_build"
STAGE="$BUILD/root"

echo "==> project: $ROOT"

# ------------------------------------------------------------
# 1. ビルドに必要なパッケージ
# ------------------------------------------------------------
if [ "${SKIP_DEPS:-0}" != "1" ]; then
    echo "==> installing build dependencies (sudo)"
    sudo apt-get update
    sudo apt-get install -y \
        build-essential cmake dpkg-dev file \
        libcpprest-dev libboost-all-dev libssl-dev
fi

# ------------------------------------------------------------
# 2. Mac から持ち込んだ不要ファイルを除く・時刻をそろえる
#    (._Makefile のような AppleDouble ファイルはビルドを壊す)
# ------------------------------------------------------------
find "$ROOT/client-cpp" "$ROOT/proton37-main" \
    \( -name '._*' -o -name '.DS_Store' \) -type f -delete
find "$ROOT/client-cpp" "$ROOT/proton37-main" -exec touch {} +

# ------------------------------------------------------------
# 3. ビルド(Mac 用の build/ や client には触らず、_build に作る)
# ------------------------------------------------------------
rm -rf "$BUILD"
mkdir -p "$BUILD"

echo "==> building library"
cmake -S "$ROOT/client-cpp" -B "$BUILD/lib" -DCMAKE_BUILD_TYPE=Release -Wno-dev
cmake --build "$BUILD/lib" -j"$(nproc)"

echo "==> building client"
g++ -std=c++17 -O2 \
    "$ROOT/client-cpp/client.cpp" \
    -I"$ROOT/client-cpp/include" \
    -I"$ROOT/proton37-main" \
    -L"$BUILD/lib" -lCppRestOpenAPIClient \
    -lcpprest -lboost_system -lssl -lcrypto -lpthread \
    -o "$BUILD/$PKG"
strip "$BUILD/$PKG"

# ------------------------------------------------------------
# 4. パッケージの中身を並べる
# ------------------------------------------------------------
echo "==> staging files"
install -Dm755 "$BUILD/$PKG" "$STAGE/usr/lib/$PKG/$PKG"
install -Dm755 "$ROOT/packaging/procon-client.sh" "$STAGE/usr/bin/$PKG"
install -Dm644 "$ROOT/packaging/procon-client.conf" "$STAGE/etc/$PKG.conf"

# ------------------------------------------------------------
# 5. 依存パッケージを自動で調べる(dpkg-shlibdeps)
# ------------------------------------------------------------
mkdir -p "$BUILD/debian"
ARCH="$(dpkg --print-architecture)"
printf 'Source: %s\n\nPackage: %s\nArchitecture: %s\n' "$PKG" "$PKG" "$ARCH" \
    > "$BUILD/debian/control"
DEPENDS="$(cd "$BUILD" && dpkg-shlibdeps -O "$STAGE/usr/lib/$PKG/$PKG" \
    | sed -n 's/^shlibs:Depends=//p')"

echo "==> Depends: $DEPENDS"

# ------------------------------------------------------------
# 6. 制御ファイルを書いて .deb にまとめる
# ------------------------------------------------------------
mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<CONTROL
Package: $PKG
Version: $VERSION
Architecture: $ARCH
Maintainer: Procon Team <procon@example.com>
Depends: $DEPENDS
Section: misc
Priority: optional
Description: PROCON 37 competition client
 Connects to the competition server and plays the match automatically.
 Settings: /etc/procon-client.conf or ~/.config/procon-client.conf
CONTROL
echo "/etc/$PKG.conf" > "$STAGE/DEBIAN/conffiles"

OUT="$ROOT/packaging/${PKG}_${VERSION}_${ARCH}.deb"
dpkg-deb --build --root-owner-group "$STAGE" "$OUT"

echo
echo "==> done: $OUT"
echo "    install: sudo apt install $OUT"
