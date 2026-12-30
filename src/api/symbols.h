#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <variant>

using StateValue = std::variant<std::int64_t, std::string>;

struct StateName {
    std::string_view json;
    std::string_view variable;
};

struct StateGroup {
    std::string_view name, prefix;
    std::span<const StateName> fields;
    int slots;
    bool (*read_row)(int index, std::span<StateValue> values);

    StateValue read_field(int index, std::size_t column) const;
};

template <typename Row> struct StateMember {
    StateName name;
    StateValue (*read)(const Row &);

    template <auto Accessor>
    static constexpr StateMember field(std::string_view name,
                                       std::string_view variable = {}) {
        return {{name, variable.empty() ? name : variable},
                [](const Row &row) -> StateValue {
                    return std::invoke(Accessor, row);
                }};
    }
};

template <auto Snapshot, const auto &Columns> struct StateExport {
    static constexpr auto names = [] {
        std::array<StateName, std::size(Columns)> result{};
        std::ranges::transform(Columns, result.begin(),
                               [](const auto &column) { return column.name; });
        return result;
    }();

    static constexpr StateGroup group(std::string_view name,
                                      std::string_view prefix, int slots = 0) {
        return {name, prefix, names, slots,
                [](int index, std::span<StateValue> values) {
                    const auto row = Snapshot(index);
                    std::ranges::transform(Columns, values.begin(),
                                           [&row](const auto &column) {
                                               return column.read(row);
                                           });
                    if constexpr (requires { row.present; })
                        return row.present;
                    return true;
                }};
    }
};

template <typename Char, std::size_t N>
std::string state_text(const Char (&text)[N]) {
    return {std::begin(text), std::ranges::find(text, Char{})};
}

extern const StateGroup adapter_status, tuner_status;
extern const StateGroup stream_status, server_status;
#ifndef DISABLE_DVBCA
extern const StateGroup ca_status;
#endif
#ifndef DISABLE_DVBAPI
extern const StateGroup dvbapi_status;
#endif
std::span<const StateGroup> state_groups();
