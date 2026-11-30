#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <cstring>
#include <type_traits>
#include <bit>

class CdrWriter {
    public:
        CdrWriter();                                  // writes the 4-byte header

        template <typename T>
        void write(T value){
            static_assert(std::is_arithmetic_v<T>, "write() is for numbers only");
            static_assert(std::endian::native == std::endian::little, "CDR writer assumes little-endian");
            align(sizeof(T));
            size_t start = bytes_.size();
            bytes_.resize(start + sizeof(T));
            memcpy(&bytes_[start], &value, sizeof(T));
        }
        
        void write_string(const std::string &text);

        const std::vector<uint8_t> &bytes() const;    // the finished message

    private:
        void align(size_t size);                      // padding rule
        std::vector<uint8_t> bytes_;
};