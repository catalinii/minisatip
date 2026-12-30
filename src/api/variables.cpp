/*
 * Copyright (C) 2014-2022 Catalin Toda <catalinii@yahoo.com>,
                           Sam Stenvall <neggelandia@gmail.com>,
                           et al.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307
 * USA
 *
 */
#include "api/variables.h"
#include "api/symbols.h"
#include "utils.h"
#include "utils/logging/logging.h"
#include <concepts>
#include <ranges>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int var_eval(const char *orig, int len, char *dest, int max_len) {
    if (len < 1 || max_len <= 0)
        return 0;

    const std::string_view variable(orig + 1, static_cast<size_t>(len - 1));
    for (const auto &group : state_groups()) {
        if (!variable.starts_with(group.prefix))
            continue;
        const auto suffix = variable.substr(group.prefix.size());
        for (std::size_t column :
             std::views::iota(std::size_t{}, group.fields.size())) {
            const auto name = group.fields[column].variable;
            if (!suffix.starts_with(name))
                continue;

            const int index =
                group.slots ? parse_int(suffix.substr(name.size())) : 0;
            if (group.slots && (index < 0 || index >= group.slots))
                continue;

            auto text = std::visit(
                [](auto value) -> std::string {
                    if constexpr (std::same_as<decltype(value), std::string>)
                        return value;
                    else
                        return std::to_string(value);
                },
                group.read_field(index, column));
            const auto count =
                std::min(text.size(), static_cast<size_t>(max_len - 1));
            std::ranges::copy(std::string_view{text}.substr(0, count), dest);
            dest[count] = '\0';
            return static_cast<int>(count);
        }
    }
    return 0;
}

int is_var(const char *s) {
    constexpr int max_variable_length = 20;
    int i = 0;
    if (*s != '$')
        return 0;
    while (s[++i] != 0) {
        if (s[i] == '$')
            return i;
        if (i >= max_variable_length)
            return 0;
    }
    return 0;
}

int escape_json_string(char *dest, int dl, char *src, int sl) {
    if (dl < 3) {
        if (dl > 0)
            dest[0] = 0;
        LOG_AND_RETURN(0, "%s: dl %d < 3 for %.*s", __FUNCTION__, dl,
                       sl > 0 ? sl : 0, src ? src : "");
    }

    int j = 1;
    const int limit = dl - 2; // reserve space for closing '"' and NUL
    dest[0] = '"';
    for (int i = 0; i < sl; i++) {
        unsigned char c = (unsigned char)src[i];
        char esc = 0;
        switch (c) {
        case '"':
            esc = '"';
            break;
        case '\\':
            esc = '\\';
            break;
        case '\b':
            esc = 'b';
            break;
        case '\f':
            esc = 'f';
            break;
        case '\n':
            esc = 'n';
            break;
        case '\r':
            esc = 'r';
            break;
        case '\t':
            esc = 't';
            break;
        default:
            break;
        }
        if (esc) {
            if (j + 2 > limit)
                break;
            dest[j++] = '\\';
            dest[j++] = esc;
        } else if (c < 0x20 || c == 0x7F) {
            if (j + 6 > limit)
                break;
            static const char hex[] = "0123456789ABCDEF";
            dest[j++] = '\\';
            dest[j++] = 'u';
            dest[j++] = '0';
            dest[j++] = '0';
            dest[j++] = hex[(c >> 4) & 0x0F];
            dest[j++] = hex[c & 0x0F];
        } else if (c < 0x80) {
            if (j + 1 > limit)
                break;
            dest[j++] = (char)c;
        } else {
            int seq_len = 0;
            if ((c & 0xE0) == 0xC0 && c >= 0xC2)
                seq_len = 2;
            else if ((c & 0xF0) == 0xE0)
                seq_len = 3;
            else if ((c & 0xF8) == 0xF0 && c <= 0xF4)
                seq_len = 4;

            bool valid = (seq_len > 0 && i + seq_len <= sl);
            if (valid) {
                for (int k = 1; k < seq_len; ++k) {
                    if (((unsigned char)src[i + k] & 0xC0) != 0x80)
                        valid = false;
                }
                unsigned char b1 =
                    (seq_len > 1) ? (unsigned char)src[i + 1] : 0;
                if (seq_len == 3 &&
                    ((c == 0xE0 && b1 < 0xA0) || (c == 0xED && b1 >= 0xA0)))
                    valid = false;
                if (seq_len == 4 &&
                    ((c == 0xF0 && b1 < 0x90) || (c == 0xF4 && b1 >= 0x90)))
                    valid = false;
            }
            if (valid) {
                if (j + seq_len > limit)
                    break;
                for (int k = 0; k < seq_len; ++k)
                    dest[j++] = src[i + k];
                i += seq_len - 1;
            } else {
                // Replace invalid UTF-8 byte with U+FFFD.
                if (j + 3 > limit)
                    break;
                dest[j++] = '\xEF';
                dest[j++] = '\xBF';
                dest[j++] = '\xBD';
            }
        }
    }
    dest[j++] = '"';
    dest[j] = 0;
    return j;
}

extern SMutex bw_mutex;

// TODO: Refactor this so these re-declarations aren't needed
extern int64_t c_tbw, c_bw, c_bw_dmx, c_buffered, c_dropped;
extern uint32_t c_reads, c_writes, c_failed_writes;
extern int64_t c_ns_read, c_tt;

int get_json_bandwidth(char *buf, int len) {
    int ptr = 0;
    std::lock_guard<SMutex> lock(bw_mutex);
    strlcatf(buf, len, ptr, "\
{\n\
\"bw\":%jd,\n\
\"dmx\":%jd,\n\
\"tbw\":%jd,\n\
\"reads\":%u,\n\
\"writes\":%u,\n\
\"fwrites\":%u,\n\
\"ns_read\":%jd,\n\
\"tt\":%jd,\n\
\"buffered\":%jd,\n\
\"dropped\":%jd\n\
}",
             c_bw, c_bw_dmx, c_tbw, c_reads, c_writes, c_failed_writes,
             c_ns_read, c_tt, c_buffered, c_dropped);
    return ptr;
}
