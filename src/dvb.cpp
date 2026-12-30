/*
 * Copyright (C) 2014-2020 Catalin Toda <catalinii@yahoo.com>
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

#include "dvb.h"
#include "adapter.h"
#include "minisatip.h"
#include "pmt.h"
#include "utils.h"
#include "utils/ticks.h"
#include <algorithm>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_LOG LOG_DVB

#define DEV_FRONTEND "/dev/dvb/adapter%d/frontend%d"
#define DEV_DEMUX "/dev/dvb/adapter%d/demux%d"
#define DEV_DVR "/dev/dvb/adapter%d/dvr%d"
#define DEV_SEC "/dev/dvb/adapter%d/sec%d"

#ifndef DMX_SET_SOURCE
/**
 * DMX_SET_SOURCE and dmx_source enum removed on 4.14 kernel
 * From Github.com/OpenPLI/enigma2 commit 7996dbb
 **/
enum dmx_source {
    DMX_SOURCE_FRONT0 = 0,
    DMX_SOURCE_FRONT1,
    DMX_SOURCE_FRONT2,
    DMX_SOURCE_FRONT3,
    DMX_SOURCE_DVR0 = 16,
    DMX_SOURCE_DVR1,
    DMX_SOURCE_DVR2,
    DMX_SOURCE_DVR3
};
#define DMX_SET_SOURCE _IOW('o', 49, enum dmx_source)
#endif

#ifndef ROLLOFF_15
#define ROLLOFF_15 ((fe_rolloff_t)4)
#endif
#ifndef ROLLOFF_10
#define ROLLOFF_10 ((fe_rolloff_t)5)
#endif
#ifndef ROLLOFF_5
#define ROLLOFF_5 ((fe_rolloff_t)6)
#endif

#ifndef APSK_64
#define APSK_64 ((fe_modulation_t)14)
#endif
#ifndef APSK_128
#define APSK_128 ((fe_modulation_t)15)
#endif
#ifndef APSK_256
#define APSK_256 ((fe_modulation_t)16)
#endif

#ifndef FEC_1_4
#define FEC_1_4 ((fe_code_rate_t)13)
#endif
#ifndef FEC_1_3
#define FEC_1_3 ((fe_code_rate_t)14)
#endif

extern const EnumMap<fe_delivery_system_t>
    fe_delsys_map({{"undefined", SYS_UNDEFINED},
                   {"dvbc", SYS_DVBC_ANNEX_A},
                   {"dvbcb", SYS_DVBC_ANNEX_B},
                   {"dvbt", SYS_DVBT},
                   {"dss", SYS_DSS},
                   {"dvbs", SYS_DVBS},
                   {"dvbs2", SYS_DVBS2},
                   {"dvbh", SYS_DVBH},
                   {"isdbt", SYS_ISDBT},
                   {"isdbs", SYS_ISDBS},
                   {"isdbc", SYS_ISDBC},
                   {"atsc", SYS_ATSC},
                   {"atscmh", SYS_ATSCMH},
                   {"dmbth", SYS_DMBTH},
                   {"cmmb", SYS_CMMB},
                   {"dab", SYS_DAB},
                   {"dvbt2", (fe_delivery_system_t)SYS_DVBT2},
                   {"turbo", SYS_TURBO},
                   {"dvbcc", SYS_DVBC_ANNEX_C},
                   {"dvbc2", (fe_delivery_system_t)SYS_DVBC2}});

extern const EnumMap<int>
    fe_pol_map({{"none", 0}, {"v", 1}, {"h", 2}, {"r", 3}, {"l", 4}});

extern const EnumMap<fe_rolloff_t> fe_rolloff_map({{"0.35", ROLLOFF_35},
                                                   {"0.20", ROLLOFF_20},
                                                   {"0.25", ROLLOFF_25},
                                                   {" ", ROLLOFF_AUTO},
                                                   {"0.15", ROLLOFF_15},
                                                   {"0.10", ROLLOFF_10},
                                                   {"0.05", ROLLOFF_5}});

extern const EnumMap<fe_modulation_t>
    fe_modulation_map({{"qpsk", QPSK},
                       {"16qam", QAM_16},
                       {"32qam", QAM_32},
                       {"64qam", QAM_64},
                       {"128qam", QAM_128},
                       {"256qam", QAM_256},
                       {" ", QAM_AUTO},
                       {"8vsb", VSB_8},
                       {"16vsb", VSB_16},
                       {"8psk", PSK_8},
                       {"16apsk", APSK_16},
                       {"32apsk", APSK_32},
                       {"dqpsk", DQPSK},
                       {"qam_4_nr", QAM_4_NR},
                       {"64apsk", APSK_64},
                       {"128apsk", APSK_128},
                       {"256apsk", APSK_256}});

extern const EnumMap<fe_code_rate_t> fe_fec_map({{"none", FEC_NONE},
                                                 {"12", FEC_1_2},
                                                 {"23", FEC_2_3},
                                                 {"34", FEC_3_4},
                                                 {"45", FEC_4_5},
                                                 {"56", FEC_5_6},
                                                 {"67", FEC_6_7},
                                                 {"78", FEC_7_8},
                                                 {"89", FEC_8_9},
                                                 {" ", FEC_AUTO},
                                                 {"35", FEC_3_5},
                                                 {"910", FEC_9_10},
                                                 {"25", FEC_2_5},
                                                 {"14", FEC_1_4},
                                                 {"13", FEC_1_3}});

extern const EnumMap<fe_pilot_t>
    fe_pilot_map({{"on", PILOT_ON}, {"off", PILOT_OFF}, {" ", PILOT_AUTO}});

extern const EnumMap<fe_guard_interval_t>
    fe_gi_map({{"132", GUARD_INTERVAL_1_32},
               {"116", GUARD_INTERVAL_1_16},
               {"18", GUARD_INTERVAL_1_8},
               {"14", GUARD_INTERVAL_1_4},
               {" ", GUARD_INTERVAL_AUTO},
               {"1128", GUARD_INTERVAL_1_128},
               {"19128", GUARD_INTERVAL_19_128},
               {"19256", GUARD_INTERVAL_19_256},
               {"pn420", GUARD_INTERVAL_PN420},
               {"pn595", GUARD_INTERVAL_PN595},
               {"pn945", GUARD_INTERVAL_PN945}});

extern const EnumMap<fe_transmit_mode_t>
    fe_tmode_map({{"2k", TRANSMISSION_MODE_2K},
                  {"8k", TRANSMISSION_MODE_8K},
                  {" ", TRANSMISSION_MODE_AUTO},
                  {"4k", TRANSMISSION_MODE_4K},
                  {"1k", TRANSMISSION_MODE_1K},
                  {"16k", TRANSMISSION_MODE_16K},
                  {"32k", TRANSMISSION_MODE_32K},
                  {"c1", TRANSMISSION_MODE_C1},
                  {"c3780", TRANSMISSION_MODE_C3780}});

extern const EnumMap<fe_pls_mode_t>
    fe_pls_mode_map({{"root", PLS_MODE_ROOT},
                     {"gold", PLS_MODE_GOLD},
                     {"combo", PLS_MODE_COMBO}});

extern const EnumMap<fe_spectral_inversion_t> fe_inversion_map(
    {{"0", INVERSION_OFF}, {"1", INVERSION_ON}, {" ", INVERSION_AUTO}});

#define INVALID_URL(a)                                                         \
    {                                                                          \
        LOG(a);                                                                \
        return 0;                                                              \
    }
char def_pids[100];

uint32_t pls_scrambling_index(transponder *tp) {
    /* convert ROOT code to GOLD code */
    uint32_t g;
    int x;
    for (g = 0, x = 1; g < 0x3ffff; g++) {
        if (tp->pls_code == x)
            return g;
        x = (((x ^ (x >> 7)) & 1) << 17) | (x >> 1);
    }
    return 0x3ffff;
}

static std::vector<int> parse_pids_list(std::string_view val) {
    std::vector<int> res;
    if (val.empty()) {
        return res;
    }
    if (val == "none") {
        return res;
    }
    if (val == "all") {
        res.push_back(8192);
        return res;
    }
    auto pids_split = split(val, ',');
    for (const auto &pid_sv : pids_split) {
        if (pid_sv == "all") {
            res.push_back(8192);
        } else if (pid_sv == "none") {
            // ignore
        } else if (!pid_sv.empty()) {
            int p = parse_int(pid_sv, -1);
            if (p >= 0 && p <= 8192) {
                res.push_back(p);
            }
        }
    }
    return res;
}

int detect_dvb_parameters(std::string_view s, transponder *tp) {
    tp->sys = std::nullopt;
    tp->freq = std::nullopt;
    tp->inversion = std::nullopt;
    tp->hprate = std::nullopt;
    tp->tmode = std::nullopt;
    tp->gi = std::nullopt;
    tp->bw = std::nullopt;
    tp->sm = std::nullopt;
    tp->t2id = std::nullopt;
    tp->fe = std::nullopt;
    tp->ro = std::nullopt;
    tp->mtype = std::nullopt;
    tp->plts = std::nullopt;
    tp->fec = std::nullopt;
    tp->sr = std::nullopt;
    tp->pol = std::nullopt;
    tp->diseqc = std::nullopt;
    tp->c2tft = std::nullopt;
    tp->ds = std::nullopt;
    tp->plp_isi = std::nullopt;
    tp->pls_mode = std::nullopt;
    tp->pls_code = std::nullopt;

    std::string old_pids = iterable_to_string(tp->pids);
    bool pids_specified = false;

    auto qm_pos = s.find('?');
    if (qm_pos == std::string_view::npos)
        LOG_AND_RETURN(0, "no ? found in URL");

    std::string_view query = s.substr(qm_pos + 1);
    if (query.contains("freq=")) {
        tp->clear();
    }

    LOG("detect_dvb_parameters (S)-> %.*s", (int)query.size(), query.data());
    auto arg = split(query, '&');

    for (const auto &token : arg) {
        std::string_view key, val;
        auto eq_pos = token.find('=');
        if (eq_pos != std::string_view::npos) {
            key = token.substr(0, eq_pos);
            val = token.substr(eq_pos + 1);
        } else {
            key = token;
            val = "";
        }

        if (key == "msys")
            tp->sys = fe_delsys_map.lookup(val);
        else if (key == "freq") {
            int f = parse_float(val, 1000);
            tp->freq = f ? std::optional<int>(f) : std::nullopt;
        } else if (key == "pol")
            tp->pol = fe_pol_map.lookup(val);
        else if (key == "sr") {
            int sr = parse_int(val);
            if (sr < 0 || sr > 1000000)
                sr = 0;
            tp->sr = sr * 1000;
        } else if (key == "fe")
            tp->fe = parse_int(val);
        else if (key == "src") {
            int d = parse_int(val);
            tp->diseqc = d ? std::optional<int>(d) : std::nullopt;
        } else if (key == "ro")
            tp->ro = fe_rolloff_map.lookup(val);
        else if (key == "mtype")
            tp->mtype = fe_modulation_map.lookup(val);
        else if (key == "fec")
            tp->fec = fe_fec_map.lookup(val);
        else if (key == "plts")
            tp->plts = fe_pilot_map.lookup(val);
        else if (key == "gi")
            tp->gi = fe_gi_map.lookup(val);
        else if (key == "tmode")
            tp->tmode = fe_tmode_map.lookup(val);
        else if (key == "bw") {
            int bw_val = parse_float(val, 1000000);
            if (bw_val < 0 || bw_val > 100000000)
                bw_val = parse_float(val, 1000);
            if (bw_val < 0 || bw_val > 100000000)
                bw_val = parse_float(val, 1);
            tp->bw = bw_val;
        } else if (key == "specinv")
            tp->inversion = (fe_spectral_inversion_t)parse_int(val);
        else if (key == "c2tft")
            tp->c2tft = parse_int(val);
        else if (key == "ds")
            tp->ds = parse_int(val);
        else if (key == "plp" || key == "isi")
            tp->plp_isi = parse_int(val);
        else if (key == "plsm")
            tp->pls_mode = fe_pls_mode_map.lookup(val);
        else if (key == "plsc")
            tp->pls_code = parse_int(val);
        else if (key == "x_pmt") {
            int parsed = parse_int(val, -1);
            if (parsed >= 0)
                tp->x_pmt = parsed;
            else
                tp->x_pmt = std::nullopt;
        } else if (key == "pids") {
            tp->pids.clear();
            auto parsed = parse_pids_list(val);
            tp->pids.insert(parsed.begin(), parsed.end());
            pids_specified = true;
        } else if (key == "addpids") {
            auto parsed = parse_pids_list(val);
            tp->pids.insert(parsed.begin(), parsed.end());
            pids_specified = true;
        } else if (key == "delpids") {
            auto parsed = parse_pids_list(val);
            for (int pid : parsed) {
                tp->pids.erase(pid);
            }
            pids_specified = true;
        }
    }

    if (pids_specified) {
        LOG("detect_dvb_parameters: PIDs changed: old = %s, new = %s",
            old_pids.c_str(), iterable_to_string(tp->pids).c_str());
    }

    if (tp->pls_mode == PLS_MODE_ROOT)
        tp->pls_code = pls_scrambling_index(tp);

    std::string pids_str = iterable_to_string(tp->pids);
    LOG("detect_dvb_parameters (E) -> src=%d, fe=%d, freq=%d, fec=%d, sr=%d, "
        "pol=%d, ro=%d, msys=%d, mtype=%d, plts=%d, bw=%d, inv=%d, pids=%s "
        "x_pmt=%d",
        tp->diseqc.value_or(0), tp->fe.value_or(0), tp->freq.value_or(0),
        tp->fec.value_or(FEC_AUTO), tp->sr.value_or(0), tp->pol.value_or(0),
        tp->ro.value_or(ROLLOFF_AUTO), tp->sys.value_or(SYS_UNDEFINED),
        tp->mtype.value_or(QAM_AUTO), tp->plts.value_or(PILOT_AUTO),
        tp->bw.value_or(8000000), tp->inversion.value_or(INVERSION_AUTO),
        pids_str.c_str(), tp->x_pmt.value_or(-1));
    return 0;
}

void copy_dvb_parameters(transponder *s, transponder *d) {
    std::string dpids_str = iterable_to_string(d->pids);
    LOG("copy_dvb_param start -> src=%d, fe=%d, freq=%d, fec=%d, sr=%d, "
        "pol=%d, ro=%d, msys=%d, mtype=%d, plts=%d, bw=%d, inv=%d, pids=%s "
        "x_pmt=%d",
        d->diseqc.value_or(0), d->fe.value_or(0), d->freq.value_or(0),
        d->fec.value_or(FEC_AUTO), d->sr.value_or(0), d->pol.value_or(0),
        d->ro.value_or(ROLLOFF_AUTO), d->sys.value_or(SYS_UNDEFINED),
        d->mtype.value_or(QAM_AUTO), d->plts.value_or(PILOT_AUTO),
        d->bw.value_or(8000000), d->inversion.value_or(INVERSION_AUTO),
        dpids_str.c_str(), d->x_pmt.value_or(-1));

    if (s->sys)
        d->sys = s->sys;
    if (s->freq)
        d->freq = s->freq;
    if (s->inversion)
        d->inversion = s->inversion;
    if (s->hprate)
        d->hprate = s->hprate;
    if (s->tmode)
        d->tmode = s->tmode;
    if (s->gi)
        d->gi = s->gi;
    if (s->bw)
        d->bw = s->bw;
    if (s->sm)
        d->sm = s->sm;
    if (s->t2id)
        d->t2id = s->t2id;
    if (s->fe)
        d->fe = s->fe;
    if (s->ro)
        d->ro = s->ro;
    if (s->mtype)
        d->mtype = s->mtype;
    if (s->plts)
        d->plts = s->plts;
    if (s->fec)
        d->fec = s->fec;
    if (s->sr)
        d->sr = s->sr;
    if (s->pol)
        d->pol = s->pol;
    if (s->diseqc)
        d->diseqc = s->diseqc;
    if (s->c2tft)
        d->c2tft = s->c2tft;
    if (s->ds)
        d->ds = s->ds;
    if (s->plp_isi)
        d->plp_isi = s->plp_isi;
    if (s->pls_mode)
        d->pls_mode = s->pls_mode;
    if (s->pls_code)
        d->pls_code = s->pls_code;

    d->pids = s->pids;
    d->x_pmt = s->x_pmt;

    if (d->diseqc.value_or(0) < 1) // force position 1 on the diseqc switch
        d->diseqc = 1;

    if ((d->sys == SYS_DVBS2) && (!d->mtype))
        d->mtype = PSK_8;

    if ((d->sys == SYS_DVBS) && (!d->mtype))
        d->mtype = QPSK;

    std::string d_pids_str = iterable_to_string(d->pids);
    LOG("copy_dvb_parameters -> src=%d, fe=%d, freq=%d, fec=%d sr=%d, pol=%d, "
        "ro=%d, msys=%d, mtype=%d, plts=%d, bw=%d, inv=%d, pids=%s x_pmt=%d",
        d->diseqc.value_or(0), d->fe.value_or(0), d->freq.value_or(0),
        d->fec.value_or(FEC_AUTO), d->sr.value_or(0), d->pol.value_or(0),
        d->ro.value_or(ROLLOFF_AUTO), d->sys.value_or(SYS_UNDEFINED),
        d->mtype.value_or(QAM_AUTO), d->plts.value_or(PILOT_AUTO),
        d->bw.value_or(8000000), d->inversion.value_or(INVERSION_AUTO),
        d_pids_str.c_str(), d->x_pmt.value_or(-1));
}

// This function provides an scale factor for dB to percentage conversion,
// based on the modulation. The top is the standard OK signal value in dB.
float get_db_snr_map(transponder *tp) {
    float db_map;
    float top = 800; // Default factor: 80dB value ==> 100%

    fe_delivery_system_t sys = tp->sys.value_or(SYS_UNDEFINED);
    fe_modulation_t mtype = tp->mtype.value_or(QAM_AUTO);
    fe_code_rate_t fec = tp->fec.value_or(FEC_AUTO);

    switch (sys) {

    case SYS_DVBC_ANNEX_AC:
    case SYS_DVBC_ANNEX_B:
        switch (mtype) {

        case QAM_256:
            top = DVB_C__QAM_256__FEC_NONE;
            break;
        case QAM_64:
            top = DVB_C__QAM_64___FEC_NONE;
            break;

        default:
            top = DVB_C__OTHER;
            LOG("get_db_snr_map -> DVB-C modulation SNR scale not tested!!");
        }
        break;

    case SYS_DVBS:
        switch (mtype) {

        case QPSK:
            switch (fec) {

            case FEC_1_2:
                top = DVB_S__QPSK__FEC_1_2;
                break;
            case FEC_2_3:
                top = DVB_S__QPSK__FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_S__QPSK__FEC_3_4;
                break;
            case FEC_5_6:
                top = DVB_S__QPSK__FEC_5_6;
                break;
            case FEC_7_8:
                top = DVB_S__QPSK__FEC_7_8;
                break;

            case FEC_AUTO:
                top = DVB_S__OTHER;
                break;

            default:
                top = DVB_S__OTHER;
                LOG("get_db_snr_map -> DVB-S modulation SNR scale not "
                    "tested!!");
            }
            break;

        default:
            LOG("get_db_snr_map -> DVB-S modulation SNR scale unkown!!");
        }
        break;

    case SYS_DVBS2:
        switch (mtype) {

        case QPSK:
            switch (fec) {

            case FEC_1_2:
                top = DVB_S2_QPSK__FEC_1_2;
                break;
            case FEC_2_3:
                top = DVB_S2_QPSK__FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_S2_QPSK__FEC_3_4;
                break;
            case FEC_4_5:
                top = DVB_S2_QPSK__FEC_4_5;
                break;
            case FEC_5_6:
                top = DVB_S2_QPSK__FEC_5_6;
                break;
            case FEC_8_9:
                top = DVB_S2_QPSK__FEC_8_9;
                break;
            case FEC_9_10:
                top = DVB_S2_QPSK__FEC_9_10;
                break;

            case FEC_AUTO:
                top = DVB_S2_OTHER;
                break;

            default:
                top = DVB_S2_OTHER;
                LOG("get_db_snr_map -> DVB-S2 modulation SNR scale not "
                    "tested!!");
            }
            break;

        case PSK_8:
            switch (fec) {

            case FEC_1_2:
                top = DVB_S2_PSK_8_FEC_1_2;
                break;
            case FEC_2_3:
                top = DVB_S2_PSK_8_FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_S2_PSK_8_FEC_3_4;
                break;
            case FEC_4_5:
                top = DVB_S2_PSK_8_FEC_4_5;
                break;
            case FEC_5_6:
                top = DVB_S2_PSK_8_FEC_5_6;
                break;
            case FEC_8_9:
                top = DVB_S2_PSK_8_FEC_8_9;
                break;
            case FEC_9_10:
                top = DVB_S2_PSK_8_FEC_9_10;
                break;

            case FEC_AUTO:
                top = DVB_S2_PSK_8_OTHER;
                break;

            default:
                top = DVB_S2_PSK_8_OTHER;
                LOG("get_db_snr_map -> DVB-S2 modulation SNR scale not "
                    "tested!!");
            }
            break;

        default:
            LOG("get_db_snr_map -> DVB-S2 modulation SNR scale unkown!!");
        }
        break;

    case SYS_DVBT:
        switch (mtype) {

        case QPSK:
            switch (fec) {

            case FEC_1_2:
                top = DVB_T__QPSK__FEC_1_2;
                break;
            case FEC_2_3:
                top = DVB_T__QPSK__FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_T__QPSK__FEC_3_4;
                break;
            case FEC_5_6:
                top = DVB_T__QPSK__FEC_5_6;
                break;
            case FEC_7_8:
                top = DVB_T__QPSK__FEC_7_8;
                break;

            default:
                top = DVB_T__QPSK_OTHER;
                LOG("get_db_snr_map -> DVB-T modulation SNR scale not "
                    "tested!!");
            }
            break;

        case QAM_16:
            switch (fec) {

            case FEC_1_2:
                top = DVB_T__QAM16_FEC_1_2;
                break;
            case FEC_2_3:
                top = DVB_T__QAM16_FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_T__QAM16_FEC_3_4;
                break;
            case FEC_5_6:
                top = DVB_T__QAM16_FEC_5_6;
                break;
            case FEC_7_8:
                top = DVB_T__QAM16_FEC_7_8;
                break;

            default:
                top = DVB_T__QAM16_OTHER;
                LOG("get_db_snr_map -> DVB-T modulation SNR scale not "
                    "tested!!");
            }
            break;

        case QAM_64:
            switch (fec) {

            case FEC_1_2:
                top = DVB_T__QAM64_FEC_1_2;
                break;
            case FEC_2_3:
                top = DVB_T__QAM64_FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_T__QAM64_FEC_3_4;
                break;
            case FEC_5_6:
                top = DVB_T__QAM64_FEC_5_6;
                break;
            case FEC_7_8:
                top = DVB_T__QAM64_FEC_7_8;
                break;

            default:
                top = DVB_T__QAM64_OTHER;
                LOG("get_db_snr_map -> DVB-T modulation SNR scale not "
                    "tested!!");
            }
            break;

        default:
            LOG("get_db_snr_map -> DVB-T modulation SNR scale unkown!!");
        }
        break;

    case SYS_DVBT2:
        switch (mtype) {

        case QPSK:
            switch (fec) {

            case FEC_1_2:
                top = DVB_T2_QPSK__FEC_1_2;
                break;
            case FEC_3_5:
                top = DVB_T2_QPSK__FEC_3_5;
                break;
            case FEC_2_3:
                top = DVB_T2_QPSK__FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_T2_QPSK__FEC_3_4;
                break;
            case FEC_4_5:
                top = DVB_T2_QPSK__FEC_4_5;
                break;
            case FEC_5_6:
                top = DVB_T2_QPSK__FEC_5_6;
                break;

            default:
                top = DVB_T2_QPSK_OTHER;
                LOG("get_db_snr_map -> DVB-T2 modulation SNR scale not "
                    "tested!!");
            }
            break;

        case QAM_16:
            switch (fec) {

            case FEC_1_2:
                top = DVB_T2_QAM16_FEC_1_2;
                break;
            case FEC_3_5:
                top = DVB_T2_QAM16_FEC_3_5;
                break;
            case FEC_2_3:
                top = DVB_T2_QAM16_FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_T2_QAM16_FEC_3_4;
                break;
            case FEC_4_5:
                top = DVB_T2_QAM16_FEC_4_5;
                break;
            case FEC_5_6:
                top = DVB_T2_QAM16_FEC_5_6;
                break;

            default:
                top = DVB_T2_QAM16_OTHER;
                LOG("get_db_snr_map -> DVB-T2 modulation SNR scale not "
                    "tested!!");
            }
            break;

        case QAM_64:
            switch (fec) {

            case FEC_1_2:
                top = DVB_T2_QAM64_FEC_1_2;
                break;
            case FEC_3_5:
                top = DVB_T2_QAM64_FEC_3_5;
                break;
            case FEC_2_3:
                top = DVB_T2_QAM64_FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_T2_QAM64_FEC_3_4;
                break;
            case FEC_4_5:
                top = DVB_T2_QAM64_FEC_4_5;
                break;
            case FEC_5_6:
                top = DVB_T2_QAM64_FEC_5_6;
                break;

            default:
                top = DVB_T2_QAM64_OTHER;
                LOG("get_db_snr_map -> DVB-T2 modulation SNR scale not "
                    "tested!!");
            }
            break;

        case QAM_256:
            switch (fec) {

            case FEC_1_2:
                top = DVB_T2_QAM256_FEC_1_2;
                break;
            case FEC_3_5:
                top = DVB_T2_QAM256_FEC_3_5;
                break;
            case FEC_2_3:
                top = DVB_T2_QAM256_FEC_2_3;
                break;
            case FEC_3_4:
                top = DVB_T2_QAM256_FEC_3_4;
                break;
            case FEC_4_5:
                top = DVB_T2_QAM256_FEC_4_5;
                break;
            case FEC_5_6:
                top = DVB_T2_QAM256_FEC_5_6;
                break;

            default:
                top = DVB_T2_QAM256_OTHER;
                LOG("get_db_snr_map -> DVB-T2 modulation SNR scale not "
                    "tested!!");
            }
            break;

        default:
            LOG("get_db_snr_map -> DVB-T2 modulation SNR scale unkown!!");
        }
        break;

    default:
        LOG("get_db_snr_map -> Modulation SNR scale unkown!!");
    }

    db_map = top / 10; // top is dB*10
    LOGM(
        "get_db_snr_map -> src=%d, fe=%d, msys=%d, mtype=%d, fec=%d, db_map=%f",
        tp->diseqc.value_or(0), tp->fe.value_or(0), (int)sys, (int)mtype,
        (int)fec, db_map);

    return db_map;
}

#ifndef DISABLE_LINUXDVB
static std::string dvb_dev_path(int pa, std::string_view kind, int index) {
    return "/dev/dvb/adapter" + std::to_string(pa) + "/" + std::string(kind) +
           std::to_string(index);
}

int dvb_frontend_for_system(const std::vector<dvb_frontend> &frontends,
                            int current, fe_delivery_system_t sys) {
    if (sys == SYS_UNDEFINED)
        return current;
    for (const auto &frontend : frontends)
        if (frontend.number == current &&
            std::ranges::find(frontend.sys, sys) != frontend.sys.end())
            return current;
    for (const auto &frontend : frontends)
        if (std::ranges::find(frontend.sys, sys) != frontend.sys.end())
            return frontend.number;
    return -1;
}

void dvb_merge_frontend_systems(fe_delivery_system_t *systems,
                                const dvb_frontend &frontend) {
    std::span<fe_delivery_system_t, MAX_DELSYS> dest(systems, MAX_DELSYS);
    for (auto sys : frontend.sys) {
        if (sys == SYS_UNDEFINED || std::ranges::find(dest, sys) != dest.end())
            continue;
        auto slot = std::ranges::find(dest, SYS_UNDEFINED);
        if (slot == dest.end()) {
            LOG("Too many delivery systems for shared frontend %d",
                frontend.number);
            continue;
        }
        *slot = sys;
    }
}

using dvb_frontend_probe_fn = void (*)(int aid, adapter *ad,
                                       dvb_frontend &frontend);
using dvb_frontend_open_fn = int (*)(const char *path);

static void dvb_probe_frontend(int aid, adapter *ad, dvb_frontend &frontend) {
    auto path = dvb_dev_path(ad->pa, "frontend", frontend.number);
    int fd = open(path.c_str(), O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        LOG("Cannot probe %s: %s", path.c_str(), strerror(errno));
        return;
    }
    dvb_delsys(aid, fd, frontend.sys.data());
    close(fd);
}

void dvb_probe_shared_frontends(adapter *ad, int aid,
                                dvb_frontend_probe_fn probe = dvb_probe_frontend) {
    if (ad->dvb_frontends.size() < 2)
        return;
    for (auto &frontend : ad->dvb_frontends) {
        if (frontend.sys[0] != SYS_UNDEFINED)
            continue;
        probe(aid, ad, frontend);
        if (!ad->manual_sys)
            dvb_merge_frontend_systems(ad->sys, frontend);
    }
}

static int open_dvb_frontend(const char *path) {
    return open(path, O_RDWR | O_NONBLOCK);
}

static void dvb_close_frontends(adapter *ad) {
    bool fe_stored = false;
    for (auto &frontend : ad->dvb_frontends) {
        if (frontend.fd == ad->fe)
            fe_stored = true;
        if (frontend.fd >= 0)
            close(frontend.fd);
        frontend.fd = -1;
    }
    if (!fe_stored && ad->fe >= 0)
        close(ad->fe);
    ad->fe = -1;
}

int dvb_open_frontends(adapter *ad,
                       dvb_frontend_open_fn open_fe = open_dvb_frontend) {
    ad->fe = -1;
    for (auto &frontend : ad->dvb_frontends) {
        auto path = dvb_dev_path(ad->pa, "frontend", frontend.number);
        frontend.fd = open_fe(path.c_str());
        if (frontend.fd < 0)
            LOG("Cannot open %s: %s", path.c_str(), strerror(errno));
        if (frontend.number == ad->fn)
            ad->fe = frontend.fd;
    }
    if (ad->dvb_frontends.empty()) {
        auto path = dvb_dev_path(ad->pa, "frontend", ad->fn);
        ad->fe = open_fe(path.c_str());
    }
    if (ad->fe < 0) {
        dvb_close_frontends(ad);
        return 1;
    }
    return 0;
}

int dvb_select_frontend(adapter *ad, fe_delivery_system_t sys,
                        dvb_frontend_open_fn open_fe = open_dvb_frontend,
                        dvb_frontend_probe_fn probe = dvb_probe_frontend) {
    if (ad->dvb_frontends.size() < 2)
        return 0;
    if (ad->fe < 0)
        return 0; // not open: dvb_tune fails via its fd_frontend check
    int target =
        dvb_frontend_for_system(ad->dvb_frontends, ad->active_frontend, sys);
    if (target < 0) {
        // Learn from frontends never probed (e.g. busy at open) and retry.
        bool learned = false;
        for (auto &frontend : ad->dvb_frontends) {
            if (frontend.fd >= 0 || frontend.sys[0] != SYS_UNDEFINED)
                continue;
            probe(ad->id, ad, frontend);
            if (frontend.sys[0] == SYS_UNDEFINED)
                continue;
            learned = true;
            if (!ad->manual_sys)
                dvb_merge_frontend_systems(ad->sys, frontend);
        }
        if (learned)
            target = dvb_frontend_for_system(ad->dvb_frontends,
                                             ad->active_frontend, sys);
    }
    if (target < 0) {
        LOG("No frontend on adapter %d reports delivery system %d", ad->pa,
            sys);
        ad->tp.freq = 0;
        return -1;
    }
    if (target == ad->active_frontend)
        return 0;
    dvb_frontend *next = nullptr, *current = nullptr;
    for (auto &frontend : ad->dvb_frontends) {
        if (frontend.number == target)
            next = &frontend;
        if (frontend.number == ad->active_frontend)
            current = &frontend;
    }
    if (next && next->fd >= 0) {
        ad->fe = next->fd;
        ad->active_frontend = target;
        if (ad->dmx_source >= 0) {
            ad->dmx_source = target;
            dvb_set_demux_source(ad);
        }
        LOG("Adapter %d switched to frontend %d", ad->id, target);
        return 0;
    }
    // Fallback for frontends not held open: close current, open target.
    int previous = ad->active_frontend;
    int old_fe = ad->fe;
    close(ad->fe);
    ad->fe = -1;
    if (!current)
        for (auto &frontend : ad->dvb_frontends)
            if (frontend.fd == old_fe)
                current = &frontend;
    if (current)
        current->fd = -1;
    // Closing the frontend drops LNB power; force switch resend on return.
    ad->old_diseqc = -1;
    ad->old_hiband = -1;
    ad->old_pol = -1;
    auto path = dvb_dev_path(ad->pa, "frontend", target);
    ad->fe = open_fe(path.c_str());
    if (ad->fe < 0) {
        LOG("Cannot switch to %s: %s", path.c_str(), strerror(errno));
        ad->tp.freq = 0;
        if (previous >= 0) {
            path = dvb_dev_path(ad->pa, "frontend", previous);
            ad->fe = open_fe(path.c_str());
            if (ad->fe < 0) {
                LOG("Cannot reopen %s: %s", path.c_str(), strerror(errno));
            } else if (current) {
                current->fd = ad->fe;
            }
        }
        if (ad->fe < 0) {
            ad->active_frontend = -1;
            request_adapter_close(ad);
        }
        return -1;
    }
    if (next)
        next->fd = ad->fe;
    ad->active_frontend = target;
    if (ad->dmx_source >= 0) {
        ad->dmx_source = target;
        dvb_set_demux_source(ad);
    }
    LOG("Adapter %d switched to frontend %d", ad->id, target);
    return 0;
}

// based on enigma2 fbc.cpp, setProcData
void set_proc_data(int frontend, const char *name, int val) {
    char filename[100];
    sprintf(filename, "/proc/stb/frontend/%d/%s", frontend, name);
    LOG("setProcData %s -> %d", filename, val);
    FILE *fp = fopen(filename, "w");
    if (fp) {
        fprintf(fp, "%d", val);
        fclose(fp);
    } else {
        LOG("setProcData open failed, %s: %s", filename, strerror(errno));
    }
}

void dvb_set_demux_source(adapter *ad) {
#ifdef DMX_SET_SOURCE
    if (ad->dmx_source >= 0) {
        char buf[255];
        int demux = ad->demux_index();
        sprintf(buf, DEV_DEMUX, ad->pa, demux);
        int dmx = open(buf, O_RDWR | O_NONBLOCK);
        if (dmx <= 0)
            LOG("DMX_SET_SOURCE: Failed opening %s", buf)
        else if (ioctl(dmx, DMX_SET_SOURCE, &ad->dmx_source)) {
            LOG("DMX_SET_SOURCE failed for adapter %d (%s) - %d: %s", ad->id,
                buf, errno, strerror(errno));
        } else
            LOG("Set DMX_SET_SOURCE for adapter %d (%s) to %d", ad->id, buf,
                ad->dmx_source);
        if (dmx >= 0)
            close(dmx);
    }
#endif
}

// Number of active pids currently using the shared demux fd. Used to decide
// whether DMX_SET_PES_FILTER recovery is safe (no live pids to disrupt).
int dvb_demux_shared_pid_count(adapter *ad) {
    int n = 0;
    for (int i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_ACTIVE && ad->pids[i].fd == ad->dvr)
            n++;
    return n;
}

int dvb_open_device(adapter *ad) {
    char buf[100];
    int demux = ad->demux_index();
    int use_demux = opts.use_demux_device == USE_DEMUX ||
                    opts.use_demux_device == USE_PES_FILTERS_AND_DEMUX;
    dvb_probe_shared_frontends(ad, ad->id);
    LOG("trying to open [%d] adapter %d, frontend %d, demux %d", ad->id, ad->pa,
        ad->fn, demux);
    if (dvb_open_frontends(ad)) {
        ad->active_frontend = -1;
        return 1;
    }
    if (use_demux)
        sprintf(buf, DEV_DEMUX, ad->pa, demux);
    else
        sprintf(buf, DEV_DVR, ad->pa, demux);

    ad->dvr =
        open(buf, use_demux ? O_RDWR | O_NONBLOCK : O_RDONLY | O_NONBLOCK);
    if (ad->dvr < 0) {
        sprintf(buf, DEV_FRONTEND, ad->pa, ad->fn);
        LOG("Could not open %s in RW mode (fe: %d, dvr: %d) error %d: %s", buf,
            ad->fe, ad->dvr, errno, strerror(errno));
        dvb_close_frontends(ad);
        ad->dvr = -1;
        ad->active_frontend = -1;
        return 1;
    }
    ad->active_frontend = ad->fn;
    if (ad->dvb_frontends.size() >= 2) {
        for (auto &frontend : ad->dvb_frontends)
            if (frontend.fd >= 0 && frontend.sys[0] == SYS_UNDEFINED) {
                dvb_delsys(ad->id, frontend.fd, frontend.sys.data());
                if (!ad->manual_sys)
                    dvb_merge_frontend_systems(ad->sys, frontend);
            }
        if (ad->dmx_source >= 0)
            ad->dmx_source = ad->fn;
    }
    ad->type = ADAPTER_DVB;
    ad->dmx = -1;
    // Fresh demux fd carries no PES filter: drop any counter left over from
    // a previous session, so the first demux pid uses DMX_SET_PES_FILTER.
    ad->active_demux_pids = 0;
    ad->demux_pes_pid = -1;
    ad->demux_pes_deferred = false;
    LOG("opened DVB adapter %d fe:%d dvr:%d", ad->id, ad->fe, ad->dvr);
    if (ioctl(ad->dvr, DMX_SET_BUFFER_SIZE, opts.dvr_buffer) < 0)
        LOG("couldn't set DVR buffer size error %d: %s", errno, strerror(errno))
    else
        LOG("DVR buffer set to %d bytes", opts.dvr_buffer);

    if (ad->is_fbc) {
        if (ad->master_source >= 0) {
            set_proc_data(ad->fn, "fbc_link", 1);
            set_proc_data(ad->fn, "fbc_connect", ad->master_source);
        } else {
            if (ad->fn > 1)
                LOG("FBC master adapter is recommended to be adapter 0 or 1, "
                    "depending "
                    "on the number of physical inputs");
            set_proc_data(ad->fn, "fbc_link", 0);
            set_proc_data(ad->fn, "fbc_connect", ad->fn);
        }
    }
    dvb_set_demux_source(ad);

    return 0;
}

void diseqc_cmd(int fd, int times, const char *str,
                struct dvb_diseqc_master_cmd *cmd, diseqc *d) {
    int i;
    sleep_msec(d->before_cmd);
    for (i = 0; i < times; i++) {
        if (ioctl(fd, FE_DISEQC_SEND_MASTER_CMD, cmd) == -1)
            LOG("send_diseqc: FE_DISEQC_SEND_MASTER_CMD %s failed for fd %d: "
                "%s",
                str, fd, strerror(errno));
        sleep_msec(i > 0 ? d->after_repeated_cmd : d->after_cmd);
    }
}

int send_diseqc(adapter *ad, int fd, int pos, int pos_change, int pol,
                int hiband, diseqc *d) {
    int committed_no = d->committed_no;
    int uncommitted_no = d->uncommitted_no;
    int uncommitted_first = 0;
    int posu, posc;
    /* DiSEqC 1.0 */
    struct dvb_diseqc_master_cmd cmd = {{0xe0, 0x10, 0x38, 0xf0, 0x00, 0x00},
                                        4};
    /* DiSEqC 1.1 */
    struct dvb_diseqc_master_cmd uncmd = {{0xe0, 0x10, 0x39, 0xf0, 0x00, 0x00},
                                          4};

    if (pos_change && ad->diseqc_multi >= 0 && pos != ad->diseqc_multi) {
        send_diseqc(ad, fd, ad->diseqc_multi, 1, pol, hiband, d);
        pos_change = 1;
    }

    if (uncommitted_no > committed_no)
        uncommitted_first = 1;

    if (committed_no == 0 && uncommitted_no == 0)
        committed_no = 1;
    posu = posc = pos;

    if (uncommitted_no > 0 && committed_no > 0) // Diseqc 1.0 and 1.1 enabled.
    {
        posc = pos % 4;
        posu = pos / 4;
    }

    cmd.msg[1] = d->addr;
    cmd.msg[3] =
        0xf0 | (((posc << 2) & 0x0c) | (hiband ? 1 : 0) | (pol ? 2 : 0));
    uncmd.msg[1] = d->addr;
    uncmd.msg[3] = static_cast<uint8_t>(0xf0 | (posu & 0x0f));

    LOGM("send_diseqc fd %d, pos = %d (c %d u %d), pol = %d, hiband = %d", fd,
         pos, posc, posu, pol, hiband);
    if (ad->wakeup)
        ad->wakeup(ad, fd, pol ? SEC_VOLTAGE_18 : SEC_VOLTAGE_13);

    if (ioctl(fd, FE_SET_TONE, SEC_TONE_OFF) == -1)
        LOG("send_diseqc: FE_SET_TONE failed for fd %d: %s", fd,
            strerror(errno));
    if (ioctl(fd, FE_SET_VOLTAGE, pol ? SEC_VOLTAGE_18 : SEC_VOLTAGE_13) == -1)
        LOG("send_diseqc: FE_SET_VOLTAGE failed for fd %d: %s", fd,
            strerror(errno));

    if (!d->fast || pos_change) {

        if (uncommitted_first)
            diseqc_cmd(fd, uncommitted_no, "uncommitted", &uncmd, d);

        diseqc_cmd(fd, committed_no, "committed", &cmd, d);

        if (!uncommitted_first)
            diseqc_cmd(fd, uncommitted_no, "uncommitted", &uncmd, d);

        sleep_msec(d->after_switch);

        if (ioctl(fd, FE_DISEQC_SEND_BURST,
                  (pos & 1) ? SEC_MINI_B : SEC_MINI_A) == -1)
            LOG("send_diseqc: FE_DISEQC_SEND_BURST failed for fd %d: %s", fd,
                strerror(errno));
    }

    sleep_msec(d->after_burst);

    if (ioctl(fd, FE_SET_TONE, hiband ? SEC_TONE_ON : SEC_TONE_OFF) == -1)
        LOG("send_diseqc: FE_SET_TONE failed for fd %d: %s", fd,
            strerror(errno));

    sleep_msec(d->after_tone);

    return 0;
}

int send_unicable(adapter *ad, int fd, int freq, int pos, int pol, int hiband,
                  diseqc *d) {
    struct dvb_diseqc_master_cmd cmd = {{0xe0, 0x10, 0x5a, 0x00, 0x00}, 5};
    int t;
    int committed_no = d->committed_no;

    t = (freq + d->ufreq + 2) / 4 - 350;

    cmd.msg[1] = d->addr;
    cmd.msg[3] = static_cast<uint8_t>(((t & 0x0300) >> 8) | (d->uslot << 5) |
                                      (pos ? 0x10 : 0) | (hiband ? 4 : 0) |
                                      (pol ? 8 : 0));
    cmd.msg[4] = static_cast<uint8_t>(t & 0xff);

    if (d->pin > 0 && d->pin < 256) {
        cmd.msg_len = 6;
        cmd.msg[2] = 0x5C;
        cmd.msg[5] = static_cast<uint8_t>(d->pin);
    }

    LOGM("send_unicable fd %d, freq %d, ufreq %d, pos = %d, pol = %d, hiband = "
         "%d, slot %d, pin %d, diseqc => %02x %02x %02x %02x %02x",
         fd, freq, d->ufreq, pos, pol, hiband, d->uslot, d->pin, cmd.msg[0],
         cmd.msg[1], cmd.msg[2], cmd.msg[3], cmd.msg[4]);
    if (ad->wakeup)
        ad->wakeup(ad, fd, SEC_VOLTAGE_13);
    if (!ad->tune_time) {
        if (ioctl(fd, FE_SET_VOLTAGE, SEC_VOLTAGE_13) == -1)
            LOG("send_unicable: pre voltage  SEC_VOLTAGE_13 failed for fd %d: "
                "%s",
                fd, strerror(errno));
        if (ioctl(fd, FE_SET_TONE, SEC_TONE_OFF) == -1)
            LOG("send_unicable: FE_SET_TONE failed for fd %d: %s", fd,
                strerror(errno));
        sleep_msec(d->after_tone);
    }
    if (!d->only13v && ioctl(fd, FE_SET_VOLTAGE, SEC_VOLTAGE_18) == -1)
        LOG("send_unicable: FE_SET_VOLTAGE failed for fd %d: %s", fd,
            strerror(errno));
    diseqc_cmd(fd, committed_no, "unicable", &cmd, d);
    if (ioctl(fd, FE_SET_VOLTAGE, SEC_VOLTAGE_13) == -1)
        LOG("send_unicable: FE_SET_VOLTAGE failed for fd %d: %s", fd,
            strerror(errno));

    return d->ufreq * 1000;
}

int send_jess(adapter *ad, int fd, int freq, int pos, int pol, int hiband,
              diseqc *d) {
    struct dvb_diseqc_master_cmd cmd = {{0x70, 0x00, 0x00, 0x00, 0x00}, 4};

    int committed_no = d->committed_no;

    //	int t = (freq / 1000) - 100;
    int t = freq - 100;

    cmd.msg[1] = static_cast<uint8_t>((d->uslot << 3) | ((t >> 8) & 0x07));
    cmd.msg[2] = static_cast<uint8_t>(t & 0xff);
    cmd.msg[3] = static_cast<uint8_t>(((pos & 0x3f) << 2) | (pol ? 2 : 0) |
                                      (hiband ? 1 : 0));
    if (d->pin > 0 && d->pin < 256) {
        cmd.msg_len = 5;
        cmd.msg[0] = 0x71;
        cmd.msg[4] = static_cast<uint8_t>(d->pin);
    }

    LOGM("send_jess fd %d, freq %d, ufreq %d, pos = %d, pol = %d, hiband = %d, "
         "slot %d, pin %d, diseqc => %02x %02x %02x %02x %02x",
         fd, freq, d->ufreq, pos, pol, hiband, d->uslot, d->pin, cmd.msg[0],
         cmd.msg[1], cmd.msg[2], cmd.msg[3], cmd.msg[4]);

    if (ad->wakeup)
        ad->wakeup(ad, fd, SEC_VOLTAGE_13);

    if (!ad->tune_time) {
        if (ioctl(fd, FE_SET_VOLTAGE, SEC_VOLTAGE_13) == -1)
            LOG("send_jess: pre voltage  SEC_VOLTAGE_13 failed for fd %d: %s",
                fd, strerror(errno));
        if (ioctl(fd, FE_SET_TONE, SEC_TONE_OFF) == -1)
            LOG("send_jess: FE_SET_TONE failed for fd %d: %s", fd,
                strerror(errno));
        sleep_msec(d->after_tone);
    }

    if (!d->only13v && ioctl(fd, FE_SET_VOLTAGE, SEC_VOLTAGE_18) == -1)
        LOG("send_jess: FE_SET_VOLTAGE failed for fd %d: %s", fd,
            strerror(errno));
    diseqc_cmd(fd, committed_no, "jess", &cmd, d);

    if (ioctl(fd, FE_SET_VOLTAGE, SEC_VOLTAGE_13) == -1)
        LOG("send_jess: FE_SET_VOLTAGE failed for fd %d: %s", fd,
            strerror(errno));

    return d->ufreq * 1000;
}

int setup_switch(adapter *ad, bool force) {
    int frontend_fd = -1;
    transponder *tp = &ad->tp;
    int hiband = 0;
    int pos = (tp->diseqc.value_or(0) > 0) ? tp->diseqc.value_or(0) - 1 : 0;
    int freq = tp->freq.value_or(0);
    int pol = (tp->pol.value_or(-1) - 1) & 1;
    adapter *master = ad;

    if (ad->master_source >= 0) {
        master = get_adapter(ad->master_source);
        if (!master) {
            init_hw(ad->master_source);
            master = get_adapter(ad->master_source);
        }
        if (!master) {
            LOG("Adapter %d master source %d for specified but adapter not "
                "enabled",
                ad->id, ad->master_source);
            master = ad;
        }
    }
    // master should be set to the master adapter or to the current adapter if
    // there is no master

    frontend_fd = master->fe;

    freq = get_lnb_int_freq(tp, &tp->diseqc_param);
    hiband = get_lnb_hiband(tp, &tp->diseqc_param);

    // Send the appropriate commands to setup the LNB/switch
    if (tp->diseqc_param.switch_type == SWITCH_UNICABLE) {
        freq = send_unicable(ad, frontend_fd, freq / 1000, pos, pol, hiband,
                             &tp->diseqc_param);
        hiband = pol = 0; // do not care about polarity and hiband on Unicable
    } else if (tp->diseqc_param.switch_type == SWITCH_JESS) {
        freq = send_jess(ad, frontend_fd, freq / 1000, pos, pol, hiband,
                         &tp->diseqc_param);
        hiband = pol = 0; // do not care about polarity and hiband on Unicable
    } else {
        int do_setup_switch = 0;
        int change_par = 0;
        if (ad->old_pol != pol || ad->old_hiband != hiband ||
            ad->old_diseqc != pos)
            change_par = 1;

        if (ad == master && (change_par || force))
            do_setup_switch = 1;

        if (ad != master) // slave adapter
        {
            change_par = 0;

            if (master->old_pol != pol || master->old_hiband != hiband ||
                master->old_diseqc != pos)
                change_par = 1;

            uint8_t old_used_slave =
                master->used[ad->id]; // save the old used flag
            master->used[ad->id] = 0;

            if (!master->sid_cnt &&
                is_byte_array_empty(master->used, sizeof(master->used)))
                do_setup_switch = 1;

            master->used[ad->id] = old_used_slave; // restore the old used

            if (change_par && !do_setup_switch) {
                LOG("Slave adapter %d wants to change the paramters of the "
                    "master "
                    "adapter %d: pol %d %d, hiband %d %d, diseqc %d %d ",
                    ad->id, master->id, pol, ad->old_pol, hiband,
                    ad->old_hiband, pos, ad->old_diseqc);
                return -1;
            }
        }
        if (do_setup_switch)
            send_diseqc(ad, frontend_fd, pos, force || ad->old_diseqc != pos,
                        pol, hiband, &tp->diseqc_param);
        else if (ad == master)
            LOGM("Skip sending diseqc commands since the switch position "
                 "doesn't "
                 "need to be changed: pol %d, hiband %d, switch position %d",
                 pol, hiband, pos)
        else
            LOGM("Slave adapter %d not sending switch updates using master %d",
                 ad->id, master->id);
    }
    // update master if exists, otherwise the current adapter is updated
    if (ad != master) {
        master->old_pol = pol;
        master->old_hiband = hiband;
        master->old_diseqc = pos;
    }
    ad->old_pol = pol;
    ad->old_hiband = hiband;
    ad->old_diseqc = pos;

    return freq;
}

// #define USE_DVBAPI3

#if DVBAPIVERSION < 0x0500
#define USE_DVBAPI3
#endif

#define ADD_PROP(prop, opt_val, def_val)                                       \
    {                                                                          \
        if ((opt_val).has_value()) {                                           \
            p_cmd[iProp].cmd = (prop);                                         \
            p_cmd[iProp++].u.data = static_cast<uint32_t>((opt_val).value());  \
        } else {                                                               \
            p_cmd[iProp].cmd = (prop);                                         \
            p_cmd[iProp++].u.data = (def_val);                                 \
        }                                                                      \
    }

#define ADD_PROP2(prop, val)                                                   \
    {                                                                          \
        if ((val).has_value()) {                                               \
            p_cmd[iProp].cmd = (prop);                                         \
            p_cmd[iProp++].u.data = static_cast<uint32_t>((val).value());      \
        }                                                                      \
    }

int dvb_tune(int aid, transponder *tp) {
    int64_t bclear, bpol;
    uint32_t iProp = 0;
    adapter *ad = get_adapter(aid);
    int fd_frontend;

    int freq = tp->freq.value_or(0);
    struct dtv_property p_cmd[20];
    struct dtv_properties p = {.num = 0, .props = p_cmd};
    struct dvb_frontend_event ev;

    struct dtv_property p_clear[] = {
        {.cmd = DTV_CLEAR, .reserved = {}, .u = {}, .result = 0},
    };

    struct dtv_properties cmdseq_clear = {.num = 1, .props = p_clear};

#ifdef USE_DVBAPI3
    struct dvb_frontend_parameters fep{};
#endif

    if (!ad)
        return -500;
    // A retune may fix v5 stats: re-probe the signal path (TVH).
    ad->new_gs = 0;
    ad->lock_retry_armed = false;
    ad->lock_retries = 0;
    if (dvb_select_frontend(ad, tp->sys.value_or(SYS_UNDEFINED)) < 0)
        return -500;
    fd_frontend = ad->fe;
    bclear = getTick();
    if (fd_frontend < 0)
        return -500;

#ifndef USE_DVBAPI3
    if (ioctl(fd_frontend, FE_SET_PROPERTY, &cmdseq_clear) == -1) {
        LOG("dvb_tune: DTV_CLEAR failed %d %s, continuing", errno,
            strerror(errno));
    }
#endif

    bclear = getTick() - bclear;

    switch (tp->sys.value_or(SYS_UNDEFINED)) {
    case SYS_DVBS:
    case SYS_DVBS2:

        bpol = getTick();
        freq = setup_switch(ad, false);
        if (freq < MIN_FRQ_DVBS || freq > MAX_FRQ_DVBS)
            LOG_AND_RETURN(-403, "Frequency %d is not within range ", freq)

        ADD_PROP(DTV_SYMBOL_RATE, tp->sr, 0)
        ADD_PROP(DTV_INNER_FEC, tp->fec, FEC_AUTO)
        ADD_PROP(DTV_PILOT, tp->plts, PILOT_AUTO)
        ADD_PROP(DTV_ROLLOFF, tp->ro, ROLLOFF_AUTO)
#if DVBAPIVERSION >= 0x0502
#if DVBAPIVERSION >= 0x050b /* 5.11 */
        ADD_PROP2(DTV_STREAM_ID, tp->plp_isi)
#else
        // In DVBAPI < 5.11 DTV_STREAM_ID takes also the PLS Code and Mode
        ADD_PROP2(
            DTV_STREAM_ID,
            tp->plp_isi.has_value()
                ? std::optional(tp->plp_isi.value() |
                                (tp->pls_code.value_or(0) << 8) |
                                (tp->pls_mode.value_or(PLS_MODE_ROOT) << 26))
                : std::optional<int>())
#endif
#endif
#if DVBAPIVERSION >= 0x050b /* 5.11 */
        ADD_PROP2(DTV_SCRAMBLING_SEQUENCE_INDEX, tp->pls_code)
#endif

#ifdef USE_DVBAPI3
        fep.inversion = tp->inversion.value_or(INVERSION_AUTO);
        fep.u.qpsk.symbol_rate = tp->sr.value_or(0);
        fep.u.qpsk.fec_inner = tp->fec.value_or(FEC_AUTO);
        fep.frequency = freq;
#endif

        LOG("tuning to %d(%d) pol: %s (%d) sr:%d fec:%s delsys:%s mod:%s "
            "rolloff:%s pilot:%s, ts clear=%jd, ts pol=%jd",
            tp->freq.value_or(0), freq,
            fe_pol_map.reverse_lookup(tp->pol.value_or(0)).data(),
            tp->pol.value_or(0), tp->sr.value_or(0),
            fe_fec_map.reverse_lookup(tp->fec.value_or(FEC_AUTO)).data(),
            fe_delsys_map.reverse_lookup(tp->sys.value_or(SYS_UNDEFINED))
                .data(),
            fe_modulation_map.reverse_lookup(tp->mtype.value_or(QAM_AUTO))
                .data(),
            fe_rolloff_map.reverse_lookup(tp->ro.value_or(ROLLOFF_AUTO)).data(),
            fe_pilot_map.reverse_lookup(tp->plts.value_or(PILOT_AUTO)).data(),
            bclear, bpol)
        break;

    case SYS_DVBT:
    case SYS_DVBT2:

        if (tp->freq.value_or(0) < MIN_FRQ_DVBT ||
            tp->freq.value_or(0) > MAX_FRQ_DVBT)
            LOG_AND_RETURN(-403, "Frequency %d is not within range ",
                           tp->freq.value_or(0))

        freq = freq * 1000;
        ADD_PROP(DTV_BANDWIDTH_HZ, tp->bw, 8000000)
        ADD_PROP(DTV_CODE_RATE_HP, tp->fec, FEC_AUTO)
        ADD_PROP(DTV_CODE_RATE_LP, tp->fec, FEC_AUTO)
        ADD_PROP(DTV_GUARD_INTERVAL, tp->gi, GUARD_INTERVAL_AUTO)
        ADD_PROP(DTV_TRANSMISSION_MODE, tp->tmode, TRANSMISSION_MODE_AUTO)
        ADD_PROP2(DTV_HIERARCHY, std::make_optional(HIERARCHY_AUTO))
#if DVBAPIVERSION >= 0x0502
        ADD_PROP2(DTV_STREAM_ID, tp->plp_isi.has_value()
                                     ? std::optional(tp->plp_isi.value() & 0xFF)
                                     : std::optional<int>())
#endif

// old DVBAPI version 3
#ifdef USE_DVBAPI3
        fep.frequency = freq;
        fep.u.ofdm.bandwidth = BANDWIDTH_8_MHZ;
        if (tp->bw.value_or(8000000) == 6000000)
            fep.u.ofdm.bandwidth = BANDWIDTH_6_MHZ;
        else if (tp->bw.value_or(8000000) == 7000000)
            fep.u.ofdm.bandwidth = BANDWIDTH_7_MHZ;

        fep.u.ofdm.code_rate_HP = tp->fec.value_or(FEC_AUTO);
        fep.u.ofdm.code_rate_LP = tp->fec.value_or(FEC_AUTO);
        fep.u.ofdm.constellation = tp->mtype.value_or(QAM_AUTO);
        fep.u.ofdm.transmission_mode =
            tp->tmode.value_or(TRANSMISSION_MODE_AUTO);
        fep.u.ofdm.guard_interval = tp->gi.value_or(GUARD_INTERVAL_AUTO);
        fep.u.ofdm.hierarchy_information = HIERARCHY_AUTO;
        fep.inversion = tp->inversion.value_or(INVERSION_AUTO);

#endif

        LOG("tuning to %d delsys: %s bw:%d inversion:%s mod:%s fec:%s guard:%s "
            "transmission: %s, ts clear = %jd",
            freq,
            fe_delsys_map.reverse_lookup(tp->sys.value_or(SYS_UNDEFINED))
                .data(),
            tp->bw.value_or(8000000),
            fe_inversion_map
                .reverse_lookup(tp->inversion.value_or(INVERSION_AUTO))
                .data(),
            fe_modulation_map.reverse_lookup(tp->mtype.value_or(QAM_AUTO))
                .data(),
            fe_fec_map.reverse_lookup(tp->fec.value_or(FEC_AUTO)).data(),
            fe_gi_map.reverse_lookup(tp->gi.value_or(GUARD_INTERVAL_AUTO))
                .data(),
            fe_tmode_map
                .reverse_lookup(tp->tmode.value_or(TRANSMISSION_MODE_AUTO))
                .data(),
            bclear)
        break;

    case SYS_DVBC2:
    case SYS_DVBC_ANNEX_A:

        if (tp->freq.value_or(0) < MIN_FRQ_DVBC ||
            tp->freq.value_or(0) > MAX_FRQ_DVBC)
            LOG_AND_RETURN(-403, "Frequency %d is not within range ",
                           tp->freq.value_or(0))

        freq = freq * 1000;
        ADD_PROP(DTV_SYMBOL_RATE, tp->sr, 0)
#if DVBAPIVERSION >= 0x0502
        ADD_PROP2(DTV_STREAM_ID,
                  tp->plp_isi.has_value()
                      ? std::optional((tp->plp_isi.value() & 0xFF) |
                                      ((tp->ds.value_or(0) & 0xFF) << 8))
                      : std::optional<int>())
#endif
        // valid for DD DVB-C2 devices

#ifdef USE_DVBAPI3
        fep.frequency = tp->freq.value_or(0);
        fep.inversion = tp->inversion.value_or(INVERSION_AUTO);
        fep.u.qam.symbol_rate = tp->sr.value_or(0);
        fep.u.qam.fec_inner = FEC_AUTO;
        fep.u.qam.modulation = tp->mtype.value_or(QAM_AUTO);
#endif

        LOG("tuning to %d sr:%d specinv:%s delsys:%s mod:%s ts clear = %jd",
            freq, tp->sr.value_or(0),
            fe_inversion_map
                .reverse_lookup(tp->inversion.value_or(INVERSION_AUTO))
                .data(),
            fe_delsys_map.reverse_lookup(tp->sys.value_or(SYS_UNDEFINED))
                .data(),
            fe_modulation_map.reverse_lookup(tp->mtype.value_or(QAM_AUTO))
                .data(),
            bclear)
        break;

    case SYS_ATSC:
    case SYS_DVBC_ANNEX_B:

        if (tp->freq.value_or(0) < MIN_FRQ_DVBC ||
            tp->freq.value_or(0) > MAX_FRQ_DVBC)
            LOG_AND_RETURN(-403, "Frequency %d is not within range ",
                           tp->freq.value_or(0))

        freq = freq * 1000;

        LOG("tuning to %d delsys:%s mod:%s specinv:%s ts clear = %jd", freq,
            fe_delsys_map.reverse_lookup(tp->sys.value_or(SYS_UNDEFINED))
                .data(),
            fe_modulation_map.reverse_lookup(tp->mtype.value_or(QAM_AUTO))
                .data(),
            fe_inversion_map
                .reverse_lookup(tp->inversion.value_or(INVERSION_AUTO))
                .data(),
            bclear)

        break;

    case SYS_ISDBT:

        if (tp->freq.value_or(0) < MIN_FRQ_DVBT ||
            tp->freq.value_or(0) > MAX_FRQ_DVBT)
            LOG_AND_RETURN(-403, "Frequency %d is not within range ",
                           tp->freq.value_or(0))

        freq = freq * 1000;
        ADD_PROP(DTV_BANDWIDTH_HZ, tp->bw, 8000000)
#if DVBAPIVERSION >= 0x0501
        ADD_PROP2(DTV_ISDBT_PARTIAL_RECEPTION, std::make_optional(0))
//		ADD_PROP(DTV_ISDBT_LAYERA_SEGMENT_COUNT,   1);
//		ADD_PROP(DTV_ISDBT_LAYER_ENABLED,   1);
#endif

        LOG("tuning to %d delsys: %s bw:%d inversion:%s , ts clear = %jd", freq,
            fe_delsys_map.reverse_lookup(tp->sys.value_or(SYS_UNDEFINED))
                .data(),
            tp->bw.value_or(8000000),
            fe_inversion_map
                .reverse_lookup(tp->inversion.value_or(INVERSION_AUTO))
                .data(),
            bclear);

        break;
    default:
        LOG("tuning to unknown delsys: %s freq %d ts clear = %jd",
            fe_delsys_map.reverse_lookup(tp->sys.value_or(SYS_UNDEFINED))
                .data(),
            freq, bclear)
        break;
    }

    ADD_PROP2(DTV_FREQUENCY, std::make_optional(freq))
    ADD_PROP(DTV_INVERSION, tp->inversion, INVERSION_AUTO)
    ADD_PROP(DTV_MODULATION, tp->mtype, QAM_AUTO)
    ADD_PROP(DTV_DELIVERY_SYSTEM, tp->sys, SYS_UNDEFINED)
    ADD_PROP2(DTV_TUNE, std::make_optional(0))

    p.num = iProp;
    /* discard stale QPSK events */
    while (1) {
        if (ioctl(fd_frontend, FE_GET_EVENT, &ev) == -1)
            break;
    }

#ifndef USE_DVBAPI3
    if ((ioctl(fd_frontend, FE_SET_PROPERTY, &p)) == -1)
        if (ioctl(fd_frontend, FE_SET_PROPERTY, &p) == -1) {
            LOG("dvb_tune: set property failed %d %s", errno, strerror(errno));
            return -500;
        }
#else
    LOG("dvb_tune: trying dvbapi version 3");
    if (ioctl(fd_frontend, FE_SET_FRONTEND, &fep) == -1) {
        LOG("dvbapi v3 ioctl failed, fd %d, errno %d (%s)", fd_frontend, errno,
            strerror(errno));
        return -500;
    }
#endif

    const int sys = tp->sys.value_or(SYS_UNDEFINED);
    if (sys == SYS_DVBS || sys == SYS_DVBS2) {
        ad->lock_retry_time = getTick();
        ad->lock_retry_armed = true;
    }
    ad->db_snr_map = get_db_snr_map(&ad->tp);

    return 0;
}

int dvb_set_pid(adapter *ad, int i_pid) {
    char buf[100];
    int fd;
    int hw, demux;
    int64_t ctime = getTick();

    hw = ad->pa;
    demux = ad->demux_index();
    if (i_pid > 8192)
        LOG_AND_RETURN(-1, "pid %d > 8192 for " DEV_DEMUX, i_pid, hw, demux);

    sprintf(buf, DEV_DEMUX, hw, demux);
    if ((fd = open(buf, O_RDWR | O_NONBLOCK)) < 0) {
        LOG("Could not open demux device " DEV_DEMUX ": %s ", hw, demux,
            strerror(errno));
        return -1;
    }

    struct dmx_pes_filter_params s_filter_params;

    memset(&s_filter_params, 0, sizeof(s_filter_params));
    s_filter_params.pid = static_cast<uint16_t>(i_pid);
    s_filter_params.input = DMX_IN_FRONTEND;
    s_filter_params.output = DMX_OUT_TS_TAP;
    s_filter_params.flags = DMX_IMMEDIATE_START;
    s_filter_params.pes_type = DMX_PES_OTHER;

    if (ioctl(fd, DMX_SET_PES_FILTER, &s_filter_params) < 0) {
        int ep = ad->active_pids;
        LOG0("failed setting filter on %s pid %d, errno %d (%s), enabled pids "
             "%d",
             buf, i_pid, errno, strerror(errno), ep);
        close(fd);
        return -1;
    }

    LOG("AD %d [dvr %d %d], setting filter on PID %d for fd %d [%jd ms]",
        ad->id, hw, demux, i_pid, fd, getTick() - ctime);

    SPid *p = find_pid(ad->id, i_pid);
    if (p)
        p->sock = -1;

    return fd;
}

int dvb_del_filters(adapter *ad, int fd, int pid) {
    int64_t ctime = getTick();
    if (fd < 0)
        LOG_AND_RETURN(0, "DMX_STOP on an invalid handle %d, pid %d", fd, pid);
    // Best effort: the fd is unconditionally closed below, which releases the
    // filter even if DMX_STOP fails, so a stop error is not a removal error.
    if (ioctl(fd, DMX_STOP, NULL) < 0)
        LOG0("DMX_STOP failed on PID %d FD %d: error %d %s", pid, fd, errno,
             strerror(errno))
    else
        LOG("clearing filter on PID %d FD %d [%jd ms]", pid, fd,
            getTick() - ctime);

    SPid *p = find_pid(ad->id, pid);
    if (!p)
        LOG("%s: Could not find pid %d on adapter %d", __FUNCTION__, pid,
            ad->id);
    if (p && (p->sock >= 0)) {
        sockets_force_close(p->sock);
        p->sock = -1;
    } else
        close(fd);
    return 0;
}

// useful on devices where DVR is not used

static int dvb_demux_set_pes_filter(adapter *ad, int fd, uint16_t i_pid) {
    struct dmx_pes_filter_params s_filter_params;

    memset(&s_filter_params, 0, sizeof(s_filter_params));
    s_filter_params.pid = i_pid;
    s_filter_params.input = DMX_IN_FRONTEND;
    s_filter_params.output = DMX_OUT_TSDEMUX_TAP;
    s_filter_params.flags = DMX_IMMEDIATE_START;
    s_filter_params.pes_type = DMX_PES_OTHER;

    if (ioctl(fd, DMX_SET_PES_FILTER, &s_filter_params) < 0) {
        LOG0("failed setting filter on fd %d, adapter %d, pid %d, errno %d "
             "(%s), "
             "enabled pids %d",
             fd, ad->id, i_pid, errno, strerror(errno), ad->active_pids);
        return -1;
    }
    return 0;
}

int dvb_demux_set_pid(adapter *ad, int i_pid) {
    int fd = ad->dvr;
    int64_t ctime = getTick();

    if (i_pid > 8192)
        LOG_AND_RETURN(-1, "pid %d > 8192 for adapter %d", i_pid, ad->id);
    uint16_t p = static_cast<uint16_t>(i_pid);

    if (ad->demux_pes_deferred && i_pid == ad->demux_pes_pid) {
        ad->demux_pes_deferred = false;
        LOG("AD %d [demux %d %d], reclaiming deferred PES filter PID %d for "
            "fd %d",
            ad->id, ad->pa, ad->fn, i_pid, fd);
        return fd;
    }

    if (ad->active_demux_pids++ == 0) {
        if (dvb_demux_set_pes_filter(ad, fd, p)) {
            ad->active_demux_pids--;
            return -1;
        }
        ad->demux_pes_pid = p;
        ad->demux_pes_deferred = false;
        LOG("AD %d [dvr %d %d], setting filter on PID %d for fd %d, active "
            "pids %d",
            ad->id, ad->pa, ad->fn, i_pid, fd, ad->active_pids);
        return fd;
    }

    if (ioctl(fd, DMX_ADD_PID, &p) < 0) {
        int err = errno;
        LOG0("failed to add pid %d to fd %d maximum pids %d: errno %d, %s", p,
             fd, ad->active_pids, err, strerror(err));
        if (err == EINVAL && !dvb_demux_shared_pid_count(ad) &&
            !dvb_demux_set_pes_filter(ad, fd, p)) {
            // Shared demux fd unused by others, so no PES filter exists: the
            // counter disagrees with the driver (stale after reopen); set it.
            LOG("AD %d [demux %d %d], recovered stale demux counter, setting "
                "filter on PID %d for fd %d",
                ad->id, ad->pa, ad->fn, i_pid, fd);
            ad->active_demux_pids = 1;
            ad->demux_pes_pid = p;
            ad->demux_pes_deferred = false;
            return fd;
        }
        ad->active_demux_pids--;
        return -1;
    }
    LOG("AD %d [demux %d %d], setting filter on PID %d for fd %d [%jd ms]",
        ad->id, ad->pa, ad->fn, i_pid, fd, getTick() - ctime);

    return fd;
}

int dvb_demux_del_filters(adapter *ad, int fd, int pid) {
    int64_t ctime = getTick();
    if (fd < 0)
        LOG_AND_RETURN(0, "DMX_STOP on an invalid handle %d, pid %d", fd, pid);

    if (pid > 8192)
        LOG_AND_RETURN(-1, "pid %d > 8192 for adapter %d", pid, ad->id);

    // Broadcom drivers stall the recpump if the primary PES PID is removed
    // while other PIDs remain; defer removal until the demux stops.
    if (pid == ad->demux_pes_pid && ad->active_demux_pids > 1) {
        ad->demux_pes_deferred = true;
        LOG("deferring removal of primary demux PID %d on FD %d, active_pids "
            "%d",
            pid, fd, ad->active_demux_pids);
        return 0;
    }

    uint16_t p = static_cast<uint16_t>(pid);
    int rv = 0;
    if (ioctl(fd, DMX_REMOVE_PID, &p) < 0) {
        LOG0("failed to remove pid %d to fd %d: errno %d, %s", p, fd, errno,
             strerror(errno));
        rv = -1;
    }

    if (rv == 0 && pid == ad->demux_pes_pid) {
        ad->demux_pes_pid = -1;
        ad->demux_pes_deferred = false;
    }

    int remaining = --ad->active_demux_pids;
    if (remaining == 0 || (remaining == 1 && ad->demux_pes_deferred)) {
        bool stopped = ioctl(fd, DMX_STOP, NULL) >= 0;
        if (!stopped)
            LOG("DMX_STOP failed on PID %d FD %d: error %d %s", pid, fd, errno,
                strerror(errno));
        // Keep deferred state on stop failure so later adds use DMX_ADD_PID
        // and the next drain retries DMX_STOP.
        if (stopped || !ad->demux_pes_deferred) {
            ad->active_demux_pids = 0;
            ad->demux_pes_pid = -1;
            ad->demux_pes_deferred = false;
            if (stopped)
                LOG("stopped filters on fd %d", fd);
        } else {
            ad->active_demux_pids = 1;
        }
    }

    LOG("clearing demux filter on PID %d FD %d, active_pids %d [%jd ms]", pid,
        fd, ad->active_demux_pids, getTick() - ctime);
    return rv;
}

// construct TS header from PSI data

int dvb_psi_read(int socket, void *buf, int len, sockets *ss, int *rb) {
    unsigned char section[4096]; // max section size
    int r;
    *rb = 0;
    //	if(len < sizeof(section) * 1.1)
    //		return 1;
    memset(section, 0, sizeof(section));
    r = static_cast<int>(
        read(socket, section + 1, sizeof(section) - 1)); // section[0] = 0
    if (r <= 0) {
        //		LOG("%s: read %d, errno %d", __FUNCTION__, r, errno);
        if (errno == EOVERFLOW)
            LOG_AND_RETURN(1, "socket %d error: EOVERFLOW", socket);
        *rb = r;

        return 0;
    }
    r++;

    adapter *ad = get_adapter(ss->sid);
    if (!ad)
        return 0;

    int i, pid = -1;
    // obtain the pid
    for (i = 0; i < MAX_PIDS; i++)
        if ((ad->pids[i].flags == PID_STATE_ACTIVE) &&
            (ad->pids[i].fd == socket)) {
            pid = ad->pids[i].pid;
            break;
        }

    if (pid == -1) {
        LOGM(
            "Pid was not found for adapter %d, socket %d, section bytes: %02X, "
            "%02X, %02X, %02X",
            ad->id, socket, section[0], section[1], section[2], section[3]);
        return 1;
    }

    SPid *p = &ad->pids[i];
    //	uint32_t crc = 0;
    //	if (pid < 32 || section[1] == 2)
    //	{
    //		crc = crc_32(section + 1, r - 1);
    //		copy32(section, r, crc);
    //		r += 4;
    //	}
    DEBUGM("%s: socket %d, master %d, buf %p len %d, read %d", __FUNCTION__,
           socket, ss->master.load(), buf, len, r);
    *rb = buffer_to_ts((uint8_t *)buf, len, section, r, &p->cc1, pid);

    return 1;
}
// Use DMX_SET_FILTER to add PSI filter

int dvb_set_psi_filter(adapter *ad, int i_pid) {
    char buf[100];
    int fd;
    int hw, demux;
    int64_t ctime = getTick();

    hw = ad->pa;
    demux = ad->demux_index();
    if (i_pid > 8192)
        LOG_AND_RETURN(-1, "pid %d > 8192 for " DEV_DEMUX, i_pid, hw, demux);

    sprintf(buf, DEV_DEMUX, hw, demux);
    if ((fd = open(buf, O_RDWR | O_NONBLOCK)) < 0) {
        LOG("Could not open demux device " DEV_DEMUX ": %s ", hw, demux,
            strerror(errno));
        return -1;
    }

    struct dmx_sct_filter_params sct;
    memset(&sct, 0, sizeof(sct));
    sct.pid = static_cast<uint16_t>(i_pid);
    sct.timeout = 0;
    sct.flags = DMX_IMMEDIATE_START;

    if (ioctl(fd, DMX_SET_FILTER, &sct) < 0) {
        int ep = ad->active_pids;
        LOG0("%s: failed setting filter on %s pid %d, errno %d (%s), enabled "
             "pids "
             "%d",
             __FUNCTION__, buf, i_pid, errno, strerror(errno), ep);
        close(fd);
        return -1;
    }

    LOG("AD %d [demux %d %d], setting PSI filter on PID %d for fd %d [%jd ms]",
        ad->id, hw, demux, i_pid, fd, getTick() - ctime);

    int sock = sockets_add(fd, NULL, ad->id, TYPE_DVR, NULL, NULL, NULL);
    if (sock < 0) {
        LOG("Failed to add socket for filter pid %d, adapter %d", i_pid,
            ad->id);
        close(fd);
        return -1;
    }
    sockets_setread(sock, (void *)dvb_psi_read);
    sockets_set_master(sock, ad->sock);
    SPid *p = find_pid(ad->id, i_pid);
    if (p)
        p->sock = sock;
    else
        LOG0("%s: could not find pid %d", __FUNCTION__, i_pid)
    return fd;
}

int dvb_is_psi(adapter *ad, int pid) {
    if (pid < 32)
        return 1;
#ifndef DISABLE_PMT
    if (get_pid_filter(ad->id, pid) >= 0 || pmt_is_ecm_pid(ad, pid))
        return 1;
    // Any PMT parsed under this tuning, cached or not, marks its
    // PMT pid and ECM pids as PSI before the PAT is read.
    std::optional<int> tsid = tp_current_tsis(ad);
    if (tsid)
        for (SPMT *pmt : pmts) {
            // try_lock: never block a tune on a PMT being torn down.
            std::unique_lock<SMutex> lock(pmt->mutex, std::try_to_lock);
            if (!lock.owns_lock() || !pmt->enabled ||
                pmt->adapter != ad->id || pmt->transponder_id != *tsid)
                continue;
            if (pmt->pid == pid)
                return 1;
            for (int k = 0; k < pmt->caids; k++)
                if (pmt->ca[k] && pmt->ca[k]->pid == pid)
                    return 1;
        }
#endif
    return 0;
}

int dvb_set_psi_pes_filter(adapter *ad, int i_pid) {
    if (opts.use_demux_device == USE_PES_FILTERS_AND_DEMUX &&
        ad->demux_pes_deferred && i_pid == ad->demux_pes_pid)
        return dvb_demux_set_pid(ad, i_pid);
    if (dvb_is_psi(ad, i_pid))
        return dvb_set_psi_filter(ad, i_pid);
    else if (opts.use_demux_device == USE_PES_FILTERS_AND_DVR)
        return dvb_set_pid(ad, i_pid);
    else
        return dvb_demux_set_pid(ad, i_pid);
}

int dvb_del_psi_filters(adapter *ad, int fd, int pid) {
    int rv = 0, is_psi = 0;
    SPid *p = find_pid(ad->id, pid);
    if (p)
        is_psi = (p->sock >= 0);

    if (is_psi || opts.use_demux_device == USE_PES_FILTERS_AND_DVR)
        rv = dvb_del_filters(ad, fd, pid);
    else
        rv = dvb_demux_del_filters(ad, fd, pid);
    return rv;
}

fe_delivery_system_t dvb_delsys(int aid, int fd, fe_delivery_system_t *sys) {
    int i, rv = 0;
    struct dvb_frontend_info fe_info{};

    struct dtv_property enum_cmdargs[] = {
        {.cmd = DTV_ENUM_DELSYS, .reserved = {}, .u = {}, .result = 0},
    };
    enum_cmdargs[0].u.data = 0;
    enum_cmdargs[0].u.buffer.len = 0; // u.data covers only the first word
    struct dtv_properties enum_cmdseq = {
        .num = sizeof(enum_cmdargs) / sizeof(struct dtv_property),
        .props = enum_cmdargs};

    for (i = 0; i < MAX_DELSYS; i++)
        sys[i] = (fe_delivery_system_t)0;
    if (ioctl(fd, FE_GET_PROPERTY, &enum_cmdseq) < 0) {
        LOG("unable to query frontend, perhaps DVB-API < 5.5 ?");
        //	return 0;
    }

    if (ioctl(fd, FE_GET_INFO, &fe_info) < 0) {
        LOG("FE_GET_INFO failed for adapter %d, fd %d: %s ", aid, fd,
            strerror(errno));
        if (enum_cmdargs[0].u.buffer.len == 0)
            return SYS_UNDEFINED;
    }

    LOG("Detected adapter %d handle %d DVB Card Name: %s", aid, fd,
        fe_info.name);

    int nsys = static_cast<int>(enum_cmdargs[0].u.buffer.len);
    if (nsys > MAX_DELSYS) {
        LOG("adapter %d: using the first %d of %d delivery systems", aid,
            MAX_DELSYS, nsys);
        nsys = MAX_DELSYS;
    }

    if (nsys < 1) {

        int idx = 0;
        switch (fe_info.type) {
        case FE_OFDM:
#if DVBAPIVERSION >= 0x0501
            if (fe_info.caps & FE_CAN_2G_MODULATION)
                sys[idx++] = (fe_delivery_system_t)SYS_DVBT2;
#endif

            sys[idx++] = SYS_DVBT;

            break;
        case FE_QAM:
            sys[idx++] = SYS_DVBC_ANNEX_AC;
            break;
        case FE_QPSK:
#if DVBAPIVERSION >= 0x0501
            if (fe_info.caps & FE_CAN_2G_MODULATION)
                sys[idx++] = SYS_DVBS2;
#endif

            sys[idx++] = SYS_DVBS;

            break;
        case FE_ATSC:
            if (fe_info.caps & (FE_CAN_8VSB | FE_CAN_16VSB))
                sys[idx++] = SYS_ATSC;
            else if (fe_info.caps &
                     (FE_CAN_QAM_64 | FE_CAN_QAM_256 | FE_CAN_QAM_AUTO))
                sys[idx++] = SYS_DVBC_ANNEX_B;
            else
                return (fe_delivery_system_t)0;

            break;
        default:
            LOG("no available delivery system for adapter %d", aid);
            return (fe_delivery_system_t)0;
        }
        nsys = idx;
        rv = sys[0];
    } else {
        for (i = 0; i < nsys; i++) {
            sys[i] = (fe_delivery_system_t)enum_cmdargs[0].u.buffer.data[i];
        }
        rv = enum_cmdargs[0].u.buffer.data[0];
    }
    for (i = 0; i < nsys; i++)
        LOG("Detected delivery system for adapter %d: %s [%d]", aid,
            fe_delsys_map.reverse_lookup(sys[i]).data(), sys[i]);

    return (fe_delivery_system_t)rv;
}

std::string dvb_name(int aid, int fd) {
    // Query for frontend information so we can get the name
    struct dvb_frontend_info fe_info;

    if (ioctl(fd, FE_GET_INFO, &fe_info) < 0) {
        LOG("FE_GET_INFO failed for adapter %d, fd %d: %s ", aid, fd,
            strerror(errno));
        return "";
    }

    return std::string(fe_info.name);
}

int64_t get_strength_decibels(int64_t init_strength) {
    int64_t strength_db;

    strength_db = static_cast<int64_t>(
        static_cast<double>(init_strength + 100 * 1000) * 65535.0 /
        (100 * 1000)); // dBm value + 100 ==> %  ( -97 dBm => 3%)

    return strength_db;
}

int64_t get_strength_percent(int64_t init_strength) {
    int64_t strength_pc;

    strength_pc = static_cast<int64_t>(static_cast<double>(init_strength) *
                                       655.35); // (X * 65535) / 100.0

    return strength_pc;
}

int64_t get_snr_decibels(int64_t init_snr, int64_t *snrd, float db_snr_map) {
    float tf;

    tf = static_cast<float>(static_cast<double>(init_snr) * 65535.0 /
                            (1000 * db_snr_map));
    if (tf < 65535.0)
        *snrd = static_cast<int64_t>(tf);
    else
        *snrd = 65535;
    init_snr = init_snr / 100;
    if (init_snr > 999)
        init_snr = 999; // No more than 99.9 dB

    return init_snr;
}

int64_t get_snr_percent(int64_t init_snr) {
    int64_t snr_pc;

    snr_pc = static_cast<int64_t>(static_cast<double>(init_snr) *
                                  655.35); // (X * 65535) / 100.0

    return snr_pc;
}

// recalculate the values of strength and SNR

void adapt_signal(adapter *ad, uint16_t *strength, uint16_t *snr,
                  uint16_t *db) {

    int64_t strength_init = *strength;
    int64_t strength_new = *strength;
    int64_t snr_init = *snr;
    int64_t snr_new = *snr;
    int64_t db_init = *db;
    int64_t db_new = *db;

    if (ad->force_tuner_signal & TUNER_FORCE_STRENGTH_PERCENT) {
        // STRENGTH: [0..100]
        strength_new = get_strength_percent(strength_init);
    }

    if (ad->force_tuner_signal & TUNER_FORCE_STRENGTH_DECIBEL) {
        // STRENGTH: [dBm / 1000]
        strength_new = get_strength_decibels(strength_init);
    }

    if (ad->force_tuner_signal & TUNER_FORCE_SNR_PERCENT) {
        // SNR: [0..100]
        db_new = 65535;
        snr_new = get_snr_percent(snr_init);
    }

    if (ad->force_tuner_signal & TUNER_FORCE_SNR_DECIBEL) {
        // SNR: [dB * 1000]
        db_new = get_snr_decibels(snr_init, &snr_new, ad->db_snr_map);
    }

    *strength = static_cast<uint16_t>(strength_new);
    *snr = static_cast<uint16_t>(snr_new);
    *db = static_cast<uint16_t>(db_new);

    LOGM("adapt_signal adapter %d: strength %d (raw: %jd),"
         "snr %d (raw: %jd), dB %d (raw: %jd)",
         ad->id, *strength, strength_init, *snr, snr_init, *db, db_init);
}

// FE_READ_SNR units are tuner-specific: calibrate per Enigma2's table so
// Broadcom FBC reports quality, not a permanent ~6% (raw saturates ~4k).

#define E2_SAT_MAX 1600 // eDVBFrontend::calculateSignalQuality default

// Some FBC front-ends report no strength at all; SAT>IP 0 means dead, so
// mirror calibrated SNR instead (display fallback, not a measurement).
#define DERIVE_STRENGTH_FROM_SNR 1

#define SNR_CALIB_UNKNOWN 0 // not probed yet (static zero initialization)
#define SNR_CALIB_NONE 1    // no table entry, use the raw value
#define SNR_CALIB_BCM3158_VU 2
#define SNR_CALIB_BCM_FBC 3
#define SNR_CALIB_NIM_FBC 4

static int8_t snr_calib[MAX_ADAPTERS];
static int8_t strength_warned[MAX_ADAPTERS];

// Matched in the same order as eDVBFrontend::calculateSignalQuality, as some
// of these names are substrings of the others.
static int8_t dvb_snr_calibration(const char *name) {
    if (strstr(name, "Vuplus DVB-C NIM(BCM3158)"))
        return SNR_CALIB_BCM3158_VU;
    if (strstr(name, "BCM4506") || strstr(name, "BCM4505") ||
        strstr(name, "BCM45208") || strstr(name, "BCM45308") ||
        strstr(name, "BCM73625 (G3)") || strstr(name, "BCM3158"))
        return SNR_CALIB_BCM_FBC;
    if (strstr(name, "NIM(45208 FBC)") || strstr(name, "NIM(45308 FBC)") ||
        strstr(name, "NIM(45308X FBC)"))
        return SNR_CALIB_NIM_FBC;
    return SNR_CALIB_NONE;
}

// converts a raw FE_READ_SNR reading into the 0 .. 65535 range get_signal()
// is expected to return
static uint16_t dvb_calibrate_snr(int calib, uint16_t raw) {
    double snr = raw;
    int64_t ret;

    switch (calib) {
    case SNR_CALIB_BCM3158_VU:
        ret = (int64_t)(snr / 15.61);
        break;

    case SNR_CALIB_BCM_FBC:
        ret = ((int64_t)raw * 100) >> 8;
        break;

    case SNR_CALIB_NIM_FBC:
        ret = (int64_t)(snr < 57500
                            ? (snr < 52500
                                   ? (snr < 32200 ? 0.02640 * snr + 0.0
                                                  : 0.02604 * snr + 11.55125)
                                   : 0.01310 * snr + 661.55172)
                            : 0.02826 * snr - 210.);
        break;

    default:
        return raw;
    }

    if (ret < 0)
        ret = 0;
    if (ret >= E2_SAT_MAX)
        return 65535;

    return (uint16_t)(ret * 65535 / E2_SAT_MAX);
}

// returns the strength and SNR between 0 .. 65535

static bool dvb_read_status(adapter *ad, int *status) {
    *status = 0;
    if (ad->fe <= 0)
        return false;
    if (ioctl(ad->fe, FE_READ_STATUS, status) < 0) {
        LOG("ad %d ioctl fd %d FE_READ_STATUS failed, error %d (%s)", ad->id,
            ad->fe, errno, strerror(errno));
        *status = 0;
        return false;
    }
    return true;
}

void get_signal(adapter *ad, int *status, uint32_t *ber, uint16_t *strength,
                uint16_t *snr, uint16_t *db, bool *status_valid) {
    *status = 0;
    *ber = *snr = *strength = 0;
    *db = 65535;

    *status_valid = dvb_read_status(ad, status);
    if (!*status_valid)
        return;
    //	*status = (*status & FE_HAS_LOCK) ? 1 : 0;
    if (*status) {
        if (ad->fe > 0 && ioctl(ad->fe, FE_READ_BER, ber) < 0)
            LOGM("ad %d ioctl fd %d, FE_READ_BER failed, error %d (%s)", ad->id,
                 ad->fe, errno, strerror(errno));

        if (ad->fe > 0 &&
            ioctl(ad->fe, FE_READ_SIGNAL_STRENGTH, strength) < 0) {
            LOGM("ad %d ioctl fd %d FE_READ_SIGNAL_STRENGTH failed, error %d "
                 "(%s)",
                 ad->id, ad->fe, errno, strerror(errno));
        }

        if (ad->fe > 0 && ioctl(ad->fe, FE_READ_SNR, snr) < 0) {
            LOGM("ad %d ioctl fd %d FE_READ_SNR failed, error %d (%s)", ad->id,
                 ad->fe, errno, strerror(errno));
        } else if (ad->force_tuner_signal == TUNER_FORCE_NO && ad->id >= 0 &&
                   ad->id < MAX_ADAPTERS) {
            // -M with % or # means the user calibrates manually, do not
            // interfere in that case
            uint16_t raw_snr = *snr;

            if (snr_calib[ad->id] == SNR_CALIB_UNKNOWN) {
                std::string name = dvb_name(ad->pa, ad->fe);
                snr_calib[ad->id] = dvb_snr_calibration(name.c_str());
                LOG("ad %d tuner '%s' uses SNR calibration %d", ad->id,
                    name.c_str(), snr_calib[ad->id]);
            }

            *snr = dvb_calibrate_snr(snr_calib[ad->id], raw_snr);
            if (*snr != raw_snr)
                LOGM("get_signal adapter %d: SNR calibrated %d -> %d", ad->id,
                     raw_snr, *snr);

#if DERIVE_STRENGTH_FROM_SNR
            // the driver reports no AGC for this front-end, see above
            if ((snr_calib[ad->id] == SNR_CALIB_BCM_FBC ||
                 snr_calib[ad->id] == SNR_CALIB_NIM_FBC) &&
                *strength == 0 && *snr > 0 && (*status & FE_HAS_LOCK)) {
                if (!strength_warned[ad->id]) {
                    strength_warned[ad->id] = 1;
                    LOG("ad %d reports no signal strength while locked, "
                        "deriving the reported level from the SNR "
                        "(display fallback, the hardware provides no AGC)",
                        ad->id);
                }
                *strength = *snr;
            }
#endif
        }
    }

    LOGM("get_signal adapter %d: status %d, strength %d, snr %d, BER: %d",
         ad->id, *status, *strength, *snr, *ber);
}

// returns the strength and SNR between 0 .. 65535

int get_signal_new(adapter *ad, int *status, uint32_t *ber, uint16_t *strength,
                   uint16_t *snr, uint16_t *db, bool *status_valid) {
    *status_valid = false;
#if DVBAPIVERSION >= 0x050A
    *ber = *strength = 0;
    *status = *snr = 0;
    *db = 65535;
    int64_t strengthd = 0, snrd = 0, init_strength = 0, init_snr = 0;
    const char *strength_s = "(none)", *snr_s = "(none)";
    static struct dtv_property enum_cmdargs[] = {
        {.cmd = DTV_STAT_SIGNAL_STRENGTH, .reserved = {}, .u = {}, .result = 0},
        {.cmd = DTV_STAT_CNR, .reserved = {}, .u = {}, .result = 0},
        {.cmd = DTV_STAT_ERROR_BLOCK_COUNT,
         .reserved = {},
         .u = {},
         .result = 0},
    };
    enum_cmdargs[0].u.data = 0;
    enum_cmdargs[1].u.data = 0;
    enum_cmdargs[2].u.data = 0;
    static struct dtv_properties enum_cmdseq = {
        .num = sizeof(enum_cmdargs) / sizeof(struct dtv_property),
        .props = enum_cmdargs};

    if (ad->fe > 0 && ioctl(ad->fe, FE_GET_PROPERTY, &enum_cmdseq) < 0) {
        // v3 covers a hard v5 failure; debug keeps it quiet.
        LOGM("get_signal_new: unable to query frontend %d: %s", ad->fe,
             strerror(errno));
        return 1;
    }
    // Like TVH: v5 serves when the driver returns any entries; each stat
    // is then read by its own scale, unavailable reads as zero.
    if (!enum_cmdargs[0].u.st.len && !enum_cmdargs[1].u.st.len &&
        !enum_cmdargs[2].u.st.len)
        return 1;

    if (enum_cmdargs[0].u.st.stat[0].scale == FE_SCALE_RELATIVE) {
        strength_s = "%";
        strengthd = static_cast<int64_t>(enum_cmdargs[0].u.st.stat[0].uvalue);
    } else if (enum_cmdargs[0].u.st.stat[0].scale == FE_SCALE_DECIBEL) {
        strength_s = "dBm";
        init_strength = enum_cmdargs[0].u.st.stat[0].svalue; // dBm / 1000
        strengthd = get_strength_decibels(init_strength);
    }

    if (enum_cmdargs[1].u.st.stat[0].scale == FE_SCALE_RELATIVE) {
        snr_s = "%";
        snrd = static_cast<int64_t>(enum_cmdargs[1].u.st.stat[0].uvalue);
    } else if (enum_cmdargs[1].u.st.stat[0].scale == FE_SCALE_DECIBEL) {
        snr_s = "dB";
        init_snr = enum_cmdargs[1].u.st.stat[0].svalue; // dB * 1000
        *db = static_cast<uint16_t>(
            get_snr_decibels(init_snr, &snrd, ad->db_snr_map));
    }
    *ber = enum_cmdargs[2].u.st.stat[0].uvalue & 0x7FFF;
    *status_valid = dvb_read_status(ad, status);

    LOGM("get_signal_new adapter %d: status %d, strength %jd %s -> %jd, snr "
         "%jd %s -> %jd, BER: %d, dB: %hu",
         ad->id, *status, init_strength, strength_s, strengthd, init_snr, snr_s,
         snrd, *ber, *db);

    *strength = static_cast<uint16_t>(strengthd);
    *snr = static_cast<uint16_t>(snrd);
    return 0;

#else
    return -1;
#endif
}

#define NEW_SIGNAL 1
#define OLD_SIGNAL 2

// converts the strength and SNR between 0 .. 255 after multiplying with
// *_multiplier

constexpr int LOCK_RETRY_INITIAL_MS = 6000;
constexpr int LOCK_RETRY_INTERVAL_MS = 2000;
constexpr int LOCK_RETRY_MAX = 5;

// Retry only an active, independent SAT adapter that has remained unlocked.
bool dvb_lock_retry_due(adapter *ad, int64_t now) {
    int sys = ad->tp.sys.value_or(SYS_UNDEFINED);
    if (!ad->lock_retry_armed || ad->fe <= 0 || ad->sid_cnt <= 0 ||
        (ad->status & FE_HAS_LOCK))
        return false;
    if (sys != SYS_DVBS && sys != SYS_DVBS2)
        return false;
    const int switch_type = ad->tp.diseqc_param.switch_type;
    const bool single_cable =
        switch_type == SWITCH_JESS || switch_type == SWITCH_UNICABLE;
    if ((!single_cable && ad->master_source >= 0) ||
        switch_type == SWITCH_SLAVE)
        return false;
    if (ad->lock_retries >= LOCK_RETRY_MAX)
        return false;
    const int delay =
        ad->lock_retries == 0 ? LOCK_RETRY_INITIAL_MS : LOCK_RETRY_INTERVAL_MS;
    return now - ad->lock_retry_time >= delay;
}

bool dvb_lock_retry_update(adapter *ad, int64_t now, bool status_valid) {
    if (!status_valid)
        return false;
    if (ad->status & FE_HAS_LOCK) {
        ad->lock_retries = 0;
        ad->lock_retry_time = now;
        return false;
    }
    if (!dvb_lock_retry_due(ad, now))
        return false;
    ad->lock_retries++;
    ad->lock_retry_time = now;
    return true;
}

void dvb_retry_lock(adapter *ad, bool status_valid) {
    if (!dvb_lock_retry_update(ad, getTick(), status_valid))
        return;
    LOG("ad %d has no lock, resending the switch commands (retry %d)", ad->id,
        ad->lock_retries);
    setup_switch(ad, true);
}

int dvb_get_signal(adapter *ad) {
    uint16_t strength = 0, snr = 0, dbvalue = 65535;
    int status = 0;
    uint32_t ber = 0;
    bool status_valid = false;

    if (ad->strength_multiplier != 0 || ad->snr_multiplier != 0) {
        // DVBv5 stats are the default; on genuine failure use v3 and skip
        // v5 until the next tune (like TVH).
        if (ad->new_gs != OLD_SIGNAL &&
            !get_signal_new(ad, &status, &ber, &strength, &snr, &dbvalue,
                            &status_valid))
            ad->new_gs = NEW_SIGNAL;
        else {
            ad->new_gs = OLD_SIGNAL;
            get_signal(ad, &status, &ber, &strength, &snr, &dbvalue,
                       &status_valid);
            if (ad->force_tuner_signal != TUNER_FORCE_NO)
                adapt_signal(ad, &strength, &snr, &dbvalue);
        }
    } else {
        if (ad->lock_retry_armed)
            status_valid = dvb_read_status(ad, &status);
        if (!status_valid)
            status = 1;
        LOGM("Signal metrics are not retrieved as both multipliers are 0");
    }
    // out of range float to integer conversions are undefined
    if (ad->strength_multiplier != 0)
        strength = static_cast<uint16_t>(
            std::clamp(strength * ad->strength_multiplier, 0.0f, 65535.0f));
    else
        strength = 65535;
    if (ad->snr_multiplier != 0)
        snr = static_cast<uint16_t>(
            std::clamp(snr * ad->snr_multiplier, 0.0f, 65535.0f));
    else
        snr = 65535;

    strength = strength >> 8;
    snr = snr >> 8;

    if (strength > 255)
        strength = 255;

    if (snr > 255)
        snr = 255;

    // Lock the adapter while doing changes
    std::lock_guard<SMutex> lock(ad->mutex);
    ad->snr = snr;
    ad->db = dbvalue;
    ad->strength = strength;
    if (status_valid)
        ad->status = status;
    ad->ber = ber;

    dvb_retry_lock(ad, status_valid);
    return 0;
}

int dvb_commit(adapter *) { return 0; }

int dvb_close(adapter *ad) {
    if (ad->dmx >= 0)
        close(ad->dmx);
    ad->dmx = -1;
    dvb_close_frontends(ad);
    ad->active_frontend = -1;
    return 0;
}

static bool same_dvb_device(const std::string &first,
                            const std::string &second) {
    struct stat sa{}, sb{};
    if (stat(first.c_str(), &sa) || stat(second.c_str(), &sb))
        return false;
    if (S_ISCHR(sa.st_mode) && S_ISCHR(sb.st_mode))
        return sa.st_rdev == sb.st_rdev;
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

void find_dvb_adapter() {
    int na = 0;
    char buf[100];
    int cnt;
    int i = 0, j = 0;
    adapter *ad;
    if (opts.disable_dvb) {
        LOG("DVB device detection disabled");
        return;
    }
    for (i = 0; i < MAX_ADAPTERS && na < MAX_ADAPTERS; i++)
        for (j = 0; j < MAX_ADAPTERS && na < MAX_ADAPTERS; j++) {
            cnt = 0;
            int dmx_idx = demux_index_for_frontend(j);
            sprintf(buf, DEV_FRONTEND, i, j);
            int has_fe = !access(buf, R_OK);
            if (has_fe)
                cnt++;

            sprintf(buf, DEV_DEMUX, i, dmx_idx);
            if (!access(buf, R_OK))
                cnt++;

            sprintf(buf, DEV_DVR, i, dmx_idx);
            if (!access(buf, R_OK))
                cnt++;

            // currently only independent CAMs (TBS, DD) have sec%d devices
            // do not use them as DVB adapters too
            sprintf(buf, DEV_SEC, i, j);
            if (!access(buf, W_OK)) {
                LOG("%s device found, this is a DDCI device", buf);
                continue;
            }

            int device = dmx_idx;
            if (has_fe && cnt == 1 && j > 0) {
                int base_dmx = demux_index_for_frontend(0);
                if (!access(dvb_dev_path(i, "demux", base_dmx).c_str(), R_OK) &&
                    !access(dvb_dev_path(i, "dvr", base_dmx).c_str(), R_OK)) {
                    device = base_dmx;
                    cnt = 3;
                }
            }

            if (cnt == 3) {
                auto demux = dvb_dev_path(i, "demux", device);
                auto dvr = dvb_dev_path(i, "dvr", device);
                bool shared = false;
                for (int k = 0; k < na; ++k) {
                    adapter *existing = get_adapter_slot(k);
                    if (!existing || existing->pa != i)
                        continue;
                    int other = existing->demux_index();
                    if (same_dvb_device(demux,
                                        dvb_dev_path(i, "demux", other)) &&
                        same_dvb_device(dvr, dvb_dev_path(i, "dvr", other))) {
                        existing->dvb_frontends.push_back({j, {}});
                        LOG("Frontend %d on adapter %d shares demux and DVR "
                            "with tuner %d",
                            j, i, k);
                        shared = true;
                        break;
                    }
                }
                if (shared)
                    continue;
                if (device != dmx_idx) {
                    LOG("Cannot associate frontend %d on adapter %d with "
                        "its shared demux and DVR", j, i);
                    continue;
                }
                //				if (is_adapter_disabled(na))
                //				{
                //					na++;
                //					continue;
                //				}
                LOGM("%s: adding %d %d to the list of devices", __FUNCTION__, i,
                     j);
                ad = get_or_alloc_adapter(na);
                ad->pa = i;
                ad->fn = j;
                ad->dvb_frontends.push_back({j, {}});

                ad->open = dvb_open_device;
                if (opts.use_demux_device == USE_DVR) {
                    ad->set_pid = dvb_set_pid;
                    ad->del_filters = dvb_del_filters;
                } else if (opts.use_demux_device == USE_DEMUX) {
                    ad->set_pid = dvb_demux_set_pid;
                    ad->del_filters = dvb_demux_del_filters;
                } else if (opts.use_demux_device >= USE_PES_FILTERS_AND_DVR) {
                    ad->set_pid = dvb_set_psi_pes_filter;
                    ad->del_filters = dvb_del_psi_filters;
                }

                ad->commit = dvb_commit;
                ad->tune = dvb_tune;
                ad->delsys = dvb_delsys;
                ad->name = dvb_name;
                ad->post_init = NULL;
                ad->close = dvb_close;
                ad->get_signal = dvb_get_signal;
                ad->type = ADAPTER_DVB;

                if (ad->pa == 0) {
                    sprintf(buf, "/proc/stb/frontend/%d/fbc_connect", ad->fn);
                    if (!access(buf, W_OK))
                        ad->is_fbc = 1;
                }

                na++;
                a_count = na; // update adapter counter
            } else if (has_fe && opts.demux_offset > 0) {
                LOG("adapter %d frontend %d skipped: shifted demux%d/dvr%d "
                    "not accessible (--demux-offset %d)",
                    i, j, dmx_idx, dmx_idx, opts.demux_offset);
            }
        }
    for (int k = 0; k < na; ++k) {
        ad = get_adapter_slot(k);
        if (ad && ad->dvb_frontends.size() >= 2)
            dvb_probe_shared_frontends(ad, k);
    }
    for (; na < MAX_ADAPTERS; na++)
        if ((ad = get_adapter_slot(na)))
            ad->pa = ad->fn = -1;
}

#endif // #ifndef DISABLE_LINUXDVB
