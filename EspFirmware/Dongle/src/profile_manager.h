#include <string>
#include <vector>
#include <mutex>
#include "esp_err.h"


class ProfileManager {
    public:
        bool init();


        std::vector<std::string> list() const;
        std::string active() const;


        esp_err_t save(const std::string &json);
        esp_err_t activate(const std::string &name);
        esp_err_t remove(const std::string &name);

        std::string next();


    private:
        mutable std::mutex mutex_;
        std::vector<std::string> names_;
        std::string active_;


};
