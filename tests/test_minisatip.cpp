/*
 * Copyright (C) 2014-2022 Catalin Toda <catalinii@yahoo.com>,
 *                         Sam Stenvall <neggelandia@gmail.com>,
 *                         et al.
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
#include "adapter.h"
#include "api/variables.h"
#include "ca.h"
#include "minisatip.h"
#include "socketworks.h"
#include "utils/testing.h"
#include "utils/ticks.h"
#include <array>
#include <nlohmann/json.hpp>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <utility>

int test_get_command_line_string() {
    int argc = 4;
    const char *argv[] = {"./minisatip", "-f", "-l", "general,ca"};
    char *actual_command_line = get_command_line_string(argc, argv);
    const char *expected_command_line = "./minisatip -f -l general,ca";

    ASSERT(strcmp(actual_command_line, expected_command_line) == 0,
           "command line string assembly failed");

    free(actual_command_line);

    return 0;
}

int test_satip_xml_template() {
    ASSERT(app_version[0] != '\0', "version should not be empty");
    std::string host = "$http_host$/$tuner_s2$";
    auto *saved_host = std::exchange(opts.http_host, host.data());
    const int saved_tuners = std::exchange(tuner_s2, 3);
    const auto rendered = render_satip_xml(
        "<modelNumber>$version$</modelNumber><host>$http_host$</host>"
        "<cap>DVBS2-$tuner_s2$</cap>");
    opts.http_host = saved_host;
    tuner_s2 = saved_tuners;
    ASSERT(rendered.contains(std::string{"<modelNumber>"} + app_version +
                             "</modelNumber>"),
           "SAT>IP XML should contain the version");
    ASSERT(rendered.contains("<host>" + host + "</host>"),
           "replacement text must be preserved verbatim");
    ASSERT(rendered.contains("<cap>DVBS2-3</cap>"), "SAT>IP tuner count");
    return 0;
}

int test_log_module_mask() {
    struct {
        const char *name;
        unsigned int bit;
    } modules[] = {
        {"general", LOG_GENERAL},
        {"http", LOG_HTTP},
        {"socketworks", LOG_SOCKETWORKS},
        {"stream", LOG_STREAM},
        {"adapter", LOG_ADAPTER},
        {"satipc", LOG_SATIPC},
        {"pmt", LOG_PMT},
        {"tables", LOG_TABLES},
        {"dvbapi", LOG_DVBAPI},
        {"lock", LOG_LOCK},
        {"netceiver", LOG_NETCEIVER},
        {"ca", LOG_DVBCA},
        {"socket", LOG_SOCKET},
        {"utils", LOG_UTILS},
        {"dmx", LOG_DMX},
        {"ssdp", LOG_SSDP},
        {"dvb", LOG_DVB},
        {"ddci", LOG_DDCI},
    };
    unsigned int all = log_module_mask("all");

    for (const auto &m : modules) {
        ASSERT(log_module_mask(m.name) == m.bit,
               "module name enables the wrong log bit");
        ASSERT(all & m.bit, "\"all\" misses a module");
    }
    ASSERT(loglevels[std::size(modules)] == NULL,
           "loglevels has a module this test does not cover");
    ASSERT(log_module_mask("nope") == 0, "unknown module should be 0");
    return 0;
}

int test_escape_json_string() {
    char dest[64];

    // Standard RFC 8259 escapes: quotes, backslash, control chars, DEL.
    char s1[] = "a\"b\\c\n\r\t\b\f\x01\x1f\x7fZ";
    int n = escape_json_string(dest, sizeof(dest), s1, (int)strlen(s1));
    const char *exp1 = "\"a\\\"b\\\\c\\n\\r\\t\\b\\f\\u0001\\u001F\\u007FZ\"";
    ASSERT(strcmp(dest, exp1) == 0, "RFC 8259 escape sequence mismatch");
    ASSERT(n == (int)strlen(exp1), "returned length should match strlen(dest)");

    // sl > dl must not overflow dest (heap-allocated so ASan checks bounds).
    char *small = (char *)malloc(8);
    char long_src[] = "\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c";
    int n_small = escape_json_string(small, 8, long_src, (int)strlen(long_src));
    // dl=8 allows at most 5 payload bytes -> 6-byte \u0001 is omitted cleanly.
    ASSERT(strcmp(small, "\"\"") == 0,
           "6-byte escape that does not fit in dl=8 should be omitted cleanly");
    ASSERT(n_small == 2, "empty quoted string has length 2");
    free(small);

    // Exact fit for one \u00XX escape: '"' + 6 + '"' + '\0' = 9 bytes.
    char *fit9 = (char *)malloc(9);
    int n9 = escape_json_string(fit9, 9, long_src, (int)strlen(long_src));
    ASSERT(strcmp(fit9, "\"\\u0001\"") == 0, "exact fit for \\u0001 in dl=9");
    ASSERT(n9 == 8, "returned length for \"\\u0001\" should be 8");
    free(fit9);

    // Boundary truncation on 2-byte escape: dl=5 holds at most 2 payload bytes.
    char *fit5 = (char *)malloc(5);
    char quotes[] = "\"\"";
    int n5 = escape_json_string(fit5, 5, quotes, 2);
    ASSERT(strcmp(fit5, "\"\\\"\"") == 0, "second quote should be omitted");
    ASSERT(n5 == 4, "returned length for \"\\\"\" should be 4");
    free(fit5);

    // Multibyte UTF-8 must not be split on truncation; invalid high byte ->
    // U+FFFD.
    char utf8_src[] = "A\xC3\xBC";
    char utf8_trunc[5];
    escape_json_string(utf8_trunc, 5, utf8_src, 3);
    ASSERT(
        strcmp(utf8_trunc, "\"A\"") == 0,
        "2-byte UTF-8 char that does not fit in remaining 1 byte is omitted");
    char bad_utf8[] = "A\xFFZ";
    escape_json_string(dest, sizeof(dest), bad_utf8, 3);
    ASSERT(strcmp(dest, "\"A\xEF\xBF\xBDZ\"") == 0,
           "invalid UTF-8 byte should be replaced with U+FFFD");

    // dl < 3 returns 0 and NUL-terminates when dl > 0.
    char tiny[2] = {'X', 'Y'};
    ASSERT(escape_json_string(tiny, 2, s1, 3) == 0, "dl=2 should return 0");
    ASSERT(tiny[0] == '\0', "dl=2 should NUL-terminate dest[0]");

    return 0;
}

static std::string captured_http;
static ssize_t capture_http_writev(int fd, const struct iovec *io, int len) {
    (void)fd;
    ssize_t total = 0;
    for (int i = 0; i < len; i++) {
        captured_http.append((const char *)io[i].iov_base, io[i].iov_len);
        total += (ssize_t)io[i].iov_len;
    }
    return total;
}

int test_read_http_state_json() {
    std::array<int, 2> pair{};
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, pair.data()) == 0,
           "socketpair failed");
    const int id =
        sockets_add(pair[0], nullptr, -1, TYPE_HTTP, nullptr, nullptr, nullptr);
    if (id < 0) {
        close(pair[0]);
        close(pair[1]);
        return 1;
    }
    auto *socket = get_sockets(id);
    std::string request = "GET /state.json HTTP/1.0\r\n\r\n";
    socket->buf = reinterpret_cast<std::uint8_t *>(request.data());
    socket->rlen = static_cast<int>(request.size());

    adapter ad{};
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    ad.tp.freq = 11700000;
    ad.adapter_name = "tuner \"A\"\n";
    const int slot = MAX_ADAPTERS - 1;
    auto *saved_adapter = std::exchange(a.back(), &ad);

    constexpr std::size_t stream_id = 11;
    ad.pids[0].pid = 100;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].sid.insert(static_cast<int>(stream_id));
    ad.pids[1].pid = 200;
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[2].pid = 300;
    ad.pids[2].flags = PID_STATE_NEW;
    ad.pids[2].sid.insert(static_cast<int>(stream_id));
    const auto saved_stream_count = streams_pool.size();
    streams client{};
    client.id = static_cast<int>(stream_id);
    client.enabled = true;
    client.do_play = 1;
    client.adapter = slot;
    client.rsock_id = -1;
    client.type = STREAM_RTSP_TCP;
    std::ranges::copy("test client", client.useragent);
    streams_pool.extend_to(stream_id + 1);
    auto *saved_stream = streams_pool.slot(stream_id).exchange(&client);

    std::array<char, 1024> sdp{};
    describe_adapter(static_cast<int>(stream_id), slot, sdp.data(), sdp.size());
    const auto saved_options = opts;
    std::array<char, 64> current{}, running{};
    std::string name(300 * 1024, 'x');
    name += "\xFF";
    opts.name_app = name.data();
    opts.datetime_current = current.data();
    opts.time_running = running.data();
    opts.disable_ssdp = 1;

    captured_http.clear();
    const auto saved_writev = std::exchange(_writev, capture_http_writev);
    read_http(socket);
    _writev = saved_writev;
    opts = saved_options;
    streams_pool.slot(stream_id) = saved_stream;
    streams_pool.shrink_to(saved_stream_count);
    a.back() = saved_adapter;
    sockets_del(id);
    close(pair[1]);

    const std::string_view response = captured_http;
    ASSERT(response.starts_with("HTTP/1.0 200 OK\r\n"), "missing 200 OK");
    const auto separator = response.find("\r\n\r\n");
    ASSERT(separator != std::string_view::npos, "missing header delimiter");
    const auto body = response.substr(separator + 4);
    const auto headers = response.substr(0, separator + 2);
    ASSERT(
        headers.contains("Content-Type: application/json; charset=utf-8\r\n"),
        "missing JSON content type");
    ASSERT(headers.contains("Content-Length: " + std::to_string(body.size()) +
                            "\r\n"),
           "wrong body length");

    const auto state = nlohmann::json::parse(body, nullptr, false);
    ASSERT(state.is_object(), "body must be a complete JSON object");
    const auto &server = state.at("server");
    ASSERT(server.at("version") == app_version, "version value changed");
    name.replace(name.size() - 1, 1, "\uFFFD");
    ASSERT(server.at("name_app") == name,
           "large text or invalid UTF-8 was lost");

    const auto &adapters = state.at("adapters");
    ASSERT(adapters.is_array() && adapters.size() == 1,
           "omit unallocated adapters");
    const auto &tuner = adapters.front();
    ASSERT(tuner.at("id") == slot, "preserve a sparse adapter ID");
    ASSERT(tuner.at("enabled").is_number_integer(), "numeric flag");
    ASSERT(tuner.at("enabled") == 1, "enabled value");
    ASSERT(tuner.at("freq") == 11700, "frequency scale changed");
    ASSERT(tuner.at("name") == ad.adapter_name, "adapter name escaping");
    ASSERT(tuner.at("pids") == "100,200,300", "adapter lists pending PIDs");

    const auto &clients = state.at("streams");
    ASSERT(clients.is_array() && clients.size() == 1,
           "omit unallocated streams");
    const auto &stream = clients.front();
    ASSERT(stream.at("id") == stream_id, "preserve a sparse stream ID");
    ASSERT(stream.at("adapter") == slot, "stream association");
    ASSERT(stream.at("proto") == "RTP/TCP", "stream protocol");
    ASSERT(stream.at("useragent") == "test client", "stream user agent");
    ASSERT(stream.at("pids") == "100", "stream lists only its active PIDs");
    ASSERT(std::string_view{sdp.data()}.ends_with(";pids=100"),
           "RTSP describes the same stream PIDs");
    return 0;
}

int test_read_http_bandwidth_json() {
    std::array<int, 2> pair{};
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, pair.data()) == 0,
           "socketpair failed");
    const int id =
        sockets_add(pair[0], nullptr, -1, TYPE_HTTP, nullptr, nullptr, nullptr);
    if (id < 0) {
        close(pair[0]);
        close(pair[1]);
        return 1;
    }

    auto &counters = bandwidth_counters;
    counters.sent_bytes = 2'053'248;
    counters.dmx_bytes = 8'447;
    counters.total_bytes = 0;
    counters.buffered_bytes = 4'294'967'313;
    counters.dropped_bytes = 4'294'967'314;
    counters.read_time_us = 12'500;
    counters.read_calls = 4;
    counters.write_calls = 4'294'967'295U;
    counters.failed_write_calls = 2;

    extern std::int64_t init_tick;
    getTick();
    const auto saved_tick = init_tick;
    init_tick -= 1500;
    sockets timer{};
    calculate_bw(&timer);
    init_tick = saved_tick;
    const bool interval_drained =
        counters.sent_bytes.load() == 0 && counters.write_calls.load() == 0;

    auto *socket = get_sockets(id);
    std::string request = "POST /bandwidth.json HTTP/1.0\r\n"
                          "Content-Length: 0\r\n\r\n";
    socket->buf = reinterpret_cast<std::uint8_t *>(request.data());
    socket->rlen = static_cast<int>(request.size());

    const auto saved_options = opts;
    std::array<char, 64> current{}, running{};
    opts.datetime_current = current.data();
    opts.time_running = running.data();
    opts.disable_ssdp = 1;

    captured_http.clear();
    const auto saved_writev = std::exchange(_writev, capture_http_writev);
    read_http(socket);
    _writev = saved_writev;
    opts = saved_options;
    sockets_del(id);
    close(pair[1]);

    const std::string_view response = captured_http;
    ASSERT(response.starts_with("HTTP/1.0 200 OK\r\n"), "missing 200 OK");
    const auto separator = response.find("\r\n\r\n");
    ASSERT(separator != std::string_view::npos, "missing header delimiter");
    const auto body = response.substr(separator + 4);
    const auto headers = response.substr(0, separator + 2);
    ASSERT(
        headers.contains("Content-Type: application/json; charset=utf-8\r\n"),
        "missing JSON content type");
    ASSERT(headers.contains("Content-Length: " + std::to_string(body.size()) +
                            "\r\n"),
           "wrong body length");

    const nlohmann::json expected{{"bw", 2005},
                                  {"dmx", 8},
                                  {"tbw", 2},
                                  {"reads", 4},
                                  {"writes", 4'294'967'295U},
                                  {"fwrites", 2},
                                  {"ns_read", 3125},
                                  {"tt", 12},
                                  {"buffered", 4'294'967'313},
                                  {"dropped", 4'294'967'314}};
    ASSERT(nlohmann::json::parse(body, nullptr, false) == expected,
           "bandwidth fields, units, or precision changed");
    ASSERT(interval_drained,
           "interval counters should be drained after sampling");
    return 0;
}

int test_read_http_mmi_json() {
    ca_clear_mmi_messages();
    char dt_buf[64] = {};
    char tr_buf[64] = {};
    opts.datetime_current = dt_buf;
    opts.time_running = tr_buf;
    opts.disable_ssdp = 1;

    int sp[2];
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair failed");
    int id = sockets_add(sp[0], NULL, -1, TYPE_HTTP, NULL, NULL, NULL);
    ASSERT(id >= 0, "sockets_add failed");
    sockets *s = get_sockets(id);
    ASSERT(s != NULL, "get_sockets returned NULL");

    char req[] = "GET /mmi.json HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    s->buf = (unsigned char *)req;
    s->rlen = static_cast<int>(strlen(req));
    mywritev saved = _writev;
    captured_http.clear();
    _writev = capture_http_writev;
    read_http(s);
    _writev = saved;
    sockets_del(id);
    close(sp[1]);

    ASSERT(captured_http.find("HTTP/1.0 200 OK\r\n") != std::string::npos,
           "missing 200 OK status on /mmi.json");
    ASSERT(captured_http.find(
               "Content-Type: application/json; charset=utf-8\r\n") !=
               std::string::npos,
           "missing JSON Content-Type header on /mmi.json");
    ASSERT(captured_http.find("X-Content-Type-Options: nosniff\r\n") !=
               std::string::npos,
           "missing X-Content-Type-Options: nosniff header on /mmi.json");
    ASSERT(captured_http.find("Access-Control-Allow-Origin: *\r\n") !=
               std::string::npos,
           "missing CORS header on /mmi.json");
    ASSERT(
        captured_http.find("\r\n\r\n{\n\"last_changed\":0,\n\"last_seq\":0,\n"
                           "\"messages\":[]\n}\n") != std::string::npos,
        "missing expected JSON body on /mmi.json");
    return 0;
}

int test_incomplete_and_invalid_requests() {
    for (auto read_request : {read_http, read_rtsp}) {
        sockets s{};
        s.sid = -1;
        char partial[] = "POST / HTTP/1.0\r\nContent-Length: 4\r\n\r\nabc";
        s.buf = reinterpret_cast<uint8_t *>(partial);
        s.rlen = sizeof(partial) - 1;
        read_request(&s);
        ASSERT(!s.force_close && (s.flags & 1), "keep a partial request");
        ASSERT_EQUAL(s.rlen, sizeof(partial) - 1, "keep all received bytes");
        ASSERT(!memcmp(s.buf, partial, sizeof(partial)),
               "preserve the request");

        char invalid[] = "POST / HTTP/1.0\r\nContent-Length: bad\r\n\r\n";
        memcpy(s.buf, invalid, sizeof(invalid));
        s.rlen = sizeof(invalid) - 1;
        read_request(&s);
        ASSERT(s.force_close && s.rlen == 0,
               "discard invalid framing and close");
    }
    return 0;
}

int main() {
    TEST_FUNC(test_get_command_line_string(), "test get_command_line_string()");
    TEST_FUNC(test_log_module_mask(), "test -l/-v module name to log bit");
    TEST_FUNC(test_satip_xml_template(), "test SAT>IP XML expansion");
    TEST_FUNC(test_escape_json_string(), "test escape_json_string()");
    TEST_FUNC(test_incomplete_and_invalid_requests(), "test request framing");
    TEST_FUNC(test_read_http_state_json(), "test GET /state.json");
    TEST_FUNC(test_read_http_mmi_json(), "test GET /mmi.json via read_http()");
    TEST_FUNC(test_read_http_bandwidth_json(), "test POST /bandwidth.json");

    return 0;
}
