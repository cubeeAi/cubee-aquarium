#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"

#define REEF_JSON_MAX_BYTES 8192

#ifdef __cplusplus
extern "C" {
#endif

/* 移植自 DeskBuddy 严格 JSON 解析器。限制输入长度和深度并拒绝重复键。 */
cJSON *reef_bounded_json_parse(const char *text, size_t length);

#ifdef __cplusplus
}
#endif
