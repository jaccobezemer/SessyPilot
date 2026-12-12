#include "p1_api.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "p1_api";

static char s_base_url[128] = {0};
static SemaphoreHandle_t s_mutex = NULL;

esp_err_t p1_api_init(const char *base_url)
{
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;
    return p1_api_set_url(base_url);
}

esp_err_t p1_api_set_url(const char *base_url)
{
    if (!base_url) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strlcpy(s_base_url, base_url, sizeof(s_base_url));
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "P1 meter URL set: %s", base_url);
    return ESP_OK;
}

/* Response collector for esp_http_client event handler */
typedef struct {
    char *buf;
    int   len;
    int   max_len;
} resp_buf_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    resp_buf_t *rb = (resp_buf_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && rb) {
        int copy = evt->data_len;
        if (rb->len + copy > rb->max_len) copy = rb->max_len - rb->len;
        if (copy > 0) {
            memcpy(rb->buf + rb->len, evt->data, copy);
            rb->len += copy;
        }
    }
    return ESP_OK;
}

/* Ephemeral GET: create client, perform, cleanup — no persistent state */
static char *http_get(const char *path, int *out_len)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (strlen(s_base_url) == 0) {
        xSemaphoreGive(s_mutex);
        return NULL;
    }
    char url[256];
    snprintf(url, sizeof(url), "%s%s", s_base_url, path);
    xSemaphoreGive(s_mutex);

    char *buf = malloc(4096);
    if (!buf) return NULL;

    resp_buf_t rb = { .buf = buf, .len = 0, .max_len = 4095 };

    esp_http_client_config_t config = {
        .url           = url,
        .timeout_ms    = 5000,
        .event_handler = http_event_handler,
        .user_data     = &rb,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) { free(buf); return NULL; }

    esp_http_client_set_header(client, "Accept", "application/json");

    esp_err_t err = esp_http_client_perform(client);
    int status    = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GET %s failed: %s", path, esp_err_to_name(err));
        free(buf);
        return NULL;
    }
    if (status != 200) {
        ESP_LOGE(TAG, "GET %s returned %d", path, status);
        free(buf);
        return NULL;
    }

    buf[rb.len] = '\0';
    if (out_len) *out_len = rb.len;
    return buf;
}

esp_err_t p1_api_get_details(p1_status_t *out)
{
    if (!out || strlen(s_base_url) == 0) return ESP_ERR_INVALID_STATE;

    char *body = http_get("/api/v2/p1/details", NULL);
    if (!body) return ESP_FAIL;

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        ESP_LOGE(TAG, "JSON parse failed for p1/details");
        return ESP_FAIL;
    }

    memset(out, 0, sizeof(*out));

    cJSON *item;
    item = cJSON_GetObjectItem(root, "power_consumed");
    if (item) out->power_consumed = (int32_t)cJSON_GetNumberValue(item);
    item = cJSON_GetObjectItem(root, "power_produced");
    if (item) out->power_produced = (int32_t)cJSON_GetNumberValue(item);
    item = cJSON_GetObjectItem(root, "power_total");
    if (item) out->power_total = (int32_t)cJSON_GetNumberValue(item);
    item = cJSON_GetObjectItem(root, "power_consumed_l1");
    if (item) out->power_consumed_l1 = (int32_t)cJSON_GetNumberValue(item);
    item = cJSON_GetObjectItem(root, "power_consumed_l2");
    if (item) out->power_consumed_l2 = (int32_t)cJSON_GetNumberValue(item);
    item = cJSON_GetObjectItem(root, "power_consumed_l3");
    if (item) out->power_consumed_l3 = (int32_t)cJSON_GetNumberValue(item);

    cJSON_Delete(root);
    return ESP_OK;
}
