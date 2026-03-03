#include <stdio.h>
#include <string.h>

#include "driver/i2c_master.h"

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "nvs_flash.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#include "mqtt_client.h"

#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"

#include "settings.h"

static const char *TAG = "whisker";

static i2c_master_bus_handle_t i2c_bus = NULL;
static i2c_master_dev_handle_t sensor = NULL;
static esp_mqtt_client_handle_t mqtt = NULL;
static lv_disp_t* display = NULL;

static char MAC_ID[16];
static bool wifi_connected = false;
static bool ip_acquired = false;

static char TOPIC[32];
static bool mqtt_connected = false;

static uint8_t raw_data[6] = {0, 0, 0, 0, 0, 0};
static const uint8_t reset_cmd[2] = {0x30, 0xA2};
static const uint8_t measure_cmd[2] = {0x2B, 0x32};
static const uint8_t fetch_cmd[2] = {0xE0, 0x00};

static float temperature = 0.0;
static lv_obj_t *temperature_label = NULL;
static float humidity = 0.0;
static lv_obj_t *humidity_label = NULL;

static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_connected = false;
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        wifi_connected = true;
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        ip_acquired = true;
    } else {
        ESP_LOGI(TAG, "Other EVENT %s:%d", event_base, event_id);
    }
}

static void do_wifi(void){
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    // Initialize default station as network interface instance (esp-netif)
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    assert(sta_netif);

    // Initialize and start WiFi
    wifi_config_t wifi_config = {
        .sta = {
            .ssid = DEFAULT_SSID,
            .password = DEFAULT_PWD,
            .scan_method = WIFI_FAST_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
            .threshold.rssi = 0,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .threshold.rssi_5g_adjustment = 0,
            .failure_retry_cnt = 10,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    sprintf(MAC_ID, "W%02X%02X%02X", mac[3], mac[4], mac[5]);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    ESP_LOGD(TAG, "Event dispatched from event loop base=%s, event_id=%" PRIi32, base, event_id);
    esp_mqtt_event_handle_t event = event_data;
    ESP_LOGD(TAG, "free heap size is %" PRIu32 ", minimum %" PRIu32, esp_get_free_heap_size(),
             esp_get_minimum_free_heap_size());

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
        mqtt_connected = true;
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (mqtt_connected) {
            ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
            esp_mqtt_client_reconnect(mqtt);
            mqtt_connected = false;
        }
        break;
    case MQTT_EVENT_PUBLISHED:
        ESP_LOGI(TAG, "MQTT_EVENT_PUBLISHED");
        break;
    case MQTT_EVENT_BEFORE_CONNECT:
        ESP_LOGI(TAG, "MQTT_EVENT_BEFORE_CONNECT");
        break;
    case MQTT_EVENT_ERROR:
        // todo: do something about errors!
        ESP_LOGI(TAG, "MQTT_EVENT_ERROR");
        break;
    default:
        ESP_LOGI(TAG, "Other event id:%d", event->event_id);
        break;
    }
}

static void do_mqtt(void){
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = LOCAL_MQTT_SERVER,
        .credentials.username = MQTT_USER,
        .credentials.authentication.password = MQTT_PASS,
    };
    mqtt = esp_mqtt_client_init(&cfg);
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt));
    // Build  topic string
    sprintf(TOPIC, "whisker/%s", MAC_ID);
}

lv_disp_t* setup_lvgl_display(i2c_master_bus_handle_t i2c_bus){
    ESP_LOGI(TAG, "Install panel IO");
    
    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_i2c_config_t io_config = {
        .dev_addr = I2C_PANEL_ADDR,
        .scl_speed_hz = I2C_CLOCK_HZ,
        .control_phase_bytes = 1,               // According to SSD1306 datasheet
        .lcd_cmd_bits = LCD_CMD_BITS,   // According to SSD1306 datasheet
        .lcd_param_bits = LCD_PARAM_BITS, // According to SSD1306 datasheet
        .dc_bit_offset = 6,                     // According to SSD1306 datasheet
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus, &io_config, &io_handle));

    esp_lcd_panel_handle_t panel_handle = NULL;
    esp_lcd_panel_dev_config_t panel_config = {
        .bits_per_pixel = 1,
        .reset_gpio_num = PIN_NUM_RST,
    };

    esp_lcd_panel_ssd1306_config_t ssd1306_config = {
        .height = LCD_V_RES,
    };
    panel_config.vendor_config = &ssd1306_config;
    
    ESP_LOGI(TAG, "Install SSD1306 panel driver");
    ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(io_handle, &panel_config, &panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));

    ESP_LOGI(TAG, "Initialize LVGL");
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_port_init(&lvgl_cfg);

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = LCD_H_RES * LCD_V_RES,
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = true,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
        .flags = {
            .sw_rotate = false,
        }
    };
    return lvgl_port_add_disp(&disp_cfg);
}

void init_display(lv_disp_t* display){
    if (lvgl_port_lock(0)) {
        lv_obj_t *scr = lv_disp_get_scr_act(display);

        lv_obj_t *container = lv_obj_create(scr);
        lv_obj_set_size(container, ACTUAL_H, ACTUAL_V);
        lv_obj_align(container, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);

        lv_obj_t *mac_label = lv_label_create(container);
        lv_label_set_text_fmt(mac_label, "%s", MAC_ID);

        temperature_label = lv_label_create(container);
        lv_label_set_text_fmt(temperature_label, "T:%.2fF", temperature);

        humidity_label = lv_label_create(container);
        lv_label_set_text_fmt(humidity_label, "H:%.2f%%", humidity);
        
        lvgl_port_unlock();
    }
}

void app_main(void)
{
    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_LOGI(TAG, "Initialize I2C bus");
    i2c_master_bus_config_t bus_config = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .i2c_port = I2C_HOST,
        .sda_io_num = PIN_NUM_SDA,
        .scl_io_num = PIN_NUM_SCL,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &i2c_bus));

    i2c_device_config_t sensor_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x44,
        .scl_speed_hz = I2C_CLOCK_HZ,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &sensor_cfg, &sensor));
    ESP_LOGI(TAG, "Reset SHT31 start");
    i2c_master_transmit(sensor, reset_cmd, sizeof(reset_cmd), -1);
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(TAG, "Reset SHT31 done");
    ESP_LOGI(TAG, "Try a measurement");
    ESP_ERROR_CHECK(i2c_master_transmit(sensor, measure_cmd, sizeof(measure_cmd), -1));
    vTaskDelay(pdMS_TO_TICKS(10));
    i2c_master_transmit_receive(sensor, fetch_cmd, sizeof(fetch_cmd), raw_data, sizeof(raw_data), -1);
    ESP_LOGI(TAG, "Measurement done");
    uint16_t raw_temp = (raw_data[0] << 8) | raw_data[1];
    uint16_t raw_humidity = (raw_data[3] << 8) | raw_data[4];
    temperature = (315*((float)raw_temp/((2 << 15) - 1))) - 49.0;
    humidity = 100*((float)raw_humidity/((2 << 15) - 1));

    do_wifi();
    while(!wifi_connected || !ip_acquired){
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    // Set up SNTP
    esp_sntp_config_t sntp_conf = ESP_NETIF_SNTP_DEFAULT_CONFIG(LOCAL_SNTP_SERVER);
    esp_netif_sntp_init(&sntp_conf);

    do_mqtt();

    // Set up LVGL Display and Initialize Labels
    display = setup_lvgl_display(i2c_bus);
    init_display(display);

    while(1) {
        i2c_master_transmit_receive(sensor, fetch_cmd, sizeof(fetch_cmd), raw_data, sizeof(raw_data), -1);
        uint16_t raw_temp = (raw_data[0] << 8) | raw_data[1];
        uint16_t raw_humidity = (raw_data[3] << 8) | raw_data[4];
        // todo: use ring buffer avg for both, how many samples over 1 min?
        temperature = (315*((float)raw_temp/((2 << 15) - 1))) - 49.0;
        humidity = 100*((float)raw_humidity/((2 << 15) - 1));
        if (lvgl_port_lock(0)){
            lv_label_set_text_fmt(temperature_label, "T:%.2fF", temperature);
            lv_label_set_text_fmt(humidity_label, "H:%.2f%%", humidity);
            lvgl_port_unlock();
        }
        time_t now = time(NULL);
        if (now % 60 == 0){
            char msg[64];
            sprintf(msg, "{\"t\":%.2f,\"rh\":%.2f,\"ts\":%lld}", temperature, humidity, now);
            ESP_LOGI(TAG, "will send len(%d): %s to topic %s", strlen(msg), msg, TOPIC);
            int msg_id = esp_mqtt_client_publish(mqtt, TOPIC, msg, 0, 1, 1);
            // todo: use msg_id error responses to account for wifi disconnects 
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
