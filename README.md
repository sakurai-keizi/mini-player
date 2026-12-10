# mini-player

FFmpeg と SDL2 + OpenGL で作った、Linux 向けの軽量な動画プレイヤーです。起動してから再生が始まるまでの速さを重視しています。ソースは `main.cpp` の 1 ファイルです。

## 主な機能

- **すぐに再生が始まる**: 起動直後はソフトウェアでデコードし、ハードウェアデコード（VAAPI → CUDA の順に試す）の準備ができたら、キーフレームで切り替えます。
- **シークバー**: ドラッグ中は、その位置のサムネイルと時刻を表示します。実際のシークは、ボタンを離したときに行います。
- **コマ送り・コマ戻し**: 一時停止中に ← / → で 1 フレームずつ動かせます。
- **再生の終了**: 最後まで再生すると先頭に戻り、一時停止します。
- **フレームの保存**: `s` キーで、表示中のフレームを PNG として動画と同じフォルダに保存します。ファイル名は `動画名_時-分-秒.ミリ秒.png` です。既存のファイルは上書きせず、`_1`、`_2` を付けて保存します。
- **高画質な拡大・縮小**: OpenGL の Lanczos3 シェーダー（横・縦の 2 パス）で拡大・縮小します。動画の色空間、色域の範囲（limited / full）、色差の位置に合わせて RGB に変換します。
- **回転・反転**: 動画のメタ情報に回転・反転の情報があれば、それに従って表示します（90 度単位）。サムネイルと保存する PNG も同じ向きになります。
- **音量の記憶**: 前回終了したときの音量で再生を始めます。
- **起動時の位置**: マウスカーソルがある画面に、カーソルを中心としてウィンドウを開きます。

## 必要なもの

- Linux（X11 または Wayland）
- FFmpeg 6.1 以降の開発用ライブラリ: libavformat、libavcodec、libswscale、libswresample、libavutil
- SDL2 の開発用ライブラリ
- OpenGL 3.3 が使える環境
- C++17 に対応したコンパイラ、pkg-config、make
- zenity（ファイルを指定せずに起動したときのファイル選択に使います。なくても、ファイルを指定すれば動きます）

Ubuntu / Debian の例:

```sh
sudo apt install build-essential pkg-config \
    libavformat-dev libavcodec-dev libswscale-dev libswresample-dev libavutil-dev \
    libsdl2-dev zenity
```

## ビルド

```sh
make
```

`icon.png` は、ビルド時に実行ファイルへ埋め込まれます。アイコンを差し替えたときは、もう一度 `make` してください。

## 使い方

```sh
./mini_player 動画ファイル
```

ファイルを指定しなかった場合は、ファイル選択ダイアログが開きます。

### 操作

| 操作 | 動作 |
|---|---|
| Space / 画面をクリック | 再生・一時停止 |
| 画面をダブルクリック | 全画面の切り替え |
| Esc | 全画面を解除 |
| ← / → | 5 秒戻る / 進む（一時停止中は 1 フレーム戻る / 進む） |
| ↑ / ↓、マウスホイール | 音量を上げる / 下げる（1% ずつ。画面右上に 2 秒間、音量を表示） |
| シークバーをドラッグ | サムネイルを見ながら位置を選び、離したときにシーク |
| s | 表示中のフレームを PNG で保存 |
| q | 終了 |

全画面のときは、マウスを 2 秒動かさないとカーソルが消えます。

### 設定ファイル

音量は `~/.config/mini-player/state` に保存されます。環境変数 `XDG_CONFIG_HOME` が設定されている場合は、`$XDG_CONFIG_HOME/mini-player/state` です。終了時に、音量を変えていた場合だけ書き込みます。

## ランチャーへの登録（任意）

`~/.local/share/applications/mini-player.desktop` を作ると、アプリの一覧やファイルの「別のアプリで開く」から使えます。`Exec` には、ビルドした `mini_player` の絶対パスを書いてください。

```ini
[Desktop Entry]
Type=Application
Name=Mini Player
Exec=/path/to/mini_player %f
Icon=mini-player
Terminal=false
StartupWMClass=mini-player
Categories=AudioVideo;Video;Player;
MimeType=video/mp4;video/x-matroska;video/webm;video/quicktime;video/x-msvideo;video/mpeg;video/mp2t;
```

ランチャーにアイコンを表示するには、`icon.png` を `~/.local/share/icons/hicolor/256x256/apps/mini-player.png` に置いてください（256×256 に縮小したもの）。

## 制限

- 90 度単位でない回転（45 度など）には対応していません。回転せずに表示します。
- 10 ビットの動画は、8 ビットに変換してから表示します。
- 2 分の 1 より小さく縮小すると、細かい模様にちらつきが出ることがあります。
- OpenGL 3.3 が使えない環境では起動できません。
