#include "type_lookup.h"
#include "cdr_writer.h"
#include "cJSON.h"
#include "esp_log.h"
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

static const char *TAG = "type_lookup";

TypeLookup::TypeLookup(espp::RtpsParticipant &participant) : participant_(participant) {}

#ifndef RTPS_WITH_RPC

esp_err_t TypeLookup::fetch(const std::string &node, const std::string &type_name,
                            const std::string &type_hash, std::string &type_json,
                            std::chrono::milliseconds timeout){
    ESP_LOGE(TAG, "Cannot fetch %s, RPC is disabled (CONFIG_RTPS_ENABLE_RPC)", type_name.c_str());
    return ESP_ERR_NOT_SUPPORTED;
}

#else

static const char *k_service_type = "type_description_interfaces::srv::dds_::GetTypeDescription";

static const uint8_t k_nested_type = 1;
static const uint8_t k_array_offset = 48;
static const uint8_t k_bounded_sequence_offset = 96;
static const uint64_t k_max_array_size = 1024;
static const int k_max_depth = 16;

struct PrimitiveType {
    uint8_t type_id;
    const char *name;
};

static const PrimitiveType k_primitive_types[] = {
    {2,  "int8"},
    {3,  "uint8"},
    {4,  "int16"},
    {5,  "uint16"},
    {6,  "int32"},
    {7,  "uint32"},
    {8,  "int64"},
    {9,  "uint64"},
    {10, "float32"},
    {11, "float64"},
    {13, "char"},
    {15, "bool"},
    {16, "byte"},
    {17, "string"},
    {21, "string"},
};

struct FieldInfo {
    std::string name;
    uint8_t type_id;
    uint64_t capacity;
    std::string nested_type_name;
};

struct IndividualType {
    std::string type_name;
    std::vector<FieldInfo> fields;
};

class CdrReader {
    public:
        explicit CdrReader(std::span<const uint8_t> data);

        bool little_endian() const;

        template <typename T>
        bool read(T &value){
            static_assert(std::is_arithmetic_v<T>, "read() is for numbers only");
            if(!align(sizeof(T)) || remaining() < sizeof(T)){
                return false;
            }
            memcpy(&value, data_.data() + pos_, sizeof(T));
            pos_ += sizeof(T);
            return true;
        }

        bool read_string(std::string &out);
        bool read_count(uint32_t &count, size_t min_element_size);

    private:
        size_t remaining() const;
        bool align(size_t size);

        std::span<const uint8_t> data_;
        size_t pos_;
};

static bool read_field(CdrReader &reader, FieldInfo &field);
static bool read_individual_type(CdrReader &reader, IndividualType &type);
static const char *primitive_name(uint8_t type_id);
static const IndividualType *find_type(const std::vector<IndividualType> &types, const std::string &name);
static bool flatten(const IndividualType &type, const std::vector<IndividualType> &referenced,
                    const std::string &prefix, cJSON *fields, int depth);
static bool to_type_json(const IndividualType &main, const std::vector<IndividualType> &referenced,
                         std::string &type_json);

std::shared_ptr<espp::RtpsParticipant::ServiceClient> TypeLookup::client_for(const std::string &node){
    std::string service = (node.empty() || node[0] != '/') ? "/" + node : node;
    service += "/get_type_description";

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = clients_.find(service);
    if(it != clients_.end()){
        return it->second;
    }

    espp::RtpsParticipant::ServiceConfig cfg;
    cfg.service = service;
    cfg.type_name = k_service_type;

    std::shared_ptr<espp::RtpsParticipant::ServiceClient> client = participant_.add_service_client(cfg);
    if(client == nullptr){
        ESP_LOGE(TAG, "Could not create a client for %s", service.c_str());
        return nullptr;
    }

    clients_[service] = client;
    return client;
}

esp_err_t TypeLookup::fetch(const std::string &node, const std::string &type_name,
                            const std::string &type_hash, std::string &type_json,
                            std::chrono::milliseconds timeout){
    std::shared_ptr<espp::RtpsParticipant::ServiceClient> client = client_for(node);
    if(client == nullptr){
        return ESP_FAIL;
    }

    if(!client->wait_for_server(timeout)){
        ESP_LOGW(TAG, "%s has no type description service", node.c_str());
        return ESP_ERR_TIMEOUT;
    }

    CdrWriter request;
    request.write_string(type_name);
    request.write_string(type_hash);
    request.write<bool>(false);

    std::optional<std::vector<uint8_t>> reply = client->call(request.bytes(), timeout);
    if(!reply){
        ESP_LOGW(TAG, "%s did not answer for %s", node.c_str(), type_name.c_str());
        return ESP_ERR_TIMEOUT;
    }

    CdrReader reader(*reply);
    if(!reader.little_endian()){
        ESP_LOGE(TAG, "Reply from %s is not little-endian CDR", node.c_str());
        return ESP_ERR_INVALID_RESPONSE;
    }

    bool successful = false;
    std::string failure_reason;
    if(!reader.read(successful) || !reader.read_string(failure_reason)){
        ESP_LOGE(TAG, "Could not decode reply from %s", node.c_str());
        return ESP_ERR_INVALID_RESPONSE;
    }
    if(!successful){
        ESP_LOGW(TAG, "%s refused %s: %s", node.c_str(), type_name.c_str(), failure_reason.c_str());
        return ESP_ERR_NOT_FOUND;
    }

    IndividualType main;
    uint32_t referenced_count = 0;
    if(!read_individual_type(reader, main) || !reader.read_count(referenced_count, 8)){
        ESP_LOGE(TAG, "Could not decode type description from %s", node.c_str());
        return ESP_ERR_INVALID_RESPONSE;
    }

    std::vector<IndividualType> referenced(referenced_count);
    for(IndividualType &type : referenced){
        if(!read_individual_type(reader, type)){
            ESP_LOGE(TAG, "Could not decode referenced types from %s", node.c_str());
            return ESP_ERR_INVALID_RESPONSE;
        }
    }

    if(main.type_name != type_name){
        ESP_LOGE(TAG, "Asked for %s but got %s", type_name.c_str(), main.type_name.c_str());
        return ESP_ERR_INVALID_RESPONSE;
    }

    if(!to_type_json(main, referenced, type_json)){
        return ESP_ERR_NOT_SUPPORTED;
    }

    ESP_LOGI(TAG, "Fetched %s from %s", type_name.c_str(), node.c_str());
    return ESP_OK;
}



CdrReader::CdrReader(std::span<const uint8_t> data) : data_(data), pos_(4) {}

bool CdrReader::little_endian() const {
    return data_.size() >= 4 && data_[0] == 0x00 && data_[1] == 0x01;
}

bool CdrReader::read_string(std::string &out){
    uint32_t len = 0;
    if(!read(len) || len == 0 || remaining() < len){
        return false;
    }
    out.assign(reinterpret_cast<const char *>(data_.data() + pos_), len - 1);
    pos_ += len;
    return true;
}

bool CdrReader::read_count(uint32_t &count, size_t min_element_size){
    return read(count) && count <= remaining() / min_element_size;
}

size_t CdrReader::remaining() const {
    return pos_ <= data_.size() ? data_.size() - pos_ : 0;
}

bool CdrReader::align(size_t size){
    while((pos_ - 4) % size != 0){
        pos_++;
    }
    return pos_ <= data_.size();
}



static bool read_field(CdrReader &reader, FieldInfo &field){
    uint64_t string_capacity = 0;
    std::string default_value;
    return reader.read_string(field.name) &&
           reader.read(field.type_id) &&
           reader.read(field.capacity) &&
           reader.read(string_capacity) &&
           reader.read_string(field.nested_type_name) &&
           reader.read_string(default_value);
}

static bool read_individual_type(CdrReader &reader, IndividualType &type){
    uint32_t count = 0;
    if(!reader.read_string(type.type_name) || !reader.read_count(count, 4)){
        return false;
    }

    type.fields.resize(count);
    for(FieldInfo &field : type.fields){
        if(!read_field(reader, field)){
            return false;
        }
    }
    return true;
}

static const char *primitive_name(uint8_t type_id){
    for(const PrimitiveType &primitive : k_primitive_types){
        if(primitive.type_id == type_id){
            return primitive.name;
        }
    }
    return nullptr;
}

static const IndividualType *find_type(const std::vector<IndividualType> &types, const std::string &name){
    for(const IndividualType &type : types){
        if(type.type_name == name){
            return &type;
        }
    }
    return nullptr;
}

static bool flatten(const IndividualType &type, const std::vector<IndividualType> &referenced,
                    const std::string &prefix, cJSON *fields, int depth){
    if(depth > k_max_depth){
        ESP_LOGE(TAG, "%s nests deeper than %d levels", type.type_name.c_str(), k_max_depth);
        return false;
    }

    for(const FieldInfo &field : type.fields){
        uint8_t type_id = field.type_id;
        uint64_t count = 1;
        bool is_array = false;

        if(type_id > k_bounded_sequence_offset){
            ESP_LOGE(TAG, "%s.%s is a sequence, not supported yet", type.type_name.c_str(), field.name.c_str());
            return false;
        }
        if(type_id > k_array_offset){
            type_id -= k_array_offset;
            count = field.capacity;
            is_array = true;
            if(count == 0 || count > k_max_array_size){
                ESP_LOGE(TAG, "%s.%s has array size %llu", type.type_name.c_str(), field.name.c_str(),
                         (unsigned long long)count);
                return false;
            }
        }

        for(uint64_t i = 0; i < count; i++){
            std::string path = prefix + field.name;
            if(is_array){
                path += "[" + std::to_string(i) + "]";
            }

            if(type_id == k_nested_type){
                const IndividualType *nested = find_type(referenced, field.nested_type_name);
                if(nested == nullptr){
                    ESP_LOGE(TAG, "Missing definition for %s", field.nested_type_name.c_str());
                    return false;
                }
                if(!flatten(*nested, referenced, path + ".", fields, depth + 1)){
                    return false;
                }
                continue;
            }

            const char *primitive = primitive_name(type_id);
            if(primitive == nullptr){
                ESP_LOGE(TAG, "%s.%s has unsupported type id %u", type.type_name.c_str(), field.name.c_str(),
                         (unsigned)type_id);
                return false;
            }

            cJSON *entry = cJSON_CreateObject();
            cJSON_AddStringToObject(entry, "path", path.c_str());
            cJSON_AddStringToObject(entry, "type", primitive);
            cJSON_AddItemToArray(fields, entry);
        }
    }
    return true;
}

static bool to_type_json(const IndividualType &main, const std::vector<IndividualType> &referenced,
                         std::string &type_json){
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "name", main.type_name.c_str());
    cJSON *fields = cJSON_AddArrayToObject(root, "fields");

    bool ok = flatten(main, referenced, "", fields, 0);
    if(ok){
        char *text = cJSON_Print(root);
        ok = text != nullptr;
        if(ok){
            type_json = text;
            cJSON_free(text);
        }
    }

    cJSON_Delete(root);
    return ok;
}

#endif
