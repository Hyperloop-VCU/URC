#include "message_schema.h"
#include "esp_log.h"

static const char *TAG = "schema";
static const MessageDef twist_def = {
    "geometry_msgs/msg/Twist",     
    {                                      
        {"linear.x",  FieldType::Float64},
        {"linear.y",  FieldType::Float64},
        {"linear.z",  FieldType::Float64},
        {"angular.x", FieldType::Float64},
        {"angular.y", FieldType::Float64},
        {"angular.z", FieldType::Float64},
    },
};
static const MessageDef *const k_message_defs[] = {
    &twist_def,
};

std::string dds_type_name(const std::string &ros_name){
    size_t slash = ros_name.rfind('/');
    if (slash == std::string::npos) {
        return ros_name;  
    }
  std::string out;
    for (char c : ros_name.substr(0, slash)) {   // "geometry_msgs/msg"
        if (c == '/') {
            out += "::";
        } else {
            out += c;
        }
    }
    out += "::dds_::";
    out += ros_name.substr(slash + 1);           // "Twist"
    out += '_';
    return out;
}

const MessageDef *find_message_def(const std::string &ros_name){
    for (const MessageDef *def : k_message_defs){
        if (def->ros_name == ros_name) {
            return def;
        }
    }
    return nullptr;
}


CdrWriter serialize(const MessageDef &def, const std::vector<double> &values){
    CdrWriter writer;

    if (values.size() != def.fields.size()) {
        ESP_LOGE(TAG, "%s: got %u values for %u fields", 
                def.ros_name.c_str(), (unsigned)values.size(), (unsigned)def.fields.size());
        return writer;
    }

    for(size_t i = 0; i < def.fields.size(); i++){
        const FieldDef &field = def.fields[i];
     
        switch(field.type){
            case FieldType::Float64: writer.write<double>(values[i]);       break;
            case FieldType::Float32: writer.write<float>(values[i]);        break;
            case FieldType::Int32:   writer.write<int32_t>(values[i]);      break;
            case FieldType::UInt32:  writer.write<uint32_t>(values[i]);     break;
            case FieldType::UInt8:   writer.write<uint8_t>(values[i]);      break;
            case FieldType::Bool:    writer.write<bool>(values[i] != 0.0);  break;
            case FieldType::String:
                ESP_LOGW(TAG, "String fields not supported yet, skipping '%s'",
                         field.name.c_str());
                break;
        }
    }
    return writer;
}




