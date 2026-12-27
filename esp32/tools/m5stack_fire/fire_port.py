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
"""M5Stack Fire v2.7 のシリアルポートを探す。"""
import sys

from serial.tools import list_ports

CH9102F = (0x1A86, 0x55D4)


def find_port():
    """コマンドの引数で指定されたポート、なければ接続中の唯一の Fire のポート。"""
    if len(sys.argv) > 1:
        return sys.argv[1]
    ports = [p.device for p in list_ports.comports() if (p.vid, p.pid) == CH9102F]
    if len(ports) != 1:
        sys.exit(f"Fire のポートを1つに決められません({len(ports)} 個見つかりました)。引数でポートを指定してください。")
    return ports[0]
