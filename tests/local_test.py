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
from local_assets import generate, compact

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

#if REEF_WEB
// 与 fopen 共享临时的 SPIFFS 根目录，绝不碰主机真实路径。
extern "C" void reefReclaimDeletedBlocks() {}
extern "C" int __real_remove(const char *);
extern "C" int __wrap_remove(const char *path) {
  assert(!strncmp(path, "/reef/", 6));
  return __real_remove((directory + "/packages/" + (path+6)).c_str());
}
#endif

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
#if REEF_WEB
  // 实际压缩素材和 USB 命令走固件原实现，重启后从磁盘恢复。
  auto request = [&](std::string line){ return tank.usb(line, 2000); };
  assert(request("LOADER")=="OK 2");
  // 参数包与普通造景走同一套 USB 暂存、布局提交和 NVS 恢复。
  if (phase=="firework" || phase=="firework-resume") {
    const std::string key="reef-v2-firework-show";
    const auto next=key+",reef-v2-clownfish,reef-v2-coral-hideout:112:181";
    if (phase=="firework") {
      std::ifstream input(directory+"/firework.hex");
      std::string data;
      assert(input >> data);
      assert(request("BEGIN").find("OK S3 ")==0);
      assert(request("PUT "+key+" "+std::to_string(data.size()/2))=="OK");
      assert(request("DATA 0 "+data)=="OK "+std::to_string(data.size()/2));
      assert(request("END")=="OK" && request("APPLY "+next)=="OK");
    }
    assert(request("INFO").find(next)!=std::string::npos);
    assert(tank.frame->background.stream->info.shows.size()==6);
    assert(tank.frame->objects.size()==1 && tank.visual->batches.size()==1);
    // 切回出厂包后由固件回收 USB 临时槽，下一次离线构建只处理生成文件。
    if (phase=="firework-resume") {
      assert(request("BEGIN").find(next)!=std::string::npos);
      assert(request("APPLY reef-v2-deep-reef,reef-v2-clownfish")=="OK");
      assert(request("BEGIN").find("OK S3 ")==0);
    }
    return 0;
  }
  const std::string layout = "water-only,reef-v2-giant-manta-ray,reef-v2-coral-hideout:112:181";
  if (phase=="usb-resume") {
    assert(tank.frame->waterOnly && tank.frame->objects.size()==1);
    assert(tank.visual->batches.size()==1 && request("INFO").find(layout)!=std::string::npos);
    assert(request("BEGIN").find(layout)!=std::string::npos);
    assert(request("APPLY water-only,reef-v2-coral-hideout:112:181")=="OK");
    assert(tank.visual->batches.empty() && tank.frame->objects.size()==1);
    // 再开一次编辑，上一缸不再使用的外部素材应由固件回收。
    assert(request("BEGIN").find("OK S3 ")==0);
    assert(!std::ifstream(directory+"/packages/u0.rzp"));
    return 0;
  }
  const auto initial=request("INFO");
  assert(initial.find("OK S3 ")==0 && request("APPLY water-only")=="ERR BEGIN");
  assert(request("BEGIN")==initial);
  assert(request("PUT reef-v2-giant-manta-ray 12")=="OK");
  assert(request("DATA 1 ab")=="ERR OFFSET" && request("END")=="ERR LENGTH");
  assert(request("INFO")==initial && request("BEGIN")==initial);
  assert(request("APPLY water-only,reef-v2-coral-hideout:239:239")=="ERR LAYOUT");
  assert(request("INFO")==initial);
  std::ifstream in(directory+"/manta.hex");
  std::string hex;
  assert(in >> hex);
  for (bool corrupt : {true, false}) {
    assert(request("BEGIN")==initial);
    assert(request("PUT reef-v2-giant-manta-ray "+std::to_string(hex.size()/2))=="OK");
    auto data=hex;
    if (corrupt) data[data.size()/2] = data[data.size()/2]=='1'?'0':'1';
    for (size_t i=0; i<data.size(); i+=2048) {
      auto block=data.substr(i,2048);
      assert(request("DATA "+std::to_string(i/2)+" "+block)=="OK "+std::to_string((i+block.size())/2));
    }
    assert(request("END")== (corrupt ? "ERR ASSET" : "OK"));
  }
  assert(request("APPLY "+layout)=="OK");
  assert(tank.frame->waterOnly && request("INFO").find(layout)!=std::string::npos);
  return 0;
#endif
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


def compile_tank(work, web=False):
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
    extra = ["-DREEF_WEB=1", src / "reef_usb.cpp", "-Wl,--wrap=remove"] if web else []
    subprocess.run(["c++", *extra, "-std=c++17", "-O1", "-I", work, "-I", src, "-I", cjson,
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
    generate(default, work, web=True)
    library = ROOT / "assets/reef-v2"
    manta = next(i for i in json.loads((library / "catalog.json").read_text())["items"]
                 if i["key"] == "reef-v2-giant-manta-ray")
    (work / "manta.hex").write_text(compact((library / manta["packageFile"]).read_bytes()).hex())
    compile_tank(work, web=True)
    boot("usb")
    boot("usb-resume")
    pack = library / "packages/reef-v2-firework-show.zip"
    (work / "firework.hex").write_text(compact(pack.read_bytes()).hex())
    boot("firework")
    boot("firework-resume")
    print("PASS USB import, offset, CRC, reboot, no backdrop and objects without fish")
    generate(default, work)
    compile_tank(work)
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
