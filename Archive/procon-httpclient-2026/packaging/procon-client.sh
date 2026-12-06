#!/bin/sh
# procon-client 起動用ラッパー(.deb で /usr/bin/procon-client に入る)
#
# 設定ファイルを読み込み、PROCON_URL / PROCON_TOKEN を本体に渡す。
# 読み込む順番(後のものが優先):
#   1. /etc/procon-client.conf          … PC 全体の設定
#   2. ~/.config/procon-client.conf     … 自分だけの設定
# コマンドライン引数を付けた場合は、それが最優先になる。
#   procon-client http://192.168.11.2:8080 <TOKEN>

if [ -r /etc/procon-client.conf ]; then
    . /etc/procon-client.conf
fi

if [ -r "$HOME/.config/procon-client.conf" ]; then
    . "$HOME/.config/procon-client.conf"
fi

export PROCON_URL PROCON_TOKEN

exec /usr/lib/procon-client/procon-client "$@"
