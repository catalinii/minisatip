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
#include "symbols.h"

#include <utility>
#include <vector>

StateValue StateGroup::read_field(int index, std::size_t column) const {
    std::vector<StateValue> values(fields.size());
    read_row(index, values);
    return std::move(values.at(column));
}

std::span<const StateGroup> state_groups() {
    static const StateGroup groups[] = {
        adapter_status, tuner_status, stream_status, server_status,
#ifndef DISABLE_DVBCA
        ca_status,
#endif
#ifndef DISABLE_DVBAPI
        dvbapi_status,
#endif
    };
    return groups;
}
