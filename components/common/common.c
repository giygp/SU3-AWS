/*
 * @Author: fzh
 * @Date: 2026-07-14 18:19:35
 * @LastEditors: fzh 
 * @LastEditTime: 2026-07-14 18:19:35
 */
#include "common.h"
#include "esp_spi_flash.h"
#include "nvs_flash.h"
#include <string.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "pb_decode.h"
#include "keesoncloud.pb.h"
#include "qs_protobuf.h"
#include "esp_rom_gpio.h"

static const char *TAG = "common";
static const char *FLASH_LOG_TAG = "flash";

device_info_t *device_info;
qs_pb_msg_sensor_5sec_info *user_5s_sensor_info;
qs_pb_msg_sensor_1min_info *user_60s_sensor_info;

#if SU3_USE_NEW_STACK
su3_sensor_side_t g_su3_sensor[SU3_SENSOR_SIDE_MAX];
#endif
char last_saved_ssid[32] = {0};
char last_saved_passwd[64] = {0};
/** 已写入 NVS 的 aws_url 缓存：WiFi 重连时仅当值变化才写 flash，避免磨损 */
char last_saved_aws_url[96] = {0};
/** 已写入 NVS 的 aws_iot 缓存（新配网逻辑：四键统一落盘，用于 changed 判断） */
char last_saved_aws_iot[16] = {0};
MFPData_t 		g_MFPData_t; 	// MFP数据结构体（间隔时间之类的）

#if 0 // ===== 旧逻辑：aws_iot 收到即单独写 NVS，已由下方 config_save_provision() 统一替代 =====
void save_aws_iot_to_nvs(void)
{
	nvs_handle h;
	esp_err_t err;

	if (device_info == NULL) {
		return;
	}
	err = nvs_open("config_cfg", NVS_READWRITE, &h);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "save aws_iot: nvs_open fail %s", esp_err_to_name(err));
		return;
	}
	err = nvs_set_str(h, "aws_iot", device_info->aws_iot);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "save aws_iot: nvs_set_str fail %s", esp_err_to_name(err));
	} else {
		err = nvs_commit(h);
		if (err != ESP_OK) {
			ESP_LOGE(TAG, "save aws_iot: nvs_commit fail %s", esp_err_to_name(err));
		} else {
			ESP_LOGI(FLASH_LOG_TAG, "aws_iot saved: %s", device_info->aws_iot);
		}
	}
	nvs_close(h);
}

#endif /* 旧 save_aws_iot_to_nvs */

/**
 * 配网字段统一落盘（新逻辑）：ssid / passwd / aws_url / aws_iot 四个键一次写入。
 * 仅在配网流程中 MQTT 连接成功时调用（use_wifi.c MQTT_EVENT_CONNECTED），
 * 保证 Flash 里永远是"最后一次完整可用"的配置；WiFi/MQTT 任一失败则不落盘，
 * 重启后自动回滚到上一次配置。与 last_saved_* 比较，无变化不写 flash。
 */
void config_save_provision(void)
{
    nvs_handle h;
    esp_err_t err;

    if (device_info == NULL) {
        return;
    }

    bool ssid_changed   = strcmp(last_saved_ssid,   device_info->wifi.one_key_config.ssid) != 0;
    bool passwd_changed = strcmp(last_saved_passwd, device_info->wifi.one_key_config.passwd) != 0;
    bool url_changed    = strcmp(last_saved_aws_url, device_info->aws_url) != 0;
    bool iot_changed    = strcmp(last_saved_aws_iot, device_info->aws_iot) != 0;
    if (!ssid_changed && !passwd_changed && !url_changed && !iot_changed) {
        ESP_LOGI(FLASH_LOG_TAG, "provision config unchanged, skip NVS write");
        return;
    }

    err = nvs_open("config_cfg", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "provision save: nvs_open fail %s", esp_err_to_name(err));
        return;
    }

    bool ok = true;
    err = nvs_set_str(h, "wifiSsid", device_info->wifi.one_key_config.ssid);
    if (err != ESP_OK) { ok = false; ESP_LOGE(TAG, "provision save: wifiSsid fail %s", esp_err_to_name(err)); }
    err = nvs_set_str(h, "wifiPasswd", device_info->wifi.one_key_config.passwd);
    if (err != ESP_OK) { ok = false; ESP_LOGE(TAG, "provision save: wifiPasswd fail %s", esp_err_to_name(err)); }
    err = nvs_set_str(h, "aws_url", device_info->aws_url);
    if (err != ESP_OK) { ok = false; ESP_LOGE(TAG, "provision save: aws_url fail %s", esp_err_to_name(err)); }
    err = nvs_set_str(h, "aws_iot", device_info->aws_iot);
    if (err != ESP_OK) { ok = false; ESP_LOGE(TAG, "provision save: aws_iot fail %s", esp_err_to_name(err)); }

    if (ok) {
        err = nvs_commit(h);
        if (err != ESP_OK) {
            ok = false;
            ESP_LOGE(TAG, "provision save: nvs_commit fail %s", esp_err_to_name(err));
        }
    }
    nvs_close(h);

    if (!ok) {
        return;
    }
    strncpy(last_saved_ssid,    device_info->wifi.one_key_config.ssid,   sizeof(last_saved_ssid) - 1U);
    strncpy(last_saved_passwd,  device_info->wifi.one_key_config.passwd, sizeof(last_saved_passwd) - 1U);
    strncpy(last_saved_aws_url, device_info->aws_url,                    sizeof(last_saved_aws_url) - 1U);
    strncpy(last_saved_aws_iot, device_info->aws_iot,                    sizeof(last_saved_aws_iot) - 1U);
    ESP_LOGI(FLASH_LOG_TAG, "provision saved to NVS: ssid=%s aws_url=%s aws_iot=%s",
             device_info->wifi.one_key_config.ssid, device_info->aws_url, device_info->aws_iot);
}

void print_nvs_usage()
{
    nvs_stats_t stats;
    esp_err_t err = nvs_get_stats(NULL, &stats); // NULL 表示默认分区 16KB/32byte = 512 总共512个键值对
    if (err == ESP_OK) {
        printf("NVS usage:\n");
        printf("  Used entries: %d\n", stats.used_entries);		// 已使用键值对
        printf("  Free entries: %d\n", stats.free_entries);
        printf("  Total entries: %d\n", stats.total_entries);
    } else {
        printf("Failed to get NVS stats: %s\n", esp_err_to_name(err));
    }
}

uint8_t get_wifi_status(void)
{
	return device_info->wifi.flag;
}

//0：wifi等待连接；1：wifi连接成功；2：wifi重连；3：wifi重连失败，超过重连次数；
void set_wifi_status(uint8_t value)
{
	device_info->wifi.flag = value;
}

uint8_t get_one_key_config_wifi_status(void)
{
	return device_info->wifi.one_key_config.flag;
}
//0：wifi连接参数未修改；1：wifi连接参数修改
void set_one_key_config_wifi_status(uint8_t value)
{
	device_info->wifi.one_key_config.flag = value;
}

uint8_t get_ble_status(void)
{
	return device_info->ble->flag;
}

void set_ble_status(uint8_t value)
{
	device_info->ble->flag = value;
}

uint8_t get_mqtt_status(void)
{
	return device_info->aliyun.flag;
}

void set_mqtt_status(uint8_t value)
{
	device_info->aliyun.flag = value;
}

/**
 * 打印堆内存概况：总堆 / 内部 RAM / PSRAM（用于 OTA 双 TLS 等排查）
 * @param where 场景标签，如 "mqtt_ok" / "ota_before" / "period"
 */
void log_heap_info(const char *where)
{
	size_t free_all = esp_get_free_heap_size();
	size_t min_all = esp_get_minimum_free_heap_size();
	size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
	size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
	size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
	size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
	size_t free_spiram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
	size_t largest_spiram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);

	APP_LOG_DEBUG(TAG,
		 "[mem] %s | heap free=%u min_ever=%u | "
		 "internal free=%u largest=%u | dma free=%u largest=%u | "
		 "spiram free=%u largest=%u",
		 (where != NULL && where[0] != '\0') ? where : "?",
		 (unsigned)free_all, (unsigned)min_all,
		 (unsigned)free_int, (unsigned)largest_int,
		 (unsigned)free_dma, (unsigned)largest_dma,
		 (unsigned)free_spiram, (unsigned)largest_spiram);
}

static void read_aliyun_config(void)
{
	esp_partition_t *partition;

	/* AWS layout: device id (20 bytes) starts at offset 0 of the "storage"
	 * partition. The legacy Tuya layout was 20(PK)+20(name)+50(secret). */
	char dev_id[21] = {0};

	partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "storage");

	if(partition != NULL)
	{
		esp_err_t err = esp_partition_read(partition, 0, dev_id, sizeof(dev_id) - 1);
		if (err == ESP_OK && dev_id[0] != '\0' && dev_id[0] != 0xFF)
		{
			memcpy(device_info->id, dev_id, strlen(dev_id));
			memcpy(device_info->aliyun.device_id, dev_id, strlen(dev_id));
			printf("Device Id(storage @0): %s\n", dev_id);
			APP_LOG_DEBUG("s11\n");
		}
		else
		{
			/* partition exists but not burned yet -> use build-in default */
			memcpy(device_info->id, DEVEICE_ID, strlen(DEVEICE_ID));
			memcpy(device_info->aliyun.device_id, DEVEICE_ID, strlen(DEVEICE_ID));
			printf("storage empty, use default Device Id\n");
			APP_LOG_DEBUG("s22\n");
		}
	}else
	{
		//设备id设置
		memcpy(device_info->id, DEVEICE_ID, strlen(DEVEICE_ID));
		memcpy(device_info->aliyun.device_id, DEVEICE_ID, strlen(DEVEICE_ID));	
		APP_LOG_DEBUG("s22\n");	
	}
	printf("device id: %s \n", device_info->aliyun.device_id);
}

//设置默认参数
void param_config_init(void)
{
	//参数初始化
	device_info = (device_info_t *)malloc(sizeof(device_info_t));
	memset(device_info, 0, sizeof(device_info_t));

	device_info->ble = (ble_link_info_t *)malloc(sizeof(ble_link_info_t));
	memset(device_info->ble, 0, sizeof(ble_link_info_t));
	device_info->ble->xQueue = xQueueCreate(4, 512);   //缩减10 512
	if (device_info->ble->xQueue == NULL)
		ESP_LOGW(TAG,"ble.xQueue create error!");

	device_info->mqtt_key = (mqtt_key_info_t *)malloc(sizeof(mqtt_key_info_t));
	memset(device_info->mqtt_key, 0, sizeof(mqtt_key_info_t));
	device_info->mqtt_key->xQueue = xQueueCreate(10, 64);   //缩减10 512
	if (device_info->mqtt_key->xQueue == NULL)
		ESP_LOGW(TAG,"mqtt_key.xQueue create error!");


	device_info->aliyun.xQueue = xQueueCreate(10, sizeof(mmqtt_msg_t));
	if (device_info->aliyun.xQueue == NULL)
		ESP_LOGW(TAG,"aliyun.xQueue create error!");

	device_info->wifi.one_key_config.xQueue = xQueueCreate(10, 10);
	if (device_info->wifi.one_key_config.xQueue == NULL)
		ESP_LOGW(TAG,"one_key_config.xQueue create error!");

	// 打鼾干预初始化为
	device_info->snore = (snore_intervention_t *) malloc(sizeof(snore_intervention_t));
	memset(device_info->snore, 0, sizeof(snore_intervention_t));		
	device_info->snore->snore_parameters.up_hold_time_s = UP_HOLD_TIME_S;
	device_info->snore->snore_parameters.threshold_5s = THRESHOLD_5S;
	device_info->snore->snore_parameters.threshold = THRESHOLD;
	device_info->snore->snore_parameters.pwm = SNORING_PWM;
	device_info->snore->snore_parameters.tmr = SNORING_TMR;
	device_info->snore->snore_state.block_size = 24;
	//固件版本设置
	memcpy(device_info->ota.running_version, INIT_VERSION, strlen(INIT_VERSION));

#if ALIYUN_BURN
	read_aliyun_config();
#else
	//设备id设置
	memcpy(device_info->id, DEVEICE_ID, strlen(DEVEICE_ID));
	
	//aliyun 参数配置
	memcpy(device_info->aliyun.product_key, PRODUCT_KEY, strlen(PRODUCT_KEY));
	memcpy(device_info->aliyun.device_secret, DEVEICE_SECRET, strlen(DEVEICE_SECRET));
	memcpy(device_info->aliyun.device_id, DEVEICE_ID, strlen(DEVEICE_ID));
#endif

	//数据上传开关设置
	device_info->data_up_switch = DATA_UP;
	device_info->ota.flag = OTA_ON_OFF;


	//默认wifi设置
	memcpy(device_info->wifi.one_key_config.ssid, MY_WIFI_SSID, strlen(MY_WIFI_SSID));
	memcpy(device_info->wifi.one_key_config.passwd, MY_WIFI_PASSWD, strlen(MY_WIFI_PASSWD));
	// AWS IoT endpoint default; config_store_to_flash() overrides from NVS when present
	strncpy(device_info->aws_url, MY_AWS_URL, sizeof(device_info->aws_url) - 1U);
	/* aws_iot 业务标志默认空串，flash 有值时由 config_store_to_flash() 覆盖 */
	device_info->aws_iot[0] = '\0';

	//5s数据
	user_5s_sensor_info = (qs_pb_msg_sensor_5sec_info *)malloc(sizeof(qs_pb_msg_sensor_5sec_info));
    memset(user_5s_sensor_info, 0, sizeof(qs_pb_msg_sensor_5sec_info));

	//60s数据
	user_60s_sensor_info = (qs_pb_msg_sensor_1min_info *)malloc(sizeof(qs_pb_msg_sensor_1min_info));
    memset(user_60s_sensor_info, 0, sizeof(qs_pb_msg_sensor_1min_info));

#if SU3_USE_NEW_STACK
	memset(g_su3_sensor, 0, sizeof(g_su3_sensor));
#endif
}

void config_store_to_flash(void)
{
	char out_value[300] = {0};
	size_t len;
	
	/*=======================================配置出厂设备信息============================*/
	nvs_handle nvs_config_handler;
	
	ESP_ERROR_CHECK(nvs_open("config_cfg", NVS_READWRITE, &nvs_config_handler));
	//nvs_erase_all(nvs_config_handler);
	
	nvs_get_str(nvs_config_handler, "configFlag", out_value, &len);
	
	// nvs_get_str(nvs_config_handler, "id", out_value, &len);
	// printf("id = %s \n",out_value);
	// if(strstr(out_value, DEVEICE_ID))
	if(strstr(out_value, "config_1bc"))    //esp32 flash中已经存在相应参数，读取参数
	{
		ESP_LOGI(FLASH_LOG_TAG, "read nvs config now... \n");
		len = sizeof(out_value);
		ESP_ERROR_CHECK(nvs_get_str(nvs_config_handler, "wifiSsid", out_value, &len));
		memcpy(device_info->wifi.one_key_config.ssid, out_value, len);
		len = sizeof(out_value);
		ESP_ERROR_CHECK(nvs_get_str(nvs_config_handler, "wifiPasswd", out_value, &len));
		memcpy(device_info->wifi.one_key_config.passwd, out_value, len);

		len = sizeof(out_value);
		memset(out_value, 0, sizeof(out_value));
		esp_err_t addr_err = nvs_get_str(nvs_config_handler, "aws_url", out_value, &len);
		if (addr_err == ESP_OK && out_value[0] != '\0') {
			memset(device_info->aws_url, 0, sizeof(device_info->aws_url));
			strncpy(device_info->aws_url, out_value, sizeof(device_info->aws_url) - 1U);
		} else {
			/* first boot after upgrade: persist the default AWS endpoint */
			ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "aws_url", device_info->aws_url));
		}
		ESP_LOGI(FLASH_LOG_TAG, "aws_url= %s", device_info->aws_url);

		/* aws_iot：flash 无值则置空字符串 */
		len = sizeof(out_value);
		memset(out_value, 0, sizeof(out_value));
		esp_err_t iot_err = nvs_get_str(nvs_config_handler, "aws_iot", out_value, &len);
		if (iot_err == ESP_OK && out_value[0] != '\0') {
			memset(device_info->aws_iot, 0, sizeof(device_info->aws_iot));
			strncpy(device_info->aws_iot, out_value, sizeof(device_info->aws_iot) - 1U);
		} else {
			device_info->aws_iot[0] = '\0';
		}
		ESP_LOGI(FLASH_LOG_TAG, "aws_iot= %s",
		         device_info->aws_iot[0] ? device_info->aws_iot : "(empty)");

		size_t snore_param_size = sizeof(snore_parameters_t);
        esp_err_t err = nvs_get_blob(nvs_config_handler, "snore_param",  &device_info->snore->snore_parameters, &snore_param_size);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "no snore_param in flash, using default values");
        }
        else
        {
            ESP_LOGI(FLASH_LOG_TAG, "snore param loaded from flash");
        }
		// memcpy(device_info->wifi.one_key_config.ssid, "kakakaka", 9);
		// memcpy(device_info->wifi.one_key_config.passwd, "77885522", 9);

		// 读取成功后同步到last_saved变量
		strncpy(last_saved_ssid, device_info->wifi.one_key_config.ssid, sizeof(last_saved_ssid));
		strncpy(last_saved_passwd, device_info->wifi.one_key_config.passwd, sizeof(last_saved_passwd));
		strncpy(last_saved_aws_url, device_info->aws_url, sizeof(last_saved_aws_url));
		strncpy(last_saved_aws_iot, device_info->aws_iot, sizeof(last_saved_aws_iot));
        APP_LOG_DEBUG("In common last_saved_ssid = %s\r\n",last_saved_ssid);
		ESP_LOGI(FLASH_LOG_TAG, "ssid= %s, passwd = %s", device_info->wifi.one_key_config.ssid, device_info->wifi.one_key_config.passwd); 
//阿里云三元素每次从.bin文件读取，不再从flash读取
// #if ALIYUN_BURN		
// 		len = sizeof(out_value);
// 		ESP_ERROR_CHECK(nvs_get_str(nvs_config_handler, "id", out_value, &len));
// 		memcpy(device_info->id, out_value, len);
// 		memcpy(device_info->aliyun.device_id, device_info->id, strlen(device_info->id));

// 		len = sizeof(out_value);
// 		ESP_ERROR_CHECK(nvs_get_str(nvs_config_handler, "iotKey", out_value, &len));
// 		memcpy(device_info->aliyun.product_key, out_value, len);
// 		len = sizeof(out_value);
// 		ESP_ERROR_CHECK(nvs_get_str(nvs_config_handler, "iotSecret", out_value, &len));
// 		memcpy(device_info->aliyun.device_secret, out_value, len);
// #endif

		ESP_ERROR_CHECK(nvs_get_u8(nvs_config_handler, "dataUpSwitch", &device_info->data_up_switch));

		len = sizeof(out_value);
		ESP_ERROR_CHECK(nvs_get_u8(nvs_config_handler, "otaFlag", &device_info->ota.flag));
		ESP_ERROR_CHECK(nvs_get_str(nvs_config_handler, "version", out_value, &len));
		/* 新产品线版本前缀 SL_ESP_；NVS 若仍是 BC_ESP_* 则覆盖为 INIT_VERSION */
		if (strncmp(out_value, "SL_ESP_", 7) == 0) {
			memset(device_info->ota.running_version, 0, sizeof(device_info->ota.running_version));
			memcpy(device_info->ota.running_version, out_value,
			       len < sizeof(device_info->ota.running_version) ? len : sizeof(device_info->ota.running_version) - 1U);
		} else {
			ESP_LOGW(TAG, "nvs version \"%s\" 非 SL_ESP_，改用 INIT_VERSION=%s",
			         out_value, INIT_VERSION);
			memset(device_info->ota.running_version, 0, sizeof(device_info->ota.running_version));
			strncpy(device_info->ota.running_version, INIT_VERSION,
			        sizeof(device_info->ota.running_version) - 1U);
			ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "version", device_info->ota.running_version));
			ESP_ERROR_CHECK(nvs_commit(nvs_config_handler));
		}
		len = sizeof(out_value);

		/* 左右报告头从 NVS 读出并打印；补传/回写在后续业务。device_info->report 镜像左路 */
		len = sizeof(out_value);
		memset(out_value, 0, sizeof(out_value));
		err = nvs_get_str(nvs_config_handler, "report_L", out_value, &len);
		if (err == ESP_OK && out_value[0] != '\0') {
			memcpy(device_info->report, out_value,
			       len < sizeof(device_info->report) ? len : sizeof(device_info->report) - 1);
		} else {
			memcpy(device_info->report, "NONE", 5);
		}
		ESP_LOGI(FLASH_LOG_TAG, "report_L= %s", device_info->report);

		len = sizeof(out_value);
		memset(out_value, 0, sizeof(out_value));
		err = nvs_get_str(nvs_config_handler, "report_R", out_value, &len);
		ESP_LOGI(FLASH_LOG_TAG, "report_R= %s",
		         (err == ESP_OK && out_value[0] != '\0') ? out_value : "NONE");

		len = sizeof(out_value);
		memset(out_value, 0, sizeof(out_value));
		memset(device_info->sensor_ver, 0, sizeof(device_info->sensor_ver));
		err = nvs_get_str(nvs_config_handler, "sensor_ver", out_value, &len);
		if (err == ESP_OK && out_value[0] != '\0') {
			strncpy(device_info->sensor_ver, out_value, sizeof(device_info->sensor_ver) - 1U);
		}
		ESP_LOGI(FLASH_LOG_TAG, "sensor_ver= %s",
		         device_info->sensor_ver[0] ? device_info->sensor_ver : "(empty)");

		printf("snore: up_hold_time_s = %d, threshold_5s = %d, threshold = %d, pwm = %d, tmr = %d\n",
																									device_info->snore->snore_parameters.up_hold_time_s,
																									device_info->snore->snore_parameters.threshold_5s,
																									device_info->snore->snore_parameters.threshold,
																									device_info->snore->snore_parameters.pwm,
																									device_info->snore->snore_parameters.tmr);

		ESP_LOGI(FLASH_LOG_TAG, "read nvs config ok... \n");
	}
	else
	{
		ESP_LOGI(FLASH_LOG_TAG, "nvs config init now... \n");    //esp32 flash中不存在相应参数，将默认参数存入
		ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "wifiSsid", device_info->wifi.one_key_config.ssid));
		ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "wifiPasswd", device_info->wifi.one_key_config.passwd));
		ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "aws_url", device_info->aws_url));
		/* aws_iot 随默认值一起写入（首次初始化为空串） */
		ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "aws_iot", device_info->aws_iot));


		ESP_LOGI(FLASH_LOG_TAG, "write default snore param to flash...");
        ESP_ERROR_CHECK(nvs_set_blob(nvs_config_handler, "snore_param",  &device_info->snore->snore_parameters, sizeof(snore_parameters_t)));
		printf("snore: up_hold_time_s = %d, threshold_5s = %d, threshold = %d, pwm = %d, tmr = %d\n",
																									device_info->snore->snore_parameters.up_hold_time_s,
																									device_info->snore->snore_parameters.threshold_5s,
																									device_info->snore->snore_parameters.threshold,
																									device_info->snore->snore_parameters.pwm,
																									device_info->snore->snore_parameters.tmr);
//阿里云三元素不再转存到flash
		// ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "id", device_info->id));
		// ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "iotKey", device_info->aliyun.product_key));
		// ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "iotSecret", device_info->aliyun.device_secret));

		ESP_ERROR_CHECK(nvs_set_u8(nvs_config_handler, "dataUpSwitch", device_info->data_up_switch));

		ESP_ERROR_CHECK(nvs_set_u8(nvs_config_handler, "otaFlag", device_info->ota.flag));
    	ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "version", device_info->ota.running_version));

		ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "report_L", "NONE"));
		ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "report_R", "NONE"));
		memcpy(device_info->report, "NONE", 5);
		ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "sensor_ver", ""));
		memset(device_info->sensor_ver, 0, sizeof(device_info->sensor_ver));
		ESP_ERROR_CHECK(nvs_set_str(nvs_config_handler, "configFlag", "config_1bc"));
		printf("nvs config update ok. \n");
	}
	ESP_ERROR_CHECK(nvs_commit(nvs_config_handler));
	print_nvs_usage();
	nvs_close(nvs_config_handler);

	strncpy(last_saved_ssid, device_info->wifi.one_key_config.ssid, sizeof(last_saved_ssid));
	strncpy(last_saved_passwd, device_info->wifi.one_key_config.passwd, sizeof(last_saved_passwd));
	strncpy(last_saved_aws_url, device_info->aws_url, sizeof(last_saved_aws_url));
	strncpy(last_saved_aws_iot, device_info->aws_iot, sizeof(last_saved_aws_iot));
	ESP_LOGI(FLASH_LOG_TAG, "ssid= %s, passwd = %s", device_info->wifi.one_key_config.ssid, device_info->wifi.one_key_config.passwd);
	ESP_LOGI(FLASH_LOG_TAG, "otaFlag= %d, version = %s", device_info->ota.flag, device_info->ota.running_version);
}

static void led_init(void)
{
	esp_rom_gpio_pad_select_gpio(LED_BLUE);    
	gpio_set_direction(LED_BLUE, GPIO_MODE_OUTPUT);
	gpio_set_level(LED_BLUE, 1);

	esp_rom_gpio_pad_select_gpio(LED_GREEN);    
	gpio_set_direction(LED_GREEN, GPIO_MODE_OUTPUT);
	gpio_set_level(LED_GREEN, 1);

	esp_rom_gpio_pad_select_gpio(LED_RED);    
	gpio_set_direction(LED_RED, GPIO_MODE_OUTPUT);
	gpio_set_level(LED_RED, 0);
}

/**
 * SU3 供电：先关后开，强制传感器冷启动。
 * 板端 OTA/软重启时若只拉高 EN、不断电，传感器常不重发 hello、无 1s/60s，
 * CLI(set mode4/rtc) 全超时 → setup 卡死；用户又不会整床重新上电。
 */
static void su3_pwr_en_init(void)
{
	gpio_config_t io = {
		.pin_bit_mask = (1ULL << SU3_PWR_EN_GPIO),
		/* INPUT_OUTPUT：输出供电使能的同时允许 gpio_get_level 读 pad。
		 * 纯 OUTPUT 时 ESP32 关闭输入通路，gpio_get_level 恒为 0，
		 * 导致 su3GpioQuery 在实际已拉高时仍回报 low。 */
		.mode = GPIO_MODE_INPUT_OUTPUT,
		.pull_up_en = GPIO_PULLUP_DISABLE,
		.pull_down_en = GPIO_PULLDOWN_DISABLE,
		.intr_type = GPIO_INTR_DISABLE,
	};
	gpio_config(&io);
	/* 先断电再上电，保证 ESP 重启（含 OTA）时 SU3 跟着重启 */
	su3_pwr_cycle();
	/* 错峰：等传感器上电电流回落后再启 BLE/WiFi，减轻 brownout（过短易整机重启） */
	vTaskDelay(pdMS_TO_TICKS(10000));
	APP_LOG_DEBUG(TAG, "SU3 power settle 10000ms done");
}

void su3_pwr_off(void)
{
	gpio_set_level(SU3_PWR_EN_GPIO, 0);
	APP_LOG_DEBUG(TAG, "SU3 power GPIO%d = 0 (off)", SU3_PWR_EN_GPIO);
}

void su3_pwr_on(void)
{
	gpio_set_level(SU3_PWR_EN_GPIO, 1);
	APP_LOG_DEBUG(TAG, "SU3 power GPIO%d = 1 (on)", SU3_PWR_EN_GPIO);
}

void su3_pwr_gpio_query(char *out, size_t out_len)
{
	int lv;

	if (out == NULL || out_len == 0) {
		return;
	}
	lv = gpio_get_level(SU3_PWR_EN_GPIO);
	snprintf(out, out_len, "%s", lv ? "high" : "low");
	APP_LOG_DEBUG(TAG, "SU3 power GPIO%d query = %d (%s)", SU3_PWR_EN_GPIO, lv,
	         lv ? "high" : "low");
}

void su3_pwr_cycle(void)
{
	su3_pwr_off();
	vTaskDelay(pdMS_TO_TICKS(SU3_PWR_CYCLE_OFF_MS));
	su3_pwr_on();
}

void device_init(void)
{
	param_config_init();
	config_store_to_flash();
	led_init();
	su3_pwr_en_init();  // 上电默认打开 SU3 传感器供电（GPIO12 高电平）
	print_nvs_usage();
	//set_one_key_config_wifi_status(1);
}
