#include "profile.h"
#include "cJSON.h"
#include "esp_log.h"
#include <cctype>
static const char *TAG = "profile";





static bool parse_output(const cJSON *json, ProfileOutput &out){

    cJSON *topic = cJSON_GetObjectItemCaseSensitive(json, "topic");
    if(!cJSON_IsString(topic) || topic->valuestring[0] != '/') {
        ESP_LOGE(TAG, "\"topic\" must be a string starting with '/'");
        return false;
    }
    out.topic = std::string("rt") + topic->valuestring;

    cJSON *type = cJSON_GetObjectItemCaseSensitive(json, "type");
    if(!cJSON_IsString(type)) {
        ESP_LOGE(TAG, "%s: \"type\" must be a string", topic->valuestring);
        return false;
    }
    out.type = find_message_def(type->valuestring);
    if(out.type == nullptr) {
        ESP_LOGE(TAG, "%s: unknown message type '%s'", topic->valuestring, type->valuestring);
        return false;
    }

    cJSON *rel = cJSON_GetObjectItemCaseSensitive(json, "reliability");
    if(!cJSON_IsString(rel)) {
        ESP_LOGE(TAG, "%s: \"reliability\" must be a string", topic->valuestring);
        return false;
    }
    std::string rel_text = rel->valuestring;
    if(rel_text == "reliable") {
        out.reliability = espp::RtpsParticipant::Reliability::RELIABLE;
    } else if(rel_text == "best_effort") {
        out.reliability = espp::RtpsParticipant::Reliability::BEST_EFFORT;
    } else {
        ESP_LOGE(TAG, "%s: reliability must be \"reliable\" or \"best_effort\", got '%s'",
                 topic->valuestring, rel->valuestring);
        return false;
    }

    cJSON *rate = cJSON_GetObjectItemCaseSensitive(json, "rate_hz");
    if(!cJSON_IsNumber(rate) || rate->valuedouble <= 0.0 || rate->valuedouble > 1000.0) {
        ESP_LOGE(TAG, "%s: \"rate_hz\" must be a number between 0 and 1000", topic->valuestring);
        return false;
    }
    out.rate_hz = rate->valuedouble;

    cJSON *fields = cJSON_GetObjectItemCaseSensitive(json, "fields");
    if(!cJSON_IsObject(fields)) {
        ESP_LOGE(TAG, "%s: \"fields\" must be an object", topic->valuestring);
        return false;
    }
    out.values.assign(out.type->fields.size(), 0.0);
    for(size_t i = 0; i < out.type->fields.size(); i++) {
        const char *name = out.type->fields[i].name.c_str();
        cJSON *field = cJSON_GetObjectItemCaseSensitive(fields, name);
        if(field == NULL) {
            continue;
        }
        cJSON *value = cJSON_GetObjectItemCaseSensitive(field, "value");
        if(!cJSON_IsNumber(value)) {
            ESP_LOGE(TAG, "%s: field '%s' needs a numeric \"value\"", topic->valuestring, name);
            return false;
        }
        out.values[i] = value->valuedouble;
    }

    cJSON *item;
    cJSON_ArrayForEach(item, fields) {
        bool known = false;
        for(const FieldDef &def : out.type->fields) {
            if(def.name == item->string) {
                known = true;
                break;
            }
        }
        if(!known) {
            ESP_LOGE(TAG, "%s: '%s' is not a field of %s",
                     topic->valuestring, item->string, out.type->ros_name.c_str());
            return false;
        }
    }

    return true;
}


static bool parse_root(const cJSON *root, Profile &out){
    cJSON *robot = cJSON_GetObjectItemCaseSensitive(root, "robot");
    if(!cJSON_IsString(robot)) {
        ESP_LOGE(TAG, "\"robot\" must be a string");
        return false;
    }

    //validating to use robotname as filename
    std::string name = robot->valuestring;
    if(name.empty() || name.size() > 32) {
        ESP_LOGE(TAG, "robot name '%s' must be 1 to 32 characters", name.c_str());
        return false;
    }
    for(char c : name) {
        if(!isalnum((unsigned char)c) && c != '_' && c != '-') {
            ESP_LOGE(TAG, "robot name '%s' may only contain letters, digits, '_' and '-'", name.c_str());
            return false;
        }
    }
    out.robot = name;
    out.robot = robot->valuestring;

    const cJSON *domain_id = cJSON_GetObjectItemCaseSensitive(root, "domain_id");
    if(!cJSON_IsNumber(domain_id)) {
        ESP_LOGE(TAG, "\"domain_id\" must be a number");
        return false;
    }
    if(domain_id->valueint != 0){
        ESP_LOGE(TAG, "domain_id %d is not currently supported(only 0 is)", domain_id->valueint);
        return false;
    }
    out.domain_id = domain_id->valueint;
    

    cJSON *outputs = cJSON_GetObjectItemCaseSensitive(root, "outputs");
    if(!cJSON_IsArray(outputs) || cJSON_GetArraySize(outputs) == 0) {
        ESP_LOGE(TAG, "\"outputs\" must be a non-empty array");
        return false;
    }

    cJSON *json_output;
    cJSON_ArrayForEach(json_output, outputs) {
        ProfileOutput output;
        if(!parse_output(json_output, output)) {
            return false;
        }
        out.outputs.push_back(output);
    }
    return true;
}


bool parse_profile(const std::string &text, Profile &out){
    cJSON *root = cJSON_Parse(text.c_str());
    if(root == NULL){
        ESP_LOGE(TAG, "Invalid JSON");
        return false;
    }

    bool ok = parse_root(root,out);
    cJSON_Delete(root);
    return ok;
}