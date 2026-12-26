/*
 * Copyright (C) 2014-2022 Catalin Toda <catalinii@yahoo.com>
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
#include "api/symbols.h"
#include "api/variables.h"
#include "minisatip.h"
#ifndef DISABLE_PMT
#include "pmt.h"
#endif
#include "socketworks.h"
#include "stream.h"
#include "utils.h"
#include "utils/testing.h"

#include <linux/dvb/frontend.h>
#include <string.h>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <vector>

char *get_adapter_name(int aid, char *dest, int max_size);
int get_adapter_ccerrs(int aid);
int get_adapter_ccerrs2(int aid);
int get_adapter_decerrs(int aid);

int test_get_lnb_hiband_universal() {
    transponder tp;
    diseqc diseqc_param = {};
    diseqc_param.lnb_low = 9750000;
    diseqc_param.lnb_high = 10600000;
    diseqc_param.lnb_switch = 11700000;

    tp.freq = 10778000;
    int hiband = get_lnb_hiband(&tp, &diseqc_param);
    ASSERT(hiband == 0, "Universal LNB hiband parsed incorrectly");

    tp.freq = 12322000;
    hiband = get_lnb_hiband(&tp, &diseqc_param);
    ASSERT(hiband == 1, "Universal LNB hiband parsed incorrectly");

    return 0;
}

int test_get_lnb_int_freq_universal() {
    transponder tp;
    diseqc diseqc_param = {};
    diseqc_param.lnb_low = 9750000;
    diseqc_param.lnb_high = 10600000;
    diseqc_param.lnb_switch = 11700000;

    tp.freq = 10778000;
    int freq = get_lnb_int_freq(&tp, &diseqc_param);
    ASSERT(freq == 1028000, "Universal LNB IF parsed incorrectly");

    tp.freq = 12322000;
    freq = get_lnb_int_freq(&tp, &diseqc_param);
    ASSERT(freq == 1722000, "Universal LNB IF parsed incorrectly");

    return 0;
}

int test_get_lnb_hiband_kuband() {
    transponder tp;
    diseqc diseqc_param = {};
    diseqc_param.lnb_low = 10750000;
    diseqc_param.lnb_high = 0;
    diseqc_param.lnb_switch = 0;

    tp.freq = 12267000;
    int hiband = get_lnb_hiband(&tp, &diseqc_param);
    ASSERT(hiband == 0, "Ku-band LNB hiband parsed incorrectly");

    return 0;
}

int test_get_lnb_int_freq_kuband() {
    transponder tp;
    diseqc diseqc_param = {};
    diseqc_param.lnb_low = 10750000;
    diseqc_param.lnb_high = 0;
    diseqc_param.lnb_switch = 0;

    tp.freq = 12267000;
    int freq = get_lnb_int_freq(&tp, &diseqc_param);
    ASSERT(freq == 1517000, "Ku-band LNB IF parsed incorrectly");

    return 0;
}

int test_get_lnb_hiband_cband() {
    transponder tp;
    diseqc diseqc_param = {};
    diseqc_param.lnb_low = 5150000;
    diseqc_param.lnb_high = 0;
    diseqc_param.lnb_switch = 0;

    tp.freq = 3773000;
    int hiband = get_lnb_hiband(&tp, &diseqc_param);
    ASSERT(hiband == 0, "C-band LNB hiband parsed incorrectly");

    return 0;
}

int test_get_lnb_int_freq_cband() {
    transponder tp;
    diseqc diseqc_param = {};
    diseqc_param.lnb_low = 5150000;
    diseqc_param.lnb_high = 0;
    diseqc_param.lnb_switch = 0;

    tp.freq = 3773000;
    int freq = get_lnb_int_freq(&tp, &diseqc_param);
    ASSERT(freq == 1377000, "C-band LNB IF parsed incorrectly");

    // Should also work with low = high = switch
    diseqc_param.lnb_high = diseqc_param.lnb_switch = 5150000;
    freq = get_lnb_int_freq(&tp, &diseqc_param);
    ASSERT(freq == 1377000, "C-band LNB IF parsed incorrectly");

    return 0;
}

int test_update_pids() {
    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    for (int i = 0; i < 8; i++) {
        ad.pids[i].flags = static_cast<char>(i % 4);
        ad.pids[i].pid = i;
        ad.pids[i].packets = static_cast<uint32_t>(i);
    }
    update_pids(0);
    ASSERT(ad.pids[0].pid == 5,
           "Expected pid with flags = 1 and largest number of packets");
    ASSERT(ad.pids[1].pid == 1,
           "Expected pid with flags = 1 and second largest number of packets");
    ASSERT(ad.pids[2].pid == 2 && ad.pids[2].packets == 0,
           "Expected pid with flags = 1 and 0 packets");
    ASSERT(ad.pids[3].pid == 6 && ad.pids[2].packets == 0,
           "Expected pid with flags = 1 and 0 packets");
    ASSERT(ad.pids[4].pid == 0 && ad.pids[4].flags == 0,
           "Expected pid with flags = 0");
    return 0;
}

// plp/isi and ds come from the client's URL: ten digits must fit.
int test_describe_adapter_large_plp_ds() {
    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    char buf[500];

    ad.tp.sys = static_cast<fe_delivery_system>(SYS_DVBT2);
    ad.tp.plp_isi = 2147483647;
    describe_adapter(-1, 0, buf, sizeof(buf));
    ASSERT(strstr(buf, ",2147483647,"), "DVB-T2 plp printed");

    ad.tp.sys = static_cast<fe_delivery_system>(SYS_DVBC2);
    ad.tp.ds = 2147483646;
    describe_adapter(-1, 0, buf, sizeof(buf));
    ASSERT(strstr(buf, ",2147483646,2147483647,"), "DVB-C2 ds and plp printed");

    a[0] = nullptr;
    return 0;
}

// At most max_size bytes, and an empty name without an adapter.
int test_get_adapter_name_bounded() {
    adapter ad = {};
    a[0] = &ad;
    char buf[48];
    ad.adapter_name = std::string(100, 'x');
    memset(buf, 'C', sizeof(buf));
    get_adapter_name(0, buf, 32);
    ASSERT(strlen(buf) == 31, "name cut to max_size - 1");
    ASSERT(buf[32] == 'C', "nothing written past max_size");

    a[0] = nullptr;
    memset(buf, 'C', sizeof(buf));
    get_adapter_name(0, buf, 32);
    ASSERT(buf[0] == 0, "no adapter, empty name");
    return 0;
}

// An absolute source for an adapter out of range is skipped
int test_set_absolute_src_bounds() {
    char cfg[] = "0:200:0,0:-1:0";
    char saved = absolute_switch;
    absolute_switch = 0;
    set_absolute_src(cfg);
    ASSERT_EQUAL(absolute_switch, 0, "nothing set");
    absolute_switch = saved;
    return 0;
}

static int tune_ok(int, transponder *) { return 0; }

// The DVR socket belongs to the adapter thread: tune() must not reset its
// read position, the next read_dmx() drops the old buffer instead.
int test_tune_flushes_dvr_in_read_dmx() {
    adapter ad = {};
    adapter *saved_a = a[0];
    int sp[2];
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair failed");
    int id = sockets_add(sp[0], NULL, 0, TYPE_DVR, NULL, NULL, NULL);
    ASSERT(id >= 0, "sockets_add failed");
    // a PAT of another transponder, so only the flush can drop it
    static unsigned char buf[2 * DVB_FRAME + 1];
    memset(buf, 0xFF, sizeof(buf));
    buf[0] = 0x47;
    buf[1] = 0x40;
    buf[2] = 0x00;
    buf[8] = 0x12;
    buf[9] = 0x34;
    set_socket_buffer(id, buf, 2 * DVB_FRAME);
    sockets *s = get_sockets(id);
    s->rlen = 2 * DVB_FRAME;

    ad.buf = buf;
    ad.lbuf = 2 * DVB_FRAME;
    ad.enabled = 1;
    ad.sock = id;
    ad.do_tune = 1;
    ad.sid_cnt = 1;
    ad.tune = tune_ok;
    a[0] = &ad;
    tune(0, 0);
    ASSERT_EQUAL(2 * DVB_FRAME, s->rlen, "tune() wrote the DVR socket");
    read_dmx(s);
    ASSERT_EQUAL(s->rlen, 0, "the buffer from before the tune was kept");
    ASSERT_EQUAL(ad.wait_transponder_id, 0,
                 "data from before the tune was taken as the new transponder");
    ASSERT_EQUAL(ad.drop_buffer, 0, "the flush was not consumed");

    sockets_del(id);
    close(sp[1]);
    a[0] = saved_a;
    return 0;
}

int test_find_pid_unsorted() {
    for (auto &slot : a)
        slot = nullptr;

    // Mid-update_pids state: an INACTIVE slot ahead of a NEW entry. find_pid
    // must still find the entry behind it.
    adapter ad = {};
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.pids[0].flags = PID_STATE_INACTIVE;
    ad.pids[1].flags = PID_STATE_NEW;
    ad.pids[1].pid = 18;
    ad.pids[2].flags = PID_STATE_ACTIVE;
    ad.pids[2].pid = 1151;
    SPid *p = find_pid(0, 18);
    ASSERT(p != nullptr && p->pid == 18,
           "find_pid must find a NEW entry behind an INACTIVE slot");
    p = find_pid(0, 1151);
    ASSERT(p != nullptr && p->pid == 1151,
           "find_pid must find an ACTIVE entry behind an INACTIVE slot");
    ASSERT(find_pid(0, 9999) == nullptr,
           "find_pid must return NULL for a missing pid");

    for (auto &slot : a)
        slot = nullptr;
    return 0;
}

static int test_set_pid_fail(adapter *ad, int pid) {
    (void)ad;
    (void)pid;
    return -1;
}

static int test_del_filters_fail(adapter *ad, int fd, int pid) {
    (void)ad;
    (void)fd;
    (void)pid;
    return -1;
}

int test_update_pids_del_filters_error() {
    for (auto &slot : a)
        slot = nullptr;

    // Removal failure must always be reported, after cleanup, with no
    // minimum-pid-count gate.
    adapter ad = {};
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.active_pids = 5;
    ad.del_filters = test_del_filters_fail;
    ad.pids[0].flags = PID_STATE_DELETED;
    ad.pids[0].pid = 0;
    ad.pids[0].fd = 42;
    ASSERT(update_pids(0) != 0,
           "update_pids should fail when a pid cannot be removed");
    ASSERT(ad.pids[0].flags == PID_STATE_INACTIVE && ad.pids[0].fd == 0,
           "removed pid entry must be cleaned up even on failure");

    // Same above the minimum pid count: still an error.
    adapter ad2 = {};
    a[0] = &ad2;
    ad2.id = 0;
    ad2.enabled = 1;
    ad2.active_pids = 20;
    ad2.del_filters = test_del_filters_fail;
    ad2.pids[0].flags = PID_STATE_DELETED;
    ad2.pids[0].pid = 0;
    ad2.pids[0].fd = 42;
    ASSERT(update_pids(0) != 0,
           "update_pids should fail on removal failure regardless of pid "
           "count");

    for (auto &slot : a)
        slot = nullptr;
    return 0;
}

int test_update_pids_max_pids_floor() {
    for (auto &slot : a)
        slot = nullptr;

    // Demux failure below the minimum: max_pids keeps MIN_ADAPTER_PIDS and
    // update_pids errors so the RTSP reply reflects it.
    adapter ad = {};
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.active_pids = 5;
    ad.max_active_pids = 5;
    ad.set_pid = test_set_pid_fail;
    ad.pids[0].flags = PID_STATE_NEW;
    ad.pids[0].pid = 1151;
    ASSERT(update_pids(0) != 0,
           "update_pids should fail when a pid cannot be added below the "
           "minimum pid count");
    ASSERT(ad.max_pids == MIN_ADAPTER_PIDS,
           "max_pids must not go below MIN_ADAPTER_PIDS");
    ASSERT(ad.pids[0].flags == PID_STATE_NEW,
           "failing pid must stay NEW so a later update retries it");

    // Repeated failures must not lower the floor further.
    ASSERT(update_pids(0) != 0, "repeated failure should still report error");
    ASSERT(ad.max_pids == MIN_ADAPTER_PIDS,
           "max_pids must stay at MIN_ADAPTER_PIDS on repeated failures");

    // Demux failure at/above the minimum keeps the old behavior: lower the
    // cap (but not below the floor) and succeed so existing streams continue.
    adapter ad2 = {};
    a[0] = &ad2;
    ad2.id = 0;
    ad2.enabled = 1;
    ad2.active_pids = 20;
    ad2.max_active_pids = 20;
    ad2.set_pid = test_set_pid_fail;
    ad2.pids[0].flags = PID_STATE_NEW;
    ad2.pids[0].pid = 1151;
    ASSERT(update_pids(0) == 0,
           "update_pids should succeed when the cap is reached at/above the "
           "minimum pid count");
    ASSERT(ad2.max_pids == 19, "max_pids should lower to max_active_pids - 1");

    for (auto &slot : a)
        slot = nullptr;
    return 0;
}

#ifndef DISABLE_PMT
static int psi_del_calls = 0;
static int psi_set_calls = 0;
static int psi_set_next_fd = -1;
static int psi_last_migrated_pid = -1;

static int test_psi_del_filters(adapter *ad, int fd, int pid) {
    psi_last_migrated_pid = pid;
    psi_del_calls++;
    if (fd == ad->dvr && ad->active_demux_pids > 0) {
        if (pid == ad->demux_pes_pid && ad->active_demux_pids > 1)
            return 0;
        ad->active_demux_pids--;
        if (pid == ad->demux_pes_pid || ad->active_demux_pids == 0)
            ad->demux_pes_pid = -1;
    }
    return 0;
}

static int test_psi_set_pid(adapter *ad, int pid) {
    psi_set_calls++;
    if (psi_set_next_fd < 0)
        return -1;
    SPid *p = find_pid(ad->id, pid);
    bool is_psi = p && (p->filter >= 0 || pmt_is_ecm_pid(ad, pid));
    if (is_psi) {
        p->sock = 7;
        return psi_set_next_fd;
    }
    if (ad->active_demux_pids++ == 0)
        ad->demux_pes_pid = pid;
    if (p)
        p->sock = -1;
    return ad->dvr;
}

int test_update_pids_psi_migration() {
    for (auto &slot : a)
        slot = nullptr;
    pmts.destroy_all();
    int saved_demux = opts.use_demux_device;
    opts.use_demux_device = USE_PES_FILTERS_AND_DEMUX;

    // Active PES/TS pid with internal filter migrates once and stays active.
    adapter ad = {};
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    ad.dvr = 20;
    ad.active_pids = 1;
    ad.del_filters = test_psi_del_filters;
    ad.set_pid = test_psi_set_pid;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].pid = 116;
    ad.pids[0].fd = 20;
    ad.pids[0].sock = -1;
    ad.pids[0].filter = 3;

    psi_del_calls = 0;
    psi_set_calls = 0;
    psi_set_next_fd = 30;
    ASSERT(update_pids(0) == 0, "PSI migration should succeed");
    ASSERT(psi_del_calls == 1 && psi_set_calls == 1,
           "migration should remove old filter and set new PSI filter");
    ASSERT(ad.pids[0].fd == 30 && ad.pids[0].sock == 7 &&
               ad.pids[0].flags == PID_STATE_ACTIVE && ad.active_pids == 1,
           "migrated pid should be active on new PSI fd");

    // Already-migrated pid (sock >= 0) must not be migrated again.
    ASSERT(update_pids(0) == 0, "second update_pids should be a no-op");
    ASSERT(psi_del_calls == 1 && psi_set_calls == 1,
           "migration must be idempotent once sock >= 0");

    // Active PES/TS ECM pid (filter == -1) migrates once active PMT lists it.
    int pmt_id = pmt_add(0, 4916, 116);
    ASSERT(pmt_id >= 0, "pmt_add should succeed");
    SPMT *pmt = get_pmt(pmt_id);
    ASSERT(pmt != nullptr, "get_pmt should return created PMT");
    pmt_add_caid(pmt, 0x0650, 123, nullptr, 0);
    ad.active_pmt[0] = pmt_id;
    ad.active_pmts = 1;
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].pid = 123;
    ad.pids[1].fd = 20;
    ad.pids[1].sock = -1;
    ad.pids[1].filter = -1;
    ad.active_pids = 2;

    psi_del_calls = 0;
    psi_set_calls = 0;
    psi_set_next_fd = 32;
    ASSERT(update_pids(0) == 0, "ECM PSI migration should succeed");
    ASSERT(psi_del_calls == 1 && psi_set_calls == 1 &&
               psi_last_migrated_pid == 123,
           "active ECM pid should migrate to PSI section filter");
    ASSERT(ad.pids[1].fd == 32 && ad.pids[1].sock == 7 &&
               ad.pids[1].flags == PID_STATE_ACTIVE && ad.active_pids == 2,
           "migrated ECM pid should be active on new PSI fd");
    ASSERT(update_pids(0) == 0 && psi_del_calls == 1 && psi_set_calls == 1,
           "migrated ECM pid must not be migrated again");

    // Primary demux ECM pid with sibling PES video pid re-primes the shared
    // demux with the video pid as new primary and migrates the ECM pid.
    ad.demux_pes_pid = 123;
    ad.active_demux_pids = 2;
    ad.pids[1].fd = ad.dvr;
    ad.pids[1].sock = -1;
    ad.pids[2].flags = PID_STATE_ACTIVE;
    ad.pids[2].pid = 2920;
    ad.pids[2].fd = ad.dvr;
    ad.pids[2].sock = -1;
    ad.pids[2].filter = -1;
    ad.active_pids = 3;
    psi_del_calls = 0;
    psi_set_calls = 0;
    psi_set_next_fd = 33;
    ASSERT(update_pids(0) == 0,
           "primary demux ECM pid with sibling should migrate via re-prime");
    ASSERT(psi_del_calls == 2 && psi_set_calls == 2,
           "re-prime should remove and restore sibling plus migrate primary");
    ASSERT(ad.demux_pes_pid == 2920 && ad.active_demux_pids == 1,
           "video sibling should become the new primary demux pid");
    ASSERT(ad.pids[1].fd == 33 && ad.pids[1].sock == 7 &&
               ad.pids[2].fd == ad.dvr && ad.pids[2].sock == -1,
           "ECM pid should move to PSI while video stays on shared demux");

    // Primary demux ECM pid as the sole demux pid migrates directly.
    ad.pids[2] = {};
    ad.active_pids = 2;
    ad.demux_pes_pid = 123;
    ad.active_demux_pids = 1;
    ad.pids[1].fd = ad.dvr;
    ad.pids[1].sock = -1;
    psi_del_calls = 0;
    psi_set_calls = 0;
    psi_set_next_fd = 34;
    ASSERT(update_pids(0) == 0,
           "sole primary demux ECM pid should migrate directly");
    ASSERT(psi_del_calls == 1 && psi_set_calls == 1 &&
               ad.demux_pes_pid == -1 && ad.active_demux_pids == 0,
           "sole primary migration should stop demux without sibling churn");
    ASSERT(ad.pids[1].fd == 34 && ad.pids[1].sock == 7,
           "sole primary ECM pid should be active on new PSI fd");
    // set_pid failure resets pid to NEW and arms update_pending for retry.
    ad.pids[0] = {};
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].pid = 123;
    ad.pids[1].fd = 20;
    ad.pids[1].sock = -1;
    ad.pids[1].filter = -1;
    ad.active_pids = 1;
    ad.update_pending = false;
    psi_set_next_fd = -1;
    ASSERT(update_pids(0) != 0, "set_pid failure during migration must error");
    ASSERT(ad.pids[0].flags == PID_STATE_NEW && ad.pids[0].fd == 0 &&
               ad.active_pids == 0 && ad.update_pending.load(),
           "failed migration must reset pid to NEW and arm update_pending");

    psi_set_next_fd = 31;
    run_pending_update(&ad);
    ASSERT(!ad.update_pending.load() && ad.pids[0].flags == PID_STATE_ACTIVE &&
               ad.pids[0].fd == 31 && ad.pids[0].sock == 7 &&
               ad.active_pids == 1,
           "pending retry should activate pid on PSI filter");
    ad.active_pmts = 0;
    pmts.destroy_all();

    // del_filters failure leaves active pid untouched and arms retry.
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].fd = 20;
    ad.pids[0].sock = -1;
    ad.pids[0].filter = 3;
    ad.active_pids = 1;
    ad.update_pending = false;
    ad.del_filters = test_del_filters_fail;
    psi_set_calls = 0;
    ASSERT(update_pids(0) != 0,
           "del_filters failure during migration must error");
    ASSERT(psi_set_calls == 0 && ad.pids[0].flags == PID_STATE_ACTIVE &&
               ad.pids[0].fd == 20 && ad.active_pids == 1 &&
               ad.update_pending.load(),
           "del_filters failure must keep pid active and arm update_pending");

    // Sibling del_filters failure during primary re-prime also arms retry.
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].pid = 116;
    ad.pids[0].fd = ad.dvr;
    ad.pids[0].sock = -1;
    ad.pids[0].filter = 3;
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].pid = 2920;
    ad.pids[1].fd = ad.dvr;
    ad.pids[1].sock = -1;
    ad.pids[1].filter = -1;
    ad.active_pids = 2;
    ad.demux_pes_pid = 116;
    ad.active_demux_pids = 2;
    ad.update_pending = false;
    psi_set_calls = 0;
    ASSERT(update_pids(0) != 0,
           "sibling del_filters failure during re-prime must error");
    ASSERT(psi_set_calls == 0 && ad.update_pending.load(),
           "sibling del_filters failure must arm update_pending");
    ad.demux_pes_pid = -1;
    ad.active_demux_pids = 0;
    ad.pids[1] = {};
    ad.active_pids = 1;

    // Non-PES demux modes must not migrate active pids.
    ad.del_filters = test_psi_del_filters;
    opts.use_demux_device = USE_DVR;
    psi_del_calls = 0;
    psi_set_calls = 0;
    ASSERT(update_pids(0) == 0 && psi_del_calls == 0 && psi_set_calls == 0,
           "USE_DVR mode must not trigger PSI migration");

    opts.use_demux_device = saved_demux;
    for (auto &slot : a)
        slot = nullptr;
    return 0;
}
#endif

#ifndef DISABLE_LINUXDVB
int dvb_demux_shared_pid_count(adapter *a);

int test_dvb_demux_shared_pid_count() {
    adapter ad = {};
    ad.dvr = 12;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].pid = 0;
    ad.pids[0].fd = 18; // PSI pid on its own fd
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].pid = 1151;
    ad.pids[1].fd = 12; // media pid on the shared demux fd
    ad.pids[2].flags = PID_STATE_NEW;
    ad.pids[2].pid = 2221;
    ad.pids[2].fd = 0; // not active yet: must not be counted
    ad.pids[3].flags = PID_STATE_DELETED;
    ad.pids[3].pid = 20;
    ad.pids[3].fd = 12; // deleted: must not be counted
    ASSERT(dvb_demux_shared_pid_count(&ad) == 1,
           "only active pids on the shared demux fd must be counted");
    return 0;
}
#endif

int test_compare_slave_parameters() {
    adapter master_ad = {};
    adapter slave_ad = {};

    // Clear global adapter array to ensure clean state
    for (auto &slot : a)
        slot = nullptr;

    // 1. ad is NULL
    ASSERT(compare_slave_parameters(nullptr, nullptr) == 0,
           "compare_slave_parameters with NULL adapter should return 0");

    // Initialize master_ad
    master_ad.id = 0;
    master_ad.enabled = 1;
    master_ad.master_source = -1;
    memset(master_ad.used, 0, sizeof(master_ad.used));
    a[0] = &master_ad;

    // Initialize slave_ad
    slave_ad.id = 1;
    slave_ad.enabled = 1;
    slave_ad.master_source = 0; // slave of master_ad
    memset(slave_ad.used, 0, sizeof(slave_ad.used));
    a[1] = &slave_ad;

    transponder tp;
    auto setup_tp = [](transponder &t) {
        t.clear();
        t.diseqc_param.lnb_low = 9750000;
        t.diseqc_param.lnb_high = 10600000;
        t.diseqc_param.lnb_switch = 11700000;
    };
    setup_tp(tp);

    // 2. master_ad is not a slave and is not marked as used by any slave
    // adapters
    ASSERT(
        compare_slave_parameters(&master_ad, &tp) == 0,
        "Adapter with empty used array and master_source < 0 should return 0");

    // 3. JESS/UNICABLE switch types should always return 0
    slave_ad.diseqc_param.switch_type = SWITCH_JESS;
    tp.pol = 2; // would mismatch but ignored due to JESS
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "UNICABLE/JESS adapter should return 0");
    slave_ad.diseqc_param.switch_type = SWITCH_UNICABLE;
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "UNICABLE/JESS adapter should return 0");

    // Reset switch type
    slave_ad.diseqc_param.switch_type = SWITCH_SLAVE;

    // Configure LNB parameters (Universal LNB)
    slave_ad.diseqc_param.lnb_low = 9750000;
    slave_ad.diseqc_param.lnb_high = 10600000;
    slave_ad.diseqc_param.lnb_switch = 11700000;
    master_ad.diseqc_param = slave_ad.diseqc_param;

    // Configure master adapter parameters
    master_ad.old_pol = 0;    // horizontal/vertical (0)
    master_ad.old_hiband = 0; // lowband (0)
    master_ad.old_diseqc = 0; // diseqc port (0)

    // 4. Test master check with optional parameters

    // No optional parameters set in transponder -> should match
    setup_tp(tp);
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "No parameters set in transponder should not conflict");

    // tp.pol matches master's old_pol
    setup_tp(tp);
    tp.pol = 1; // (*tp.pol - 1) & 1 = 0
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "Matching polarization should return 0");

    // tp.pol = 0 (none/unspecified) maps to pol=1, which conflicts with
    // master's old_pol (0)
    setup_tp(tp);
    tp.pol = 0;
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 1,
           "Polarization=0 (unspecified) maps to pol=1 and should conflict "
           "with old_pol=0");

    // tp.pol = 0 maps to pol=1, which matches if master's old_pol is 1
    master_ad.old_pol = 1;
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "Polarization=0 (unspecified) maps to pol=1 and should match "
           "old_pol=1");
    master_ad.old_pol = 0; // Restore old_pol to 0

    // tp.pol conflicts with master's old_pol
    setup_tp(tp);
    tp.pol = 2; // (*tp.pol - 1) & 1 = 1
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 1,
           "Conflicting polarization should return 1");

    // tp.diseqc matches master's old_diseqc
    setup_tp(tp);
    tp.diseqc = 1; // (*tp.diseqc > 0) ? 1 - 1 : 0 = 0
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "Matching diseqc should return 0");

    // tp.diseqc = 0 (none/unspecified) maps to diseqc=0, which matches master's
    // old_diseqc (0)
    setup_tp(tp);
    tp.diseqc = 0;
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "Diseqc=0 (unspecified) maps to diseqc=0 and should match "
           "old_diseqc=0");

    // tp.diseqc = 0 maps to diseqc=0, which conflicts if master's old_diseqc is
    // 1
    master_ad.old_diseqc = 1;
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 1,
           "Diseqc=0 (unspecified) maps to diseqc=0 and should conflict with "
           "old_diseqc=1");
    master_ad.old_diseqc = 0; // Restore old_diseqc to 0

    // tp.diseqc conflicts with master's old_diseqc
    setup_tp(tp);
    tp.diseqc = 2; // 1
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 1,
           "Conflicting diseqc should return 1");

    // tp.freq matches master's old_hiband (lowband)
    setup_tp(tp);
    tp.freq = 10778000; // hiband = 0
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "Matching band (lowband) should return 0");

    // tp.freq = 0 (unspecified) should not conflict
    setup_tp(tp);
    tp.freq = 0;
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 0,
           "Frequency=0 (unspecified) should return 0");

    // tp.freq conflicts with master's old_hiband (hiband)
    setup_tp(tp);
    tp.freq = 12322000; // hiband = 1
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 1,
           "Conflicting band (hiband) should return 1");

    // 4b. Band check with uninitialized tp.diseqc_param (zeroed, as in real
    // requests): the adapter's diseqc_param settings apply.
    tp.clear();
    tp.freq = 12322000;
    master_ad.old_hiband = 1;
    ASSERT(
        compare_slave_parameters(&slave_ad, &tp) == 0,
        "Highband tp with empty diseqc_param should match master old_hiband=1");
    master_ad.old_hiband = 0;
    ASSERT(compare_slave_parameters(&slave_ad, &tp) == 1,
           "Highband tp with empty diseqc_param should conflict with master "
           "old_hiband=0");

    // 5. Test slave check (when master_ad is used by slave_ad)
    master_ad.used[1] = 1; // master_ad is used by slave_ad (id 1)

    // Set slave adapter parameters
    slave_ad.old_pol = 0;
    slave_ad.old_hiband = 0;
    slave_ad.old_diseqc = 0;

    setup_tp(tp);
    tp.pol = 2; // conflicts with slave_ad (old_pol = 0)
    ASSERT(compare_slave_parameters(&master_ad, &tp) == 1,
           "Conflicting polarization on slave adapter should return 1");

    setup_tp(tp);
    tp.pol = 1; // matches
    ASSERT(compare_slave_parameters(&master_ad, &tp) == 0,
           "Matching polarization on slave adapter should return 0");

    // Reset global array
    for (auto &slot : a)
        slot = nullptr;

    return 0;
}

// mark_pid_add is the only writer of adapter pids: reject anything outside
// 0..8192 so client values never index the fixed-size pid tables.
int test_mark_pid_add_bounds() {
    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    ASSERT(mark_pid_add(0, 0, 8193) == -1, "pid 8193 must be rejected");
    ASSERT(mark_pid_add(0, 0, 99999) == -1, "pid 99999 must be rejected");
    ASSERT(mark_pid_add(0, 0, -5) == -1, "negative pid must be rejected");
    ASSERT(find_pid(0, 8193) == NULL, "rejected pid must leave no entry");
    ASSERT(mark_pid_add(0, 0, 8192) == 0, "pids=all marker must be added");
    ASSERT(find_pid(0, 8192) != NULL, "pids=all marker must be found");

    a[0] = nullptr;
    return 0;
}

// Concurrent mark_pid_add lost sequence updates (duplicate SPid.order):
// next_pid_order must hand out unique nonzero values across threads.
int test_next_pid_order_concurrent() {
    adapter ad = {};
    ad.enabled = 1;
    ad.id = 0;
    const size_t nthreads = 8, per = 2000;
    std::vector<std::vector<uint32_t>> got(nthreads);
    std::vector<std::thread> th;
    for (size_t t = 0; t < nthreads; t++) {
        got[t].resize(per);
        th.emplace_back([&ad, &got, t] {
            for (size_t i = 0; i < per; i++)
                got[t][i] = ad.next_pid_order();
        });
    }
    for (auto &t : th)
        t.join();
    std::unordered_set<uint32_t> seen;
    for (auto &v : got)
        for (uint32_t o : v) {
            ASSERT(o != 0, "order must never be 0");
            ASSERT(!seen.count(o), "duplicate pid order across threads");
            seen.insert(o);
        }
    ASSERT(seen.size() == nthreads * per, "lost sequence updates");
    return 0;
}

// Exports check_cc errors per adapter over all ACTIVE pids.
int test_get_adapter_ccerrs() {
    adapter ad = {};
    adapter *saved_a = a[0];
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].cc_err = 5;
    ad.pids[0].cc_err2 = 200; // post-processing errors must not leak in
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].cc_err = 6;
    ad.pids[2].flags = PID_STATE_ACTIVE;
    ad.pids[2].cc_err = 70; // past the old summed pair
    ad.pids[3].flags = PID_STATE_INACTIVE;
    ad.pids[3].cc_err = 80; // inactive pids are skipped
    ASSERT_EQUAL(get_adapter_ccerrs(0), 81,
                 "ccerrs sums cc_err of all ACTIVE pids");

    // The web interface reads ad_ccerr from the adapter symbols.
    _symbols *cc = nullptr;
    for (_symbols *s = adapters_sym; s->name; s++)
        if (std::string_view(s->name) == "ad_ccerr")
            cc = s;
    ASSERT(cc != nullptr, "ad_ccerr is registered for the web interface");
    ASSERT(cc->type == VAR_FUNCTION_INT, "ad_ccerr is an int function var");
    get_data_int fun = reinterpret_cast<get_data_int>(cc->addr);
    ASSERT_EQUAL(fun(0), 81, "ad_ccerr reads get_adapter_ccerrs");

    a[0] = nullptr;
    ASSERT_EQUAL(get_adapter_ccerrs(0), 0, "no adapter, no ccerrs");
    a[0] = saved_a;
    return 0;
}

// Exports check_cc2 errors per adapter over all ACTIVE pids.
int test_get_adapter_ccerrs2() {
    adapter ad = {};
    adapter *saved_a = a[0];
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].cc_err2 = 3;
    ad.pids[0].cc_err = 100; // pre-processing errors must not leak in
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].cc_err2 = 4;
    ad.pids[2].flags = PID_STATE_ACTIVE;
    ad.pids[2].cc_err2 = 50; // past the old summed pair
    ad.pids[3].flags = PID_STATE_INACTIVE;
    ad.pids[3].cc_err2 = 60; // inactive pids are skipped
    ASSERT_EQUAL(get_adapter_ccerrs2(0), 57,
                 "ccerrs2 sums cc_err2 of all ACTIVE pids");

    // The web interface reads ad_ccerr2 from the adapter symbols.
    _symbols *cc2 = nullptr;
    for (_symbols *s = adapters_sym; s->name; s++)
        if (std::string_view(s->name) == "ad_ccerr2")
            cc2 = s;
    ASSERT(cc2 != nullptr, "ad_ccerr2 is registered for the web interface");
    ASSERT(cc2->type == VAR_FUNCTION_INT, "ad_ccerr2 is an int function var");
    get_data_int fun = reinterpret_cast<get_data_int>(cc2->addr);
    ASSERT_EQUAL(fun(0), 57, "ad_ccerr2 reads get_adapter_ccerrs2");

    a[0] = nullptr;
    ASSERT_EQUAL(get_adapter_ccerrs2(0), 0, "no adapter, no ccerrs2");
    a[0] = saved_a;
    return 0;
}

int test_demux_index() {
    int saved_offset = opts.demux_offset;
    adapter ad = {};
    ad.fn = 1;

    opts.demux_offset = 0;
    ASSERT_EQUAL(demux_index_for_frontend(1), 1,
                 "offset 0 maps frontend 1 to demux 1");
    ASSERT_EQUAL(ad.demux_index(), 1, "offset 0 maps ad->fn 1 to demux 1");

    opts.demux_offset = 7;
    ASSERT_EQUAL(demux_index_for_frontend(5), 12,
                 "offset 7 maps frontend 5 to demux 12");
    ASSERT_EQUAL(ad.demux_index(), 8, "offset 7 maps ad->fn 1 to demux 8");

    opts.demux_offset = saved_offset;
    return 0;
}

// DEC-ERRORS sums undecrypted packets over all ACTIVE pids, the
// same way ad_ccerr/ad_ccerr2 do since #1580.
int test_get_adapter_decerrs() {
    adapter ad = {};
    adapter *saved_a = a[0];
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].dec_err = 5;
    ad.pids[0].cc_err = 200; // continuity errors must not leak in
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].dec_err = 6;
    ad.pids[2].flags = PID_STATE_ACTIVE;
    ad.pids[2].dec_err = 70; // past the old summed pair
    ad.pids[MAX_PIDS - 1].flags = PID_STATE_ACTIVE;
    ad.pids[MAX_PIDS - 1].dec_err = 9; // the last slot counts too
    ad.pids[3].flags = PID_STATE_INACTIVE;
    ad.pids[3].dec_err = 80; // inactive pids are skipped
    ASSERT_EQUAL(get_adapter_decerrs(0), 90,
                 "decerrs sums dec_err of all ACTIVE pids");

    // The web interface reads ad_decerr from the adapter symbols.
    _symbols *dec = nullptr;
    for (_symbols *s = adapters_sym; s->name; s++)
        if (std::string_view(s->name) == "ad_decerr")
            dec = s;
    ASSERT(dec != nullptr, "ad_decerr is registered for the web interface");
    ASSERT(dec->type == VAR_FUNCTION_INT, "ad_decerr is an int function var");
    get_data_int fun = reinterpret_cast<get_data_int>(dec->addr);
    ASSERT_EQUAL(fun(0), 90, "ad_decerr reads get_adapter_decerrs");

    a[0] = nullptr;
    ASSERT_EQUAL(get_adapter_decerrs(0), 0, "no adapter, no decerrs");
    a[0] = saved_a;
    return 0;
}

int test_compare_tunning_parameters_sys() {
    adapter ad = {};
    adapter *saved_a = a[0];
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.tp.freq = 474000;
    ad.tp.diseqc = 1;
    ad.tp.mtype = QAM_64;
    ad.tp.sys = SYS_DVBT;

    transponder tp;
    tp.freq = 474000;
    tp.diseqc = 1;
    tp.mtype = QAM_64;

    tp.sys = SYS_DVBT;
    ASSERT_EQUAL(compare_tunning_parameters(0, &tp), 0,
                 "identical delivery system does not trigger retune");

    tp.sys = static_cast<fe_delivery_system_t>(SYS_DVBT2);
    ASSERT_EQUAL(compare_tunning_parameters(0, &tp), 1,
                 "DVBT to DVBT2 change triggers retune even on same freq");

    tp.sys = SYS_DVBC_ANNEX_A;
    ASSERT_EQUAL(compare_tunning_parameters(0, &tp), 1,
                 "DVBT to DVBC change triggers retune even on same freq");

    tp.sys = std::nullopt;
    ASSERT_EQUAL(compare_tunning_parameters(0, &tp), 0,
                 "omitted delivery system preserves existing no-retune path");

    tp.sys = SYS_UNDEFINED;
    ASSERT_EQUAL(compare_tunning_parameters(0, &tp), 0,
                 "explicit SYS_UNDEFINED preserves existing no-retune path");

    ad.tp.sys = std::nullopt;
    tp.sys = SYS_DVBT;
    ASSERT_EQUAL(compare_tunning_parameters(0, &tp), 1,
                 "concrete delivery system retunes over undefined adapter sys");

    a[0] = saved_a;
    return 0;
}

int test_manual_sys_and_close_resets_active_frontend() {
    adapter ad = {};
    adapter *saved_a = a[0];
    a[0] = &ad;
    ad.id = 0;

    char valid[] = "0:dvbs2";
    set_adapters_delsys(valid);
    ASSERT(ad.manual_sys && ad.sys[0] == SYS_DVBS2 && ad.sys[1] == SYS_DVBS,
           "valid set_adapters_delsys sets manual_sys and delivery systems");

    char invalid[] = "0:bad";
    set_adapters_delsys(invalid);
    ASSERT(!ad.manual_sys && ad.sys[0] == SYS_UNDEFINED,
           "unknown set_adapters_delsys clears manual_sys");

    char repeated[] = "0:dvbs2,0:dvbt";
    set_adapters_delsys(repeated);
    ASSERT(ad.manual_sys && ad.sys[0] == SYS_DVBT &&
               ad.sys[1] == SYS_UNDEFINED,
           "later preset in the same option clears the earlier companion");

    ad.enabled = 1;
    ad.fe = -1;
    ad.sock = -1;
    ad.active_frontend = 1;
    close_adapter(0);
    ASSERT(!ad.enabled && ad.active_frontend == -1,
           "close_adapter resets active_frontend alongside fe");

    a[0] = saved_a;
    return 0;
}

static void setup_free_adapter(adapter &ad, int id, fe_delivery_system_t sys0,
                               fe_delivery_system_t sys1) {
    ad.id = id;
    ad.enabled = 1;
    ad.master_sid = -1;
    ad.master_source = -1;
    ad.sid_cnt = 0;
    ad.sys[0] = sys0;
    ad.sys[1] = sys1;
}

// First-gen requests prefer T/C-only tuners and fall back to T2/C2 (#1619).
int test_get_free_adapter_prefers_first_gen() {
    for (auto &slot : a)
        slot = nullptr;

    std::array<adapter, 4> ads{};
    setup_free_adapter(ads[0], 0, static_cast<fe_delivery_system_t>(SYS_DVBT2),
                       SYS_DVBT);
    setup_free_adapter(ads[1], 1, SYS_DVBT, SYS_UNDEFINED);
    setup_free_adapter(ads[2], 2, static_cast<fe_delivery_system_t>(SYS_DVBC2),
                       SYS_DVBC_ANNEX_A);
    setup_free_adapter(ads[3], 3, SYS_DVBC_ANNEX_A, SYS_UNDEFINED);
    for (size_t i = 0; i < std::size(ads); i++)
        a[i] = &ads[i];

    transponder tp;
    tp.freq = 474000000;
    tp.sys = SYS_DVBT;
    ASSERT(get_free_adapter(&tp) == 1,
           "DVB-T request must prefer the T-only tuner over a T2 tuner");
    tp.sys = static_cast<fe_delivery_system_t>(SYS_DVBT2);
    ASSERT(get_free_adapter(&tp) == 0, "DVB-T2 request must use the T2 tuner");
    tp.sys = SYS_DVBC_ANNEX_A;
    ASSERT(get_free_adapter(&tp) == 3,
           "DVB-C request must prefer the C-only tuner over a C2 tuner");
    tp.sys = static_cast<fe_delivery_system_t>(SYS_DVBC2);
    ASSERT(get_free_adapter(&tp) == 2, "DVB-C2 request must use the C2 tuner");

    // With every first-gen tuner busy, fall back to the second-gen tuner.
    ads[1].sid_cnt = 1;
    tp.sys = SYS_DVBT;
    ASSERT(get_free_adapter(&tp) == 0,
           "DVB-T request must fall back to a T2 tuner when T-only is busy");
    ads[1].sid_cnt = 0;
    ads[3].sid_cnt = 1;
    tp.sys = SYS_DVBC_ANNEX_A;
    ASSERT(get_free_adapter(&tp) == 2,
           "DVB-C request must fall back to a C2 tuner when C-only is busy");
    ads[3].sid_cnt = 0;

    // Index order is kept among first-gen-only tuners.
    setup_free_adapter(ads[2], 2, SYS_DVBT, SYS_UNDEFINED);
    tp.sys = SYS_DVBT;
    ASSERT(get_free_adapter(&tp) == 1,
           "first T-only tuner in index order must win");

    // Other delivery systems keep the old first-free behaviour.
    for (auto &slot : a)
        slot = nullptr;
    setup_free_adapter(ads[0], 0, static_cast<fe_delivery_system_t>(SYS_DVBS2),
                       SYS_DVBS);
    setup_free_adapter(ads[1], 1, SYS_DVBS, SYS_UNDEFINED);
    a[0] = &ads[0];
    a[1] = &ads[1];
    tp.sys = SYS_DVBS;
    ASSERT(get_free_adapter(&tp) == 0,
           "DVB-S request must keep first-free adapter order");

    for (auto &slot : a)
        slot = nullptr;
    return 0;
}

static int open_order[MAX_ADAPTERS];
static int open_attempts;

static int failing_open(adapter *ad) {
    if (open_attempts < MAX_ADAPTERS)
        open_order[open_attempts] = ad->id;
    open_attempts++;
    return 1;
}

// Uninitialized slots follow the same preference, without retrying opens.
int test_get_free_adapter_uninitialized_first_gen() {
    for (auto &slot : a)
        slot = nullptr;
    open_attempts = 0;

    std::array<adapter, 2> ads{};
    setup_free_adapter(ads[0], 0, static_cast<fe_delivery_system_t>(SYS_DVBT2),
                       SYS_DVBT);
    setup_free_adapter(ads[1], 1, SYS_DVBT, SYS_UNDEFINED);
    for (auto &ad : ads) {
        ad.enabled = 0;
        ad.open = failing_open;
    }
    a[0] = &ads[0];
    a[1] = &ads[1];

    transponder tp;
    tp.freq = 474000000;
    tp.sys = SYS_DVBT;
    ASSERT(get_free_adapter(&tp) == -1,
           "failing opens must leave no adapter to return");
    ASSERT(open_attempts == 2,
           "each uninitialized slot must be opened at most once");
    ASSERT(open_order[0] == 1 && open_order[1] == 0,
           "T-only slot must open before falling back to the T2 slot");

    for (auto &slot : a)
        slot = nullptr;
    return 0;
}

// Slave tuners follow the same first-gen preference as regular tuners.
int test_get_free_adapter_slave_first_gen() {
    for (auto &slot : a)
        slot = nullptr;

    std::array<adapter, 3> ads{};
    setup_free_adapter(ads[0], 0, static_cast<fe_delivery_system_t>(SYS_DVBT2),
                       SYS_DVBT);
    setup_free_adapter(ads[1], 1, SYS_DVBT, SYS_UNDEFINED);
    setup_free_adapter(ads[2], 2, SYS_DVBS, SYS_UNDEFINED);
    // Both tuners hang off adapter 2, whose polarity conflicts with the
    // request, so only the slave scan can take them.
    ads[0].master_source = 2;
    ads[1].master_source = 2;
    for (size_t i = 0; i < std::size(ads); i++)
        a[i] = &ads[i];

    transponder tp;
    tp.sys = SYS_DVBT;
    tp.pol = 2; // conflicts with adapter 2's old_pol = 0
    ASSERT(get_free_adapter(&tp) == 1,
           "DVB-T slave request must prefer the T-only slave tuner");

    for (auto &slot : a)
        slot = nullptr;
    return 0;
}

int main() {
    opts.log = 1;
    opts.debug = 255;
    strcpy(thread_info[thread_index].thread_name, "test_adapter");

    TEST_FUNC(test_get_lnb_hiband_universal(),
              "test test_get_lnb_hiband with universal LNB parameters");
    TEST_FUNC(test_get_lnb_int_freq_universal(),
              "test get_lnb_int_freq with universal LNB parameters");
    TEST_FUNC(test_get_lnb_hiband_kuband(),
              "test get_lnb_hiband with Ku-band linear LNB parameters");
    TEST_FUNC(
        test_get_lnb_int_freq_kuband(),
        "test get_lnb_int_freq with typical Ku-band linear LNB parameters");
    TEST_FUNC(test_get_lnb_hiband_cband(),
              "test get_lnb_hiband with C-band linear LNB parameters");
    TEST_FUNC(test_get_lnb_int_freq_cband(),
              "test get_lnb_int_freq with C-band LNB parameters");
    TEST_FUNC(test_update_pids(), "test update_pids and sort_pids");
    TEST_FUNC(test_describe_adapter_large_plp_ds(),
              "test describe_adapter with ten-digit plp and ds");
    TEST_FUNC(test_set_absolute_src_bounds(),
              "test set_absolute_src adapter bounds");
    TEST_FUNC(test_get_adapter_name_bounded(),
              "test get_adapter_name stays within max_size");
    TEST_FUNC(test_tune_flushes_dvr_in_read_dmx(),
              "test tune() leaves the DVR buffer flush to read_dmx()");
    TEST_FUNC(test_find_pid_unsorted(),
              "test find_pid with entries behind INACTIVE slots");
    TEST_FUNC(test_update_pids_max_pids_floor(),
              "test max_pids floor and error below the minimum pid count");
    TEST_FUNC(test_update_pids_del_filters_error(),
              "test removal error is always reported");
#ifndef DISABLE_PMT
    TEST_FUNC(test_update_pids_psi_migration(),
              "test active pid migration to PSI section filter");
#endif
#ifndef DISABLE_LINUXDVB
    TEST_FUNC(test_dvb_demux_shared_pid_count(),
              "test shared demux fd pid count");
#endif
    TEST_FUNC(test_compare_slave_parameters(),
              "test compare_slave_parameters with std::optional");
    TEST_FUNC(test_mark_pid_add_bounds(), "test mark_pid_add pid bounds");
    TEST_FUNC(test_next_pid_order_concurrent(),
              "test concurrent next_pid_order hands out unique orders");
    TEST_FUNC(test_get_adapter_ccerrs2(),
              "test post-processing cc errors are exported as ad_ccerr2");
    TEST_FUNC(test_get_adapter_ccerrs(),
              "test pre-processing cc errors are exported as ad_ccerr");
    TEST_FUNC(test_demux_index(),
              "test demux_index_for_frontend and adapter::demux_index");
    TEST_FUNC(test_get_adapter_decerrs(),
              "test decrypt errors are exported as ad_decerr");
    TEST_FUNC(test_compare_tunning_parameters_sys(),
              "test compare_tunning_parameters detects delivery system changes");
    TEST_FUNC(test_manual_sys_and_close_resets_active_frontend(),
              "test manual_sys preset tracking and active_frontend close reset");
    TEST_FUNC(test_get_free_adapter_prefers_first_gen(),
              "test get_free_adapter prefers first-gen tuners, falls back "
              "to second-gen");
    TEST_FUNC(test_get_free_adapter_uninitialized_first_gen(),
              "test get_free_adapter prefers uninitialized first-gen slots");
    TEST_FUNC(test_get_free_adapter_slave_first_gen(),
              "test get_free_adapter prefers first-gen slave tuners");

    return 0;
}
