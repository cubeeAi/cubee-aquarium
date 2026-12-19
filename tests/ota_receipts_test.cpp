// 离线复现 MQTT 线程和 OTA 任务的两种回调顺序。只返回本会话已登记的票据。
#include "services/ota_receipts.h"
#include <cassert>

int main() {
  ReefOtaReceipts receipts;
  receipts.begin();
  assert(!receipts.finish(42, 100));
  assert(!receipts.published(41));
  assert(receipts.published(42) == 100);
  assert(!receipts.published(42));

  // 客户端在 enqueue 返回前已经送达，普通业务的确认也可能同时到达。
  receipts.begin();
  assert(!receipts.published(56));
  assert(!receipts.published(57));
  assert(receipts.finish(56, 101) == 101);
  assert(!receipts.published(56));

  // 失败的入队、无票据的普通响应以及旧连接的回执都不能确认接单。
  receipts.begin();
  assert(!receipts.finish(-1, 102));
  assert(!receipts.published(-1));
  receipts.begin();
  assert(!receipts.finish(60, 0));
  assert(!receipts.published(60));
  receipts.begin();
  assert(!receipts.finish(61, 103));
  receipts = {};
  assert(!receipts.published(61));
  receipts.begin();
  assert(!receipts.finish(61, 104));
  assert(receipts.published(61) == 104);

  // 重试次数超过在途上限时，只能遗弃过期票据，不可将旧回执归到新消息。
  for (int i = 1; i <= 9; ++i) {
    receipts.begin();
    assert(!receipts.finish(i, 200 + i));
  }
  assert(!receipts.published(1));
  assert(receipts.published(9) == 209);
}
