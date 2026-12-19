#!/usr/bin/env python3
"""用真实出厂包、设备状态机和临时 NVS 验证写实版首绑。每次重启使用全新进程。"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from farm_runtime_test import HOST, ROOT, SDK
from archive_test import CRC

TEST = HOST + r"""
// 固件的只读映射只在显示像素时用到。保留文件句柄来模拟可随机读取的 SPIFFS 页。
extern "C" void *reefOpenPages(const char *name,size_t) {
  return fopen((std::string("/reef")+name).c_str(),"rb");
}
extern "C" void reefClosePages(void *p){ fclose(static_cast<FILE *>(p)); }
extern "C" bool reefReadPages(void *p,size_t off,void *out,size_t n){
  auto *f=static_cast<FILE *>(p);
  return !fseek(f,off,SEEK_SET) && fread(out,1,n,f)==n;
}
extern "C" void reefReclaimDeletedBlocks() {}

constexpr uint64_t species = 389870154726506496ULL;
const std::string grant = R"({"status":"REGISTERED","acknowledgedSeq":"1","farmEpoch":"390000000000000001",)"
    R"("batchId":"390000000000000002","speciesId":"389870154726506496","quantity":1,)"
    R"("rules":{"version":"390000000000000000","capacity":6,"growSeconds":480,"boostSeconds":120,"maxFeeds":3,"juvenileWidth":23,"adultWidth":36}})";
const auto stamp = startWall/1000;

// 仅在 LCD 完整显示当前帧后允许布局上报。
Json layoutReport(){
  Json doc(cJSON_CreateObject(),cJSON_Delete);
  reef::ReportCursor cursor;
  reef::rendered(reef::frame());
  assert(reef::addReport(doc.get(),{},cursor));
  auto *local=get(doc.get(),"localResources");
  assert(cJSON_GetArraySize(get(local,"scenes"))==1);
  assert(cJSON_GetArraySize(get(local,"objects"))==2);
  assert(cJSON_GetArraySize(get(local,"fish"))==6);
  return doc;
}

int main(int argc,char **argv){
  assert(argc==3);
  const std::string phase=argv[1];
  directory=argv[2];
  setTime(1000,startWall);
  reef::prepare();
  farm::prepare();
  reef::recoverStarter();
  farm::clockSynchronized();
  const auto frame=reef::frame();
  assert(frame && frame->backgroundKey=="reef-v2-deep-reef");
  const auto report=layoutReport();
  const auto *layout=get(report.get(),"sceneLayout");
  const auto epoch=str(layout,"layoutEpoch");
  assert(epoch.size()==36 && epoch!="<layoutEpoch>");
  const auto revision=get(layout,"layoutRevision")->valueint;
  const auto *composition=get(layout,"composition");
  if(phase=="empty"){
    assert(farm::visual() && farm::visual()->batches.empty() && frame->fish.empty());
    assert(reef::starterMessage(1000,stamp).empty() && !reef::starterBlocksFarmAdmission());
    assert(revision==3 && frame->objects.size()==2 && frame->objects[1].x==89);
    assert(str(layout,"lastAppliedReqId")=="move-shell");
    assert(str(get(parse_object(farm::changeRequest(stamp)).get(),"payload"),"farmEpoch")=="390000000000000001");
    return 0;
  }
  assert(frame->objects.size()==2 && frame->objects[0].x==112 && frame->objects[0].y==181);
  assert(frame->objects[1].x==92 && frame->objects[1].y==206);
  if(phase=="resume"){
    assert(!reef::starterCommitPending() && !reef::starterBlocksFarmAdmission());
    assert(frame->fish.empty() && revision==2 && cJSON_GetArraySize(get(composition,"fish"))==0);
    assert(farm::visual()->batches.size()==1 && farm::visual()->batches[0].sprite);
    auto state=snapshot();
    auto *farmState=get(state.get(),"fishFarmState");
    auto *fish=cJSON_GetArrayItem(get(farmState,"fish"),0);
    assert(str(farmState,"stateRevision")=="1" && str(farmState,"lastResultSeq")=="1");
    assert(str(fish,"stage")=="MATURE" && get(fish,"growthPermille")->valueint==1000);
    assert(str(get(fish,"resource"),"assetKey")=="reef-v2-clownfish" && !farm::visual()->batches[0].batch.canFeed());
    assert(farm::changeRequest(stamp).empty() && reef::starterMessage(1000,stamp).empty());
    // 改动扇贝壳时不得改动养成批次。随后捞空，验证新业务从第 2 条开始。
    auto cmd=parse_object(R"({"expectedLayoutRevision":2,"expectedLayoutEpoch":")"+epoch+R"("})");
    auto *copy=cJSON_Duplicate(composition,true);
    cJSON_AddItemToObject(cmd.get(),"composition",copy);
    cJSON_SetNumberValue(cJSON_GetObjectItem(cJSON_GetArrayItem(get(copy,"objects"),1),"x"),89);
    assert(!reef::submit("move-shell",cmd.get()) && reef::takeResult().code=="DONE");
    auto op=action(1,farm::Action::Harvest);
    op.epoch=390000000000000001ULL;
    op.species=species;
    apply(op);
    const auto caught=parse_object(farm::changeRequest(stamp));
    const auto *row=cJSON_GetArrayItem(changes(caught),0);
    assert(str(row,"kind")=="HARVEST" && str(row,"seq")=="2");
    assert(str(cJSON_GetArrayItem(get(row,"catches"),0),"batchId")=="390000000000000002");
    farm::StarterGrant replay;
    auto payload=parse_object(grant);
    assert(farm::readStarterGrant(payload.get(),{"389854622027612160","reef-v2-clownfish"},replay));
    assert(farm::registerStarter(replay) && farm::visual()->batches.empty());
    return 0;
  }
  assert(!farm::visual() && revision==1 && !get(layout,"lastAppliedReqId") && frame->fish.size()==6);
  assert(reef::starterBlocksFarmAdmission());
  auto packet=reef::starterMessage(1000,stamp);
  auto first=parse_object(packet);
  assert(first && cJSON_GetArraySize(changes(first))==1 && !get(get(first.get(),"payload"),"farmEpoch"));
  const auto *row=cJSON_GetArrayItem(changes(first),0);
  assert(str(row,"kind")=="STARTER" && str(row,"seq")=="1" && get(row,"count")->valueint==1);
  assert(str(get(row,"resource"),"artifactId")=="389854622027612160");
  assert(str(get(row,"resource"),"assetKey")=="reef-v2-clownfish");
  const auto firstId=str(first.get(),"reqId");
  if(phase=="start"){
    std::ofstream(directory+"/request")<<packet;
    std::ofstream(directory+"/epoch")<<epoch;
    return 0;
  }
  if(phase=="already"||phase=="ineligible"){
    auto doc=parse_object(phase=="already"?
        reply(firstId,farm::kReportFarm,R"({"status":"ALREADY_REGISTERED","acknowledgedSeq":"1"})"):
        R"({"schemaVersion":1,"ts":1797652800,"reqId":")"+firstId+R"(","type":"reportFishFarmChanges","ok":false,"code":"STARTER_NOT_ELIGIBLE"})");
    assert(reef::acceptStarterResponse(doc.get(),1001));
    assert(reef::starterMessage(1002,stamp).empty() && !reef::starterBlocksFarmAdmission());
    assert(!farm::visual() && reef::frame()->fish.empty());
    return 0;
  }
  // 复用保存的请求，只有服务端明确拒绝后才更换身份。
  std::string original;
  std::getline(std::ifstream(directory+"/request"),original);
  assert(packet==original && reef::starterMessage(6000,stamp+10)==packet);
  auto error=parse_object(R"({"schemaVersion":1,"ts":1797652800,"reqId":")"+firstId+
      R"(","type":"reportFishFarmChanges","ok":false,"code":"A0321"})");
  assert(reef::acceptStarterResponse(error.get(),6100) && reef::starterBlocksFarmAdmission());
  reef::starterSessionStarted();
  const auto retry=parse_object(reef::starterMessage(7000,stamp+11));
  auto req=str(retry.get(),"reqId");
  assert(req!=firstId);
  auto stale=parse_object(reply(firstId,farm::kReportFarm,grant));
  assert(!reef::acceptStarterResponse(stale.get(),7100));
  auto invalid=grant;
  invalid.replace(invalid.find(std::to_string(species)),18,"389870154726506497");
  auto wrong=parse_object(reply(req,farm::kReportFarm,invalid));
  assert(reef::acceptStarterResponse(wrong.get(),7200) && !reef::starterCommitPending());
  auto ok=parse_object(reply(req,farm::kReportFarm,grant));
  assert(reef::acceptStarterResponse(ok.get(),7300));
  failSceneWrite=phase=="scene-failure";
  failFarmWrite=phase=="farm-failure";
  assert(reef::starterMessage(7400,stamp+12).empty() && reef::starterCommitPending());
  assert(bool(farm::visual())==failSceneWrite);
  return 0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--idf-path", default=os.environ.get("IDF_PATH"))
    args = parser.parse_args()
    if not args.idf_path:
        parser.error("请传入 --idf-path 或先激活 ESP-IDF")
    cjson = Path(args.idf_path) / "components/json/cJSON"
    main_dir = ROOT / "esp-idf/main"
    with tempfile.TemporaryDirectory(prefix="reef-farm-test-") as tmp:
        work = Path(tmp)
        (work / "freertos").mkdir()
        (work / "sdk_mock.h").write_text(SDK, encoding="utf-8")
        for header in (
            "esp_crt_bundle.h", "esp_http_client.h", "esp_heap_caps.h", "esp_log.h",
            "esp_partition.h", "esp_random.h", "esp_spiffs.h", "esp_timer.h", "nvs.h",
            "freertos/FreeRTOS.h", "freertos/task.h",
        ):
            (work / header).write_text('#include "sdk_mock.h"\n', encoding="utf-8")
        (work / "test.cpp").write_text(TEST, encoding="utf-8")

        (work / "esp_rom_crc.h").write_text(CRC, encoding="utf-8")
        # 读取本次固件嵌入的属性原文，复用真实的包校验和装载路径。
        asset = main_dir.parent / "factory-attributes.json"
        symbol = "_binary_factory_attributes_json"
        (work / "starter.S").write_text(
            f'.section .rodata\n.global {symbol}_start, {symbol}_end\n'
            f'{symbol}_start:\n.incbin "{asset}"\n{symbol}_end:\n'
            '.section .note.GNU-stack,"",@progbits\n', encoding="utf-8")
        for name, source in (
            ("json.o", cjson / "cJSON.c"),
            ("bounded.o", main_dir / "services/bounded_json.c"),
        ):
            subprocess.run(["cc", "-std=c11", "-I", str(cjson), "-c", str(source), "-o", name],
                           check=True, cwd=work)
        sources = [
            main_dir / name for name in (
                "reef_assets.cpp", "reef_scene.cpp", "reef_farm_state.cpp",
                "reef_farm_codec.cpp", "reef_farm.cpp", "reef_archive.cpp", "reef_raq.cpp",
                "services/mqtt_protocol.cpp",
            )
        ]
        subprocess.run(
            ["c++", "-std=c++17", "-O1", "-g", "-pthread", "-I", tmp, "-I", str(cjson),
             "-I", str(main_dir), *map(str, sources), "test.cpp", "starter.S", "json.o", "bounded.o",
             "-Wl,--wrap=fopen,--wrap=opendir,--wrap=unlink,--wrap=rename,--wrap=stat,--wrap=gettimeofday", "-o", "test"],
            check=True, cwd=work,
        )

        for case in ("farm-failure", "scene-failure", "already", "ineligible"):
            folder = work / case
            shutil.copytree(main_dir.parent / "factory", folder)
            phases = ("start", case, "resume", "empty") if case.endswith("-failure") else (case,)
            for phase in phases:
                subprocess.run([str(work / "test"), phase, str(folder)], check=True, cwd=work)
                if phase in ("resume", "empty"):
                    assert (folder / "epoch").read_bytes() in (folder / "nvs-layout_rgb1").read_bytes()
                if phase in ("resume", "empty", "already", "ineligible"):
                    assert not (folder / "nvs-starter_pkt_v1").exists()
            print(f"STARTER {case} passed")


if __name__ == "__main__":
    main()
