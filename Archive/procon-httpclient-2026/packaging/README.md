# procon-client の .deb 化

Debian で `procon-client` を「インストールしてすぐ使える」形にするための一式です。

## 作り方(Debian の上で実行)

```bash
cd ~/procon-httpclient-2026-main
bash packaging/build-deb.sh
```

- 初回は `sudo` のパスワードを聞かれます(ビルド用パッケージを apt で入れるため)。
- 2回目以降で、パッケージが入っていれば `SKIP_DEPS=1 bash packaging/build-deb.sh` で省けます。
- 版番号を変えるときは `VERSION=1.0.1 bash packaging/build-deb.sh`。
- できあがり: `packaging/procon-client_1.0.0_amd64.deb`

.deb は**作った Debian と同じ版**用になります。Debian 13 で作ったものは Debian 13 に入れてください。

## 入れ方・消し方

```bash
sudo apt install ./packaging/procon-client_1.0.0_amd64.deb   # 入れる(必要なライブラリも自動で入る)
sudo apt remove procon-client                                 # 消す
```

## 設定(ビルドし直し不要)

接続先とトークンは設定ファイルに書きます。書き換えたら起動し直すだけで反映されます。

| ファイル | 用途 |
| --- | --- |
| `/etc/procon-client.conf` | PC 全体の設定(`sudo nano` で編集) |
| `~/.config/procon-client.conf` | 自分だけの設定(こちらが優先) |

```bash
PROCON_URL="http://192.168.11.2:8080"
PROCON_TOKEN="自チームのトークン"
```

空欄のままにすると、`client.cpp` に書かれた既定値が使われます。

## 実行

```bash
procon-client                                   # 設定ファイルの値で接続
procon-client http://192.168.11.2:8080 TOKEN    # その場で指定(最優先)
procon-client --help
```

- サーバーが起動する前に `procon-client` を起動しておけば、つながるまで 0.2 秒ごとに待ち続けます。
  サーバー起動直後の短いエージェント受付時間にも間に合います。
- トークンが違う(401)ときだけ、すぐにエラーで終了します。
- ターミナルを閉じても動かし続けたいとき:
  ```bash
  nohup procon-client > ~/procon-client.log 2>&1 &
  tail -f ~/procon-client.log
  ```

## このフォルダのファイル

| ファイル | 中身 |
| --- | --- |
| `build-deb.sh` | ライブラリとクライアントをビルドし、.deb にまとめる |
| `procon-client.sh` | `/usr/bin/procon-client` になる起動スクリプト(設定ファイルを読む) |
| `procon-client.conf` | `/etc/procon-client.conf` になる設定の雛形 |
| `_build/` | ビルドの作業場所(消してよい) |

Mac 側の `client-cpp/build` と `client-cpp/client` には触りません。Mac ではこれまでどおり `make` で使えます。
