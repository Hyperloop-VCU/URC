#pragma once
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include "rtps_participant.hpp"
#include "esp_err.h"

class TypeLookup {
    public:
        explicit TypeLookup(espp::RtpsParticipant &participant);

        esp_err_t fetch(const std::string &node,
                        const std::string &type_name,
                        const std::string &type_hash,
                        std::string &type_json,
                        std::chrono::milliseconds timeout);

    private:
        espp::RtpsParticipant &participant_;

#ifdef RTPS_WITH_RPC
        std::shared_ptr<espp::RtpsParticipant::ServiceClient> client_for(const std::string &node);

        std::mutex mutex_;
        std::map<std::string, std::shared_ptr<espp::RtpsParticipant::ServiceClient>> clients_;
#endif
};
