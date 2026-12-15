#pragma once

#include "mail_system/back/bootstrap.h"
#include "mail_system/back/common/logger.h"
#include <stdexcept>
#include <string>

namespace mail_system::cli {

template<class Config>
Config load_startup_config(const std::string& filename) {
    Config config;
    if (!config.loadFromFile(filename) || !config.validate())
        throw std::invalid_argument("Invalid startup config: " + filename);
    bootstrap::validate_static(config);
    return config;
}

inline void initialize_startup_logging(const pr::ServerConfig& config) {
    pr::Logger::get_instance().init(config.log_file, 5 * 1024 * 1024, 3,
        pr::Logger::string_to_level(config.log_level), config.log_to_console, config.log_to_file);
}

} // namespace mail_system::cli
