# 参与 Cubee Aquarium

[项目首页](README.md) · [架构](docs/architecture.md) · [素材规范](docs/resources.md) · [安全问题](SECURITY.md)

## 运行测试

使用 Linux 或 WSL，安装 Python 3、Bash、C11 / C++17 编译器和 GNU 链接器，激活 [ESP-IDF 5.5.3](FLASHING.md#准备环境)。主机测试读取 ESP-IDF 自带的 cJSON，并使用临时目录模拟存储。请使用完整检出的仓库。

```sh
bash scripts/test-host.sh
```

| 入口 | 覆盖范围 |
| --- | --- |
| [catalog_test.py](tests/catalog_test.py) | 全库清单、源文件、许可字段、资源键和出厂包 |
| [archive_test.py](tests/archive_test.py) | 固件 ZIP 读取、CRC、分块压缩、损坏和容量边界 |
| [local_test.py](tests/local_test.py) | 本地开缸、喂食、换景、断电恢复、无效搭配与损坏存档 |
| [starter_test.py](tests/starter_test.py) | 首次登记、落盘失败、回执重放、捞空后重启 |
| [farm_runtime_test.py](tests/farm_runtime_test.py) | 投放、成长、捕捞、幂等、重连、历史存档、三类资源回收 |
| [ota_receipts_test.cpp](tests/ota_receipts_test.cpp) | PUBACK、提前确认和断线换代 |
| [shake_test.cpp](tests/shake_test.cpp) | 敲击、横移过滤、摇晃、冻结检测和追食 |

[GitHub Actions](.github/workflows/tests.yml) 对推送、PR 和手动运行执行主机测试，另行编译经典 ESP32、LC3 的本地和 Cubee 版，共四组。默认本地版任务关闭容器网络，同时检查联网组件未被链接。使用 Docker 复现主机任务时，在仓库根目录运行以下命令。

```sh
docker run --rm -v "$PWD:/project:ro" -w /project -e PYTHONDONTWRITEBYTECODE=1 espressif/idf:v5.5.3 bash scripts/test-host.sh
```

涉及硬件、资源空间或运行路径的变更，请检查[两种板型的编译结果](FLASHING.md#构建)和最小应用槽剩余空间。测试不会自动烧录。若只验证了其中一种板型，请在 PR 中注明。

## 提交改动

1. 说明要解决的问题、复现方式和受影响的板型。若是画面问题，标明从裸屏还是棱镜观察。
2. 将修改限制在相关模块。更新文档及测试，区分本地测试、编译、真机验证。
3. 新增素材时提供可核实的来源、许可、图册、清单条目和包，保持资源键唯一。不要提交设备身份、访问令牌、签名私钥、构建目录或个人日志。
4. 打开 PR，附上执行过的命令和结果。变更若影响分区或存档，说明有数据的旧设备如何升级。
