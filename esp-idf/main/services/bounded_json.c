#include "bounded_json.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** @brief 保存 JSON 数字的原始切片，按词法顺序与 cJSON 数值节点一一对应。 */
typedef struct { const char *start; size_t length; } json_number_t;

/** @brief 检查 JSON 数字语法，拒绝 cJSON 宽松接受的前导零和不完整指数。 */
static bool valid_json_number(const char *text, size_t length)
{
    size_t i = 0;
    if (i < length && text[i] == '-') ++i;
    if (i == length) return false;
    if (text[i] == '0') ++i;
    else {
        if (text[i] < '1' || text[i] > '9') return false;
        while (i < length && isdigit((unsigned char)text[i])) ++i;
    }
    if (i < length && text[i] == '.') {
        size_t start = ++i;
        while (i < length && isdigit((unsigned char)text[i])) ++i;
        if (start == i) return false;
    }
    if (i < length && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < length && (text[i] == '+' || text[i] == '-')) ++i;
        size_t start = i;
        while (i < length && isdigit((unsigned char)text[i])) ++i;
        if (start == i) return false;
    }
    return i == length;
}

/** @brief 在 cJSON 递归解析之前限制嵌套并扫描数值/字符串；避免深层输入耗尽 MQTT 任务栈。 */
static bool scan_numbers(const char *text, size_t length, json_number_t *numbers, size_t *count)
{
    unsigned depth = 0;
    for (size_t i = 0; i < length;) {
        if (text[i] == '"') {
            ++i;
            while (i < length && text[i] != '"') {
                if (text[i] == '\\') {
                    ++i;
                    if (i == length) return false;
                    if (text[i] == 'u' && length - i >= 5 && memcmp(text + i, "u0000", 5) == 0) return false;
                }
                ++i;
            }
            if (i == length) return false;
            ++i;
        } else if (text[i] == '-' || isdigit((unsigned char)text[i])) {
            size_t start = i++;
            while (i < length && (isdigit((unsigned char)text[i]) || strchr(".eE+-", text[i]) != NULL)) ++i;
            if (*count == 128 || !valid_json_number(text + start, i - start)) return false;
            numbers[*count] = (json_number_t){text + start, i - start};
            ++*count;
        } else {
            if (text[i] == '{' || text[i] == '[') { if (++depth > 16) return false; }
            else if (text[i] == '}' || text[i] == ']') { if (depth == 0) return false; --depth; }
            ++i;
        }
    }
    return depth == 0;
}

/** @brief 递归拒绝重复对象键，并把数值节点替换为精确 Raw token；深度超过 16 时拒绝。 */
static bool preserve_numbers(cJSON *node, const json_number_t *numbers, size_t count, size_t *index, unsigned depth)
{
    if (depth > 16) return false;
    if (cJSON_IsObject(node)) {
        for (cJSON *child = node->child; child != NULL; child = child->next)
            for (cJSON *other = child->next; other != NULL; other = other->next)
                if (strcmp(child->string, other->string) == 0) return false;
    }
    if (cJSON_IsNumber(node)) {
        if (*index >= count) return false;
        const json_number_t number = numbers[(*index)++];
        char *raw = cJSON_malloc(number.length + 1);
        if (raw == NULL) return false;
        memcpy(raw, number.start, number.length); raw[number.length] = '\0';
        node->type = cJSON_Raw; node->valuestring = raw;
    }
    for (cJSON *child = node->child; child != NULL; child = child->next)
        if (!preserve_numbers(child, numbers, count, index, depth + 1)) return false;
    return true;
}

/** @brief 按有界长度解析 MQTT JSON，原始整数在 cJSON 序列化后保持完全相同。 */
cJSON *reef_bounded_json_parse(const char *text, size_t length)
{
    if (text == NULL || length == 0 || length > REEF_JSON_MAX_BYTES || memchr(text, '\0', length) != NULL) return NULL;
    json_number_t numbers[128]; size_t count = 0, index = 0;
    if (!scan_numbers(text, length, numbers, &count)) return NULL;
    char *terminated = cJSON_malloc(length + 1);
    if (terminated == NULL) return NULL;
    memcpy(terminated, text, length); terminated[length] = '\0';
    cJSON *root = cJSON_ParseWithLengthOpts(terminated, length + 1, NULL, true);
    cJSON_free(terminated);
    if (root == NULL) return NULL;
    if (!preserve_numbers(root, numbers, count, &index, 0) || index != count) {
        cJSON_Delete(root); return NULL;
    }
    return root;
}
