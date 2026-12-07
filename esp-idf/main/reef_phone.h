// 原生端的跨屏状态与持久化。在 reef_main.cpp 的应用命名空间内使用。
Ownership ownership{};
EdgePortal portal;
SeamTransit seam;
nvs_handle_t reefStorage = 0;
uint32_t bootToken = 0, stateSequence = 0;
uint32_t radioStarted = 0, buttonSince = 0;
uint32_t httpRequests = 0, lastHttpAt = 0;
bool networkReady = false, networkWanted = false, radioTrial = false;
bool uartReady = false;
std::string serialCommand;
const char *const creatureIds[] = {"large", "small", "octopus", "crab"};

// 归属存档沿用上游的命名空间、blob 名称和字节布局，提交成功后才更新内存。
bool saveOwnership(const Ownership &value) {
  esp_err_t err = nvs_set_blob(reefStorage, "fish", &value, sizeof value);
  if (err == ESP_OK) err = nvs_commit(reefStorage);
  if (err != ESP_OK) std::printf("PHONE_OWNERSHIP_WRITE_FAILED %s\n", esp_err_to_name(err));
  return err == ESP_OK;
}

bool saveFlag(const char *key, bool value) {
  esp_err_t err = nvs_set_u8(reefStorage, key, value ? 1 : 0);
  if (err == ESP_OK) err = nvs_commit(reefStorage);
  if (err != ESP_OK) std::printf("PHONE_FLAG_WRITE_FAILED %s %s\n", key, esp_err_to_name(err));
  return err == ESP_OK;
}

bool readFlag(const char *key, bool fallback) {
  uint8_t value = 0;
  return nvs_get_u8(reefStorage, key, &value) == ESP_OK ? value != 0 : fallback;
}

int creatureIndex(const std::string &id) {
  for (int i = 0; i < CREATURE_COUNT; ++i) if (id == creatureIds[i]) return i;
  return -1;
}
bool fishInTank(int index) { return index >= CREATURE_COUNT || !ownership.owner[index][0]; }
bool seamControlled(int i){return seam.active()&&seam.fish==i;}
bool fishVisible(int i){return fishInTank(i)||seamControlled(i);}
const char* seamPhase(){const char* names[]={"none","offer","running","rollback","done","cancelled"};return names[int(seam.phase)];}
bool seamBlocks(int i,float x,float y){
  if(!seam.active()||(!seam.toPhone&&seam.phase==SeamTransit::Offer)||seam.fish==i)return false;
  int j=seam.fish;float l=x-(i==2?18:i==3?1:0),r=l+SeamTransit::width(i),top=y-(i==2?17:i==3?0:10),bottom=y+(i==0?27:i==1?19:i==2?17:15);
  float sl=W-SeamTransit::width(j)-(seam.toPhone?seam.lead:0),sy=seam.height*H,st=sy-(j==2?17:j==3?0:10),sb=sy+(j==0?27:j==1?19:j==2?17:15);
  return l<W+6&&r+6>sl&&top<sb+6&&bottom+6>st;
}

/** 输出浏览器现有协议的数字字段，保持设备与手机的坐标契约。 */
std::string decimal(float value, int digits) {
  char buffer[24];
  std::snprintf(buffer, sizeof buffer, "%.*f", digits, static_cast<double>(value));
  return buffer;
}

/** 在状态锁内取快照，HTTP 任务在函数返回后才写 socket。 */
void sendState(ReefReply &reply, int rssi, const std::string &client,
               int status = 200, const char *error = nullptr) {
  using std::to_string;
  ++httpRequests;
  lastHttpAt = nowMs();
  reply.status = status;
  auto &out = reply.json;
  out.reserve(1000);
  out = "{\"boot\":" + to_string(bootToken) + ",\"seq\":" + to_string(++stateSequence) +
        ",\"serverMs\":" + to_string(lastHttpAt) + ",\"revision\":" +
        to_string(ownership.revision) + ",\"rssi\":" +
        (rssi == -127 ? "null" : to_string(rssi)) + ",\"portalOpen\":" +
        (portal.allows(client.c_str(), portal.epoch, lastHttpAt) ? "true" : "false") +
        ",\"portalEpoch\":" + to_string(portal.epoch) + ",\"seam\":";
  if (seam.phase != SeamTransit::None && client == seam.client) {
    out += std::string("{\"fish\":\"") + creatureIds[seam.fish] + "\",\"phase\":\"" + seamPhase() +
           "\",\"toPhone\":" + (seam.toPhone ? "true" : "false") + ",\"op\":\"" + seam.operation +
           "\",\"epoch\":" + to_string(seam.epoch) + ",\"height\":" + decimal(seam.height, 5) +
           ",\"width\":" + to_string(SeamTransit::width(seam.fish)) +
           ",\"lead\":" + decimal(seam.lead, 5) + ",\"rollbackDuration\":" +
           to_string(seam.rollbackDuration) + ",\"started\":" + to_string(seam.started) +
           ",\"duration\":" + to_string(seam.duration) +
           ",\"rollbackFrom\":" + decimal(seam.rollbackFrom, 5) + "}";
  } else {
    out += "null";
  }

  const char *const colors[] = {"#a9dcd7", "#d0c5e8", "#90cbd4", "#ffffff"};
  constexpr float entry[] = {.6f, .3f, .5f, .86f};
  out += ",\"creatures\":[";
  for (int i = 0; i < CREATURE_COUNT; ++i) {
    if (i) out += ',';
    const char *owner = !ownership.owner[i][0] ? "tank" : client == ownership.owner[i] ? "phone" : "other";
    out += std::string("{\"id\":\"") + creatureIds[i] + "\",\"scale\":" + to_string(i == 0 ? 2 : 1) +
           ",\"color\":\"" + colors[i] + "\",\"owner\":\"" + owner + "\",\"phase\":\"idle\",\"direction\":" +
           to_string(ownership.entryDirection[i] ? ownership.entryDirection[i] : 1) +
           ",\"entryY\":" + decimal(ownership.entryHeight[i] > 0 ? ownership.entryHeight[i] : entry[i], 3) + "}";
  }
  out += ']';
  if (error) out += std::string(",\"error\":\"") + error + '"';
  out += '}';
}

TransferResult commitTransfer(int index, const std::string &client, const std::string &op, bool toPhone, float height = -1, bool joined = false) {
  Ownership next = ownership;
  TransferResult result = applyTransfer(next, index, client.c_str(), op.c_str(), toPhone);
  if (result != TransferResult::Changed) return result;
  next.entryDirection[index] = toPhone ? 1 : -1;
  if (toPhone) height = index == 3 ? crabY/H : swimmers[index].y / H;
  if (height < 0) height = index == 0 ? .6f : index == 1 ? .3f : .5f;
  next.entryHeight[index] = fmaxf(.1f,fminf(index==3?220.f/H:216.f/H,height));
  if (!saveOwnership(next)) return TransferResult::Invalid;
  ownership = next;
  if (!toPhone) {
    if (index < 3) {
      swimmers[index].direction = -1; swimmers[index].x = joined? W-SeamTransit::width(index)+(index==2?18:0) : index == 2 ? W + 24 : W + 6;
      swimmers[index].y = fmaxf(24, fminf(216, height * H));
      swimmers[index].vy = 0; swimmers[index].next = 0;
    } else { crabDirection = -1; crabX = joined?W-37:W+6;crabY=next.entryHeight[index]*H;nextCrabChoice=0; }
  }
  std::printf("PHONE_EDGE_TRANSFER creature=%s target=%s revision=%lu\n", creatureIds[index],
                toPhone ? "phone" : "tank", (unsigned long)ownership.revision);
  return result;
}
void placeSeam(uint32_t now){
  if(!seam.active())return;
  float x=seam.anchor(false,now),y=seam.height*H;
  if(seam.fish==3){crabX=x;crabY=y;crabDirection=seam.phase==SeamTransit::Rollback?(seam.toPhone?-1:1):seam.toPhone?1:-1;}
  else{auto&m=swimmers[seam.fish];m.x=x;m.y=y;m.vy=0;m.direction=seam.phase==SeamTransit::Rollback?(seam.toPhone?-1:1):seam.toPhone?1:-1;}
}
bool nativeArrivalClear(){
  int i=seam.fish;float x=W-SeamTransit::width(i)+(i==2?18:i==3?1:0),y=seam.height*H;
  if(i<3)return canMove(i,x,y);
  for(int j=0;j<3;j++)if(fishVisible(j)){
    float l=swimmers[j].x-(j==2?18:0),r=l+SeamTransit::width(j),top=swimmers[j].y-(j==2?17:10),bottom=swimmers[j].y+(j==0?27:j==1?19:17);
    if(x-1<r+6&&x+37+6>l&&y<bottom+6&&y+21>top)return false;
  }
  return true;
}
void updateSeam(uint32_t now){
  if(!seam.active())return;
  if(seam.phase!=SeamTransit::Rollback&&!portal.allows(seam.client,seam.epoch,now))seam.cancel(now);
  if(seam.phase==SeamTransit::Offer&&seam.lead>0&&seam.raw(now)>=-8.f/SeamTransit::width(seam.fish))seam.cancel(now);
  if(seam.phase==SeamTransit::Offer&&!seam.toPhone&&nativeArrivalClear())seam.run(now);
  placeSeam(now);
  if(seam.phase==SeamTransit::Running&&seam.progress(now)>=1){
    auto result=commitTransfer(seam.fish,seam.client,seam.operation,seam.toPhone,seam.height,true);
    if(result==TransferResult::Changed||result==TransferResult::Unchanged){seam.phase=SeamTransit::Done;seam.changed=now;std::printf("PHONE_SEAM_DONE fish=%s toPhone=%d\n",creatureIds[seam.fish],seam.toPhone);}
    else seam.cancel(now);
  }else if(seam.phase==SeamTransit::Rollback&&seam.progress(now)<=seam.origin()+.00001f){
    if(seam.toPhone){int i=seam.fish;if(i==3){crabX=W-37-seam.lead;crabDirection=-1;}else{swimmers[i].x=W-SeamTransit::width(i)-seam.lead+(i==2?18:0);swimmers[i].direction=-1;swimmers[i].next=0;}}
    seam.phase=SeamTransit::Cancelled;seam.changed=now;
  }
}
bool nativeSourceClear(int i,float x,float y){
  float left=x-(i==2?18:i==3?1:0),top=y-(i==2?17:i==3?0:10),bottom=y+(i==0?27:i==1?19:i==2?17:15);
  for(int j=0;j<4;j++)if(j!=i&&fishVisible(j)){
    float ox=j==3?crabX:swimmers[j].x,oy=j==3?crabY:swimmers[j].y;
    float l=ox-(j==2?18:j==3?1:0),r=l+SeamTransit::width(j),t=oy-(j==2?17:j==3?0:10),b=oy+(j==0?27:j==1?19:j==2?17:15);
    if(left<r+6&&W+6>l&&top<b+6&&bottom+6>t)return false;
  }return true;
}
bool finishAtEdge(int index,float x){
  int direction=index==3?crabDirection:swimmers[index].direction;
  float right=x+(index==0?84:index==1?42:index==2?18:37);
  if(!fishInTank(index)||direction<0||!portal.live(nowMs())||right<W-48)return false;
  if(seam.active()){
    if(index==3){crabDirection=-1;nextCrabChoice=nowMs()+3000;}
    else{swimmers[index].direction=-1;swimmers[index].next=nowMs()+3000;}
    return true;
  }
  std::string op="seam-"+std::to_string(nowMs())+"-"+std::to_string(index)+"-"+std::to_string(ownership.revision);
  float y=index==3?crabY/H:swimmers[index].y/H,speed=index==3?crabSpeed:swimmers[index].vx;
  if(!nativeSourceClear(index,x,y*H))return false;
  seam.offer(index,true,portal.client,op.c_str(),portal.epoch,y,speed,nowMs(),fmaxf(0,W-right));placeSeam(nowMs());
  std::printf("PHONE_SEAM_OFFER fish=%s\n",creatureIds[index]);return true;
}

/** 超出 uint32 或不是完整数字时返回无效租约编号。 */
uint32_t parseEpoch(const std::string &text) {
  uint32_t value = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() ? value : 0;
}

/** 跨屏坐标来自浏览器，拒绝非有限值以免它进入鱼群状态。 */
bool parseCoordinate(const std::string &text, float &value) {
  if (text.empty()) return false;
  const char *start = text.c_str();
  char *end = nullptr;
  value = std::strtof(start, &end);
  return end == start + text.size() && std::isfinite(value);
}

void handlePhoneRequest(const ReefRequest &request, ReefReply &reply) {
  const std::string client = request.arg("client");
  const bool validClient = validToken(client.c_str(), 40);
  std::lock_guard<std::mutex> lock(sceneMutex);
  const auto respond = [&](int status = 200, const char *error = nullptr) {
    sendState(reply, request.rssi, validClient || request.route == ReefRoute::Transfer ? client : "",
              status, error);
  };

  if (request.route == ReefRoute::Transfer) {
    respond(409, "Refresh the phone page for joined crossing");
    return;
  }
  if (request.route == ReefRoute::State) {
    if (validClient) respond();
    else respond(400, "Invalid phone identifier");
    return;
  }
  if (request.route == ReefRoute::Portal) {
    if (!validClient) {
      respond(400, "Invalid phone identifier");
      return;
    }
    const uint32_t now = nowMs();
    const bool wasOpen = portal.live(now);
    if (!portal.update(client.c_str(), request.arg("near") == "1", now)) {
      respond(409, "Another phone is using the edge");
      return;
    }
    if (wasOpen != portal.live(now))
      std::printf("PHONE_PORTAL open=%d epoch=%lu\n", portal.live(now), (unsigned long)portal.epoch);
    updateSeam(now);
    respond();
    return;
  }

  const auto op = request.arg("op");
  const auto action = request.arg("action");
  const int i = creatureIndex(request.arg("fish"));
  const uint32_t epoch = parseEpoch(request.arg("epoch"));
  const uint32_t now = nowMs();
  if (i < 0 || !validClient || !validToken(op.c_str(), 64)) {
    respond(400, "Invalid crossing");
    return;
  }
  if (!portal.allows(client.c_str(), epoch, now)) {
    respond(412, "Edge closed");
    return;
  }
  if (action == "accept") {
    if (seam.fish != i || !seam.toPhone || client != seam.client || op != seam.operation || epoch != seam.epoch) {
      respond(409, "Crossing changed");
      return;
    }
    seam.run(now);
    respond();
    return;
  }
  if (action != "begin" || client != ownership.owner[i]) {
    respond(409, "Ownership changed");
    return;
  }
  if (seam.active()) {
    if (seam.fish == i && client == seam.client && op == seam.operation) respond();
    else respond(423, "Another creature is crossing");
    return;
  }
  float left = 0, height = 0, speed = 0;
  if (request.arg("edge") != "left" || !parseCoordinate(request.arg("left"), left) || left > .26f) {
    respond(409, "Not at edge");
    return;
  }
  if (!parseCoordinate(request.arg("height"), height) || !parseCoordinate(request.arg("speed"), speed)) {
    respond(400, "Invalid crossing");
    return;
  }
  height = fmaxf(i == 2 ? 28.f / H : 24.f / H, fminf(i == 3 ? 220.f / H : 216.f / H, height));
  seam.offer(i, false, client.c_str(), op.c_str(), epoch, height, speed, now, fmaxf(0, left * W));
  updateSeam(now);
  respond();
}

/** 先记录启动试验标记，使意外复位后可以退回为离线鱼缸。 */
void beginHotspot() {
  networkWanted = false;
  if (networkReady || !reefStorage) return;
  {
    std::lock_guard<std::mutex> lock(sceneMutex);
    if (!saveFlag("radioTrial", true)) return;
    saveFlag("wifiEnabled", true);
  }
  radioTrial = true;
  std::printf("PHONE_RADIO_START brownout_protection=enabled\n");
  // Wi-Fi 初始化和 HTTP 服务启动不持有状态锁。
  const esp_err_t err = reefStartNetwork(handlePhoneRequest);
  if (err != ESP_OK) {
    std::lock_guard<std::mutex> lock(sceneMutex);
    saveFlag("wifiEnabled", false);
    saveFlag("radioTrial", false);
    radioTrial = false;
    std::printf("PHONE_RADIO_FAILED aquarium_only=1 %s\n", esp_err_to_name(err));
    return;
  }
  networkReady = true;
  radioStarted = nowMs();
}

/** 读取 Arduino 版留下的新旧两种归属记录，不清空用户的 NVS 分区。 */
void phoneSetup() {
  bootToken = esp_random();
  ownership.magic = OWNERSHIP_MAGIC;
  gpio_config_t boot = {};
  boot.pin_bit_mask = 1ULL << GPIO_NUM_0;
  boot.mode = GPIO_MODE_INPUT;
  boot.pull_up_en = GPIO_PULLUP_ENABLE;
  ESP_ERROR_CHECK(gpio_config(&boot));
  uartReady = uart_driver_install(UART_NUM_0, 256, 0, 0, nullptr, 0) == ESP_OK;
  if (!uartReady) std::printf("PHONE_UART_DIAGNOSTICS_UNAVAILABLE\n");

  esp_err_t err = nvs_flash_init();
  if (err == ESP_OK) err = nvs_open("pocketreef", NVS_READWRITE, &reefStorage);
  if (err != ESP_OK) {
    std::printf("PHONE_STORAGE_UNAVAILABLE aquarium_only=1 %s\n", esp_err_to_name(err));
    return;
  }
  size_t stored = 0;
  if (nvs_get_blob(reefStorage, "fish", nullptr, &stored) == ESP_OK) {
    if (stored == sizeof(Ownership)) {
      Ownership saved{};
      if (nvs_get_blob(reefStorage, "fish", &saved, &stored) == ESP_OK &&
          saved.magic == OWNERSHIP_MAGIC) ownership = saved;
    } else if (stored == sizeof(LegacyOwnership)) {
      LegacyOwnership old{};
      if (nvs_get_blob(reefStorage, "fish", &old, &stored) == ESP_OK && old.magic == 0x52454631) {
        ownership.revision = old.revision;
        for (int i = 0; i < 2; ++i) {
          std::memcpy(ownership.owner[i], old.owner[i], 40);
          std::memcpy(ownership.lastOp[i], old.lastOp[i], 64);
          ownership.lastTarget[i] = old.lastTarget[i];
        }
        if (saveOwnership(ownership)) std::printf("PHONE_OWNERSHIP_MIGRATED existing_fish_preserved=1\n");
      }
    }
  }
  for (int i = 0; i < CREATURE_COUNT; ++i) {
    ownership.owner[i][39] = 0;
    ownership.lastOp[i][63] = 0;
    if (ownership.owner[i][0] && !validToken(ownership.owner[i], 40)) ownership.owner[i][0] = 0;
  }
  if (readFlag("radioTrial", false)) {
    saveFlag("wifiEnabled", false);
    saveFlag("radioTrial", false);
    std::printf("PHONE_SAFE_FALLBACK aquarium_only=1 hold_BOOT_2_seconds_to_retry\n");
  }
  networkWanted = readFlag("wifiEnabled", true);
  std::printf("PHONE_STATE_RESTORED revision=%lu tank_large=%d tank_small=%d\n",
              (unsigned long)ownership.revision, fishInTank(0), fishInTank(1));
}

/** 保留原来可用于实板定位的 UART 命令，每帧最多处理 120 个字符。 */
void handleUart() {
  if (!uartReady) return;
  uint8_t input[120];
  const int bytes = uart_read_bytes(UART_NUM_0, input, sizeof input, 0);
  for (int i = 0; i < bytes; ++i) {
    const char c = input[i];
    if (c != '\n') {
      if (c != '\r' && serialCommand.size() < 150) serialCommand += c;
      continue;
    }
    const auto start = serialCommand.find_first_not_of(" \t");
    const auto end = serialCommand.find_last_not_of(" \t");
    const auto command = start == std::string::npos ? std::string{} : serialCommand.substr(start, end - start + 1);
    serialCommand.clear();
    if (command == "WIFI_ON") networkWanted = true;
    else if (command == "NET_STATE") std::printf("PHONE_NETWORK %s\n", reefNetworkStatus().c_str());
    else if (command == "WIFI_SCAN") {
      const auto status = reefRequestScan();
      std::printf("PHONE_SCAN_REQUEST %s\n", esp_err_to_name(status));
    } else if (command == "REBOOT") esp_restart();
    else if (command == "STATE" || command == "RSSI") {
      wifi_sta_list_t stations = {};
      if (networkReady) esp_wifi_ap_get_sta_list(&stations);
      if (command == "RSSI") {
        for (int j = 0; j < stations.num; ++j)
          std::printf("PHONE_SIGNAL station=%d rssi=%d\n", j, stations.sta[j].rssi);
      } else {
        std::lock_guard<std::mutex> lock(sceneMutex);
        const uint32_t now = nowMs();
        std::printf("PHONE_STATE revision=%lu tank_large=%d tank_small=%d tank_octopus=%d tank_crab=%d "
                    "wifi=%d stations=%u portal=%d http=%lu httpAge=%lu\n",
                    (unsigned long)ownership.revision, fishInTank(0), fishInTank(1), fishInTank(2),
                    fishInTank(3), networkReady, static_cast<unsigned>(stations.num), portal.live(now),
                    (unsigned long)httpRequests, (unsigned long)(lastHttpAt ? now - lastHttpAt : 0));
      }
    }
  }
}

void phoneTick(uint32_t now) {
  if (networkWanted && now > 2500) beginHotspot();
  {
    std::lock_guard<std::mutex> lock(sceneMutex);
    portal.expire(nowMs());
    updateSeam(nowMs());
    if (networkReady && radioTrial && nowMs() - radioStarted > 20000) {
      if (saveFlag("radioTrial", false)) std::printf("PHONE_RADIO_STABLE trial_complete=1\n");
      radioTrial = false;
    }
  }
  if (gpio_get_level(GPIO_NUM_0) == 0) {
    if (!buttonSince) buttonSince = now;
    if (now - buttonSince > 2000) {
      if (!networkReady) networkWanted = true;
      else if (reefOpenProvisioning() == ESP_OK) std::printf("PHONE_WIFI_SETUP_OPEN\n");
      buttonSince = now;
    }
  } else buttonSince = 0;
  handleUart();
}
