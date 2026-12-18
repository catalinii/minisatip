/*
 * Copyright (C) 2014-2023 Catalin Toda <catalinii@yahoo.com> et al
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

#include "opts.h"
#include "utils/dvb/dvb_support.h"
#include "utils/testing.h"
#include <stdio.h>
#include <string.h>

void _reset_dvbapi_opts() {
    opts.pids_all_no_dec = 0;
    opts.dvbapi_offset = 0;
    opts.dvbapi_port = 0;
    memset(opts.dvbapi_host, 0, sizeof(opts.dvbapi_host));
}

void _parse_dvbapi_opt(const char *arg) {
    LOG("Parsing \"%s\"", arg);
    _reset_dvbapi_opts();
    parse_dvbapi_opt(arg, &opts);
}

int test_parse_dvbapi_opt() {
    // Socket
    _parse_dvbapi_opt("/tmp/camd.socket");
    ASSERT(opts.pids_all_no_dec == 0, "opts.pids_all_no_dec != 0");
    ASSERT(opts.dvbapi_offset == 0, "opts.dvbapi_offset != 0");
    ASSERT(opts.dvbapi_port == 9000, "opts.dvbapi_port != 9000");
    ASSERT(strcmp(opts.dvbapi_host, "/tmp/camd.socket") == 0,
           "opts.dvbapi_host != \"/tmp/camd.socket\"");

    // Socket with offset or port doesn't make sense, so skip checking those

    // Offset without a host
    _parse_dvbapi_opt(",1");
    ASSERT(opts.dvbapi_offset == 1, "opts.dvbapi_offset != 1");

    // Host
    _parse_dvbapi_opt("192.168.1.100");
    ASSERT(opts.pids_all_no_dec == 0, "opts.pids_all_no_dec != 0");
    ASSERT(opts.dvbapi_offset == 0, "opts.dvbapi_offset != 0");
    ASSERT(opts.dvbapi_port == 9000, "opts.dvbapi_port != 9000");
    ASSERT(strcmp(opts.dvbapi_host, "192.168.1.100") == 0,
           "opts.dvbapi_host != \"192.168.1.100\"");

    // Host with pids_all_no_dec
    _parse_dvbapi_opt("~192.168.1.100");
    ASSERT(opts.pids_all_no_dec == 1, "opts.pids_all_no_dec != 1");
    ASSERT(opts.dvbapi_offset == 0, "opts.dvbapi_offset != 0");
    ASSERT(opts.dvbapi_port == 9000, "opts.dvbapi_port != 9000");
    ASSERT(strcmp(opts.dvbapi_host, "192.168.1.100") == 0,
           "opts.dvbapi_host != \"192.168.1.100\"");

    // Host with port
    _parse_dvbapi_opt("192.168.1.100:9001");
    ASSERT(opts.pids_all_no_dec == 0, "opts.pids_all_no_dec != 0");
    ASSERT(opts.dvbapi_offset == 0, "opts.dvbapi_offset != 0");
    ASSERT(opts.dvbapi_port == 9001, "opts.dvbapi_port != 9001");
    ASSERT(strcmp(opts.dvbapi_host, "192.168.1.100") == 0,
           "opts.dvbapi_host != \"192.168.1.100\"");

    // Host with port and offset
    _parse_dvbapi_opt("192.168.1.100:9001,1");
    ASSERT(opts.pids_all_no_dec == 0, "opts.pids_all_no_dec != 0");
    ASSERT(opts.dvbapi_offset == 1, "opts.dvbapi_offset != 1");
    ASSERT(opts.dvbapi_port == 9001, "opts.dvbapi_port != 9001");
    ASSERT(strcmp(opts.dvbapi_host, "192.168.1.100") == 0,
           "opts.dvbapi_host != \"192.168.1.100\"");

    // Host with port and offset and pids_all_no_dec
    _parse_dvbapi_opt("~192.168.1.100:9001,1");
    ASSERT(opts.pids_all_no_dec == 1, "opts.pids_all_no_dec != 1");
    ASSERT(opts.dvbapi_offset == 1, "opts.dvbapi_offset != 1");
    ASSERT(opts.dvbapi_port == 9001, "opts.dvbapi_port != 9001");
    ASSERT(strcmp(opts.dvbapi_host, "192.168.1.100") == 0,
           "opts.dvbapi_host != \"192.168.1.100\"");

    return 0;
}

int test_parse_sdt_charset_opt() {
    ASSERT(parse_sdt_charset_opt("auto") == DVB_CHARSET_AUTO,
           "auto should select AUTO");
    ASSERT(parse_sdt_charset_opt("latin1") == DVB_CHARSET_LATIN1,
           "latin1 should select LATIN1");
    ASSERT(parse_sdt_charset_opt("iso-8859-1") == DVB_CHARSET_LATIN1,
           "iso-8859-1 should select LATIN1");
    ASSERT(parse_sdt_charset_opt("iso8859-1") == DVB_CHARSET_LATIN1,
           "iso8859-1 should select LATIN1");
    ASSERT(parse_sdt_charset_opt("utf8") == -1, "utf8 should be invalid");
    ASSERT(parse_sdt_charset_opt("") == -1, "empty should be invalid");
    return 0;
}

int test_parse_demux_offset_opt() {
    ASSERT(parse_demux_offset_opt("0") == 0, "0 should be valid");
    ASSERT(parse_demux_offset_opt("7") == 7, "7 should be valid");
    // 99 == MAX_ADAPTERS - 1 (src/adapter.h)
    ASSERT(parse_demux_offset_opt("99") == 99, "MAX_ADAPTERS-1 should be valid");
    ASSERT(parse_demux_offset_opt("100") == -1, "MAX_ADAPTERS should be invalid");
    ASSERT(parse_demux_offset_opt("-1") == -1, "negative should be invalid");
    ASSERT(parse_demux_offset_opt("") == -1, "empty should be invalid");
    ASSERT(parse_demux_offset_opt(nullptr) == -1, "nullptr should be invalid");
    ASSERT(parse_demux_offset_opt("abc") == -1, "non-numeric should be invalid");
    ASSERT(parse_demux_offset_opt("7x") == -1, "trailing chars should be invalid");
    ASSERT(parse_demux_offset_opt("99999999999999999999") == -1,
           "overflow should be invalid");
    return 0;
}

int main() {
    opts.log = 255;
    strcpy(thread_info[thread_index].thread_name, "test_opts");
    TEST_FUNC(test_parse_dvbapi_opt(), "parse_dvbapi_offset() failed");
    TEST_FUNC(test_parse_sdt_charset_opt(), "parse_sdt_charset_opt() failed");
    TEST_FUNC(test_parse_demux_offset_opt(), "parse_demux_offset_opt() failed");
    return 0;
}
