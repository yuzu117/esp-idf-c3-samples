# ESP-IDFで作るESP32-C3のIoT機器 サンプル（ESP-IDF v5系 / ESP32-C3・初代ESP32）

Zennの本「Arduinoから一歩先へ ESP-IDFで作るESP32-C3のIoT機器」の章ごとのサンプルです。

章ごとに1つのプロジェクトです。各フォルダで次のようにビルドします。

```
cd ch05_mqtt
idf.py set-target esp32c3
idf.py menuconfig     # Wi-Fi設定などを入れる
idf.py build flash monitor
```

- `components/` は第4章以降で共通に使う部品です（SHT31の読み取り、Wi-Fi接続）。各プロジェクトは `EXTRA_COMPONENT_DIRS` で読み込むので、このリポジトリごとクローンして使ってください。
- 対応機種：ESP32-C3（本文の機種）と初代ESP32。`idf.py set-target esp32c3` か `esp32` で選ぶと、ピンは `components/board/include/board.h` で自動で切り替わります。

| つなぐもの | ESP32-C3 | 初代ESP32 |
|---|---|---|
| LED（330Ω経由） | GPIO5 | GPIO2（多くの開発ボードは基板上のLED） |
| SHT31 SDA / SCL | GPIO6 / GPIO7 | GPIO21 / GPIO22 |
| ボタン（BOOT） | GPIO9 | GPIO0 |
| 起床ボタン（第6章） | GPIO3（10kΩでプルアップ） | GPIO0（基板のBOOTボタンをそのまま使う） |
| 検査の受け答え（第10章） | USB Serial/JTAG | UART0（ボードのUSB端子） |

- 初代ESP32で確かめられないのは、C3固有の部分（第6章の `esp_deep_sleep_enable_gpio_wakeup`、第10章のUSB Serial/JTAG、消費電流の値、BOOTボタンがGPIO9である点）です。第10章の `produce.py` は `CHIP=esp32 python produce.py COM5` のように機種を指定します。
- 【要実機確認】の印がある箇所は本文と同じ扱いです。

| フォルダ | 章 | 内容 |
|---|---|---|
| ch01_blink | 1 | LED点滅 |
| ch02_tasks | 2 | タスクとキュー（作り物の測定値） |
| ch03_sensor | 3 | ボタン割り込みとSHT31 |
| ch04_wifi | 4 | Wi-Fi接続と指数バックオフ、RSSI |
| ch05_mqtt | 5 | MQTT送信、指示の受信、Last Will |
| ch06_deepsleep | 6 | 測る→送る→眠る |
| ch07_nvs | 7 | NVSとスマホからのWi-Fi設定 |
| ch08_ota | 8 | OTAとロールバック |
| ch09_diag | 9 | SNTP、リセット理由、ウォッチドッグ、コアダンプ |
| ch10_factory | 10 | 検査モードと `produce.py` |

## 章ごとの補足

- **ch06：** 起床ボタン（GPIO3）を押したまま電源を入れると眠らずに待つので、書き込み直しが楽です。
- **ch07：** `partitions.csv` を使うため `sdkconfig.defaults` で4MBフラッシュとカスタム表を選んでいます。工場出荷用の値は `factory_sn0001.csv` を `nvs_partition_gen.py` で変換し、0x12000 に書きます（本文7.7）。
- **ch08：** `PROJECT_VER` を "1.0.0" から上げてビルドした `build/sensor.bin` を試験サーバーに置き、`devices/<MAC>/cmd` に `ota` を送ります。自己署名証明書で試すときは menuconfig の「手元の自己署名証明書」を有効にし、`main/ca_cert.pem` を置いてからビルドします。
- **ch09：** `devices/<MAC>/cmd` に `crash` でわざとクラッシュ、`hang` でウォッチドッグを起こせます（試験用。製品では消す）。再起動後、`devices/<MAC>/crash` に要約が届きます。
- **ch10：** `factory_nvs` に `tested=1` がないと検査モードで起動します。`produce.py` は `release/v1.0.0/sensor_v1.0.0_merged.bin` を書き込むので、先に本文10.2の手順で作ってください。

## ビルドの確認状況

2026-12-13、ESP-IDF v5.4.1（esptool v4.8）で10個すべての `idf.py set-target esp32c3 build` が通ることを確かめました（警告なし）。実機での動作は未確認です。

## 部品がなくても試すには

- **センサーなし：** menuconfig の「サンプル共通（ボード）」で「SHT31がつながっていなくても、作り物の値で動かす」を有効にすると、読み取りだけ作り物の値（20℃台・40〜50%）を返します。第3章以降すべてに効きます。
- **起床ボタンなし（初代ESP32）：** 第6章は基板のBOOTボタン（GPIO0）で起こします。眠らずに待たせたいときは、起動して2秒以内にBOOTボタンを押します（押したまま電源を入れると書き込みモードになるため）。
- **第8章のロールバックを試す：** 作り物の値を無効にした版を更新として送ると、センサーが読めず自己診断に落ちるので、前の版に戻るのを確かめられます。

## I2Cのピンを変えるには

手元の配線が標準（ESP32はSDA=21/SCL=22）と違うときは、menuconfigの「サンプル共通（ボード）」で
「I2CのピンをSDA/SCLの番号で指定する」をオンにして、番号を入れます。
Arduinoのスケッチで `Wire.begin(SDA, SCL)` と書いている番号に合わせてください。

## 第10章：検査をやり直すには

検査済みの印（factory_nvs の `tested=1`）を消せば、次の起動で検査モードに戻ります。
いちばん簡単なのは、factory_nvs の領域（0x12000 から 0x3000 バイト）を消すことです。

```
esptool.py --chip esp32 -p COM3 erase_region 0x12000 0x3000
```

（C3なら `--chip esp32c3`。esptool v5 以降は `erase-region`）
消すとシリアル番号も消えるので、`produce.py` でもう一度書き込みからやり直します。

## 実機確認で分かったこと（初代ESP32、12/15）

- 第6章：BOOTボタンで起こしたあとは、いったん指を離してから2秒以内にもう一度押すと「眠らずに待つ」に入ります（押しっぱなしでは入りません）。
- 第6章：RTCメモリの値（起動回数など）は、電源を抜いたときだけでなく、ENボタンでのリセットでも消えます。
- 第8章：起動後の自己診断でSHT31の読み取りを確かめるため、センサーがないと更新は必ず元の版に戻ります。センサーなしで試すときは、作り物の値の設定をオンにします。
- 第9章：ウォッチドッグの報告で「Tasks currently running」に出るのは、その瞬間に動いていたタスク（IDLEなど）です。止まったタスクの名前は、その上の「did not reset the watchdog in time」の行に出ます。
- 第5章：電源を入れ直してすぐつなぐと、Last Will の offline と新しい online が同じ秒に届くことがあります。順番は保証されないので、受け取る側は最後に届いた値で判断します。

## ライセンス

MIT License（LICENSE を参照）。
