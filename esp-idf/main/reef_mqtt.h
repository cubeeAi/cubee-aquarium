#pragma once

/** 出厂身份缺失时不建立 MQTT 连接或启动授时。 */
void reefMqttPrepare();

/** 仅由网络任务操作 MQTT 客户端生命周期，SDK 回调只交接报文和状态。 */
void reefMqttTick(bool hasStationIp);
bool reefMqttReady();
