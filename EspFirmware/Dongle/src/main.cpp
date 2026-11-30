#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "tinyusb.h"
#include "tinyusb_net.h"
#include "esp_netif.h"
#include "dongle.h"
#include "esp_mac.h"
#include <string.h>
#include <stdlib.h>
#include "rtps_pubsub.hpp"
#include <string>
#include <vector>
#include "cdr_writer.h"
#include "message_schema.h"
#include "esp_littlefs.h"
#include "esp_check.h"
#include "cJSON.h"
#include "profile.h"

static const char *TAG = "dongle";
static QueueHandle_t s_recv_queue = NULL;
static esp_netif_t *s_usb_netif = NULL;

struct StringMsg {
    std::string data;
};


extern const char turtle_json_start[] asm("_binary_turtle_json_start");
extern const char turtle_json_end[]   asm("_binary_turtle_json_end");


static void wifi_init(void);
static esp_err_t espnow_init(void);
static void espnow_recv_task(void *arg);
static void espnow_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len);
static esp_err_t tiny_setup(void);
static esp_err_t usb_net_recv_cb(void *buffer, uint16_t len, void *ctx);
static esp_err_t usb_netif_init(void);
static void usb_free_rx(void *h, void* buffer);
static esp_err_t usb_net_transmit(void *h, void *buffer, size_t len);
static esp_err_t rtps_init(void);
static void rtps_task(void *arg);
static esp_err_t storage_init(void);
static std::string load_profile_text(void);

//ESP NOW SIDE
static void wifi_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK( esp_wifi_init(&cfg) );
    ESP_ERROR_CHECK( esp_wifi_set_storage(WIFI_STORAGE_RAM) );
    ESP_ERROR_CHECK( esp_wifi_set_mode(ESPNOW_WIFI_MODE) );
    ESP_ERROR_CHECK( esp_wifi_start());
    ESP_ERROR_CHECK( esp_wifi_set_channel(CONFIG_ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE));
}

static esp_err_t espnow_init(void)
{
    s_recv_queue = xQueueCreate(ESPNOW_QUEUE_SIZE, sizeof(espnow_recv_event_t));
    if(s_recv_queue == NULL){return ESP_FAIL;};
    ESP_ERROR_CHECK( esp_now_init() );
    ESP_ERROR_CHECK( esp_now_register_recv_cb(espnow_recv_cb) );
    if(xTaskCreate(espnow_recv_task, "espnow_recv_task", 4096, NULL, 4, NULL) == pdPASS){
        return ESP_OK;
    }
    return ESP_FAIL;
    
}

static void espnow_recv_task(void *arg){
    espnow_recv_event_t evt;
    for (;;){
        if(xQueueReceive(s_recv_queue, &evt, portMAX_DELAY) == pdTRUE){
            ESP_LOGI(TAG, "from " MACSTR " len %d", MAC2STR(evt.mac_addr),evt.data_len);


            if (evt.data_len < (int)sizeof(MsgHeader)) {
                ESP_LOGW(TAG, "packet too short: %d bytes", evt.data_len);
                continue;
            }

            MsgHeader hdr;
            memcpy(&hdr, evt.data, sizeof(hdr));

            switch (hdr.type) {
                case MSG_ARM: {
                    if (evt.data_len != (int)sizeof(ArmMsg)) {
                        ESP_LOGW(TAG, "arm msg wrong size: %d, expected %d",
                                 evt.data_len, (int)sizeof(ArmMsg));
                        break;
                    }
                    ArmMsg msg;
                    memcpy(&msg, evt.data, sizeof(msg));
                    ESP_LOGI(TAG, "ARM  seq %u  upper r/p/y %.2f %.2f %.2f  fore r/p/y %.2f %.2f %.2f",
                             msg.header.seq,
                             msg.upperArm.roll, msg.upperArm.pitch, msg.upperArm.yaw,
                             msg.foreArm.roll,  msg.foreArm.pitch,  msg.foreArm.yaw);
                    break;
                }

                case MSG_HAND: {
                    if (evt.data_len != (int)sizeof(HandMsg)) {
                        ESP_LOGW(TAG, "hand msg wrong size: %d, expected %d",
                                 evt.data_len, (int)sizeof(HandMsg));
                        break;
                    }
                    HandMsg msg;
                    memcpy(&msg, evt.data, sizeof(msg));
                    ESP_LOGI(TAG, "HAND seq %u  r/p/y %.2f %.2f %.2f",
                             msg.header.seq,
                             msg.imu.roll, msg.imu.pitch, msg.imu.yaw);
                    break;
                }

                default:
                    ESP_LOGW(TAG, "unknown msg type %u from " MACSTR,
                             hdr.type, MAC2STR(evt.mac_addr));
                    break;
            }
        }
    }
}


static void espnow_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len)
{
    espnow_recv_event_t evt;
    uint8_t * mac_addr = recv_info->src_addr;
    if (mac_addr == NULL || data == NULL || len <= 0) {
        ESP_LOGE(TAG, "Receive cb arg error");
        return;
    }
    if( len > (int)sizeof(evt.data)){
        ESP_LOGE(TAG, "Oversized Packet");
        return;
    }

    memcpy(evt.mac_addr, recv_info->src_addr,ESP_NOW_ETH_ALEN);
    evt.data_len = len;
    memcpy(evt.data, data, len);

    if (xQueueSend(s_recv_queue, &evt, 0) != pdTRUE){

    }
    
}


//TINY USB
static esp_err_t tiny_setup(void){
    tinyusb_net_config_t net_cfg = {};
    const tinyusb_config_t tusb_cfg = {};
    ESP_ERROR_CHECK(esp_read_mac(net_cfg.mac_addr, ESP_MAC_ETH));
    net_cfg.on_recv_callback = usb_net_recv_cb;



    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    ESP_ERROR_CHECK(tinyusb_net_init(TINYUSB_USBDEV_0, &net_cfg));

    return ESP_OK;
}


static esp_err_t usb_net_recv_cb(void *buffer, uint16_t len, void *ctx){

    if (s_usb_netif == NULL) {
        return ESP_OK;                   
    }

    void *copy = malloc(len);
    if (copy == NULL) {
        return ESP_ERR_NO_MEM;            
    }
    memcpy(copy, buffer, len);

    return esp_netif_receive(s_usb_netif, copy, len, NULL);
}

//DHCP

static esp_err_t usb_netif_init(void){
    static const esp_netif_ip_info_t s_usb_ip_info = {
    .ip      = { .addr = ESP_IP4TOADDR(192, 168, 7, 1) },
    .netmask = { .addr = ESP_IP4TOADDR(255, 255, 255, 0) },
    .gw      = { .addr = ESP_IP4TOADDR(192, 168, 7, 2) }, //The gateway is the robot itself
    };

    esp_netif_inherent_config_t base = {};
    base.flags      = (esp_netif_flags_t)(ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP);
    base.ip_info    = &s_usb_ip_info;
    base.if_key     = "USB_NCM";
    base.if_desc    = "usb";
    base.route_prio = 10;
    ESP_ERROR_CHECK(esp_read_mac(base.mac, ESP_MAC_ETH));
    base.mac[0] |= 0x02;   // must differ from the host-side MAC TinyUSB uses


    esp_netif_driver_ifconfig_t driver = {};
    driver.handle = (void *)1;
    driver.transmit = usb_net_transmit;
    driver.driver_free_rx_buffer = usb_free_rx;

    esp_netif_config_t cfg_setup = {};
    cfg_setup.base = &base;
    cfg_setup.driver = &driver;
    cfg_setup.stack = ESP_NETIF_NETSTACK_DEFAULT_ETH;

    s_usb_netif = esp_netif_new(&cfg_setup);
    if(s_usb_netif == NULL){
        return ESP_FAIL;
    }
    uint8_t offer = 0;
    ESP_ERROR_CHECK(esp_netif_dhcps_option(s_usb_netif, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS, &offer, sizeof(offer)));
    esp_netif_action_start(s_usb_netif,NULL, 0, NULL);


    return ESP_OK;
}

static esp_err_t usb_net_transmit(void *h, void *buffer, size_t len){

    return tinyusb_net_send_sync(buffer, len, NULL, pdMS_TO_TICKS(100)); 
}

static void usb_free_rx(void *h, void* buffer){
    free(buffer);
}


//RTPS

static esp_err_t rtps_init(void){
    if(xTaskCreate(rtps_task, "rtps_task", 8192, NULL, 4, NULL) == pdPASS){
        return ESP_OK;
    }
    return ESP_FAIL;
}

static void rtps_task(void *arg){
    esp_netif_ip_info_t ip_info;
    esp_netif_get_ip_info(s_usb_netif, &ip_info);
    
    char ip_str[16];
    snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&ip_info.ip));
    
    char ip_net_str[16];
    snprintf(ip_net_str, sizeof(ip_net_str), IPSTR, IP2STR(&ip_info.netmask));

    std::string profile_text = load_profile_text();
    Profile profile;
    if(!parse_profile(profile_text, profile)) {
        ESP_LOGE(TAG, "Profile rejected");
        vTaskDelete(NULL);
    }
    ESP_LOGI(TAG, "Profile '%s' loaded with %u outputs",
    profile.robot.c_str(), (unsigned)profile.outputs.size());

    espp::RtpsParticipant::Config cfg = {};
    cfg.interface_address = ip_str;
    cfg.interface_netmask = ip_net_str;

    espp::RtpsParticipant participant(cfg);

    if(participant.start() == false){
        ESP_LOGE(TAG, "Rtps participant failed to start");
        vTaskDelete(NULL);
    }

    for(const ProfileOutput &output : profile.outputs){
        espp::RtpsParticipant::WriterConfig wcfg = {};
        wcfg.topic = output.topic;
        wcfg.type_name = dds_type_name(output.type->ros_name);
        wcfg.reliability = output.reliability;
    

        if(participant.add_writer(wcfg) == false) {
            ESP_LOGE(TAG, "Failed to add writer for %s", output.topic.c_str());
            vTaskDelete(NULL);
        }
    }

    std::vector<TickType_t> next_due(profile.outputs.size(), xTaskGetTickCount());
    for(;;){
        TickType_t now = xTaskGetTickCount();
        for(size_t i = 0; i < profile.outputs.size(); i++) {
            const ProfileOutput &output = profile.outputs[i];
            if(now >= next_due[i]) {
                CdrWriter msg = serialize(*output.type, output.values);
                participant.publish(output.topic, msg.bytes());
                next_due[i] = now + pdMS_TO_TICKS(1000.0 / output.rate_hz);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

//Robot Profiles
static esp_err_t storage_init(void){
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = "/littlefs";
    conf.partition_label = "storage";
    conf.format_if_mount_failed = 1; 

    ESP_RETURN_ON_ERROR(esp_vfs_littlefs_register(&conf), TAG, "LittleFS mount failed");
    
    size_t total = 0;
    size_t used = 0;
    ESP_RETURN_ON_ERROR(esp_littlefs_info(conf.partition_label, &total, &used), TAG, "LittleFS info failed");

    ESP_LOGI(TAG, "LittleFS: %u KB used of %u KB", (unsigned)(used / 1024), (unsigned)(total / 1024));
    return ESP_OK;
}

static std::string load_profile_text(void){
    FILE *f = fopen("/littlefs/profile.json", "r");
    if (f != NULL){
        char buf[256];
        std::string text; 

        size_t n;
        while((n = fread(buf,1, sizeof(buf), f)) > 0){
            text.append(buf, n);
        }
        
        ESP_LOGI(TAG, "Loaded profile from /littlefs/profile.json (%u bytes)", (unsigned)text.size());
        fclose(f);
        return text;
    }
    ESP_LOGI(TAG, "Using built-in turtlesim profile");
    return std::string(turtle_json_start, turtle_json_end - turtle_json_start - 1);

}
//Main
extern "C" void app_main(void) {
    ESP_LOGI(TAG, "Dongle starting");
    esp_err_t ret = nvs_flash_init(); 
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK( nvs_flash_erase() );
        ret = nvs_flash_init();
    }

    ESP_ERROR_CHECK( ret );
    ESP_ERROR_CHECK(storage_init());
    uint8_t mac[6];
    wifi_init();
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA,mac));
    ESP_LOGI(TAG, "Dongle MAC: " MACSTR, MAC2STR(mac));
    ESP_ERROR_CHECK(espnow_init());
    ESP_ERROR_CHECK(tiny_setup());
    ESP_ERROR_CHECK(usb_netif_init()); 
    ESP_ERROR_CHECK(rtps_init());
    
}
