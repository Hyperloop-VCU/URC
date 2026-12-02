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
#include "esp_http_server.h"
#include <errno.h>
#include <sys/stat.h>

static const char *TAG = "dongle";
static QueueHandle_t s_recv_queue = NULL;
static esp_netif_t *s_usb_netif = NULL;
static TaskHandle_t s_rtps_task = NULL;

//default turtlesim profile
extern const char turtle_json_start[] asm("_binary_turtle_json_start");
extern const char turtle_json_end[]   asm("_binary_turtle_json_end");

//functions/tasks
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
static esp_err_t http_server_init(void);
static esp_err_t profile_post_handler(httpd_req_t *req);
static bool read_request_body(httpd_req_t * req, std::string &out, size_t max_len);
static bool save_file_atomic(const std::string &path, const std::string &text);
static bool read_file(const std::string &path, std::string &out);
static bool read_active_name(std::string &name);
static bool write_active_name(const std::string &name);
static esp_err_t activate_profile(const std::string &name);
static bool read_profile_text(const std::string &name, std::string &text);
static std::vector<std::string> list_profiles();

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
    if(xTaskCreate(rtps_task, "rtps_task", 8192, NULL, 4, &s_rtps_task) == pdPASS){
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

    espp::RtpsParticipant::Config cfg = {};
    cfg.interface_address = ip_str;
    cfg.interface_netmask = ip_net_str;

    espp::RtpsParticipant participant(cfg);

    if(participant.start() == false){
        ESP_LOGE(TAG, "Rtps participant failed to start");
        vTaskDelete(NULL);
    }

    //outer task loop
    for(;;){
        std::string profile_text = load_profile_text();
        Profile profile;
        if(!parse_profile(profile_text, profile)) {
            ESP_LOGW(TAG, "Active profile is invalid, using built-in turtlesim");
            std::string builtin(turtle_json_start, turtle_json_end - turtle_json_start - 1);
            profile = Profile();
            if(!parse_profile(builtin, profile)) {
                ESP_LOGE(TAG, "Built-in profile is invalid");
                vTaskDelete(NULL);
            }
        }

        ESP_LOGI(TAG, "Profile '%s' loaded with %u outputs",
                 profile.robot.c_str(), (unsigned)profile.outputs.size());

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

            if(ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10)) > 0) {
                break;
            }
        }

        for(int n = 0; n < 3; n++) {
            for(const ProfileOutput &output : profile.outputs) {
                std::vector<double> zeros(output.type->fields.size(), 0.0);
                CdrWriter msg = serialize(*output.type, zeros);
                participant.publish(output.topic, msg.bytes());
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        for(const ProfileOutput &output : profile.outputs) {
            participant.remove_writer(output.topic);
        }

        ESP_LOGI(TAG, "Switching profile, reloading");
    }
}











//Robot Profiles/storage
static esp_err_t storage_init(void){
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = "/littlefs";
    conf.partition_label = "storage";
    conf.format_if_mount_failed = 1; 

    ESP_RETURN_ON_ERROR(esp_vfs_littlefs_register(&conf), TAG, "LittleFS mount failed");
    
    size_t total = 0;
    size_t used = 0;
    ESP_RETURN_ON_ERROR(esp_littlefs_info(conf.partition_label, &total, &used), TAG, "LittleFS info failed");

    if(mkdir("/littlefs/profiles", 0775) != 0 && errno != EEXIST) {
        ESP_LOGE(TAG, "Could not create /littlefs/profiles");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "LittleFS: %u KB used of %u KB", (unsigned)(used / 1024), (unsigned)(total / 1024));
    return ESP_OK;
}

static std::string load_profile_text(void){
    std::string name;
    std::string text;

    if(!read_active_name(name)){
        ESP_LOGW(TAG, "No active profile set, using built-in turtlesim");
        return std::string(turtle_json_start, turtle_json_end - turtle_json_start - 1);
    }

    if(read_profile_text(name, text)){
        ESP_LOGI(TAG, "Using active profile '%s' (%u bytes)", name.c_str(), (unsigned)text.size());
        return text;
    }


    ESP_LOGW(TAG, "Active profile '%s' not found, using built-in turtlesim", name.c_str());
    return std::string(turtle_json_start, turtle_json_end - turtle_json_start - 1);
}

static bool save_file_atomic(const std::string &path, const std::string &text){
    std::string tmp = path + ".tmp";

    FILE *f = fopen(tmp.c_str(), "w");
    if(f == NULL){
        ESP_LOGE(TAG, "Could not open %s", tmp.c_str());
        return false;
    }

    size_t res = fwrite(text.data(), 1, text.size(), f);
    if(res != text.size()){
        ESP_LOGE(TAG, "Could not write %s", tmp.c_str());
        fclose(f);
        remove(tmp.c_str());
        return false;
    }

    if(fclose(f) != 0){
        ESP_LOGE(TAG, "Could not close %s", tmp.c_str());
        remove(tmp.c_str());
        return false;
    }

    if(rename(tmp.c_str(), path.c_str()) != 0){
        ESP_LOGE(TAG, "Could not rename %s to %s", tmp.c_str(), path.c_str());
        remove(tmp.c_str());
        return false;
    }

    ESP_LOGI(TAG, "Saved %s (%u bytes)", path.c_str(), (unsigned)text.size());
    return true;
}

static bool read_file(const std::string &path, std::string &out){
    FILE *f = fopen(path.c_str(), "r");
    if(f == NULL){
        return false;
    }

    out.clear();
    char buf[256];
    size_t n;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }

    fclose(f);
    return true;
}

static bool read_active_name(std::string &name){
    return read_file("/littlefs/active", name);
}

static bool write_active_name(const std::string &name){
    return save_file_atomic("/littlefs/active", name);
}

static esp_err_t activate_profile(const std::string &name){
    std::string text;
    if(!read_profile_text(name, text)) {
        ESP_LOGE(TAG, "Profile %s does not exist", name.c_str());
        return ESP_ERR_NOT_FOUND;
    }

    Profile profile;
    if(!parse_profile(text, profile)) {
        return ESP_ERR_INVALID_ARG;
    }

    if(!write_active_name(name)){
        return ESP_FAIL;
    }

    if(s_rtps_task != NULL) {
        xTaskNotifyGive(s_rtps_task);
    }

    ESP_LOGI(TAG, "Activated profile %s", name.c_str());
    return ESP_OK;
}

static bool read_profile_text(const std::string &name, std::string &text){
    std::string path = "/littlefs/profiles/" + name + ".json";
    if(read_file(path, text)){
        return true;
    }

    //eventually a lookup table for built in profiles
    if(name == "turtlesim"){
        text = std::string(turtle_json_start, turtle_json_end - turtle_json_start - 1);
        return true;
    }
    return false;
}







//http for robot profiles
static esp_err_t profile_post_handler(httpd_req_t *req){
    ESP_LOGI(TAG, "POST /profile, %u bytes", (unsigned)req->content_len);

    std::string body;
    if(!read_request_body(req, body, 16 * 1024)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "could not read body");
        return ESP_OK;
    }

    
    Profile profile;
    if(!parse_profile(body, profile)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid profile, see dongle log");
        return ESP_OK;
    }
  
    std::string path = "/littlefs/profiles/" + profile.robot + ".json";
    if(!save_file_atomic(path, body)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not save profile");
        return ESP_OK;
    }

    char query[64];
    char val[8];

    std::string reply = "saved as " + profile.robot + "\n";
    
    if(httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
       httpd_query_key_value(query, "activate", val, sizeof(val)) == ESP_OK &&
       strcmp(val, "1") == 0) {

        if(activate_profile(profile.robot) == ESP_OK) {
            reply = "saved as " + profile.robot + ", active\n";
        }
        else{
            reply = "saved as " + profile.robot + ", but could not activate\n";

        }
    }
    httpd_resp_sendstr(req, reply.c_str());
    return ESP_OK;
}

static esp_err_t active_post_handler(httpd_req_t *req){
    char query[64];
    char name[33];

    if(httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
       httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK){
        
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Robot name is either invalid or does not exist");
        return ESP_OK;
    }
    esp_err_t err = activate_profile(name);
    if(err == ESP_ERR_NOT_FOUND){
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Robot name is either invalid or does not exist");
        return ESP_OK;
    }
    else if( err != ESP_OK){
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not activate profile check dongle log");
        return ESP_OK;
    }
    
    std::string reply = std::string("Activated: ") + name + "\n";
    httpd_resp_sendstr(req, reply.c_str());

    return ESP_OK;


}

static esp_err_t http_server_init(void){
    httpd_config_t conf = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;

    ESP_RETURN_ON_ERROR(httpd_start(&server, &conf), TAG, "HTTP server failed to start");

    httpd_uri_t endp = {};
    endp.uri = "/profile";
    endp.method = HTTP_POST;
    endp.handler = profile_post_handler;


    httpd_uri_t activeEndp = {};
    activeEndp.uri = "/active";
    activeEndp.method = HTTP_POST;
    activeEndp.handler = active_post_handler;
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &endp),TAG, "Could not properly register post endpoint for /profile");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &activeEndp),TAG, "Could not properly register post endpoint for /active");

    return ESP_OK;
}

static bool read_request_body(httpd_req_t * req, std::string &out, size_t max_len){
    if(req->content_len <= 0){
        ESP_LOGE(TAG, "Body is %u bytes, must be greater than 0", req->content_len);
        return false;
    }
    else if(req->content_len > max_len){
        ESP_LOGE(TAG, "Body is %u bytes, max is %u", req->content_len, max_len);
        return false;
    }

    out.clear();
    out.reserve(req->content_len);

    while(out.size() < req->content_len){
        char buf[256];
        int n = httpd_req_recv(req, buf, sizeof(buf));

        if(n == HTTPD_SOCK_ERR_TIMEOUT){
            continue;
        }
        else if (n <= 0){
            ESP_LOGE(TAG, "http conntection broke");
            return false;
        }

        out.append(buf, n);

    }

    return true;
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
    ESP_ERROR_CHECK(http_server_init()); 
    ESP_ERROR_CHECK(rtps_init());
    
}
