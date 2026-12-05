#pragma once

#include "json.hpp"

namespace mhf::launcher {

const Json &default_settings();
Json settings_for(const Json &data, const std::string &disc_id);
Json &own_settings(Json &data, const std::string &disc_id);
// Returns true when the persisted settings need to be written back.
bool upgrade_settings(Json &data);

bool valid_server(const std::string &text);
std::string room_code(const std::string &text);

} // namespace mhf::launcher
