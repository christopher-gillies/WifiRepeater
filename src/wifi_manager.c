#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"

#include "wifi_config.h"
#include "dns_forwarding.h"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1

/* Credentials must fit the driver's fixed-size fields (sizeof includes the NUL) */
_Static_assert(sizeof(STA_SSID) <= 33, "STA_SSID must be at most 32 characters");
_Static_assert(sizeof(STA_PASSWORD) <= 65, "STA_PASSWORD must be at most 64 characters");
_Static_assert(sizeof(AP_SSID) <= 33, "AP_SSID must be at most 32 characters");
_Static_assert(sizeof(AP_PASSWORD) >= 9 && sizeof(AP_PASSWORD) <= 65,
               "AP_PASSWORD must be 8-64 characters for WPA2");

static EventGroupHandle_t s_wifi_event_group = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;
static int s_retry_num = 0;

static const char *TAG = LOG_TAG;

/* Runs on the esp_timer task, not the event loop, so the event loop never blocks */
static void reconnect_timer_cb(void *arg)
{
    esp_wifi_connect();
}

/* Delay before the next reconnect attempt: STA_RETRY_INTERVAL for the first
 * STA_MAX_RETRIES attempts, then doubling up to STA_RETRY_MAX_INTERVAL. Never gives up. */
static uint32_t next_retry_delay_ms(int attempt)
{
    if (attempt <= STA_MAX_RETRIES) {
        return STA_RETRY_INTERVAL;
    }
    uint32_t delay = STA_RETRY_INTERVAL;
    for (int i = STA_MAX_RETRIES; i < attempt && delay < STA_RETRY_MAX_INTERVAL; i++) {
        delay *= 2;
    }
    return delay > STA_RETRY_MAX_INTERVAL ? STA_RETRY_MAX_INTERVAL : delay;
}

/* Read one upstream DNS server, returning 0.0.0.0 if it is missing or not IPv4 */
static esp_ip4_addr_t get_sta_dns(esp_netif_t *sta_netif, esp_netif_dns_type_t type)
{
    esp_ip4_addr_t addr = {0};
    esp_netif_dns_info_t info = {0};
    if (esp_netif_get_dns_info(sta_netif, type, &info) == ESP_OK &&
        info.ip.type == ESP_IPADDR_TYPE_V4) {
        addr = info.ip.u_addr.ip4;
    }
    return addr;
}

/* WiFi Event Handler (runs on the default event loop task: must not block) */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "STA started, attempting to connect to upstream WiFi");
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "Connected to upstream WiFi");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = (wifi_event_sta_disconnected_t *)event_data;
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

        s_retry_num++;
        uint32_t delay_ms = next_retry_delay_ms(s_retry_num);
        ESP_LOGW(TAG, "STA disconnected from upstream WiFi (reason %d), retry %d in %lu ms",
                 event->reason, s_retry_num, (unsigned long)delay_ms);

        /* Unblock the startup wait after the initial attempts, but keep retrying forever */
        if (s_retry_num == STA_MAX_RETRIES) {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }

        esp_timer_stop(s_reconnect_timer);  /* harmless if not running */
        esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "STA got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupClearBits(s_wifi_event_group, WIFI_FAIL_BIT);

        /* Pick up the upstream DNS servers and advertise them to AP clients.
         * Done on every (re)connect so late connections and DNS changes are handled. */
        esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_netif) {
            esp_ip4_addr_t dns1 = get_sta_dns(sta_netif, ESP_NETIF_DNS_MAIN);
            esp_ip4_addr_t dns2 = get_sta_dns(sta_netif, ESP_NETIF_DNS_BACKUP);
            if (dns1.addr == 0) {
                /* No DNS from upstream DHCP: fall back to the upstream gateway */
                dns1 = event->ip_info.gw;
            }

            esp_ip4_addr_t old1 = {0}, old2 = {0};
            bool had_dns = dns_forwarding_get_servers(&old1, &old2) == ESP_OK;
            if (!had_dns || old1.addr != dns1.addr || old2.addr != dns2.addr) {
                dns_forwarding_set_servers(dns1, dns2);
                dns_forwarding_apply_to_dhcp();
            }
        }

        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "AP started");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *)event_data;
        ESP_LOGI(TAG, "Station connected to AP (AID=%d)", event->aid);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *)event_data;
        ESP_LOGI(TAG, "Station disconnected from AP (AID=%d)", event->aid);
    }
}

/* Initialize WiFi in STA+AP mode */
esp_err_t wifi_init_sta_ap(void)
{
    /* Initialize Event Group */
    if (s_wifi_event_group == NULL) {
        s_wifi_event_group = xEventGroupCreate();
    }

    /* Reconnect timer (one-shot, re-armed on each disconnect) */
    if (s_reconnect_timer == NULL) {
        const esp_timer_create_args_t timer_args = {
            .callback = reconnect_timer_cb,
            .name = "sta_reconnect",
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));
    }

    /* Initialize NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* Initialize Network Interface */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Create network interfaces for both STA and AP */
    esp_netif_create_default_wifi_sta();
    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();

    /* WiFi configuration */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /* Register event handlers */
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));

    /* Configure STA mode */
    wifi_config_t sta_config = {
        .sta = {
            .ssid = STA_SSID,
            .password = STA_PASSWORD,
            .scan_method = WIFI_FAST_SCAN,
            .bssid_set = 0,
            .channel = 0,
            .listen_interval = 0,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
            .threshold.rssi = -127,
            .threshold.authmode = WIFI_AUTH_OPEN,
        },
    };

    /* Configure AP mode */
    wifi_config_t ap_config = {
        .ap = {
            .ssid = AP_SSID,
            .password = AP_PASSWORD,
            .ssid_len = strlen(AP_SSID),
            .channel = AP_CHANNEL,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .max_connection = AP_MAX_CLIENTS,
            .beacon_interval = 100,
            .pmf_cfg = {
                .capable = true,
                .required = false
            },
        },
    };

    /* Set WiFi mode to STA+AP */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));

    /* Configure AP IP address. The DHCP server runs from here on, so clients get
     * an address even before the upstream connection (and its DNS) is available. */
    esp_netif_ip_info_t ip_info;
    IP4_ADDR(&ip_info.ip, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.gw, 192, 168, 4, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(ap_netif);
    esp_netif_set_ip_info(ap_netif, &ip_info);
    esp_netif_dhcps_start(ap_netif);

    /* Start WiFi */
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Throughput: disable modem power save (default in STA mode) - it delays
     * forwarded traffic while the radio sleeps between router beacons */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "WiFi initialization complete (STA+AP mode)");
    return ESP_OK;
}

/* Wait for WiFi connection */
esp_err_t wifi_wait_connected(TickType_t timeout)
{
    if (!s_wifi_event_group) {
        return ESP_ERR_INVALID_STATE;
    }

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                          WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                          pdFALSE,
                                          pdFALSE,
                                          timeout);

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "STA connected to upstream WiFi");
        return ESP_OK;
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGW(TAG, "Upstream WiFi not reachable after %d attempts; will keep retrying",
                 STA_MAX_RETRIES);
        return ESP_FAIL;
    } else {
        ESP_LOGW(TAG, "WiFi connection timeout; will keep retrying");
        return ESP_ERR_TIMEOUT;
    }
}

/* Get WiFi status */
void wifi_print_status(void)
{
    ESP_LOGI(TAG, "========== WiFi Status ==========");

    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        ESP_LOGI(TAG, "Upstream SSID: %.32s", (const char *)ap_info.ssid);
        ESP_LOGI(TAG, "Upstream RSSI: %d", ap_info.rssi);
    } else {
        ESP_LOGI(TAG, "Upstream: not connected");
    }

    wifi_sta_list_t sta_list;
    if (esp_wifi_ap_get_sta_list(&sta_list) == ESP_OK) {
        ESP_LOGI(TAG, "Connected Clients: %d/%d", sta_list.num, AP_MAX_CLIENTS);
    }
    ESP_LOGI(TAG, "Repeater SSID: %s", AP_SSID);
    ESP_LOGI(TAG, "================================");
}
