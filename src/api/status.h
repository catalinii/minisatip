#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <string>
#include <vector>

struct AdapterStatus {
    int id{}, enabled{}, type{}, disabled{};
    int pos{}, freq{}, sr{}, bw{8000}, pol{}, sys{}, mtype{}, gi{};
    int stream{-1}, fe{}, t2id{}, c2tft{}, plp{-1}, plsc{-1}, sm{};
    int strength{}, snr{}, db{}, ber{}, ccerr{}, ccerr2{}, decerr{};
    int master{}, sidcount{}, phyad{}, phyfd{}, satip_transport_type{};
    std::string name, allsys, pids, channel, pmt, satip;
};

struct StreamStatus {
    int id{}, enabled{}, play{}, adapter{}, rport{}, overflow{}, buffered{};
    std::string useragent, rhost, proto, pids;
};

struct KeyStatus {
    int id{}, enabled{}, hops{}, ecmtime{}, pmt{}, caid{}, info_pid{},
        adapter{};
    std::string ecmpids, cardsystem, reader, from, protocol, channel;
};

struct CaStatus {
    int id{}, enabled{}, state{};
    std::string caids, ci_name;
};

struct TunerStatus {
    int s2{}, t2{}, c2{}, t{}, c{}, ac{}, at{};
};

TunerStatus collect_tuner_status();
std::vector<AdapterStatus> collect_adapter_status();
std::vector<StreamStatus> collect_stream_status();
std::vector<KeyStatus> collect_key_status();
std::vector<CaStatus> collect_ca_status();
std::string get_json_state();

template <typename Char, std::size_t N>
std::string status_text(const Char (&text)[N]) {
    return {std::begin(text), std::ranges::find(text, Char{})};
}
