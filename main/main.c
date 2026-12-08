/*
 * NJUPT 校园网自动登录 (ESP32-S3)
 *
 * 工作流程:
 *   1. 连接路由器 Wi-Fi (Wrt)
 *   2. 定时访问 generate_204 探测外网是否可用
 *   3. 若被校园门户劫持, 从门户页面读取本机在校园网中的 IP,
 *      再调用 Dr.COM ePortal 接口完成认证
 *   4. 认证失败按指数退避重试, 成功后恢复定时探测
 */

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

/* ======================== 用户配置 ======================== */
/* 通过 `idf.py menuconfig` -> AutoLogin Configuration 配置, 不要写死在这里 */
#define WIFI_SSID          CONFIG_AUTOLOGIN_WIFI_SSID
#define WIFI_PASSWORD      CONFIG_AUTOLOGIN_WIFI_PASSWORD

/* 校园网账号: 学号 + 运营商后缀 (中国移动 @cmcc) */
#define PORTAL_ACCOUNT     CONFIG_AUTOLOGIN_PORTAL_ACCOUNT
#define PORTAL_ISP         CONFIG_AUTOLOGIN_PORTAL_ISP
#define PORTAL_PASSWORD    CONFIG_AUTOLOGIN_PORTAL_PASSWORD

/* 外网探测间隔 */
#define CHECK_INTERVAL_MS  CONFIG_AUTOLOGIN_CHECK_INTERVAL_MS
/* ========================================================== */

#define PORTAL_HTTPS_URL      "https://p.njupt.edu.cn:802/eportal/portal/login"
#define PORTAL_HTTP_URL       "http://10.10.244.11:801/eportal/portal/login"
#define PORTAL_HTTP_HOST_URL  "http://p.njupt.edu.cn:801/eportal/portal/login"
#define PORTAL_AP_HTTPS       "https://p.njupt.edu.cn/a79.htm"
#define PORTAL_AP_HTTP        "http://10.10.244.11/a79.htm"

#define HTTP_USER_AGENT \
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 " \
    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"

static const char *TAG = "autologin";

static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

typedef struct {
    char *body;
    size_t body_len;
    size_t body_cap;
    char location[256];
} http_get_ctx_t;

typedef enum {
    LOGIN_OK,
    LOGIN_REJECTED,
    LOGIN_RETRY,
} login_status_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_get_ctx_t *ctx = (http_get_ctx_t *)evt->user_data;
    if (ctx == NULL) {
        return ESP_OK;
    }

    if (evt->event_id == HTTP_EVENT_ON_HEADER) {
        if (evt->header_key != NULL && evt->header_value != NULL &&
            strcasecmp(evt->header_key, "Location") == 0) {
            snprintf(ctx->location, sizeof(ctx->location), "%s", evt->header_value);
        }
    } else if (evt->event_id == HTTP_EVENT_ON_DATA) {
        if (ctx->body != NULL && evt->data != NULL && evt->data_len > 0 &&
            ctx->body_len + 1 < ctx->body_cap) {
            size_t room = ctx->body_cap - 1 - ctx->body_len;
            size_t copy = (size_t)evt->data_len < room ? (size_t)evt->data_len : room;
            memcpy(ctx->body + ctx->body_len, evt->data, copy);
            ctx->body_len += copy;
            ctx->body[ctx->body_len] = '\0';
        }
    }
    return ESP_OK;
}

static esp_err_t http_get(const char *url, int timeout_ms, char *body, size_t body_cap,
                          size_t *body_len, int *status, char *location, size_t location_cap)
{
    http_get_ctx_t ctx = {
        .body = body,
        .body_len = 0,
        .body_cap = body_cap,
    };
    if (body != NULL && body_cap > 0) {
        body[0] = '\0';
    }
    if (body_len != NULL) {
        *body_len = 0;
    }
    if (status != NULL) {
        *status = 0;
    }
    if (location != NULL && location_cap > 0) {
        location[0] = '\0';
    }

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = timeout_ms,
        .disable_auto_redirect = true,
        /* 默认 512 字节缓冲区放不下带长 query 的登录请求 */
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .user_agent = HTTP_USER_AGENT,
        .event_handler = http_event_handler,
        .user_data = &ctx,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(client, "Accept-Encoding", "identity");

    esp_err_t err = esp_http_client_perform(client);
    if (status != NULL) {
        *status = esp_http_client_get_status_code(client);
    }
    if (body_len != NULL) {
        *body_len = ctx.body_len;
    }
    if (location != NULL && location_cap > 0) {
        snprintf(location, location_cap, "%s", ctx.location);
    }
    esp_http_client_cleanup(client);
    return err;
}

/* 探测外网/门户时只读取响应头, 避免不完整的 chunked 响应体导致报错 */
static esp_err_t http_probe(const char *url, int timeout_ms, int *status,
                            char *location, size_t location_cap)
{
    http_get_ctx_t ctx = {0};
    if (location != NULL && location_cap > 0) {
        location[0] = '\0';
    }
    if (status != NULL) {
        *status = 0;
    }

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = timeout_ms,
        .disable_auto_redirect = true,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .user_agent = HTTP_USER_AGENT,
        .event_handler = http_event_handler,
        .user_data = &ctx,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (status != NULL) {
            *status = esp_http_client_get_status_code(client);
        }
        if (location != NULL && location_cap > 0) {
            snprintf(location, location_cap, "%s", ctx.location);
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return err;
}

static bool is_valid_ipv4(const char *s)
{
    if (s == NULL) {
        return false;
    }
    int parts = 0;
    while (*s != '\0' && parts < 4) {
        if (!isdigit((unsigned char)*s)) {
            return false;
        }
        int value = 0;
        int digits = 0;
        while (isdigit((unsigned char)*s)) {
            value = value * 10 + (*s - '0');
            digits++;
            if (digits > 3) {
                return false;
            }
            s++;
        }
        if (value > 255) {
            return false;
        }
        parts++;
        if (*s == '.') {
            if (parts == 4) {
                return false;
            }
            s++;
        } else {
            break;
        }
    }
    return parts == 4 && *s == '\0';
}

static bool extract_js_var(const char *text, const char *name, char *out, size_t out_cap)
{
    const char *p = strstr(text, name);
    if (p == NULL) {
        return false;
    }
    p = strchr(p, '=');
    if (p == NULL) {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    char quote = *p;
    if (quote != '\'' && quote != '"') {
        return false;
    }
    p++;
    const char *end = strchr(p, quote);
    if (end == NULL) {
        return false;
    }
    size_t len = (size_t)(end - p);
    if (len == 0 || len >= out_cap) {
        return false;
    }
    memcpy(out, p, len);
    out[len] = '\0';
    return true;
}

static bool extract_user_ip(const char *text, char *out, size_t out_cap)
{
    if (text == NULL) {
        return false;
    }
    static const char *keys[] = { "UserIP=", "userip=" };
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        const char *p = text;
        while ((p = strstr(p, keys[k])) != NULL) {
            p += strlen(keys[k]);
            size_t len = 0;
            while (p[len] != '\0' && len + 1 < out_cap &&
                   (isdigit((unsigned char)p[len]) || p[len] == '.')) {
                len++;
            }
            if (len > 0) {
                memcpy(out, p, len);
                out[len] = '\0';
                if (is_valid_ipv4(out)) {
                    return true;
                }
            }
            p += len;
            if (*p == '\0') {
                break;
            }
            p++;
        }
    }
    return false;
}

static void url_encode(const char *in, char *out, size_t out_cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p != '\0'; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            if (o + 1 < out_cap) {
                out[o++] = (char)*p;
            }
        } else if (o + 3 < out_cap) {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 0x0F];
        }
    }
    out[o] = '\0';
}

static bool probe_internet(char *user_ip, size_t user_ip_cap)
{
    static const char *urls[] = {
        "http://connect.rom.miui.com/generate_204",
        "http://connectivitycheck.platform.hicloud.com/generate_204",
        "http://wifi.vivo.com.cn/generate_204",
    };
    char location[256];

    for (size_t i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
        int status = 0;
        esp_err_t err = http_probe(urls[i], 5000, &status, location, sizeof(location));
        if (err != ESP_OK) {
            ESP_LOGD(TAG, "Probe %s failed: %s", urls[i], esp_err_to_name(err));
            continue;
        }
        if (status == 204) {
            return true;
        }

        ESP_LOGW(TAG, "Probe %s returned HTTP %d (captive portal)", urls[i], status);
        if (user_ip != NULL && user_ip_cap > 0) {
            user_ip[0] = '\0';
            if (extract_user_ip(location, user_ip, user_ip_cap)) {
                ESP_LOGI(TAG, "Captive portal reports UserIP %s", user_ip);
            }
        }
        return false;
    }
    return false;
}

static bool fetch_portal_ip(char *out, size_t out_cap)
{
    char *body = malloc(16384);
    if (body == NULL) {
        ESP_LOGE(TAG, "Out of memory while fetching portal page");
        return false;
    }

    static const char *urls[] = { PORTAL_AP_HTTPS, PORTAL_AP_HTTP };
    bool found = false;
    for (size_t i = 0; i < sizeof(urls) / sizeof(urls[0]) && !found; i++) {
        int status = 0;
        size_t len = 0;
        esp_err_t err = http_get(urls[i], 8000, body, 16384, &len, &status, NULL, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Fetch %s failed: %s", urls[i], esp_err_to_name(err));
            continue;
        }
        if (status != 200) {
            ESP_LOGW(TAG, "Fetch %s returned HTTP %d", urls[i], status);
            continue;
        }

        found = extract_js_var(body, "v46ip", out, out_cap);
        if (!found) {
            found = extract_user_ip(body, out, out_cap);
        }
        if (found) {
            ESP_LOGI(TAG, "Portal reports client IP %s", out);
        } else {
            ESP_LOGW(TAG, "v46ip not found in portal page");
        }
    }

    free(body);
    return found;
}

static int parse_portal_result(const char *body)
{
    const char *p = strstr(body, "\"result\"");
    if (p == NULL) {
        return -1;
    }
    p = strchr(p, ':');
    if (p == NULL) {
        return -1;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == '"') {
        p++;
        if (strncmp(p, "ok", 2) == 0) {
            return 1;
        }
    }
    return atoi(p);
}

static void log_portal_reply(const char *body)
{
    char msg[192] = {0};
    const char *p = strstr(body, "\"msg\"");
    if (p != NULL) {
        p = strchr(p, ':');
        if (p != NULL) {
            p++;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (*p == '"') {
                p++;
                size_t i = 0;
                while (*p != '\0' && *p != '"' && i + 1 < sizeof(msg)) {
                    if (*p == '\\' && p[1] != '\0') {
                        p++;
                    }
                    msg[i++] = *p++;
                }
                msg[i] = '\0';
            }
        }
    }
    ESP_LOGW(TAG, "Portal reply: %s%s%.200s",
             msg[0] != '\0' ? msg : "(no msg)",
             msg[0] != '\0' ? " | " : "",
             body);
}

static login_status_t send_login_request(const char *endpoint, const char *user_ip)
{
    char account[96];
    char account_enc[320];
    char password_enc[160];
    char user_agent_enc[640];

    snprintf(account, sizeof(account), ",0,%s%s", PORTAL_ACCOUNT, PORTAL_ISP);
    url_encode(account, account_enc, sizeof(account_enc));
    url_encode(PORTAL_PASSWORD, password_enc, sizeof(password_enc));
    url_encode(HTTP_USER_AGENT, user_agent_enc, sizeof(user_agent_enc));

    int random_v = 500 + (int)(esp_random() % 9500);
    char url[1600];
    int n = snprintf(url, sizeof(url),
                     "%s?callback=dr1003&login_method=1&user_account=%s"
                     "&user_password=%s&wlan_user_ip=%s&wlan_user_ipv6="
                     "&wlan_user_mac=000000000000&wlan_vlan_id=0&wlan_ac_ip="
                     "&wlan_ac_name=&authex_enable=&jsVersion=4.5"
                     "&terminal_type=1&lang=zh-cn&user_agent=%s&enable_r3=0"
                     "&mac_type=0&operate=portal_login&business_type=1&v=%d&lang=zh",
                     endpoint, account_enc, password_enc, user_ip, user_agent_enc, random_v);
    if (n < 0 || n >= (int)sizeof(url)) {
        ESP_LOGE(TAG, "Login URL too long");
        return LOGIN_RETRY;
    }

    char body[1024];
    int status = 0;
    size_t len = 0;
    esp_err_t err = http_get(url, 10000, body, sizeof(body), &len, &status, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Login request to %s failed: %s", endpoint, esp_err_to_name(err));
        return LOGIN_RETRY;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "Login request to %s returned HTTP %d", endpoint, status);
        return LOGIN_RETRY;
    }

    int result = parse_portal_result(body);
    if (result == 1) {
        return LOGIN_OK;
    }
    if (result >= 0) {
        log_portal_reply(body);
        return LOGIN_REJECTED;
    }

    ESP_LOGW(TAG, "Unexpected portal response from %s", endpoint);
    return LOGIN_RETRY;
}

static bool portal_login(const char *known_ip)
{
    char user_ip[64] = {0};
    if (known_ip != NULL && is_valid_ipv4(known_ip)) {
        snprintf(user_ip, sizeof(user_ip), "%s", known_ip);
    } else if (!fetch_portal_ip(user_ip, sizeof(user_ip))) {
        ESP_LOGW(TAG, "Unable to determine campus network IP");
        return false;
    }

    ESP_LOGI(TAG, "Logging in as %s%s (IP %s)", PORTAL_ACCOUNT, PORTAL_ISP, user_ip);

    login_status_t status = send_login_request(PORTAL_HTTPS_URL, user_ip);
    if (status == LOGIN_RETRY) {
        status = send_login_request(PORTAL_HTTP_URL, user_ip);
    }
    if (status == LOGIN_RETRY) {
        status = send_login_request(PORTAL_HTTP_HOST_URL, user_ip);
    }
    return status == LOGIN_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = (wifi_event_sta_disconnected_t *)event_data;
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

        static int64_t last_log_us;
        int64_t now_us = esp_timer_get_time();
        if (now_us - last_log_us > 10 * 1000 * 1000) {
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason %d), reconnecting...", event->reason);
            last_log_us = now_us;
        }
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi connected, got IP " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               &wifi_event_handler, NULL));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
            .pmf_cfg = {
                .capable = true,
                .required = false,
            },
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "Connecting to Wi-Fi \"%s\"...", WIFI_SSID);
}

static void network_monitor_task(void *arg)
{
    bool was_online = false;
    int fail_streak = 0;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT,
                                               pdFALSE, pdTRUE, pdMS_TO_TICKS(10000));
        if ((bits & WIFI_CONNECTED_BIT) == 0) {
            was_online = false;
            continue;
        }

        char user_ip[64] = {0};
        if (probe_internet(user_ip, sizeof(user_ip))) {
            if (!was_online) {
                ESP_LOGI(TAG, "Internet is online");
            }
            was_online = true;
            fail_streak = 0;
            vTaskDelay(pdMS_TO_TICKS(CHECK_INTERVAL_MS));
            continue;
        }

        ESP_LOGW(TAG, "Internet offline, attempting campus portal login");
        bool login_ok = portal_login(user_ip[0] != '\0' ? user_ip : NULL);

        if (login_ok) {
            ESP_LOGI(TAG, "Portal accepted login, verifying connectivity...");
            vTaskDelay(pdMS_TO_TICKS(3000));
            if (probe_internet(NULL, 0)) {
                ESP_LOGI(TAG, "Internet is online after login");
                was_online = true;
                fail_streak = 0;
                vTaskDelay(pdMS_TO_TICKS(CHECK_INTERVAL_MS));
                continue;
            }
            ESP_LOGW(TAG, "Login accepted but internet is still offline");
        } else {
            ESP_LOGW(TAG, "Portal login failed");
        }

        was_online = false;
        fail_streak++;
        int delay_s = 30 << (fail_streak > 4 ? 4 : fail_streak - 1);
        if (delay_s > 300) {
            delay_s = 300;
        }
        ESP_LOGI(TAG, "Retrying in %d seconds", delay_s);
        vTaskDelay(pdMS_TO_TICKS(delay_s * 1000));
    }
}

void app_main(void)
{
    if (strlen(WIFI_SSID) == 0 || strlen(PORTAL_ACCOUNT) == 0) {
        ESP_LOGE(TAG, "Wi-Fi/portal credentials are not configured.");
        ESP_LOGE(TAG, "Run 'idf.py menuconfig' -> AutoLogin Configuration.");
        return;
    }

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    wifi_init_sta();

    xTaskCreate(network_monitor_task, "net_monitor", 16384, NULL, 5, NULL);
}
