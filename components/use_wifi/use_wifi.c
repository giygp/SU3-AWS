/*
 * @Author: zhong chenjian zhongcj@softide.cn
 * @Date: 2021-10-07 23:03:40
 * @LastEditors: zhong chenjian zhongcj@softide.cn
 * @LastEditTime: 2022-06-27 14:05:33
 * @FilePath: /smart-air-bed-board-program/components/use_wifi/use_wifi.c
 * @Description: 这是默认设置,请设置`customMade`, 打开koroFileHeader查看配置 进行设置: https://github.com/OBKoro1/koro1FileHeader/wiki/%E9%85%8D%E7%BD%AE
 */
#include "use_wifi.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "esp_sntp.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_tls.h"
#include "mbedtls/error.h"
#include "mbedtls/x509.h"
#include "common.h"
#include "nvs_flash.h"
#include "esp_smartconfig.h"
#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include <lwip/netdb.h>
#include "cJSON.h"
#include "mqtt_client.h"
#include <errno.h>
#include "freertos/semphr.h"
#include "esp_flash.h"
#include "esp_flash_spi_init.h"
#include "esp_partition.h"
#include "esp_vfs.h"
#include "esp_vfs_fat.h"
#include "esp_spi_flash.h"
#include "nvs_flash.h"
#include "esp_attr.h"
#include "use_ota.h"
#include "app_control.h"
#include "esp_task_wdt.h"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1
#define MAXIMUM_RETRY_WIFI (5)
#define MAXIMUM_RETRY_SNTP (60)

/* ==================== MQTT 调试日志开关 ==================== */
/* 1=开启 MQTT 连接/发布失败诊断日志（现场排查网络差/DNS/证书/errno）
 * 0=关闭（量产），只保留原有基础日志 */
#ifndef MQTT_DEBUG_LOG
#define MQTT_DEBUG_LOG 1
#endif

/* AWS IoT Core MQTT: mutual TLS (x.509) on port 8883.
 * Server CA / device certificate / device private key are read at connect time
 * from the dedicated "nvs_certs" NVS partition (keys written by factory bin):
 *   namespace "certs": "root_ca", "dev_cert", "dev_key" (PEM blobs) */
#define AWS_MQTT_BROKER_PORT 8883
#define AWS_CERT_BUF_SIZE 2048

// topic

char ota_infor_publish_topic[64] = {0};     // 缩减为64
char ota_progress_publish_topic[64] = {0};  /* /ota/device/progress/... */
char user_5s_data_publish_topic[64] = {0};
char user_60s_data_publish_topic[64] = {0};
char user_sa_data_publish_topic[64] = {0};
char user_sleep_data_publish_topic[64] = {0};
char user_cli_data_subscribe_topic[64] = {0};
char user_cli_data_publish_topic[64] = {0};
char ota_upgrade_subscribe_topic[64] = {0};
char mqtt_connect_aws_url[128] = {0};
/** mqtts://host:端口，生命周期需覆盖 MQTT 客户端存续期 */
static char s_mqtt_uri[160];
char mc_cli_data_subscribe_topic[64] = {0};
char mc_cli_data_publish_topic[64] = {0};
static const char *TAG = "wifi station";
static const char *FLASH_LOG_TAG = "flash";

/* AWS x.509 material loaded from the "nvs_certs" partition */
static char s_aws_server_cert[AWS_CERT_BUF_SIZE];
static char s_aws_device_cert[AWS_CERT_BUF_SIZE];
static char s_aws_device_key[AWS_CERT_BUF_SIZE];

static bool aws_load_cert_blob(nvs_handle_t h, const char *key, char *buf, size_t buf_size)
{
    size_t len = buf_size - 1U;
    esp_err_t err = nvs_get_blob(h, key, buf, &len);
    if (err != ESP_OK) {
        /* also accept string entries */
        err = nvs_get_str(h, key, buf, &len);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_certs: read '%s' failed: %s", key, esp_err_to_name(err));
        return false;
    }
    buf[len] = '\0';
    return true;
}

static bool aws_certs_load(void)
{
    esp_err_t err = nvs_flash_init_partition("nvs_certs");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_certs init failed: %s (partition flashed?)", esp_err_to_name(err));
        return false;
    }
    nvs_handle_t h;
    err = nvs_open_from_partition("nvs_certs", "certs", NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_certs open namespace 'certs' failed: %s", esp_err_to_name(err));
        return false;
    }
    bool ok = aws_load_cert_blob(h, "root_ca", s_aws_server_cert, sizeof(s_aws_server_cert)) &&
              aws_load_cert_blob(h, "dev_cert", s_aws_device_cert, sizeof(s_aws_device_cert)) &&
              aws_load_cert_blob(h, "dev_key", s_aws_device_key, sizeof(s_aws_device_key));
    nvs_close(h);
    if (ok) {
        ESP_LOGI(TAG, "AWS certs loaded from nvs_certs (ca=%uB cert=%uB key=%uB)",
                 (unsigned)strlen(s_aws_server_cert),
                 (unsigned)strlen(s_aws_device_cert),
                 (unsigned)strlen(s_aws_device_key));
    }
    return ok;
}

extern char last_saved_ssid[32];
extern char last_saved_passwd[64];
extern char last_saved_aws_url[96];

int s_retry_num = 0;
static int s_mqtt_retry_num = 0;
static uint8_t s_sntp_started = 0;
static uint8_t s_mqtt_started_after_sntp = 0;
static bool s_sntp_synced = false;
static int s_mqtt_sub_cli_msg_id = -1;

/* 最近一次 WiFi 断开原因（WIFI_REASON_xxx），用于区分「WiFi 掉了」和「MQTT 链路失败」 */
static int s_last_wifi_disconnect_reason = -1;
/* 最近一次 MQTT_EVENT_ERROR 的错误快照：DISCONNECTED 事件本身不带原因，
 * 用它把具体失败原因（DNS/超时/TLS/证书/errno）补充到断连日志和 BLE 诊断里 */
static esp_mqtt_error_codes_t s_last_mqtt_error;
static bool s_mqtt_error_valid = false;
/* 自上一次 DISCONNECTED 以来是否出现过 ERROR（避免下次无 ERROR 的断连误报旧错误） */
static bool s_mqtt_error_pending = false;
static int32_t s_last_mqtt_error_uptime_s = 0;
/* 诊断快照读写保护（mqtt_task 写 / BLE 任务读） */
static portMUX_TYPE s_mqtt_diag_mux = portMUX_INITIALIZER_UNLOCKED;
static EventGroupHandle_t s_wifi_event_group;
extern device_info_t *device_info;
char *mqtt_json_send;
char mqtt_device_send_time[] = "1412574889";
cJSON *pJsonRoot;
cJSON *pCmdAdress;
esp_mqtt_client_handle_t client;
uint8_t wifi_link_event_id;

/* 当前 MQTT 客户端是否不是用「现在生效的 aws_url」创建的。
 * 完整配网（带 ssid）只重启 WiFi、不重建客户端，若不下发这一步，
 * 蓝牙新下发的 aws_url 要到下次重启才生效，排查时会被误导。 */
static bool mqtt_client_url_stale(void)
{
    const char *want = (device_info != NULL && device_info->aws_url[0] != '\0')
                           ? device_info->aws_url
                           : MY_AWS_URL;
    return (client == NULL) || (strcmp(mqtt_connect_aws_url, want) != 0);
}

wifi_config_t wifi_config = {
    .sta = {
        .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        .threshold.rssi = -80,                      // 信号强度阈值：-80db
        .scan_method = WIFI_ALL_CHANNEL_SCAN,       // 强制全信道扫描
        .pmf_cfg = {
            .capable = true,
            .required = false},
    },
};

/* 获 IP 后立即 SNTP（IP 直连，避免 DNS 延迟）；同步成功回调里启动 MQTT */
static void on_sntp_synced(struct timeval *tv)
{
    time_t now_ts;

    (void)tv;
    s_sntp_synced = true;
    if (device_info != NULL) {
        device_info->utc.flag = true;
        /* 与 utc_get_task 解耦：SNTP 一成功就写入 TS，避免上报窗口读到 0 */
        now_ts = time(NULL);
        if (now_ts > 0) {
            device_info->utc.time_stamp = (uint32_t)now_ts;
        }
    }
    if (!s_mqtt_started_after_sntp) {
        s_mqtt_started_after_sntp = 1;
        use_wifi_mqtt_init_and_start_after_time_sync();
    }
    ESP_LOGI(TAG, "SNTP sync ok, ts=%lu, MQTT init triggered",
             (unsigned long)(device_info ? device_info->utc.time_stamp : 0));
}

static void start_sntp_once(void)
{
    if (s_sntp_started) {
        return;
    }
    s_sntp_started = 1;

    sntp_set_time_sync_notification_cb(on_sntp_synced);
    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);

    ip_addr_t ntp_addr;
    ipaddr_aton("203.107.6.88", &ntp_addr); /* ntp.aliyun.com */
    sntp_setserver(0, &ntp_addr);

    ip_addr_t ntp_addr2;
    ipaddr_aton("114.118.7.163", &ntp_addr2); /* ntp1.aliyun.com 备用 */
    sntp_setserver(1, &ntp_addr2);

    setenv("TZ", "CST-8", 1);
    tzset();
    sntp_init();
    APP_LOG_DEBUG(TAG, "SNTP started on GOT_IP (IP direct)");
}

/* 解析 OTA upgrade 下行并启动 HTTPS 下载（兼容 data / params 字段） */
static void mqtt_handle_ota_upgrade_payload(const char *payload)
{
    cJSON *root = NULL;
    cJSON *data_obj = NULL;
    cJSON *ver_item = NULL;
    cJSON *url_item = NULL;
    cJSON *mod_item = NULL;
    char module[24] = {0};
    bool is_sensor;

    if (payload == NULL || payload[0] == '\0') {
        ESP_LOGE(TAG, "OTA upgrade payload empty");
        return;
    }

    root = cJSON_Parse(payload);
    if (root == NULL) {
        ESP_LOGE(TAG, "OTA upgrade JSON parse fail");
        return;
    }

    data_obj = cJSON_GetObjectItem(root, "data");
    if (data_obj == NULL) {
        data_obj = cJSON_GetObjectItem(root, "params");
    }
    if (data_obj == NULL) {
        ESP_LOGE(TAG, "OTA upgrade missing data/params");
        cJSON_Delete(root);
        return;
    }

    ver_item = cJSON_GetObjectItem(data_obj, "version");
    url_item = cJSON_GetObjectItem(data_obj, "url");
    if (ver_item == NULL || ver_item->valuestring == NULL ||
        url_item == NULL || url_item->valuestring == NULL) {
        ESP_LOGE(TAG, "OTA upgrade missing version/url");
        cJSON_Delete(root);
        return;
    }

    memset(device_info->ota.upgrade_version, 0, sizeof(device_info->ota.upgrade_version));
    strncpy(device_info->ota.upgrade_version, ver_item->valuestring,
            sizeof(device_info->ota.upgrade_version) - 1);
    memset(device_info->ota.url, 0, sizeof(device_info->ota.url));
    strncpy(device_info->ota.url, url_item->valuestring, sizeof(device_info->ota.url) - 1);

    mod_item = cJSON_GetObjectItem(data_obj, "module");
    if (mod_item != NULL && mod_item->valuestring != NULL && mod_item->valuestring[0] != '\0') {
        strncpy(module, mod_item->valuestring, sizeof(module) - 1);
    } else {
        strncpy(module, "(none)", sizeof(module) - 1);
    }

    is_sensor = ota_upgrade_is_sensor_fw(device_info->ota.upgrade_version);
    /* 不打印 running→target，避免把 ESP 版本和传感器包写成一次升级 */
    APP_LOG_DEBUG(TAG, "OTA recv module=%s version=%s type=%s",
             module, device_info->ota.upgrade_version,
             is_sensor ? "sensor" : "esp");
    APP_LOG_DEBUG(TAG, "OTA download url: %s", device_info->ota.url);
    if (strncmp(device_info->ota.url, "https://", 8) == 0) {
        APP_LOG_DEBUG(TAG, "OTA download transport=HTTPS (TLS)");
    } else if (strncmp(device_info->ota.url, "http://", 7) == 0) {
        ESP_LOGW(TAG, "OTA download transport=HTTP (no TLS)");
    } else {
        ESP_LOGW(TAG, "OTA download transport=unknown");
    }
    cJSON_Delete(root);

    /* SU2/SU3 传感器包：下载到 ESP，勿走板端 esp_https_ota（会 chip id 失败） */
    if (is_sensor) {
        sensor_ota_start();
    } else {
        ota_start();
    }
}

//wifi操作函数
static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    static uint32_t last_disconnect_time = 0;
    (void)last_disconnect_time;
    //开始连接wifi
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        esp_wifi_connect();
    }
    //wifi断开
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        s_last_wifi_disconnect_reason = ((wifi_event_sta_disconnected_t *)event_data)->reason;
        ESP_LOGW(TAG, "WiFi disconnected, reason: %d", s_last_wifi_disconnect_reason);
        APP_LOG_DEBUG(TAG, "Connecting to SSID: %s", (const char *)wifi_config.sta.ssid);
        APP_LOG_DEBUG(TAG, "With Password: %s", (const char *)wifi_config.sta.password);

        esp_wifi_connect();
        set_wifi_status(WIFI_STATUS_RECONNECTING);
        if (++s_retry_num > 120) {
            ESP_LOGE(TAG, "WiFi reconnect timeout, rebooting...");
            esp_restart();
        }
        APP_LOG_DEBUG(TAG, "retry to connect to the AP,num %d",s_retry_num);
    }

    // 新增：丢失 IP 地址，IP 地址重置为 0 则断开
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP)
    {
        ESP_LOGW(TAG, "Lost IP address. Trying to reconnect...");
        esp_wifi_disconnect();
    }
    //wifi连接/获取ip地址成功
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        APP_LOG_DEBUG(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        APP_LOG_DEBUG(TAG, "connected");
        set_wifi_status(WIFI_STATUS_CONNECTED);
        start_sntp_once();
        /* 仅 HTTPS 下载 pause MQTT 时禁止 start；串口刷写阶段应允许重连 */
        if (client != NULL && !ota_mqtt_is_paused()) {
            if (mqtt_client_url_stale()) {
                /* 配网改了 aws_url：销毁旧客户端，按新地址重建并启动 */
                ESP_LOGW(TAG, "aws_url changed on provisioning, rebuild MQTT client");
                use_wifi_mqtt_init_and_start_after_time_sync();
            } else {
                esp_err_t merr = esp_mqtt_client_start(client);
                /* ESP_FAIL 表示客户端已启动（库内部会打 "Client has started"），属于正常情况。
                 * 其余非 OK 都打出来：配网时 app_control 刚调过 esp_mqtt_client_stop()，
                 * 客户端可能仍处于「正在停止」状态，start 会返回 INVALID_STATE，
                 * 此时若静默忽略，客户端停完后就不会再被拉起（表现为配网后 MQTT 无任何日志） */
                if (merr != ESP_OK && merr != ESP_FAIL) {
                    ESP_LOGW(TAG, "esp_mqtt_client_start on GOT_IP: %s",
                             esp_err_to_name(merr));
                }
            }
        }
        else if (ota_mqtt_is_paused()) {
            ESP_LOGW(TAG, "MQTT paused by OTA download, skip start on GOT_IP");
        }
        else if (client == NULL && s_mqtt_started_after_sntp) {
            /* 客户端曾创建过但当前为空（创建失败等）：按现在的 aws_url 补建并启动 */
            ESP_LOGW(TAG, "MQTT client is NULL on GOT_IP, rebuild with current aws_url");
            use_wifi_mqtt_init_and_start_after_time_sync();
        }
#if 0 // ===== 旧逻辑：GOT_IP 时按 changed 落盘 ssid/passwd/aws_url，已改为 MQTT 连上后统一落盘 =====
        bool ssid_changed = strcmp((char *)last_saved_ssid,
                                   (char *)device_info->wifi.one_key_config.ssid) != 0;
        bool passwd_changed = strcmp((char *)last_saved_passwd,
                                     (char *)device_info->wifi.one_key_config.passwd) != 0;
        bool aws_url_changed = strcmp((char *)last_saved_aws_url,
                                      (char *)device_info->aws_url) != 0;
        if (get_one_key_config_wifi_status() || ssid_changed || passwd_changed)
        {
            wifi_link_event_id = wifi_ok;
            BaseType_t xStatus = xQueueSend(device_info->wifi.one_key_config.xQueue, &wifi_link_event_id, 0);
            if (xStatus != pdPASS)
            {
                APP_LOG_DEBUG("Could not send to the queue.\r\n");
            }

            /* 仅当 ssid/passwd/aws_url 任一与上次保存值不同才写 NVS，
             * 避免配网后每次重连都擦写 flash */
            if (ssid_changed || passwd_changed || aws_url_changed)
            {
                nvs_handle nvs_config_handler;
                ESP_ERROR_CHECK(nvs_open("config_cfg", NVS_READWRITE, &nvs_config_handler));
                ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "wifiSsid", device_info->wifi.one_key_config.ssid));
                ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "wifiPasswd", device_info->wifi.one_key_config.passwd));
                ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "aws_url", device_info->aws_url));
                ESP_ERROR_CHECK(nvs_commit(nvs_config_handler));
                nvs_close(nvs_config_handler);
                strncpy(last_saved_ssid, (char *)device_info->wifi.one_key_config.ssid, sizeof(last_saved_ssid));
                strncpy(last_saved_passwd, (char *)device_info->wifi.one_key_config.passwd, sizeof(last_saved_passwd));
                strncpy(last_saved_aws_url, device_info->aws_url, sizeof(last_saved_aws_url));
                APP_LOG_DEBUG("last_saved_ssid = %s\r\n",last_saved_ssid);
                ESP_LOGI(FLASH_LOG_TAG, "wifi/aws_url saved to NVS: ssid=%s aws_url=%s",
                         device_info->wifi.one_key_config.ssid,
                         device_info->aws_url);
            } else {
                APP_LOG_DEBUG(TAG, "wifi creds unchanged, skip NVS write");
            }
#endif

        /* 新逻辑：配网中 → 仅通知 App wifiOk；Flash 写入延后到 MQTT 连接成功
         * （MQTT_EVENT_CONNECTED → config_save_provision()），WiFi 通了但 MQTT 没通不落盘 */
        if (get_one_key_config_wifi_status())
        {
            wifi_link_event_id = wifi_ok;
            BaseType_t xStatus = xQueueSend(device_info->wifi.one_key_config.xQueue, &wifi_link_event_id, 0);
            if (xStatus != pdPASS)
            {
                APP_LOG_DEBUG("Could not send to the queue.\r\n");
            }
        }
    }
}

/* ==================== MQTT 失败原因日志 ==================== */

#if MQTT_DEBUG_LOG
static const char *mqtt_error_type_str(esp_mqtt_error_type_t type)
{
    switch (type) {
    case MQTT_ERROR_TYPE_NONE:
        return "NONE";
    case MQTT_ERROR_TYPE_TCP_TRANSPORT:
        return "TCP_TRANSPORT (TCP/TLS)";
    case MQTT_ERROR_TYPE_CONNECTION_REFUSED:
        return "CONNECTION_REFUSED (broker)";
    default:
        return "UNKNOWN";
    }
}

static const char *mqtt_connect_rc_str(esp_mqtt_connect_return_code_t rc)
{
    switch (rc) {
    case MQTT_CONNECTION_ACCEPTED:
        return "accepted";
    case MQTT_CONNECTION_REFUSE_PROTOCOL:
        return "refused: wrong protocol version";
    case MQTT_CONNECTION_REFUSE_ID_REJECTED:
        return "refused: client id rejected";
    case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE:
        return "refused: server unavailable";
    case MQTT_CONNECTION_REFUSE_BAD_USERNAME:
        return "refused: bad username/password";
    case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED:
        return "refused: not authorized";
    default:
        return "unknown";
    }
}

/* 把 mbedTLS 的证书校验 flags 翻译成可读文本（值定义见 mbedtls/x509.h） */
static void mqtt_cert_flags_str(int flags, char *buf, size_t buf_len)
{
    size_t off = 0;

    if (buf == NULL || buf_len == 0) {
        return;
    }
    buf[0] = '\0';

#define MQTT_ADD_CERT_FLAG(bit, text)                                   \
    do {                                                                \
        if ((flags & (bit)) != 0) {                                     \
            size_t n = (size_t)snprintf(buf + off, buf_len - off,       \
                                        "%s%s", off ? " | " : "", (text)); \
            if (n >= buf_len - off) {                                   \
                break;                                                  \
            }                                                           \
            off += n;                                                   \
        }                                                               \
    } while (0)

    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_EXPIRED,       "cert expired");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_REVOKED,       "cert revoked");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_CN_MISMATCH,   "cert CN mismatch");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_NOT_TRUSTED,   "cert not trusted");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCRL_NOT_TRUSTED,    "CRL not trusted");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCRL_EXPIRED,        "CRL expired");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_MISSING,       "cert missing");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_SKIP_VERIFY,   "cert verify skipped");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_OTHER,         "cert other error");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_FUTURE,        "cert not yet valid");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCRL_FUTURE,         "CRL not yet valid");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_KEY_USAGE,     "key usage mismatch");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_EXT_KEY_USAGE, "ext key usage mismatch");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_NS_CERT_TYPE,  "nsCertType mismatch");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_BAD_MD,        "cert bad hash alg");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_BAD_PK,        "cert bad PK alg");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCERT_BAD_KEY,       "cert bad key");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCRL_BAD_MD,         "CRL bad hash alg");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCRL_BAD_PK,         "CRL bad PK alg");
    MQTT_ADD_CERT_FLAG(MBEDTLS_X509_BADCRL_BAD_KEY,        "CRL bad key");
#undef MQTT_ADD_CERT_FLAG

    if (off == 0 && flags != 0) {
        snprintf(buf, buf_len, "unknown flags 0x%08x", (unsigned)flags);
    }
}

/* 打印 MQTT_EVENT_ERROR 携带的全部错误信息 */
static void mqtt_log_error_detail(const esp_mqtt_error_codes_t *err)
{
    char text[192];

    if (err == NULL) {
        ESP_LOGE(TAG, "MQTT error: error_handle is NULL");
        return;
    }

    ESP_LOGE(TAG, "MQTT error: type=%s", mqtt_error_type_str(err->error_type));
    if (err->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        ESP_LOGE(TAG, "  broker refused connection: rc=%d (%s)",
                 (int)err->connect_return_code,
                 mqtt_connect_rc_str(err->connect_return_code));
    }

    if (err->esp_tls_last_esp_err != 0) {
        ESP_LOGE(TAG, "  esp-tls error: 0x%08x (%s)",
                 (unsigned)err->esp_tls_last_esp_err,
                 esp_err_to_name(err->esp_tls_last_esp_err));
    }
    if (err->esp_tls_stack_err != 0) {
        text[0] = '\0';
#if defined(MBEDTLS_ERROR_C)
        mbedtls_strerror(err->esp_tls_stack_err, text, sizeof(text));
#endif
        ESP_LOGE(TAG, "  tls stack error: 0x%08x (%s)",
                 (unsigned)err->esp_tls_stack_err,
                 text[0] ? text : "unknown");
    }
    if (err->esp_tls_cert_verify_flags != 0) {
        mqtt_cert_flags_str(err->esp_tls_cert_verify_flags, text, sizeof(text));
        ESP_LOGE(TAG, "  cert verify flags: 0x%08x [%s]",
                 (unsigned)err->esp_tls_cert_verify_flags, text);
    }
    if (err->esp_transport_sock_errno != 0) {
        ESP_LOGE(TAG, "  socket errno: %d (%s)",
                 err->esp_transport_sock_errno,
                 strerror(err->esp_transport_sock_errno));
    }
}

/* 打印断连时的网络现场，便于区分「WiFi 掉了」和「WiFi 正常但 MQTT 链路失败」 */
static void log_mqtt_net_context(const char *when)
{
    wifi_ap_record_t ap_info;
    /* v4.4.x 没有 esp_netif_get_default_netif()，默认 STA netif 的 ifkey 固定为 WIFI_STA_DEF */
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;
    esp_err_t err;

    err = esp_wifi_sta_get_ap_info(&ap_info);
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "%s: WiFi connected ssid=%s rssi=%d dBm ch=%u",
                 when, (const char *)ap_info.ssid, ap_info.rssi,
                 (unsigned)ap_info.primary);
    } else {
        ESP_LOGW(TAG, "%s: WiFi not connected (%s), wifi_retry=%d",
                 when, esp_err_to_name(err), s_retry_num);
    }

    if (netif != NULL && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
        ESP_LOGW(TAG, "%s: ip=" IPSTR " mask=" IPSTR " gw=" IPSTR,
                 when, IP2STR(&ip_info.ip), IP2STR(&ip_info.netmask),
                 IP2STR(&ip_info.gw));
    } else {
        ESP_LOGW(TAG, "%s: no valid IP", when);
    }

    ESP_LOGW(TAG, "%s: mqtt_status=%u wifi_status=%u heap_free=%u uptime=%us",
             when, (unsigned)get_mqtt_status(), (unsigned)get_wifi_status(),
             (unsigned)esp_get_free_heap_size(),
             (unsigned)(esp_timer_get_time() / 1000000ULL));
}
#endif /* MQTT_DEBUG_LOG */

/* ==================== MQTT 诊断快照（BLE/App 查询） ==================== */

static const char *mqtt_diag_rc_str(int rc)
{
    switch (rc) {
    case MQTT_CONNECTION_ACCEPTED:
        return "accepted";
    case MQTT_CONNECTION_REFUSE_PROTOCOL:
        return "wrong protocol";
    case MQTT_CONNECTION_REFUSE_ID_REJECTED:
        return "client id rejected";
    case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE:
        return "server unavailable";
    case MQTT_CONNECTION_REFUSE_BAD_USERNAME:
        return "bad username/password";
    case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED:
        return "not authorized";
    default:
        return "unknown";
    }
}

/* 证书校验 flags → 最短可读文本（按最常见原因优先） */
static const char *mqtt_diag_cert_str(int flags)
{
    if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED) return "cert not trusted";
    if (flags & MBEDTLS_X509_BADCERT_EXPIRED)     return "cert expired";
    if (flags & MBEDTLS_X509_BADCERT_FUTURE)      return "cert not yet valid";
    if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) return "cert CN mismatch";
    if (flags & MBEDTLS_X509_BADCERT_MISSING)     return "cert missing";
    if (flags & MBEDTLS_X509_BADCERT_REVOKED)     return "cert revoked";
    if (flags & MBEDTLS_X509_BADCRL_NOT_TRUSTED)  return "CRL not trusted";
    if (flags & MBEDTLS_X509_BADCRL_EXPIRED)      return "CRL expired";
    return "cert verify failed";
}

const char *use_wifi_mqtt_diag_type(const mqtt_diag_t *d)
{
    if (d == NULL) {
        return "UNKNOWN";
    }
    if (d->valid) {
        if (d->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            return (d->connect_rc == MQTT_CONNECTION_REFUSE_BAD_USERNAME ||
                    d->connect_rc == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED)
                       ? "AUTH" : "REFUSED";
        }
        if (d->cert_flags != 0) {
            return "CERT";
        }
        if (d->esp_tls_err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME) {
            return "DNS";
        }
        if (d->esp_tls_err == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT) {
            return "TIMEOUT";
        }
        if (d->esp_tls_err == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST ||
            d->esp_tls_err == ESP_ERR_ESP_TLS_CANNOT_CREATE_SOCKET) {
            return "TCP";
        }
        if (d->esp_tls_err == ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED ||
            d->esp_tls_err == ESP_ERR_MBEDTLS_SSL_SETUP_FAILED) {
            return "TLS";
        }
        if (d->esp_tls_err == ESP_ERR_MBEDTLS_X509_CRT_PARSE_FAILED ||
            d->esp_tls_err == ESP_ERR_MBEDTLS_PK_PARSE_KEY_FAILED ||
            d->esp_tls_err == ESP_ERR_MBEDTLS_SSL_CONF_OWN_CERT_FAILED ||
            d->esp_tls_err == ESP_ERR_MBEDTLS_CERT_PARTLY_OK) {
            return "CERT";
        }
        if (d->tls_stack_err != 0) {
            return "TLS";
        }
        if (d->sock_errno != 0) {
            return "TCP";
        }
        return "MQTT";
    }
    if (!d->sntp_synced) {
        return "SNTP";
    }
    if (!d->started) {
        return "INIT";
    }
    if (d->wifi_status != WIFI_STATUS_CONNECTED) {
        return "WIFI";
    }
    return "MQTT";
}

const char *use_wifi_mqtt_diag_brief(const mqtt_diag_t *d, char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return "";
    }
    buf[0] = '\0';
    if (d == NULL) {
        snprintf(buf, len, "no diag");
        return buf;
    }

    if (d->valid) {
        if (d->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            snprintf(buf, len, "broker refused rc=%d (%s)", d->connect_rc,
                     mqtt_diag_rc_str(d->connect_rc));
        } else if (d->cert_flags != 0) {
            snprintf(buf, len, "%s (flags=0x%x)",
                     mqtt_diag_cert_str(d->cert_flags), (unsigned)d->cert_flags);
        } else if (d->esp_tls_err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME) {
            snprintf(buf, len, "DNS lookup failed");
        } else if (d->esp_tls_err == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT) {
            snprintf(buf, len, "TCP connect timeout");
        } else if (d->esp_tls_err == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST) {
            snprintf(buf, len, "TCP connect failed (errno=%d %s)",
                     d->sock_errno,
                     (d->sock_errno != 0) ? strerror(d->sock_errno) : "");
        } else if (d->esp_tls_err == ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED ||
                   d->esp_tls_err == ESP_ERR_MBEDTLS_SSL_SETUP_FAILED) {
            snprintf(buf, len, "TLS handshake failed (mbedtls=0x%04x)",
                     (unsigned)(d->tls_stack_err & 0xffff));
        } else if (d->esp_tls_err == ESP_ERR_MBEDTLS_X509_CRT_PARSE_FAILED ||
                   d->esp_tls_err == ESP_ERR_MBEDTLS_PK_PARSE_KEY_FAILED ||
                   d->esp_tls_err == ESP_ERR_MBEDTLS_SSL_CONF_OWN_CERT_FAILED) {
            snprintf(buf, len, "device cert/key invalid");
        } else if (d->esp_tls_err != 0) {
            snprintf(buf, len, "TLS error esp=0x%04x tls=0x%04x",
                     (unsigned)(d->esp_tls_err & 0xffff),
                     (unsigned)(d->tls_stack_err & 0xffff));
        } else if (d->tls_stack_err != 0) {
            snprintf(buf, len, "TLS stack error (mbedtls=0x%04x)",
                     (unsigned)(d->tls_stack_err & 0xffff));
        } else if (d->sock_errno != 0) {
            snprintf(buf, len, "socket errno=%d (%s)", d->sock_errno,
                     strerror(d->sock_errno));
        } else {
            snprintf(buf, len, "transport error");
        }
    } else if (!d->sntp_synced) {
        snprintf(buf, len, "MQTT not started: SNTP not synced");
    } else if (!d->started) {
        snprintf(buf, len, "MQTT not started: init failed");
    } else if (d->wifi_status != WIFI_STATUS_CONNECTED) {
        snprintf(buf, len, "WiFi lost, reason=%d", d->wifi_reason);
    } else if (!d->connected) {
        snprintf(buf, len, "disconnected (peer closed/keepalive)");
    } else {
        snprintf(buf, len, "connected");
    }
    return buf;
}

int use_wifi_mqtt_diag_code(const mqtt_diag_t *d)
{
    if (d == NULL) {
        return 0;
    }
    if (d->valid) {
        if (d->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            return d->connect_rc;
        }
        if (d->esp_tls_err != 0) {
            return d->esp_tls_err;
        }
        if (d->tls_stack_err != 0) {
            return d->tls_stack_err;
        }
        if (d->cert_flags != 0) {
            return d->cert_flags;
        }
        return d->sock_errno;
    }
    return (d->wifi_status != WIFI_STATUS_CONNECTED) ? d->wifi_reason : 0;
}

bool use_wifi_mqtt_get_diag(mqtt_diag_t *out)
{
    wifi_ap_record_t ap;
    esp_netif_t *netif;
    esp_netif_ip_info_t ip_info;
    bool have_err;

    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->wifi_reason = -1;

    taskENTER_CRITICAL(&s_mqtt_diag_mux);
    have_err = s_mqtt_error_valid;
    if (have_err) {
        out->error_type = (int)s_last_mqtt_error.error_type;
        out->connect_rc = (int)s_last_mqtt_error.connect_return_code;
        out->esp_tls_err = (int)s_last_mqtt_error.esp_tls_last_esp_err;
        out->tls_stack_err = s_last_mqtt_error.esp_tls_stack_err;
        out->cert_flags = s_last_mqtt_error.esp_tls_cert_verify_flags;
        out->sock_errno = s_last_mqtt_error.esp_transport_sock_errno;
        out->err_uptime_s = (uint32_t)s_last_mqtt_error_uptime_s;
    }
    taskEXIT_CRITICAL(&s_mqtt_diag_mux);

    out->valid = have_err;
    out->sntp_synced = s_sntp_synced;
    out->started = (client != NULL);
    out->connected = (get_mqtt_status() != 0);
    out->wifi_status = get_wifi_status();
    out->retry = s_mqtt_retry_num;
    out->uptime_s = (uint32_t)(esp_timer_get_time() / 1000000ULL);
    out->wifi_reason = s_last_wifi_disconnect_reason;
    snprintf(out->ip, sizeof(out->ip), "0.0.0.0");

    netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif != NULL && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
        snprintf(out->ip, sizeof(out->ip), IPSTR, IP2STR(&ip_info.ip));
    }
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        out->rssi = (int8_t)ap.rssi;
    }
    return true;
}

/* 统一发布入口：失败时打印 topic 和原因，避免 publish 静默丢数据。
 * 参数与 esp_mqtt_client_publish() 保持一致（client 使用全局句柄）。 */
int mqtt_publish_checked(const char *topic, const char *data, int len, int qos, int retain)
{
    int msg_id = esp_mqtt_client_publish(client, topic, data, len, qos, retain);

#if MQTT_DEBUG_LOG
    if (msg_id < 0) {
        ESP_LOGE(TAG, "MQTT publish failed: topic=%s len=%d qos=%d msg_id=%d (%s)",
                 topic ? topic : "(null)", len, qos, msg_id,
                 (client == NULL) ? "client not initialized" : "enqueue/send failed");
    } else if (!get_mqtt_status()) {
        /* QoS0 在断线时仍会入队（msg_id 可能 >= 0），提示这条数据并未真正发出 */
        ESP_LOGW(TAG, "MQTT publish while disconnected: topic=%s len=%d qos=%d msg_id=%d",
                 topic ? topic : "(null)", len, qos, msg_id);
    }
#endif /* MQTT_DEBUG_LOG */
    return msg_id;
}


//mqtt操作函数
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    // printf("Event dispatched from event loop base=%s, event_id=%d \n", base, event_id);
    //  获取MQTT客户端结构体指针
    esp_mqtt_event_handle_t event = event_data;
    client = event->client;
    mmqtt_msg_t *msg = NULL;
    cJSON *firstItem;
    cJSON *secondItem;
    char temp[2048] = {0};
    uint8_t cmd_bin[64] = {0}; // 存放MQTT_key数据
    /* 事件回调在 mqtt_task 上下文执行：HWM 即 MQTT 任务历史最小剩余栈，
     * 用于验证 task_stack=12K 是运否够用（长期行若低于 ~2K 需回调）。 */
    UBaseType_t task_hwm = uxTaskGetStackHighWaterMark(NULL);
    // 通过事件ID来分别处理对应的事件
    switch (event->event_id)
    {
    // 建立连接成功
    case MQTT_EVENT_CONNECTED:
        printf("MQTT_client cnnnect ok. \n");
#if MQTT_DEBUG_LOG
        ESP_LOGI(TAG, "MQTT connected, retry=%d", s_mqtt_retry_num);
#endif
        log_heap_info("mqtt_connected");
        ESP_LOGI(TAG, "mqtt_task stack HWM=%u bytes free (task_stack=12K)",
                 (unsigned)task_hwm);
        s_mqtt_retry_num = 0;
        /* 已重连成功，清掉上一次失败快照，避免下次断连误报旧错误 */
        taskENTER_CRITICAL(&s_mqtt_diag_mux);
        s_mqtt_error_valid = false;
        s_mqtt_error_pending = false;
        memset(&s_last_mqtt_error, 0, sizeof(s_last_mqtt_error));
        taskEXIT_CRITICAL(&s_mqtt_diag_mux);
        if(get_one_key_config_wifi_status())
        {
            /* 新逻辑：先落盘再回 mqttOk —— App 收到 mqttOk 即表示四个字段已持久化。
             * 内部与 last_saved_* 比较，无变化不写 flash。 */
            config_save_provision();
           
            wifi_link_event_id = mqtt_ok;
            BaseType_t xStatus = xQueueSend(device_info->wifi.one_key_config.xQueue, &wifi_link_event_id, 0);
            if (xStatus != pdPASS)
            {
                APP_LOG_DEBUG("Could not send to the queue.\r\n");
            }
            set_one_key_config_wifi_status(0);  
        }
        set_mqtt_status(1);
        /* AWS topics: no product key any more, device id is the only namespace */
        sprintf(user_5s_data_publish_topic, "%s/user/5s/put", device_info->aliyun.device_id);
        sprintf(user_60s_data_publish_topic, "%s/user/60s/put", device_info->aliyun.device_id);
        sprintf(user_sa_data_publish_topic, "%s/user/sa/put", device_info->aliyun.device_id);
        sprintf(user_sleep_data_publish_topic, "%s/user/sleep/put", device_info->aliyun.device_id);

        sprintf(user_cli_data_subscribe_topic, "%s/user/cli/get", device_info->aliyun.device_id);
        sprintf(user_cli_data_publish_topic, "%s/user/cli/put", device_info->aliyun.device_id);

        sprintf(ota_upgrade_subscribe_topic,  "ota/device/upgrade/%s", device_info->aliyun.device_id);
        sprintf(ota_infor_publish_topic,  "ota/device/inform/%s", device_info->aliyun.device_id);
        sprintf(ota_progress_publish_topic, "ota/device/progress/%s", device_info->aliyun.device_id);

        sprintf(mc_cli_data_subscribe_topic, "%s/user/cli/get", device_info->aliyun.device_id);
        sprintf(mc_cli_data_publish_topic, "%s/user/mccli/put", device_info->aliyun.device_id);
        APP_LOG_DEBUG("%s\n", user_5s_data_publish_topic);
        APP_LOG_DEBUG("%s\n", user_60s_data_publish_topic);
        APP_LOG_DEBUG("%s\n", user_sa_data_publish_topic);
        APP_LOG_DEBUG("%s\n", user_sleep_data_publish_topic);
        APP_LOG_DEBUG("%s\n", ota_infor_publish_topic);
        APP_LOG_DEBUG("%s\n", mc_cli_data_subscribe_topic);
        APP_LOG_DEBUG("%s\n", mc_cli_data_publish_topic);
        APP_LOG_DEBUG("%s\n", user_cli_data_subscribe_topic);
        s_mqtt_sub_cli_msg_id = esp_mqtt_client_subscribe(client, user_cli_data_subscribe_topic, 0);
#if MQTT_DEBUG_LOG
        if (s_mqtt_sub_cli_msg_id < 0) {
            ESP_LOGE(TAG, "MQTT subscribe failed: topic=%s", user_cli_data_subscribe_topic);
        }
        int ota_sub_msg_id = esp_mqtt_client_subscribe(client, ota_upgrade_subscribe_topic, 0);
        if (ota_sub_msg_id < 0) {
            ESP_LOGE(TAG, "MQTT subscribe failed: topic=%s", ota_upgrade_subscribe_topic);
        }
#else
        (void)esp_mqtt_client_subscribe(client, ota_upgrade_subscribe_topic, 0);
#endif
        /* 每次 MQTT 连上都上报 OTA 版本，便于涂鸦云端匹配升级任务 */
        sprintf(temp,"{\"id\": \"1\",\"aws_iot\":\"%s\",\"params\": {\"version\": \"%s\",\"module\":\"default\"}}",
                device_info->aws_iot, device_info->ota.running_version);
        APP_LOG_DEBUG("%s\n",temp);
        mqtt_publish_checked(ota_infor_publish_topic, (char *)temp, strlen((char *)temp), 1, 0);
        /* 传感器模块单独 inform（云端需有 module=sensor） */
        sensor_ota_report_version_on_mqtt();
        if (device_info->ota.flag)
        {
            nvs_handle ota_handlel;
            ESP_ERROR_CHECK(nvs_open("config_cfg", NVS_READWRITE, &ota_handlel));
            ESP_ERROR_CHECK(nvs_set_u8(ota_handlel, "otaFlag", 0));
            ESP_ERROR_CHECK(nvs_commit(ota_handlel));
            nvs_close(ota_handlel);
        }
        /* MQTT 重连后补拉睡眠报告 */
        su3_report_sync_request();
        printf("MQTT_client1");
        break;
    // 客户端断开连接 10s自动尝试重连
    case MQTT_EVENT_DISCONNECTED:
        printf("MQTT_client have disconnected. s_mqtt_retry_num= %d\n",s_mqtt_retry_num);
        set_mqtt_status(0);
#if MQTT_DEBUG_LOG
        ESP_LOGW(TAG, "MQTT disconnected, retry=%d", s_mqtt_retry_num);
        if (s_mqtt_error_pending) {
            /* DISCONNECTED 事件本身没有原因字段，补打之前 ERROR 事件里的具体原因 */
            ESP_LOGW(TAG, "MQTT disconnected, last error:");
            mqtt_log_error_detail(&s_last_mqtt_error);
            /* 只清 pending 标记；快照保留到下次 CONNECTED，供 BLE(App) 查询 */
            taskENTER_CRITICAL(&s_mqtt_diag_mux);
            s_mqtt_error_pending = false;
            taskEXIT_CRITICAL(&s_mqtt_diag_mux);
        } else {
            ESP_LOGW(TAG, "MQTT disconnected without ERROR event (peer closed / keepalive / network)");
        }
        log_mqtt_net_context("mqtt_disconnected");
#endif /* MQTT_DEBUG_LOG */
        if(get_one_key_config_wifi_status())
        {
            wifi_link_event_id = mqtt_fail;
            BaseType_t xStatus = xQueueSend(device_info->wifi.one_key_config.xQueue, &wifi_link_event_id, 0);
            if (xStatus != pdPASS)
            {
                APP_LOG_DEBUG("Could not send to the queue.\r\n");
            }
            // set_one_key_config_wifi_status(0); // 不需要 1. MQTT 断开不能说明 WiFi 参数是有效的,设置为0代表不用保存wifi密码导致
        }
        s_mqtt_retry_num++;
        if (s_mqtt_retry_num > 60) {  // 每次断开 +1，超出120次重启（每10s触发一次，相当于10分钟）
            ESP_LOGE(TAG, "MQTT reconnect timeout, rebooting...");
            esp_restart();
        }
        //断开wifi，重新连接
        // if (get_wifi_status())
        // {
        //     ESP_ERROR_CHECK(esp_wifi_disconnect());
        // }
        // set_wifi_status(0);
        // ESP_ERROR_CHECK(esp_wifi_stop());
        // ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
        // s_retry_num = 0;
        // ESP_ERROR_CHECK(esp_wifi_start());
        printf("MQTT_client2");
        break;
    // 主题订阅成功
    case MQTT_EVENT_SUBSCRIBED:
        if (event->msg_id == s_mqtt_sub_cli_msg_id) {
            APP_LOG_DEBUG(TAG, "cli subscribe ok msg_id=%d", event->msg_id);
        }
        break;
    // 取消订阅
    case MQTT_EVENT_UNSUBSCRIBED:
        // printf("mqtt unsubscribe ok. msg_id = %d \n",event->msg_id);
        // printf("MQTT_client4");
        break;
    //  主题发布成功
    case MQTT_EVENT_PUBLISHED:
        // printf("mqtt published ok. msg_id = %d \n",event->msg_id);
        // printf("MQTT_client5");
        break;
    // 已收到订阅的主题消息
    case MQTT_EVENT_DATA:
    /*
{
"id":"KSSLBED03000001",
"ts":123456789,
"type":"sensorCli",
"cmd":"version"  //"report 29 2023-12-16 01:52:30 014"   "get param"
}
{
"id":"KSSLBED00000001",
"ts":123456789,
"type":"deviceCli",
"cmd":"currentReport"
}
    */
        printf("mqtt received topic: %.*s \n", event->topic_len, event->topic);
        /* DATA 路径含 temp[2048] 组包 + cJSON，是 mqtt_task 最深的栈路径 */
        ESP_LOGI(TAG, "mqtt_task stack HWM=%u bytes free on DATA", (unsigned)task_hwm);
        if (event->topic_len <= 0 || event->data_len <= 0) {
            break;
        }
        if ((size_t)event->topic_len >= sizeof(((mmqtt_msg_t *)0)->topic) ||
            (size_t)event->data_len >= sizeof(((mmqtt_msg_t *)0)->data)) {
            ESP_LOGW(TAG, "MQTT msg too large, topic_len=%d data_len=%d",
                     event->topic_len, event->data_len);
            break;
        }
        if (event->total_data_len > 0 && event->data_len != event->total_data_len) {
            ESP_LOGW(TAG, "MQTT fragmented msg ignored, total=%d chunk=%d",
                     event->total_data_len, event->data_len);
            break;
        }
        msg = (mmqtt_msg_t *)malloc(sizeof(mmqtt_msg_t));
        if (msg == NULL) {
            printf("Error: Memory allocation failed for mmqtt_msg_t!\n");
            break;
        }
        memset(msg, 0, sizeof(mmqtt_msg_t));
        memcpy(msg->topic, event->topic, (size_t)event->topic_len);
        memcpy(msg->data, event->data, (size_t)event->data_len);
        msg->topic[event->topic_len] = '\0';
        msg->data[event->data_len] = '\0';
        msg->topic_len = (uint32_t)event->topic_len;
        msg->data_len = (uint32_t)event->data_len;

        if (msg&&strstr(msg->topic, user_cli_data_subscribe_topic))
        {
            firstItem = cJSON_Parse((char *)msg->data);
            APP_LOG_DEBUG("%s\n", msg->data);
            if (firstItem)
            {
                cJSON *idItem = cJSON_GetObjectItem(firstItem, "id");
                cJSON *typeItem = cJSON_GetObjectItem(firstItem, "type");
                cJSON *cmdItem;
                const char *mqtt_id;

                if (idItem == NULL || idItem->valuestring == NULL ||
                    !su3_mqtt_id_belong(idItem->valuestring))
                {
                    APP_LOG_DEBUG("cli/get id reject: \"%s\" (device=%s)\n",
                           (idItem && idItem->valuestring) ? idItem->valuestring : "null",
                           device_info->id);
                    cJSON_Delete(firstItem);
                    firstItem = NULL;
                }
                if (firstItem)
                {
                mqtt_id = idItem->valuestring;

                if (typeItem && strstr(typeItem->valuestring, "sensorCli"))
                {
                    cmdItem = cJSON_GetObjectItem(firstItem, "cmd");
                    if (!su3_stack_ready())
                    {
                        sprintf(temp,
                                "{\"id\":\"%s\",\"ts\":%d,\"type\":\"sensorCli\",\"aws_iot\":\"%s\","
                                "\"cmd\":\"%s\",\"back\":\"su3 not ready\"}",
                                mqtt_id, device_info->utc.time_stamp, device_info->aws_iot,
                                (cmdItem && cmdItem->valuestring) ? cmdItem->valuestring : "");
                        mqtt_publish_checked(user_cli_data_publish_topic,
                                                (char *)temp, strlen((char *)temp), 0, 0);
                    }
                    else if (cmdItem && cmdItem->valuestring)
                    {
                        printf("sensorCli enqueue id=%s cmd=%s\n",
                               mqtt_id, cmdItem->valuestring);
                        if (strstr(cmdItem->valuestring, "report "))
                        {
                            sprintf(temp,
                                    "{\"id\":\"%s\",\"ts\":%d,\"type\":4,\"aws_iot\":\"%s\",\"report\":\"%s\",\"data\":\"%s\"}",
                                    mqtt_id, device_info->utc.time_stamp, device_info->aws_iot,
                                    &cmdItem->valuestring[7], &cmdItem->valuestring[7]);
                            printf("mqtt put %s\n%s\n", user_sleep_data_publish_topic, temp);
                            mqtt_publish_checked(user_sleep_data_publish_topic,
                                                    (char *)temp, strlen((char *)temp), 0, 0);
                        }
                        su3_mqtt_handle_sensor_cli(mqtt_id, cmdItem->valuestring);
                    }
                }
                else if (typeItem && strstr(typeItem->valuestring, "deviceCli"))
                {
                    cmdItem = cJSON_GetObjectItem(firstItem, "cmd");
                    ESP_LOGI(TAG, "deviceCli id=%s cmd=%s mqtt=%d",
                             mqtt_id,
                             (cmdItem && cmdItem->valuestring) ? cmdItem->valuestring : "null",
                             get_mqtt_status());
                    /* deviceCli 仅基座 00 */
                    if (!(mqtt_id[8] == '0'))
                    {
                        APP_LOG_DEBUG("deviceCli id must be base 00\n");
                        sprintf(temp,
                                "{\"id\":\"%s\",\"ts\":%d,\"type\":\"deviceCli\",\"aws_iot\":\"%s\","
                                "\"cmd\":\"%s\",\"back\":\"id must be base 00\"}",
                                device_info->id, device_info->utc.time_stamp, device_info->aws_iot,
                                (cmdItem && cmdItem->valuestring) ? cmdItem->valuestring : "");
                        APP_LOG_DEBUG("%s\n", temp);
                        mqtt_publish_checked(user_cli_data_publish_topic,
                                                (char *)temp, strlen((char *)temp), 0, 0);
                    }
                    else if(cmdItem && strstr(cmdItem->valuestring, "dataUpSwitch"))
                    {
                            device_info->data_up_switch = (cmdItem->valuestring[13] == '0')? 0:1;

                            nvs_handle nvs_config_handler;
                            ESP_ERROR_CHECK(nvs_open("config_cfg", NVS_READWRITE, &nvs_config_handler));
                            ESP_ERROR_CHECK(nvs_set_u8(nvs_config_handler, "dataUpSwitch", device_info->data_up_switch));
                            ESP_ERROR_CHECK(nvs_commit(nvs_config_handler));
                            nvs_close(nvs_config_handler);
                            sprintf(temp,
                                    "{\"id\":\"%s\",\"ts\":%d,\"type\":\"deviceCli\",\"aws_iot\":\"%s\","
                                    "\"cmd\":\"%s\",\"back\":\"ok\"}",
                                    device_info->id, device_info->utc.time_stamp, device_info->aws_iot,
                                    cmdItem->valuestring);
                            APP_LOG_DEBUG("%s\n",temp);
                            mqtt_publish_checked(user_cli_data_publish_topic, (char *)temp, strlen((char *)temp), 0, 0);
                    }
                    else if (cmdItem && strstr(cmdItem->valuestring, "currentReport"))
                    {
                            sprintf(temp,
                                    "{\"id\":\"%s\",\"ts\":%d,\"type\":\"deviceCli\",\"aws_iot\":\"%s\","
                                    "\"cmd\":\"%s\",\"back\":\"%s\"}",
                                    device_info->id, device_info->utc.time_stamp, device_info->aws_iot,
                                    cmdItem->valuestring, device_info->report);
                            APP_LOG_DEBUG("%s\n",temp);
                            mqtt_publish_checked(user_cli_data_publish_topic, (char *)temp, strlen((char *)temp), 0, 0);
                    }
                    else if (cmdItem && strstr(cmdItem->valuestring, "otaRollback"))
                    {
                            char rollback_back[64] = {0};
                            ota_rollback_result_t rb_result = {0};
                            int slot = OTA_ROLLBACK_SLOT_OTHER;
                            esp_err_t rerr;

                            if (strstr(cmdItem->valuestring, "otaRollback0")) {
                                slot = 0;
                            } else if (strstr(cmdItem->valuestring, "otaRollback1")) {
                                slot = 1;
                            }

                            rerr = ota_rollback_to_partition(slot, &rb_result,
                                    rollback_back, sizeof(rollback_back));
                            sprintf(temp,
                                    "{\"id\":\"%s\",\"ts\":%d,\"type\":\"deviceCli\",\"aws_iot\":\"%s\",\"cmd\":\"%s\","
                                    "\"running\":\"%s\",\"running_ver\":\"%s\","
                                    "\"target\":\"%s\",\"target_ver\":\"%s\","
                                    "\"back\":\"%s\"}",
                                    device_info->id,
                                    device_info->utc.time_stamp,
                                    device_info->aws_iot,
                                    cmdItem->valuestring,
                                    rb_result.running_part,
                                    rb_result.running_ver,
                                    rb_result.target_part,
                                    rb_result.target_ver,
                                    rollback_back);
                            APP_LOG_DEBUG("%s\n", temp);
                            mqtt_publish_checked(user_cli_data_publish_topic,
                                    (char *)temp, strlen((char *)temp), 0, 0);
                            if (rerr == ESP_OK) {
                                ota_rollback_restart();
                            }
                    }
                    else if (cmdItem && cmdItem->valuestring)
                    {
                            char su3_cli_back[16];

                            if (su3_device_cli_handle(cmdItem->valuestring,
                                                      su3_cli_back, sizeof(su3_cli_back))) {
                                sprintf(temp,
                                        "{\"id\":\"%s\",\"ts\":%d,\"type\":\"deviceCli\",\"aws_iot\":\"%s\","
                                        "\"cmd\":\"%s\",\"back\":\"%s\"}",
                                        device_info->id, device_info->utc.time_stamp, device_info->aws_iot,
                                        cmdItem->valuestring, su3_cli_back);
                            } else {
                                sprintf(temp,
                                        "{\"id\":\"%s\",\"ts\":%d,\"type\":\"deviceCli\",\"aws_iot\":\"%s\","
                                        "\"cmd\":\"%s\",\"back\":\"unknown cmd\"}",
                                        device_info->id, device_info->utc.time_stamp, device_info->aws_iot,
                                        cmdItem->valuestring);
                            }
                            APP_LOG_DEBUG("%s\n", temp);
                            mqtt_publish_checked(user_cli_data_publish_topic,
                                                    (char *)temp, strlen((char *)temp), 0, 0);
                    }
                } else if(typeItem && strstr(typeItem->valuestring, "mcCli"))
                    {
                        // printf("mqtt mqtt received to: mcCli\n");
                        if (!su3_stack_ready())
                        {
                            sprintf(temp,"{\"id\":\"%s\",\"ts\":%d,\"type\":\"mcCli\",\"aws_iot\":\"%s\",\"cmd\":\"\",\"back\":\"su3 not ready\"}", 
                                device_info->id,
                                device_info->utc.time_stamp,
                                device_info->aws_iot);
                            mqtt_publish_checked(user_cli_data_publish_topic, (char *)temp, strlen((char *)temp), 0, 0);
                        }else
                        {
                            secondItem = cJSON_GetObjectItem(firstItem, "cmd");
                            // printf("I mqtt mc cil:secondItem = %s\n",secondItem->valuestring);
                            if (secondItem) 
                            {
                                const char *cmd_str = secondItem->valuestring;  
                                int cmd_len = 0;
                                // 每2个字符转换为一个字节
                                while (*cmd_str && *(cmd_str + 1) && (cmd_len < 64)) {
                                    char byte_str[3] = { cmd_str[0], cmd_str[1], '\0' };
                                    cmd_bin[cmd_len++] = (uint8_t)strtol(byte_str, NULL, 16);
                                    cmd_str += 2;
                                }
                                // 将转换后的数据通过队列发送出去
                                if (cmd_len > 0 && cmd_bin[0] == 0xAA) 
                                {
                                    // for(int i=0;i<cmd_len;i++){printf("%02X ",cmd_bin[i]);}printf("\n\n");
                                    if (xQueueSend(device_info->mqtt_key->xQueue, cmd_bin, 0) != pdPASS) {
                                        APP_LOG_DEBUG("Queue send failed.\r\n");
                                    }
                                }else{
                                    printf("mqtt head error\n");
                                }
                            }
                        }
                    }
                cJSON_Delete(firstItem);
                }
            }
            else{
                APP_LOG_DEBUG("cJSON_Parse wrong\n");
            }   
        }
        else if (msg&&strstr(msg->topic, ota_upgrade_subscribe_topic))
        {
            mqtt_handle_ota_upgrade_payload((char *)msg->data);
        }
        free(msg);
        printf("MQTT_EVENT_DATA \n");
        break;
    // 客户端遇到错误
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT_EVENT_ERROR");
        if (event->error_handle != NULL) {
            taskENTER_CRITICAL(&s_mqtt_diag_mux);
            s_last_mqtt_error = *event->error_handle;
            s_mqtt_error_valid = true;
            s_mqtt_error_pending = true;
            s_last_mqtt_error_uptime_s = (int32_t)(esp_timer_get_time() / 1000000ULL);
            taskEXIT_CRITICAL(&s_mqtt_diag_mux);
        }
#if MQTT_DEBUG_LOG
        mqtt_log_error_detail(event->error_handle);
        log_mqtt_net_context("mqtt_error");
#endif /* MQTT_DEBUG_LOG */
        break;
    case MQTT_EVENT_BEFORE_CONNECT:
#if MQTT_DEBUG_LOG
    ESP_LOGI(TAG, "MQTT connecting to broker host=%s (retry=%d)",
             mqtt_connect_aws_url, s_mqtt_retry_num);
#endif
        break;
    default:
        APP_LOG_DEBUG("Other event id:%d \n", event->event_id);
        break;
    }
}

void aws_mqtt_server(void)
{
    const char *endpoint = device_info->aws_url;
    if (endpoint == NULL || endpoint[0] == '\0') {
        endpoint = MY_AWS_URL;
    }

    if (!aws_certs_load()) {
        ESP_LOGE(TAG, "AWS certs missing, MQTT client not created");
        return;
    }

    strncpy(mqtt_connect_aws_url, endpoint, sizeof(mqtt_connect_aws_url) - 1);
    mqtt_connect_aws_url[sizeof(mqtt_connect_aws_url) - 1] = '\0';

    /* aws_url 兼容三种格式：纯域名(补 mqtts://+8883) / host:port(补 mqtts://) /
     * 完整 mqtts://、mqtt:// URI（原样使用）。s_mqtt_uri 为 static，
     * 生命周期覆盖 MQTT 客户端存续期。 */
    int uri_len;
    if (strncmp(mqtt_connect_aws_url, "mqtts://", 8) == 0 ||
        strncmp(mqtt_connect_aws_url, "mqtt://", 7) == 0) {
        uri_len = snprintf(s_mqtt_uri, sizeof(s_mqtt_uri), "%s", mqtt_connect_aws_url);
    } else if (strchr(mqtt_connect_aws_url, ':') != NULL) {
        uri_len = snprintf(s_mqtt_uri, sizeof(s_mqtt_uri), "mqtts://%s", mqtt_connect_aws_url);
    } else {
        uri_len = snprintf(s_mqtt_uri, sizeof(s_mqtt_uri), "mqtts://%s:%d",
                           mqtt_connect_aws_url, AWS_MQTT_BROKER_PORT);
    }
    if (uri_len < 0 || (size_t)uri_len >= sizeof(s_mqtt_uri)) {
        ESP_LOGE(TAG, "mqtt uri too long");
        return;
    }
    ESP_LOGI(TAG, "mqtt broker host=%s", mqtt_connect_aws_url);
    ESP_LOGI(TAG, "mqtt clientid=%s (same as device id)", device_info->aliyun.device_id);
    ESP_LOGI(TAG, "mqtt uri=%s (AWS IoT mutual TLS)", s_mqtt_uri);

    esp_mqtt_client_config_t mqtt_cfg = {
        .uri = s_mqtt_uri,
        .client_id = device_info->aliyun.device_id,
        .cert_pem = s_aws_server_cert,
        .client_cert_pem = s_aws_device_cert,
        .client_key_pem = s_aws_device_key,
        // /* 单包睡眠数据压缩后可能超 1KB，保持 4096 */
        // .buffer_size = 4096,
        /* MQTT 任务 HWM 实测约 8.6KB：12KB 保证裕量并释放 8KB 内部 DRAM，
         * 确保配网 MQTT stop/start 堆抖动后 6KB 数据上报任务栈仍能创建 */
        .task_stack = 1024 * 12,
        /* 高于串口解析任务 su3_rx（prio=10） */
        .task_prio = 11,
        .message_retransmit_timeout = 25000,
        .keepalive = 300,
        .network_timeout_ms = 15000,
    };

    client = esp_mqtt_client_init(&mqtt_cfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return;
    }
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event_handler, client);
}

void use_wifi_mqtt_init_and_start_after_time_sync(void)
{
    /* x.509 校验依赖系统时间：SNTP 前发起 TLS 会因时间不在证书有效期而握手失败 */
    if (client != NULL) {
        esp_mqtt_client_stop(client);
        esp_mqtt_client_destroy(client);
        client = NULL;
    }
    /* 重建客户端：旧错误快照不再属于本次连接，清空避免 BLE 查询到过期原因 */
    taskENTER_CRITICAL(&s_mqtt_diag_mux);
    s_mqtt_error_valid = false;
    s_mqtt_error_pending = false;
    memset(&s_last_mqtt_error, 0, sizeof(s_last_mqtt_error));
    taskEXIT_CRITICAL(&s_mqtt_diag_mux);
    aws_mqtt_server();
    if (client == NULL) {
        ESP_LOGE(TAG, "MQTT client init failed");
        return;
    }
    esp_err_t err = esp_mqtt_client_start(client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_start: %s", esp_err_to_name(err));
    }
}

#if 0 // ===== 旧逻辑：仅更新 aws_url 时单独落盘并重建 MQTT。
// App 现固定四字段一起下发；aws_url 变化由 GOT_IP 中 mqtt_client_url_stale() 重建客户端，
// 落盘统一走 config_save_provision() =====
/**
 * 仅更新 aws_url：单独写 NVS(config_cfg/aws_url) 并重建 MQTT 客户端。
 * 不做任何 WiFi 断开/重启动作。
 */
void use_wifi_update_aws_url_only(void)
{
    nvs_handle nvs_config_handler;
    esp_err_t err;

    err = nvs_open("config_cfg", NVS_READWRITE, &nvs_config_handler);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "aws_url only: nvs_open fail %s", esp_err_to_name(err));
        return;
    }
    err = nvs_set_str(nvs_config_handler, "aws_url", device_info->aws_url);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "aws_url only: nvs_set_str fail %s", esp_err_to_name(err));
    } else {
        err = nvs_commit(nvs_config_handler);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "aws_url only: nvs_commit fail %s", esp_err_to_name(err));
        }
    }
    nvs_close(nvs_config_handler);

    /* 更新 last_saved 缓存：WiFi 事件回调据此避免重复写 flash */
    strncpy(last_saved_aws_url, device_info->aws_url, sizeof(last_saved_aws_url));
    last_saved_aws_url[sizeof(last_saved_aws_url) - 1] = '\0';
    ESP_LOGI(TAG, "aws_url updated to %s (saved)", device_info->aws_url);

    if (get_wifi_status() == WIFI_STATUS_CONNECTED) {
        /* WiFi 保持连接：销毁旧客户端，用新地址重建启动 */
        ESP_LOGI(TAG, "wifi connected, rebuild MQTT with new aws_url");
        use_wifi_mqtt_init_and_start_after_time_sync();
    } else {
        /* 未联网：不打断当前流程，等网络就绪后按新地址建连 */
        APP_LOG_DEBUG(TAG, "wifi not ready, new aws_url takes effect when network up");
    }
}
#endif

void initialize_wifi(void)
{

    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    memcpy(wifi_config.sta.ssid, (uint8_t *)device_info->wifi.one_key_config.ssid, 32);
    memcpy(wifi_config.sta.password, (uint8_t *)device_info->wifi.one_key_config.passwd, 64);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
#if defined(CONFIG_BT_ENABLED) && CONFIG_BT_ENABLED
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    APP_LOG_DEBUG(TAG, "wifi ps=WIFI_PS_MIN_MODEM（BT 已启用，不可用 PS_NONE）");
#else
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    APP_LOG_DEBUG(TAG, "wifi ps=WIFI_PS_NONE（未启用 BT）");
#endif
    ESP_LOGI(TAG, "wifi_init_sta finished.（获 IP 后 SNTP→MQTT，见 start_sntp_once/on_sntp_synced）");
}
