#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <variant>

using StateValue = std::variant<std::int64_t, std::string>;

struct StateField {
    std::string_view name;
    int slots;
    std::function<StateValue(int)> read;
};

inline StateField state_scalar(std::string_view name, auto read) {
    return {name, 0, [read](int) -> StateValue { return read(); }};
}

template <typename Char, std::size_t N>
std::string state_text(const Char (&text)[N]) {
    return {std::begin(text), std::ranges::find(text, Char{})};
}

extern const std::span<const StateField> adapters_sym;
extern const std::span<const StateField> stream_sym;
extern const std::span<const StateField> minisatip_sym;
#ifndef DISABLE_DVBCA
extern const std::span<const StateField> ca_sym;
#endif
#ifndef DISABLE_DVBAPI
extern const std::span<const StateField> dvbapi_sym;
#endif
#ifndef DISABLE_SATIPCLIENT
extern const std::span<const StateField> satipc_sym;
#endif
#ifndef DISABLE_PMT
extern const std::span<const StateField> pmt_sym;
#endif

std::span<const std::span<const StateField>> state_fields();
