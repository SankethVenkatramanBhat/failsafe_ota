#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_http_client.h"
#include "nvs_flash.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "driver/gpio.h"

#define WIFI_SSID       ""
#define WIFI_PASSWORD   ""

#define WIFI_CONNECTED_BIT BIT0
#define OTA_TRIGGER_BIT    BIT1

#define VERSION_BUFFER_SIZE 32
#define BUTTON_DEBOUNCE_MS  800
#define LED_GPIO            GPIO_NUM_2

static const char *TAG = "FAILSAFE_OTA";

static EventGroupHandle_t wifi_event_group;
static char server_version_str[VERSION_BUFFER_SIZE];
static int version_offset = 0;
static TickType_t last_button_tick = 0;

/* Interrupt Service Routine for the BOOT button (GPIO 0) */
static void IRAM_ATTR button_isr_handler(void *arg)
{
    TickType_t now = xTaskGetTickCountFromISR();
    if ((now - last_button_tick) < pdMS_TO_TICKS(BUTTON_DEBOUNCE_MS)) {
        return;
    }
    last_button_tick = now;

    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    xEventGroupSetBitsFromISR(wifi_event_group, OTA_TRIGGER_BIT, &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

/* Handle Wi-Fi and IP events */
static void wifi_event_handler(
    void *arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Connecting to Wi-Fi...");
        ESP_ERROR_CHECK(esp_wifi_connect());
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        ESP_LOGW(TAG, "Wi-Fi disconnected. Retrying...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi connected!");
        ESP_LOGI(TAG, "ESP32 IP address: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

/* HTTP event handler to capture version.txt content */
static esp_err_t ota_version_handler(esp_http_client_event_t *evt)
{
    switch (evt->event_id) {
        case HTTP_EVENT_ON_DATA: {
            int remaining = VERSION_BUFFER_SIZE - 1 - version_offset;
            if (remaining > 0 && evt->data_len > 0) {
                int copy_len = (evt->data_len < remaining) ? evt->data_len : remaining;
                memcpy(server_version_str + version_offset, evt->data, copy_len);
                version_offset += copy_len;
                server_version_str[version_offset] = '\0';
            }
            break;
        }
        case HTTP_EVENT_ON_FINISH:
            server_version_str[strcspn(server_version_str, "\r\n")] = 0;
            break;
        default:
            break;
    }
    return ESP_OK;
}

/* Perform OTA download and flash update */
static void perform_ota_update(void)
{
    ESP_LOGI(TAG, "Starting OTA update process...");

    esp_http_client_config_t config = {
        .url = "http://192.168.137.1:8000/build/failsafe_ota.bin",
        .method = HTTP_METHOD_GET,
        .timeout_ms = 10000,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to initialize HTTP client for OTA");
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return;
    }

    int content_length = esp_http_client_fetch_headers(client);
    if (content_length < 0) {
        ESP_LOGE(TAG, "Failed to fetch HTTP headers");
        esp_http_client_cleanup(client);
        return;
    }

    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "No eligible OTA partition found!");
        esp_http_client_cleanup(client);
        return;
    }

    esp_ota_handle_t update_handle = 0;
    err = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &update_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return;
    }

    const int buffer_size = 1024;
    char *buffer = malloc(buffer_size);
    if (buffer == NULL) {
        ESP_LOGE(TAG, "Failed to allocate memory for OTA buffer");
        esp_ota_abort(update_handle);
        esp_http_client_cleanup(client);
        return;
    }

    int binary_file_length = 0;
    bool download_success = true;

    while (1) {
        int data_read = esp_http_client_read(client, buffer, buffer_size);
        if (data_read < 0) {
            ESP_LOGE(TAG, "Error: TCP read failed");
            download_success = false;
            break;
        } else if (data_read > 0) {
            err = esp_ota_write(update_handle, (const void *)buffer, data_read);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
                download_success = false;
                break;
            }
            binary_file_length += data_read;
            ESP_LOGI(TAG, "Written %d bytes...", binary_file_length);
        } else {
            ESP_LOGI(TAG, "Download complete! Total bytes: %d", binary_file_length);
            break;
        }
    }

    free(buffer);

    if (download_success) {
        if (esp_ota_end(update_handle) == ESP_OK) {
            err = esp_ota_set_boot_partition(update_partition);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "OTA successful! Rebooting into new firmware in 3 seconds...");
                vTaskDelay(pdMS_TO_TICKS(3000));
                esp_restart();
            } else {
                ESP_LOGE(TAG, "Failed to set boot partition: %s", esp_err_to_name(err));
            }
        } else {
            ESP_LOGE(TAG, "esp_ota_end failed! Checksum mismatch.");
        }
    } else {
        esp_ota_abort(update_handle);
        ESP_LOGE(TAG, "OTA update aborted.");
    }

    esp_http_client_cleanup(client);
}

/* Check version.txt from laptop server and decide */
static void check_for_updates(void)
{
    memset(server_version_str, 0, sizeof(server_version_str));
    version_offset = 0;

    esp_http_client_config_t config = {
        .url = "http://192.168.137.1:8000/version.txt",
        .method = HTTP_METHOD_GET,
        .event_handler = ota_version_handler,
        .timeout_ms = 5000,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to initialize HTTP client for version check");
        return;
    }

    ESP_LOGI(TAG, "Checking server for firmware updates...");
    esp_err_t err = esp_http_client_perform(client);

    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        if (status == 200) {
            const esp_app_desc_t *app_desc = esp_app_get_description();
            int server_major = 0, server_minor = 0;
            int running_major = 0, running_minor = 0;

            sscanf(server_version_str, "%d.%d", &server_major, &server_minor);
            sscanf(app_desc->version, "%d.%d", &running_major, &running_minor);

            ESP_LOGI(TAG, "Running version: %s | Server version: %s", app_desc->version, server_version_str);

            if (server_major > running_major ||
                (server_major == running_major && server_minor > running_minor)) {
                ESP_LOGI(TAG, "Newer firmware available! Starting download...");
                esp_http_client_cleanup(client);
                perform_ota_update();
                return;
            } else {
                ESP_LOGI(TAG, "Firmware is up to date. No update needed.");
            }
        } else {
            ESP_LOGW(TAG, "HTTP server returned status code: %d", status);
        }
    } else {
        ESP_LOGE(TAG, "HTTP version check failed: %s", esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);
}

static void led_blink_task(void *pvParameters)
{
    gpio_reset_pin(LED_GPIO);
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT);

    while (1) {
        gpio_set_level(LED_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(1000));

        gpio_set_level(LED_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void app_main(void)
{
    const esp_app_desc_t *app_desc = esp_app_get_description();
    ESP_LOGI(TAG, "Running firmware version: %s", app_desc->version);

    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(wifi_event_group != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t wifi_config = {0};
    strcpy((char *)wifi_config.sta.ssid, WIFI_SSID);
    strcpy((char *)wifi_config.sta.password, WIFI_PASSWORD);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Wi-Fi initialization complete.");

    /* Rollback validation check */
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            /* Uncomment below if you want to test forced rollback on first boot:*/
            // ESP_LOGE(TAG, "FATAL: Simulating a bad firmware crash on first boot!");
            // abort();
            
            ESP_LOGI(TAG, "New firmware booted. Validating...");
            esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "Firmware validation successful!");
            } else {
                ESP_LOGE(TAG, "Firmware validation failed: %s", esp_err_to_name(err));
            }
        }
    }
    /* Rollback validation check */
// const esp_partition_t *running = esp_ota_get_running_partition();
// esp_ota_img_states_t ota_state;

// if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
//     if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
//         ESP_LOGE(TAG, "FATAL: Simulating a bad firmware crash on first boot!");
//         abort();
//     }
// }

    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << GPIO_NUM_0),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    gpio_config(&io_conf);

    gpio_install_isr_service(0);
    gpio_isr_handler_add(GPIO_NUM_0, button_isr_handler, NULL);

    ESP_LOGI(TAG, "Press the physical BOOT button on the ESP32 to trigger an OTA update check!");
    xTaskCreate(led_blink_task, "led_blink", 2048, NULL, 5, NULL);

    while (1) {
        EventBits_t bits = xEventGroupWaitBits(
            wifi_event_group,
            OTA_TRIGGER_BIT,
            pdTRUE,
            pdFALSE,
            portMAX_DELAY
        );

        if (bits & OTA_TRIGGER_BIT) {
            EventBits_t net_bits = xEventGroupWaitBits(
                wifi_event_group,
                WIFI_CONNECTED_BIT,
                pdFALSE,
                pdFALSE,
                pdMS_TO_TICKS(10000)
            );

            if ((net_bits & WIFI_CONNECTED_BIT) == 0) {
                ESP_LOGW(TAG, "Wi-Fi not connected; skipping OTA check.");
                continue;
            }

            ESP_LOGI(TAG, "BOOT button press detected! Triggering update workflow...");
            check_for_updates();
        }
    }
}