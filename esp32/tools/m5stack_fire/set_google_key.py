#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""M5Stack Fire に Google 音声合成の API キーを保存する(入力は画面に表示されず、ファイルにも残らない)。"""
import getpass
import re
import sys
import time

import serial
from fire_port import find_port

key = getpass.getpass("Google の API キーを貼り付けて Enter: ").strip()
if not re.fullmatch(r"[A-Za-z0-9._-]{20,128}", key):
    sys.exit("API キーの形ではありません。何も送っていません。")
s = serial.Serial()
s.port, s.baudrate, s.timeout, s.dtr, s.rts = find_port(), 115200, 0.3, False, False
s.open()


def ask(line, mark, seconds):
    """1 行送り、mark を含む返事と、その間のエラー行を返す。"""
    s.reset_input_buffer()
    s.write(b"\n>" + line.encode() + b"\n")
    end, buf = time.time() + seconds, b""
    while time.time() < end:
        buf += s.read(4096)
        lines = buf.decode("utf-8", "replace").replace(key, "***").split("\n")[:-1]
        reply = next((x for x in lines if mark in x), None)
        if reply:
            return reply.split(mark, 1)[1].strip(), [x for x in lines if "muse_tts_google: HTTP" in x]
    return None, []


print("Fire の起動と Wi-Fi 接続を待っています(約 20 秒)…")
time.sleep(20)   # ポートを開くと Fire が再起動する
reply, _ = ask("google_tts_key=" + key, "@google_tts_key ", 8)
if reply != "ok":
    sys.exit("保存できませんでした: " + (reply or "Fire から応答がありません。USB 接続を確認してください。"))
print("保存できました。音声を取得できるか確認しています…")
reply, errors = ask("google_tts_say=こんにちは。読み上げのテストです。", "@google_tts_say ", 40)
if reply == "ok":
    sys.exit("確認できました。中央のボタンを長押しして話しかけてください。")
print("\n".join(errors))
sys.exit("キーは保存しましたが、音声を取得できませんでした: " + (reply or "時間内に終わりませんでした"))
