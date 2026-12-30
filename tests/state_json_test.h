#pragma once

#include "api/state_json.h"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <string_view>
#include <utility>

inline nlohmann::json status_record(std::string_view collection, int id) {
    auto rows = nlohmann::json::parse(get_json_state()).at(collection);
    const auto record = std::ranges::find_if(
        rows, [id](const auto &row) { return row.at("id") == id; });
    return record == rows.end() ? nlohmann::json{} : std::move(*record);
}
