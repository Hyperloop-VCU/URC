#pragma once
#include "message_schema.h"
#include "rtps_participant.hpp"


struct ProfileOutput {
    std::string topic;
    const MessageDef *type;
    espp::RtpsParticipant::Reliability reliability;
    double rate_hz;
    std::vector<double> values;
};


struct Profile {
    std::string robot;
    int domain_id;
    std::vector<ProfileOutput> outputs;
};

bool parse_profile(const std::string &text, Profile &out);

