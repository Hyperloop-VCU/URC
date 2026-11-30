#pragma once
#include <string>
#include <vector>
#include "cdr_writer.h"

enum class FieldType{
    Float64,
    Float32,
    Int32,
    UInt32,
    UInt8,
    Bool,
    String,
};

struct FieldDef{
    std::string name;
    FieldType type;
};


struct MessageDef{
    std::string ros_name;
    std::vector<FieldDef> fields;
};

CdrWriter serialize(const MessageDef &def, const std::vector<double> &values);
const MessageDef *find_message_def(const std::string &ros_type);
std::string dds_type_name(const std::string &ros_name);