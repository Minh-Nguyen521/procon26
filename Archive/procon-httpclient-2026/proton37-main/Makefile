# ============================================================
# ヘキサうどん(競技部門)C++一式 - テスト用ビルド設定
#
# [対象] このディレクトリにある test_*.cpp をビルドします。
# 各ヘッダ(*.h)はすべて inline 関数・extern変数宣言のみで構成しているため、
# テストファイルはそれぞれ単独でコンパイルするだけで実行ファイルになります
# (他の.cppファイルと一緒にリンクする必要はありません)。
#
# ※ 実際に大会サーバーとHTTP(POST/GET)でJSONをやり取りするmain.cppは
#    まだ無いため、これは「今あるテストを楽にビルド・実行するための
#    Makefile」です。main.cppができたら test_*.cpp と同じ要領で
#    ターゲットを追加してください(下の「新しいテストを追加するには」参照)。
#
# [主なターゲット]
#   make            全テストをビルドする(build/ 以下に実行ファイルができます)
#   make test       全テストをビルドしてまとめて実行し、成否を一覧表示する
#   make run-NAME   1つだけビルドして実行する (例: make run-test_integration)
#   make list       対象になっているテストファイルの一覧を表示する
#   make clean      ビルド生成物(build/ ディレクトリ)を削除する
#
# [新しいテストを追加するには]
#   test_*.cpp という名前でこのディレクトリに置くだけで、自動的に
#   ビルド対象になります(Makefile自体を編集する必要はありません)。
# ============================================================

CXX      := g++
# -std=c++14 -pedantic-errors : 納品時に確認した環境と同じ設定
#   (C++17以降でしか使えない書き方が紛れ込むと、ここで検出できます)
# -Wall -Wextra -Werror=return-type : 警告を有効にしつつ、
#   「関数が値を返さずに抜ける」ケースだけはビルドエラーとして必ず止める
CXXFLAGS := -std=c++14 -pedantic-errors -Wall -Wextra -Werror=return-type
BUILDDIR := build

SRCS := $(wildcard test_*.cpp)
HDRS := $(wildcard *.h)
BINS := $(patsubst %.cpp,$(BUILDDIR)/%,$(SRCS))

.PHONY: all test clean list help

all: $(BINS)

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

# ヘッダはすべてinline関数のみなので、依存関係を1ファイルずつ細かく
# 追跡するのではなく「*.hのどれか1つでも変更されたら全テストを
# 再ビルドする」という単純な形にしています(この程度の規模なら
# 再ビルドにかかる時間はごくわずかです)。
$(BUILDDIR)/%: %.cpp $(HDRS) | $(BUILDDIR)
	$(CXX) $(CXXFLAGS) -o $@ $<

# 全テストをビルドしたうえで実行し、成否を一覧表示する。
# 1つでも失敗(終了コードが非0)があれば、最後に make 自体も失敗させる。
test: $(BINS)
	@ok=0; ng=0; \
	for bin in $(BINS); do \
		echo "=== $$bin ==="; \
		if ./$$bin; then ok=$$((ok+1)); else ng=$$((ng+1)); echo "  -> 失敗(終了コードが非0)"; fi; \
		echo; \
	done; \
	echo "======================================================"; \
	echo "成功: $$ok 件  失敗: $$ng 件"; \
	echo "======================================================"; \
	[ $$ng -eq 0 ]

# 例: make run-test_integration
run-%: $(BUILDDIR)/%
	./$(BUILDDIR)/$*

list:
	@echo "対象テストファイル:"; \
	for s in $(SRCS); do echo "  $$s"; done

help:
	@echo "make            全テストをビルド"
	@echo "make test       全テストをビルドして実行し、成否を一覧表示"
	@echo "make run-NAME   1つだけビルドして実行 (例: make run-test_integration)"
	@echo "make list       対象テストファイルの一覧を表示"
	@echo "make clean      build/ ディレクトリを削除"

clean:
	rm -rf $(BUILDDIR)
