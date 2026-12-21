#!/usr/bin/env bash
# 与 GitHub Actions 共用一个入口。所有可执行文件放在临时目录，任一测试失败立即退出。
set -euo pipefail
cd "$(dirname "$0")/.."
: "${IDF_PATH:?请先激活 ESP-IDF 5.5.3}"
out=$(mktemp -d)
trap 'rm -f -- "$out/ota" "$out/shake"; rmdir -- "$out"' EXIT

python3 tests/catalog_test.py
python3 tests/archive_test.py assets/reef-v2/packages \
  --deep-reef assets/reef-v2/packages/reef-v2-deep-reef.zip
python3 tests/local_test.py
python3 tests/starter_test.py
python3 tests/farm_runtime_test.py
c++ -std=c++17 -Iesp-idf/main tests/ota_receipts_test.cpp -o "$out/ota"
"$out/ota"
c++ -std=c++17 -O2 -Iesp-idf/main tests/shake_test.cpp esp-idf/main/reef_ocean.cpp -o "$out/shake"
"$out/shake"
