# ============================================================
# client-cpp 用 Makefile
#
# [使い方] このファイルを client-cpp/ フォルダ直下(CMakeLists.txtや
# client.cppと同じ階層)に "Makefile" という名前でコピーしてください。
# あとは client-cpp/ で
#
#   make           … client をビルド(ライブラリが無ければ先にビルドする)
#   make lib       … ライブラリ(build/libCppRestOpenAPIClient.a)だけビルド
#   make clean     … client実行ファイルだけ削除
#   make distclean … build/ ごと削除(ライブラリも含め完全に作り直したいとき)
#
# だけで済むようにしたものです。実際にこの内容で
# `make distclean && make` を行い、client実行ファイルが生成されて
# 正常に起動する(サーバーへの接続を試みる)ところまで確認済みです。
#
# [従来の手順との対応(check_movement.txt)]
#   (1) cd build && cmake .. && make        … 下の build/libCppRestOpenAPIClient.a のルールに相当
#   (2) g++ -std=c++17 client.cpp -Iinclude -I../proton37-main \
#         -Lbuild -lCppRestOpenAPIClient -lcpprest -lboost_system -lssl -lcrypto -o client
#                                            … 下の client のルールに相当
# ============================================================

CXX      := g++
CXXSTD   := -std=c++17 -O2 -pthread
INCLUDES := -Iinclude -I../proton37-main
LIBDIR   := -Lbuild
LIBS     := -lCppRestOpenAPIClient -lcpprest -lboost_system -lssl -lcrypto

# --- macOS(Homebrew)対策 ---
# ライブラリ本体(build/libCppRestOpenAPIClient.a)はcmake経由でビルドするため
# Homebrewの場所を自動で見つけられるが、このMakefileが直接呼ぶ下のg++コマンドは
# 素のコマンドなので、cpprestsdk/opensslのヘッダ・libの場所を明示的に
# 教える必要がある(Linuxの/usr/includeのような自動検出先が無いため)。
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    BREW_PREFIX    := $(shell brew --prefix 2>/dev/null)
    OPENSSL_PREFIX := $(shell brew --prefix openssl 2>/dev/null)
    INCLUDES += -I$(BREW_PREFIX)/include -I$(OPENSSL_PREFIX)/include
    LIBDIR   += -L$(BREW_PREFIX)/lib -L$(OPENSSL_PREFIX)/lib
    # HomebrewのboostはBoost 1.69以降 Boost.Systemがヘッダオンリー化されており、
    # libboost_system自体が存在しないため、Macでは-lboost_systemを外す。
    LIBS     := $(filter-out -lboost_system,$(LIBS))
endif

# --- OpenMP(並列処理)---
# Linux(Debian など)の g++ : -fopenmp を付けるだけで使える。
# Mac(Apple clang)         : 標準では OpenMP が入っていないので、Homebrew の libomp を使う。
#                             (入れ方: brew install libomp)
#                             libomp が無い場合は OpenMP なしでビルドされ、std::thread で並列に動く。
ifeq ($(UNAME_S),Darwin)
    LIBOMP_PREFIX := $(shell brew --prefix libomp 2>/dev/null)
    ifneq ($(wildcard $(LIBOMP_PREFIX)/include/omp.h),)
        OMP_CFLAGS := -Xpreprocessor -fopenmp -I$(LIBOMP_PREFIX)/include
        OMP_LIBS   := -L$(LIBOMP_PREFIX)/lib -lomp
        $(info [Makefile] OpenMP を使います(libomp: $(LIBOMP_PREFIX)))
    else
        $(info [Makefile] libomp が見つからないので OpenMP なしでビルドします(探した場所: '$(LIBOMP_PREFIX)/include/omp.h'))
    endif
else
    OMP_CFLAGS := -fopenmp
    OMP_LIBS   := -fopenmp
    $(info [Makefile] OpenMP を使います(-fopenmp))
endif

# proton37-main側のヘッダ(*.h)一覧。これらが変わったらclientも再リンクする。
PROTON_HDRS := $(wildcard ../proton37-main/*.h)

.PHONY: all lib clean distclean

all: client

# ------------------------------------------------------------
# (1) CppRestOpenAPIClient ライブラリ
#     build/ が無い、またはCMakeLists.txt/src/includeが変わっていれば作り直す。
# ------------------------------------------------------------
build/libCppRestOpenAPIClient.a: CMakeLists.txt $(wildcard src/*.cpp src/**/*.cpp include/**/*.h)
	mkdir -p build
	cd build && cmake .. && $(MAKE)

lib: build/libCppRestOpenAPIClient.a

# ------------------------------------------------------------
# (2) client本体
#     client.cpp自身か、proton37-main側のヘッダ、ライブラリのいずれかが
#     変わったら再ビルドする(「編集したのにビルドし忘れて古いバイナリの
#     まま動かしてしまう」事故を防ぐため)。
# ------------------------------------------------------------
client: client.cpp build/libCppRestOpenAPIClient.a $(PROTON_HDRS)
	$(CXX) $(CXXSTD) $(OMP_CFLAGS) client.cpp $(INCLUDES) $(LIBDIR) $(LIBS) $(OMP_LIBS) -o client

clean:
	rm -f client

distclean: clean
	rm -rf build
