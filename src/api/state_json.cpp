#include "minisatip.h"
#include "status.h"

#include <nlohmann/json.hpp>

namespace {
struct ServerStatus {
    int has_pmt{}, bootid{}, deviceid{}, http_port{}, run_user{}, run_pid{};
    std::string name_app, http_host, uuid, rtsp_host, datetime_compile;
    std::string datetime_start, datetime_current, time_running, version,
        command_line;
};

std::string copy_option(const char *value) { return value ? value : ""; }

ServerStatus collect_server_status() {
#ifdef DISABLE_PMT
    constexpr int has_pmt = 0;
#else
    constexpr int has_pmt = 1;
#endif
    // Keep the status command line bounded to its previous exposure.
    constexpr std::size_t max_command_line_bytes = 1022;
    const std::string_view command_line =
        opts.command_line ? opts.command_line : "";
    return {.has_pmt = has_pmt,
            .bootid = opts.bootid,
            .deviceid = opts.device_id,
            .http_port = opts.http_port,
            .run_user = opts.run_user,
            .run_pid = opts.run_pid,
            .name_app = copy_option(opts.name_app),
            .http_host = copy_option(opts.http_host),
            .uuid = status_text(opts.uuid),
            .rtsp_host = copy_option(opts.rtsp_host),
            .datetime_compile = copy_option(opts.datetime_compile),
            .datetime_start = copy_option(opts.datetime_start),
            .datetime_current = copy_option(opts.datetime_current),
            .time_running = copy_option(opts.time_running),
            .version = app_version,
            .command_line =
                std::string(command_line.substr(0, max_command_line_bytes))};
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(
    ServerStatus, has_pmt, bootid, deviceid, http_port, run_user, run_pid,
    name_app, http_host, uuid, rtsp_host, datetime_compile, datetime_start,
    datetime_current, time_running, version, command_line)
} // namespace

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(
    AdapterStatus, id, enabled, type, disabled, pos, freq, sr, bw, pol, sys,
    mtype, gi, stream, fe, t2id, c2tft, plp, plsc, sm, strength, snr, db, ber,
    ccerr, ccerr2, decerr, master, sidcount, phyad, phyfd, satip_transport_type,
    name, allsys, pids, channel, pmt, satip)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(StreamStatus, id, enabled,
                                                  play, adapter, rport,
                                                  overflow, buffered, useragent,
                                                  rhost, proto, pids)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(KeyStatus, id, enabled, hops,
                                                  ecmtime, pmt, caid, info_pid,
                                                  adapter, ecmpids, cardsystem,
                                                  reader, from, protocol,
                                                  channel)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(CaStatus, id, enabled, state,
                                                  caids, ci_name)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(TunerStatus, s2, t2, c2, t, c,
                                                  ac, at)

std::string get_json_state() {
    using nlohmann::json;
    json state{{"server", collect_server_status()},
               {"tuners", collect_tuner_status()},
               {"adapters", collect_adapter_status()},
               {"streams", collect_stream_status()},
               {"keys", json::array()},
               {"ca_devices", json::array()}};
#ifndef DISABLE_DVBAPI
    state["keys"] = collect_key_status();
#endif
#ifndef DISABLE_DVBCA
    state["ca_devices"] = collect_ca_status();
#endif
    return state.dump(-1, ' ', false, json::error_handler_t::replace);
}
