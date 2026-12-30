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

#include <algorithm>
#include <fcntl.h>
#include <poll.h>
#include <ranges>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <vector>
// #include <linux/ioctl.h>

#include <sys/ioctl.h>

#include "adapter.h"
#include "api/symbols.h"
#include "api/variables.h"
#include "dvb.h"
#include "dvbapi.h"
#include "pmt.h"
#include "socketworks.h"
#include "stream.h"
#include "utils.h"
#include "utils/ticks.h"

#ifndef DISABLE_SATIPCLIENT
#include "satipc.h"
#endif

#ifndef DISABLE_NETCVCLIENT
#include "netceiver.h"
#endif

#ifndef DISABLE_DDCI
#include "ddci.h"
#endif

#define DEFAULT_LOG LOG_ADAPTER

const int DEFAULT_PIDS[] = {0, 1, 16, 18};
std::array<adapter *, MAX_ADAPTERS> a;
int a_count;
char disabled[MAX_ADAPTERS]; // disabled adapters
int sock_signal;
char do_dump_pids = 1;
char absolute_switch;
SMutex a_mutex;
// Serializes ad->ca_mask writers (init, close, reconnect); readers
// re-read every pass, so a stale read only delays one cycle.
SMutex ca_mask_mutex;

int tuner_s2, tuner_t, tuner_c, tuner_t2, tuner_c2, tuner_at, tuner_ac;
int fe_map[2 * MAX_ADAPTERS];
void find_dvb_adapter();

adapter *adapter_alloc() {
    adapter *ad = new adapter();

    /* diseqc setup */
    ad->diseqc_param.fast = opts.diseqc_fast;
    ad->diseqc_param.addr = opts.diseqc_addr;
    ad->diseqc_param.committed_no = opts.diseqc_committed_no;
    ad->diseqc_param.uncommitted_no = opts.diseqc_uncommitted_no;

    /* diseqc default timing */
    ad->diseqc_param.before_cmd = opts.diseqc_before_cmd;
    ad->diseqc_param.after_cmd = opts.diseqc_after_cmd;
    ad->diseqc_param.after_repeated_cmd = opts.diseqc_after_repeated_cmd;
    ad->diseqc_param.after_switch = opts.diseqc_after_switch;
    ad->diseqc_param.after_burst = opts.diseqc_after_burst;
    ad->diseqc_param.after_tone = opts.diseqc_after_tone;

    /* diseqc state control */
    ad->old_diseqc = -1;
    ad->old_hiband = -1;
    ad->old_pol = -1;
    ad->dmx_source = -1;
    ad->master_source = -1;
    ad->diseqc_multi = opts.diseqc_multi;

    /* LOF setup */
    ad->diseqc_param.lnb_low = opts.lnb_low;
    ad->diseqc_param.lnb_high = opts.lnb_high;
    ad->diseqc_param.lnb_circular = opts.lnb_circular;
    ad->diseqc_param.lnb_switch = opts.lnb_switch;

    ad->adapter_timeout = opts.adapter_timeout;

    ad->strength_multiplier = opts.strength_multiplier;
    ad->snr_multiplier = opts.snr_multiplier;
    ad->force_tuner_signal = TUNER_FORCE_NO;
    ad->db_snr_map = 1.0;

    ad->drop_encrypted = opts.drop_encrypted;

    ad->lbuf = opts.adapter_buffer;
    // Slack past lbuf: content decrypt reads up to 16 bytes past the
    // last packet, keep it mapped.
    ad->buf = (unsigned char *)malloc(static_cast<size_t>(ad->lbuf + 64));

#ifndef DISABLE_PMT
    // filter for pid 0
    ad->pat_filter = -1;
    ad->sdt_filter = -1;
    ad->cat_filter = -1;
#endif
    return ad;
}

adapter *get_or_alloc_adapter(int aid) {
    adapter *&ad = a[static_cast<size_t>(aid)];
    if (!ad)
        ad = adapter_alloc();
    return ad;
}

// Adapters allocated by an option that came before -b still carry the
// previous buffer size.
void adapter_resize_buffers() {
    int i;
    for (i = 0; i < MAX_ADAPTERS; i++) {
        adapter *ad = get_adapter_slot(i);
        unsigned char *nb;
        if (!ad || !ad->buf || ad->lbuf == opts.adapter_buffer)
            continue;
        nb = (unsigned char *)realloc(
            ad->buf, static_cast<size_t>(opts.adapter_buffer + 64));
        if (!nb) {
            LOG("could not resize the buffer of adapter %d from %d to %d "
                "bytes",
                i, ad->lbuf, opts.adapter_buffer);
            continue;
        }
        LOG("adapter %d: buffer resized from %d to %d bytes", i, ad->lbuf,
            opts.adapter_buffer);
        ad->buf = nb;
        ad->lbuf = opts.adapter_buffer;
    }
}

void find_adapters() {
    static int init_find_adapter;
    if (init_find_adapter == 1)
        return;
    init_find_adapter = 1;
    a_count = 0;
#ifndef DISABLE_LINUXDVB
    find_dvb_adapter();
#endif
#ifndef DISABLE_SATIPCLIENT
    find_satip_adapter();
#endif
#ifndef DISABLE_NETCVCLIENT
    find_netcv_adapter();
#endif
#ifndef DISABLE_DDCI
    find_ddci_adapter();
#endif
}

// avoid adapter close unless all the adapters can be closed
int adapter_timeout(sockets *s) {
    int do_close = 1;
    adapter *ad = get_adapter(s->sid);
    if (!ad)
        return 1;

    if (ad->force_close)
        return 1;

    if (ad->adapter_timeout == 0) {
        LOG("Keeping adapter %d open as the initialization is slow", ad->id);
        s->rtime = getTick();
        return 0;
    }

    if (ad->type == ADAPTER_CI) {
        LOG("Keeping adapter %d open as it's a CI device", ad->id);
        s->rtime = getTick();
        return 0;
    }

    if (get_streams_for_adapter(ad->id) > 0) {
        ad->rtime = getTick();
        s->rtime = ad->rtime;
        LOG("Keeping adapter %d open as there are active streams", ad->id);
        return 0;
    }

    int64_t rtime = getTick(), max_close = rtime - ad->adapter_timeout + 2000;
    for (adapter *slave : a)
        if (slave && (slave->master_source == ad->id) && ad->enabled &&
            slave->enabled) {
            LOG("adapter %d is already used by a slave adapters %d", ad->id,
                slave->id);
            do_close = 0;
            break;
        }

    LOG("Requested adapter %d close due to timeout %d sec, result %d max_rtime "
        "%jd",
        s->sid, ad->adapter_timeout / 1000, do_close, max_close);
    if (!do_close)
        s->rtime = max_close;
    return do_close;
}

void request_adapter_close(adapter *ad) {
    ad->force_close = 1;
    sockets_force_close(ad->sock);
}

int close_adapter_for_socket(sockets *s) {
    int aid = s->sid;
    adapter *ad = get_adapter(aid);
    LOG("closing DVR socket %d pos %d aid %d", s->sock, s->id, aid);
    if (ad && (s->id == ad->sock)) {
        ad->sock = -1;
        s->sid = -1;
    }
    if (!ad)
        return 1;

    ad->rtime = getTick();
    return close_adapter(aid);
}

void adapter_set_dvr(adapter *ad) {
    ad->sock =
        sockets_add(ad->dvr, NULL, ad->id, TYPE_DVR, (socket_action)read_dmx,
                    (socket_action)close_adapter_for_socket,
                    (socket_action)adapter_timeout);
    memset(ad->buf, 0, static_cast<size_t>(ad->lbuf + 1));
    set_socket_buffer(ad->sock, (unsigned char *)ad->buf, ad->lbuf);
    if (ad->adapter_timeout > 0)
        sockets_timeout(ad->sock, ad->adapter_timeout);
    if (opts.th_priority > 0)
        set_thread_prio(opts.th_priority);
}

int init_complete = 0;
int num_adapters = 0;

int init_hw(int i) {
    int64_t st, et;
    adapter *ad;
    int rv = 0;
    if (i < 0 || i >= MAX_ADAPTERS)
        return 3;

    ad = get_adapter_slot(i);
    if (ad && ad->enabled)
        return 0;

    if (!ad)
        return 2;

    std::lock_guard<SMutex> lock(ad->mutex);
    if (is_adapter_disabled(i)) {
        LOG_AND_RETURN(
            1, "opening adapter %i failed because adapter is disabled", ad->id);
    }
    if (ad->enabled) {
        LOG_AND_RETURN(
            1, "opening adapter %i failed because adapter is already enabled",
            ad->id);
    }

    ad->id = i;
    ad->fe_sock = -1;
    ad->sock = -1;
    ad->force_close = 0;
    ad->err = 0;
    ad->dvr = -1;
    ad->fe = -1;

    ad->db = MAX_DB;

    if (opts.max_pids)
        ad->max_pids = opts.max_pids;

    st = getTick();
    if (!ad->open) {
        LOG_AND_RETURN(1,
                       "opening adapter %i failed because adapter does not "
                       "have an open method",
                       ad->id);
    }

    if ((opts.enigma || opts.demux_offset > 0) && ad->dmx_source == -1)
        ad->dmx_source = ad->fn;

    if ((rv = ad->open(ad))) {
        init_complete = 0;
        LOG_AND_RETURN(
            1, "opening adapter %i failed to open the adapter with code %d",
            ad->id, rv);
    }
    ad->enabled = 1;

    if (!ad->buf) {
        LOG_AND_RETURN(1,
                       "opening adapter %i failed because adapter the adapter "
                       "buffer was not initialized",
                       ad->id);
    }
    memset(ad->buf, 0, static_cast<size_t>(ad->lbuf + 1));
    ad->tp.clear();
    mark_pids_deleted(i, PID_STREAM_ID_UNDEFINED, NULL);
    update_pids(i);

    if (!ad->sys[0])
        ad->delsys(i, ad->fe, ad->sys);
    ad->adapter_name = ad->name(i, ad->fe);
    ad->master_sid = -1;
    ad->sid_cnt = 0;
    ad->pid_err = ad->dec_err = 0;
    ad->new_gs = 0;
    ad->force_close = 0;
    { // keep the writer protocol: ca_mask stores take ca_mask_mutex
        std::lock_guard<SMutex> mask_lock(ca_mask_mutex);
        ad->ca_mask = 0;
    }
    ad->tune_time = 0;
    ad->threshold = opts.udp_threshold;
    ad->updating_pids = false;
    ad->update_pending = false;
#ifndef DISABLE_DDCI
    ad->cat_handover_pending = false;
#endif
    ad->wait_new_stream = 0;
    ad->drop_buffer = 0;
    ad->pids_updates = 0;
    ad->rtime = getTick();
    adapter_set_dvr(ad);
    snprintf(ad->thread_name, sizeof(ad->thread_name), "AD%d", i);
    ad->thread = start_new_thread(ad->thread_name);
    set_socket_thread(ad->sock, ad->thread);
#ifndef DISABLE_PMT
    pmt_init_device(ad);
#endif
    if (ad->post_init)
        ad->post_init(ad);

    et = getTick();

    if (et - st > 1000000) {
        LOG("Slow adapter %d detected", ad->id);
        ad->adapter_timeout = 0;
    }

    //	set_sock_lock(ad->sock, &ad->mutex); // locks automatically the adapter
    // on reading from the DVR

    LOG("done opening adapter %i delivery systems: %s %s %s %s", i,
        fe_delsys_map.reverse_lookup(ad->sys[0]).data(),
        fe_delsys_map.reverse_lookup(ad->sys[1]).data(),
        fe_delsys_map.reverse_lookup(ad->sys[2]).data(),
        fe_delsys_map.reverse_lookup(ad->sys[3]).data());
    getAdaptersCount();

    if ((ad->master_source >= 0) && (ad->master_source < MAX_ADAPTERS)) {
        return init_hw(ad->master_source);
    }

    return 0;
}

int init_all_hw() {
    int i, rv;
    std::lock_guard<SMutex> lock(a_mutex);
    LOG("starting init_all_hw %d", init_complete);
    if (init_complete)
        return num_adapters;
    find_adapters();
    num_adapters = 0;
    init_complete = 1;
    for (i = 0; i < MAX_ADAPTERS; i++) {
        adapter *ad = get_adapter_slot(i);
        if (!ad ||
            ((!ad->enabled || ad->fe <= 0) &&
             ((ad->pa >= 0 && ad->fn >= 0) ||
              ad->type > ADAPTER_DVB))) // ADAPTER is intialized and not DVB
        {
            if (!(rv = init_hw(i)))
                num_adapters++;
            else if (rv != 2)
                LOG("Failed to init device %d with return value %d", i, rv);
        } else if (ad->enabled)
            num_adapters++;
    }
    if (num_adapters == 0)
        init_complete = 0;
    LOG("done init_hw %d", init_complete);
    return num_adapters;
}

// this method needs to close the adapter otherwise the adapter will be in a
// half closed state

int close_adapter(int na) {
    adapter *ad;
    init_complete = 0;
    int sock;

    ad = get_adapter_nw(na);
    if (!ad)
        return 1;

    std::lock_guard<SMutex> lock(ad->mutex);
    if (!ad->enabled) {
        return 1;
    }

    LOG("closing adapter %d  -> fe:%d dvr:%d, sock:%d, fe_sock:%d", na, ad->fe,
        ad->dvr, ad->sock, ad->fe_sock);
    // close all streams attached to this adapter
    //	close_streams_for_adapter (na, -1);
    mark_pids_deleted(na, PID_STREAM_ID_UNDEFINED, NULL);
#ifndef DISABLE_PMT
    release_cat_filter(ad);
#endif
    update_pids(na);
    ad->enabled = 0;
    if (ad->close)
        ad->close(ad);
    //      if(ad->dmx>0)close(ad->dmx);
    if (ad->fe > 0)
        close(ad->fe);
#ifndef DISABLE_PMT
    if (ad->ca_mask > 0)
        pmt_close_device(ad);
#endif
    {
        std::lock_guard<SMutex> mask_lock(ca_mask_mutex);
        ad->ca_mask = 0;
    }
    ad->fe = -1;
    ad->active_frontend = -1;
    ad->dvr = -1;
    ad->strength = 0;
    ad->snr = 0;
    ad->db = MAX_DB;
    ad->db_snr_map = 1.0;
    ad->old_diseqc = -1;
    ad->old_hiband = -1;
    ad->old_pol = -1;
    sock = ad->sock;
    ad->sock = -1;
    if (sock >= 0) // avoid locking the socket after the adapter
    {
        sockets_force_close(sock);
        set_sockets_sid(sock, -1);
    }
    LOG("done closing adapter %d", na);
    for (adapter *slave : a)
        if (slave && (slave->master_source == ad->id) && ad->enabled &&
            slave->enabled) {
            LOG("Slave adapter %d of adapter %d will be closed", slave->id,
                ad->id);
            request_adapter_close(slave);
        }
    return 1;
}

int getAdaptersCount() {
    int i, j, k;
    adapter *ad;

    int ts2 = 0, tc2 = 0, tt2 = 0, tc = 0, tt = 0, tac = 0, tat = 0;
    int fes[MAX_DVBAPI_SYSTEMS][MAX_ADAPTERS];
    int ifes[MAX_DVBAPI_SYSTEMS];
    char order[] = {SYS_DVBS2, SYS_DVBT, SYS_DVBC_ANNEX_A, SYS_DVBT2,
                    SYS_DVBC2, SYS_ATSC, SYS_DVBC_ANNEX_B};

    memset(&ifes, 0, sizeof(ifes));
    memset(&fes, 0, sizeof(fes));

    if (opts.force_sadapter)
        tuner_s2 = opts.force_sadapter;
    if (opts.force_tadapter)
        tuner_t = opts.force_tadapter;
    if (opts.force_cadapter)
        tuner_c = opts.force_cadapter;
    for (i = 0; i < MAX_ADAPTERS; i++)
        if ((ad = get_adapter_slot(i))) {
            if (!opts.force_sadapter &&
                (delsys_match(ad, SYS_DVBS) || delsys_match(ad, SYS_DVBS2))) {
                ts2++;
                fes[SYS_DVBS2][ifes[SYS_DVBS2]++] = i;
            }

            if (!opts.force_tadapter && delsys_match(ad, SYS_DVBT) &&
                !delsys_match(ad, SYS_DVBT2)) {
                tt++;
                fes[SYS_DVBT][ifes[SYS_DVBT]++] = i;
            }

            if (!opts.force_cadapter && delsys_match(ad, SYS_DVBC_ANNEX_A) &&
                !delsys_match(ad, SYS_DVBC2)) {
                tc++;
                fes[SYS_DVBC_ANNEX_A][ifes[SYS_DVBC_ANNEX_A]++] = i;
            }

            if (delsys_match(ad, SYS_DVBT2)) {
                tt2++;
                fes[SYS_DVBT2][ifes[SYS_DVBT2]++] = i;
            }

            if (delsys_match(ad, SYS_DVBC2)) {
                tc2++;
                fes[SYS_DVBC2][ifes[SYS_DVBC2]++] = i;
            }
            if (delsys_match(ad, SYS_DVBC_ANNEX_B)) {
                tac++;
                fes[SYS_DVBC_ANNEX_B][ifes[SYS_DVBC_ANNEX_B]++] = i;
            }
            if (delsys_match(ad, SYS_ATSC)) {
                tat++;
                fes[SYS_ATSC][ifes[SYS_ATSC]++] = i;
            }
        }
    if (tuner_s2 != ts2 || tuner_c2 != tc2 || tt2 != tuner_t2 ||
        tc != tuner_c || tt != tuner_t || tac != tuner_ac || tat != tuner_at) {
        if (!opts.force_sadapter)
            tuner_s2 = ts2;
        tuner_c2 = tc2;
        tuner_t2 = tt2;
        if (!opts.force_cadapter)
            tuner_c = tc;
        if (!opts.force_tadapter)
            tuner_t = tt;
        tuner_at = tat;
        tuner_ac = tac;

        memset(&fe_map, -1, sizeof(fe_map));

        k = 0;
        for (int sys : order) {
            for (j = 0; j < ifes[sys]; j++) {
                fe_map[k++] = fes[sys][j];
                LOG("FE %d mapped to Adapter %d, sys %s", k, fes[sys][j],
                    fe_delsys_map.reverse_lookup((fe_delivery_system_t)sys)
                        .data());
            }
        }
    }
    return tuner_s2 + tuner_c2 + tuner_t2 + tuner_c + tuner_t;
}

char *dump_absolute_table(adapter *ad, char *buf, int lb) {
    int i, len = 0;

    if (!absolute_switch)
        return (char *)"";
    strlcatf(buf, lb, len, " Sources Table: ");
    for (i = 0; i < MAX_SOURCES; i++)
        if (ad->absolute_table[i] > 0) {
            strlcatf(buf, lb, len, "%d->%d, ", i, ad->absolute_table[i]);
        }
    return buf;
}

void dump_adapters() {
    int i;
    adapter *ad;
    char buf[1024];
    if (!opts.log)
        return;
    memset(buf, 0, sizeof(buf));
    LOG("Dumping adapters:");
    for (i = 0; i < MAX_ADAPTERS; i++)
        if ((ad = get_adapter_nw(i)))
            LOG("%d|f: %d sid_cnt:%d master_sid:%d master_source:%d del_sys: "
                "%s,%s,%s %s",
                i, ad->tp.freq.value_or(0), ad->sid_cnt, ad->master_sid,
                ad->master_source,
                fe_delsys_map.reverse_lookup(ad->sys[0]).data(),
                fe_delsys_map.reverse_lookup(ad->sys[1]).data(),
                fe_delsys_map.reverse_lookup(ad->sys[2]).data(),
                dump_absolute_table(ad, buf, sizeof(buf)));
    dump_streams();
}

void dump_pids(int aid) {
    int i;
    bool dh = true;

    if (!opts.log)
        return;

    if (!do_dump_pids)
        return;
    adapter *p = get_adapter(aid);
    if (!p)
        return;
    for (i = 0; i < MAX_PIDS; i++)
        if (p->pids[i].flags > PID_STATE_INACTIVE) {
            if (dh)
                LOG("Dumping pids table for adapter %d, number of unknown "
                    "pids: %d",
                    aid, p->pid_err);
            dh = false;

            LOG("pid %d, fd %d, packets %d, d/c/c2 errs %d/%d/%d, flags %d, "
                "pmt %d, filter %d, sock %d, p2 %d, sids: <%s>",
                p->pids[i].pid, p->pids[i].fd, p->pids[i].packets,
                p->pids[i].dec_err, p->pids[i].cc_err, p->pids[i].cc_err2,
                p->pids[i].flags, p->pids[i].pmt, p->pids[i].filter,
                p->pids[i].sock, p->pids[i].packets2,
                iterable_to_string(p->pids[i].sid).c_str());
        }
}

// makes sure the slave and the master adapter have the same polarity, band and
// diseqc
int compare_slave_parameters(adapter *ad, transponder *tp) {
    if (!ad)
        return 0;

    // is not a slave and does not have a slave adapter
    if ((ad->master_source < 0) &&
        is_byte_array_empty(ad->used, sizeof(ad->used)))
        return 0;

    // is slave and the switch is UNICABLE/JESS - we do not care about pol and
    // band
    if ((ad->diseqc_param.switch_type == SWITCH_JESS) ||
        (ad->diseqc_param.switch_type == SWITCH_UNICABLE))
        return 0;

    // Map parameters to concrete hardware values. The LNB switch threshold
    // (hiband) is computed using the master/adapter configuration.
    int pol = (tp->pol.value_or(-1) - 1) & 1;
    int pos = (tp->diseqc.value_or(0) > 0) ? tp->diseqc.value_or(0) - 1 : 0;

    adapter *master = get_adapter_slot(ad->master_source);

    std::optional<int> hiband;
    if (tp->freq && *tp->freq > 0) {
        hiband = get_lnb_hiband(tp, master ? &master->diseqc_param
                                           : &ad->diseqc_param);
    }

    // master adapter used by slave adapters, check slave parameters if they
    // match
    if (!is_byte_array_empty(ad->used, sizeof(ad->used))) {
        int i;
        for (i = 0; i < MAX_ADAPTERS; i++)
            if (ad->used[i]) {
                adapter *ad2 = get_adapter(i);
                if (!ad2) {
                    LOG("adapter %d used is set for adapter %d but it is "
                        "disabled, "
                        "clearing",
                        ad->id, i);
                    ad->used[i] = 0;
                    continue;
                }
                if (ad2->is_incompatible(pol, hiband, pos))
                    return 1; // slave parameters conflict with the required
                              // parameters
            }
    }

    // master adapter used by slave adapters
    if (master) {
        if (master->is_incompatible(pol, hiband, pos))
            return 1; // master parameters conflict with the required parameters
    }
    LOGM("%s: adapter %d master %d (pol %d, band %d, diseqc "
         "%d) compatible with freq %d, pol %d band %d diseqc %d",
         __FUNCTION__, ad->id, master ? master->id : ad->master_source,
         ad->old_pol, ad->old_hiband, ad->old_diseqc, tp->freq.value_or(0), pol,
         hiband.value_or(-1), pos);
    return 0;
}

int source_enabled_for_adapter(adapter *ad, transponder *tp) {
    if (!absolute_switch)
        return 1;
    if (tp->sys.value_or(SYS_UNDEFINED) != SYS_DVBS &&
        tp->sys.value_or(SYS_UNDEFINED) != SYS_DVBS2)
        return 1;
    int src = tp->diseqc.value_or(0);
    if (src <= 0 || src > MAX_SOURCES)
        return 1;
    return ad->absolute_table[src - 1];
}

int get_absolute_source_for_adapter(int aid, int src, int sys) {
    adapter *ad = get_adapter_slot(aid);
    if (!ad)
        return -1;
    if (!absolute_switch)
        return src;
    if (sys != SYS_DVBS && sys != SYS_DVBS2)
        return src;
    if (src <= 0 || src > MAX_SOURCES)
        return src;
    LOG("Mapping adapter %d src %d to src %d", aid, src,
        ad->absolute_table[src - 1]);
    return ad->absolute_table[src - 1];
}

// Second-gen system spared by a first-gen request, else SYS_UNDEFINED.
// T spares T2 and C spares C2; other requests have nothing to spare.
static int second_gen_delsys(int msys) {
    if (msys == SYS_DVBT)
        return SYS_DVBT2;
    if (msys == SYS_DVBC_ANNEX_A)
        return SYS_DVBC2;
    return SYS_UNDEFINED;
}

// True when ad cannot also serve the second-gen form of msys.
static bool delsys_is_first_gen_only(adapter *ad, int msys) {
    int gen2 = second_gen_delsys(msys);
    return gen2 == SYS_UNDEFINED || !delsys_match(ad, gen2);
}

int get_free_adapter(transponder *tp) {
    int i;
    int match = 0;
    int msys = tp->sys.value_or(SYS_UNDEFINED);
    int fe = tp->fe.value_or(0);
    int passes = second_gen_delsys(msys) != SYS_UNDEFINED ? 2 : 1;
    auto narrow = [&](adapter *cand, int pass) {
        return pass > 0 || delsys_is_first_gen_only(cand, msys);
    };
    std::array<char, MAX_ADAPTERS> init_tried{};

    adapter *ad = a[0]; // If none is found then the first is the default!
    for (adapter *candidate : a)
        if (candidate && candidate->enabled) {
            ad = candidate;
            break;
        }

    if ((fe > 0) && (fe <= (int)ARRAY_SIZE(fe_map)) && (fe_map[fe - 1] >= 0) &&
        (fe_map[fe - 1] < MAX_ADAPTERS)) {
        fe = fe_map[fe - 1];
        ad = get_adapter_slot(fe);
    } else
        fe = -1;

    if (ad)
        LOG("get free adapter %d - a[%d] => e:%d m:%d sid_cnt:%d src:%d f:%d "
            "pol=%d sys: %s %s",
            tp->fe.value_or(0), ad->id, ad->enabled.load(), ad->master_sid,
            ad->sid_cnt, ad->tp.diseqc.value_or(0), ad->tp.freq.value_or(0),
            ad->tp.pol.value_or(0),
            fe_delsys_map.reverse_lookup(ad->sys[0]).data(),
            fe_delsys_map.reverse_lookup(ad->sys[1]).data())
    else
        LOG("get free adapter %d msys %s requested %s", fe,
            fe_delsys_map.reverse_lookup((fe_delivery_system_t)fe).data(),
            fe_delsys_map.reverse_lookup((fe_delivery_system_t)msys).data());

    dump_adapters();

    if (fe >= 0) {
        if (ad && delsys_match(ad, msys)) {
            match = 0;
            if (ad->sid_cnt == 0)
                match = 1;
            if (!ad->enabled || !compare_tunning_parameters(ad->id, tp))
                match = 1;
            if (match && !init_hw(fe))
                return fe;
        }
        goto noadapter;
    }
    // provide an already existing adapter
    for (i = 0; i < MAX_ADAPTERS; i++)
        if ((ad = get_adapter_nw(i)) && delsys_match(ad, msys) &&
            source_enabled_for_adapter(ad, tp))
            if (!compare_tunning_parameters(ad->id, tp))
                return i;

    // Prefer first-gen-only tuners, keeping T2/C2 tuners for second-gen
    // requests; the second pass falls back to any matching tuner.
    for (int pass = 0; pass < passes; pass++)
        for (i = 0; i < MAX_ADAPTERS; i++) {
            // first free adapter that has the same msys
            if ((ad = get_adapter_nw(i)) && ad->sid_cnt == 0 &&
                delsys_match(ad, msys) && !compare_slave_parameters(ad, tp) &&
                source_enabled_for_adapter(ad, tp) && narrow(ad, pass))
                return i;
            adapter *slot = get_adapter_slot(i);
            if (!ad && !init_tried[static_cast<size_t>(i)] &&
                delsys_match(slot, msys) &&
                !compare_slave_parameters(slot, tp) &&
                narrow(slot, pass)) // device is not initialized
            {
                ad = slot;
                init_tried[static_cast<size_t>(i)] = 1;
                if (source_enabled_for_adapter(ad, tp) && !init_hw(i))
                    return i;
            }
        }

    // No regular tuners available, check for slave tuners
    for (int pass = 0; pass < passes; pass++)
        for (i = 0; i < MAX_ADAPTERS; i++) {
            // first free slave adapter that has the same msys
            if ((ad = get_adapter_nw(i)) && ad->sid_cnt == 0 &&
                delsys_match(ad, msys) && compare_slave_parameters(ad, tp) &&
                source_enabled_for_adapter(ad, tp) && narrow(ad, pass)) {
                LOGM("get free adapter found slave adapter %d", i);
                return i;
            }
        }

noadapter:
    LOG("no adapter found for src:%d f:%d pol:%d msys:%d",
        tp->diseqc.value_or(0), tp->freq.value_or(0), tp->pol.value_or(0),
        tp->sys.value_or(SYS_UNDEFINED));
    dump_adapters();
    return -1;
}

std::string out_of_range_attrs(transponder *tp) {
    int msys = tp->sys.value_or(SYS_UNDEFINED);
    int req_fe = tp->fe.value_or(0);

    // Invalid/unmapped fe pins are ignored by get_free_adapter too, so
    // only a mapped pin can blame fe; otherwise run the global checks.
    int mapped = -1;
    if (req_fe > 0 && req_fe <= (int)ARRAY_SIZE(fe_map))
        mapped = fe_map[req_fe - 1];
    if (mapped >= 0 && mapped < MAX_ADAPTERS) {
        adapter *fad = get_adapter_slot(mapped);
        if (!fad || is_adapter_disabled(mapped) || !delsys_match(fad, msys))
            return "fe";
        if (!source_enabled_for_adapter(fad, tp))
            return "src";
        return "";
    }
    int delsys_ok = 0, src_ok = 0;
    for (int i = 0; i < MAX_ADAPTERS; i++) {
        adapter *ad = get_adapter_slot(i);
        if (!ad || is_adapter_disabled(i) || !delsys_match(ad, msys))
            continue;
        delsys_ok = 1;
        if (source_enabled_for_adapter(ad, tp))
            src_ok = 1;
    }
    if (!delsys_ok)
        return "msys";
    if (!src_ok)
        return "src";
    return "";
}

void adapter_update_threshold(adapter *ad) {
    streams *sid = NULL;
    int threshold = opts.udp_threshold;
    if (ad->sid_cnt == 1 && ad->master_sid >= 0) {
        sid = get_stream(ad->master_sid);
        if (sid && (sid->type == STREAM_RTSP_TCP || sid->type == STREAM_HTTP))
            threshold = opts.tcp_threshold;
    } else if (ad->sid_cnt > 0) {
        auto live_udp = [](int i) {
            streams *s = get_stream(i);
            return s && s->type == STREAM_RTSP_UDP;
        };
        if (!std::ranges::any_of(std::views::iota(0, MAX_STREAMS), live_udp))
            threshold = opts.tcp_threshold;
    }

    if (threshold <= 0 || threshold >= 200)
        threshold = 200;

    ad->threshold = threshold;
}

int set_adapter_for_stream(int sid, int aid) {
    adapter *ad;
    if (!(ad = get_adapter(aid)))
        return -1;
    std::lock_guard<SMutex> lock(ad->mutex);

    if (ad->master_sid == -1)
        ad->master_sid = sid;
    if (ad->sid_cnt++ == 0) // tune always first time for a stream
        ad->tp.freq = 0;

    if (ad->master_source >= 0 && ad->master_source < MAX_ADAPTERS) {
        adapter *ad2 = get_adapter_slot(ad->master_source);
        ad2->used[ad->id] = 1;
    }
    LOG("set adapter %d for sid %d m:%d s:%d", aid, sid, ad->master_sid,
        ad->sid_cnt);
    adapter_update_threshold(ad);
    return 0;
}

void adapter_commit(adapter *ad) {
    if (!ad->commit)
        return;
    if (!ad->pids_updates) {
        DEBUGM("skipping committing adapter %d as no pids were updated",
               ad->id);
        return;
    }
    LOGM("adapter_commit for adapter %d", ad->id);
    ad->pids_updates = 0;
    ad->commit(ad);
}

void close_adapter_for_stream(int sid, int aid, int close_stream) {
    adapter *ad;
    streams *s = get_sid(sid);
    if (!(ad = get_adapter(aid)))
        return;

    std::lock_guard<SMutex> lock(ad->mutex);

    if (s && s->adapter == aid)
        s->adapter = -1;
    else if (s && s->adapter != aid)
        LOG("%s adapter mismatch: got %d expected %d", __FUNCTION__,
            s->adapter.load(), aid);

    if (ad->master_sid == sid) {
        ad->master_sid = -1;
        fix_master_sid(aid);
    }
    if (ad->sid_cnt > 0)
        ad->sid_cnt--;
    LOG("closed adapter %d for sid %d m:%d sid_cnt:%d", aid, sid,
        ad->master_sid, ad->sid_cnt);
    // delete the attached PIDs as well
    if (ad->sid_cnt == 0) {
        ad->master_sid = -1;
        mark_pids_deleted(aid, PID_STREAM_ID_UNDEFINED, NULL);
        if (ad->standby && close_stream)
            ad->standby(ad);
        ad->tp.clear();

        if ((ad->master_source >= 0) && (ad->master_source < MAX_ADAPTERS)) {
            adapter *ad2 = get_adapter_slot(ad->master_source);
            if (ad2)
                ad2->used[ad->id] = 0;
            LOGM("adapter %d freed from slave adapter %d", ad2 ? ad2->id : -1,
                 ad->id);
        }
    } else
        mark_pids_deleted(aid, sid, NULL);
    update_pids(aid);
    adapter_update_threshold(ad);
    adapter_commit(ad);
}

int update_pids(int aid) {
    int i;
    int rv = 0;
    bool dp = true;
    adapter *ad;
    ad = get_adapter(aid);
    if (!ad)
        return 1;
    if (ad->err) {
        LOG("adapter %d in error state %d", aid, ad->err);
        return 1;
    }
    if (ad->updating_pids.exchange(true)) {
        ad->update_pending = true;
        LOG("ad %d, another update_pids is in progress, deferring it", aid);
        return 1;
    }

    LOGM("Updating pids for adapter %d", ad->id);
#ifndef DISABLE_PMT
    bool emulated = emulate_add_all_pids(ad);
    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_DELETED)
            pmt_pid_del(ad, ad->pids[i].pid);

    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_NEW)
            pmt_pid_add(ad, ad->pids[i].pid);
#endif

    for (i = MAX_PIDS - 1; i >= 0; i--)
        if (ad->pids[i].flags == PID_STATE_DELETED) {
            if (dp)
                dump_pids(ad->id);
            dp = false;

            if (ad->pids[i].fd > 0) {
                if (ad->active_pids > 0)
                    ad->active_pids--;
                if (ad->del_filters &&
                    ad->del_filters(ad, ad->pids[i].fd, ad->pids[i].pid)) {
                    LOG0("failed to remove pid %d, reporting error",
                         ad->pids[i].pid);
                    rv = 1;
                }
            }
            ad->pids[i].fd = 0;
            ad->pids[i].filter = -1;
            ad->pids[i].pmt = -1;
            ad->pids[i].order = 0;
            ad->pids[i].flags = 0;
            ad->pids[i].packets2 = 0;
            ad->pids[i].packets = 0;
#ifndef DISABLE_DDCI
            // A handover with no room for CAT/TDT can now retry.
            if (ad->cat_handover_pending)
                ad->update_pending = true;
#endif
        }

#ifndef DISABLE_PMT
    // An emulated pid that found the table full gets the slots freed above
    if (!emulated) {
        emulate_add_all_pids(ad);
        for (i = 0; i < MAX_PIDS; i++)
            if (ad->pids[i].flags == PID_STATE_NEW)
                pmt_pid_add(ad, ad->pids[i].pid);
    }
#endif

    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_NEW) {
            if (dp)
                dump_pids(ad->id);
            dp = false;
            if (ad->max_pids && (ad->max_pids < ad->active_pids)) {
                LOG("maximum number of pids %d out of %d reached",
                    ad->active_pids, ad->max_pids);
                break;
            }

            if (ad->pids[i].fd <= 0) {
                int pid = ad->pids[i].pid;
                // For pids=all emulation add just the PAT pid. process_pmt will
                // add the other pids
                if (opts.emulate_pids_all && pid == 8192)
                    ad->pids[i].fd = -1;
                else if (ad->set_pid &&
                         (ad->pids[i].fd = ad->set_pid(ad, pid)) < 0) {
                    ad->max_pids = ad->max_active_pids - 1;
                    if (ad->max_pids < MIN_ADAPTER_PIDS)
                        ad->max_pids = MIN_ADAPTER_PIDS;
                    LOG0("Maximum pid filter reached, lowering the value to %d",
                         ad->max_pids);
                    if (ad->active_pids < MIN_ADAPTER_PIDS) {
                        LOG0("failed to add pid %d with only %d active pids, "
                             "reporting error",
                             pid, ad->active_pids);
                        rv = 1;
                    }
                    break;
                }
                ad->active_pids++;
                if (ad->max_active_pids < ad->active_pids)
                    ad->max_active_pids = ad->active_pids;
            }
            ad->pids[i].flags = PID_STATE_ACTIVE;
            if (ad->pids[i].pid == 0)
                ad->pat_processed = 0;
            ad->pids[i].packets = 0;
            ad->pids[i].packets2 = 0;
            ad->pids[i].cc = -1;
            ad->pids[i].cc1 = -1;
            ad->pids[i].cc2 = -1;
            ad->pids[i].cc_err = 0;
            ad->pids[i].cc_err2 = 0;
            ad->pids[i].dec_err = 0;
        }

#ifndef DISABLE_PMT
    // Migrate active PES/TS PIDs to a PSI section filter once a filter or
    // active PMT ECM entry matches, avoiding Broadcom recpump stalls.
    if (ad->type == ADAPTER_DVB &&
        opts.use_demux_device >= USE_PES_FILTERS_AND_DVR && ad->del_filters &&
        ad->set_pid) {
        for (i = 0; i < MAX_PIDS; i++) {
            SPid *p = &ad->pids[i];
            if (p->flags != PID_STATE_ACTIVE || p->fd <= 0 || p->sock >= 0 ||
                p->pid >= 8192)
                continue;
            if (p->filter < 0 && !pmt_is_ecm_pid(ad, p->pid))
                continue;
            std::vector<SPid *> demux_siblings;
            bool sibling_del_failed = false;
            if (opts.use_demux_device == USE_PES_FILTERS_AND_DEMUX &&
                p->fd == ad->dvr && p->pid == ad->demux_pes_pid &&
                ad->active_demux_pids > 1) {
                for (int j = 0; j < MAX_PIDS; j++) {
                    SPid *q = &ad->pids[j];
                    if (q != p && q->flags == PID_STATE_ACTIVE &&
                        q->fd == ad->dvr && q->sock < 0 && q->pid < 8192) {
                        if (ad->del_filters(ad, q->fd, q->pid)) {
                            LOG0("failed to remove sibling pid %d during PSI "
                                 "migration",
                                 q->pid);
                            sibling_del_failed = true;
                            rv = 1;
                            break;
                        }
                        demux_siblings.push_back(q);
                    }
                }
            }
            int del_rv = 0;
            // Only remove primary if draining siblings freed the primary slot.
            if (sibling_del_failed ||
                (opts.use_demux_device == USE_PES_FILTERS_AND_DEMUX &&
                 p->fd == ad->dvr && p->pid == ad->demux_pes_pid &&
                 ad->active_demux_pids > 1)) {
                del_rv = -1;
                rv = 1;
            } else {
                LOG("Migrating active PID %d on adapter %d to PSI section "
                    "filter (filter %d)",
                    p->pid, ad->id, p->filter);
                del_rv = ad->del_filters(ad, p->fd, p->pid);
                if (del_rv) {
                    LOG0("failed to remove pid %d during PSI migration",
                         p->pid);
                    rv = 1;
                }
            }
            for (SPid *q : demux_siblings) {
                int q_fd = ad->set_pid(ad, q->pid);
                if (q_fd < 0) {
                    LOG0("failed to restore pid %d after PSI migration",
                         q->pid);
                    q->fd = 0;
                    q->flags = PID_STATE_NEW;
                    if (ad->active_pids > 0)
                        ad->active_pids--;
                    ad->update_pending = true;
                    rv = 1;
                } else {
                    q->fd = q_fd;
                }
            }
            if (del_rv) {
                ad->update_pending = true;
                continue;
            }
            int new_fd = ad->set_pid(ad, p->pid);
            if (new_fd < 0) {
                LOG0("failed to set PSI filter for pid %d on adapter %d",
                     p->pid, ad->id);
                p->fd = 0;
                p->flags = PID_STATE_NEW;
                if (ad->active_pids > 0)
                    ad->active_pids--;
                ad->update_pending = true;
                rv = 1;
            } else {
                p->fd = new_fd;
            }
        }
    }
#endif

    ad->pids_updates++;
    sort_pids(ad->id);
    ad->updating_pids = false;
#ifndef DISABLE_PMT
    // Elect after the guard clears so nested pid updates run fully.
    pmt_pid_updated_pids(ad);
#endif
    return rv;
}

// Called by the adapter thread with ad->mutex held.
void run_pending_update(adapter *ad) {
    if (!ad->update_pending.exchange(false))
        return;
#ifndef DISABLE_DDCI
    if (ad->cat_handover_pending.exchange(false))
        ddci_apply_cat_handover(ad);
#endif
    update_pids(ad->id);
}

void post_tune(adapter *ad) {
#if !defined(DISABLE_PMT)
    int aid = ad->id;
    LOGM("adapter post_tune: aid %d", aid);
#endif
#ifndef DISABLE_PMT
    // If we're not requesting all PIDs, add default PIDs unless they've been
    // explicitly added. CI adapters only need pid 0, for the generated PAT.
    SPid *p_all = find_pid(aid, 8192);
    if (!p_all || p_all->flags == PID_STATE_DELETED) {
        for (auto &pid : DEFAULT_PIDS) {
            if (ad->type == ADAPTER_CI && pid != 0)
                continue;
            SPid *p = find_pid(aid, pid);
            if (!p || p->flags == PID_STATE_DELETED) {
                LOG("Adding pid %d to the list of pids as not explicitly added "
                    "for adapter %d",
                    pid, aid);
                mark_pid_add(PID_STREAM_ID_UNDEFINED, aid, pid);
            }
        }
    }
    pmt_tune(ad);
#endif
}

// Stores the RTSP error body on the stream; caller holds sid->mutex.
static void set_play_error(int sid, const char *body) {
    streams *ss = get_sid_nw(sid);
    if (ss)
        ss->rtsp_error = body;
}

int tune(int aid, int sid) {
    adapter *ad = get_adapter(aid);
    int rv = 0, flush_data = 0;

    LOGM("adapter tune: sid %d aid %d => sock: %d ", sid, aid,
         ad ? ad->sock : -1);

    if (!ad)
        return -500;

    std::unique_lock<SMutex> lock(ad->mutex);

    if (sid == ad->master_sid && ad->do_tune) {
        ad->tp.diseqc_param = ad->diseqc_param;

        rv = ad->tune(ad->id, &ad->tp);
        if (rv == -403)
            set_play_error(sid, "Out-of-Range: freq");
        ad->status = -1;
        ad->status_cnt = 0;
        ad->wait_new_stream = 1;
        ad->strength = 0;
        ad->snr = 0;
        ad->db = MAX_DB;
        flush_data = 1;
        ad->is_t2mi = 0;
        ad->drop_buffer = 1; // read_dmx() flushes the existing buffer
        ad->rlen = 0;
        if (ad->sid_cnt > 1) // the master changed the frequency
        {
            // close_stream() locks each stream, which comes before the
            // adapter in the lock order: close them without it
            lock.unlock();
            close_streams_for_adapter(aid, sid);
            lock.lock();
            if (!ad->enabled) // closed meanwhile
                return -500;
            if (update_pids(aid)) {
                ad->do_tune = 0;
                // Keep the hardware error like the path below does.
                if (rv >= 0) {
                    set_play_error(sid, "No-More: pids");
                    return -503;
                }
            }
        }
        post_tune(ad);
    } else
        LOG("not tuning for sid %d (do_tune=%d, master_sid=%d)", sid,
            ad->do_tune, ad->master_sid);
    if (rv < 0)
        mark_pids_deleted(aid, sid, NULL);
    if (update_pids(aid)) {
        ad->do_tune = 0;
        // Keep the hardware error: pid cleanup after a failed tune is noise.
        if (rv >= 0) {
            set_play_error(sid, "No-More: pids");
            return -503;
        }
    }
    if (flush_data) {
        ad->tune_time = getTick();
        set_socket_iteration(ad->sock, 0);
    }
    adapter_commit(ad);
    ad->do_tune = 0;
    return rv;
}

SPid *find_pid(int aid, int p) {
    int i;
    adapter *ad = get_adapter(aid);

    if (!ad)
        return NULL;

    // Scan the whole table: update_pids mutates flags mid-pass and only
    // re-sorts at the end, so stopping at the first INACTIVE slot can miss.
    for (i = 0; i < MAX_PIDS; i++) {
        if ((ad->pids[i].flags > PID_STATE_INACTIVE) && (ad->pids[i].pid == p))
            return &ad->pids[i];
    }
    return NULL;
}

int spid_has_client_sid(SPid *p) {
    if (!p)
        return 0;
    for (int sid : p->sid)
        if (sid >= 0 && sid < MAX_STREAMS)
            return 1;
    return 0;
}

void mark_pid_deleted(int aid, int sid, int _pid, SPid *p) {
    if (!p)
        p = find_pid(aid, _pid);
    if (!p)
        return;

    if (sid == PID_STREAM_ID_UNDEFINED) // delete all sids and the pid
    {
        if (p->flags != PID_STATE_INACTIVE)
            p->flags = PID_STATE_DELETED;
        p->sid.clear();
        p->requested.clear();
        p->order = 0;
        return;
    }
    // sid != -1
    p->sid.erase(sid);
    p->requested.erase(sid);
    if (!spid_has_client_sid(p))
        p->order = 0;
    bool is_empty = p->sid.empty();
    int keep = 0;

#ifndef DISABLE_PMT
    if (is_empty && p->filter != -1 && p->flags > PID_STATE_INACTIVE)
        keep = get_active_filters_for_pid(
            p->filter, aid, _pid,
            FILTER_ADD_REMOVE); // 0 - no filter with type ADD_REMOVE
#endif

    if (is_empty && (p->flags != PID_STATE_INACTIVE) && !keep)
        p->flags = PID_STATE_DELETED;
}

void mark_pids_deleted(int aid, int sid,
                       const char *pids) // pids==NULL -> delete all pids
{
    int i, pid;
    adapter *ad;

    ad = get_adapter(aid);
    if (!ad)
        return;

    LOG("deleting pids on adapter %d, sid %d, pids=%s", aid, sid,
        pids ? pids : "NULL");

    // If "delpids=all" provided, delete all the pids for this stream
    if (pids && strstr(pids, "all")) {
        LOG("deleting all the pids on adapter %d, sid %d, pids=%s", aid, sid,
            pids);
        pids = NULL;
    }

    if (pids) {
        auto arg = split(pids, ',');
        for (const auto &pid_sv : arg) {
            pid = parse_int(pid_sv, -1);
            mark_pid_deleted(aid, sid, pid, NULL);
        }
        return;
    }

    for (i = 0; i < MAX_PIDS; i++)
        mark_pid_deleted(aid, sid, ad->pids[i].pid, &ad->pids[i]);
}

int mark_pid_add(int sid, int aid, int _pid) {
    adapter *ad;
    int i;
    ad = get_adapter(aid);
    SPid *p;
    if (!ad || _pid < 0 || _pid > 8192)
        return -1;
    // check if the pid already exists, if yes add the sid
    if ((p = find_pid(aid, _pid))) {
        LOG("found already existing pid %d flags %d", _pid, p->flags);
        if (sid != PID_STREAM_ID_UNDEFINED) {
            int had_client = spid_has_client_sid(p);
            p->sid.insert(sid);
            if (!had_client && spid_has_client_sid(p))
                p->order = ad->next_pid_order();
        }
        if (p->flags == PID_STATE_DELETED)
            p->flags = PID_STATE_NEW;
        return 0;
    }
    // add the new pid in a new position
    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_INACTIVE) {
            ad->pids[i].flags = PID_STATE_NEW;
            ad->pids[i].pid = _pid;
            ad->pids[i].sid.clear();
            ad->pids[i].requested.clear();
            ad->pids[i].order = 0;
            if (sid != PID_STREAM_ID_UNDEFINED)
                ad->pids[i].sid.insert(sid);
            if (spid_has_client_sid(&ad->pids[i]))
                ad->pids[i].order = ad->next_pid_order();
            ad->pids[i].pmt = -1;
            ad->pids[i].filter = -1;
            ad->pids[i].sock = -1;
            return 0;
        }
    LOG("MAX_PIDS (%d) reached for adapter %d in adding PID: %d", MAX_PIDS, aid,
        _pid);
    dump_pids(aid);
    dump_adapters();
    return -1;
}

int get_lnb_hiband(transponder *tp, diseqc *diseqc_param) {
    if (tp->pol.value_or(0) > 2 && diseqc_param->lnb_circular > 0)
        return 0;
    if (diseqc_param->lnb_switch > 0 &&
        tp->freq.value_or(0) > diseqc_param->lnb_switch)
        return 1;
    return 0;
}

int get_lnb_int_freq(transponder *tp, diseqc *diseqc_param) {
    int freq = tp->freq.value_or(0);

    if (tp->pol.value_or(0) > 2 && diseqc_param->lnb_circular > 0)
        return (freq - diseqc_param->lnb_circular);
    if (diseqc_param->lnb_switch > 0 && freq > diseqc_param->lnb_switch)
        return (freq - diseqc_param->lnb_high);
    return abs(freq - diseqc_param->lnb_low);
}

// True unless tp pins a mapped fe= that belongs to a different adapter
bool fe_pin_matches_adapter(int aid, const transponder *tp) {
    int fe = tp->fe.value_or(0);
    if (fe <= 0 || fe > static_cast<int>(std::size(fe_map)))
        return true;
    int mapped = fe_map[fe - 1];
    return mapped < 0 || mapped >= MAX_ADAPTERS || mapped == aid;
}

// Field-by-field transponder difference; diseqc is the resolved
// source for tp, already absolute in stored adapter parameters.
static int transponder_fields_differ(transponder *tp, transponder *old,
                                     std::optional<int> src) {
    auto tp_sys = tp->sys.value_or(SYS_UNDEFINED);
    auto old_sys = old->sys.value_or(SYS_UNDEFINED);
    if ((abs(tp->freq.value_or(0) - old->freq.value_or(0)) > 1000) ||
        tp->plp_isi != old->plp_isi || src != old->diseqc ||
        (tp_sys != SYS_UNDEFINED && tp_sys != old_sys) ||
        (tp->pol.value_or(0) > 0 && tp->pol != old->pol) ||
        (tp->sr.value_or(0) > 1000 && old->sr.value_or(0) > 1000 &&
         tp->sr != old->sr) ||
        (tp->mtype.value_or(QAM_AUTO) != 6 &&
         old->mtype.value_or(QAM_AUTO) != 6 && tp->mtype != old->mtype))
        return 1;
    return 0;
}

int compare_tunning_parameters(int aid, transponder *tp) {
    adapter *ad = get_adapter(aid);
    if (!ad)
        return -1;

    auto tp_sys = tp->sys.value_or(SYS_UNDEFINED);
    auto ad_sys = ad->tp.sys.value_or(SYS_UNDEFINED);
    LOGM("new parameters: f:%d, plp/isi:%d, diseqc:%d, pol:%d, sr:%d, "
         "mtype:%d, sys:%d",
         tp->freq.value_or(0), tp->plp_isi.value_or(-1), tp->diseqc.value_or(0),
         tp->pol.value_or(0), tp->sr.value_or(0), tp->mtype.value_or(QAM_AUTO),
         tp_sys);
    LOGM("old parameters: f:%d, plp/isi:%d, diseqc:%d, pol:%d, sr:%d, "
         "mtype:%d, sys:%d",
         ad->tp.freq.value_or(0), ad->tp.plp_isi.value_or(-1),
         ad->tp.diseqc.value_or(0), ad->tp.pol.value_or(0),
         ad->tp.sr.value_or(0), ad->tp.mtype.value_or(QAM_AUTO), ad_sys);
    return transponder_fields_differ(
        tp, &ad->tp,
        get_absolute_source_for_adapter(aid, tp->diseqc.value_or(0), tp_sys));
}

int sync_pids(int sid, int aid, transponder *tp) {
    adapter *ad = get_adapter(aid);
    if (!ad)
        return -1;

    for (int i = 0; i < MAX_PIDS; i++) {
        if (ad->pids[i].flags > PID_STATE_INACTIVE) {
            if (ad->pids[i].has_stream(sid)) {
                if (!tp->pids.contains(ad->pids[i].pid)) {
                    mark_pid_deleted(aid, sid, ad->pids[i].pid, &ad->pids[i]);
                }
            }
        }
    }

    for (int pid : tp->pids) {
        SPid *p = find_pid(aid, pid);
        if (!p || !p->has_stream(sid) || p->flags == PID_STATE_DELETED) {
            if (mark_pid_add(sid, aid, pid) < 0) {
                return -1;
            }
            p = find_pid(aid, pid);
        }
        if (p)
            p->requested.insert(sid);
    }
    return 0;
}

int set_adapter_parameters(int aid, int sid, transponder *tp) {
    adapter *ad = get_adapter(aid);

    if (!ad)
        return -1;

    LOG("setting DVB parameters for adapter %d - master_sid %d sid %d old f:%d",
        aid, ad->master_sid, sid, ad->tp.freq.value_or(0));
    std::lock_guard<SMutex> lock(ad->mutex);
    if (ad->master_sid == -1)
        ad->master_sid = sid; // master sid was closed

    ad->do_tune = 0;
    if (compare_tunning_parameters(aid, tp)) {
        // Slave sid retuning a busy adapter: -2 (busy) vs -1 (pids).
        if (sid != ad->master_sid) {
            LOG("secondary stream requested tune, not gonna happen ad: f:%d sr:%d pol:%d plp/isi:%d src:%d mod %d -> \
			new: f:%d sr:%d pol:%d plp/isi:%d src:%d mod %d",
                ad->tp.freq.value_or(0), ad->tp.sr.value_or(0),
                ad->tp.pol.value_or(0), ad->tp.plp_isi.value_or(0),
                ad->tp.diseqc.value_or(0), ad->tp.mtype.value_or(QAM_AUTO),
                tp->freq.value_or(0), tp->sr.value_or(0), tp->pol.value_or(0),
                tp->plp_isi.value_or(0), tp->diseqc.value_or(0),
                tp->mtype.value_or(QAM_AUTO));
            return -2;
        }
        ad->do_tune = 1;
        mark_pids_deleted(aid, PID_STREAM_ID_UNDEFINED, NULL);
        if (update_pids(aid)) {
            ad->do_tune = 0;
            return -1;
        }
    }

    copy_dvb_parameters(tp, &ad->tp);
    // FE= is not specified by the client
    if (ad->tp.fe.value_or(0) < 1) {
        ad->tp.diseqc =
            get_absolute_source_for_adapter(ad->id, ad->tp.diseqc.value_or(0),
                                            ad->tp.sys.value_or(SYS_UNDEFINED));
    }

    if (sync_pids(sid, aid, &ad->tp) < 0)
        return -1;

    return 0;
}

adapter *get_adapter1(int aid, const char *file, int line) {
    adapter *ad = get_adapter_nw(aid);
    if (!ad)
        LOG("%s:%d: get_adapter returns NULL for adapter_id %d", file, line,
            aid);
    return ad;
}

inline adapter *get_configured_adapter_nw(int aid) {
    if (aid < 0 || aid >= MAX_ADAPTERS || disabled[aid])
        return NULL;
    return get_adapter_slot(aid);
}

char *itoa_positive(char *dest, int val) {
    dest[0] = 0;
    if (val >= 0)
        sprintf(dest, "%d", val);
    return dest;
}

char *get_stream_pids(int s_id, char *dest, int max_size);
char *describe_adapter(int sid, int aid, char *dad, size_t ld) {
    int use_ad, len;
    transponder *t;
    adapter *ad;
    streams *ss;
    char plp_isi[11], ds[11]; // a positive int: 10 digits and the NUL
    int status = 1, strength = 255, snr = 15;

    ss = get_sid(sid);
    ad = get_adapter_nw(aid);
    // tune() and the signal thread change these values under the lock
    std::unique_lock<SMutex> lock;
    if (ad)
        lock = std::unique_lock<SMutex>(ad->mutex);

    use_ad = 1;
    if (!ad || (ss && !ss->do_play)) {
        if (aid < 0)
            aid = 0;
        if (!ss)
            return (char *)"";
        t = &ss->tp;
        use_ad = 0;
    } else
        t = &ad->tp;
    memset(dad, 0, ld);

    if (use_ad) {
        if (ad->status < 0) {
            status = 1;
            snr = 15;
            strength = 255;
        } else {
            strength = ad->strength;
            snr = ad->snr;
            if (snr > 15)
                snr = snr >> 4;
            status = (ad->status & FE_HAS_LOCK) > 0;

            if (strength > 255 || strength < 0)
                strength = 1;
            if (snr > 15 || snr < 0)
                snr = 1;
        }
    }
    if (!t->sys || t->sys == SYS_UNDEFINED)
        len = snprintf(dad, ld,
                       "ver=1.0;src=1;tuner=%d,0,0,0,0,,,,,,,;pids=", aid + 1);
    else if (t->sys == SYS_DVBS || t->sys == SYS_DVBS2)
        len = snprintf(
            dad, ld,
            "ver=1.0;src=%d;tuner=%d,%d,%d,%d,%d,%s,%s,%s,%s,%s,%d,%s;pids=",
            t->diseqc.value_or(0),
            (ad && ad->tp.fe.value_or(0) > 0) ? ad->tp.fe.value_or(0) : aid + 1,
            strength, status, snr, t->freq.value_or(0) / 1000,
            fe_pol_map.reverse_lookup(t->pol.value_or(0)).data(),
            fe_delsys_map.reverse_lookup(t->sys.value_or(SYS_UNDEFINED)).data(),
            fe_modulation_map.reverse_lookup(t->mtype.value_or(QAM_AUTO))
                .data(),
            fe_pilot_map.reverse_lookup(t->plts.value_or(PILOT_AUTO)).data(),
            fe_rolloff_map.reverse_lookup(t->ro.value_or(ROLLOFF_AUTO)).data(),
            t->sr.value_or(0) / 1000,
            fe_fec_map.reverse_lookup(t->fec.value_or(FEC_AUTO)).data());
    else if (t->sys == SYS_DVBT || t->sys == SYS_DVBT2)
        len = snprintf(
            dad, ld,
            "ver=1.1;tuner=%d,%d,%d,%d,%.2f,%d,%s,%s,%s,%s,%s,%s,%d,%d;pids=",
            (ad && ad->tp.fe.value_or(0) > 0) ? ad->tp.fe.value_or(0) : aid + 1,
            strength, status, snr, (double)t->freq.value_or(0) / 1000.0,
            t->bw.value_or(8000000) / 1000000,
            fe_delsys_map.reverse_lookup(t->sys.value_or(SYS_UNDEFINED)).data(),
            fe_tmode_map
                .reverse_lookup(t->tmode.value_or(TRANSMISSION_MODE_AUTO))
                .data(),
            fe_modulation_map.reverse_lookup(t->mtype.value_or(QAM_AUTO))
                .data(),
            fe_gi_map.reverse_lookup(t->gi.value_or(GUARD_INTERVAL_AUTO))
                .data(),
            fe_fec_map.reverse_lookup(t->fec.value_or(FEC_AUTO)).data(),
            itoa_positive(plp_isi, t->plp_isi.value_or(-1)),
            t->t2id.value_or(0), t->sm.value_or(0));
    else
        len = snprintf(
            dad, ld,
            "ver=1.2;tuner=%d,%d,%d,%d,%.2f,%d,%s,%s,%d,%d,%s,%s,%s;pids=",
            (ad && ad->tp.fe.value_or(0) > 0) ? ad->tp.fe.value_or(0) : aid + 1,
            strength, status, snr, (double)t->freq.value_or(0) / 1000.0,
            t->bw.value_or(8000000) / 1000000,
            fe_delsys_map.reverse_lookup(t->sys.value_or(SYS_UNDEFINED)).data(),
            fe_modulation_map.reverse_lookup(t->mtype.value_or(QAM_AUTO))
                .data(),
            t->sr.value_or(0) / 1000, t->c2tft.value_or(0),
            itoa_positive(ds, t->ds.value_or(-1)),
            itoa_positive(plp_isi, t->plp_isi.value_or(-1)),
            fe_inversion_map
                .reverse_lookup(t->inversion.value_or(INVERSION_AUTO))
                .data());

    if (len >= static_cast<int>(ld)) // truncated, no room for the pids
        return dad;
    if (use_ad) {
        if (!*get_stream_pids(sid, dad + len, static_cast<int>(ld) - len))
            strlcatf(dad, ld, len, "%s", "none");
    }

    if (!use_ad) {
        if (t->pids.contains(8192))
            strlcatf(dad, ld, len, "%s", "all");
        else if (!t->pids.empty()) {
            std::string pids_str = iterable_to_string(t->pids);
            strlcatf(dad, ld, len, "%s", pids_str.c_str());
        } else
            strlcatf(dad, ld, len, "%s", "none");
    }

    LOGM("describe_adapter: sid %d, aid %d => %s", sid, aid, dad);

    return dad;
}

// sorting the pid list in order to get faster the pids that are frequestly used
// the enabled pids will always be in front of the array
void sort_pids(int aid) {
    int b, i;
    SPid pp;
    SPid *p;
    adapter *ad = get_adapter(aid);

    if (!ad)
        return;
    p = ad->pids;
    b = 1;
    while (b) {
        b = 0;
        for (i = 0; i < MAX_PIDS - 1; i++) {
            if (p[i + 1].flags ==
                PID_STATE_INACTIVE) // do not exchange inactive pids
                continue;
            if (p[i].flags == PID_STATE_INACTIVE ||
                p[i].packets < p[i + 1].packets) {
                b = 1;
                std::swap(p[i], p[i + 1]);
            }
        }
    }
}

void free_all_adapters() {
    int i;
    sockets_del(sock_signal);
    for (i = 0; i < MAX_ADAPTERS; i++) {
        adapter *ad = get_adapter_slot(i);
        if (ad && ad->enabled) {
            ad->adapter_timeout = opts.adapter_timeout;
            close_adapter(i);
        }
    }

    for (adapter *&slot : a)
        if (slot) {
            adapter *ad = slot;
            if (ad->free)
                ad->free(ad);
            if (ad->buf)
                free(ad->buf);
            delete ad;
            slot = NULL;
        }

#ifndef DISABLE_NETCVCLIENT
    fprintf(stderr, "\n\nREEL: recv_exit\n");
    if (opts.netcv_if && recv_exit())
        LOG("Netceiver exit failed");
#endif
}
char is_adapter_disabled(int i) {
    if (i >= 0 && i < MAX_ADAPTERS)
        return disabled[i];
    return 1;
}

void set_disable(int i, bool v) {
    if (i >= 0 && i < MAX_ADAPTERS)
        disabled[i] = v;
}

void enable_adapters(char *o) {
    int i, st, end, j;
    if (!o)
        return;
    for (i = 0; i < MAX_ADAPTERS; i++)
        set_disable(i, 1);

    auto arg = split(o, ',');
    for (const auto &arg_item : arg) {
        size_t sep_pos = arg_item.find('-');
        if (sep_pos == std::string_view::npos) {
            st = parse_int(arg_item, -1);
            set_disable(st, 0);
        } else {
            st = parse_int(arg_item.substr(0, sep_pos), -1);
            end = parse_int(arg_item.substr(sep_pos + 1), -1);
            for (j = st; j <= end; j++)
                set_disable(j, 0);
        }
    }
}

void set_unicable_adapters(char *o, int type) {
    int a_id, slot, freq, pin, o13v;
    adapter *ad;
    if (!o)
        return;
    auto arg = split(o, ',');
    for (const auto &token : arg) {
        a_id = parse_int(token, -1);
        if (a_id < 0 || a_id >= MAX_ADAPTERS)
            continue;

        ad = get_or_alloc_adapter(a_id);

        size_t colon_pos = token.find(':');
        size_t dash_pos = token.find('-');

        if (colon_pos == std::string_view::npos ||
            dash_pos == std::string_view::npos)
            continue;

        std::string_view sub_dash = token.substr(dash_pos);
        if (sub_dash.size() > 1 && sub_dash[1] == '*') {
            o13v = 1;
            dash_pos++; // Skip the '*'
        } else {
            o13v = 0;
        }

        slot = parse_int(token.substr(colon_pos + 1), -1);
        freq = parse_int(token.substr(dash_pos + 1), -1);
        if (slot < 0 || freq < 0)
            continue;

        size_t next_dash_pos = token.find('-', dash_pos + 1);
        pin = TP_VALUE_UNSET;
        if (next_dash_pos != std::string_view::npos) {
            pin = parse_int(token.substr(next_dash_pos + 1), TP_VALUE_UNSET);
        }

        ad->diseqc_param.uslot = slot;
        ad->diseqc_param.ufreq = freq;
        ad->diseqc_param.switch_type = type;
        ad->diseqc_param.pin = pin;
        ad->diseqc_param.only13v = o13v;
        LOG("Setting %s adapter %d slot %d freq %d pin %d",
            type == SWITCH_UNICABLE ? "unicable" : "jess", a_id, slot, freq,
            pin);
    }
}

void set_diseqc_adapters(char *o) {
    int a_id, fast, committed_no, uncommitted_no;
    uint8_t addr;
    adapter *ad;
    if (!o)
        return;
    auto arg = split(o, ',');
    for (const auto &token : arg) {
        if (!token.empty() && token[0] == '*') {
            ad = NULL;
            a_id = -1;
        } else {
            a_id = parse_int(token, -1);
            if (a_id < 0 || a_id >= MAX_ADAPTERS)
                continue;

            ad = get_or_alloc_adapter(a_id);
        }

        size_t colon_pos = token.find(':');
        size_t dash_pos = token.find('-');
        if (colon_pos == std::string_view::npos ||
            dash_pos == std::string_view::npos)
            continue;

        size_t offset = colon_pos + 1;
        fast = 0;
        addr = 0x10;
        while (offset < token.size() &&
               (token[offset] == '*' || token[offset] == '@' ||
                token[offset] == '.')) {
            if (token[offset] == '*') {
                fast = 1;
            } else if (token[offset] == '@') {
                addr = 0;
            } else if (token[offset] == '.') {
                addr = 0x11;
            }
            offset++;
        }

        committed_no = parse_int(token.substr(offset), -1);
        uncommitted_no = parse_int(token.substr(dash_pos + 1), -1);
        if (committed_no < 0 || uncommitted_no < 0)
            continue;

        if (ad) {
            ad->diseqc_param.fast = fast;
            ad->diseqc_param.addr = addr;
            ad->diseqc_param.committed_no = committed_no;
            ad->diseqc_param.uncommitted_no = uncommitted_no;
        } else {
            opts.diseqc_fast = fast;
            opts.diseqc_addr = addr;
            opts.diseqc_committed_no = committed_no;
            opts.diseqc_uncommitted_no = uncommitted_no;
            for (adapter *target : a)
                if (target) {
                    target->diseqc_param.fast = fast;
                    target->diseqc_param.addr = addr;
                    target->diseqc_param.committed_no = committed_no;
                    target->diseqc_param.uncommitted_no = uncommitted_no;
                }
        }
        LOG("Setting diseqc adapter %d fast %d addr 0x%02x committed_no %d "
            "uncommitted_no %d",
            a_id, fast, addr, committed_no, uncommitted_no);
    }
}

void set_absolute_src(char *o) {
    int src, inp, pos, range;
    adapter *ad;
    if (!o)
        return;

    auto arg = split(o, ',');
    for (std::string_view token : arg) {
        size_t colon1 = token.find(':');
        if (colon1 == std::string_view::npos)
            continue;
        size_t colon2 = token.find(':', colon1 + 1);
        if (colon2 == std::string_view::npos)
            continue;

        src = parse_int(token, -1);
        inp = parse_int(token.substr(colon1 + 1), -1);
        pos = parse_int(token.substr(colon2 + 1), -1);

        range = src;
        size_t dash = token.find('-');
        if (dash != std::string_view::npos && dash < colon1) {
            range = parse_int(token.substr(dash + 1), -1);
        }

        if (src < 0 || src >= MAX_SOURCES)
            continue;
        if (range < 0 || range >= MAX_SOURCES)
            continue;
        if (pos < 0 || pos >= 15)
            continue;
        if (inp < 0 || inp >= MAX_ADAPTERS)
            continue;
        int cnt = 1;
        while (src <= range) {
            LOG("Setting source %d (src=%d) to adapter %d position %d", src,
                src + 1, inp, pos + cnt - 1);
            ad = get_or_alloc_adapter(inp);

            ad->absolute_table[src] = pos + cnt;
            src++;
            cnt++;
        }
        absolute_switch = 1;
    }
}

void set_diseqc_multi(char *o) {
    int a_id, position;
    adapter *ad;
    if (!o)
        return;
    auto arg = split(o, ',');
    for (std::string_view token : arg) {
        if (!token.empty() && token[0] == '*') {
            ad = NULL;
            a_id = -1;
        } else {
            a_id = parse_int(token, -1);
            if (a_id < 0 || a_id >= MAX_ADAPTERS)
                continue;

            ad = get_or_alloc_adapter(a_id);
        }

        size_t colon = token.find(':');
        if (colon == std::string_view::npos)
            continue;
        position = parse_int(token.substr(colon + 1), -1);
        if (position < 0)
            continue;
        if (ad) {
            ad->diseqc_multi = position;
        } else {
            opts.diseqc_multi = position;
            for (adapter *target : a)
                if (target) {
                    target->diseqc_multi = position;
                }
        }
        LOG("Setting diseqc multi adapter %d position %d", a_id, position);
    }
}

void set_lnb_adapters(char *o) {
    int a_id, lnb_low, lnb_high, lnb_switch;
    adapter *ad;
    if (!o)
        return;
    auto arg = split(o, ',');
    for (std::string_view token : arg) {
        if (!token.empty() && token[0] == '*') {
            ad = NULL;
            a_id = -1;
        } else {
            a_id = parse_int(token, -1);
            if (a_id < 0 || a_id >= MAX_ADAPTERS)
                continue;

            ad = get_or_alloc_adapter(a_id);
        }
        size_t colon = token.find(':');
        size_t dash1 = token.find('-');
        size_t dash2 = std::string_view::npos;
        if (dash1 != std::string_view::npos)
            dash2 = token.find('-', dash1 + 1);

        if (colon == std::string_view::npos ||
            dash1 == std::string_view::npos ||
            dash2 == std::string_view::npos) {
            LOG("LNB parameters not correctly specified: %.*s",
                (int)token.size(), token.data());
            continue;
        }

        lnb_low = parse_int(token.substr(colon + 1), -1) * 1000;
        lnb_high = parse_int(token.substr(dash1 + 1), -1) * 1000;
        lnb_switch = parse_int(token.substr(dash2 + 1), -1) * 1000;
        if (lnb_low < 0 || lnb_high < 0 || lnb_switch < 0)
            continue;

        if (ad) {
            ad->diseqc_param.lnb_low = lnb_low;
            ad->diseqc_param.lnb_high = lnb_high;
            ad->diseqc_param.lnb_switch = lnb_switch;
            ad->diseqc_param.lnb_circular = 0;
        } else {
            opts.lnb_low = lnb_low;
            opts.lnb_high = lnb_high;
            opts.lnb_switch = lnb_switch;
            opts.lnb_circular = 0;
            for (adapter *target : a)
                if (target) {
                    target->diseqc_param.lnb_low = lnb_low;
                    target->diseqc_param.lnb_high = lnb_high;
                    target->diseqc_param.lnb_switch = lnb_switch;
                    target->diseqc_param.lnb_circular = 0;
                }
        }
        LOG("Setting diseqc adapter %d lnb_low %d lnb_high %d lnb_switch %d",
            a_id, lnb_low, lnb_high, lnb_switch);
    }
}

void set_diseqc_timing(char *o) {
    int a_id;
    int before_cmd, after_cmd, after_repeated_cmd;
    int after_switch, after_burst, after_tone;
    adapter *ad;
    if (!o)
        return;
    auto arg = split(o, ',');
    for (std::string_view token : arg) {
        if (!token.empty() && token[0] == '*') {
            ad = NULL;
            a_id = -1;
        } else {
            a_id = parse_int(token, -1);
            if (a_id < 0 || a_id >= MAX_ADAPTERS)
                continue;

            ad = get_or_alloc_adapter(a_id);
        }

        size_t colon = token.find(':');
        size_t dash1 = token.find('-');
        size_t dash2 = (dash1 != std::string_view::npos)
                           ? token.find('-', dash1 + 1)
                           : std::string_view::npos;
        size_t dash3 = (dash2 != std::string_view::npos)
                           ? token.find('-', dash2 + 1)
                           : std::string_view::npos;
        size_t dash4 = (dash3 != std::string_view::npos)
                           ? token.find('-', dash3 + 1)
                           : std::string_view::npos;
        size_t dash5 = (dash4 != std::string_view::npos)
                           ? token.find('-', dash4 + 1)
                           : std::string_view::npos;

        if (colon == std::string_view::npos ||
            dash1 == std::string_view::npos ||
            dash2 == std::string_view::npos ||
            dash3 == std::string_view::npos ||
            dash4 == std::string_view::npos || dash5 == std::string_view::npos)
            continue;

        before_cmd = parse_int(token.substr(colon + 1), -1);
        after_cmd = parse_int(token.substr(dash1 + 1), -1);
        after_repeated_cmd = parse_int(token.substr(dash2 + 1), -1);
        after_switch = parse_int(token.substr(dash3 + 1), -1);
        after_burst = parse_int(token.substr(dash4 + 1), -1);
        after_tone = parse_int(token.substr(dash5 + 1), -1);
        if (before_cmd < 0 || after_cmd < 0 || after_repeated_cmd < 0 ||
            after_switch < 0 || after_burst < 0 || after_tone < 0)
            continue;

        if (ad) {
            ad->diseqc_param.before_cmd = before_cmd;
            ad->diseqc_param.after_cmd = after_cmd;
            ad->diseqc_param.after_repeated_cmd = after_repeated_cmd;
            ad->diseqc_param.after_switch = after_switch;
            ad->diseqc_param.after_burst = after_burst;
            ad->diseqc_param.after_tone = after_tone;
        } else {
            opts.diseqc_before_cmd = before_cmd;
            opts.diseqc_after_cmd = after_cmd;
            opts.diseqc_after_repeated_cmd = after_repeated_cmd;
            opts.diseqc_after_switch = after_switch;
            opts.diseqc_after_burst = after_burst;
            opts.diseqc_after_tone = after_tone;
            for (adapter *target : a)
                if (target) {
                    target->diseqc_param.before_cmd = before_cmd;
                    target->diseqc_param.after_cmd = after_cmd;
                    target->diseqc_param.after_repeated_cmd =
                        after_repeated_cmd;
                    target->diseqc_param.after_switch = after_switch;
                    target->diseqc_param.after_burst = after_burst;
                    target->diseqc_param.after_tone = after_tone;
                }
        }
        LOG("Setting diseqc timing for adapter %d before cmd %d after cmd %d "
            "after repeated cmd %d after switch %d after burst %d after tone "
            "%d",
            a_id, before_cmd, after_cmd, after_repeated_cmd, after_switch,
            after_burst, after_tone);
    }
}

void set_slave_adapters(char *o) {
    int j, a_id, a_id2, master = 0;
    adapter *ad;
    if (!o)
        return;
    auto arg = split(o, ',');
    for (std::string_view token : arg) {
        a_id = parse_int(token, -1);
        if (a_id < 0 || a_id >= MAX_ADAPTERS)
            continue;

        size_t dash = token.find('-');
        a_id2 = a_id;
        if (dash != std::string_view::npos)
            a_id2 = parse_int(token.substr(dash + 1), -1);

        if (a_id2 < 0 || a_id2 >= MAX_ADAPTERS)
            continue;

        size_t colon = token.find(':');
        if (colon != std::string_view::npos)
            master = parse_int(token.substr(colon + 1));

        for (j = a_id; j <= a_id2; j++) {
            ad = get_or_alloc_adapter(j);

            // make sure the source is not already set
            if (ad && ad->master_source != -1)
                continue;

            if (master >= 0 && master < MAX_ADAPTERS) {
                adapter *master_ad = get_adapter_slot(master);
                if (!master_ad && !is_adapter_disabled(master))
                    master_ad = get_or_alloc_adapter(master);

                if (master_ad && master_ad->master_source < 0) {
                    master_ad->master_source =
                        -2; // force this adapter as master
                    ad->master_source = master;
                    LOG("Setting master adapter %d for adapter %d",
                        ad->master_source, j);
                }
            }
        }
    }
}

void set_timeout_adapters(char *o) {
    int j, a_id, a_id2;
    int timeout = opts.adapter_timeout / 1000;
    adapter *ad;
    if (!o)
        return;
    std::string_view sv = o;
    size_t colon = sv.find(':');
    if (colon != std::string_view::npos)
        timeout = parse_int(sv.substr(colon + 1), timeout);
    auto arg = split(sv, ',');
    if (!arg.empty() && !arg[0].empty() && arg[0][0] == '*') {
        opts.adapter_timeout = timeout * 1000;
        for (adapter *target : a)
            if (target) {
                target->adapter_timeout = timeout * 1000;
            }
        LOG("Set default timeout to %d", opts.adapter_timeout);
        return;
    }
    for (std::string_view token : arg) {
        a_id = parse_int(token, -1);
        if (a_id < 0 || a_id >= MAX_ADAPTERS)
            continue;

        size_t dash = token.find('-');
        a_id2 = a_id;
        if (dash != std::string_view::npos)
            a_id2 = parse_int(token.substr(dash + 1), -1);

        if (a_id2 < 0 || a_id2 >= MAX_ADAPTERS)
            continue;

        for (j = a_id; j <= a_id2; j++) {
            ad = get_or_alloc_adapter(j);
            ad->adapter_timeout = timeout * 1000;

            LOG("Set timeout for adapter %d to %d", j, ad->adapter_timeout);
        }
    }
}

extern const char *fe_delsys[];
void set_adapters_delsys(char *o) {
    int a_id;
    fe_delivery_system_t ds;
    adapter *ad;
    if (!o)
        return;
    auto arg = split(o, ',');
    for (std::string_view token : arg) {
        a_id = parse_int(token, -1);
        if (a_id < 0 || a_id >= MAX_ADAPTERS)
            continue;

        size_t colon = token.find(':');
        if (colon == std::string_view::npos) {
            LOG("Delivery system is missing, the format is "
                "adapter_number:delivery_system\n example: 2:dvbs2");
            return;
        }
        ds = fe_delsys_map.lookup(token.substr(colon + 1))
                 .value_or(SYS_UNDEFINED);

        ad = get_or_alloc_adapter(a_id);
        std::ranges::fill(ad->sys, SYS_UNDEFINED);
        ad->sys[0] = ds;
        ad->manual_sys = ds != SYS_UNDEFINED;

        if (ad->sys[0] == SYS_DVBS2)
            ad->sys[1] = SYS_DVBS;
        if (ad->sys[0] == SYS_DVBT2)
            ad->sys[1] = SYS_DVBT;
        if (ad->sys[0] == SYS_DVBC2)
            ad->sys[1] = SYS_DVBC_ANNEX_A;

        LOG("Setting delivery system for adapter %d to %s and %s", a_id,
            fe_delsys_map.reverse_lookup(ad->sys[0]).data(),
            fe_delsys_map.reverse_lookup(ad->sys[1]).data());
    }
}

void set_signal_multiplier(char *o) {
    int a_id;
    float strength_multiplier, snr_multiplier;
    int force_tuner_signal = TUNER_FORCE_NO;
    char force_str[128];
    adapter *ad;
    if (!o)
        return;
    auto arg = split(o, ',');
    for (std::string_view token : arg) {
        strength_multiplier = -1.0f;
        snr_multiplier = -1.0f;
        if (!token.empty() && token[0] == '*') {
            ad = NULL;
            a_id = -1;
        } else {
            a_id = parse_int(token, -1);
            if (a_id < 0 || a_id >= MAX_ADAPTERS)
                continue;

            ad = get_or_alloc_adapter(a_id);
        }

        size_t colon = token.find(':');
        size_t dash = token.find('-');

        if (colon == std::string_view::npos || dash == std::string_view::npos)
            continue;

        std::string_view s1 = token.substr(colon + 1);
        std::string_view s2 = token.substr(dash + 1);

        if (!s1.empty() && (s1[0] == '%' || s1[0] == '#')) {
            force_tuner_signal |= s1[0] == '%' ? TUNER_FORCE_STRENGTH_PERCENT
                                               : TUNER_FORCE_STRENGTH_DECIBEL;
            strength_multiplier =
                strtof(std::string(s1.substr(1)).c_str(), NULL);
        } else {
            strength_multiplier = strtof(std::string(s1).c_str(), NULL);
        }
        if (!s2.empty() && (s2[0] == '%' || s2[0] == '#')) {
            force_tuner_signal |= s2[0] == '%' ? TUNER_FORCE_SNR_PERCENT
                                               : TUNER_FORCE_SNR_DECIBEL;
            snr_multiplier = strtof(std::string(s2.substr(1)).c_str(), NULL);
        } else {
            snr_multiplier = strtof(std::string(s2).c_str(), NULL);
        }
        if (strength_multiplier < 0 || snr_multiplier < 0)
            continue;

        if (ad) {
            ad->strength_multiplier = strength_multiplier;
            ad->snr_multiplier = snr_multiplier;
            ad->force_tuner_signal = force_tuner_signal;
        } else {
            opts.strength_multiplier = strength_multiplier;
            opts.snr_multiplier = snr_multiplier;
            for (adapter *target : a)
                if (target) {
                    target->strength_multiplier = strength_multiplier;
                    target->snr_multiplier = snr_multiplier;
                }
        }
        if (force_tuner_signal) {
            sprintf(force_str, " (forcing driver:%s%s%s%s)",
                    (force_tuner_signal & TUNER_FORCE_STRENGTH_PERCENT) > 0
                        ? " strength_in_percentage"
                        : "",
                    (force_tuner_signal & TUNER_FORCE_STRENGTH_DECIBEL) > 0
                        ? " strength_in_decibels"
                        : "",
                    (force_tuner_signal & TUNER_FORCE_SNR_PERCENT) > 0
                        ? " snr_in_percentage"
                        : "",
                    (force_tuner_signal & TUNER_FORCE_SNR_DECIBEL) > 0
                        ? " snr_in_decibels"
                        : "");
        } else
            force_str[0] = '\0';
        LOG("Setting signal multipler for adapter %d%s "
            "strength_multiplier %.2f "
            "snr_multiplier %.2f",
            a_id, force_str, (double)strength_multiplier,
            (double)snr_multiplier);
    }
}

int delsys_match(adapter *ad, int del_sys) {
    int i;
    if (!ad)
        LOG_AND_RETURN(0, "delsys_match: adapter is NULL, delsys %d", del_sys);

    if (del_sys == 0)
        LOG_AND_RETURN(
            0, "delsys_match: requesting delsys is 0 for adapter handle %d",
            ad->fe);

    for (i = 0; i < 10; i++)
        if (ad->sys[i] == (unsigned int)del_sys)
            return 1;
    return 0;
}

int signal_thread(sockets *s __attribute__((unused))) {
    int i, status;
    int64_t ts, ctime;
    adapter *ad;
    for (i = 0; i < MAX_ADAPTERS; i++) {
        if ((ad = get_adapter_nw(i)) == NULL)
            continue;
        // do not get the signal when the adapter is being changed; tune()
        // writes fe, tp and status under the lock
        if (!ad->mutex.try_lock())
            continue;
        if (ad->get_signal == NULL || ad->fe <= 0 || ad->tp.freq <= 0) {
            ad->mutex.unlock();
            continue;
        }
        status = ad->status;
        if (ad->status_cnt++ <=
            0) { // make sure the kernel has updated the status
            ad->mutex.unlock();
            continue;
        }
        ts = getTick();
        ad->get_signal(ad);
        ctime = getTick();
        if (status < 0 || (opts.log & DEFAULT_LOG))
            LOG("get_signal%s took %jd ms for adapter %d handle %d (status: "
                "%d, ber: "
                "%d, strength:%d, snr: %d, force scan %d)",
                (ad->new_gs == 1) ? "_new" : "", ctime - ts, ad->id, ad->fe,
                ad->status, ad->ber, ad->strength, ad->snr, opts.force_scan);
        ad->mutex.unlock();
    }
    return 0;
}

char *get_adapter_pids(int aid, char *dest, int max_size) {
    int len = 0;
    int i;
    adapter *ad = get_adapter_nw(aid);
    dest[0] = 0;

    if (!ad)
        return dest;

    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_ACTIVE ||
            ad->pids[i].flags == PID_STATE_NEW) {
            int pid = ad->pids[i].pid;
            if (pid == 8192) {
                strlcatf(dest, max_size, len, "all,");
                break;
            } else
                strlcatf(dest, max_size, len, "%d,", pid);
        }
    if (len > 0)
        dest[len - 1] = 0;
    else
        strlcatf(dest, max_size, len, "none");

    return dest;
}

char *get_all_delsys(int aid, char *dest, int max_size) {
    int i, len;
    adapter *ad = get_adapter_nw(aid);
    dest[0] = 0;
    len = 0;
    if (!ad)
        return dest;

    for (i = 0; i < MAX_DELSYS; i++)
        if (ad->sys[i] > 0)
            strlcatf(dest, max_size, len, "%s,",
                     fe_delsys_map.reverse_lookup(ad->sys[i]).data());

    if (len > 0)
        dest[len - 1] = 0;

    return dest;
}

char *get_adapter_name(int aid, char *dest, int max_size) {
    adapter *ad = get_configured_adapter_nw(aid);
    dest[0] = 0;
    if (!ad)
        return dest;

    _strncpy(dest, ad->adapter_name.c_str(),
             std::min(max_size, (int)ad->adapter_name.length() + 1));

    return dest;
}

int get_adapter_ccerrs(int aid) {
    adapter *ad = get_adapter_nw(aid);
    if (!ad)
        return 0;

    int cc = 0;
    for (const auto &p : ad->pids)
        if (p.flags == PID_STATE_ACTIVE)
            cc += p.cc_err;
    return cc;
}

int get_adapter_ccerrs2(int aid) {
    adapter *ad = get_adapter_nw(aid);
    if (!ad)
        return 0;

    int cc = 0;
    for (const auto &p : ad->pids)
        if (p.flags == PID_STATE_ACTIVE)
            cc += p.cc_err2;
    return cc;
}

int get_adapter_decerrs(int aid) {
    adapter *ad = get_adapter_nw(aid);
    if (!ad)
        return 0;

    int dec = 0;
    for (const auto &p : ad->pids)
        if (p.flags == PID_STATE_ACTIVE)
            dec += p.dec_err;
    return dec;
}

int get_adapter_fe(int aid) {
    int fe;
    int i;
    adapter *ad = get_adapter_nw(aid);
    if (!ad)
        return 0;
    fe = ad->tp.fe.value_or(0);
    if (fe == 0)
        return 0;

    for (i = 0; i < std::ssize(fe_map); i++)
        if (fe_map[i] == fe - 1)
            return i + 1;
    return -1;
}

#define ADAPTER_TP_GETTER(name, field, default_val)                            \
    int get_adapter_##name(int aid) {                                          \
        adapter *ad = get_adapter_nw(aid);                                     \
        return ad ? ad->tp.field.value_or(default_val) : default_val;          \
    }

ADAPTER_TP_GETTER(diseqc, diseqc, 0)
ADAPTER_TP_GETTER(freq, freq, 0)
ADAPTER_TP_GETTER(pol, pol, 0)
ADAPTER_TP_GETTER(sr, sr, 0)
ADAPTER_TP_GETTER(bw, bw, 8000000)
ADAPTER_TP_GETTER(plp_isi, plp_isi, -1)
ADAPTER_TP_GETTER(sys, sys, SYS_UNDEFINED)
ADAPTER_TP_GETTER(mtype, mtype, QAM_AUTO)
ADAPTER_TP_GETTER(t2id, t2id, 0)
ADAPTER_TP_GETTER(c2tft, c2tft, 0)
ADAPTER_TP_GETTER(ds, ds, -1)
ADAPTER_TP_GETTER(pls_code, pls_code, -1)
ADAPTER_TP_GETTER(sm, sm, 0)
ADAPTER_TP_GETTER(gi, gi, GUARD_INTERVAL_AUTO)

// Slot readers for the status API; a null slot reads as zero.
// Unlike get_adapter_nw, present-but-disabled adapters still read.
int get_adapter_enabled(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad ? ad->enabled.load() : 0;
}
int get_adapter_type(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad ? ad->type : 0;
}
int get_adapter_strength(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad ? ad->strength : 0;
}
int get_adapter_snr(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad ? ad->snr : 0;
}
int get_adapter_db(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad ? ad->db : 0;
}
int get_adapter_ber(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad ? (int)ad->ber : 0;
}
// master_sid/sid_cnt are ints read as one byte, as before.
// GCC and clang support offsetof() on this non-standard-layout struct
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
int get_adapter_master(int aid) {
    adapter *ad = get_adapter_slot(aid);
    if (!ad)
        return 0;
    return *(uint8_t *)((char *)ad + offsetof(adapter, master_sid));
}
int get_adapter_sidcount(int aid) {
    adapter *ad = get_adapter_slot(aid);
    if (!ad)
        return 0;
    return *(uint8_t *)((char *)ad + offsetof(adapter, sid_cnt));
}
#pragma GCC diagnostic pop
int get_adapter_pa(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad ? ad->pa : 0;
}
int get_adapter_fn(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad ? ad->fn : 0;
}

_symbols adapters_sym[] = {
    {"ad_enabled", VAR_FUNCTION_INT, (void *)&get_adapter_enabled, 0,
     MAX_ADAPTERS, 0},
    {"ad_type", VAR_FUNCTION_INT, (void *)&get_adapter_type, 0, MAX_ADAPTERS,
     0},
    {"ad_pos", VAR_FUNCTION_INT, (void *)&get_adapter_diseqc, 0, MAX_ADAPTERS,
     0},
    {"ad_freq", VAR_FUNCTION_INT, (void *)&get_adapter_freq, 1.f / 1000,
     MAX_ADAPTERS, 0},
    {"ad_strength", VAR_FUNCTION_INT, (void *)&get_adapter_strength, 0,
     MAX_ADAPTERS, 0},
    {"ad_snr", VAR_FUNCTION_INT, (void *)&get_adapter_snr, 0, MAX_ADAPTERS, 0},
    {"ad_db", VAR_FUNCTION_INT, (void *)&get_adapter_db, 0, MAX_ADAPTERS, 0},
    {"ad_ber", VAR_FUNCTION_INT, (void *)&get_adapter_ber, 0, MAX_ADAPTERS, 0},
    {"ad_pol", VAR_FUNCTION_INT, (void *)&get_adapter_pol, 0, MAX_ADAPTERS, 0},
    {"ad_sr", VAR_FUNCTION_INT, (void *)&get_adapter_sr, 1.f / 1000,
     MAX_ADAPTERS, 0},
    {"ad_bw", VAR_FUNCTION_INT, (void *)&get_adapter_bw, 1.f / 1000,
     MAX_ADAPTERS, 0},
    {"ad_stream", VAR_FUNCTION_INT, (void *)&get_adapter_plp_isi, 0,
     MAX_ADAPTERS, 0},
    {"ad_fe", VAR_FUNCTION_INT, (void *)&get_adapter_fe, 0, MAX_ADAPTERS, 0},
    {"ad_master", VAR_FUNCTION_INT, (void *)&get_adapter_master, 0,
     MAX_ADAPTERS, 0},
    {"ad_sidcount", VAR_FUNCTION_INT, (void *)&get_adapter_sidcount, 0,
     MAX_ADAPTERS, 0},
    {"ad_phyad", VAR_FUNCTION_INT, (void *)&get_adapter_pa, 0, MAX_ADAPTERS, 0},
    {"ad_phyfd", VAR_FUNCTION_INT, (void *)&get_adapter_fn, 0, MAX_ADAPTERS, 0},
    {"ad_sys", VAR_FUNCTION_INT, (void *)&get_adapter_sys, 0, MAX_ADAPTERS, 0},
    {"ad_mtype", VAR_FUNCTION_INT, (void *)&get_adapter_mtype, 0, MAX_ADAPTERS,
     0},

    {"ad_t2id", VAR_FUNCTION_INT, (void *)&get_adapter_t2id, 0, MAX_ADAPTERS,
     0},
    {"ad_c2tft", VAR_FUNCTION_INT, (void *)&get_adapter_c2tft, 0, MAX_ADAPTERS,
     0},
    {"ad_plp", VAR_FUNCTION_INT, (void *)&get_adapter_ds, 0, MAX_ADAPTERS, 0},
    {"ad_plsc", VAR_FUNCTION_INT, (void *)&get_adapter_pls_code, 0,
     MAX_ADAPTERS, 0},
    {"ad_sm", VAR_FUNCTION_INT, (void *)&get_adapter_sm, 0, MAX_ADAPTERS, 0},
    {"ad_gi", VAR_FUNCTION_INT, (void *)&get_adapter_gi, 0, MAX_ADAPTERS, 0},

    {"ad_allsys", VAR_FUNCTION_STRING, (void *)&get_all_delsys, 0, MAX_ADAPTERS,
     0},
    {"ad_pids", VAR_FUNCTION_STRING, (void *)&get_adapter_pids, 0, MAX_ADAPTERS,
     0},
    {"ad_ccerr", VAR_FUNCTION_INT, (void *)&get_adapter_ccerrs, 0, MAX_ADAPTERS,
     0},
    {"ad_ccerr2", VAR_FUNCTION_INT, (void *)&get_adapter_ccerrs2, 0,
     MAX_ADAPTERS, 0},
    {"ad_decerr", VAR_FUNCTION_INT, (void *)&get_adapter_decerrs, 0,
     MAX_ADAPTERS, 0},
    {"tuner_s2", VAR_INT, &tuner_s2, 1, 0, 0},
    {"tuner_t2", VAR_INT, &tuner_t2, 1, 0, 0},
    {"tuner_c2", VAR_INT, &tuner_c2, 1, 0, 0},
    {"tuner_t", VAR_INT, &tuner_t, 1, 0, 0},
    {"tuner_c", VAR_INT, &tuner_c, 1, 0, 0},
    {"tuner_ac", VAR_INT, &tuner_ac, 1, 0, 0},
    {"tuner_at", VAR_INT, &tuner_at, 1, 0, 0},
    {"ad_disabled", VAR_ARRAY_INT8, disabled, 1, MAX_ADAPTERS, 0},
    {"ad_adapter_names", VAR_FUNCTION_STRING, (void *)&get_adapter_name, 0,
     MAX_ADAPTERS, 0},
    {NULL, 0, NULL, 0, 0, 0}};
