#include "state_json.h"
#include "adapter.h"
#include "ca.h"
#include "dvbapi.h"
#include "minisatip.h"
#include "pmt.h"
#include "satipc.h"
#include "stream.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <iterator>
#include <mutex>
#include <nlohmann/json.hpp>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using nlohmann::json;

std::string_view text(const char *value) { return value ? value : ""; }

template <typename Char, std::size_t N>
std::string bounded_text(const Char (&value)[N]) {
    return {std::begin(value), std::ranges::find(value, Char{})};
}

void append_item(std::string &list, std::string_view item) {
    if (!list.empty())
        list += ',';
    list += item;
}

json server_json() {
#ifdef DISABLE_PMT
    constexpr int has_pmt = 0;
#else
    constexpr int has_pmt = 1;
#endif
    // Keep the status command line bounded to its previous exposure.
    constexpr std::size_t max_command_line_bytes = 1022;
    return {{"has_pmt", has_pmt},
            {"bootid", opts.bootid},
            {"deviceid", opts.device_id},
            {"http_port", opts.http_port},
            {"run_user", opts.run_user},
            {"run_pid", opts.run_pid},
            {"name_app", text(opts.name_app)},
            {"http_host", text(opts.http_host)},
            {"uuid", bounded_text(opts.uuid)},
            {"rtsp_host", text(opts.rtsp_host)},
            {"datetime_compile", text(opts.datetime_compile)},
            {"datetime_start", text(opts.datetime_start)},
            {"datetime_current", text(opts.datetime_current)},
            {"time_running", text(opts.time_running)},
            {"version", text(app_version)},
            {"command_line",
             text(opts.command_line).substr(0, max_command_line_bytes)}};
}

json adapter_json(int id, const adapter &ad) {
    const auto enabled = ad.enabled.load();
    const auto disabled = is_adapter_disabled(id);
    static const transponder untuned{};
    const auto &tp = enabled ? ad.tp : untuned;

    const int frontend = tp.fe.value_or(0);
    const auto matched = frontend > 0 ? std::ranges::find(fe_map, frontend - 1)
                                      : std::end(fe_map);
    const int fe = frontend == 0 ? 0
                   : matched == std::end(fe_map)
                       ? -1
                       : static_cast<int>(matched - std::begin(fe_map)) + 1;

    std::int64_t ccerr = 0, ccerr2 = 0, decerr = 0;
    std::string systems, channels, pmt_ids;
    if (enabled) {
        for (const auto &pid : ad.pids) {
            if (pid.flags == PID_STATE_ACTIVE) {
                ccerr += pid.cc_err;
                ccerr2 += pid.cc_err2;
                decerr += pid.dec_err;
            }
        }
        for (const auto system : ad.sys) {
            if (const auto name = fe_delsys_map.reverse_lookup(system);
                system != SYS_UNDEFINED && !name.empty())
                append_item(systems, name);
        }

#ifndef DISABLE_PMT
        const auto count = std::clamp(
            ad.active_pmts, 0, static_cast<int>(std::size(ad.active_pmt)));
        for (int pmt_id :
             std::span{ad.active_pmt}.first(static_cast<std::size_t>(count))) {
            if (const auto *pmt = get_pmt(pmt_id);
                pmt && pmt->state == PMT_RUNNING) {
                if (pmt->name[0])
                    append_item(channels, bounded_text(pmt->name));
                append_item(pmt_ids, std::to_string(pmt->pid));
            }
        }
#endif
    }

    std::string satip_host;
    int transport = 0;
#ifndef DISABLE_SATIPCLIENT
    if (const auto *server = satip[id]) {
        satip_host = bounded_text(server->sip);
        transport = server->transport_type;
    }
#endif

    return {{"id", id},
            {"enabled", enabled},
            {"type", ad.type},
            {"disabled", disabled},
            {"name",
             disabled ? std::string_view{} : std::string_view{ad.adapter_name}},
            {"pos", tp.diseqc.value_or(0)},
            {"freq", tp.freq.value_or(0) / 1000},
            {"sr", tp.sr.value_or(0) / 1000},
            {"bw", tp.bw.value_or(8000000) / 1000},
            {"pol", tp.pol.value_or(0)},
            {"sys", tp.sys.value_or(SYS_UNDEFINED)},
            {"mtype", tp.mtype.value_or(QAM_AUTO)},
            {"gi", tp.gi.value_or(GUARD_INTERVAL_AUTO)},
            {"stream", tp.plp_isi.value_or(-1)},
            {"fe", fe},
            {"t2id", tp.t2id.value_or(0)},
            {"c2tft", tp.c2tft.value_or(0)},
            {"plp", tp.ds.value_or(-1)},
            {"plsc", tp.pls_code.value_or(-1)},
            {"sm", tp.sm.value_or(0)},
            {"strength", ad.strength},
            {"snr", ad.snr},
            {"db", ad.db},
            {"ber", ad.ber},
            {"ccerr", ccerr},
            {"ccerr2", ccerr2},
            {"decerr", decerr},
            {"master", ad.master_sid},
            {"sidcount", ad.sid_cnt},
            {"phyad", ad.pa},
            {"phyfd", ad.fn},
            {"satip_transport_type", transport},
            {"allsys", std::move(systems)},
            {"pids", get_adapter_pids(ad)},
            {"channel", std::move(channels)},
            {"pmt", std::move(pmt_ids)},
            {"satip", std::move(satip_host)}};
}

std::string_view stream_protocol(int type) {
    switch (type) {
    case STREAM_HTTP:
        return "HTTP";
    case STREAM_RTSP_UDP:
        return "RTP/UDP";
    case STREAM_RTSP_TCP:
        return "RTP/TCP";
    case STREAM_RTSP_SRT:
        return "SRT";
    default:
        return "unkown";
    }
}

json stream_json(int id, const streams &slot) {
    const bool enabled = slot.enabled.load();
    const auto address = enabled ? slot.sa : USockAddr{};
    std::array<char, INET6_ADDRSTRLEN> host{};
    if (enabled)
        get_sockaddr_host(address, host.data(),
                          static_cast<socklen_t>(host.size()));
    auto *socket = enabled ? get_sockets(slot.rsock_id) : nullptr;

    return {
        {"id", id},
        {"enabled", static_cast<int>(enabled)},
        {"play", slot.do_play},
        {"adapter", slot.adapter.load()},
        {"useragent", bounded_text(slot.useragent)},
        {"rhost", host.data()},
        {"rport", enabled ? get_sockaddr_port(address) : 0},
        {"proto", enabled ? stream_protocol(slot.type) : std::string_view{}},
        {"pids", get_stream_pids(id, slot)},
        {"overflow", socket    ? socket->overflow
                     : enabled ? -1
                               : 0},
        {"buffered", socket ? queued_bytes(socket) : 0}};
}

#ifndef DISABLE_DVBAPI
// A filter ID marks a live ECM PID. Freed slots can retain old PID values.
std::string ecm_pids(const SKey &key) {
    std::vector<int> pids;
    for (int slot : std::views::iota(0, MAX_KEY_FILTERS)) {
        if (key.filter_id[slot] < 0)
            continue;
        const int pid = key.pid[slot];
        if (pid >= 0 && std::ranges::find(pids, pid) == pids.end())
            pids.push_back(pid);
    }
    return iterable_to_string(pids, ",");
}

json key_json(int id, SKey &key) {
    json result;
    int pmt_id = -1;
    {
        std::lock_guard<SMutex> lock(key.mutex);
        const bool enabled = key.enabled.load();
        if (enabled)
            pmt_id = key.pmt_id;
        result = {{"id", id},
                  {"enabled", static_cast<int>(enabled)},
                  {"hops", key.hops},
                  {"ecmtime", key.ecmtime},
                  {"pmt", key.pmt_pid},
                  {"caid", enabled ? key.caid : 0},
                  {"info_pid", enabled ? key.info_pid : 0},
                  {"adapter", key.adapter},
                  {"ecmpids", ecm_pids(key)},
                  {"cardsystem", bounded_text(key.cardsystem)},
                  {"reader", bounded_text(key.reader)},
                  {"from", bounded_text(key.from)},
                  {"protocol", bounded_text(key.protocol)}};
    }

    std::string channel;
    if (auto *pmt = get_pmt(pmt_id)) {
        std::lock_guard<SMutex> lock(pmt->mutex);
        if (pmt->enabled) {
            const auto name = bounded_text(pmt->name);
            channel = std::format("{} (SID {})",
                                  name.empty() ? "unknown" : name, pmt->sid);
        }
    }
    result["channel"] = std::move(channel);
    return result;
}
#endif

#ifndef DISABLE_DVBCA
json ca_json(int id, const ca_device_t &device) {
    std::string caids;
    const auto count =
        std::min<std::size_t>(device.caids, std::size(device.caid));
    for (const auto caid : std::span{device.caid}.first(count)) {
        if (!caids.empty())
            caids += ", ";
        std::format_to(std::back_inserter(caids), "{:04X}", caid);
    }
    return {{"id", id},
            {"enabled", device.enabled},
            {"state", device.state},
            {"caids", std::move(caids)},
            {"ci_name", bounded_text(device.ci_name)}};
}
#endif
} // namespace

std::string get_json_state() {
    json adapters = json::array();
    json stream_records = json::array();
    json keys_json = json::array();
    json devices = json::array();

    for (int id : std::views::iota(0, MAX_ADAPTERS)) {
        if (const auto *ad = get_adapter_slot(id))
            adapters.push_back(adapter_json(id, *ad));
#ifndef DISABLE_DVBCA
        if (const auto *device = ca_devices[id])
            devices.push_back(ca_json(id, *device));
#endif
    }
    for (int id : std::views::iota(0, MAX_STREAMS)) {
        if (const auto *slot = streams_pool[static_cast<std::size_t>(id)])
            stream_records.push_back(stream_json(id, *slot));
    }
#ifndef DISABLE_DVBAPI
    for (int id : std::views::iota(0, MAX_KEYS)) {
        if (auto *key = keys[static_cast<std::size_t>(id)])
            keys_json.push_back(key_json(id, *key));
    }
#endif

    json state{{"server", server_json()},
               {"tuners",
                {{"s2", tuner_s2},
                 {"t2", tuner_t2},
                 {"c2", tuner_c2},
                 {"t", tuner_t},
                 {"c", tuner_c},
                 {"ac", tuner_ac},
                 {"at", tuner_at}}},
               {"adapters", std::move(adapters)},
               {"streams", std::move(stream_records)},
               {"keys", std::move(keys_json)},
               {"ca_devices", std::move(devices)}};
    return state.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string get_json_bandwidth() {
    constexpr auto order = std::memory_order_relaxed;
    json state;
    {
        std::lock_guard lock(bandwidth_sample_mutex);
        const auto reads = bandwidth_sample.reads.load(order);
        const auto read_time = bandwidth_sample.read_time_us.load(order);
        state = {{"bw", bandwidth_sample.sent_bytes.load(order) / 1024},
                 {"dmx", bandwidth_sample.dmx_bytes.load(order) / 1024},
                 {"tbw", bandwidth_sample.total_bytes.load(order) /
                             bandwidth_total_divisor},
                 {"reads", reads},
                 {"writes", bandwidth_sample.writes.load(order)},
                 {"fwrites", bandwidth_sample.failed_writes.load(order)},
                 {"ns_read", read_time / std::max(reads, 1U)},
                 {"tt", read_time / 1000},
                 {"buffered", bandwidth_sample.buffered_bytes.load(order)},
                 {"dropped", bandwidth_sample.dropped_bytes.load(order)}};
    }
    return state.dump();
}
