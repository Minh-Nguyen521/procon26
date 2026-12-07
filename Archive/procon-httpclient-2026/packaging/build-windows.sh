#!/bin/bash
# ============================================================
# build-windows.sh — Windows 版クライアントのビルド (MSVC + vcpkg)
# (2026-12-07 P/E-core 対応版)
#
# このスクリプトは「Windows マシン上で Git Bash から」実行する
# ことを想定しています(クロスコンパイルではなく、Windows 上での
# 正規ビルド。Parallel.h の _WIN32 分岐が有効になるのはこちらのみ)。
#
# 前提:
#   1. Visual Studio 2022 (C++ ワークロード入り)
#   2. vcpkg (https://github.com/microsoft/vcpkg) をクローン済み
#      例: C:\dev\vcpkg
#   3. 環境変数 VCPKG_ROOT を設定、またはこのスクリプトの
#      下の方の VCPKG_ROOT を書き換える。
#
# 使い方(Git Bash on Windows):
#   cd procon-httpclient-2026
#   bash packaging/build-windows.sh
#
# できあがり: build-win/client.exe (x64 Release)
#
# P/E-core 挙動(Windows):
#   - runParallel   (重い処理: 多試行探索・焼きなまし・翌日見積もり)
#     -> SetThreadIdealProcessor(0) = パフォーマンスコア優先
#   - runParallelLight (軽い処理) -> ラウンドロビン
#   - Intel/AMD ハイブリッド CPU (Alder Lake 以降) では Windows 11 の
#     スケジューラと協調して動く。通常の CPU ではヒントとして
#     扱われるだけで悪影響はない。
#   - PLAN_QOS=off で QoS タグを全部無効化できる(比較テスト用)。
# ============================================================
set -euo pipefail

VCPKG_ROOT="${VCPKG_ROOT:-C:/dev/vcpkg}"
SRC="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$SRC/build-win"

# vcpkg で cpprestsdk を入れる(初回は 10 分程度かかる)
TRIPLET="x64-windows"
"$VCPKG_ROOT/vcpkg" install cpprestsdk openssl --triplet "$TRIPLET" \
  || echo "[warn] vcpkg install failed/already-present — continuing"

# MSVC 環境を整えて cmake ビルド
command -v cmake >/dev/null || { echo "cmake not found in PATH"; exit 1; }

cmake -S "$SRC/client-cpp" -B "$BUILD" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET="$TRIPLET"

cmake --build "$BUILD" --config Release -j

# client.cpp 本体(ヘッダーオンリーの solver 部は cmake ターゲット外なので
# 直接コンパイルする)
MAIN="$(basename "$SRC")"
echo ""
echo "[done] Windows client build:"
ls -la "$BUILD/Release/" 2>/dev/null | head -5 || true
echo ""
echo "次の一手(client.exe の直接ビルドがまだの場合):"
echo "  cd client-cpp"
echo "  cl /std:c++17 /O2 /EHsc client.cpp \\"
echo "     /Iinclude /I../proton37-main \\"
echo "     /I\"%VCPKG_ROOT%/installed/x64-windows/include\" \\"
echo "     /link /LIBPATH:\"%VCPKG_ROOT%/installed/x64-windows/lib\" \\"
echo "     CppRestOpenAPIClient.lib cpprest.lib openssl.lib.lib"
