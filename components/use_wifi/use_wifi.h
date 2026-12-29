/*
 * @Author: zhong chenjian zhongcj@softide.cn
 * @Date: 2021-10-07 23:03:40
 * @LastEditors: zhong chenjian zhongcj@softide.cn
 * @LastEditTime: 2022-06-27 14:01:55
 * @FilePath: /smart-air-bed-board-program/components/use_wifi/use_wifi.h
 * @Description: 这是默认设置,请设置`customMade`, 打开koroFileHeader查看配置 进行设置: https://github.com/OBKoro1/koro1FileHeader/wiki/%E9%85%8D%E7%BD%AE
 */
#ifndef USE_WIFI_H_
#define USE_WIFI_H_
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_wifi.h"

int s_retry_num;
wifi_config_t wifi_config;

/**
 * MQTT 失败诊断快照：把 MQTT_EVENT_ERROR / DISCONNECTED 里的原因（DNS、TCP、
 * TLS、证书、broker 拒绝码、errno）保存下来，供 BLE(App) 查询和现场排查。
 */
typedef struct {
    bool     valid;          /*!< 记录到过 MQTT_EVENT_ERROR（错误快照有效） */
    bool     sntp_synced;    /*!< SNTP 是否已同步（未同步时 MQTT 不会启动） */
    bool     started;        /*!< MQTT 客户端是否已创建并启动 */
    bool     connected;      /*!< 当前 MQTT 是否已连接 */
    uint8_t  wifi_status;    /*!< WIFI_STATUS_xxx */
    int16_t  wifi_reason;    /*!< 最近一次 WiFi 断开原因码，未知为 -1 */
    int8_t   rssi;           /*!< 当前 WiFi RSSI(dBm)，未知为 0 */
    char     ip[16];         /*!< 当前 STA IP，无有效 IP 时为 "0.0.0.0" */
    int      retry;          /*!< MQTT 重连次数 */
    uint32_t uptime_s;       /*!< 设备运行秒数 */
    int      error_type;     /*!< esp_mqtt_error_type_t: 0=NONE 1=TCP_TRANSPORT 2=CONNECTION_REFUSED */
    int      connect_rc;     /*!< broker CONNACK 返回码（仅 CONNECTION_REFUSED 有效） */
    int      esp_tls_err;    /*!< esp-tls 错误码（esp_err_t） */
    int      tls_stack_err;  /*!< mbedTLS 错误码 */
    int      cert_flags;     /*!< 证书校验 flags（MBEDTLS_X509_BADCERT_*） */
    int      sock_errno;     /*!< 底层 socket errno */
    uint32_t err_uptime_s;   /*!< 最近一次错误发生时的运行秒数 */
} mqtt_diag_t;

/** 获取 MQTT 诊断快照（线程安全复制）。out 为 NULL 时返回 false。 */
bool use_wifi_mqtt_get_diag(mqtt_diag_t *out);

/** 诊断分类短标签：DNS/TCP/TIMEOUT/TLS/CERT/AUTH/REFUSED/WIFI/SNTP/MQTT/UNKNOWN。 */
const char *use_wifi_mqtt_diag_type(const mqtt_diag_t *d);

/** 生成适合 BLE 上报的简短错误描述（ASCII，不含引号），buf 建议 >= 96 字节。 */
const char *use_wifi_mqtt_diag_brief(const mqtt_diag_t *d, char *buf, size_t len);

/** 主要错误码：REFUSED 返回 rc，TLS 返回 esp_tls/tls 错误码，否则返回 errno/wifi reason。 */
int use_wifi_mqtt_diag_code(const mqtt_diag_t *d);

void initialize_wifi(void);

/**
 * SNTP 时间同步成功后调用：用正确的 UTC 毫秒时间重新计算涂鸦 MQTT 签名并创建/启动客户端。
 * 若在 WiFi 初始化阶段签名，gettimeofday 未校正会导致 timestamp 错误、云端主动断连。
 */
void use_wifi_mqtt_init_and_start_after_time_sync(void);

// /**
//  * 仅更新 aws_url（NVS 单独保存 + 联网时用新地址重建 MQTT），不断开 WiFi。
//  * 调用前需已把新地址写入 device_info->aws_url。
//  * 旧逻辑：已由 config_save_provision() + GOT_IP 的 mqtt_client_url_stale() 替代。
//  */
// void use_wifi_update_aws_url_only(void);

/**
 * 统一 MQTT 发布入口：参数与 esp_mqtt_client_publish() 一致（使用全局 client），
 * 失败时打印 topic 及可读原因（未连接 / 入队失败 / 发送失败）。
 */
int mqtt_publish_checked(const char *topic, const char *data, int len, int qos, int retain);

#endif 
