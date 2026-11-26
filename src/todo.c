#include "todo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "todo";

#define NVS_NS     "moink"
#define NVS_KEY    "todo_doc"
#define TODO_EMPTY "{\"v\":1,\"style\":0,\"lang\":0,\"push\":1,\"done\":[],\"items\":[]}"

static char s_doc[TODO_DOC_MAX + 1] = TODO_EMPTY;
static nvs_handle_t s_nvs;
static bool s_nvs_ok;

void todo_init(void)
{
    if (nvs_open(NVS_NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed");
        return;
    }
    s_nvs_ok = true;

    size_t len = sizeof(s_doc);
    if (nvs_get_str(s_nvs, NVS_KEY, s_doc, &len) == ESP_OK && s_doc[0] == '{') {
        ESP_LOGI(TAG, "doc loaded (%u B)", (unsigned)(len - 1));
    } else {
        strcpy(s_doc, TODO_EMPTY);
    }
}

const char *todo_get_doc(void)
{
    return s_doc;
}

int todo_set_doc(const char *data, size_t len, char *err_msg, size_t err_cap)
{
    if (len == 0 || len > TODO_DOC_MAX) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "doc too large");
        return 400;
    }

    char *buf = malloc(len + 1);
    if (!buf) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "no memory");
        return 500;
    }
    memcpy(buf, data, len);
    buf[len] = '\0';

    if (strlen(buf) != len || buf[0] != '{' || buf[len - 1] != '}' || !strstr(buf, "\"items\"")) {
        free(buf);
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "bad doc");
        return 400;
    }

    if (!s_nvs_ok || nvs_set_str(s_nvs, NVS_KEY, buf) != ESP_OK) {
        free(buf);
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "store failed");
        return 500;
    }
    nvs_commit(s_nvs);

    memcpy(s_doc, buf, len + 1);
    free(buf);
    ESP_LOGI(TAG, "doc stored (%u B)", (unsigned)len);
    return 200;
}
