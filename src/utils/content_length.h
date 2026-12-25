#pragma once

#include "utils.h"
#include <charconv>

// Parse the header through its last field, excluding the blank line.
inline std::optional<size_t> content_length(std::string_view header,
                                            size_t if_absent) {
    using namespace std::string_view_literals;
    if (header.contains('\0'))
        return std::nullopt;

    constexpr auto field = "Content-Length:"sv;
    size_t body_size = 0;
    bool have_length = false;
    for (auto part :
         header | std::views::split("\r\n"sv) | std::views::drop(1)) {
        const std::string_view line(part);
        if (!starts_with_case_insensitive(line, field))
            continue;
        const auto value = line.substr(field.size());
        const auto first = value.find_first_not_of(" \t");
        if (have_length || first == std::string_view::npos)
            return std::nullopt;
        have_length = true;
        const auto last = value.data() + value.find_last_not_of(" \t") + 1;
        const auto [ptr, ec] =
            std::from_chars(value.data() + first, last, body_size);
        if (ec != std::errc{} || ptr != last)
            return std::nullopt;
    }

    return have_length ? body_size : if_absent;
}
