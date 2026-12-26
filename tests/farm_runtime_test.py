#!/usr/bin/env python3
"""用真实固件代码和可控的 ESP-IDF I/O，在主机复现断网、重启和资源安装失败。"""
import argparse
import os
from pathlib import Path
import json
import shutil
import subprocess
import tempfile
from zipfile import ZipFile

from archive_test import CRC

ROOT = Path(__file__).resolve().parents[1]

# 只模拟 SDK 边界。场景任务、资源解析、文件写入、NVS 切换流程及 MQTT JSON 均使用固件源码。
SDK = r"""
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>

using esp_err_t = int;
using esp_http_client_handle_t = void *;
using nvs_handle_t = int;
using TaskHandle_t = void *;
inline constexpr int ESP_OK = 0, ESP_ERR_NVS_NOT_FOUND = 1, NVS_READWRITE = 0;
inline constexpr int ESP_PARTITION_TYPE_DATA = 0, ESP_PARTITION_SUBTYPE_DATA_SPIFFS = 0;
inline constexpr int pdTRUE = 1, pdPASS = 1, MALLOC_CAP_8BIT = 0, MALLOC_CAP_INTERNAL = 0;

extern std::string directory;
extern uint64_t clockMs;
extern unsigned downloadAttempts;
extern std::string downloadBody;
extern size_t downloadOffset;
extern bool failSceneWrite, failFarmWrite;
void observeDownload();

inline int64_t esp_timer_get_time() { return clockMs * 1000; }
inline void esp_fill_random(void *ptr, size_t n) {
  static uint8_t byte = 0x2a;
  std::memset(ptr, byte++, n);
}
inline size_t heap_caps_get_free_size(int) { return 96 * 1024; }
inline size_t heap_caps_get_largest_free_block(int) { return 80 * 1024; }
inline size_t heap_caps_get_minimum_free_size(int) { return heap_caps_get_free_size(0); }
inline const char *esp_err_to_name(int) { return "fake I/O error"; }

#define ESP_LOGW(...)
#define ESP_LOGE(...)
#define ESP_LOGI(...)
#define pdMS_TO_TICKS(n) (n)

struct esp_partition_t { size_t size; };
inline const esp_partition_t *esp_partition_find_first(int, int, const char *) { return nullptr; }
inline int esp_partition_read(const esp_partition_t *, size_t, void *, size_t) { return -1; }
struct esp_vfs_spiffs_conf_t {
  const char *base_path, *partition_label;
  int max_files;
  bool format_if_mount_failed;
};
inline int esp_vfs_spiffs_register(const esp_vfs_spiffs_conf_t *) { return ESP_OK; }
// 用真实分区大小提供暂存上限，固件另按扫描到的包总字节数扣除缓存占用。
inline int esp_spiffs_info(const char *, size_t *total, size_t *used) {
  *total = 0x15e000;
  *used = 0;
  return ESP_OK;
}

inline int nvs_open(const char *, int, nvs_handle_t *out) { *out = 1; return ESP_OK; }
inline void nvs_close(nvs_handle_t) {}
inline int nvs_commit(nvs_handle_t) { return ESP_OK; }
inline int nvs_get_blob(nvs_handle_t, const char *key, void *out, size_t *size) {
  std::ifstream in(directory + "/nvs-" + key, std::ios::binary | std::ios::ate);
  if (!in) return ESP_ERR_NVS_NOT_FOUND;
  const size_t length = size_t(in.tellg());
  if (out && length > *size) return -1;
  *size = length;
  if (out) {
    in.seekg(0);
    if (!in.read(static_cast<char *>(out), length)) return -1;
  }
  return ESP_OK;
}
inline int nvs_set_blob(nvs_handle_t, const char *key, const void *data, size_t size) {
  if ((failSceneWrite && (std::strcmp(key, "layout_v1") == 0 || std::strcmp(key, "layout_rgb1") == 0)) ||
      (failFarmWrite && std::strcmp(key, "active") == 0)) return -1;
  std::ofstream out(directory + "/nvs-" + key, std::ios::binary);
  return out.write(static_cast<const char *>(data), size) ? ESP_OK : -1;
}
inline int nvs_get_u8(nvs_handle_t nvs, const char *key, uint8_t *value) {
  size_t size = 1;
  return nvs_get_blob(nvs, key, value, &size);
}
inline int nvs_set_u8(nvs_handle_t nvs, const char *key, uint8_t value) {
  return nvs_set_blob(nvs, key, &value, 1);
}

inline int xTaskCreate(void (*fn)(void *), const char *, int, void *arg, int, void *) {
  fn(arg);
  return pdPASS;
}
inline void vTaskDelete(TaskHandle_t) {}
inline void xTaskNotifyGive(TaskHandle_t) {}
inline TaskHandle_t xTaskGetCurrentTaskHandle() { return reinterpret_cast<TaskHandle_t>(1); }
unsigned ulTaskNotifyTake(int, int);

inline esp_err_t esp_crt_bundle_attach(void *) { return ESP_OK; }
struct esp_http_client_config_t {
  const char *url;
  esp_err_t (*crt_bundle_attach)(void *);
  bool disable_auto_redirect;
  int timeout_ms, buffer_size;
};
inline void *esp_http_client_init(const esp_http_client_config_t *) { return reinterpret_cast<void *>(1); }
inline int esp_http_client_open(void *, int) {
  ++downloadAttempts;
  downloadOffset = 0;
  return downloadBody.empty() ? -1 : ESP_OK;
}
inline int64_t esp_http_client_fetch_headers(void *) { return downloadBody.size(); }
inline int esp_http_client_get_status_code(void *) { return 200; }
inline bool esp_http_client_is_chunked_response(void *) { return false; }
inline int esp_http_client_get_errno(void *) { return 0; }
inline int esp_http_client_get_and_clear_last_tls_error(void *, int *, int *) { return ESP_OK; }
inline int esp_http_client_read(void *, char *out, int count) {
  observeDownload();
  const size_t length = std::min(size_t(count), downloadBody.size() - downloadOffset);
  std::memcpy(out, downloadBody.data() + downloadOffset, length);
  downloadOffset += length;
  return length;
}
inline bool esp_http_client_is_complete_data_received(void *) {
  return downloadOffset == downloadBody.size();
}
inline void esp_http_client_cleanup(void *) {}
// 模拟首绑回执落盘后清除 NVS 键。
inline int nvs_erase_key(nvs_handle_t, const char *key) {
  return std::remove((directory+"/nvs-"+key).c_str()) ? ESP_ERR_NVS_NOT_FOUND : ESP_OK;
}
"""

HOST = r"""
#include "sdk_mock.h"

#include <cassert>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "reef_farm.h"
#include "reef_archive.h"
#include "services/mqtt_protocol.h"

namespace farm = reef::farm;
using mqtt_protocol::parse_object;
using mqtt_protocol::Json;
std::string directory;
uint64_t clockMs = 0, wall = 0;
unsigned downloadAttempts = 0;
std::string downloadBody;
size_t downloadOffset = 0;
bool failSceneWrite = false, failFarmWrite = false, failFishRename = false;
std::vector<int> downloadSamples;

void observeDownload() {
  // 同步任务的模拟 HTTP 调用之间观察真实进度，避免只验证最终 100%。
  const auto sample = reef::pendingProgress();
  if (sample.id == "good-scene") downloadSamples.push_back(sample.percent);
}

// 把固件 SPIFFS 的绝对挂载路径映射到本次测试的临时目录。
std::string mapped(const char *path) {
  const std::string name(path);
  return name.compare(0, 5, "/reef") == 0 ? directory + name.substr(5) : name;
}
extern "C" FILE *__real_fopen(const char *, const char *);
extern "C" DIR *__real_opendir(const char *);
extern "C" int __real_unlink(const char *);
extern "C" int __real_rename(const char *, const char *);
extern "C" int __real_stat(const char *, struct stat *);
extern "C" FILE *__wrap_fopen(const char *path, const char *mode) {
  return __real_fopen(mapped(path).c_str(), mode);
}
extern "C" DIR *__wrap_opendir(const char *path) { return __real_opendir(mapped(path).c_str()); }
extern "C" int __wrap_unlink(const char *path) { return __real_unlink(mapped(path).c_str()); }
extern "C" int __wrap_rename(const char *from, const char *to) {
  if (failFishRename && std::string_view(to) == "/reef/203.rzp") { errno = EIO; return -1; }
  return __real_rename(mapped(from).c_str(), mapped(to).c_str());
}
extern "C" int __wrap_stat(const char *path, struct stat *out) {
  return __real_stat(mapped(path).c_str(), out);
}
extern "C" int __wrap_gettimeofday(timeval *out, void *) {
  out->tv_sec = wall / 1000;
  out->tv_usec = (wall % 1000) * 1000;
  return 0;
}

const cJSON *get(const cJSON *doc, const char *key) {
  return cJSON_GetObjectItemCaseSensitive(doc, key);
}
std::string str(const cJSON *doc, const char *key) {
  const auto *item = get(doc, key);
  assert(cJSON_IsString(item));
  return item->valuestring;
}
std::string reply(const std::string &id, const std::string &type, const std::string &payload) {
  return R"({"schemaVersion":1,"ts":1796716802,"ok":true,"code":"DONE","type":")" +
         type + R"(","reqId":")" + id + R"(","payload":)" + payload + "}";
}

// 取址成功，HTTPS 打开失败。此时应保留旧布局，并在已接单投放上产生可靠失败。
unsigned ulTaskNotifyTake(int, int) {
  auto req = parse_object(reef::lookupMessage(clockMs));
  assert(req && str(req.get(), "type") == reef::kLookup);
  const auto *ids = get(get(req.get(), "payload"), "artifactIds");
  assert(cJSON_GetArraySize(ids) == 1);
  const std::string artifact = cJSON_GetArrayItem(ids, 0)->valuestring;
  auto res = parse_object(reply(str(req.get(), "reqId"), reef::kLookup,
      R"({"items":[{"artifactId":")" + artifact + R"(","downloadUrl":"https://server.invalid/material"}]})"));
  assert(reef::acceptLookup(res.get()));
  return 1;
}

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

constexpr uint64_t startWall = 1796716800000ULL;
std::string id(unsigned number) {
  char buffer[37];
  std::snprintf(buffer, sizeof buffer, "00000000-0000-4000-8000-%012u", number);
  return buffer;
}

farm::Operation release(unsigned op, uint64_t batch, int count, int grow, int boost, int maxFeeds) {
  return {id(op), 2, startWall / 1000 + op, farm::Action::Release, batch, 77, count,
          {"389854622027612160", "reef-v2-clownfish"},
          {1, 12, grow, boost, maxFeeds, 12, 48}};
}

farm::Operation action(unsigned number, farm::Action type) {
  farm::Operation op;
  op.id = id(number);
  op.epoch = 2;
  op.stamp = startWall / 1000 + number;
  op.action = type;
  if (type == farm::Action::Feed) op.quantity = 5;
  return op;
}

void apply(const farm::Operation &op, const char *expected = "DONE") {
  assert(farm::admit(op) == "ACCEPTED");
  assert(farm::acceptanceDue() == op.id);
  farm::accepted(op.id);
  farm::drive();
  auto installed = reef::takeResult();
  if (installed.farmAsset) {
    farm::completeInstallation(std::move(installed));
    farm::drive();
  }
  assert(farm::pendingAck().id == op.id && farm::pendingAck().code == expected);
  farm::clearAck(op.id);
  assert(farm::admit(op) == expected);
}

void setTime(uint64_t monotonic, uint64_t absoluteWall) {
  clockMs = monotonic;
  wall = absoluteWall;
}

const cJSON *changes(const Json &doc) {
  assert(doc);
  return get(get(doc.get(), "payload"), "changes");
}

void ack(const std::string &request, const std::string &seqJson) {
  auto src = parse_object(request);
  auto res = parse_object(reply(str(src.get(), "reqId"), farm::kReportFarm,
      R"({"acknowledgedSeq":)" + seqJson + "}"));
  assert(farm::acceptResponse(res.get()));
}

Json snapshot() {
  Json doc(cJSON_CreateObject(), cJSON_Delete);
  farm::ReportCursor cursor;
  assert(farm::addReport(doc.get(), {}, cursor));
  return doc;
}

"""

TEST = HOST + r"""
// 验证新机装入包内真实产物和首报，本地成鱼展示不占用 Core 批次。
// 将设备的压缩缓存还原为原始 ZIP，模拟服务端返回的内容。校验仍由固件负责。
std::string original(const char *name) {
  auto *file = fopen((directory + "/" + name).c_str(), "rb");
  reef::Archive archive;
  assert(file && archive.open(file));
  std::string bytes(archive.size, '\0');
  assert(archive.read(file, nullptr, 0, bytes.data(), bytes.size()));
  fclose(file);
  return bytes;
}

void sceneTransaction() {
  const auto layout = reef::frame();
  const auto fish = farm::visual();
  Json telemetry(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor cursor;
  assert(reef::addReport(telemetry.get(), {}, cursor));
  const auto *scene = get(telemetry.get(), "sceneLayout");
  const auto epoch = str(scene, "layoutEpoch");
  const auto prefix = R"({"expectedLayoutRevision":1,"expectedLayoutEpoch":")" + epoch +
                      R"(","composition":{"objects":[],"fish":[],"scene":)";
  auto bad = parse_object(prefix + R"({"artifactId":"108","assetKey":"reef-v2-deep-reef"}}})");
  assert(reef::validCommand("failed-scene", bad.get()));
  assert(!reef::submit("failed-scene", bad.get()));
  assert(reef::takeResult().code == "DOWNLOAD_FAILED" && downloadAttempts == 1);
  assert(reef::frame() == layout && farm::visual() == fish);
  // 下载字节完整但 ZIP 包非法，验证真正进入安装校验后的回滚路径。
  downloadBody = "invalid ZIP content";
  assert(!reef::submit("failed-install", bad.get()));
  assert(reef::takeResult().code == "RESOURCE_INVALID" && downloadAttempts == 2);
  assert(reef::frame() == layout && farm::visual() == fish);
  assert(!std::ifstream(directory + "/.incoming"));
  downloadBody.clear();
  assert(reef::pendingProgress().id == "failed-install" &&
         std::string(reef::pendingProgress().stage) == "DOWNLOADING");
  // seq、布局版本以及鱼群快照仅在对应事务真正提交时改变。
  downloadBody = original("389864960701759489.rzp");
  auto good = parse_object(prefix + R"({"artifactId":"108","assetKey":"reef-v2-deep-reef"}}})");
  const int firstPercent = int(reef::kArchiveBlock) * 100 / int(downloadBody.size());
  assert(!reef::submit("good-scene", good.get()));
  assert(reef::takeResult().code == "DONE" && reef::frame() != layout);
  assert(farm::visual() == fish && reef::frame()->fish.empty());
  assert(downloadSamples.size() > 2 && downloadSamples[0] == -1 &&
         downloadSamples[1] == firstPercent && std::is_sorted(downloadSamples.begin(), downloadSamples.end()));
  for (const char *stage : {"DOWNLOADING", "INSTALLING", "CONFIRMING"}) {
    const auto sample = reef::pendingProgress();
    assert(sample.id == "good-scene" && sample.stage && std::string(sample.stage) == stage);
    Json outgoing(cJSON_CreateObject(), cJSON_Delete);
    assert(reef::addProgress(outgoing.get(), sample));
    const auto *value = get(outgoing.get(), "sceneApplyProgress");
    const auto *percent = get(value, "progressPercent");
    if (std::string(stage) == "DOWNLOADING") assert(cJSON_IsNumber(percent) && percent->valueint == 100);
    else assert(!percent);
    reef::clearProgress(sample);
  }
  assert(!reef::pendingProgress().stage);

  // 串口探测与业务任务共享下载链，包通过校验后也不会入库。
  downloadBody = original("389854622027612160.zip");
  assert(!reef::probeResource({"109", "reef-v2-clownfish"}, false));
  assert(reef::takeResult().id.empty());
  assert(!std::ifstream(directory + "/109.rzp") && !std::ifstream(directory + "/.incoming"));
  assert(farm::visual() == fish);
  downloadBody.clear();
  reef::rendered(reef::frame());
  telemetry.reset(cJSON_CreateObject());
  assert(reef::addReport(telemetry.get(), {}, cursor));
  assert(str(get(telemetry.get(), "sceneLayout"), "lastAppliedReqId") == "good-scene");
  assert(get(get(telemetry.get(), "sceneLayout"), "layoutRevision")->valueint == 2);
}

void seed() {
  setTime(0, startWall);
  farm::clockSynchronized();
  apply(release(1, 101, 2, 10, 6, 1));
  const auto first = farm::changeRequest(startWall / 1000);
  assert(!first.empty() && farm::changeRequest(startWall / 1000 + 5).empty());
  farm::reportSessionStarted();
  assert(farm::changeRequest(startWall / 1000 + 5) == first);
  std::ofstream(directory + "/first-packet") << first;

  setTime(3000, startWall + 3000);
  apply(release(2, 102, 1, 22, 3, 1));
  setTime(5000, startWall + 5000);
  assert(farm::visual()->feeding.id == 0);
  apply(action(3, farm::Action::Feed));
  auto screen = farm::visual();
  assert(screen->feeding.id && screen->feeding.atMs == 5000);
  assert(screen->feeding.batches[0] == 101 && screen->feeding.batches[1] == 102);
  assert(farm::admit(action(3, farm::Action::Feed)) == "DONE" && farm::visual() == screen);
  assert(screen->batches.size() == 2);
  assert(screen->batches[0].batch.id == 101 && screen->batches[0].batch.mature);
  assert(screen->batches[1].batch.id == 102 && screen->batches[1].batch.agedMs == 5000);
  assert(screen->batches[1].batch.feeds == 1 && screen->batches[1].batch.canFeed());
  assert(screen->batches[1].batch.widthAt(1000) > screen->batches[1].batch.rules.juvenileWidth);
  sceneTransaction();

  setTime(6000, startWall + 6000);
  auto harvest = action(4, farm::Action::Harvest);
  harvest.species = 77;
  apply(harvest);
  assert(farm::visual()->batches.size() == 1 && farm::visual()->batches[0].batch.id == 102);
  auto missing = release(5, 105, 1, 10, 6, 1);
  missing.resource = {"105", "reef-v2-clownfish"};
  const auto layout = reef::frame();
  apply(missing, "DOWNLOAD_FAILED");
  assert(reef::frame() == layout && farm::visual()->batches.size() == 1);
  setTime(8000, startWall + 8000);
  farm::checkpoint();
  // 模拟 ACCEPTED 已发送、执行前突然掉电。第二个进程从同一目录恢复。
  auto pending = release(6, 106, 1, 10, 6, 1);
  assert(farm::admit(pending) == "ACCEPTED");
  assert(farm::acceptanceDue() == pending.id);
  farm::accepted(pending.id);
  std::puts("PASS release, same-species batches, feed cost vs boost, duplicate, scene success and HTTPS failure");
}

void resume() {
  assert(farm::visual()->feeding.id == 0);
  assert(farm::visual()->batches.size() == 1 && farm::visual()->batches[0].sprite);
  assert(farm::visual()->batches[0].batch.agedMs == 8000);
  setTime(1000, startWall + 29000);
  farm::tick(clockMs);
  assert(farm::pendingAck().code == "INTERRUPTED");
  assert(!farm::visual()->batches[0].batch.mature);
  assert(farm::admit(release(6, 106, 1, 10, 6, 1)) == "INTERRUPTED");

  std::ifstream in(directory + "/first-packet");
  const std::string prior((std::istreambuf_iterator<char>(in)), {});
  const auto first = farm::changeRequest(startWall / 1000 + 30);
  assert(!prior.empty() && first == prior);
  ack(first, "1");  // 模型要求十进制字符串。
  ack(first, R"("2")");  // 不能越过这批已发送的范围。
  farm::reportSessionStarted();
  assert(farm::changeRequest(startWall / 1000 + 30) == first);
  ack(first, R"("1")");

  // 首次可信校时补算，先前未校时阶段保留原始年龄和本次开机单调量。
  farm::clockSynchronized();
  farm::tick(clockMs);
  auto snap = snapshot();
  const auto *farmState = get(snap.get(), "fishFarmState");
  assert(cJSON_IsString(get(farmState, "stateRevision")) && cJSON_IsFalse(get(farmState, "canFeed")));
  const auto *fish = cJSON_GetArrayItem(get(farmState, "fish"), 0);
  assert(str(fish, "stage") == "MATURE" && get(fish, "growthPermille")->valueint == 1000);
  auto packet = farm::changeRequest(startWall / 1000 + 30);
  auto report = parse_object(packet);
  const auto *rows = changes(report);
  assert(cJSON_GetArraySize(rows) == 7);
  assert(str(cJSON_GetArrayItem(rows, 0), "seq") == "2");
  auto *matured = cJSON_GetArrayItem(rows, 2);
  assert(str(matured, "kind") == "MATURED" && str(matured, "batchId") == "101");
  assert(!get(matured, "operationId") && !get(matured, "applied"));
  auto *harvest = cJSON_GetArrayItem(rows, 3);
  assert(str(harvest, "kind") == "HARVEST");
  auto *caught = cJSON_GetArrayItem(get(harvest, "catches"), 0);
  assert(str(caught, "batchId") == "101" && get(caught, "count")->valueint == 2);
  auto *failure = cJSON_GetArrayItem(rows, 4);
  assert(str(failure, "kind") == "RELEASE" && str(failure, "batchId") == "105" &&
         cJSON_IsFalse(get(failure, "applied")) && str(failure, "error") == "DOWNLOAD_FAILED");
  assert(str(cJSON_GetArrayItem(rows, 5), "error") == "INTERRUPTED");
  assert(str(cJSON_GetArrayItem(rows, 6), "batchId") == "102");
  ack(packet, R"("8")");
  assert(farm::changeRequest(startWall / 1000 + 30).empty());
  apply(action(7, farm::Action::Harvest));
  snap = snapshot();
  assert(cJSON_GetArraySize(get(get(snap.get(), "fishFarmState"), "fish")) == 0);

  auto rebinding = release(1, 201, 1, 1, 1, 0);
  rebinding.epoch = 3;
  apply(rebinding);
  assert(farm::admit(release(2, 102, 1, 22, 3, 1)) == "STALE_FARM_EPOCH");
  const auto rebindingPacket = farm::changeRequest(startWall / 1000 + 30);
  report = parse_object(rebindingPacket);
  assert(str(get(report.get(), "payload"), "farmEpoch") == "3");
  assert(str(cJSON_GetArrayItem(changes(report), 0), "seq") == "1");

  // 随后不送任何下行命令也能自然成熟，再由同一个可靠发送入口补报。
  setTime(clockMs + 1000, wall + 1000);
  farm::tick(clockMs);
  assert(farm::visual()->batches[0].batch.mature);
  ack(rebindingPacket, R"("1")");
  report = parse_object(farm::changeRequest(startWall / 1000 + 31));
  assert(str(cJSON_GetArrayItem(changes(report), 0), "kind") == "MATURED");
  std::puts("PASS restart, trusted time, exact resend, ACK cleanup, mature before harvest, binding isolation, offline growth");
}

// 无鱼、无已受理操作的设备也会生成可用于回收鱼苗的快照。
void recoverySnapshot() {
  setTime(0, startWall + 40000);
  farm::clockSynchronized();
  auto initial = snapshot();
  const auto *empty = get(initial.get(), "fishFarmState");
  assert(str(empty, "farmEpoch") == "0" && str(empty, "stateRevision") == "0");
  assert(cJSON_IsString(get(empty, "pendingOperationId")) && str(empty, "pendingOperationId").empty());
  assert(str(empty, "lastResultSeq") == "0" && cJSON_GetArraySize(get(empty, "fish")) == 0);
  assert(farm::admit(release(1, 101, 2, 600, 6, 1)) == "STALE_OPERATION");
  auto current = release(2, 102, 2, 600, 6, 1);
  current.stamp = wall / 1000;
  assert(farm::admit(current) == "ACCEPTED");
  auto pending = snapshot();
  assert(str(get(pending.get(), "fishFarmState"), "pendingOperationId") == current.id);
  setTime(5001, startWall + 45001);
  farm::tick(clockMs);
  auto expired = snapshot();
  const auto *proof = get(expired.get(), "fishFarmState");
  assert(str(proof, "pendingOperationId").empty() && str(proof, "lastResultSeq") == "1");
  assert(cJSON_GetArraySize(get(proof, "fish")) == 0);
}

void bounds() {
  farm::Operation op;
  const auto prefix = R"({"farmEpoch":"2","action":"FEED","operationId":")" + id(1) + R"(","quantity":)";
  auto body = parse_object(prefix + "5}");
  assert(farm::readOperation(id(1), body.get(), op) && op.quantity == 5);
  assert(!farm::readOperation(id(2), body.get(), op));
  body = parse_object(prefix + "5.5}");
  assert(!farm::readOperation(id(1), body.get(), op));
  body = parse_object(prefix + R"("5"})");
  assert(!farm::readOperation(id(1), body.get(), op));

  for (unsigned i = 1; i <= 34; ++i) apply(action(i, farm::Action::Feed), "NO_FEEDABLE_FISH");
  auto packet = farm::changeRequest(startWall / 1000);
  auto report = parse_object(packet);
  assert(packet.size() <= mqtt_protocol::kMaxMessageBytes && cJSON_GetArraySize(changes(report)) == 32);
  ack(packet, R"("32")");
  packet = farm::changeRequest(startWall / 1000);
  report = parse_object(packet);
  assert(cJSON_GetArraySize(changes(report)) == 2);
  assert(str(cJSON_GetArrayItem(changes(report), 0), "seq") == "33");
  assert(farm::admit(action(1, farm::Action::Feed)) == "NO_FEEDABLE_FISH");
  std::puts("PASS model input types, 32-item request bound, and dedup after business acknowledgement");
}

void acceptQueue() {
  const auto pending = release(1, 101, 1, 100, 1, 10);
  assert(farm::admit(pending) == "ACCEPTED");
  assert(farm::acceptanceDue() == pending.id);  // 首次 SDK enqueue 模拟返回 -1。
  farm::drive();
  assert(farm::visual()->batches.empty() && farm::pendingAck().id.empty());
  assert(farm::acceptanceDue().empty());
  setTime(250, startWall + 250);
  assert(farm::acceptanceDue() == pending.id);
  setTime(4999, startWall + 4999);
  assert(farm::admit(pending) == "ACCEPTED");  // 重投不重新开始五秒截止时间。
  assert(farm::admit(release(2, 102, 1, 100, 1, 10)) == "BUSY");
  setTime(5000, startWall + 5000);
  farm::tick(clockMs);
  assert(farm::visual()->batches.empty());
  assert(farm::pendingAck().id == pending.id && farm::pendingAck().code == "ACCEPT_ACK_TIMEOUT");
  assert(farm::admit(pending) == "ACCEPT_ACK_TIMEOUT");
  auto packet = farm::changeRequest(startWall / 1000 + 5);
  auto parsed = parse_object(packet);
  const auto *error = cJSON_GetArrayItem(changes(parsed), 0);
  assert(str(error, "operationId") == pending.id && str(error, "batchId") == "101");
  assert(cJSON_IsFalse(get(error, "applied")) && str(error, "error") == "ACCEPT_ACK_TIMEOUT");
  ack(packet, R"("1")");

  const auto second = release(2, 102, 1, 100, 1, 10);
  assert(farm::admit(second) == "ACCEPTED");
  assert(farm::acceptanceDue() == second.id);  // 第一次入队失败，下一次入队成功。
  setTime(5250, startWall + 5250);
  assert(farm::acceptanceDue() == second.id);
  farm::accepted(second.id);
  farm::drive();
  auto installed = reef::takeResult();
  assert(installed.farmAsset);
  farm::completeInstallation(std::move(installed));
  farm::drive();
  assert(farm::visual()->batches.size() == 1 && farm::admit(second) == "DONE");
  std::puts("PASS ACCEPTED enqueue recovery, timeout failure, retry deadline, and next operation");
}

void finishAndConfirm(const farm::Operation &op, uint64_t expectedSeq, const char *expected = "DONE") {
  apply(op, expected);
  const auto packet = farm::changeRequest(startWall / 1000 + 1000);
  auto doc = parse_object(packet);
  const auto *rows = changes(doc);
  assert(cJSON_GetArraySize(rows) == 1);
  assert(str(cJSON_GetArrayItem(rows, 0), "seq") == std::to_string(expectedSeq));
  ack(packet, "\"" + std::to_string(expectedSeq) + "\"");
}

// 真实开局素材向左，旧素材向右，未知素材保持原图。尾摆共用不加帧的原始中间姿态。
void feedUnlimited(bool resumed) {
  if (!resumed) {
    apply(release(1, 101, 1, 12, 3, 0));
    apply(action(2, farm::Action::Feed));
    apply(action(3, farm::Action::Feed));
    assert(farm::visual()->batches.front().batch.feeds == 2);
    assert(cJSON_IsTrue(get(get(snapshot().get(), "fishFarmState"), "canFeed")));
    return;
  }
  assert(farm::visual()->batches.front().batch.feeds == 2);
  assert(farm::visual()->feeding.id == 0);
  assert(cJSON_IsTrue(get(get(snapshot().get(), "fishFarmState"), "canFeed")));
  apply(action(4, farm::Action::Feed));
  setTime(1000, startWall + 1000);
  apply(action(5, farm::Action::Feed));
  const auto screen = farm::visual();
  assert(screen->batches.front().batch.mature && screen->batches.front().batch.feeds == 4);
  assert(screen->feeding.batches[0] == 101);
  assert(cJSON_IsFalse(get(get(snapshot().get(), "fishFarmState"), "canFeed")));
  apply(action(6, farm::Action::Feed), "NO_FEEDABLE_FISH");
  assert(farm::visual()->feeding.id == screen->feeding.id);
  std::puts("PASS unlimited juvenile feeds survive restart and stop at maturity");
}

void retention() {
  finishAndConfirm(release(1, 101, 1, 60000, 1, 1000), 1);
  // 使用一个长成长批次，连续完成真实成功的 FEED，确保确认后的旧日志可回收。
  for (unsigned i = 2; i <= 192; ++i) {
    setTime(i * 1000, startWall + i * 1000);
    finishAndConfirm(action(i, farm::Action::Feed), i);
  }
  assert(farm::visual()->batches[0].batch.feeds == 191);
  assert(farm::admit(action(192, farm::Action::Feed), false) == "DONE");
  assert(farm::admit(action(193, farm::Action::Feed), false) == "BUSY");
  assert(farm::admit(action(2, farm::Action::Feed)) == "STALE_OPERATION");
  assert(farm::visual()->batches[0].batch.feeds == 191);
  std::puts("PASS 192 successful operations, recent replay, and expired replay rejection");
}

void savedRetention() {
  assert(farm::visual()->batches[0].batch.feeds == 191);
  assert(farm::admit(action(2, farm::Action::Feed)) == "STALE_OPERATION");
  assert(farm::admit(action(192, farm::Action::Feed)) == "DONE");
  finishAndConfirm(action(193, farm::Action::Feed), 193);
  assert(farm::visual()->batches[0].batch.feeds == 192);
  std::puts("PASS retention window and sequence survive restart");
}

void nack(const std::string &request, const char *code) {
  auto src = parse_object(request);
  auto res = parse_object(R"({"schemaVersion":1,"ts":1796716900,"ok":false,"type":"reportFishFarmChanges","reqId":")" +
                          str(src.get(), "reqId") + R"(","code":")" + code + "\"}");
  assert(farm::acceptResponse(res.get()));
}

void reportPolicy() {
  apply(release(1, 101, 1, 10000, 1, 10));
  const auto first = farm::changeRequest(startWall / 1000);
  assert(!first.empty());
  nack(first, "B0001");
  setTime(4999, startWall + 4999);
  farm::reportSessionStarted();
  assert(farm::changeRequest(startWall / 1000 + 4).empty());
  setTime(5000, startWall + 5000);
  const auto second = farm::changeRequest(startWall / 1000 + 5);
  auto a = parse_object(first), b = parse_object(second);
  assert(a && b && str(a.get(), "reqId") != str(b.get(), "reqId"));
  assert(cJSON_Compare(get(a.get(), "payload"), get(b.get(), "payload"), true));
  nack(first, "RESOURCE_CONFLICT");  // 晚到的上一请求响应不能暂停当前请求。
  nack(second, "A0321");
  setTime(14999, startWall + 14999);
  assert(farm::changeRequest(startWall / 1000 + 14).empty());
  setTime(15000, startWall + 15000);
  const auto third = farm::changeRequest(startWall / 1000 + 15);
  assert(!third.empty());
  nack(third, "RESOURCE_CONFLICT");
  setTime(300000, startWall + 300000);
  farm::reportSessionStarted();
  assert(farm::changeRequest(startWall / 1000 + 300).empty());
  assert(farm::admit(action(2, farm::Action::Feed)) == "REPORT_CONFLICT");
  assert(farm::admit(release(1, 101, 1, 10000, 1, 10)) == "DONE");
  std::puts("PASS Core transient response backoff and new identity, stale response isolation, permanent stop");
}

void savedReportPolicy() {
  assert(farm::visual()->batches.size() == 1);
  farm::reportSessionStarted();
  assert(farm::changeRequest(startWall / 1000).empty());
  Json doc(cJSON_CreateObject(), cJSON_Delete);
  farm::ReportCursor cursor;
  assert(farm::addReport(doc.get(), {}, cursor) && cursor.acknowledged == 0);
  auto next = release(2, 102, 1, 100, 1, 10);
  next.epoch = 3;
  finishAndConfirm(next, 1);
  std::puts("PASS permanent conflict survives reboot with unconfirmed entries and isolates by epoch");
}

void migrateOld() {
  const auto old = farm::changeRequest(startWall / 1000 + 300);
  auto doc = parse_object(old);
  assert(str(doc.get(), "reqId") == "farm-report-2-128");
  assert(str(cJSON_GetArrayItem(changes(doc), 0), "operationId") == id(128));
  ack(old, R"("128")");
  finishAndConfirm(action(129, farm::Action::Feed), 129, "NO_FEEDABLE_FISH");
  assert(farm::admit(action(1, farm::Action::Feed)) == "STALE_OPERATION");
  assert(farm::admit(action(128, farm::Action::Feed)) == "DONE");
  std::puts("PASS RFM1 full journal migration preserves pending report and reclaims confirmed results");
}

// 用真实写实版 ZIP 验证新包先校验、后回收，以及失败后的可重试性。
void fishCacheEviction() {
  auto put = [](unsigned number, const char *artifact, const char *key, const char *result = "DONE") {
    auto op = release(number, 1000 + number, 1, 60, 12, 6);
    op.resource = {artifact, key};
    apply(op, result);
  };
  // 100 最早但已投放。101 才是最早的闲置鱼包。
  const char *key = "reef-v2-clownfish";
  put(1, "100", key);
  const auto display = reef::frame();
  downloadBody = original("389854622027612160.rzp");
  put(2, "198", "reef-v2-yellow-tang", "RESOURCE_INVALID");
  assert(std::ifstream(directory + "/101.rzp") && !std::ifstream(directory + "/.incoming"));
  put(3, "200", key);
  assert(!std::ifstream(directory + "/101.rzp") && std::ifstream(directory + "/100.rzp"));
  failFishRename = true;
  put(4, "203", key, "STORAGE_INSUFFICIENT");
  failFishRename = false;
  assert(!std::ifstream(directory + "/102.rzp") && !std::ifstream(directory + "/.incoming"));
  assert(!std::ifstream(directory + "/203.rzp"));
  put(5, "203", key);
  put(6, "101", key);
  assert(!std::ifstream(directory + "/103.rzp"));
  assert(farm::visual()->batches.size() == 4 && reef::frame() == display);
}

// 当前装饰和本次请求引用的装饰都要保留。先换景，再单独替换摆件。
void decorationCacheEviction() {
  Json report(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor cursor;
  assert(reef::addReport(report.get(), {}, cursor));
  auto *layout = get(report.get(), "sceneLayout");
  const auto prefix = R"({"expectedLayoutRevision":1,"expectedLayoutEpoch":")" +
      str(layout, "layoutEpoch") + R"(","composition":{"fish":[],"objects":[{"instanceId":"shell","x":92,"y":206,)"
      R"("resource":{"artifactId":"400","assetKey":"reef-v2-scallop-shell"}}],"scene":)";
  downloadBody = original("389864960701759489.rzp");
  auto scene = parse_object(prefix + R"({"artifactId":"305","assetKey":"reef-v2-deep-reef"}}})");
  assert(!reef::submit("new-scene", scene.get()) && reef::takeResult().code == "DONE");
  assert(!std::ifstream(directory + "/300.rzp") && std::ifstream(directory + "/305.rzp"));
  reef::rendered(reef::frame());
  // 新摆件取代空闲的 401。比它更早的 400 正在显示。
  auto *obj = cJSON_GetArrayItem(get(get(scene.get(), "composition"), "objects"), 0);
  cJSON_SetNumberValue(cJSON_GetObjectItem(scene.get(), "expectedLayoutRevision"), 2);
  cJSON_SetValuestring(cJSON_GetObjectItem(get(obj, "resource"), "artifactId"), "450");
  downloadBody = original("389867866700120065.zip");
  assert(!reef::submit("new-shell", scene.get()) && reef::takeResult().code == "DONE");
  assert(std::ifstream(directory + "/400.zip") && !std::ifstream(directory + "/401.zip"));
}

// 重启后核对实际读取的文件、当前布局和发给平台的库存。
void checkCache(bool fish) {
  Json report(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor cursor;
  assert(reef::addReport(report.get(), {}, cursor));
  const auto *local = get(report.get(), "localResources");
  if (fish) {
    assert(cJSON_GetArraySize(get(local, "fish")) == reef::kStoredFish);
    assert(farm::visual() && farm::visual()->batches.size() == 4);
    for (const auto &entry : farm::visual()->batches) assert(entry.sprite);
    // 重启发现已建场时清空展示鱼，保留在养批次及所有库存。
    assert(reef::frame()->fish.empty() && !reef::starterBlocksFarmAdmission());
  } else {
    assert(cJSON_GetArraySize(get(local, "objects")) == reef::kStoredObjects);
    assert(cJSON_GetArraySize(get(local, "scenes")) == reef::kStoredScenes);
    assert(str(get(report.get(), "sceneLayout"), "lastAppliedReqId") == "new-shell");
    assert(reef::frame()->objects.size() == 1 && std::ifstream(directory + "/450.rzp"));
  }
  std::puts("PASS live resource eviction and restart");
}

int main(int argc, char **argv) {
  assert(argc == 3);
  directory = argv[2];
  if (std::string(argv[1]) == "pack") {
    auto *in = fopen(argv[2], "rb");
    auto *out = fopen((std::string(argv[2]) + ".rzp").c_str(), "wb");
    assert(in && out && !fseek(in, 0, SEEK_END));
    const auto size = ftell(in);
    assert(size > 0 && reef::packOriginal(in, out, size));
    assert(!fclose(in) && !fclose(out));
    return 0;
  }
  reef::prepare();
  farm::prepare();
  reef::recoverStarter();
  assert(reef::frame());
  reef::rendered(reef::frame());
  const std::string phase(argv[1]);
  if (phase == "firework" || phase == "firework-resume") {
    // 使用真实的参数包检验旧换景协议、单块下载、摆件保留、回报与重启恢复。
    Json report(cJSON_CreateObject(), cJSON_Delete);
    reef::ReportCursor cursor;
    assert(reef::addReport(report.get(), {}, cursor));
    auto *layout = get(report.get(), "sceneLayout");
    if (phase == "firework") {
      auto cmd = parse_object(R"({"expectedLayoutRevision":1,"expectedLayoutEpoch":")" +
          str(layout,"layoutEpoch") + R"(","composition":{"objects":[{"instanceId":"coral","x":112,"y":181,)"
          R"("resource":{"artifactId":"389868554788274177","assetKey":"reef-v2-coral-hideout"}}],)"
          R"("fish":[],"scene":{"artifactId":"317","assetKey":"reef-v2-firework-show"}}})");
      downloadBody=original("fireworks.bin");
      assert(reef::validCommand("firework",cmd.get()));
      assert(!reef::submit("firework",cmd.get()) && reef::takeResult().code=="DONE");
      reef::rendered(reef::frame());
    } else {
      auto *scene=get(get(layout,"composition"),"scene");
      assert(str(scene,"artifactId")=="317" && str(scene,"assetKey")=="reef-v2-firework-show");
      assert(str(layout,"lastAppliedReqId")=="firework");
    }
    assert(!reef::frame()->waterOnly && reef::frame()->objects.size()==1);
    assert(reef::frame()->background.stream->info.shows.size()==6);
  }
  else if (phase == "water" || phase == "water-resume") {
    // 无造景复用原物模型的内置引用，断电后仍能回报同一个键。
    Json report(cJSON_CreateObject(), cJSON_Delete);
    reef::ReportCursor cursor;
    assert(reef::addReport(report.get(), {}, cursor));
    auto *layout = get(report.get(), "sceneLayout");
    if (phase == "water") {
      auto cmd = parse_object(R"({"expectedLayoutRevision":1,"expectedLayoutEpoch":")" +
          str(layout,"layoutEpoch") + R"(","composition":{"objects":[{"instanceId":"coral","x":112,"y":181,)"
          R"("resource":{"artifactId":"389868554788274177","assetKey":"reef-v2-coral-hideout"}}],)"
          R"("fish":[],"scene":{"builtinKey":"water-only"}}})");
      assert(reef::validCommand("water",cmd.get()));
      assert(!reef::submit("water",cmd.get()) && reef::takeResult().code == "DONE");
    } else {
      assert(str(get(get(layout,"composition"),"scene"),"builtinKey")=="water-only");
    }
    assert(reef::frame()->waterOnly && reef::frame()->objects.size()==1);
  }
  else if (phase == "seed") seed();
  else if (phase == "resume") resume();
  else if (phase == "bounds") bounds();
  else if (phase == "recovery-snapshot") recoverySnapshot();
  else if (phase == "ack") acceptQueue();
  else if (phase == "unlimited-seed") feedUnlimited(false);
  else if (phase == "unlimited-resume") feedUnlimited(true);
  else if (phase == "retention") retention();
  else if (phase == "saved-retention") savedRetention();
  else if (phase == "policy") reportPolicy();
  else if (phase == "saved-policy") savedReportPolicy();
  else if (phase == "migrate") migrateOld();
  else if (phase == "fish-cache-eviction") fishCacheEviction();
  else if (phase == "fish-cache-reboot") checkCache(true);
  else if (phase == "decoration-cache-eviction") decorationCacheEviction();
  else if (phase == "decoration-cache-reboot") checkCache(false);
  else assert(false && "unknown test case");
}
"""


def legacy_fixture(work):
    """构造升级前 128 条操作且队尾有一个在途请求的原版 RFM1 快照。"""
    data = bytearray(b"RFM1")

    def number(value):
        while value >= 128:
            data.append((value & 127) | 128)
            value >>= 7
        data.append(value)

    def write_text(value):
        raw = value.encode()
        number(len(raw))
        data.extend(raw)

    for value in (2, 1, 128, 0, 128, 1796716800, 0, 128):
        number(value)
    for op in range(1, 129):
        write_text(f"00000000-0000-4000-8000-{op:012d}")
        write_text("DONE")
    for value in (1, 128, 0, 2, 127, 0):
        number(value)
    write_text("")
    (work / "nvs-active").write_bytes(b"\0")
    (work / ".farm0").write_bytes(data)


def build_runtime(work, idf_path, test):
    """在临时目录编译真实的资源装载、成长与 MQTT 代码，两个测试共用相同 SDK 边界。"""
    cjson = Path(idf_path) / "components/json/cJSON"
    main_dir = ROOT / "esp-idf/main"
    (work / "freertos").mkdir()
    (work / "sdk_mock.h").write_text(SDK, encoding="utf-8")
    for header in (
        "esp_crt_bundle.h", "esp_http_client.h", "esp_heap_caps.h", "esp_log.h",
        "esp_partition.h", "esp_random.h", "esp_spiffs.h", "esp_timer.h", "nvs.h",
        "freertos/FreeRTOS.h", "freertos/task.h",
    ):
        (work / header).write_text('#include "sdk_mock.h"\n', encoding="utf-8")
    (work / "test.cpp").write_text(test, encoding="utf-8")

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
        ["c++", "-std=c++17", "-O1", "-g", "-pthread", "-I", str(work), "-I", str(cjson),
         "-I", str(main_dir), *map(str, sources), "test.cpp", "starter.S", "json.o", "bounded.o",
         "-Wl,--wrap=fopen,--wrap=opendir,--wrap=unlink,--wrap=rename,--wrap=stat,--wrap=gettimeofday", "-o", "test"],
        check=True, cwd=work,
    )


def seed_cache(work, scenario, fish):
    """库存按文件时间回收，提前固定空闲包顺序。测试包只写入当前临时目录。"""
    if fish:
        source = scenario / "389854622027612160.rzp"
        assets = range(100, 106)
        suffix = "rzp"
    else:
        # 五份低熵背景占用很少，使本场景触发库存上限而非 SPIFFS 可用空间限制。
        source = work / "blank.zip"
        key = b"reef-v2-blank"
        header = b"RAQ1" + bytes([1, len(key), 0, 0]) + key
        timing = bytes([1, 0, 1, 0]) + bytes(12)
        seats = bytes([0, 0, 100, 0, 0, 0, 0]) * 3
        with ZipFile(source, "w") as archive:
            archive.writestr("reef.bin", header + timing + seats + bytes(15 + 6 + 2 + 201600))
        subprocess.run([str(work / "test"), "pack", str(source)], check=True)
        for i in range(300, 305):
            path = scenario / f"{i}.rzp"
            shutil.copyfile(str(source) + ".rzp", path)
            os.utime(path, (i, i))
        source = scenario / "389867866700120065.zip"
        assets = range(400, 422)
        suffix = "zip"
    for i in assets:
        path = scenario / f"{i}.{suffix}"
        shutil.copyfile(source, path)
        os.utime(path, (i, i))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--idf-path", default=os.environ.get("IDF_PATH"))
    args = parser.parse_args()
    if not args.idf_path:
        parser.error("请传入 --idf-path 或先激活 ESP-IDF")
    factory = ROOT / "esp-idf/factory"
    with tempfile.TemporaryDirectory(prefix="reef-farm-test-") as tmp:
        work = Path(tmp)
        build_runtime(work, args.idf_path, TEST)
        # 同一故障前后复用存档，不同用例之间使用独立的出厂文件。
        for name, phases in (
            ("water", ("water", "water-resume")),
            ("firework", ("firework", "firework-resume")),
            ("runtime", ("seed", "resume")),
            ("fish-cache", ("fish-cache-eviction", "fish-cache-reboot")),
            ("decor-cache", ("decoration-cache-eviction", "decoration-cache-reboot")),
            ("bounds", ("bounds",)),
            ("recovery-snapshot", ("recovery-snapshot",)),
            ("ack", ("ack",)),
            ("unlimited", ("unlimited-seed", "unlimited-resume")),
            ("retention", ("retention", "saved-retention")),
            ("policy", ("policy", "saved-policy")),
            ("migration", ("migrate",)),
        ):
            scenario = work / name
            shutil.copytree(factory, scenario)
            if name == "firework":
                shutil.copyfile(ROOT / "assets/reef-v2/packages/reef-v2-firework-show.zip", scenario / "fireworks.bin")
            if name.endswith("-cache"):
                inventory = json.loads((factory.parent / "factory-attributes.json").read_text())
                for item in inventory["localResources"]["fish"]:
                    raw = scenario / (item["artifactId"] + ".zip")
                    if raw.is_file():
                        subprocess.run([str(work / "test"), "pack", str(raw)], check=True)
                        Path(str(raw) + ".rzp").rename(raw.with_suffix(".rzp"))
                        raw.unlink()
                seed_cache(work, scenario, name == "fish-cache")
            if name == "migration":
                legacy_fixture(scenario)
            for phase in phases:
                subprocess.run([str(work / "test"), phase, str(scenario)], check=True, cwd=work)


if __name__ == "__main__":
    main()
