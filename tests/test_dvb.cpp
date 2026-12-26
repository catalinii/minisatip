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
#include "dvb.h"
#include "minisatip.h"
#ifndef DISABLE_PMT
#include "pmt.h"
#endif
#include "utils.h"
#include "utils/testing.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdarg>
#include <fcntl.h>
#include <linux/dvb/frontend.h>
#include <string>
#include <string.h>
#include <string_view>
#include <unistd.h>

extern bool dvb_lock_retry_due(adapter *ad, int64_t now);
extern bool dvb_lock_retry_update(adapter *ad, int64_t now, bool status_valid);
extern int dvb_get_signal(adapter *ad);
extern int dvb_tune(int aid, transponder *tp);
extern int setup_switch(adapter *ad, bool force);
extern int dvb_is_psi(adapter *ad, int pid);
extern int dvb_set_psi_pes_filter(adapter *ad, int i_pid);
#ifndef DISABLE_PMT
extern int pmt_del(int id);
extern void pmt_add_active_pmt(adapter *ad, int pmt_id);
extern void pmt_add_caid(SPMT *pmt, int caid, int capid, uint8_t *data,
                         int len);
extern void clear_pmt_for_adapter(int aid);
extern int process_pat(int filter, unsigned char *b, int len, void *opaque);
extern int process_pmt(int filter, unsigned char *b, int len, void *opaque);
extern int match_filter(SFilter *f, unsigned char *b);
#endif
using dvb_frontend_probe_fn = void (*)(int aid, adapter *ad,
                                       dvb_frontend &frontend);
using dvb_frontend_open_fn = int (*)(const char *path);

extern int dvb_frontend_for_system(const std::vector<dvb_frontend> &frontends,
                                   int current, fe_delivery_system_t sys);
extern void dvb_merge_frontend_systems(fe_delivery_system_t *systems,
                                       const dvb_frontend &frontend);
extern void dvb_probe_shared_frontends(adapter *ad, int aid,
                                       dvb_frontend_probe_fn probe);
extern int dvb_select_frontend(adapter *ad, fe_delivery_system_t sys,
                               dvb_frontend_open_fn open_fe);
extern int dvb_open_device(adapter *ad);
extern int dvb_close(adapter *ad);
extern int dvb_open_frontends(adapter *ad, dvb_frontend_open_fn open_fe);

int test_shared_frontend_systems() {
    constexpr auto dvbt2 = static_cast<fe_delivery_system_t>(SYS_DVBT2);
    dvb_frontend satellite{0, {{SYS_DVBS, SYS_DVBS2}}};
    dvb_frontend terrestrial{1, {{SYS_DVBT, dvbt2, SYS_DVBC_ANNEX_A}}};
    std::vector<dvb_frontend> frontends{satellite, terrestrial};
    std::array<fe_delivery_system_t, MAX_DELSYS> systems{};

    dvb_merge_frontend_systems(systems.data(), satellite);
    dvb_merge_frontend_systems(systems.data(), terrestrial);
    dvb_merge_frontend_systems(systems.data(), satellite);
    ASSERT(systems[0] == SYS_DVBS && systems[1] == SYS_DVBS2 &&
               systems[2] == SYS_DVBT && systems[3] == dvbt2 &&
               systems[4] == SYS_DVBC_ANNEX_A &&
               systems[5] == SYS_UNDEFINED,
           "shared frontend delivery systems must be combined without duplicates");
    ASSERT(dvb_frontend_for_system(frontends, 0, dvbt2) == 1,
           "terrestrial requests select the terrestrial frontend");
    ASSERT(dvb_frontend_for_system(frontends, 1, SYS_DVBS2) == 0,
           "satellite requests switch back to the satellite frontend");
    ASSERT(dvb_frontend_for_system(frontends, 0, SYS_ATSC) == -1,
           "unsupported delivery systems must not select a frontend");
    ASSERT(dvb_frontend_for_system(frontends, 1, SYS_UNDEFINED) == 1,
           "undefined delivery systems keep the current frontend");

    // Overlapping systems prefer keeping the current frontend over entry 0.
    std::vector<dvb_frontend> overlap{
        {0, {{SYS_DVBS, SYS_DVBC_ANNEX_A}}},
        {1, {{SYS_DVBT, SYS_DVBC_ANNEX_A}}}};
    ASSERT(dvb_frontend_for_system(overlap, 1, SYS_DVBC_ANNEX_A) == 1 &&
               dvb_frontend_for_system(overlap, 0, SYS_DVBC_ANNEX_A) == 0,
           "requests keep the current frontend when multiple match");

    // Overflow past MAX_DELSYS drops excess entries without overwriting earlier ones.
    std::array<fe_delivery_system_t, MAX_DELSYS> capped{};
    dvb_frontend full{0, {{SYS_DVBS, SYS_DVBS2, SYS_DVBT, dvbt2,
                           SYS_DVBC_ANNEX_A, SYS_DVBC_ANNEX_B, SYS_ATSC,
                           SYS_ISDBT, SYS_ISDBS, SYS_ISDBC}}};
    dvb_frontend extra{1, {{SYS_DSS}}};
    dvb_merge_frontend_systems(capped.data(), full);
    dvb_merge_frontend_systems(capped.data(), extra);
    ASSERT(capped[0] == SYS_DVBS && capped[MAX_DELSYS - 1] == SYS_ISDBC &&
               std::ranges::find(capped, SYS_DSS) == capped.end(),
           "MAX_DELSYS cap preserves existing entries on overflow");
    return 0;
}

static struct {
    bool fail_fe0;
    bool fail_fe1;
    int fe0_calls;
    int fe1_calls;
} mock_probe_state;

static void mock_probe_frontend(int, adapter *, dvb_frontend &frontend) {
    constexpr auto dvbt2 = static_cast<fe_delivery_system_t>(SYS_DVBT2);
    if (frontend.number == 0) {
        ++mock_probe_state.fe0_calls;
        if (!mock_probe_state.fail_fe0) {
            frontend.sys[0] = SYS_DVBS;
            frontend.sys[1] = SYS_DVBS2;
        }
    } else if (frontend.number == 1) {
        ++mock_probe_state.fe1_calls;
        if (!mock_probe_state.fail_fe1) {
            frontend.sys[0] = SYS_DVBT;
            frontend.sys[1] = dvbt2;
        }
    }
}

int test_shared_frontend_probe_gap_fill() {
    constexpr auto dvbt2 = static_cast<fe_delivery_system_t>(SYS_DVBT2);

    // 1. EBUSY on fe1 at discovery, then open-time gap-fill merges fe1 into ad->sys.
    adapter ad = {};
    ad.dvb_frontends = {{0, {}}, {1, {}}};
    mock_probe_state = {false, true, 0, 0};
    dvb_probe_shared_frontends(&ad, 0, mock_probe_frontend);
    ASSERT(mock_probe_state.fe0_calls == 1 && mock_probe_state.fe1_calls == 1,
           "discovery probes both frontends");
    ASSERT(ad.sys[0] == SYS_DVBS && ad.sys[1] == SYS_DVBS2 &&
               ad.sys[2] == SYS_UNDEFINED,
           "partial discovery populates only fe0 systems");

    mock_probe_state.fail_fe1 = false;
    dvb_probe_shared_frontends(&ad, 0, mock_probe_frontend);
    ASSERT(mock_probe_state.fe0_calls == 1 && mock_probe_state.fe1_calls == 2,
           "gap-fill skips already-probed fe0 and retries fe1");
    ASSERT(ad.sys[0] == SYS_DVBS && ad.sys[1] == SYS_DVBS2 &&
               ad.sys[2] == SYS_DVBT && ad.sys[3] == dvbt2,
           "gap-fill merges newly probed fe1 systems into ad->sys");

    dvb_probe_shared_frontends(&ad, 0, mock_probe_frontend);
    ASSERT(mock_probe_state.fe0_calls == 1 && mock_probe_state.fe1_calls == 2,
           "complete adapter does zero extra probes");

    // 2. Both fail at discovery, both succeed at open: full union lands in ad->sys.
    adapter both = {};
    both.dvb_frontends = {{0, {}}, {1, {}}};
    mock_probe_state = {true, true, 0, 0};
    dvb_probe_shared_frontends(&both, 0, mock_probe_frontend);
    ASSERT(both.sys[0] == SYS_UNDEFINED, "double EBUSY leaves ad->sys empty");
    mock_probe_state.fail_fe0 = false;
    mock_probe_state.fail_fe1 = false;
    dvb_probe_shared_frontends(&both, 0, mock_probe_frontend);
    ASSERT(both.sys[0] == SYS_DVBS && both.sys[2] == SYS_DVBT,
           "open-time gap-fill recovers full union when both failed at boot");

    // 3. Manual preset (-Y) is preserved across discovery and gap-fill.
    adapter preset = {};
    preset.dvb_frontends = {{0, {}}, {1, {}}};
    preset.sys[0] = SYS_DVBS2;
    preset.manual_sys = true;
    mock_probe_state = {false, true, 0, 0};
    dvb_probe_shared_frontends(&preset, 0, mock_probe_frontend);
    mock_probe_state.fail_fe1 = false;
    dvb_probe_shared_frontends(&preset, 0, mock_probe_frontend);
    ASSERT(preset.sys[0] == SYS_DVBS2 && preset.sys[1] == SYS_UNDEFINED,
           "manual_sys prevents discovery and gap-fill from widening ad->sys");
    ASSERT(preset.dvb_frontends[1].sys[0] == SYS_DVBT,
           "manual_sys still records per-frontend capabilities for switching");

    // 4. Single-frontend adapter skips shared probing entirely.
    adapter single = {};
    single.dvb_frontends = {{0, {}}};
    mock_probe_state = {false, false, 0, 0};
    dvb_probe_shared_frontends(&single, 0, mock_probe_frontend);
    ASSERT(mock_probe_state.fe0_calls == 0,
           "single-frontend adapter does no shared probe");
    return 0;
}

static struct {
    int calls;
    bool fail_fe0;
    bool fail_fe1;
    std::string last_path;
    int last_fd = -1;
} mock_open_state;

static int mock_open_frontend(const char *path) {
    ++mock_open_state.calls;
    mock_open_state.last_path = path;
    if (mock_open_state.fail_fe0 &&
        std::string_view(path).ends_with("frontend0")) {
        errno = EBUSY;
        return -1;
    }
    if (mock_open_state.fail_fe1 &&
        std::string_view(path).ends_with("frontend1")) {
        errno = EBUSY;
        return -1;
    }
    mock_open_state.last_fd = open("/dev/null", O_RDWR);
    return mock_open_state.last_fd;
}

int test_shared_frontend_select() {
    struct FdGuard {
        int &fd;
        ~FdGuard() {
            if (fd >= 0)
                close(fd);
        }
    };
    constexpr auto dvbt2 = static_cast<fe_delivery_system_t>(SYS_DVBT2);
    adapter ad = {};
    ad.id = 0;
    ad.pa = 99;
    ad.fn = 0;
    ad.sock = -1;
    ad.dmx_source = -1;
    ad.dvb_frontends = {{0, {{SYS_DVBS, SYS_DVBS2}}}, {1, {{SYS_DVBT, dvbt2}}}};
    FdGuard ad_fe_guard{ad.fe};

    // Guard: not-open adapter (fe < 0) returns 0 without opening.
    ad.fe = -1;
    ad.active_frontend = -1;
    mock_open_state = {};
    ASSERT_EQUAL(dvb_select_frontend(&ad, dvbt2, mock_open_frontend), 0,
                 "not-open adapter returns 0 so dvb_tune fails via fd check");
    ASSERT_EQUAL(mock_open_state.calls, 0, "not-open guard opens no fd");

    // Both frontends held open; same-target and SYS_UNDEFINED are no-ops.
    ad.dvb_frontends[0].fd = open("/dev/null", O_RDWR);
    ad.dvb_frontends[1].fd = open("/dev/null", O_RDWR);
    ASSERT(ad.dvb_frontends[0].fd >= 0 && ad.dvb_frontends[1].fd >= 0,
           "need stand-in frontend fds");
    ad.fe = ad.dvb_frontends[0].fd;
    ad.active_frontend = 0;
    ad.tp.freq = 11362000;
    ASSERT_EQUAL(dvb_select_frontend(&ad, SYS_DVBS2, mock_open_frontend), 0,
                 "already on matching frontend is a no-op");
    ASSERT_EQUAL(dvb_select_frontend(&ad, SYS_UNDEFINED, mock_open_frontend), 0,
                 "SYS_UNDEFINED keeps current frontend");
    ASSERT_EQUAL(mock_open_state.calls, 0, "no-op selection opens no fd");

    // Unsupported delivery system returns -1 and clears tp.freq.
    ASSERT_EQUAL(dvb_select_frontend(&ad, SYS_ATSC, mock_open_frontend), -1,
                 "unsupported delsys returns -1");
    ASSERT(ad.tp.freq.value_or(-1) == 0 && ad.active_frontend == 0 &&
               ad.fe == ad.dvb_frontends[0].fd,
           "unsupported delsys clears tp.freq while keeping open frontend");

    // Keep-open switch 0 -> 1 swaps fe fd without opening or LNB state reset.
    ad.old_diseqc = 1;
    ad.old_hiband = 1;
    ad.old_pol = 2;
    ASSERT_EQUAL(dvb_select_frontend(&ad, dvbt2, mock_open_frontend), 0,
                 "switch from fe0 to fe1 succeeds");
    ASSERT(ad.active_frontend == 1 && ad.fe == ad.dvb_frontends[1].fd &&
               ad.dmx_source == -1 && ad.old_diseqc == 1 &&
               ad.old_hiband == 1 && ad.old_pol == 2 &&
               mock_open_state.calls == 0,
           "keep-open switch swaps fd, keeps LNB cache, opens nothing");

    // Switch 1 -> 0 with dmx_source >= 0 updates dmx_source to target.
    ad.dmx_source = 1;
    ASSERT_EQUAL(dvb_select_frontend(&ad, SYS_DVBS, mock_open_frontend), 0,
                 "switch back to fe0 succeeds");
    ASSERT(ad.active_frontend == 0 && ad.fe == ad.dvb_frontends[0].fd &&
               ad.dmx_source == 0 && mock_open_state.calls == 0,
           "switch updates active dmx_source to target frontend");

    // Fallback: fe1 not held open, close/open succeeds and resets LNB cache.
    close(ad.dvb_frontends[1].fd);
    ad.dvb_frontends[1].fd = -1;
    ad.tp.freq = 474000;
    ad.dmx_source = 0;
    mock_open_state = {};
    ASSERT_EQUAL(dvb_select_frontend(&ad, dvbt2, mock_open_frontend), 0,
                 "fallback switch to unheld fe1 succeeds");
    ASSERT(ad.active_frontend == 1 && ad.fe == ad.dvb_frontends[1].fd &&
               ad.fe >= 0 && ad.dvb_frontends[0].fd == -1 &&
               ad.old_diseqc == -1 && ad.old_hiband == -1 &&
               ad.old_pol == -1 && mock_open_state.calls == 1 &&
               mock_open_state.last_path == "/dev/dvb/adapter99/frontend1" &&
               ad.dmx_source == 1,
           "fallback opens target, closes current, resets LNB, retargets dmx");

    // Fallback single failure: target fails, reopen previous succeeds.
    ad.dvb_frontends[0].fd = -1;
    ad.tp.freq = 474000;
    ad.force_close = 0;
    mock_open_state = {0, true, false, ""};
    ASSERT_EQUAL(dvb_select_frontend(&ad, SYS_DVBS, mock_open_frontend), -1,
                 "single open failure returns -1");
    ASSERT(ad.fe >= 0 && ad.fe == ad.dvb_frontends[1].fd &&
               ad.active_frontend == 1 && mock_open_state.calls == 2 &&
               ad.tp.freq.value_or(-1) == 0 && ad.force_close == 0,
           "single failure reopens previous fe and clears tp.freq");

    // Double failure: both target and previous fail -> request_adapter_close.
    ad.tp.freq = 474000;
    mock_open_state = {0, true, true, ""};
    ASSERT_EQUAL(dvb_select_frontend(&ad, SYS_DVBS, mock_open_frontend), -1,
                 "double open failure returns -1");
    ASSERT(ad.fe == -1 && ad.active_frontend == -1 &&
               ad.dvb_frontends[0].fd == -1 && ad.dvb_frontends[1].fd == -1 &&
               mock_open_state.calls == 2 &&
               ad.tp.freq.value_or(-1) == 0 && ad.force_close == 1,
           "double failure clears state and requests adapter close");

    // Failure with previous == -1 skips bogus frontend-1 reopen attempt.
    ad.dvb_frontends[0].fd = open("/dev/null", O_RDWR);
    ASSERT(ad.dvb_frontends[0].fd >= 0, "need stand-in fd for previous test");
    ad.fe = ad.dvb_frontends[0].fd;
    ad.active_frontend = -1;
    ad.tp.freq = 474000;
    ad.force_close = 0;
    mock_open_state = {0, false, true, ""};
    ASSERT_EQUAL(dvb_select_frontend(&ad, dvbt2, mock_open_frontend), -1,
                 "failure with previous==-1 returns -1");
    ASSERT(mock_open_state.calls == 1 && ad.fe == -1 &&
               ad.dvb_frontends[0].fd == -1 && ad.active_frontend == -1 &&
               ad.tp.freq.value_or(-1) == 0 && ad.force_close == 1,
           "previous==-1 failure never attempts frontend-1 reopen");

    // Single-frontend guard fires even when fe is open and delsys mismatches.
    adapter single = {};
    single.dvb_frontends = {{0, {{SYS_DVBS}}}};
    single.fe = open("/dev/null", O_RDWR);
    ASSERT(single.fe >= 0, "need stand-in fd for single-frontend test");
    FdGuard single_fe_guard{single.fe};
    single.active_frontend = 0;
    single.tp.freq = 474000;
    mock_open_state = {};
    ASSERT_EQUAL(dvb_select_frontend(&single, SYS_ATSC, mock_open_frontend), 0,
                 "single-frontend adapter bypasses frontend selection");
    ASSERT(mock_open_state.calls == 0 && single.tp.freq.value_or(0) == 474000,
           "single-frontend guard skips selection without clearing tp.freq");

    // dvb_tune integration: resets lock retry state on shared-frontend failure.
    adapter *saved_a0 = a[0];
    a[0] = &ad;
    ad.enabled = 1;
    ad.fe = -1;
    ad.active_frontend = -1;
    ad.lock_retry_armed = true;
    ad.new_gs = 1;
    ad.tp.sys = dvbt2;
    ASSERT_EQUAL(dvb_tune(0, &ad.tp), -500,
                 "dvb_tune returns -500 on not-open shared-frontend adapter");
    ASSERT(!ad.lock_retry_armed && ad.new_gs == 0,
           "dvb_tune clears retry state before failing on closed fd");

    ad.fe = open("/dev/null", O_RDWR);
    ASSERT(ad.fe >= 0, "need stand-in fd for dvb_tune unsupported delsys");
    ad.active_frontend = 0;
    ad.lock_retry_armed = true;
    ad.new_gs = 1;
    ad.tp.sys = SYS_ATSC;
    ad.tp.freq = 474000;
    ASSERT_EQUAL(dvb_tune(0, &ad.tp), -500,
                 "dvb_tune returns -500 when frontend selection fails");
    ASSERT(!ad.lock_retry_armed && ad.new_gs == 0 &&
               ad.tp.freq.value_or(-1) == 0,
           "dvb_tune clears retry state and tp.freq on selection failure");
    a[0] = saved_a0;

    close(ad.fe);
    ad.fe = -1;
    // Lifecycle resets: dvb_close and failed dvb_open_device clear state.
    ad.dvb_frontends[0].fd = open("/dev/null", O_RDWR);
    ad.dvb_frontends[1].fd = open("/dev/null", O_RDWR);
    ASSERT(ad.dvb_frontends[0].fd >= 0 && ad.dvb_frontends[1].fd >= 0,
           "need stand-in fds for dvb_close");
    ad.fe = ad.dvb_frontends[0].fd;
    ad.dmx = open("/dev/null", O_RDWR);
    ASSERT(ad.dmx >= 0, "need stand-in dmx fd for dvb_close");
    ad.active_frontend = 1;
    int saved_fe0 = ad.dvb_frontends[0].fd;
    int saved_fe1 = ad.dvb_frontends[1].fd;
    ASSERT_EQUAL(dvb_close(&ad), 0, "dvb_close succeeds");
    ASSERT(ad.dmx == -1 && ad.fe == -1 && ad.active_frontend == -1 &&
               ad.dvb_frontends[0].fd == -1 && ad.dvb_frontends[1].fd == -1 &&
               fcntl(saved_fe0, F_GETFD) == -1 && errno == EBADF &&
               fcntl(saved_fe1, F_GETFD) == -1 && errno == EBADF,
           "dvb_close closes dmx and all frontend fds, resets state");

    ad.active_frontend = 1;
    ASSERT_EQUAL(dvb_open_device(&ad), 1,
                 "dvb_open_device fails on missing adapter99");
    ASSERT(ad.fe == -1 && ad.dvr == -1 && ad.active_frontend == -1 &&
               ad.dvb_frontends[0].fd == -1 && ad.dvb_frontends[1].fd == -1,
           "failed dvb_open_device resets fds and active_frontend");
    return 0;
}

int test_dvb_open_frontends_partial_failure() {
    adapter ad = {};
    ad.dmx = -1;
    ad.pa = 99;
    ad.fn = 0;
    ad.dvb_frontends = {{0, {{SYS_DVBS}}}, {1, {{SYS_DVBT}}}};

    // Both open: fds stored, ad->fe aliases the primary (fn) frontend.
    mock_open_state = {};
    ASSERT_EQUAL(dvb_open_frontends(&ad, mock_open_frontend), 0,
                 "open_frontends succeeds when both frontends open");
    ASSERT(ad.dvb_frontends[0].fd >= 0 && ad.dvb_frontends[1].fd >= 0 &&
               ad.fe == ad.dvb_frontends[0].fd,
           "open_frontends stores fds and aliases primary into ad->fe");
    ASSERT_EQUAL(dvb_close(&ad), 0, "dvb_close after open_frontends");
    ASSERT(ad.fe == -1 && ad.dvb_frontends[0].fd == -1 &&
               ad.dvb_frontends[1].fd == -1,
           "dvb_close releases frontends opened by open_frontends");

    // Secondary fails: adapter still opens on the primary frontend.
    mock_open_state = {0, false, true, ""};
    ASSERT_EQUAL(dvb_open_frontends(&ad, mock_open_frontend), 0,
                 "open_frontends tolerates secondary frontend failure");
    ASSERT(ad.fe == ad.dvb_frontends[0].fd && ad.fe >= 0 &&
               ad.dvb_frontends[1].fd == -1,
           "secondary failure leaves fd=-1 and primary aliased");
    ASSERT_EQUAL(dvb_close(&ad), 0, "dvb_close after partial open");

    // Primary fails after secondary opened: opened fd must be closed.
    mock_open_state = {0, true, false, ""};
    ASSERT_EQUAL(dvb_open_frontends(&ad, mock_open_frontend), 1,
                 "open_frontends fails when primary frontend fails");
    int orphan = mock_open_state.last_fd;
    ASSERT(ad.fe == -1 && ad.dvb_frontends[0].fd == -1 &&
               ad.dvb_frontends[1].fd == -1 && orphan >= 0 &&
               fcntl(orphan, F_GETFD) == -1 && errno == EBADF,
           "primary failure closes the already-opened secondary fd");
    return 0;
}

static int lock_recovery_wakeup_calls;

int count_lock_recovery_wakeup(adapter *, int, int) {
    ++lock_recovery_wakeup_calls;
    return 0;
}

int test_detect_dvb_parameters_general() {
    transponder tp;
    char query[128] = "?fe=0&src=1&freq=11361.75&pol=h&ro=0.35&msys=dvbs2&"
                      "mtype=qpsk&plts=off&sr=22000&fec=23&pids=0,16,201,302";
    detect_dvb_parameters(query, &tp);

    ASSERT(tp.fe == 0, "fe parsed incorrectly");
    ASSERT(tp.diseqc == 1, "src parsed incorrectly");
    ASSERT(tp.freq == 11361750, "freq parsed incorrectly");
    ASSERT(tp.pol == 2, "pol parsed incorrectly");
    ASSERT(tp.ro == ROLLOFF_35, "ro parsed incorrectly");
    ASSERT(tp.sys == SYS_DVBS2, "msys parsed incorrectly");
    ASSERT(tp.mtype == 0, "mtype parsed incorrectly");
    ASSERT(tp.plts == 1, "plts parsed incorrectly");
    ASSERT(tp.sr == 22000000, "sr parsed incorrectly");
    ASSERT(tp.fec == 2, "fec parsed incorrectly");
    ASSERT(tp.pids.size() == 4 && tp.pids.contains(0) && tp.pids.contains(16) &&
               tp.pids.contains(201) && tp.pids.contains(302),
           "pids parsed incorrectly");

    return 0;
}

int test_detect_dvb_parameters_roll_off() {
    transponder tp;

    // Undefined (should remain nullopt)
    char query[128] = "?freq=11734";
    detect_dvb_parameters(query, &tp);
    ASSERT(tp.ro == std::nullopt, "ro parsed incorrectly");

    // Various recognized values
    strcpy(query, "?freq=11734&ro=0.35");
    detect_dvb_parameters(query, &tp);
    ASSERT(tp.ro == ROLLOFF_35, "ro parsed incorrectly");
    strcpy(query, "?freq=11734&ro=0.25");
    detect_dvb_parameters(query, &tp);
    ASSERT(tp.ro == ROLLOFF_25, "ro parsed incorrectly");
    strcpy(query, "?freq=11734&ro=0.20");
    detect_dvb_parameters(query, &tp);
    ASSERT(tp.ro == ROLLOFF_20, "ro parsed incorrectly");

    return 0;
}

int test_detect_dvb_parameters_edge_cases() {
    transponder tp;

    // Test pids=all mapping to 8192
    char query1[128] = "?freq=11362&pids=all";
    detect_dvb_parameters(query1, &tp);
    ASSERT(tp.pids.size() == 1 && tp.pids.contains(8192),
           "pids=all parsed incorrectly");

    // Test pids=none mapping to empty set
    char query2[128] = "?freq=11362&pids=none";
    detect_dvb_parameters(query2, &tp);
    ASSERT(tp.pids.empty(), "pids=none parsed incorrectly");

    // Test addpids, delpids, and x_pmt
    tp.pids.clear();
    tp.x_pmt = std::nullopt;
    char query3[128] = "?pids=1,2,3&addpids=4,5&delpids=2&x_pmt=123";
    detect_dvb_parameters(query3, &tp);
    ASSERT(tp.pids.size() == 4 && tp.pids.contains(1) && !tp.pids.contains(2) &&
               tp.pids.contains(3) && tp.pids.contains(4) &&
               tp.pids.contains(5),
           "pids/addpids/delpids parsed incorrectly");
    ASSERT(tp.x_pmt == 123, "x_pmt parsed incorrectly");

    // Test pls_mode and pls_code with PLS_MODE_ROOT
    char query4[128] = "?freq=11362&plsm=root&plsc=42";
    detect_dvb_parameters(query4, &tp);
    ASSERT(tp.pls_mode == PLS_MODE_ROOT, "pls_mode parsed incorrectly");
    ASSERT(tp.pls_code == 114384, "pls_code not calculated for ROOT mode");

    return 0;
}

// Client pids are capped at 8192 (the pids=all marker): larger values are
// dropped at parse so they never reach the fixed-size pid tables.
int test_detect_dvb_parameters_pids_bounds() {
    transponder tp;
    char query[128] = "?pids=0,100,8191,8192,8193,99999";
    detect_dvb_parameters(query, &tp);

    ASSERT(tp.pids.size() == 4, "out-of-range pids must be dropped");
    ASSERT(tp.pids.contains(8192), "the pids=all marker must survive");
    ASSERT(!tp.pids.contains(8193) && !tp.pids.contains(99999),
           "pids above 8192 must be dropped");
    return 0;
}

// Meaningless numeric values stay unset (or clamped) instead of overflowing.
int test_detect_dvb_parameters_numeric_bounds() {
    transponder tp;
    char query[128] = "?freq=&src=&sr=3000000";
    detect_dvb_parameters(query, &tp);

    ASSERT(!tp.freq.has_value(), "empty freq must stay unset");
    ASSERT(!tp.diseqc.has_value(), "empty src must stay unset");
    ASSERT(tp.sr.has_value() && *tp.sr == 0, "huge sr must clamp to 0");
    return 0;
}

int test_dvb_lock_recovery_eligibility() {
    adapter ad = {};
    ad.fe = 5;
    ad.sid_cnt = 1;
    ad.status = 0;
    ad.master_source = -1;
    ad.tp.sys = SYS_DVBS2;

    ASSERT(!dvb_lock_retry_due(&ad, 6000),
           "an unsuccessful tune never arms retries");
    ad.lock_retry_armed = true;
    ASSERT(!dvb_lock_retry_due(&ad, 5999),
           "first retry waits through normal cold acquisition");
    ASSERT(dvb_lock_retry_due(&ad, 6000),
           "first retry is due at the exact 6s boundary");

    ad.status = FE_HAS_LOCK;
    ASSERT(!dvb_lock_retry_due(&ad, 6000), "no retry once locked");
    ad.status = FE_HAS_SIGNAL | FE_HAS_CARRIER;
    ASSERT(dvb_lock_retry_due(&ad, 6000),
           "a carrier without lock still retries");
    ad.status = FE_TIMEDOUT;
    ASSERT(dvb_lock_retry_due(&ad, 6000),
           "a frontend timeout without lock still retries");
    ad.status = 0;

    ad.sid_cnt = 0;
    ASSERT(!dvb_lock_retry_due(&ad, 6000), "no retry with no viewers");
    ad.sid_cnt = 1;

    ad.lock_retries = 5;
    ASSERT(!dvb_lock_retry_due(&ad, 6000), "retries give up after the cap");
    ad.lock_retries = 0;

    ad.master_source = 0;
    ASSERT(!dvb_lock_retry_due(&ad, 6000),
           "conventional slaves never resend the switch");
    ad.tp.diseqc_param.switch_type = SWITCH_JESS;
    ASSERT(dvb_lock_retry_due(&ad, 6000),
           "JESS slaves retry their slot-specific command");
    ad.tp.diseqc_param.switch_type = SWITCH_UNICABLE;
    ASSERT(dvb_lock_retry_due(&ad, 6000),
           "Unicable slaves retry their slot-specific command");
    ad.tp.diseqc_param.switch_type = 0;
    ad.master_source = -1;

    ad.tp.diseqc_param.switch_type = SWITCH_SLAVE;
    ASSERT(!dvb_lock_retry_due(&ad, 6000), "slave switch type never resends");
    ad.tp.diseqc_param.switch_type = 0;

    ad.tp.diseqc_param.fast = 1;
    ASSERT(dvb_lock_retry_due(&ad, 6000),
           "fast diseqc mode still permits forced recovery");
    ad.tp.diseqc_param.fast = 0;

    ad.tp.sys = SYS_DVBT;
    ASSERT(!dvb_lock_retry_due(&ad, 6000), "no resend for non-SAT systems");
    ad.tp.sys.reset();
    ASSERT(!dvb_lock_retry_due(&ad, 6000),
           "no resend when the delivery system is omitted");
    ad.tp.sys = SYS_DVBS;
    ASSERT(dvb_lock_retry_due(&ad, 6000), "DVB-S retries like DVB-S2");

    ad.fe = 0;
    ASSERT(!dvb_lock_retry_due(&ad, 6000), "frontend zero cannot retry");
    ad.fe = -1;
    ASSERT(!dvb_lock_retry_due(&ad, 6000), "negative frontend cannot retry");
    return 0;
}

int test_dvb_lock_recovery_state_transitions() {
    adapter ad = {};
    ad.fe = 5;
    ad.sid_cnt = 1;
    ad.master_source = -1;
    ad.tp.sys = SYS_DVBS2;
    ad.lock_retry_armed = true;
    ad.lock_retries = 3;
    ad.lock_retry_time = 1000;
    ad.status = FE_HAS_LOCK;

    ASSERT(!dvb_lock_retry_update(&ad, 10000, true),
           "a lock never requests a resend");
    ASSERT(ad.lock_retries == 0 && ad.lock_retry_time == 10000,
           "a lock resets retries and starts a new loss window");

    ad.status = FE_HAS_SIGNAL | FE_HAS_CARRIER;
    ASSERT(!dvb_lock_retry_update(&ad, 15999, true),
           "a lock loss gets the full initial delay");
    ASSERT(dvb_lock_retry_update(&ad, 16000, true),
           "a continuous 6s lock loss requests a resend");
    ASSERT(ad.lock_retries == 1 && ad.lock_retry_time == 16000,
           "a resend advances the retry state");
    ASSERT(!dvb_lock_retry_update(&ad, 17999, true),
           "subsequent retries remain spaced by 2s");
    ASSERT(dvb_lock_retry_update(&ad, 18000, true),
           "the next retry is due at the 2s boundary");

    ad.lock_retries = 4;
    ASSERT(!dvb_lock_retry_update(&ad, 19999, true),
           "the fifth retry waits for the full interval");
    ASSERT(dvb_lock_retry_update(&ad, 20000, true),
           "the fifth retry is permitted at the boundary");
    ASSERT(ad.lock_retries == 5 && ad.lock_retry_time == 20000,
           "the fifth retry reaches the cap");
    ASSERT(!dvb_lock_retry_update(&ad, 22000, true),
           "a sixth retry is rejected and the cap persists");

    ASSERT(!dvb_lock_retry_update(&ad, 23000, false),
           "an unknown status never requests a resend");
    ASSERT(ad.lock_retries == 5 && ad.lock_retry_time == 20000,
           "an unknown status preserves the retry cap and timing");
    return 0;
}

int test_dvb_lock_recovery_rejects_failed_tunes() {
    int fd = open("/dev/null", O_RDWR);
    ASSERT(fd > 0, "open /dev/null for failed tune test");

    adapter ad = {};
    ad.enabled = 1;
    ad.id = 0;
    ad.fe = fd;
    ad.master_source = -1;
    ad.old_pol = 1;
    ad.old_hiband = 1;
    ad.old_diseqc = 0;

    transponder tp = {};
    tp.sys = SYS_DVBS2;
    tp.freq = 15000000;
    tp.pol = 2;
    tp.diseqc = 1;
    tp.diseqc_param.lnb_low = 9750000;
    tp.diseqc_param.lnb_high = 10600000;
    tp.diseqc_param.lnb_switch = 11700000;
    ad.tp = tp;

    adapter *saved_adapter = a[0];
    auto saved_log = opts.log;
    a[0] = &ad;
    opts.log = 0;

    ad.lock_retry_armed = true;
    int invalid_frequency_result = dvb_tune(0, &ad.tp);
    bool armed_after_invalid_frequency = ad.lock_retry_armed;

    ad.tp.freq = 11000000;
    ad.old_hiband = 0;
    ad.lock_retry_armed = true;
    int failed_ioctl_result = dvb_tune(0, &ad.tp);
    bool armed_after_failed_ioctl = ad.lock_retry_armed;

    ad.fe = -1;
    ad.lock_retry_armed = true;
    int missing_frontend_result = dvb_tune(0, &ad.tp);
    bool armed_without_frontend = ad.lock_retry_armed;

    opts.log = saved_log;
    a[0] = saved_adapter;
    close(fd);

    ASSERT(invalid_frequency_result == -403,
           "out-of-range SAT frequency must fail tuning");
    ASSERT(!armed_after_invalid_frequency,
           "out-of-range SAT frequency must not arm retries");
    ASSERT(failed_ioctl_result == -500,
           "failed frontend ioctl must fail tuning");
    ASSERT(!armed_after_failed_ioctl,
           "failed frontend ioctl must not arm retries");
    ASSERT(missing_frontend_result == -500,
           "missing frontend must fail tuning");
    ASSERT(!armed_without_frontend,
           "missing frontend must clear stale retry state");
    return 0;
}

int test_dvb_lock_recovery_without_signal_metrics() {
    adapter ad = {};
    ad.lock_retry_armed = true;
    ad.lock_retries = 5;
    ad.lock_retry_time = 1;
    ad.status = FE_HAS_LOCK;

    dvb_get_signal(&ad);

    ASSERT(ad.status == FE_HAS_LOCK,
           "an invalid status read preserves the last frontend status");
    ASSERT(ad.lock_retries == 5 && ad.lock_retry_time == 1,
           "disabled metrics preserve exhausted retry state");
    return 0;
}

int test_dvb_lock_recovery_forced_switch_resend() {
    adapter ad = {};
    ad.fe = -1;
    ad.master_source = -1;
    ad.old_pol = 1;
    ad.old_hiband = 0;
    ad.old_diseqc = 0;
    ad.tp.freq = 11000000;
    ad.tp.pol = 2;
    ad.tp.diseqc = 1;
    ad.tp.diseqc_param.lnb_low = 9750000;
    ad.tp.diseqc_param.lnb_high = 10600000;
    ad.tp.diseqc_param.lnb_switch = 11700000;
    ad.wakeup = count_lock_recovery_wakeup;
    lock_recovery_wakeup_calls = 0;
    auto old_log = opts.log;
    opts.log = 0;

    setup_switch(&ad, false);
    int no_op_calls = lock_recovery_wakeup_calls;
    setup_switch(&ad, true);
    opts.log = old_log;

    ASSERT(no_op_calls == 0, "an exact switch-state match remains a no-op");
    ASSERT(lock_recovery_wakeup_calls == 1,
           "lock recovery forces one switch resend");
    ASSERT(ad.old_pol == 1 && ad.old_hiband == 0 && ad.old_diseqc == 0,
           "forcing a resend keeps the cached switch state valid");
    return 0;
}

// Mock frontend state for the signal relatch test: v5 stats appear only
// after lock, and the v3 reads fail like the mn88472 in #1494.
static struct {
    int status;
    bool prop_fail;
    int str_len;
    int str_scale;
    int cnr_len;
    int cnr_scale;
    int blk_len;
    uint32_t str_value;
    uint32_t snr_value;
    bool v3_fail;
    uint16_t v3_strength;
    uint16_t v3_snr;
    uint32_t v3_ber;
} mock_fe;

static struct {
    int set_pes_count;
    struct dmx_pes_filter_params last_pes;
    int add_pid_count;
    uint16_t last_add_pid;
    int remove_count;
    int stop_count;
    int last_fd;
    int fail_add_pid_errno;
    int fail_remove_errno;
    int fail_stop_errno;
} demux_seq_cap;

static int mock_ioctl_demux_seq(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    switch (req) {
    case DMX_SET_PES_FILTER:
        demux_seq_cap.set_pes_count++;
        demux_seq_cap.last_fd = fd;
        demux_seq_cap.last_pes =
            *static_cast<struct dmx_pes_filter_params *>(arg);
        return 0;
    case DMX_ADD_PID:
        demux_seq_cap.add_pid_count++;
        demux_seq_cap.last_fd = fd;
        demux_seq_cap.last_add_pid = *static_cast<uint16_t *>(arg);
        if (demux_seq_cap.fail_add_pid_errno) {
            errno = demux_seq_cap.fail_add_pid_errno;
            return -1;
        }
        return 0;
    case DMX_REMOVE_PID:
        demux_seq_cap.remove_count++;
        demux_seq_cap.last_fd = fd;
        if (demux_seq_cap.fail_remove_errno) {
            errno = demux_seq_cap.fail_remove_errno;
            return -1;
        }
        return 0;
    case DMX_STOP:
        demux_seq_cap.stop_count++;
        demux_seq_cap.last_fd = fd;
        if (demux_seq_cap.fail_stop_errno) {
            errno = demux_seq_cap.fail_stop_errno;
            return -1;
        }
        return 0;
    }
    errno = EINVAL;
    return -1;
}

// Shared demux fd lifecycle, enigma2 record style: first pid
// SET_PES_FILTER TSDEMUX_TAP IMMEDIATE, rest ADD_PID, last del STOPs.
int test_dvb_demux_shared_fd_pid_sequence() {
    adapter ad = {};
    ad.id = 13;
    ad.pa = 0;
    ad.fn = 12;
    int fd = open("/dev/null", O_RDWR);
    ASSERT(fd >= 0, "need a stand-in demux fd");
    ad.dvr = fd;
    demux_seq_cap = {};
    _ioctl = mock_ioctl_demux_seq;
    ASSERT(dvb_demux_set_pid(&ad, 0) == fd, "first set returns the read fd");
    ASSERT(demux_seq_cap.set_pes_count == 1, "first set arms the demux");
    ASSERT(demux_seq_cap.last_fd == fd, "SET_PES targets the read fd");
    ASSERT(demux_seq_cap.last_pes.pid == 0, "SET_PES carries the pid");
    ASSERT(demux_seq_cap.last_pes.output == DMX_OUT_TSDEMUX_TAP,
           "SET_PES taps the demux side");
    ASSERT(demux_seq_cap.last_pes.flags == DMX_IMMEDIATE_START,
           "SET_PES starts immediately");
    ASSERT(dvb_demux_set_pid(&ad, 2211) == fd, "second set reuses the fd");
    ASSERT(demux_seq_cap.set_pes_count == 1, "second set adds, not re-arms");
    ASSERT(demux_seq_cap.add_pid_count == 1, "second set issues ADD_PID");
    ASSERT(demux_seq_cap.last_add_pid == 2211, "ADD_PID carries the pid");
    ASSERT(dvb_demux_del_filters(&ad, fd, 2211) == 0, "del reports ok");
    ASSERT(demux_seq_cap.remove_count == 1, "del issues REMOVE_PID");
    ASSERT(demux_seq_cap.stop_count == 0, "non-last del stays armed");
    ASSERT(dvb_demux_del_filters(&ad, fd, 0) == 0, "last del reports ok");
    ASSERT(demux_seq_cap.remove_count == 2, "last del removes its pid");
    ASSERT(demux_seq_cap.stop_count == 1, "last del stops the demux");
    ASSERT(ad.active_demux_pids == 0, "sequence drains the counter");
    _ioctl = ioctl;
    close(fd);
    return 0;
}

// Defer removing the primary PES PID until the last other PID leaves.
int test_dvb_demux_defer_primary_removal() {
    adapter ad = {};
    ad.id = 13;
    ad.pa = 0;
    ad.fn = 12;
    int fd = open("/dev/null", O_RDWR);
    ASSERT(fd >= 0, "need a stand-in demux fd");
    ad.dvr = fd;
    demux_seq_cap = {};
    _ioctl = mock_ioctl_demux_seq;

    ASSERT(dvb_demux_set_pid(&ad, 1920) == fd, "first pid arms primary PES");
    ASSERT(dvb_demux_set_pid(&ad, 2211) == fd, "second pid uses ADD_PID");

    // Removing primary while others stay active defers without STOP/REMOVE.
    ASSERT(dvb_demux_del_filters(&ad, fd, 1920) == 0, "primary del defers ok");
    ASSERT(demux_seq_cap.remove_count == 0 && demux_seq_cap.stop_count == 0 &&
               demux_seq_cap.set_pes_count == 1,
           "deferred primary removal avoids REMOVE_PID and STOP");
    ASSERT(ad.demux_pes_pid == 1920 && ad.demux_pes_deferred &&
               ad.active_demux_pids == 2,
           "deferred primary stays tracked in active_demux_pids");

    // Adding a new PID while deferred uses ADD_PID and preserves deferral.
    ASSERT(dvb_demux_set_pid(&ad, 2212) == fd, "new pid during defer uses fd");
    ASSERT(demux_seq_cap.add_pid_count == 2 &&
               demux_seq_cap.last_add_pid == 2212 && ad.demux_pes_deferred &&
               ad.demux_pes_pid == 1920 && ad.active_demux_pids == 3,
           "new pid during defer issues ADD_PID without clearing deferral");

    // Re-subscribing to the deferred primary reclaims it without ADD_PID.
    ASSERT(dvb_demux_set_pid(&ad, 1920) == fd, "reclaim returns shared fd");
    ASSERT(demux_seq_cap.add_pid_count == 2 && !ad.demux_pes_deferred &&
               ad.demux_pes_pid == 1920 && ad.active_demux_pids == 3,
           "reclaim clears deferred flag without issuing ADD_PID");

    // Defer again, then drain the remaining PIDs to trigger a single STOP.
    ASSERT(dvb_demux_del_filters(&ad, fd, 1920) == 0, "second defer is ok");
    ASSERT(dvb_demux_del_filters(&ad, fd, 2211) == 0, "remove first secondary");
    ASSERT(demux_seq_cap.remove_count == 1 && demux_seq_cap.stop_count == 0 &&
               ad.active_demux_pids == 2 && ad.demux_pes_deferred,
           "non-last secondary removal keeps deferred primary alive");

    ASSERT(dvb_demux_del_filters(&ad, fd, 2212) == 0, "remove last secondary");
    ASSERT(demux_seq_cap.remove_count == 2 && demux_seq_cap.stop_count == 1 &&
               ad.active_demux_pids == 0 && ad.demux_pes_pid == -1 &&
               !ad.demux_pes_deferred,
           "last secondary removal STOPs demux and resets state");

    // Next PID after STOP cleanly re-arms via DMX_SET_PES_FILTER.
    ASSERT(dvb_demux_set_pid(&ad, 2213) == fd, "post-stop pid re-arms demux");
    ASSERT(demux_seq_cap.set_pes_count == 2 && ad.demux_pes_pid == 2213 &&
               !ad.demux_pes_deferred && ad.active_demux_pids == 1,
           "post-stop pid becomes the new primary PES filter");

    _ioctl = ioctl;
    close(fd);
    return 0;
}

// Verify failure paths: failed DMX_STOP, failed DMX_REMOVE_PID, stale counter.
int test_dvb_demux_defer_failure_and_recovery() {
    adapter ad = {};
    ad.id = 13;
    ad.pa = 0;
    ad.fn = 12;
    int fd = open("/dev/null", O_RDWR);
    ASSERT(fd >= 0, "need a stand-in demux fd");
    ad.dvr = fd;
    demux_seq_cap = {};
    _ioctl = mock_ioctl_demux_seq;

    // Failed DMX_STOP on deferred drain preserves primary and count of 1.
    ASSERT(dvb_demux_set_pid(&ad, 1920) == fd, "arm primary PES");
    ASSERT(dvb_demux_set_pid(&ad, 2211) == fd, "add secondary pid");
    ASSERT(dvb_demux_del_filters(&ad, fd, 1920) == 0, "defer primary");
    demux_seq_cap.fail_stop_errno = EBUSY;
    ASSERT(dvb_demux_del_filters(&ad, fd, 2211) == 0, "drain hits stop error");
    ASSERT(demux_seq_cap.stop_count == 1 && ad.active_demux_pids == 1 &&
               ad.demux_pes_pid == 1920 && ad.demux_pes_deferred,
           "failed deferred DMX_STOP keeps deferred state and count");

    // Subsequent add uses DMX_ADD_PID, and the next drain retries DMX_STOP.
    ASSERT(dvb_demux_set_pid(&ad, 2212) == fd, "add after failed stop");
    ASSERT(demux_seq_cap.set_pes_count == 1 &&
               demux_seq_cap.add_pid_count == 2 && ad.active_demux_pids == 2,
           "add after failed deferred stop uses ADD_PID");
    demux_seq_cap.fail_stop_errno = 0;
    ASSERT(dvb_demux_del_filters(&ad, fd, 2212) == 0, "retry deferred stop");
    ASSERT(demux_seq_cap.stop_count == 2 && ad.active_demux_pids == 0 &&
               ad.demux_pes_pid == -1 && !ad.demux_pes_deferred,
           "subsequent drain stops demux and clears deferred state");

    // Failed DMX_REMOVE_PID propagates error without clearing primary.
    ASSERT(dvb_demux_set_pid(&ad, 1920) == fd, "re-arm primary for remove fail");
    ASSERT(dvb_demux_set_pid(&ad, 2211) == fd, "add secondary for remove fail");
    demux_seq_cap.fail_remove_errno = EINVAL;
    ASSERT(dvb_demux_del_filters(&ad, fd, 2211) == -1,
           "failed DMX_REMOVE_PID returns -1");
    ASSERT(ad.demux_pes_pid == 1920 && !ad.demux_pes_deferred,
           "failed secondary remove keeps primary intact");
    demux_seq_cap.fail_remove_errno = 0;

    // Stale counter with no active shared slots recovers via DMX_SET_PES_FILTER.
    ad.active_demux_pids = 2;
    ad.demux_pes_pid = 1920;
    ad.demux_pes_deferred = true;
    demux_seq_cap.fail_add_pid_errno = EINVAL;
    ASSERT(dvb_demux_set_pid(&ad, 2214) == fd, "stale counter recovers");
    ASSERT(demux_seq_cap.set_pes_count == 3 && ad.active_demux_pids == 1 &&
               ad.demux_pes_pid == 2214 && !ad.demux_pes_deferred,
           "stale counter recovery re-arms PES and resets deferred state");

    _ioctl = ioctl;
    close(fd);
    return 0;
}

#ifndef DISABLE_PMT
// PSI filter registered after deferral must still reclaim via shared demux fd.
int test_dvb_psi_routing_reclaims_deferred_primary() {
    adapter ad = {};
    ad.id = 13;
    ad.pa = 0;
    ad.fn = 12;
    int fd = open("/dev/null", O_RDWR);
    ASSERT(fd >= 0, "need a stand-in demux fd");
    ad.dvr = fd;
    int old_mode = opts.use_demux_device;
    opts.use_demux_device = USE_PES_FILTERS_AND_DEMUX;
    demux_seq_cap = {};
    _ioctl = mock_ioctl_demux_seq;

    ASSERT(dvb_set_psi_pes_filter(&ad, 100) == fd,
           "PMT pid without SFilter arms primary demux PES");
    ASSERT(dvb_set_psi_pes_filter(&ad, 2211) == fd, "secondary pid added");
    ASSERT(dvb_demux_del_filters(&ad, fd, 100) == 0, "defer PMT primary");
    ASSERT(ad.demux_pes_deferred && ad.demux_pes_pid == 100,
           "PMT primary is deferred");

    int fid = add_filter(ad.id, 100, nullptr, nullptr, 0);
    ASSERT(fid >= 0, "register SFilter on deferred PMT pid");
    ASSERT(dvb_is_psi(&ad, 100) == 1, "PMT pid now classifies as PSI");

    ASSERT(dvb_set_psi_pes_filter(&ad, 100) == fd,
           "resubscribe returns shared demux fd instead of section filter");
    ASSERT(demux_seq_cap.set_pes_count == 1 &&
               demux_seq_cap.add_pid_count == 1 && !ad.demux_pes_deferred &&
               ad.demux_pes_pid == 100 && ad.active_demux_pids == 2,
           "PSI resubscribe reclaims deferred primary without ADD_PID");

    del_filter(fid);
    opts.use_demux_device = old_mode;
    _ioctl = ioctl;
    close(fd);
    return 0;
}
#endif

static int mock_ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    (void)fd;
    switch (req) {
    case FE_GET_PROPERTY: {
        if (mock_fe.prop_fail) {
            errno = EINVAL;
            return -1;
        }
        auto *props = static_cast<struct dtv_properties *>(arg);
        for (uint32_t i = 0; i < props->num; i++) {
            auto &st = props->props[i].u.st;
            if (props->props[i].cmd == DTV_STAT_SIGNAL_STRENGTH) {
                st.len = static_cast<uint8_t>(mock_fe.str_len);
                st.stat[0].scale = static_cast<uint8_t>(mock_fe.str_scale);
                st.stat[0].uvalue = mock_fe.str_value;
            } else if (props->props[i].cmd == DTV_STAT_CNR) {
                st.len = static_cast<uint8_t>(mock_fe.cnr_len);
                st.stat[0].scale = static_cast<uint8_t>(mock_fe.cnr_scale);
                st.stat[0].uvalue = mock_fe.snr_value;
            } else {
                st.len = static_cast<uint8_t>(mock_fe.blk_len);
                st.stat[0].scale = FE_SCALE_COUNTER;
                st.stat[0].uvalue = 0;
            }
        }
        return 0;
    }
    case FE_READ_STATUS:
        *static_cast<int *>(arg) = mock_fe.status;
        return 0;
    case FE_READ_BER:
        if (mock_fe.v3_fail) {
            errno = EOPNOTSUPP;
            return -1;
        }
        *static_cast<uint32_t *>(arg) = mock_fe.v3_ber;
        return 0;
    case FE_READ_SIGNAL_STRENGTH:
        if (mock_fe.v3_fail) {
            errno = EOPNOTSUPP;
            return -1;
        }
        *static_cast<uint16_t *>(arg) = mock_fe.v3_strength;
        return 0;
    case FE_READ_SNR:
        if (mock_fe.v3_fail) {
            errno = EOPNOTSUPP;
            return -1;
        }
        *static_cast<uint16_t *>(arg) = mock_fe.v3_snr;
        return 0;
    case FE_GET_INFO: {
        auto *info = static_cast<struct dvb_frontend_info *>(arg);
        memset(info, 0, sizeof(*info));
        strcpy(info->name, "Mock FE");
        return 0;
    }
    }
    errno = EINVAL;
    return -1;
}

int test_dvb_signal_v5_fallback() {
    adapter ad = {};
    ad.fe = 42;
    ad.enabled = 1;
    ad.strength_multiplier = 1;
    ad.snr_multiplier = 1;
    // Leave logging on so failures stay visible.
    _ioctl = mock_ioctl;

    // entries without usable scales still count as v5 (TVH): no v3 attempt
    mock_fe = {};
    mock_fe.status = 0;
    mock_fe.str_len = 1;
    mock_fe.str_scale = 0;
    mock_fe.cnr_len = 1;
    mock_fe.cnr_scale = 0;
    mock_fe.blk_len = 1;
    mock_fe.v3_fail = true;
    dvb_get_signal(&ad);
    ASSERT(ad.new_gs == 1, "entries with N/A scales must use the v5 path");
    ASSERT(ad.strength == 0 && ad.snr == 0, "N/A scales read as zero");

    // stats appear after lock: v5 reports them (#1494)
    mock_fe.status = FE_HAS_LOCK;
    mock_fe.str_scale = FE_SCALE_RELATIVE;
    mock_fe.cnr_scale = FE_SCALE_RELATIVE;
    mock_fe.str_value = 0x8000;
    mock_fe.snr_value = 0x4000;
    dvb_get_signal(&ad);
    ASSERT(ad.new_gs == 1, "v5 must serve as soon as stats are usable");
    ASSERT(ad.strength == 0x80 && ad.snr == 0x40,
           "v5 stats must reach the adapter");

    // mixed scales stay per-stat: good CNR is kept, N/A strength reads zero
    mock_fe.str_scale = 0;
    dvb_get_signal(&ad);
    ASSERT(ad.new_gs == 1, "one good stat keeps the v5 path");
    ASSERT(ad.strength == 0 && ad.snr == 0x40,
           "per-stat scales must not fall back to v3");

    // no entries at all: v3 rescues the poll and sticks until retune
    mock_fe.str_len = 0;
    mock_fe.cnr_len = 0;
    mock_fe.blk_len = 0;
    mock_fe.v3_fail = false;
    mock_fe.v3_strength = 0x4000;
    mock_fe.v3_snr = 0x2000;
    dvb_get_signal(&ad);
    ASSERT(ad.new_gs == 2, "missing entries must fall back to v3");
    ASSERT(ad.strength == 0x40 && ad.snr == 0x20,
           "v3 values must reach the adapter");
    mock_fe.str_len = 1;
    mock_fe.cnr_len = 1;
    mock_fe.blk_len = 1;
    mock_fe.str_scale = FE_SCALE_RELATIVE;
    mock_fe.cnr_scale = FE_SCALE_RELATIVE;
    dvb_get_signal(&ad);
    ASSERT(ad.new_gs == 2, "v3 must stick until the next tune");
    ASSERT(ad.strength == 0x40 && ad.snr == 0x20,
           "stuck v3 must not see the healed v5 stats");

    // a retune re-probes v5
    adapter *saved = a[0];
    a[0] = &ad;
    dvb_tune(0, &ad.tp);
    a[0] = saved;
    ASSERT(ad.new_gs == 0, "a retune must re-probe the signal path");
    dvb_get_signal(&ad);
    ASSERT(ad.new_gs == 1, "v5 must serve again after the retune");
    ASSERT(ad.strength == 0x80 && ad.snr == 0x40,
           "v5 stats must reach the adapter");

    // a hard v5 failure latches v3 the same way
    adapter ad2 = {};
    ad2.fe = 42;
    ad2.strength_multiplier = 1;
    ad2.snr_multiplier = 1;
    mock_fe.prop_fail = true;
    dvb_get_signal(&ad2);
    ASSERT(ad2.new_gs == 2, "a failed properties query must fall back to v3");
    ASSERT(ad2.strength == 0x40 && ad2.snr == 0x20,
           "v3 values must flow despite failing v5");
    mock_fe.prop_fail = false;

    // a forced (-M) display reshapes v3 values but leaves v5 raw
    adapter ad3 = {};
    ad3.fe = 42;
    ad3.strength_multiplier = 1;
    ad3.snr_multiplier = 1;
    ad3.force_tuner_signal = TUNER_FORCE_STRENGTH_PERCENT;
    mock_fe.str_len = 0;
    mock_fe.cnr_len = 0;
    mock_fe.blk_len = 0;
    dvb_get_signal(&ad3);
    ASSERT(ad3.new_gs == 2, "forced display must use v3 while v5 idles");
    ad.force_tuner_signal = TUNER_FORCE_STRENGTH_PERCENT;
    mock_fe.str_len = 1;
    mock_fe.cnr_len = 1;
    mock_fe.blk_len = 1;
    dvb_get_signal(&ad);
    ASSERT(ad.new_gs == 1, "forced display must use v5 when usable");
    ASSERT(ad.strength == 0x80 && ad.snr == 0x40,
           "forcing must not reshape v5 values");

    _ioctl = ioctl;
    return 0;
}

// A multiplier that takes a value past 16 bits saturates
int test_dvb_signal_multiplier_saturates() {
    adapter ad = {};
    ad.fe = 42;
    ad.enabled = 1;
    ad.strength_multiplier = 2;
    ad.snr_multiplier = 2;
    _ioctl = mock_ioctl;
    mock_fe = {};
    mock_fe.status = FE_HAS_LOCK;
    mock_fe.str_len = 1;
    mock_fe.cnr_len = 1;
    mock_fe.blk_len = 1;
    mock_fe.str_scale = FE_SCALE_RELATIVE;
    mock_fe.cnr_scale = FE_SCALE_RELATIVE;
    mock_fe.str_value = 0xC000;
    mock_fe.snr_value = 0x2000;
    dvb_get_signal(&ad);
    _ioctl = ioctl;
    ASSERT_EQUAL(ad.strength, 255, "strength saturates");
    ASSERT_EQUAL(ad.snr, 0x40, "snr doubled");
    return 0;
}

#ifndef DISABLE_PMT
int test_dvb_is_psi_ecm_pid() {
    adapter ad{};
    ad.id = 2;
    adapter other{};
    other.id = 3;

    ASSERT_EQUAL(dvb_is_psi(&ad, 0), 1, "pid < 32 is PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 1920), 0, "video pid is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "unknown pid is not PSI");

    int pmt_id = pmt_add(ad.id, 0x132F, 107);
    ASSERT(pmt_id >= 0, "pmt_add failed");
    SPMT *pmt = get_pmt(pmt_id);
    ASSERT(pmt != NULL, "get_pmt failed");
    pmt_add_caid(pmt, 0x0650, 122, nullptr, 0);
    // Removed slots are left as -1 in active_pmt by cache_pmt_for_adapter().
    ad.active_pmt[ad.active_pmts++] = -1;
    pmt_add_active_pmt(&ad, pmt_id);

    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1, "active PMT ECM pid is PSI");
    ASSERT_EQUAL(dvb_is_psi(&other, 122), 0,
                 "ECM pid on another adapter is not PSI");

    pmt->state = PMT_CACHED;
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "cached PMT ECM pid is not PSI");

    pmt->state = PMT_STOPPED;
    pmt->adapter = other.id;
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0,
                 "PMT owned by another adapter is not PSI");

    pmt->adapter = ad.id;
    pmt_add_caid(pmt, 0x2600, 0x1FFF, nullptr, 0);
    ASSERT_EQUAL(dvb_is_psi(&ad, 0x1FFF), 0, "null pid 0x1FFF is not PSI");

    pmt_del(pmt_id);
    return 0;
}

static int build_test_pat(uint8_t *b, int tsid, int version, int sid,
                          int pmt_pid) {
    int len = 8 + 4 + 4;
    b[0] = 0x00;
    b[1] = 0xb0 | (((len - 3) >> 8) & 0x0f);
    b[2] = static_cast<uint8_t>((len - 3) & 0xff);
    b[3] = static_cast<uint8_t>((tsid >> 8) & 0xff);
    b[4] = static_cast<uint8_t>(tsid & 0xff);
    b[5] = static_cast<uint8_t>(0xc1 | ((version & 0x1f) << 1));
    b[6] = 0;
    b[7] = 0;
    b[8] = static_cast<uint8_t>((sid >> 8) & 0xff);
    b[9] = static_cast<uint8_t>(sid & 0xff);
    b[10] = static_cast<uint8_t>(0xe0 | ((pmt_pid >> 8) & 0x1f));
    b[11] = static_cast<uint8_t>(pmt_pid & 0xff);
    memset(b + 12, 0, 4);
    return len;
}

static int build_test_pmt(uint8_t *b, int sid, int version, int pcr,
                          uint16_t caid, uint16_t ecm, int vpid) {
    int pi_len = caid ? 6 : 0;
    int len = 12 + pi_len + 5 + 4;
    b[0] = 0x02;
    b[1] = 0xb0 | (((len - 3) >> 8) & 0x0f);
    b[2] = static_cast<uint8_t>((len - 3) & 0xff);
    b[3] = static_cast<uint8_t>((sid >> 8) & 0xff);
    b[4] = static_cast<uint8_t>(sid & 0xff);
    b[5] = static_cast<uint8_t>(0xc1 | ((version & 0x1f) << 1));
    b[6] = 0;
    b[7] = 0;
    b[8] = static_cast<uint8_t>(0xe0 | ((pcr >> 8) & 0x1f));
    b[9] = static_cast<uint8_t>(pcr & 0xff);
    b[10] = static_cast<uint8_t>(0xf0 | ((pi_len >> 8) & 0x0f));
    b[11] = static_cast<uint8_t>(pi_len & 0xff);
    if (caid) {
        b[12] = 0x09;
        b[13] = 0x04;
        b[14] = static_cast<uint8_t>((caid >> 8) & 0xff);
        b[15] = static_cast<uint8_t>(caid & 0xff);
        b[16] = static_cast<uint8_t>(0xe0 | ((ecm >> 8) & 0x1f));
        b[17] = static_cast<uint8_t>(ecm & 0xff);
    }
    int o = 12 + pi_len;
    b[o] = 27;
    b[o + 1] = static_cast<uint8_t>(0xe0 | ((vpid >> 8) & 0x1f));
    b[o + 2] = static_cast<uint8_t>(vpid & 0xff);
    b[o + 3] = 0xf0;
    b[o + 4] = 0x00;
    memset(b + o + 5, 0, 4);
    return len;
}

int test_dvb_is_psi_retune_stale_ecm() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    ad.pids[0].pid = 107;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].sid.insert(0);
    a[0] = &ad;

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    uint8_t sec[64];

    // TSID 11: service 100 on PMT PID 107 with ECM PID 122 (version 1).
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    int f1 = add_filter(ad.id, 107, (void *)process_pmt, nullptr, 0);
    int sec_len = build_test_pmt(sec, 100, 1, 200, 0x0650, 122, 200);
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, nullptr), 0,
                 "TSID 11 PMT parsed");
    SPMT *pmt = get_all_pmt_for_sid(ad.id, 100);
    ASSERT(pmt != nullptr, "PMT for sid 100 exists");
    pmt->state = PMT_STOPPED;
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1,
                 "freshly parsed stopped PMT ECM pid is PSI");

    // Retune to TSID 22: PAT revives service 100 on PID 107 before new PMT.
    clear_pmt_for_adapter(ad.id);
    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    pat_len = build_test_pat(pat, 22, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "retuned PAT processed");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0,
                 "revived stale ECM pid is not PSI before re-parse");

    // Parse TSID 22 PMT with the same version number (1) and new ECM PID 500.
    sec_len = build_test_pmt(sec, 100, 1, 300, 0x0650, 500, 300);
    ASSERT_EQUAL(process_pmt(pmt->filter, sec, sec_len, pmt), 0,
                 "TSID 22 PMT re-parsed with repeated version");
    ASSERT_EQUAL(pmt->state, PMT_STOPPED, "re-parsed PMT stays stopped");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0,
                 "old TSID 11 ECM pid stays non-PSI after re-parse");
    ASSERT_EQUAL(dvb_is_psi(&ad, 500), 1,
                 "new TSID 22 ECM pid is PSI after repeated-version re-parse");

    del_filter(ad.pat_filter);
    pmt_del(pmt->id);
    a[0] = saved;
    return 0;
}

int test_dvb_is_psi_cached_pmt_retired() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    ad.pids[0].pid = 107;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].sid.insert(0);
    a[0] = &ad;
    ad.tp.freq = 11302000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.pol = 2;
    ad.applied_tp_key = tp_key_of(&ad);

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    uint8_t sec[64];
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    int f1 = add_filter(ad.id, 107, (void *)process_pmt, nullptr, 0);
    int sec_len = build_test_pmt(sec, 100, 1, 200, 0x0650, 122, 200);
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, nullptr), 0, "PMT parsed");
    SPMT *pmt = get_all_pmt_for_sid(ad.id, 100);
    ASSERT(pmt != nullptr, "PMT for sid 100 exists");

    clear_pmt_for_adapter(ad.id);
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1, "cached ECM pid is PSI pre-PAT");

    // A PAT on another transponder must not retire this stamp.
    ad.tp.freq = 11800000;
    ad.applied_tp_key = tp_key_of(&ad);
    pat_len = build_test_pat(pat, 11, 2, 101, 108);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "other-transponder PAT processed");
    ad.tp.freq = 11302000;
    ad.applied_tp_key = tp_key_of(&ad);
    ad.pat_processed = 0; // next tune, before its PAT
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1,
                 "stamp from another transponder is preserved");

    // A newer PAT without this service retires the cached mapping.
    pat_len = build_test_pat(pat, 11, 3, 101, 108);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "retiring PAT processed");
    ad.pat_processed = 0; // next tune, before its PAT
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 0, "retired PMT pid is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "retired ECM pid is not PSI");

    del_filter(get_pid_filter(ad.id, 108));
    del_filter(ad.pat_filter);
    pmt_del(pmt->id);
    a[0] = saved;
    return 0;
}

static int reclass_set_calls = 0;
static int reclass_del_calls = 0;

static int reclass_fail_next = 0;

static int reclass_set_pid(adapter *ad, int pid) {
    reclass_set_calls++;
    if (reclass_fail_next > 0) {
        reclass_fail_next--;
        return -1;
    }
    // Mimic dvb_set_psi_pes_filter: one lookup decides route and mark.
    bool via_cache = pid >= 32 && pid < 0x1FFF &&
                     pmt_is_cached_psi_pid(ad, pid);
    SPid *p = find_pid(ad->id, pid);
    if (p) {
        p->sock = dvb_is_psi(ad, pid) ? 7 : -1;
        if (p->sock == 7 && via_cache)
            p->psi_cached = true;
    }
    return 100 + pid;
}

static int reclass_del_filters(adapter *, int, int) {
    reclass_del_calls++;
    return 0;
}

int test_update_pids_reclass_cached_psi() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    ad.pids[0].pid = 107;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].sid.insert(0);
    a[0] = &ad;
    ad.tp.freq = 11302000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.pol = 2;
    ad.applied_tp_key = tp_key_of(&ad);
    ad.set_pid = reclass_set_pid;
    ad.del_filters = reclass_del_filters;

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    uint8_t sec[64];
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    int f1 = add_filter(ad.id, 107, (void *)process_pmt, nullptr, 0);
    int sec_len = build_test_pmt(sec, 100, 1, 200, 0x0650, 122, 200);
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, nullptr), 0, "PMT parsed");
    SPMT *pmt = get_all_pmt_for_sid(ad.id, 100);
    ASSERT(pmt != nullptr, "PMT for sid 100 exists");

    // Pre-PAT, pid 122 is opened as PSI only via the cached PMT.
    clear_pmt_for_adapter(ad.id);
    ASSERT(mark_pid_add(0, ad.id, 122) == 0, "pid 122 added");
    reclass_set_calls = 0;
    reclass_del_calls = 0;
    ASSERT_EQUAL(update_pids(ad.id), 0, "pre-PAT update_pids");
    SPid *p = find_pid(ad.id, 122);
    ASSERT(p && p->flags == PID_STATE_ACTIVE && p->psi_cached &&
               p->sock == 7,
           "pid 122 opened as cached PSI");

    // The PAT revives the PMT, but until it re-parses the pid stays PSI.
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "reviving PAT processed");
    ASSERT(reclass_del_calls == 0 && reclass_set_calls == 1 &&
               p->psi_cached && p->sock == 7,
           "pending PMT keeps the cached PSI route");

    // The re-parse confirms the ECM pid: PSI stays, still tracked.
    pmt->ecm_stale = false;
    ASSERT_EQUAL(update_pids(ad.id), 0, "confirmed update_pids");
    ASSERT(reclass_del_calls == 0 && reclass_set_calls == 1 &&
               p->psi_cached && p->sock == 7,
           "confirmed ECM pid stays PSI");

    // Once the mapping is retired, the pid is reopened on the PES path.
    pmt->state = PMT_CACHED;
    ASSERT_EQUAL(update_pids(ad.id), 0, "retired update_pids");
    ASSERT_EQUAL(reclass_del_calls, 1, "pid 122 removed once after retire");
    ASSERT_EQUAL(reclass_set_calls, 2, "pid 122 reopened once after retire");
    ASSERT(p && p->flags == PID_STATE_ACTIVE && !p->psi_cached &&
               p->sock == -1,
           "pid 122 reopened as PES after retirement");

    // A failed reopening keeps the pid without touching the count.
    int counted = ad.active_pids;
    p->psi_cached = true;
    reclass_fail_next = 1;
    ASSERT(update_pids(ad.id) != 0, "failed reopening reports error");
    ASSERT(p->flags == PID_STATE_ACTIVE && p->fd == 0 && p->psi_cached,
           "failed pid stays active without a filter");
    ASSERT_EQUAL(ad.active_pids, counted, "active count kept on failure");
    ASSERT_EQUAL(update_pids(ad.id), 0, "retry update_pids");
    ASSERT(p->flags == PID_STATE_ACTIVE && !p->psi_cached && p->fd > 0,
           "retry reopens the pid");
    ASSERT_EQUAL(ad.active_pids, counted, "active count kept on retry");

    del_filter(ad.pat_filter);
    pmt_del(pmt->id);
    a[0] = saved;
    return 0;
}

int test_pmt_pid_pending_parse_needs_subscription() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    a[0] = &ad;
    ad.tp.freq = 11302000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.pol = 2;
    ad.applied_tp_key = tp_key_of(&ad);

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    uint8_t sec[64];
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    int f1 = add_filter(ad.id, 107, (void *)process_pmt, nullptr, 0);
    ASSERT(mark_pid_add(0, ad.id, 107) == 0, "PMT pid added");
    int sec_len = build_test_pmt(sec, 100, 1, 200, 0x0650, 122, 200);
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, nullptr), 0, "PMT parsed");
    SPMT *pmt = get_all_pmt_for_sid(ad.id, 100);
    ASSERT(pmt != nullptr, "PMT for sid 100 exists");
    clear_pmt_for_adapter(ad.id);

    // Revived without a filter or a subscribed PMT pid: no deferral.
    SPid *pp = find_pid(ad.id, 107);
    ASSERT(pp != nullptr, "PMT pid present");
    ASSERT(pp->flags != PID_STATE_ACTIVE, "PMT pid not yet active");
    pmt_add_active_pmt(&ad, pmt->id);
    ASSERT(!pmt_pid_pending_parse(&ad, 122),
           "revived PMT without filter does not defer");
    int f2 = add_filter(ad.id, 107, (void *)process_pmt, pmt, 0);
    pmt->filter = f2; // process_pat registers the filter on the PMT
    ASSERT(!pmt_pid_pending_parse(&ad, 122),
           "revived PMT without subscribed pid does not defer");

    // Once the PMT pid is in the demux, the stale claim defers.
    pp->flags = PID_STATE_ACTIVE;
    ASSERT(pmt_pid_pending_parse(&ad, 107), "PMT pid itself is pending");
    ASSERT(pmt_pid_pending_parse(&ad, 122), "stale ECM claim defers");
    ASSERT(!pmt_pid_pending_parse(&ad, 999), "other pids do not defer");

    del_filter(f2);
    del_filter(ad.pat_filter);
    pmt_del(pmt->id);
    a[0] = saved;
    return 0;
}

int test_process_pat_multi_section() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    a[0] = &ad;
    ad.tp.freq = 11302000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.pol = 2;
    ad.applied_tp_key = tp_key_of(&ad);

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    uint8_t sec[64];
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    int f1 = add_filter(ad.id, 107, (void *)process_pmt, nullptr, 0);
    ASSERT(mark_pid_add(0, ad.id, 107) == 0, "PMT pid added");
    int sec_len = build_test_pmt(sec, 100, 1, 200, 0x0650, 122, 200);
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, nullptr), 0, "PMT parsed");
    clear_pmt_for_adapter(ad.id);
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1, "cached ECM pid is PSI");

    // First section of version 2 lists an unrelated service: the PAT
    // is not complete, so the stamp must survive and stay trusted.
    int sec0_len = build_test_pat(pat, 11, 2, 102, 110);
    pat[6] = 0;
    pat[7] = 1;
    ASSERT_EQUAL(match_filter(get_filter(ad.pat_filter), pat), 1,
                 "section 0 passes the open PAT filter");
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, sec0_len, &ad), 0,
                 "PAT section 0 processed");
    ASSERT_EQUAL(ad.pat_processed, 0, "PAT not complete after section 0");
    ad.pat_processed = 0;
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1, "stamp survives section 0");

    // Parsing the new service before section 1 must not retire it at
    // completion: the union tracks the advertised (sid, pid) pair.
    ASSERT(mark_pid_add(0, ad.id, 110) == 0, "new PMT pid added");
    int f110 = get_pid_filter(ad.id, 110);
    ASSERT(f110 >= 0, "section 0 registered a PMT filter for 110");
    uint8_t sec102[64];
    int sec102_len = build_test_pmt(sec102, 102, 1, 200, 0, 0, 201);
    ASSERT_EQUAL(process_pmt(f110, sec102, sec102_len, nullptr), 0,
                 "new service PMT parsed");
    SPMT *pmt102 = get_all_pmt_for_sid(ad.id, 102);
    ASSERT(pmt102 != nullptr && pmt102->tp_key != STpKey{},
           "new service PMT stamped");

    // The second section retires 100: now absence is authoritative.
    int sec1_len = build_test_pat(pat, 11, 2, 101, 108);
    pat[6] = 1;
    pat[7] = 1;
    ASSERT_EQUAL(match_filter(get_filter(ad.pat_filter), pat), 1,
                 "section 1 passes the still-open PAT filter");
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, sec1_len, &ad), 0,
                 "PAT section 1 processed");
    ASSERT_EQUAL(ad.pat_processed, 1, "PAT complete after section 1");
    ASSERT(pmt102->state != PMT_CACHED && pmt102->tp_key != STpKey{},
           "parsed service survives the completion sweep");
    ad.pat_processed = 0; // next tune, before its PAT
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "retired ECM pid is not PSI");

    del_filter(get_pid_filter(ad.id, 108));
    del_filter(ad.pat_filter);
    SPMT *pmt = get_all_pmt_for_sid(ad.id, 100);
    if (pmt)
        pmt_del(pmt->id);
    pmt_del(pmt102->id);
    a[0] = saved;
    return 0;
}

int test_update_pids_pid0_reacquires_pat() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    a[0] = &ad;
    ad.tp.freq = 11302000;

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    ASSERT_EQUAL(ad.pat_processed, 1, "PAT authoritative");
    ASSERT(get_filter(ad.pat_filter)->mask_len.load() != 0,
           "PAT filter narrowed to the version");

    // Reopening pid 0 resets the acquisition so the same PAT replays.
    ASSERT(mark_pid_add(0, ad.id, 0) == 0, "pid 0 added");
    ASSERT_EQUAL(update_pids(ad.id), 0, "pid 0 reopened");
    ASSERT_EQUAL(ad.pat_processed, 0, "PAT authority reset");
    ASSERT_EQUAL(get_filter(ad.pat_filter)->mask_len.load(), 0,
                 "PAT filter mask reset");
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "same PAT reprocessed");
    ASSERT_EQUAL(ad.pat_processed, 1, "PAT authoritative again");

    del_filter(ad.pat_filter);
    a[0] = saved;
    return 0;
}

int test_process_pmt_rejects_short_ca_descriptor() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    a[0] = &ad;
    ad.tp.freq = 11302000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.pol = 2;
    ad.applied_tp_key = tp_key_of(&ad);

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    uint8_t sec[128];
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    int f1 = add_filter(ad.id, 107, (void *)process_pmt, nullptr, 0);
    ASSERT(mark_pid_add(0, ad.id, 107) == 0, "PMT pid added");
    int sec_len = build_test_pmt(sec, 100, 1, 200, 0x0650, 122, 200);
    // Declare a CA descriptor shorter than CAID plus CAPID.
    sec[13] = 2;
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, nullptr), 0,
                 "short CA parse attempted");
    SPMT *pmt = get_all_pmt_for_sid(ad.id, 100);
    ASSERT(pmt != nullptr, "PMT for sid 100 exists");
    clear_pmt_for_adapter(ad.id);
    ad.pat_processed = 0;
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 0, "short CA PMT pid is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "short CA ECM pid is not PSI");

    del_filter(ad.pat_filter);
    pmt_del(pmt->id);
    a[0] = saved;
    return 0;
}

int test_process_pmt_rejects_bad_data_es_descriptor() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    a[0] = &ad;
    ad.tp.freq = 11302000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.pol = 2;
    ad.applied_tp_key = tp_key_of(&ad);

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    uint8_t sec[128];
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    int f1 = add_filter(ad.id, 107, (void *)process_pmt, nullptr, 0);
    ASSERT(mark_pid_add(0, ad.id, 107) == 0, "PMT pid added");
    int sec_len = build_test_pmt(sec, 100, 1, 200, 0x0650, 122, 200);
    // Append a data stream whose nested descriptor overruns its loop.
    int at = sec_len - 4;
    sec[at++] = 0x05;
    sec[at++] = 0xE1;
    sec[at++] = 0x00;
    sec[at++] = 0xF0;
    sec[at++] = 0x06;
    sec[at++] = 0x02;
    sec[at++] = 0x0A;
    sec[at++] = 0x00;
    sec[at++] = 0x00;
    sec[at++] = 0x00;
    sec[at++] = 0x00;
    int sl = ((sec[1] & 0x0F) << 8 | sec[2]) + 11;
    sec[1] = static_cast<uint8_t>((sec[1] & 0xF0) | (sl >> 8));
    sec[2] = static_cast<uint8_t>(sl & 0xFF);
    sec_len += 11;
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, nullptr), 0,
                 "bad data ES parse attempted");
    SPMT *pmt = get_all_pmt_for_sid(ad.id, 100);
    ASSERT(pmt != nullptr, "PMT for sid 100 exists");
    clear_pmt_for_adapter(ad.id);
    ad.pat_processed = 0;
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 0, "bad data ES PMT pid is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "bad data ES ECM pid is not PSI");

    del_filter(ad.pat_filter);
    pmt_del(pmt->id);
    a[0] = saved;
    return 0;
}

int test_dvb_is_psi_cached_pmt() {
    adapter *saved = a[0];
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    ad.pids[0].pid = 107;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].sid.insert(0);
    a[0] = &ad;
    ad.tp.freq = 11302000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.mtype = QAM_64;
    ad.tp.pol = 2;
    ad.tp.sr = 22000000;
    ad.tp.diseqc = 1;
    ad.applied_tp_key = tp_key_of(&ad);
    auto apply_tp = [&]() { ad.applied_tp_key = tp_key_of(&ad); };

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    uint8_t pat[32];
    uint8_t sec[64];
    int pat_len = build_test_pat(pat, 11, 1, 100, 107);
    ASSERT_EQUAL(process_pat(ad.pat_filter, pat, pat_len, &ad), 0,
                 "initial PAT processed");
    int f1 = add_filter(ad.id, 107, (void *)process_pmt, nullptr, 0);
    int sec_len = build_test_pmt(sec, 100, 1, 200, 0x0650, 122, 200);
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, nullptr), 0, "PMT parsed");
    SPMT *pmt = get_all_pmt_for_sid(ad.id, 100);
    ASSERT(pmt != nullptr, "PMT for sid 100 exists");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1, "parsed ECM pid is PSI");

    // A deduped re-parse under other tuning must not re-stamp the PMT.
    ad.tp.freq = 11800000;
    apply_tp();
    ASSERT_EQUAL(process_pmt(f1, sec, sec_len, pmt), 0,
                 "same-version PMT deduped");
    ad.tp.freq = 11302000;
    apply_tp();

    // Next same-transponder tune: PMTs are cached before update_pids.
    clear_pmt_for_adapter(ad.id);
    ASSERT_EQUAL(pmt->state, PMT_CACHED, "PMT is cached after clear");
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 1, "cached PMT pid is PSI pre-PAT");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1, "cached ECM pid is PSI pre-PAT");
    ASSERT_EQUAL(dvb_is_psi(&ad, 200), 0, "cached ES pid is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 999), 0, "unknown pid is not PSI");

    adapter other{};
    other.id = 1;
    other.tp = ad.tp;
    other.applied_tp_key = tp_key_of(&other);
    ASSERT_EQUAL(dvb_is_psi(&other, 107), 0,
                 "cached PMT pid on another adapter is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&other, 122), 0,
                 "cached ECM pid on another adapter is not PSI");

    // A retune to a different transponder must not trust the cache.
    ad.tp.freq.value() += 1;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0,
                 "cached ECM pid is not PSI with an offset freq");
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 0,
                 "cached PMT pid is not PSI on a different transponder");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0,
                 "cached ECM pid is not PSI on a different transponder");
    ad.tp.freq = 11302000;
    apply_tp();

    // Each remaining fingerprint field must discriminate on its own.
    ad.tp.pol = 1;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "pol mismatch is not PSI");
    ad.tp.pol = 2;
    ad.tp.sr = 27500000;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "sr mismatch is not PSI");
    ad.tp.sr = 22000000;
    ad.tp.sys = SYS_DVBS;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "sys mismatch is not PSI");
    ad.tp.sys = SYS_DVBS2;
    ad.tp.mtype = QAM_256;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "mtype mismatch is not PSI");
    ad.tp.mtype = QAM_64;
    ad.tp.diseqc = 2;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "diseqc mismatch is not PSI");
    ad.tp.diseqc = 1;
    ad.tp.plp_isi = 1;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "plp mismatch is not PSI");
    ad.tp.plp_isi = std::nullopt;
    ad.tp.pol = std::nullopt;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "omitted pol is not PSI");
    ad.tp.pol = 2;
    ad.tp.ds = 5;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "ds mismatch is not PSI");
    ad.tp.ds = std::nullopt;
    ad.tp.pls_code = 12345;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "pls code mismatch is not PSI");
    ad.tp.pls_code = std::nullopt;
    ad.tp.pls_mode = PLS_MODE_GOLD;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "pls mode mismatch is not PSI");
    ad.tp.pls_mode = std::nullopt;
    apply_tp();
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 1, "restored tuning is PSI again");

    // After the PAT is processed, cached mappings are no longer trusted.
    ad.pat_processed = 1;
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 0, "cached PMT pid after PAT");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "cached ECM pid after PAT");
    ad.pat_processed = 0;

    // A cached PMT without a stamp is never trusted.
    pmt->tp_key = {};
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 0, "unstamped PMT pid is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "unstamped ECM pid is not PSI");

    // A truncated PMT parse must not publish a fingerprint.
    int f2 = add_filter(ad.id, 107, (void *)process_pmt, pmt, 0);
    sec_len = build_test_pmt(sec, 100, 2, 200, 0x0650, 122, 200);
    ASSERT_EQUAL(process_pmt(f2, sec, sec_len, pmt), 0, "PMT re-parsed");
    sec_len = build_test_pmt(sec, 100, 3, 200, 0x0650, 122, 200);
    sec[21] = 0x0F;
    sec[22] = 0xFF; // first ES info length overruns the section
    ASSERT_EQUAL(process_pmt(f2, sec, sec_len, pmt), 0, "truncated PMT");
    clear_pmt_for_adapter(ad.id);
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 0, "truncated PMT pid is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "truncated ECM pid is not PSI");

    // An ES length spilling into the CRC is also a truncated parse.
    int f3 = add_filter(ad.id, 107, (void *)process_pmt, pmt, 0);
    sec_len = build_test_pmt(sec, 100, 4, 200, 0x0650, 122, 200);
    ASSERT_EQUAL(process_pmt(f3, sec, sec_len, pmt), 0, "PMT re-parsed");
    sec_len = build_test_pmt(sec, 100, 5, 200, 0x0650, 122, 200);
    sec[21] = 0xF0;
    sec[22] = 0x02; // first ES info length spills into the CRC
    ASSERT_EQUAL(process_pmt(f3, sec, sec_len, pmt), 0, "CRC-spill PMT");
    clear_pmt_for_adapter(ad.id);
    ASSERT_EQUAL(dvb_is_psi(&ad, 107), 0, "CRC-spill PMT pid is not PSI");
    ASSERT_EQUAL(dvb_is_psi(&ad, 122), 0, "CRC-spill ECM pid is not PSI");

    del_filter(ad.pat_filter);
    pmt_del(pmt->id);
    a[0] = saved;
    return 0;
}
#endif

int main() {
    opts.log = 1;
    opts.debug = 255;
    strcpy(thread_info[thread_index].thread_name, "test_dvb");

    TEST_FUNC(test_shared_frontend_systems(),
              "test shared frontend delivery systems");
    TEST_FUNC(test_shared_frontend_probe_gap_fill(),
              "test shared frontend discovery and open-time gap-fill");
    TEST_FUNC(test_shared_frontend_select(),
              "test shared frontend selection guards and failure recovery");
    TEST_FUNC(test_dvb_open_frontends_partial_failure(),
              "test dvb_open_frontends opens all and cleans up on failure");
    TEST_FUNC(test_detect_dvb_parameters_pids_bounds(),
              "test detect_dvb_parameters drops out-of-range pids");
    TEST_FUNC(test_detect_dvb_parameters_numeric_bounds(),
              "test detect_dvb_parameters clamps numeric values");
    TEST_FUNC(test_detect_dvb_parameters_general(),
              "test detect_dvb_parameters with general parameters");
    TEST_FUNC(test_detect_dvb_parameters_roll_off(),
              "test detect_dvb_parameters roll-off parsing");
    TEST_FUNC(test_detect_dvb_parameters_edge_cases(),
              "test detect_dvb_parameters edge cases");
    TEST_FUNC(test_dvb_lock_recovery_eligibility(),
              "test DVB lock recovery eligibility");
    TEST_FUNC(test_dvb_lock_recovery_state_transitions(),
              "test DVB lock recovery state transitions");
    TEST_FUNC(test_dvb_lock_recovery_rejects_failed_tunes(),
              "test DVB lock recovery rejects failed tunes");
    TEST_FUNC(test_dvb_lock_recovery_without_signal_metrics(),
              "test DVB lock recovery without signal metrics");
    TEST_FUNC(test_dvb_lock_recovery_forced_switch_resend(),
              "test DVB lock recovery forced switch resend");
    TEST_FUNC(test_dvb_signal_v5_fallback(),
              "test DVB signal v5 preference with v3 fallback");
    TEST_FUNC(test_dvb_demux_shared_fd_pid_sequence(),
              "test shared demux fd pid sequence");
    TEST_FUNC(test_dvb_demux_defer_primary_removal(),
              "test shared demux fd defers primary pid removal");
    TEST_FUNC(test_dvb_demux_defer_failure_and_recovery(),
              "test shared demux defer failure and recovery paths");
#ifndef DISABLE_PMT
    TEST_FUNC(test_dvb_psi_routing_reclaims_deferred_primary(),
              "test PSI routing reclaims deferred primary pid");
#endif
    TEST_FUNC(test_dvb_signal_multiplier_saturates(),
              "test DVB signal multiplier saturates");
#ifndef DISABLE_PMT
    TEST_FUNC(test_dvb_is_psi_ecm_pid(),
              "test dvb_is_psi routes active PMT ECM pids to PSI filter");
    TEST_FUNC(test_dvb_is_psi_retune_stale_ecm(),
              "test dvb_is_psi ignores stale ECM pids after retune");
    TEST_FUNC(test_dvb_is_psi_cached_pmt(),
              "test dvb_is_psi uses cached PMT and ECM pids before PAT");
    TEST_FUNC(test_dvb_is_psi_cached_pmt_retired(),
              "test dvb_is_psi ignores PMTs retired by a newer PAT");
    TEST_FUNC(test_update_pids_reclass_cached_psi(),
              "test update_pids reopens cached PSI pids as PES after PAT");
    TEST_FUNC(test_pmt_pid_pending_parse_needs_subscription(),
              "test pending parse needs a subscribed PMT pid");
    TEST_FUNC(test_process_pat_multi_section(),
              "test PAT retires stamps only when all sections arrive");
    TEST_FUNC(test_update_pids_pid0_reacquires_pat(),
              "test reopening pid 0 re-acquires the PAT");
    TEST_FUNC(test_process_pmt_rejects_short_ca_descriptor(),
              "test short CA descriptor publishes no stamp");
    TEST_FUNC(test_process_pmt_rejects_bad_data_es_descriptor(),
              "test bad data ES descriptor publishes no stamp");
#endif
    return 0;
}
