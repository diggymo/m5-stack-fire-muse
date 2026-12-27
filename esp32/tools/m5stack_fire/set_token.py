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
"""M5Stack Fire に Muse の SDK トークンを保存する(入力は画面に表示されず、ファイルにも残らない)。"""
import getpass
import sys
import time

import serial
from fire_port import find_port

token = getpass.getpass("SDK トークン (mgst_…) を貼り付けて Enter: ").strip()
if not token.startswith("mgst_"):
    sys.exit("mgst_ で始まるトークンではありません。何も送っていません。")
s = serial.Serial()
s.port, s.baudrate, s.timeout, s.dtr, s.rts = find_port(), 115200, 0.3, False, False
s.open()
print("Fire の起動を待っています…")
time.sleep(6)   # ポートを開くと Fire が再起動することがある
s.reset_input_buffer()
s.write(b"\n>sdk_token=" + token.encode() + b"\n")
end, buf = time.time() + 8, b""
while time.time() < end:
    buf += s.read(4096)
    for line in buf.decode("utf-8", "replace").splitlines():
        if "@sdk_token ok" in line:
            sys.exit("保存できました。Fire が再起動します。")
        if "@sdk_token" in line and "error" in line:
            sys.exit("Fire がトークンを受け付けませんでした: " + line.split("@sdk_token", 1)[1].strip().replace(token, "***"))
sys.exit("Fire から応答がありません。USB 接続を確認してください。")
