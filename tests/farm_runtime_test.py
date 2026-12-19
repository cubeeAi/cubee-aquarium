#!/usr/bin/env python3
"""用真实固件代码和可控的 ESP-IDF I/O，在主机复现断网、重启和资源安装失败。"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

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
inline int esp_spiffs_info(const char *, size_t *, size_t *) { return -1; }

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
#include "reef_feeding.h"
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
  if (failFishRename && std::string_view(to) == "/reef/203.rip") { errno = EIO; return -1; }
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

constexpr uint64_t startWall = 1796716800000ULL;
std::string id(unsigned number) {
  char buffer[37];
  std::snprintf(buffer, sizeof buffer, "00000000-0000-4000-8000-%012u", number);
  return buffer;
}

farm::Operation release(unsigned op, uint64_t batch, int count, int grow, int boost, int maxFeeds) {
  return {id(op), 2, startWall / 1000 + op, farm::Action::Release, batch, 77, count,
          {"388967363699015681", "lantern-goby-jade"},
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
void starter(bool reboot) {
  const auto screen = reef::frame();
  assert(screen && screen->background.width == 120 && screen->background.height == 120);
  // 验证默认背景直接引用原始 RIP1 字节，避免新开局挤压 TLS 堆。
  assert(screen->background.flashPixels && screen->background.pixels.empty());
  assert(screen->background.data()[120 * 120 - 1] < screen->palette.colors);
  assert(screen->objects.size() == 1 && screen->fish.size() == 1);
  assert(screen->objects[0].x == 120 && screen->objects[0].y == 165);
  assert(screen->objects[0].image.width == 21 && screen->objects[0].image.height == 32);
  assert(screen->fish[0].image.width == 16 && screen->fish[0].image.height == 16);
  assert(!farm::visual());
  assert(farm::changeRequest(startWall / 1000).empty());

  Json telemetry(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor sceneCursor;
  farm::ReportCursor farmCursor;
  assert(reef::addReport(telemetry.get(), {}, sceneCursor));
  assert(farm::addReport(telemetry.get(), {}, farmCursor));
  assert(str(get(telemetry.get(), "fishFarmState"), "farmEpoch") == "0");
  const auto *capabilities = get(telemetry.get(), "resourceCapabilities");
  assert(str(capabilities, "profileCode") == "REEF_INDEXED_V1");
  assert(get(capabilities, "loaderVersion")->valueint == 1);
  const auto *resources = get(telemetry.get(), "localResources");
  const auto *layout = get(telemetry.get(), "sceneLayout");
  const auto *composition = get(layout, "composition");
  const auto *objects = get(composition, "objects");
  const auto *fish = get(composition, "fish");
  assert(cJSON_IsNumber(get(layout, "layoutRevision")) && get(layout, "layoutRevision")->valueint == 1);
  assert(!str(layout, "layoutEpoch").empty() && !get(layout, "lastAppliedReqId"));
  assert(str(get(composition, "scene"), "artifactId") == "388966570388357120");
  assert(str(get(composition, "scene"), "assetKey") == "coral-sunrise");
  assert(cJSON_GetArraySize(objects) == 1 && cJSON_GetArraySize(fish) == 1);
  const auto *object = cJSON_GetArrayItem(objects, 0);
  assert(str(object, "instanceId") == "starter-seaweed");
  assert(str(get(object, "resource"), "artifactId") == "388970329772392449");
  assert(str(get(object, "resource"), "assetKey") == "kenney-seaweed-green-b");
  const auto *goby = cJSON_GetArrayItem(fish, 0);
  assert(get(goby, "count")->valueint == 1);
  assert(str(get(goby, "resource"), "artifactId") == "388967363699015681");
  assert(str(get(goby, "resource"), "assetKey") == "lantern-goby-jade");
  assert(cJSON_GetArraySize(get(resources, "scenes")) == 1);
  assert(cJSON_GetArraySize(get(resources, "objects")) == 1);
  assert(cJSON_GetArraySize(get(resources, "fish")) == (reboot ? 2 : 1));
  assert(!std::ifstream(directory + "/.incoming"));
  assert(reboot || !std::ifstream(directory + "/123.rip"));
  std::puts(reboot ? "PASS starter reboot preserves installed additions and validates layout"
                   : "PASS offline starter first boot clears old packets and reports three packages");
}

// 准备旧固件曾选中的下载场景，以及一条仍引用下载素材的在缸鱼。
void legacyResourcesSetup() {
  auto op = release(1, 101, 1, 60, 15, 1);
  op.resource = {"124", "lantern-goby-jade"};
  apply(op);
  Json telemetry(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor cursor;
  assert(reef::addReport(telemetry.get(), {}, cursor));
  const auto epoch = str(get(telemetry.get(), "sceneLayout"), "layoutEpoch");
  const auto scene = parse_object(R"({"expectedLayoutRevision":1,"expectedLayoutEpoch":")" + epoch +
      R"(","composition":{"objects":[],"fish":[],"scene":{"artifactId":"125","assetKey":"coral-sunrise"}}})");
  assert(!reef::submit("legacy-layout", scene.get()));
  assert(reef::takeResult().code == "DONE");
}

void upgradedResources(bool reboot) {
  const auto fish = farm::visual();
  const reef::Ref pinned{"124", "lantern-goby-jade"};
  assert(fish && fish->batches.size() == 1 && fish->batches.front().batch.resource == pinned);
  assert(fish->batches.front().sprite);
  Json telemetry(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor cursor;
  assert(reef::addReport(telemetry.get(), {}, cursor));
  const auto *layout = get(telemetry.get(), "sceneLayout");
  assert(get(layout, "layoutRevision")->valueint == 3);
  assert(str(get(get(layout, "composition"), "scene"), "artifactId") == "388966570388357120");
  const auto *resources = get(telemetry.get(), "localResources");
  assert(cJSON_GetArraySize(get(resources, "scenes")) == 1);
  assert(cJSON_GetArraySize(get(resources, "fish")) == (reboot ? 3 : 2));
  assert(std::ifstream(directory + "/124.rip") && !std::ifstream(directory + "/125.rip") &&
         !std::ifstream(directory + "/126.rip"));
  if (reboot) assert(std::ifstream(directory + "/127.rip"));
  std::puts(reboot ? "PASS later reboot keeps newly downloaded assets"
                   : "PASS upgrade deletes legacy packages, resets obsolete layout, and pins live farm assets");
}

constexpr uint64_t starterEpoch = 388977002000000001ULL;
constexpr uint64_t starterBatch = 388977002000000002ULL;
constexpr uint64_t starterSpecies = 388975180354945024ULL;
const std::string registered = R"({"status":"REGISTERED","acknowledgedSeq":"1","farmEpoch":"388977002000000001",)"
    R"("batchId":"388977002000000002","speciesId":"388975180354945024","quantity":1,)"
    R"("rules":{"version":"5","capacity":12,"growSeconds":60,"boostSeconds":15,"maxFeeds":4,"juvenileWidth":14,"adultWidth":38}})";

Json rejectStarter(const std::string &reqId, const char *code, const char *message) {
  return parse_object(R"({"schemaVersion":1,"ts":1796716802,"type":"reportFishFarmChanges","reqId":")" +
      reqId + R"(","ok":false,"code":")" + code + R"(","message":")" + message + R"(","payload":null})");
}

// 先持久化请求，再模拟首报发出后、回执到达前断电。
void beginStarterClaim() {
  const std::string packet = reef::starterMessage(1000, startWall / 1000);
  assert(!packet.empty() && reef::starterBlocksFarmAdmission());
  assert(farm::admit(action(1, farm::Action::Harvest), !reef::starterBlocksFarmAdmission()) == "BUSY");
  const auto doc = parse_object(packet);
  assert(mqtt_protocol::valid_envelope(doc.get()));
  assert(str(doc.get(), "type") == farm::kReportFarm);
  const auto *payload = get(doc.get(), "payload");
  const auto *changes = get(payload, "changes");
  assert(cJSON_GetArraySize(payload) == 1 && !get(payload, "farmEpoch"));
  assert(cJSON_IsArray(changes) && cJSON_GetArraySize(changes) == 1);
  const auto *row = cJSON_GetArrayItem(changes, 0);
  assert(cJSON_GetArraySize(row) == 4 && str(row, "seq") == "1" && str(row, "kind") == "STARTER");
  const auto *resource = get(row, "resource");
  assert(cJSON_GetArraySize(resource) == 2);
  assert(str(resource, "artifactId") == "388967363699015681");
  assert(str(resource, "assetKey") == "lantern-goby-jade");
  assert(cJSON_IsNumber(get(row, "count")) && get(row, "count")->valueint == 1);
  std::ofstream(directory + "/starter-request") << packet;
}

void claimStarter() {
  std::ifstream stored(directory + "/starter-request", std::ios::binary);
  const std::string first((std::istreambuf_iterator<char>(stored)), std::istreambuf_iterator<char>());
  const auto request = parse_object(first);
  assert(request);
  const auto firstId = str(request.get(), "reqId");
  const auto before = reef::frame();
  // 重启与超时后保持正文和 reqId；已明确拒绝的请求在重连后使用新 reqId。
  assert(reef::starterMessage(1000, startWall / 1000 + 5) == first);
  assert(reef::starterMessage(5999, startWall / 1000 + 9).empty());
  assert(reef::starterMessage(6000, startWall / 1000 + 10) == first);
  auto unbound = rejectStarter(firstId, "A0321", "owner not bound");
  assert(reef::acceptStarterResponse(unbound.get(), 6001) && !reef::starterBlocksFarmAdmission());
  assert(reef::starterMessage(6002, startWall / 1000 + 10).empty() && reef::frame() == before);
  reef::starterSessionStarted();
  const auto retry = parse_object(reef::starterMessage(7000, startWall / 1000 + 11));
  assert(retry);
  const auto retryId = str(retry.get(), "reqId");
  assert(retryId != firstId);
  auto stale = parse_object(reply(firstId, farm::kReportFarm, registered));
  assert(!reef::acceptStarterResponse(stale.get(), 7001));
  auto resultWithoutGrant = parse_object(reply(retryId, farm::kReportFarm, R"({"acknowledgedSeq":"1"})"));
  assert(reef::acceptStarterResponse(resultWithoutGrant.get(), 7001));
  assert(!reef::starterCommitPending() && reef::frame() == before);

  auto done = parse_object(reply(retryId, farm::kReportFarm, registered));
  failFarmWrite = true;
  assert(reef::acceptStarterResponse(done.get(), 7002));
  assert(reef::starterMessage(7002, startWall / 1000 + 11).empty() && reef::frame() == before);
  assert(reef::starterCommitPending() && !farm::visual());
  std::puts("PASS STARTER wire format, persistent timeout replay, unbound retry and response dispatch");
}

void failStarterSceneCommit() {
  assert(reef::starterCommitPending() && !farm::visual());
  const auto before = reef::frame();
  failSceneWrite = true;
  assert(reef::starterMessage(1000, startWall / 1000 + 12).empty() && reef::frame() == before);
  assert(reef::starterCommitPending());
  assert(farm::visual() && farm::visual()->batches.size() == 1);
  std::puts("PASS STARTER receipt recovery commits farm before scene and withstands a scene write failure");
}

void completeStarterClaim() {
  const auto initialFarm = farm::visual();
  assert(initialFarm && initialFarm->batches.size() == 1 && reef::starterCommitPending());
  const auto &starter = initialFarm->batches.front();
  // 赠送的成鱼和自然长大的成鱼共享终点；冻结规则仍是 Core 下发的原值。
  assert(starter.sprite && starter.batch.id == starterBatch && starter.batch.rules.adultWidth == 38);
  assert(starter.batch.widthAt(0) == 57);
  auto youngster = starter.batch;
  youngster.mature = false;
  youngster.agedMs = 0;
  assert(youngster.widthAt(0) == 14);
  assert(youngster.widthAt(youngster.targetMs() / 2) == 35.5f);
  assert(youngster.widthAt(youngster.targetMs()) == starter.batch.widthAt(0));
  youngster.rules.adultWidth = 81;
  assert(youngster.widthAt(youngster.targetMs()) == 121.5f);
  youngster.rules.adultWidth = 20;
  assert(youngster.widthAt(youngster.targetMs()) == 39);
  const auto oldScene = reef::frame();
  reef::ReportCursor sent;
  Json initial(cJSON_CreateObject(), cJSON_Delete);
  assert(reef::addReport(initial.get(), {}, sent));
  const auto epoch = str(get(initial.get(), "sceneLayout"), "layoutEpoch");
  assert(reef::starterMessage(1000, startWall / 1000 + 13).empty());
  assert(!reef::starterCommitPending() && farm::visual() == initialFarm && reef::frame() != oldScene);
  assert(reef::frame()->fish.empty());
  Json outgoing(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor changed;
  assert(reef::addReport(outgoing.get(), sent, changed) && changed.catalog == sent.catalog);
  const auto *layout = get(outgoing.get(), "sceneLayout");
  assert(str(layout, "layoutEpoch") == epoch && get(layout, "layoutRevision")->valueint == 2);
  assert(!get(layout, "lastAppliedReqId"));
  assert(cJSON_GetArraySize(get(get(layout, "composition"), "fish")) == 0);
  const auto telemetry = snapshot();
  const auto *state = get(telemetry.get(), "fishFarmState");
  assert(str(state, "farmEpoch") == std::to_string(starterEpoch));
  assert(cJSON_IsFalse(get(state, "canFeed")));
  const auto *fish = cJSON_GetArrayItem(get(state, "fish"), 0);
  assert(str(fish, "batchId") == std::to_string(starterBatch));
  assert(str(fish, "stage") == "MATURE" && get(fish, "growthPermille")->valueint == 1000);
  assert(farm::changeRequest(startWall / 1000).empty());

  auto harvest = action(1, farm::Action::Harvest);
  harvest.epoch = starterEpoch;
  harvest.species = starterSpecies;
  apply(harvest);
  const auto packet = farm::changeRequest(startWall / 1000);
  const auto harvestReport = parse_object(packet);
  assert(harvestReport && cJSON_GetArraySize(changes(harvestReport)) == 1);
  const auto *caught = cJSON_GetArrayItem(changes(harvestReport), 0);
  assert(str(caught, "kind") == "HARVEST" && str(caught, "seq") == "2");
  assert(str(cJSON_GetArrayItem(get(caught, "catches"), 0), "batchId") == std::to_string(starterBatch));
  auto normalAck = parse_object(reply(str(harvestReport.get(), "reqId"), farm::kReportFarm,
      R"({"acknowledgedSeq":"2"})"));
  assert(!reef::acceptStarterResponse(normalAck.get(), 1500) && farm::acceptResponse(normalAck.get()));
  farm::StarterGrant replay;
  const auto payload = parse_object(registered);
  assert(farm::readStarterGrant(payload.get(), {"388967363699015681", "lantern-goby-jade"}, replay));
  assert(farm::registerStarter(replay) && farm::visual()->batches.empty());
  assert(farm::changeRequest(startWall / 1000).empty());
  std::puts("PASS STARTER maturity snapshot and seq=2 harvest use the authorized batch without resurrection");
}

void finishStarterWithoutGrant(bool notEligible) {
  apply(release(1, 101, 1, 10, 5, 1));
  const auto fish = farm::visual();
  const auto first = parse_object(reef::starterMessage(1000, startWall / 1000));
  const auto reqId = str(first.get(), "reqId");
  auto terminal = notEligible ? rejectStarter(reqId, "RESOURCE_CONFLICT", "STARTER_NOT_ELIGIBLE") :
      parse_object(reply(reqId, farm::kReportFarm, R"({"status":"ALREADY_REGISTERED","acknowledgedSeq":"1"})"));
  assert(reef::acceptStarterResponse(terminal.get(), 1001));
  assert(reef::starterMessage(1001, startWall / 1000).empty());
  assert(!reef::starterCommitPending() && fish == farm::visual() && reef::frame()->fish.empty());
  std::puts(notEligible ? "PASS STARTER_NOT_ELIGIBLE preserves farm state"
                        : "PASS ALREADY_REGISTERED preserves farm state");
}

void reopenClaim(bool afterScene) {
  reef::starterSessionStarted();
  assert(reef::starterMessage(1000, startWall / 1000).empty());
  assert(reef::frame() && reef::frame()->fish.empty());
  reef::ReportCursor cursor;
  Json telemetry(cJSON_CreateObject(), cJSON_Delete);
  assert(reef::addReport(telemetry.get(), {}, cursor));
  const auto *layout = get(telemetry.get(), "sceneLayout");
  assert(get(layout, "layoutRevision")->valueint == (afterScene ? 3 : 2));
  if (afterScene) {
    assert(str(layout, "lastAppliedReqId") == "scene-after-starter");
    std::puts("PASS starter grant survives restart and a later scene commit");
    return;
  }

  // 普通造景命令提交新修订时应继续保存已发放标记。
  const auto next = parse_object(R"({"expectedLayoutRevision":2,"expectedLayoutEpoch":")" +
      str(layout, "layoutEpoch") +
      R"(","composition":{"objects":[],"fish":[],"scene":{"artifactId":"388966570388357120","assetKey":"coral-sunrise"}}})");
  assert(!reef::submit("scene-after-starter", next.get()));
  assert(reef::takeResult().code == "DONE");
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
  auto bad = parse_object(prefix + R"({"artifactId":"108","assetKey":"backdrop"}}})");
  assert(reef::validCommand("failed-scene", bad.get()));
  assert(!reef::submit("failed-scene", bad.get()));
  assert(reef::takeResult().code == "DOWNLOAD_FAILED" && downloadAttempts == 1);
  assert(reef::frame() == layout && farm::visual() == fish);
  // 下载字节完整但 RIP1 包非法，验证真正进入安装校验后的回滚路径。
  downloadBody = "invalid RIP1 content";
  assert(!reef::submit("failed-install", bad.get()));
  assert(reef::takeResult().code == "RESOURCE_INVALID" && downloadAttempts == 2);
  assert(reef::frame() == layout && farm::visual() == fish);
  assert(!std::ifstream(directory + "/.incoming"));
  downloadBody.clear();
  assert(reef::pendingProgress().id == "failed-install" &&
         std::string(reef::pendingProgress().stage) == "DOWNLOADING");
  // seq、布局版本以及鱼群快照仅在对应事务真正提交时改变。
  const uint8_t header[] = {'R','I','P','1',1,1,2,0,0,0,255,255,8,120,120,1};
  downloadBody.assign(reinterpret_cast<const char *>(header), sizeof header);
  downloadBody += "backdrop";
  downloadBody += std::string(120 * 120, 1);
  auto good = parse_object(prefix + R"({"artifactId":"108","assetKey":"backdrop"}}})");
  const int firstPercent = 1024 * 100 / int(downloadBody.size());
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
  const uint8_t fishHeader[] = {'R','I','P','1',3,1,2,0,0,0,255,255,9,16,16,1};
  downloadBody.assign(reinterpret_cast<const char *>(fishHeader), sizeof fishHeader);
  downloadBody += "clownfish";
  downloadBody += std::string(16 * 16, 1);
  assert(!reef::probeFishResource({"109", "clownfish"}));
  assert(reef::takeResult().id.empty());
  assert(!std::ifstream(directory + "/109.rip") && !std::ifstream(directory + "/.incoming"));
  assert(farm::visual() == fish);
  downloadBody.clear();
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
  missing.resource = {"105", "clownfish"};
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
void swimmingArt() {
  using reef::Facing;
  const auto goby = reef::fishProfile(reef::frame()->fish.front().key);
  const auto old = reef::fishProfile("8x8fish00");
  const auto unknown = reef::fishProfile("lantern-goby-unreleased");
  assert(goby.native == Facing::Left && old.native == Facing::Right);
  assert(!reef::mirrorFish(goby, Facing::Left) && reef::mirrorFish(goby, Facing::Right));
  assert(reef::mirrorFish(old, Facing::Left) && !reef::mirrorFish(old, Facing::Right));
  assert(unknown.native == Facing::Unknown && !reef::mirrorFish(unknown, Facing::Left));
  assert(reef::fishProfile("pocket-puffer-ice").style == reef::SwimStyle::Hover);
  assert(reef::fishProfile("sand-skate-jade").style == reef::SwimStyle::Glide);
  assert(reef::fishProfile("ribbon-eel-ice").tailRoot == 6);

  constexpr size_t side = reef::kSpriteSide;
  const uint8_t *neutral = reef::frame()->fish.front().image.data();
  reef::FishFrames art;
  art.prepare(neutral, goby);
  assert(art.pixels(neutral, 2) == neutral);
  for (unsigned phase : {0, 1, 3, 4}) {
    const auto *pixels = art.pixels(neutral, phase);
    assert(pixels != neutral);
    assert(!std::equal(neutral, neutral + side * side, pixels));
    assert(std::count(pixels, pixels + side * side, 0) == std::count(neutral, neutral + side * side, 0));
    for (size_t y = 0; y < side; ++y)
      assert(std::equal(neutral + y * side, neutral + y * side + goby.tailRoot, pixels + y * side));
  }
  reef::FishPixels rightFish{};
  rightFish[5 * side + 1] = 3;
  rightFish[5 * side + 13] = 4;
  art.prepare(rightFish.data(), old);
  const auto *rightTail = art.pixels(rightFish.data(), 4);
  assert(rightTail[5 * side + 13] == 4 && rightTail[7 * side + 1] == 3);
  art.prepare(rightFish.data(), unknown);
  assert(art.pixels(rightFish.data(), 4) == rightFish.data());

  // 横向位移决定镜像，鱼到边缘先减速再掉头，整个精灵保留在可视范围。
  reef::FishMotion motion;
  motion.start(196, 100, 18, 0, Facing::Right);
  bool turned = false;
  for (unsigned i = 0; i < 60; ++i) {
    const float prevX = motion.x;
    motion.advance(goby, 56, i * .075f, .075f);
    assert(motion.x >= 36.f && motion.x <= 204.f);
    if (motion.x < prevX - .05f) {
      assert(motion.facing == Facing::Left);
      turned = true;
    }
  }
  assert(turned);
  std::puts("PASS native orientation, tail frames, stable head and edge turn");
}

// 六鱼同缸时只由附近三鱼追食，颗粒错开下沉，啄食停顿后再游向下一粒。
void feedingMotion() {
  reef::FeedingAnimation animation;
  std::array<reef::FishMotion, reef::kFish> swimmers;
  std::array<reef::FeedingFish, reef::kFish> candidates{};
  auto sync = [&] {
    for (size_t i = 0; i < candidates.size(); ++i)
      candidates[i] = {101, unsigned(i), swimmers[i].x, swimmers[i].y};
  };
  for (size_t i = 0; i < swimmers.size(); ++i) {
    const float x = 66 + (i % 3) * 53, y = i < 3 ? 106 : 181;
    swimmers[i].start(x, y, 17, i * .7f, reef::Facing::Right);
  }
  sync();
  animation.update(2, 5, 1000, 1000, candidates);
  assert(animation.pellets().size() == 12);
  assert(animation.pellets()[0].y > 0 && animation.pellets()[1].y == 0);
  const float surface = animation.pellets()[0].y;
  animation.update(2, 5, 1000, 2000, candidates);
  assert(animation.pellets()[0].y == surface + 20 && animation.pellets()[0].x < 40);
  std::array<reef::FoodPellet *, 3> targets{};
  for (unsigned i = 0; i < swimmers.size(); ++i) {
    const auto target = animation.target(101, i, swimmers[i]);
    if (i < targets.size()) {
      assert(target && std::find(targets.begin(), targets.end(), target) == targets.end());
      targets[i] = target;
    } else {
      assert(!target);
    }
  }

  const auto profile = reef::fishProfile("lantern-goby-jade");
  bool paused = false;
  for (uint64_t now = 2075; now <= 10750; now += 75) {
    sync();
    animation.update(2, 5, 1000, now, candidates);
    for (unsigned i = 0; i < swimmers.size(); ++i) {
      auto &fish = swimmers[i];
      auto *food = animation.target(101, i, fish);
      const float beforeX = fish.x;
      fish.advance(profile, 56, (now - 1000) / 1000.f, .075f, food);
      assert(std::abs(fish.x - beforeX) <= 34 * .075f + .01f);
      if (fish.bite > 0) {
        paused = true;
        assert(fish.vx == 0 && fish.vy == 0);
      }
    }
  }
  assert(paused);
  const auto remaining = std::count_if(animation.pellets().begin(), animation.pellets().end(),
                                       [](const reef::FoodPellet &pellet) { return pellet.visible; });
  assert(remaining <= 4);
  animation.update(2, 5, 1000, 11000, candidates);
  assert(std::none_of(animation.pellets().begin(), animation.pellets().end(),
                      [](const reef::FoodPellet &pellet) { return pellet.visible; }));
  animation.update(3, 0, 0, 11010, candidates);
  assert(!animation.target(101, 0, swimmers[0]));
  animation.update(3, 1, 1000, 11010, candidates);
  assert(!animation.pellets()[0].visible);
  std::puts("PASS one handful of slow-sinking food, nearest hunters, bite and event expiry");
}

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

// 生成真实 RIP1 鱼包，便于验证按包回收、跨多个素材计数和新包的键校验。
std::string fishPackage(std::initializer_list<std::pair<std::string, int>> assets) {
  const uint8_t header[] = {'R','I','P','1',3,uint8_t(assets.size()),2,0,0,0,255,255};
  std::string body(reinterpret_cast<const char *>(header), sizeof header);
  for (const auto &[key, count] : assets) {
    const char entry[] = {char(key.size()), 16, 16, char(count)};
    body.append(entry, sizeof entry);
    body += key;
    body += std::string(16 * 16, 1);
  }
  return body;
}

bool hasCachedPackage(const cJSON *items, const char *artifact) {
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, items) if (str(item, "artifactId") == artifact) return true;
  return false;
}

// 从原有满库存开始使用真实投放入口验证回收。换入和换出各一个条目时，遥测也必须更新。
void fishCacheEviction() {
  const auto put = [](unsigned number, const char *artifact, const char *key, const char *result = "DONE") {
    auto op = release(number, 1000 + number, 1, 60, 12, 6);
    op.resource = {artifact, key};
    apply(op, result);
  };
  put(1, "101", "kept-farm");
  reef::ReportCursor cursor;
  Json initial(cJSON_CreateObject(), cJSON_Delete);
  assert(reef::addReport(initial.get(), {}, cursor));
  const auto *layout = get(initial.get(), "sceneLayout");
  const auto scene = parse_object(R"({"expectedLayoutRevision":1,"expectedLayoutEpoch":")" +
      str(layout, "layoutEpoch") +
      R"(","composition":{"objects":[],"scene":{"artifactId":"388966570388357120","assetKey":"coral-sunrise"},"fish":[{"count":1,"resource":{"artifactId":"100","assetKey":"cache-fish"}}]}})");
  assert(!reef::submit("eviction-layout", scene.get()));
  assert(reef::takeResult().code == "DONE");
  Json before(cJSON_CreateObject(), cJSON_Delete);
  assert(reef::addReport(before.get(), {}, cursor));
  const auto *original = get(get(before.get(), "localResources"), "fish");
  assert(cJSON_GetArraySize(original) == reef::kStoredFish);
  const auto display = reef::frame();

  // 无效素材键和无法腾出足够库存的包，即便在满库存时也不能丢弃旧包。
  downloadBody = fishPackage({{"different-key", 1}});
  put(2, "198", "new-fish", "RESOURCE_INVALID");
  downloadBody = fishPackage({{"new-fish", 6}, {"second-fish", 6}});
  put(3, "199", "new-fish", "INVENTORY_LIMIT");
  reef::ReportCursor unchanged;
  Json noChange(cJSON_CreateObject(), cJSON_Delete);
  assert(!reef::addReport(noChange.get(), cursor, unchanged));
  assert(std::ifstream(directory + "/102.rip") && !std::ifstream(directory + "/.incoming"));

  downloadBody = fishPackage({{"new-fish", 1}});
  put(4, "200", "new-fish");
  reef::ReportCursor after;
  Json firstSwap(cJSON_CreateObject(), cJSON_Delete);
  assert(reef::addReport(firstSwap.get(), cursor, after) && after.catalog != cursor.catalog);
  const auto *updated = get(get(firstSwap.get(), "localResources"), "fish");
  assert(cJSON_GetArraySize(updated) == reef::kStoredFish);
  assert(hasCachedPackage(updated, "200") && !hasCachedPackage(updated, "102"));
  assert(!std::ifstream(directory + "/102.rip") && std::ifstream(directory + "/200.rip"));
  // 100 是展示鱼，101 包内有两条素材，其中一条正用于成长。即使它们的时间最早也不淘汰。
  assert(reef::frame() == display && std::ifstream(directory + "/100.rip") &&
         std::ifstream(directory + "/101.rip"));

  downloadBody = fishPackage({{"new-fish", 1}, {"other-fish", 1}});
  put(5, "201", "new-fish");
  assert(!std::ifstream(directory + "/103.rip") && !std::ifstream(directory + "/104.rip"));
  assert(std::ifstream(directory + "/105.rip") && std::ifstream(directory + "/201.rip"));

  // 写入失败后已经回收的闲置包仍从清单中移除，重试能完成同一个新素材的安装。
  downloadBody = fishPackage({{"recover-fish", 1}});
  failFishRename = true;
  put(6, "203", "recover-fish", "STORAGE_INSUFFICIENT");
  failFishRename = false;
  Json afterFailure(cJSON_CreateObject(), cJSON_Delete);
  assert(reef::addReport(afterFailure.get(), {}, after));
  const auto *partial = get(get(afterFailure.get(), "localResources"), "fish");
  assert(!hasCachedPackage(partial, "105") && !hasCachedPackage(partial, "203"));
  assert(!std::ifstream(directory + "/.incoming"));
  put(7, "203", "recover-fish");

  // 已清过的旧鱼再次投放时可重新下载，不会永久耗尽可玩的鱼种。
  downloadBody = fishPackage({{"cache-fish", 1}});
  put(8, "102", "cache-fish");
  assert(!std::ifstream(directory + "/106.rip") && std::ifstream(directory + "/102.rip"));
  assert(farm::visual()->batches.size() == 5 && reef::frame() == display);
  std::puts("PASS full fish inventory reclaims only idle packages and repeats release");
}

// 掉电恢复只按实际包重建清单，已投放的成长鱼和展示鱼仍能加载精灵。
void fishCacheReboot() {
  const auto farm = farm::visual();
  assert(farm && farm->batches.size() == 5);
  for (const auto &entry : farm->batches) assert(entry.sprite);
  Json report(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor cursor;
  assert(reef::addReport(report.get(), {}, cursor));
  const auto *fish = get(get(report.get(), "localResources"), "fish");
  assert(cJSON_GetArraySize(fish) == reef::kStoredFish);
  assert(hasCachedPackage(fish, "388967363699015681") && hasCachedPackage(fish, "100") && hasCachedPackage(fish, "101"));
  assert(hasCachedPackage(fish, "102") && hasCachedPackage(fish, "200") && hasCachedPackage(fish, "201") && hasCachedPackage(fish, "203"));
  assert(!hasCachedPackage(fish, "103") && !hasCachedPackage(fish, "105") && !hasCachedPackage(fish, "106"));
  assert(reef::frame()->fish.size() == 1 && reef::frame()->fish.front().key == "cache-fish");
  std::puts("PASS fish cache and protected sprites survive reboot");
}

// 造景和摆件使用相同的换包入口。构造可提交的完整布局，保留指定摆件的布局引用。
void changeCachedLayout(const char *request, const char *scene,
                        std::initializer_list<const char *> objects, const char *result = "DONE") {
  Json state(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor cursor;
  assert(reef::addReport(state.get(), {}, cursor));
  const auto *layout = get(state.get(), "sceneLayout");
  std::string rows;
  for (const auto *artifact : objects) {
    if (!rows.empty()) rows += ',';
    rows += R"({"instanceId":")" + std::string(artifact) +
            R"(","x":5,"y":5,"resource":{"artifactId":")" + artifact +
            R"(","assetKey":"kenney-seaweed-green-b"}})";
  }
  const auto command = parse_object(R"({"expectedLayoutEpoch":")" + str(layout, "layoutEpoch") +
      R"(","expectedLayoutRevision":)" + std::to_string(get(layout, "layoutRevision")->valueint) +
      R"(,"composition":{"scene":{"artifactId":")" + scene +
      R"(","assetKey":"coral-sunrise"},"fish":[],"objects":[)" + rows + "]}}");
  assert(command && !reef::submit(request, command.get()));
  assert(reef::takeResult().code == result);
}

std::string cachedPackage(const char *artifact) {
  std::ifstream file(directory + '/' + artifact + ".rip", std::ios::binary);
  assert(file);
  return {std::istreambuf_iterator<char>(file), {}};
}

// 满库存替换时保护开局、旧布局与待应用布局，已回收的造景和摆件仍可重新下载。
void decorationCacheEviction() {
  changeCachedLayout("active-layout", "301", {"411"});
  downloadBody = cachedPackage("303");
  changeCachedLayout("replace-scene", "306", {"411"});
  assert(std::ifstream(directory + "/301.rip") && !std::ifstream(directory + "/302.rip"));
  assert(std::ifstream(directory + "/306.rip") && std::ifstream(directory + "/388966570388357120.rip"));

  const auto current = reef::frame();
  // 收到与请求类别不匹配的包时，摆件库存和当前画面均不变。
  changeCachedLayout("wrong-kind", "306", {"412", "417"}, "RESOURCE_INVALID");
  assert(reef::frame() == current && std::ifstream(directory + "/413.rip"));
  assert(!std::ifstream(directory + "/417.rip") && !std::ifstream(directory + "/.incoming"));

  downloadBody = cachedPackage("415");
  changeCachedLayout("new-object", "306", {"412", "417"});
  assert(std::ifstream(directory + "/411.rip") && std::ifstream(directory + "/412.rip"));
  assert(!std::ifstream(directory + "/413.rip") && std::ifstream(directory + "/417.rip"));
  assert(reef::frame()->objects.size() == 2);
  // 411 已从用中的布局退出，下一次才可回收。此前被换出的 413 可再次安装。
  changeCachedLayout("restore-object", "306", {"412", "413"});
  assert(!std::ifstream(directory + "/411.rip") && std::ifstream(directory + "/413.rip"));
  assert(std::ifstream(directory + "/412.rip") && std::ifstream(directory + "/417.rip"));
  assert(std::ifstream(directory + "/388970329772392449.rip"));

  downloadBody = cachedPackage("303");
  changeCachedLayout("restore-scene", "302", {"412", "413"});
  assert(!std::ifstream(directory + "/301.rip") && std::ifstream(directory + "/302.rip"));
  assert(std::ifstream(directory + "/306.rip"));
  std::puts("PASS full scene and object caches reclaim idle packages and reinstall evicted assets");
}

// 新布局和资源清单从真实 SPIFFS 包恢复，两个类目的数量限制都仍然生效。
void decorationCacheReboot() {
  const auto display = reef::frame();
  assert(display && display->objects.size() == 2 && display->fish.empty());
  Json report(cJSON_CreateObject(), cJSON_Delete);
  reef::ReportCursor cursor;
  assert(reef::addReport(report.get(), {}, cursor));
  const auto *layout = get(report.get(), "sceneLayout");
  assert(str(layout, "lastAppliedReqId") == "restore-scene");
  const auto *resources = get(report.get(), "localResources");
  const auto *scenes = get(resources, "scenes");
  assert(cJSON_GetArraySize(scenes) == reef::kStoredScenes && hasCachedPackage(scenes, "302"));
  assert(!hasCachedPackage(scenes, "301"));
  const auto *objects = get(resources, "objects");
  assert(hasCachedPackage(objects, "412") && hasCachedPackage(objects, "413") && !hasCachedPackage(objects, "411"));
  int count = 0;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, objects) count += get(item, "count")->valueint;
  assert(count == reef::kStoredObjects);
  std::puts("PASS new scene and object inventory survive reboot");
}

int main(int argc, char **argv) {
  assert(argc == 3);
  directory = argv[2];
  reef::prepare();
  farm::prepare();
  reef::migrateStarterResources();
  const std::string phase(argv[1]);
  if (phase == "starter") starter(false);
  else if (phase == "starter-reboot") starter(true);
  else if (phase == "legacy-resources-setup") legacyResourcesSetup();
  else if (phase == "legacy-resources-upgrade") upgradedResources(false);
  else if (phase == "legacy-resources-repeat") upgradedResources(true);
  else if (phase == "starter-send") beginStarterClaim();
  else if (phase == "starter-claim") claimStarter();
  else if (phase == "starter-fail-scene") failStarterSceneCommit();
  else if (phase == "starter-complete") completeStarterClaim();
  else if (phase == "starter-already") finishStarterWithoutGrant(false);
  else if (phase == "starter-ineligible") finishStarterWithoutGrant(true);
  else if (phase == "starter-reopen") reopenClaim(false);
  else if (phase == "starter-after-scene") reopenClaim(true);
  else if (phase == "seed") seed();
  else if (phase == "resume") resume();
  else if (phase == "bounds") bounds();
  else if (phase == "recovery-snapshot") recoverySnapshot();
  else if (phase == "ack") acceptQueue();
  else if (phase == "feeding-motion") { swimmingArt(); feedingMotion(); }
  else if (phase == "unlimited-seed") feedUnlimited(false);
  else if (phase == "unlimited-resume") feedUnlimited(true);
  else if (phase == "retention") retention();
  else if (phase == "saved-retention") savedRetention();
  else if (phase == "policy") reportPolicy();
  else if (phase == "saved-policy") savedReportPolicy();
  else if (phase == "migrate") migrateOld();
  else if (phase == "fish-cache-eviction") fishCacheEviction();
  else if (phase == "fish-cache-reboot") fishCacheReboot();
  else if (phase == "decoration-cache-eviction") decorationCacheEviction();
  else if (phase == "decoration-cache-reboot") decorationCacheReboot();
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
        starter_assets = [main_dir / "assets" / f"{artifact}.rip" for artifact in (
            "388966570388357120", "388970329772392449", "388967363699015681",
        )]
        # 主机链接使用与 ESP-IDF 嵌入产物相同的符号和原始字节。
        asm = [".section .rodata"]
        for asset in starter_assets:
            symbol = f"_binary_{asset.stem}_rip"
            asm.extend((f".global {symbol}_start, {symbol}_end",
                        f"{symbol}_start:", f'.incbin "{asset}"', f"{symbol}_end:"))
        asm.append('.section .note.GNU-stack,"",@progbits')
        (work / "starter.S").write_text("\n".join(asm) + "\n", encoding="utf-8")
        for name, source in (
            ("json.o", cjson / "cJSON.c"),
            ("bounded.o", main_dir / "services/bounded_json.c"),
        ):
            subprocess.run(["cc", "-std=c11", "-I", str(cjson), "-c", str(source), "-o", name],
                           check=True, cwd=work)
        sources = [
            main_dir / name for name in (
                "reef_assets.cpp", "reef_scene.cpp", "reef_farm_state.cpp",
                "reef_farm_codec.cpp", "reef_farm.cpp", "reef_feeding.cpp", "reef_swim.cpp",
                "services/mqtt_protocol.cpp",
            )
        ]
        subprocess.run(
            ["c++", "-std=c++17", "-O1", "-g", "-pthread", "-I", tmp, "-I", str(cjson),
             "-I", str(main_dir), *map(str, sources), "test.cpp", "starter.S", "json.o", "bounded.o",
             "-Wl,--wrap=fopen,--wrap=opendir,--wrap=unlink,--wrap=rename,--wrap=stat,--wrap=gettimeofday", "-o", "test"],
            check=True, cwd=work,
        )
        starter = work / "starter"
        starter.mkdir()
        (starter / "123.rip").write_bytes(b"obsolete package")
        (starter / ".incoming").write_bytes(b"interrupted install")
        subprocess.run([str(work / "test"), "starter", str(starter)], check=True, cwd=work)
        for asset in starter_assets:
            assert (starter / asset.name).read_bytes() == asset.read_bytes()
        layout = (starter / "nvs-layout_v1").read_bytes()
        (starter / "124.rip").write_bytes(starter_assets[-1].read_bytes())
        (starter / starter_assets[1].name).write_bytes(b"corrupt starter object")
        unmodified = (starter / starter_assets[0].name).stat().st_mtime_ns
        subprocess.run([str(work / "test"), "starter-reboot", str(starter)], check=True, cwd=work)
        assert (starter / "nvs-layout_v1").read_bytes() == layout
        assert (starter / starter_assets[0].name).stat().st_mtime_ns == unmodified
        assert (starter / "124.rip").is_file()
        for asset in starter_assets:
            assert (starter / asset.name).read_bytes() == asset.read_bytes()
        upgrade = work / "legacy-resources"
        upgrade.mkdir()
        subprocess.run([str(work / "test"), "starter", str(upgrade)], check=True, cwd=work)
        for name, asset in (("124", starter_assets[-1]), ("125", starter_assets[0]), ("126", starter_assets[-1])):
            (upgrade / f"{name}.rip").write_bytes(asset.read_bytes())
        subprocess.run([str(work / "test"), "legacy-resources-setup", str(upgrade)], check=True, cwd=work)
        saved_slots = {p.name: p.read_bytes() for p in upgrade.glob(".farm*")}
        assert saved_slots
        (upgrade / "nvs-seed_cache").unlink()
        subprocess.run([str(work / "test"), "legacy-resources-upgrade", str(upgrade)], check=True, cwd=work)
        assert {p.name: p.read_bytes() for p in upgrade.glob(".farm*")} == saved_slots
        (upgrade / "127.rip").write_bytes(starter_assets[-1].read_bytes())
        subprocess.run([str(work / "test"), "legacy-resources-repeat", str(upgrade)], check=True, cwd=work)
        # 保留启动迁移结果，模拟用户已通过多次投放填满本地鱼素材库存。
        fish_cache = work / "fish-cache"
        fish_cache.mkdir()
        subprocess.run([str(work / "test"), "starter", str(fish_cache)], check=True, cwd=work)
        for artifact in range(100, 110):
            keys = ["kept-farm", "shared-fish"] if artifact == 101 else ["cache-fish"]
            payload = bytearray(b"RIP1" + bytes((3, len(keys), 2, 0, 0, 0, 255, 255)))
            for key in keys:
                payload.extend(bytes((len(key), 16, 16, 1)) + key.encode() + bytes((1,)) * 256)
            package = fish_cache / f"{artifact}.rip"
            package.write_bytes(payload)
            os.utime(package, (artifact, artifact))
        for phase in ("fish-cache-eviction", "fish-cache-reboot"):
            subprocess.run([str(work / "test"), phase, str(fish_cache)], check=True, cwd=work)
        decoration_cache = work / "decoration-cache"
        decoration_cache.mkdir()
        subprocess.run([str(work / "test"), "starter", str(decoration_cache)], check=True, cwd=work)
        for artifact in range(301, 306):
            cached_scene = decoration_cache / f"{artifact}.rip"
            cached_scene.write_bytes(starter_assets[0].read_bytes())
            os.utime(cached_scene, (artifact, artifact))
        obj = bytearray(starter_assets[1].read_bytes())
        count_offset = 8 + obj[6] * 2 + 3
        for artifact in range(411, 417):
            obj[count_offset] = 4 if artifact < 416 else 3
            cached_object = decoration_cache / f"{artifact}.rip"
            cached_object.write_bytes(obj)
            os.utime(cached_object, (artifact, artifact))
        for phase in ("decoration-cache-eviction", "decoration-cache-reboot"):
            subprocess.run([str(work / "test"), phase, str(decoration_cache)], check=True, cwd=work)
        for phase in ("seed", "resume"):
            subprocess.run([str(work / "test"), phase, tmp], check=True, cwd=work)
        for name, phases in (
            ("claim", ("starter-send", "starter-claim", "starter-fail-scene", "starter-complete",
                       "starter-reopen", "starter-after-scene")),
            ("already", ("starter-already",)),
            ("ineligible", ("starter-ineligible",)),
            ("bounds", ("bounds",)),
            ("recovery-snapshot", ("recovery-snapshot",)),
            ("ack", ("ack",)),
            ("feeding-motion", ("feeding-motion",)),
            ("unlimited", ("unlimited-seed", "unlimited-resume")),
            ("retention", ("retention", "saved-retention")),
            ("policy", ("policy", "saved-policy")),
            ("migration", ("migrate",)),
        ):
            scenario = work / name
            scenario.mkdir()
            if name == "migration":
                legacy_fixture(scenario)
            for phase in phases:
                subprocess.run([str(work / "test"), phase, str(scenario)], check=True, cwd=work)


if __name__ == "__main__":
    main()
