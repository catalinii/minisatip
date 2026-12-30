#include "symbols.h"
#include "variables.h"

#include <nlohmann/json.hpp>
#include <ranges>
#include <utility>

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
    for (const auto fields : state_fields()) {
        for (const auto &field : fields) {
            if (field.slots == 0) {
                state[field.name] = json_value(field.read(0));
                continue;
            }

            nlohmann::ordered_json::array_t values;
            values.reserve(static_cast<std::size_t>(field.slots));
            for (int index : std::views::iota(0, field.slots))
                values.push_back(json_value(field.read(index)));
            state[field.name] = std::move(values);
        }
    }
    return state.dump(-1, ' ', false,
                      nlohmann::ordered_json::error_handler_t::replace);
}
