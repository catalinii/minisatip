#include "symbols.h"
#include "variables.h"

#include <nlohmann/json.hpp>
#include <ranges>
#include <utility>
#include <vector>

namespace {
nlohmann::ordered_json json_value(StateValue value) {
    return std::visit(
        [](auto &&entry) -> nlohmann::ordered_json {
            return std::forward<decltype(entry)>(entry);
        },
        std::move(value));
}
} // namespace

std::string get_json_state() {
    auto state = nlohmann::ordered_json::object();
    for (const auto &group : state_groups()) {
        std::vector<StateValue> values(group.fields.size());
        const auto make_object = [&] {
            auto row = nlohmann::ordered_json::object();
            for (std::size_t i : std::views::iota(std::size_t{}, values.size()))
                row[group.fields[i].json] = json_value(std::move(values[i]));
            return row;
        };

        if (group.slots == 0) {
            group.read_row(0, values);
            state[group.name] = make_object();
            continue;
        }

        auto rows = nlohmann::ordered_json::array();
        for (int slot : std::views::iota(0, group.slots)) {
            if (!group.read_row(slot, values))
                continue;
            auto row = make_object();
            row["id"] = slot;
            rows.push_back(std::move(row));
        }
        state[group.name] = std::move(rows);
    }
    return state.dump(-1, ' ', false,
                      nlohmann::ordered_json::error_handler_t::replace);
}
