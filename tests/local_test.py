#!/usr/bin/env python3
"""运行真实本地版装载与成长代码。用临时文件模拟 SPIFFS、NVS 和多次断电重启。"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from archive_test import CRC
from farm_runtime_test import ROOT, SDK

sys.path.insert(0, str(ROOT / "scripts"))
from local_assets import generate

TEST = r"""
#include "reef_local.h"
#include <cassert>
#include <fstream>

std::string directory;
bool failSceneWrite = false, failFarmWrite = false;

// SPIFFS 只读页表在主机上用可定位的文件代替，分块寻址、CRC 与解码仍走固件。
extern "C" FILE *__real_fopen(const char *, const char *);
extern "C" FILE *__wrap_fopen(const char *path, const char *mode) {
  if (strncmp(path,"/reef/",6)) return __real_fopen(path, mode);
  return __real_fopen((directory + "/packages/" + (path+6)).c_str(), mode);
}
extern "C" void *reefOpenPages(const char *name, size_t) {
  return fopen((std::string("/reef")+name).c_str(), "rb");
}
extern "C" void reefClosePages(void *file) { fclose(static_cast<FILE *>(file)); }
extern "C" bool reefReadPages(void *file, size_t pos, void *out, size_t n) {
  auto *f = static_cast<FILE *>(file);
  return !fseek(f,pos,SEEK_SET) && fread(out,1,n,f)==n;
}

int main(int argc, char **argv) {
  assert(argc==3);
  directory = argv[1];
  const std::string phase = argv[2];
  reef::local::Tank tank;
  if (phase=="corrupt") {
    assert(!tank.prepare(0));
    return 0;
  }
  assert(tank.prepare(1000));
  const auto &fish = tank.visual->batches;
  const auto &first = fish.front().batch;
  assert(tank.frame->objects.size()==2);
  if (phase=="kelp") {
    // 小丑鱼从第一位移到第二位。新鱼年龄为零，重复的小丑鱼共用同一进度。
    assert(tank.frame->backgroundKey=="reef-v2-kelp-cathedral");
    assert(fish.size()==2 && first.resource.key=="reef-v2-giant-manta-ray" && first.agedMs==0);
    assert(fish[1].batch.count==2 && fish[1].batch.agedMs==120000);
    return 0;
  }
  assert(tank.frame->backgroundKey=="reef-v2-deep-reef");
  assert(fish.size()==6 && first.resource.key=="reef-v2-clownfish");
  if (phase=="first") {
    assert(first.agedMs==0 && first.widthAt(0)==23);
    tank.feed(11000);
    assert(first.agedMs==70000 && first.widthAt(0)>23);
    tank.tick(60999);
    assert(!std::ifstream(directory+"/nvs-growth_v1"));
    tank.tick(61000);
    for (const auto &item:fish) assert(item.batch.agedMs==120000);
  } else if (phase=="resume") {
    assert(first.agedMs==120000);
    // 提前主动保存，下一次重新上电从相同基线继续，无墙钟补算。
    assert(tank.checkpoint(11000) && first.agedMs==130000);
  } else if (phase=="mature") {
    assert(first.agedMs==130000);
    tank.tick(3601000);
    assert(first.mature && first.widthAt(0)==54);
    tank.feed(3602000);
    assert(first.agedMs==3600000);
  } else if (phase=="adult") {
    assert(first.mature && first.agedMs==3600000 && first.widthAt(0)==54);
  } else {
    assert(phase=="bad-save");
    assert(!tank.checkpoint(61000));
  }
}
"""


def compile_tank(work):
    """本地版单独链接，避免测试误用联网版的鱼场与配网实现。"""
    src = ROOT / "esp-idf/main"
    cjson = Path(os.environ["IDF_PATH"]) / "components/json/cJSON"
    (work / "sdk_mock.h").write_text(SDK, encoding="utf-8")
    for name in ("esp_spiffs.h", "nvs.h"):
        (work / name).write_text('#include "sdk_mock.h"\n', encoding="utf-8")
    (work / "nvs_flash.h").write_text('#include "sdk_mock.h"\ninline int nvs_flash_init(){return ESP_OK;}\n')
    (work / "esp_rom_crc.h").write_text(CRC)
    (work / "test.cpp").write_text(TEST, encoding="utf-8")
    sources = [src / ("reef_" + n + ".cpp") for n in ("local", "farm_state", "assets", "archive", "raq")]
    subprocess.run(["c++", "-std=c++17", "-O1", "-I", work, "-I", src, "-I", cjson,
                    *sources, "test.cpp", "-Wl,--wrap=fopen", "-o", "test"], cwd=work, check=True)


def run(work):
    """先冷启动再换景，保留同一份 NVS。最后检验损坏存档和素材均不会被覆盖。"""
    def boot(phase):
        subprocess.run([work / "test", work, phase], check=True, stdout=subprocess.DEVNULL)

    default = ROOT / "esp-idf/local.json"
    config = json.loads(default.read_text())
    for change in ({"fish": []}, {"fish": config["fish"] * 2}, {"growSeconds": 0},
                   {"scene": "../other"}, {"scene": config["fish"][0]},
                   {"objects": [dict(config["objects"][0], x=238)]}):
        invalid = work / "invalid.json"
        invalid.write_text(json.dumps({**config, **change}))
        try:
            generate(invalid, work)
        except ValueError:
            continue
        raise AssertionError(change)
    generate(default, work)
    compile_tank(work)
    boot("first")
    generate(ROOT / "esp-idf/local-kelp.json", work)
    assert len(list((work / "packages").iterdir())) == 5
    compile_tank(work)
    boot("kelp")
    generate(default, work)
    assert len(list((work / "packages").iterdir())) == 9
    compile_tank(work)
    for phase in ("resume", "mature", "adult"):
        boot(phase)
    saved = work / "nvs-growth_v1"
    saved.write_bytes(b"broken")
    boot("bad-save")
    assert saved.read_bytes() == b"broken"
    fish = next((work / "packages").glob("*.zip"))
    data = bytearray(fish.read_bytes())
    data[len(data)//2] ^= 1
    fish.write_bytes(data)
    boot("corrupt")
    print("PASS local layouts, growth, feed, reboot, key matching, capacity, invalid save and CRC")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
