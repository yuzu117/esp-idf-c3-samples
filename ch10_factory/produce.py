#!/usr/bin/env python3
"""1台ぶんの書き込み・検査・記録をまとめて行う"""
import csv
import datetime
import re
import subprocess
import sys
import time

import os

import serial

CHIP = os.environ.get("CHIP", "esp32c3")   # 初代ESP32なら CHIP=esp32
PORT = sys.argv[1]                       # 例: COM5、/dev/ttyACM0
FIRMWARE = "release/v1.0.0/sensor_v1.0.0_merged.bin"
FACTORY_OFFSET = "0x12000"
FACTORY_SIZE = "0x3000"
# ESP-IDF に入っているツール。IDF_PATH から探す（作業フォルダに置く必要はない）
NVS_GEN = os.path.join(os.environ.get("IDF_PATH", "."), "components", "nvs_flash",
                       "nvs_partition_generator", "nvs_partition_gen.py")
TEST_SSID, TEST_PASS = "factory-test", "testpass123"
LOG_FILE = "production_log.csv"


def run(cmd):
    print("$", " ".join(cmd))
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def read_mac():
    out = run(["esptool.py", "--chip", CHIP, "-p", PORT, "read_mac"])
    m = re.search(r"MAC: ([0-9a-f:]{17})", out)
    return m.group(1).replace(":", "")


def next_serial():
    try:
        with open(LOG_FILE, newline="") as f:
            count = sum(1 for row in csv.DictReader(f) if row["result"] == "PASS")
    except FileNotFoundError:
        count = 0
    return f"SN-{count + 1:04d}"


def make_factory_bin(serial_no, ap_pass):
    with open("factory.csv", "w", newline="") as f:
        f.write("key,type,encoding,value\n")
        f.write("dev,namespace,,\n")
        f.write(f"serial,data,string,{serial_no}\n")
        f.write(f"ap_pass,data,string,{ap_pass}\n")
        f.write("tested,data,u8,0\n")
    run(["python", NVS_GEN, "generate", "factory.csv", "factory.bin", FACTORY_SIZE])


def flash():
    # 結合binは factory_nvs の範囲（0x12000）も含むので、1回で渡すと
    # 「Detected overlap」で止まる。結合bin → factory.bin の順に2回書く
    run(["esptool.py", "--chip", CHIP, "-p", PORT, "write_flash", "0x0", FIRMWARE])
    run(["esptool.py", "--chip", CHIP, "-p", PORT, "write_flash",
         FACTORY_OFFSET, "factory.bin"])


class Dut:
    """検査する機器（Device Under Test）"""

    def __init__(self, port):
        self.ser = serial.Serial(port, 115200, timeout=1)

    def wait_ready(self, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            if b"TESTMODE READY" in self.ser.readline():
                return True
        return False

    def cmd(self, text, timeout=5):
        self.ser.reset_input_buffer()
        self.ser.write((text + "\n").encode())
        end = time.time() + timeout
        while time.time() < end:
            line = self.ser.readline().decode(errors="replace").strip()
            if line.startswith(("OK", "NG")):  # ログの行は読み飛ばす
                return line
        return "NG no-response"


def main():
    results = {}
    mac = read_mac()
    serial_no = next_serial()
    ap_pass = mac[-8:]                     # 例。実際は推測されにくい値にする
    print(f"MAC {mac} → シリアル番号 {serial_no}")

    make_factory_bin(serial_no, ap_pass)
    flash()
    time.sleep(1)

    dut = Dut(PORT)
    if not dut.wait_ready():
        sys.exit("検査モードで起動しませんでした")

    r = dut.cmd("SHT")
    m = re.match(r"OK t=([-\d.]+) h=([-\d.]+)", r)
    results["sensor"] = bool(m) and 10 <= float(m[1]) <= 40 and 10 <= float(m[2]) <= 90

    dut.cmd("LED 1")
    results["led"] = input("LEDは点いていますか？ [y/n] ").strip().lower() == "y"
    dut.cmd("LED 0")

    print("ボタンを押してください（10秒以内）")
    results["button"] = dut.cmd("BTN", timeout=12).startswith("OK")

    r = dut.cmd(f"WIFI {TEST_SSID} {TEST_PASS}", timeout=20)
    m = re.match(r"OK rssi=(-?\d+)", r)
    results["wifi"] = bool(m) and int(m[1]) >= -65

    passed = all(results.values())
    if passed:
        passed = dut.cmd("DONE").startswith("OK")

    write_log(mac, serial_no, results, passed)
    print("合格" if passed else f"不合格: {results}")


def write_log(mac, serial_no, results, passed):
    new = False
    try:
        open(LOG_FILE).close()
    except FileNotFoundError:
        new = True
    with open(LOG_FILE, "a", newline="") as f:
        w = csv.writer(f)
        if new:
            w.writerow(["time", "mac", "serial", "fw", *results.keys(), "result"])
        w.writerow([datetime.datetime.now().isoformat(timespec="seconds"),
                    mac, serial_no, "1.0.0", *results.values(),
                    "PASS" if passed else "FAIL"])


if __name__ == "__main__":
    main()
