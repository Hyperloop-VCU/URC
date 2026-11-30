#include "cdr_writer.h"

CdrWriter::CdrWriter(){
    //Little endian formatting
    bytes_.push_back(0x00);
    bytes_.push_back(0x01);
    bytes_.push_back(0x00);
    bytes_.push_back(0x00);
}



void CdrWriter::align(size_t size) {
    while(((bytes_.size() - 4) % size != 0 )){
        bytes_.push_back(0x00);
    }
}

void CdrWriter::write_string(const std::string &text){
    write<uint32_t>(text.size() + 1);
    bytes_.insert(bytes_.end(), text.begin(), text.end());
    bytes_.push_back(0x00); //Null terminator
}


const std::vector<uint8_t> &CdrWriter::bytes() const {
    return bytes_;
}
