#pragma once

#include <array>
#include <cstdint>

// 由 MQTT 状态锁串行保护。每个连接独享一套映射，断开时整表丢弃。
// 公共 OTA 只有一个发布任务，普通消息也会收到 PUBACK，但不能确认 OTA 票据。
class ReefOtaReceipts {
  struct Entry { int mid = 0; uint32_t ticket = 0; };
  // 与 cubee_ota 的确认队列容量一致。只保留最近的票据，超时后的重发使用新票据。
  std::array<Entry, 8> pending{};
  unsigned next = 0;
  // MQTT enqueue 不能持有回调锁。只在返回 packet ID 之前暂记并发到达的确认。
  std::array<int, 8> early{};
  unsigned count = 0;
  bool sending = false;

public:
  void begin() {
    count = 0;
    sending = true;
  }

  // 返回非零时，确认已经先于 enqueue 返回，调用方立即交还组件。
  uint32_t finish(int mid, uint32_t ticket) {
    sending = false;
    if (mid <= 0 || !ticket) return 0;
    for (unsigned i = 0; i < count; ++i)
      if (early[i] == mid) return ticket;
    pending[next++ % pending.size()] = {mid, ticket};
    return 0;
  }

  // 只消费一次，过早、重复或其它业务的 ACK 不能推进升级状态。
  uint32_t published(int mid) {
    if (mid <= 0) return 0;
    for (auto &entry : pending) {
      if (entry.mid != mid) continue;
      const auto ticket = entry.ticket;
      entry = {};
      return ticket;
    }
    if (sending && count < early.size()) early[count++] = mid;
    return 0;
  }
};
