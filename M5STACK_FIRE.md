<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# M5Stack Fire v2.7 で Muse と話す

[Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk)(Apache License 2.0)に、
M5Stack Fire v2.7 の対応を追加したものです。Meta や M5Stack の公式対応ではありません。

## できること

- 中央のボタンを長押しして話すと、Muse の回答を文字で表示し、Google Cloud の音声合成(Chirp 3 HD)で読み上げます。
- 起動して Muse につながると、短い音が1回鳴ります。
- 電池で動いているとき、60 秒使わないと電源を落とします。中央か右のボタンで起動します。
- 右のボタンでメニューを開きます。

## 必要なもの

- M5Stack Fire v2.7 と USB ケーブル
- ESP-IDF v6.0.x
- Muse の SDK トークン
- Google Cloud の API キー(Cloud Text-to-Speech API だけに制限したもの)。ないときは文字だけで表示します。

読み上げを使うと、回答の文章が Google に送られます。料金はキーの持ち主の Google Cloud アカウントにかかります。

## ビルドと書き込み

`IDF_EXPORT` など環境の準備は [esp32/README.md](esp32/README.md) を見てください。
書き込むと、Fire に入っているファームウェアは上書きされます。必要なら先にバックアップしてください。

```bash
cd esp32
MUSE_CJK=1 tools/muse/board.sh build fire
MUSE_CJK=1 tools/muse/board.sh flash fire
```

`MUSE_CJK=1` は日本語の表示に必要です。書き込みは 230400 baud です。460800 baud では、試した個体で通信エラーが出ました。

## トークンとキーの保存

トークンとキーは、ソースコードに書かず、USB 経由で Fire に保存します。入力した内容は画面に表示されません。

```bash
pip install pyserial
python3 esp32/tools/m5stack_fire/set_token.py
python3 esp32/tools/m5stack_fire/set_google_key.py
```

保存先(NVS)は暗号化されていません。Fire を人に渡すときは、フラッシュを消去し、キーを無効にしてください。

## SDK からの主な変更

| ファイル | 内容 |
|---|---|
| `esp32/components/muse/boards/board_m5stack_fire.c` | 画面、ボタン、マイク、スピーカー、電源 |
| `esp32/components/muse/muse_tts_google.c` | Google の音声合成による読み上げ |
| `esp32/devices/sdkconfig.muse-m5stack-fire` | Fire 用のビルド設定。声や言語は `CONFIG_MUSE_TTS_GOOGLE_*` で変更可能 |
| `esp32/tools/m5stack_fire/` | トークンとキーの入力 |

電源を落とすまでの時間は、`board_m5stack_fire.c` の `AUTO_OFF_S` で変えられます。

## まだ確認できていないこと

- 実際のキーを使った読み上げの音質
- 電池での動作時間と、自動の電源オフからボタンで起動する動作
- LED とモーションセンサーは使っていません
