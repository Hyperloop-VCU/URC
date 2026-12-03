#include "profile_manager.h"
#include <dirent.h>
#include <algorithm>
#include "esp_log.h"
#include "profile.h"
#include <stdio.h>

static const char *TAG = "profiles";

static bool save_file_atomic(const std::string &path, const std::string &text);
static bool read_file(const std::string &path, std::string &out);
static bool read_active_name(std::string &name);
static bool write_active_name(const std::string &name);
static bool read_profile_text(const std::string &name, std::string &text);
static std::vector<std::string> scan_profiles();

bool ProfileManager::init(){
    std::lock_guard<std::mutex> lock(mutex_);
    names_ = scan_profiles();

    if(!read_active_name(active_) || std::find(names_.begin(), names_.end(), active_) == names_.end()){
        ESP_LOGW(TAG, "Active profile missing or unknown");
        active_ = "";
    }

    ESP_LOGI(TAG,"%u Profiles, Active: %s", names_.size(), active_.c_str());
    return true;
}   

std::vector<std::string> ProfileManager::list() const{
    std::lock_guard<std::mutex> lock(mutex_);
    return names_;
}

std::string ProfileManager::active() const{
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
}

esp_err_t ProfileManager::save(const std::string &json, std::string &name){
    std::lock_guard<std::mutex> lock(mutex_);

    Profile profile;
    if(!parse_profile(json, profile)) {
        return ESP_ERR_INVALID_ARG;
    }

    name = profile.robot;

    std::string path = "/littlefs/profiles/" + profile.robot + ".json";
    if(!save_file_atomic(path, json)) {
        return ESP_FAIL;
    }

    if(std::find(names_.begin(), names_.end(), profile.robot) == names_.end()) {
        names_.push_back(name);
    }

    std::sort(names_.begin(), names_.end());
    return ESP_OK;
}

esp_err_t ProfileManager::activate(const std::string &name){
    std::lock_guard<std::mutex> lock(mutex_);
    
    if(std::find(names_.begin(), names_.end(), name) == names_.end()) {
        return ESP_ERR_NOT_FOUND;
    }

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

    active_ = name;
    ESP_LOGI(TAG, "Activated profile %s", name.c_str());
    return ESP_OK;
}

esp_err_t ProfileManager::remove_profile(const std::string &name){
    std::lock_guard<std::mutex> lock(mutex_);
    if(name == active_){
        ESP_LOGE(TAG,"Cannot remove Active profile, please switch first");
        return ESP_ERR_INVALID_STATE;
    }

    auto it = std::find(names_.begin(), names_.end(), name);
    if(it == names_.end()) {
        return ESP_ERR_NOT_FOUND;
    }

    std::string path = "/littlefs/profiles/" + name + ".json";
    if(remove(path.c_str()) != 0){
        ESP_LOGE(TAG, "Could not delete %s", path.c_str());
        return ESP_FAIL;
    } 
    names_.erase(it);
    ESP_LOGI(TAG, "Removed %s profile", name.c_str());
    return ESP_OK;
}

std::string ProfileManager::next() const{
    std::lock_guard<std::mutex> lock(mutex_);

    if(names_.empty()){
        return "";
    }

    auto it = std::find(names_.begin(), names_.end(), active_);
    if(it == names_.end()){
        return names_[0];
    }
    if (++it == names_.end()) {
        it = names_.begin();
    }

    return *it;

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

static bool read_profile_text(const std::string &name, std::string &text){
    std::string path = "/littlefs/profiles/" + name + ".json";
    return read_file(path, text);
}

bool ProfileManager::load_active(Profile &profile) const{
    std::lock_guard<std::mutex> lock(mutex_);

    if(active_.empty()){
        return false;
    }

    std::string text;
    if(!read_profile_text(active_, text)){
        ESP_LOGE(TAG, "Active profile %s could not be read", active_.c_str());
        return false;
    }

    if(!parse_profile(text, profile)){
        ESP_LOGE(TAG, "Active profile %s is invalid", active_.c_str());
        return false;
    }

    ESP_LOGI(TAG, "Loaded active profile %s", active_.c_str());
    return true;
}



static std::vector<std::string> scan_profiles(){
    std::vector<std::string> names;

    DIR *profiles = opendir("/littlefs/profiles");
    struct dirent *entry;
    if(profiles != NULL){
        while((entry = readdir(profiles)) != NULL){
            std::string file = entry->d_name;
            if(file.size() >5 && file.compare(file.size() - 5,5, ".json") == 0){
                file = file.substr(0, file.size() - 5);
                names.push_back(file);
            }
        }
        closedir(profiles);
    }
    else{
        ESP_LOGW(TAG, "Could not open /littlefs/profiles");
    }

    std::sort(names.begin(), names.end());
    return names;
}