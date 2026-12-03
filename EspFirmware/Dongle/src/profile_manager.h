#pragma once
#include <string>
#include <vector>
#include <mutex>
#include "esp_err.h"
#include "profile.h"


class ProfileManager {
    public:
        bool init();
        bool load_active(Profile &profile) const;

        std::vector<std::string> list() const;
        std::string active() const;


        esp_err_t save(const std::string &json, std::string &name);
        esp_err_t activate(const std::string &name);
        esp_err_t remove_profile(const std::string &name);

        std::string next() const;


    private:
        mutable std::mutex mutex_;
        std::vector<std::string> names_;
        std::string active_;

};
