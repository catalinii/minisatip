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
#include "ca.h"
#include "ddci.h"
#include "dvb.h"
#include "minisatip.h"
#include "socketworks.h"
#include "utils.h"
#include "utils/testing.h"
#include "utils/ticks.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ucontext.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <dlfcn.h>
#include <poll.h>
#include <vector>

#define DEFAULT_LOG LOG_DVBCA

// DVB nodes never exist under CI: record the attempt,
// fail it, and forward everything else to libc.
static std::vector<std::string> g_dvb_opens;
// While set, DVB nodes open as /dev/null so ddci_open_device
// runs end to end (ioctls fail, tolerated like on hardware).
static int g_open_dvb_null = 0;
static int record_or_forward_open(const char *path, int flags, mode_t mode) {
    // memcpy, not a cast: -pedantic-errors rejects void* to
    // function-pointer casts.
    static auto real_open = [] {
        int (*f)(const char *, int, ...);
        void *h = dlsym(RTLD_NEXT, "open");
        memcpy(&f, &h, sizeof(h));
        return f;
    }();
    std::string p = path ? path : "";
    if (p.compare(0, 9, "/dev/dvb/") == 0) {
        g_dvb_opens.push_back(p);
        if (g_open_dvb_null)
            return real_open("/dev/null", flags, mode);
        errno = ENOENT;
        return -1;
    }
    return real_open(path, flags, mode);
}
extern "C" int open(const char *path, int flags, ...) {
    // Read mode only when present: 2-arg opens have no third arg.
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return record_or_forward_open(path, flags, mode);
}
extern "C" int open64(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return record_or_forward_open(path, flags, mode);
}
// find_ddci_adapter probes with access(), not open(): while the flag
// is set, exactly one DDCI device (ca0+sec0 on adapter0) exists.
static int g_access_hit_dvb = 0;
extern "C" int access(const char *path, int mode) {
    static auto real_access = [] {
        int (*f)(const char *, int);
        void *h = dlsym(RTLD_NEXT, "access");
        memcpy(&f, &h, sizeof(h));
        return f;
    }();
    std::string p = path;
    if (g_access_hit_dvb && p.compare(0, 9, "/dev/dvb/") == 0) {
        if (p == "/dev/dvb/adapter0/ca0" || p == "/dev/dvb/adapter0/sec0")
            return 0;
        errno = ENOENT;
        return -1;
    }
    return real_access(path, mode);
}

extern ddci_device_t *ddci_devices[MAX_ADAPTERS];
extern int ddci_id;
int ddci_post_init(adapter *ad);
int ddci_set_pid(adapter *ad, int pid);
int ddci_del_filters(adapter *ad, int fd, int pid);
int ddci_read_sec_data(sockets *s);
extern SCA_op dvbca;
extern ca_device_t *ca_devices[MAX_ADAPTERS];
extern std::unordered_map<int, Sddci_channel> channels;

int pmt_del(int id);
int del_pmt_mapping_table(ddci_device_t *d, int ad, int pmt);
int CAPMT_add_PMT(uint8_t *capmt, int len, SPMT *pmt, uint8_t cmd_id,
                  int added_only, int ca_id);

// Forward declarations
descriptor_t create_descriptor(const uint8_t *data);

// Helpers
descriptor_t create_ca_descriptor(uint16_t caid, uint16_t capid) {
    uint8_t data[6];
    data[0] = 0x09;
    data[1] = 4;
    copy16(data, 2, caid);
    copy16(data, 4, capid);

    return create_descriptor(data);
}

SPMT *create_pmt(int ad, int sid, int pid1, int pid2, int caid1, int caid2) {
    int pmt_id = pmt_add(ad, sid, 1000);
    SPMT *pmt = get_pmt(pmt_id);
    if (!pmt)
        return NULL;
    pmt->pid = 1000 + pmt_id;
    pmt_add_stream_pid(pmt, pid1, 2, false, true);
    pmt_add_stream_pid(pmt, pid2, 6, true, false);
    pmt_add_caid(pmt, caid1, caid1, NULL, 0);
    pmt_add_caid(pmt, caid2, caid2, NULL, 0);
    // Add a CA descriptor to the second stream PID so we can test that it
    // gets added to the PMT correctly
    pmt->stream_pids[1].descriptors.push_back(
        create_ca_descriptor(0x0B00, 0x0573));

    return pmt;
}

void create_adapter(adapter *ad, int id) {
    ad->enabled = 1;
    ad->id = id;
    a[static_cast<size_t>(id)] = ad;
}

int test_channels() {
    Sddci_channel *c1, *c2, *c3;

    // Add one channel (SID 200) that can be decoded by DDCI 1
    c1 = &channels[200];
    c1->sid = 200;
    c1->ddci[0].ddci = 1;
    c1->ddcis = 1;

    // Add a second channel (SID 300) that can be decoded by both DDCI 1 and 2
    c2 = &channels[300];
    c2->sid = 300;
    c2->ddci[0].ddci = 1;
    c2->ddci[1].ddci = 2;
    c2->ddcis = 2;

    // Add a third channel (SID 400) that cannot be decoded by any adapter
    c3 = &channels[400];
    c3->sid = 400;
    c3->ddcis = 0;

    // Save and reload the table
    save_channels();
    channels.clear();
    load_channels();

    // Check the contents
    ASSERT(channels[200].sid == 200, "Saved SID 200 not found in table");
    ASSERT(channels[300].sid == 300, "Saved SID 300 not found in table");
    ASSERT(channels[400].sid == 400, "Saved SID 400 not found in table");
    ASSERT(channels.size() == 3, "Expected two channels after loading");
    channels.clear();
    return 0;
}

// A re-sent PMT must not take another channel; deleting a slotless PMT
// must not free one (#1442).
int test_ddci_channel_count() {
    SPMT *pmt0, *pmt_noslot;
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {}, a0 = {};

    // adapters of previous tests lived on their stacks
    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    pmt_noslot = create_pmt(8, 700, 701, 702, 0x100, 0x100);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 2;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d0;

    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    memset(ca_devices, 0, sizeof(ca_devices));
    ca_devices[0] = &ca0;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);

    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "PMT 0 expected to get a DDCI slot");
    ASSERT(d0.channels == 1, "expected 1 running channel");

    // re-send of the same PMT, as after pmt_add_caid()
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "re-send of PMT 0 expected to succeed");
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "re-send of PMT 0 expected to succeed");
    ASSERT(d0.channels == 1, "re-sends must not count as new channels");

    // a PMT that never held a slot, found through the same PMT pid mapping
    pmt_noslot->pid = pmt0->pid;
    ddci_del_pmt(&ad, pmt_noslot);
    ASSERT(d0.channels == 1,
           "deleting a PMT without a slot must not free a channel");

    ddci_del_pmt(&ad, pmt0);
    ASSERT(d0.channels == 0, "expected 0 running channels after delete");

    channels.clear();
    filters.destroy_all();
    del_ca(&dvbca);
    ddci_devices[0] = NULL;
    ca_devices[0] = NULL;
    a[0] = nullptr;
    a[8] = nullptr;
    return 0;
}

// NIT maps only when the source flows it: unlike CAT/TDT it has
// no decrypt role, so an unasked 16 stays unmapped (catalinii).
int test_ddci_maps_nit_only_when_flowing() {
    SPMT *pmt0;
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {}, a0 = {};

    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 2;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d0;

    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    memset(ca_devices, 0, sizeof(ca_devices));
    ca_devices[0] = &ca0;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);

    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "PMT 0 expected to get a DDCI slot");
    for (int pid : {0, 1, 20}) {
        auto it = d0.mapping.find(MAKE_KEY(8, pid));
        ASSERT(it != d0.mapping.end(), "mandatory pid must be mapped");
        ASSERT(it->second.rewrite == 1, "mandatory pid must be queued");
    }
    ASSERT(d0.mapping.find(MAKE_KEY(8, 16)) == d0.mapping.end(),
           "unasked NIT stays unmapped");

    // A client asking for 16 maps it on the next PMT pass.
    ASSERT(mark_pid_add(0, 8, 16) == 0, "client asks for NIT");
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "PMT update expected to succeed");
    auto nit = d0.mapping.find(MAKE_KEY(8, 16));
    ASSERT(nit != d0.mapping.end(), "flowing NIT must be mapped");
    ASSERT(nit->second.ddci_pid == 16, "NIT forwards on its fixed pid");

    channels.clear();
    filters.destroy_all();
    del_ca(&dvbca);
    ddci_devices[0] = NULL;
    ca_devices[0] = NULL;
    a[0] = nullptr;
    a[8] = nullptr;
    return 0;
}

// PCR pid carried by the regenerated PMT section for a DDCI slot.
// No DVR socket: sockets_add() failed, or the adapter thread already
// deleted it. ddci_post_init() must not dereference it.
int test_ddci_post_init_without_dvr_socket() {
    ddci_device_t d = {};
    adapter ad = {};
    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 0);
    ad.type = ADAPTER_CI;
    ad.sock = -1;
    ad.fe_sock = -1;
    d.enabled = 1;
    ddci_devices[0] = &d;
    int saved_id = ddci_id;
    ddci_id = 0; // registered already, so ddci_init() stays out of it
    int rv = ddci_post_init(&ad);
    ddci_id = saved_id;
    ddci_devices[0] = NULL;
    a[0] = nullptr;
    ASSERT(rv == 0, "ddci_post_init without a DVR socket");
    return 0;
}

#ifndef DISABLE_LINUXDVB
static struct {
    int set_pes_count;
    struct dmx_pes_filter_params last_pes;
    int add_pid_count;
    uint16_t last_add_pid;
    int remove_count;
    int stop_count;
    int last_fd;
    uint16_t last_pid;
} demux_cap;

static int mock_ioctl_demux(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    switch (req) {
    case DMX_SET_PES_FILTER:
        demux_cap.set_pes_count++;
        demux_cap.last_fd = fd;
        demux_cap.last_pes = *static_cast<struct dmx_pes_filter_params *>(arg);
        return 0;
    case DMX_ADD_PID:
        demux_cap.add_pid_count++;
        demux_cap.last_fd = fd;
        demux_cap.last_add_pid = *static_cast<uint16_t *>(arg);
        return 0;
    case DMX_REMOVE_PID:
        demux_cap.remove_count++;
        demux_cap.last_fd = fd;
        demux_cap.last_pid = *static_cast<uint16_t *>(arg);
        return 0;
    case DMX_STOP:
        demux_cap.stop_count++;
        demux_cap.last_fd = fd;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

// A loopback adds pids on its read fd, like enigma2 record:
// first pid SET_PES_FILTER, rest ADD_PID, no device opens.
int test_ddci_loopback_set_pid_uses_shared_demux_fd() {
    ddci_device_t d = {};
    adapter ad = {};
    for (auto &slot : a)
        slot = nullptr;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    create_adapter(&ad, 0);
    ad.type = ADAPTER_CI;
    ad.pa = 0;
    ad.fn = 18;
    int fd = open("/dev/null", O_RDWR);
    ASSERT(fd >= 0, "need a stand-in read fd");
    ad.dvr = fd;
    auto saved_enigma = opts.enigma;
    opts.enigma = 1;
    d.id = 0;
    d.enabled = 1;
    d.loopback = 1;
    ddci_devices[0] = &d;
    g_dvb_opens.clear();
    demux_cap = {};
    _ioctl = mock_ioctl_demux;
    ASSERT(ddci_set_pid(&ad, 100) == fd, "first set_pid arms the read fd");
    ASSERT(demux_cap.set_pes_count == 1, "first set issues SET_PES_FILTER");
    ASSERT(demux_cap.last_fd == fd, "SET_PES targets the read fd");
    ASSERT(demux_cap.last_pes.pid == 100, "SET_PES carries the pid");
    ASSERT(demux_cap.last_pes.output == DMX_OUT_TSDEMUX_TAP,
           "SET_PES taps the demux side");
    ASSERT(demux_cap.last_pes.flags == DMX_IMMEDIATE_START,
           "SET_PES starts immediately");
    ASSERT(ddci_set_pid(&ad, 2211) == fd, "second set_pid reuses the fd");
    ASSERT(demux_cap.set_pes_count == 1, "second set adds, not re-arms");
    ASSERT(demux_cap.add_pid_count == 1, "second set issues ADD_PID");
    ASSERT(demux_cap.last_add_pid == 2211, "ADD_PID carries the pid");
    ASSERT(g_dvb_opens.empty(), "set_pid opens no device");
    _ioctl = ioctl;
    opts.enigma = saved_enigma;
    ddci_devices[0] = NULL;
    a[0] = nullptr;
    close(fd);
    return 0;
}

// Loopback dels share the read fd: REMOVE_PID on ad->dvr,
// STOP only when the last pid leaves, no device opens.
int test_ddci_loopback_del_pid_removes_shared_demux_pid() {
    ddci_device_t d = {};
    adapter ad = {};
    for (auto &slot : a)
        slot = nullptr;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    create_adapter(&ad, 0);
    ad.type = ADAPTER_CI;
    ad.pa = 0;
    ad.fn = 18;
    int fd = open("/dev/null", O_RDWR);
    ASSERT(fd >= 0, "need a stand-in read fd");
    ad.dvr = fd;
    ad.active_demux_pids = 2;
    auto saved_enigma = opts.enigma;
    opts.enigma = 1;
    d.id = 0;
    d.enabled = 1;
    d.loopback = 1;
    ddci_devices[0] = &d;
    g_dvb_opens.clear();
    demux_cap = {};
    _ioctl = mock_ioctl_demux;
    ASSERT(ddci_del_filters(&ad, -1, 100) == 0, "del pid reports ok");
    ASSERT(demux_cap.remove_count == 1, "del issues REMOVE_PID");
    ASSERT(demux_cap.last_fd == fd, "REMOVE_PID targets the read fd");
    ASSERT(demux_cap.last_pid == 100, "REMOVE_PID carries the pid");
    ASSERT(demux_cap.stop_count == 0, "non-last del keeps the demux armed");
    ASSERT(ad.active_demux_pids == 1, "del drops the demux counter");
    ASSERT(ddci_del_filters(&ad, -1, 2211) == 0, "last del reports ok");
    ASSERT(demux_cap.remove_count == 2, "last del removes its pid");
    ASSERT(demux_cap.stop_count == 1, "last del stops the demux");
    ASSERT(ad.active_demux_pids == 0, "last del drains the counter");
    ASSERT(g_dvb_opens.empty(), "del opens no device");
    _ioctl = ioctl;
    opts.enigma = saved_enigma;
    ddci_devices[0] = NULL;
    a[0] = nullptr;
    close(fd);
    return 0;
}

// Idle->active shed keys on the demux counter, not active_pids: the
// first demux add sheds even with pids already counted elsewhere.
int test_ddci_loopback_shed_uses_demux_counter() {
    ddci_device_t d = {};
    adapter ad = {};
    for (auto &slot : a)
        slot = nullptr;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    create_adapter(&ad, 0);
    ad.type = ADAPTER_CI;
    ad.pa = 0;
    ad.fn = 18;
    int fd = open("/dev/null", O_RDWR);
    ASSERT(fd >= 0, "need a stand-in read fd");
    ad.dvr = fd;
    ad.active_pids = 99;
    ad.active_demux_pids = 0;
    ad.rlen = 188;
    auto saved_enigma = opts.enigma;
    opts.enigma = 1;
    d.id = 0;
    d.enabled = 1;
    d.loopback = 1;
    ddci_devices[0] = &d;
    demux_cap = {};
    _ioctl = mock_ioctl_demux;
    ASSERT(ddci_set_pid(&ad, 100) == fd, "first add arms the read fd");
    ASSERT(ad.rlen == 0, "first demux add sheds");
    ASSERT(ad.drop_buffer == 1, "shed flags racing socketworks reads");
    ad.rlen = 188;
    ad.drop_buffer = 0;
    ASSERT(ddci_set_pid(&ad, 2211) == fd, "second add reuses the fd");
    ASSERT(ad.rlen == 188, "second add skips the shed");
    ASSERT(ad.drop_buffer == 0, "second add raises no flag");
    _ioctl = ioctl;
    opts.enigma = saved_enigma;
    ddci_devices[0] = NULL;
    a[0] = nullptr;
    close(fd);
    return 0;
}
#endif

static int section_pcr_pid(ddci_device_t *d, SPMT *pmt) {
    uint8_t psi[512];
    ddci_create_pmt(d, pmt, psi, sizeof(psi), &d->pmt[0]);
    return ((psi[9] & 0x1F) << 8) | psi[10];
}

// A PMT update re-send keeps its DDCI slot on a full device, and a
// removed pid is unmapped without touching the kept ones (#1346).
int test_update_resend_keeps_slot() {
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {}, a0 = {};

    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    SPMT *pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    pmt0->pcr_pid = 601;
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d0;

    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    memset(ca_devices, 0, sizeof(ca_devices));
    ca_devices[0] = &ca0;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);

    auto mapped_ddci_pid = [](int ad_id, int pid) {
        int dpid = -1;
        get_pid_mapping_allddci(ad_id, pid, &dpid);
        return dpid;
    };
    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK, "slot expected");
    ASSERT(d0.channels == 1, "expected 1 running channel");
    ASSERT(get_pid_mapping_allddci(8, 601) != -1, "601 should be mapped");
    ASSERT(get_pid_mapping_allddci(8, 602) != -1, "602 should be mapped");
    ASSERT(d0.pmt[0].pcr_pid == mapped_ddci_pid(8, 601),
           "slot PCR should be the 601 mapping");
    ASSERT(section_pcr_pid(&d0, pmt0) == d0.pmt[0].pcr_pid,
           "section PCR should match the slot");

    // the update drops 602: the re-send on the full device unmaps
    // just it while keeping the slot, the count, and the other pids
    for (auto it = pmt0->stream_pids.begin(); it != pmt0->stream_pids.end();
         ++it)
        if (it->pid == 602) {
            pmt0->stream_pids.erase(it);
            break;
        }
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "re-send on the full device expected to succeed");
    ASSERT(get_pid_mapping_allddci(8, 602) == -1, "602 should be unmapped");
    ASSERT(get_pid_mapping_allddci(8, 601) != -1, "601 should stay mapped");
    ASSERT(get_pid_mapping_allddci(8, 1) != -1, "CAT should stay mapped");
    ASSERT(get_pid_mapping_allddci(8, 20) != -1, "TDT should stay mapped");
    ASSERT(get_pid_mapping_allddci(8, 256) != -1, "ECM should stay mapped");
    if (pmt0->pid >= 0 && pmt0->pid < 8192)
        ASSERT(get_pid_mapping_allddci(8, pmt0->pid) != -1,
               "PMT pid should stay mapped");
    ASSERT(d0.pmt[0].id == pmt0->id, "slot should be kept");
    ASSERT(d0.channels == 1, "re-send must not count as new channel");
    ASSERT(d0.pmt[0].pcr_pid == mapped_ddci_pid(8, 601),
           "re-send must keep the slot PCR pid");
    ASSERT(section_pcr_pid(&d0, pmt0) == d0.pmt[0].pcr_pid,
           "section PCR should match the slot");

    // replace the first stream pid: the stream lookup misses, but the
    // slot scan must still find the registration
    for (auto it = pmt0->stream_pids.begin(); it != pmt0->stream_pids.end();
         ++it)
        if (it->pid == 601) {
            pmt0->stream_pids.erase(it);
            break;
        }
    pmt_add_stream_pid(pmt0, 603, 2, false, true);
    pmt0->pcr_pid = 603;
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "re-send after replacing the first pid expected to succeed");
    ASSERT(get_pid_mapping_allddci(8, 603) != -1, "603 should be mapped");
    ASSERT(get_pid_mapping_allddci(8, 601) == -1, "601 should be unmapped");
    ASSERT(d0.pmt[0].id == pmt0->id, "slot should still be kept");
    ASSERT(d0.pmt[0].pcr_pid == mapped_ddci_pid(8, 603),
           "slot PCR should follow the new PCR pid");
    ASSERT(section_pcr_pid(&d0, pmt0) == d0.pmt[0].pcr_pid,
           "section PCR should match the slot");

    // a pid shared by two PMTs stays mapped until its last user is gone
    SPMT *pmt1 = create_pmt(8, 701, 702, 703, 0x100, 0x100);
    add_pid_mapping_table(8, 603, pmt1->id, &d0, 0);
    for (auto it = pmt0->stream_pids.begin(); it != pmt0->stream_pids.end();
         ++it)
        if (it->pid == 603) {
            pmt0->stream_pids.erase(it);
            break;
        }
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "re-send dropping the shared pid expected to succeed");
    ASSERT(get_pid_mapping_allddci(8, 603) != -1,
           "shared 603 should stay mapped");
    del_pmt_mapping_table(&d0, 8, pmt1->id);
    ASSERT(get_pid_mapping_allddci(8, 603) == -1,
           "603 should be unmapped after its last user");

    // CAT-listed EMM pids are never swept, even though no PMT lists them;
    // an untracked pid mapped the same way is swept on the same pass
    add_pid_mapping_table(8, 700, pmt0->id, &d0, 1);
    d0.emm_pids.insert(MAKE_KEY(8, 700));
    add_pid_mapping_table(8, 701, pmt0->id, &d0, 1);
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "re-send with EMM expected to succeed");
    ASSERT(get_pid_mapping_allddci(8, 700) != -1, "EMM pid should stay mapped");
    ASSERT(get_pid_mapping_allddci(8, 701) == -1,
           "untracked pid should be swept");

    ddci_del_pmt(&ad, pmt0);
    ASSERT(d0.channels == 0, "expected 0 running channels after delete");

    channels.clear();
    filters.destroy_all();
    del_ca(&dvbca);
    ddci_devices[0] = NULL;
    ca_devices[0] = NULL;
    a[0] = nullptr;
    a[8] = nullptr;
    return 0;
}

// Mandatory pid 0 (PAT) is mapped so the CAM sees it, and a PMT
// re-send keeps it like CAT(1) and TDT(20) while dropping pids.
int test_mandatory_pat_stays_mapped() {
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {}, a0 = {};

    for (int i = 0; i < MAX_ADAPTERS; i++)
        a[static_cast<size_t>(i)] = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    SPMT *pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    pmt0->pcr_pid = 601;
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d0;

    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    memset(ca_devices, 0, sizeof(ca_devices));
    ca_devices[0] = &ca0;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);

    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK, "slot expected");
    int pat_ddci_pid = -1;
    ASSERT(get_pid_mapping_allddci(8, 0, &pat_ddci_pid) != -1,
           "PAT should be mapped");
    ASSERT(pat_ddci_pid == 0, "PAT keeps the fixed ddci pid 0");

    // the update drops 602: PAT stays, the stream pid goes
    std::erase_if(pmt0->stream_pids,
                  [](const SStreamPid &s) { return s.pid == 602; });
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "re-send expected to succeed");
    ASSERT(get_pid_mapping_allddci(8, 0) != -1, "PAT should stay mapped");
    ASSERT(get_pid_mapping_allddci(8, 602) == -1, "602 should be unmapped");

    // Second tuner shares PAT: first delete keeps it, last drops it.
    d0.max_channels = 2;
    adapter ad9 = {};
    create_adapter(&ad9, 9);
    SPMT *pmt1 = create_pmt(9, 601, 611, 612, 0x100, 0x100);
    ASSERT(ddci_process_pmt(&ad9, pmt1, 0) == TABLES_RESULT_OK,
           "second slot expected");
    ddci_del_pmt(&ad, pmt0);
    ASSERT(get_pid_mapping_allddci(9, 0) != -1,
           "PAT kept for the second tuner");
    ddci_del_pmt(&ad9, pmt1);
    ASSERT(get_pid_mapping_allddci(9, 0) == -1,
           "PAT dropped with the last user");

    channels.clear();
    filters.destroy_all();
    del_ca(&dvbca);
    ddci_devices[0] = nullptr;
    ca_devices[0] = nullptr;
    a[0] = nullptr;
    a[8] = nullptr;
    a[9] = nullptr;
    return 0;
}

// A content-identical update re-send leaves the DDCI PMT version (and
// bytes) untouched; a changed one bumps the version once (#1346).
int test_ddci_update_version_follows_content() {
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {}, a0 = {};

    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    SPMT *pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d0;

    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    memset(ca_devices, 0, sizeof(ca_devices));
    ca_devices[0] = &ca0;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);

    uint8_t psi[1500], prev[1500];
    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK, "slot expected");
    int len = ddci_create_pmt(&d0, pmt0, psi, sizeof(psi), &d0.pmt[0]);
    ASSERT(len > 0, "PMT section expected");
    int ver = d0.pmt[0].ver;
    memcpy(prev, psi, static_cast<size_t>(len));

    // identical re-send: same version, same bytes
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "identical re-send expected to succeed");
    int len2 = ddci_create_pmt(&d0, pmt0, psi, sizeof(psi), &d0.pmt[0]);
    ASSERT(len2 == len, "identical re-send must not resize the section");
    ASSERT(d0.pmt[0].ver == ver, "identical re-send must keep the version");
    ASSERT(memcmp(prev, psi, static_cast<size_t>(len)) == 0,
           "identical re-send must keep the bytes");

    // changed re-send: version bumps exactly once
    for (auto it = pmt0->stream_pids.begin(); it != pmt0->stream_pids.end();
         ++it)
        if (it->pid == 602) {
            pmt0->stream_pids.erase(it);
            break;
        }
    ASSERT(ddci_process_pmt(&ad, pmt0, 1) == TABLES_RESULT_OK,
           "changed re-send expected to succeed");
    ddci_create_pmt(&d0, pmt0, psi, sizeof(psi), &d0.pmt[0]);
    ASSERT(d0.pmt[0].ver == ((ver + 1) & 0xF),
           "changed re-send must bump the version once");

    ddci_del_pmt(&ad, pmt0);
    channels.clear();
    filters.destroy_all();
    del_ca(&dvbca);
    ddci_devices[0] = NULL;
    ca_devices[0] = NULL;
    a[0] = nullptr;
    a[8] = nullptr;
    return 0;
}

// The generated PMT is a long section: syntax bit set,
// length covering content plus CRC, CRC over the section.
int test_ddci_created_pmt_is_long_section() {
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {}, a0 = {};

    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    SPMT *pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d0;

    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    memset(ca_devices, 0, sizeof(ca_devices));
    ca_devices[0] = &ca0;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);

    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK, "slot expected");
    uint8_t psi[1500];
    int len = ddci_create_pmt(&d0, pmt0, psi, sizeof(psi), &d0.pmt[0]);
    ASSERT(len > 0, "PMT section expected");
    ASSERT(psi[0] == 0 && psi[1] == 0x02, "pointer plus PMT table id");
    ASSERT((psi[2] & 0xF0) == 0xB0, "section syntax indicator must be set");
    int sec_len = ((psi[2] & 0xF) << 8) | psi[3];
    ASSERT(sec_len == len - 4, "length covers content plus CRC");
    uint32_t crc = crc_32(psi + 1, len - 5);
    uint32_t stored = (uint32_t(psi[len - 4]) << 24) |
                      (uint32_t(psi[len - 3]) << 16) |
                      (uint32_t(psi[len - 2]) << 8) | psi[len - 1];
    ASSERT(crc == stored, "CRC covers the section");

    ddci_del_pmt(&ad, pmt0);
    channels.clear();
    filters.destroy_all();
    del_ca(&dvbca);
    ddci_devices[0] = NULL;
    ca_devices[0] = NULL;
    a[0] = nullptr;
    a[8] = nullptr;
    return 0;
}

int test_add_del_pmt() {
    SPMT *pmt0, *pmt1, *pmt2, *pmt3, *pmt4;
    ddci_device_t d0 = {}, d1 = {};
    ca_device_t ca0 = {}, ca1 = {};
    adapter ad = {}, a0 = {}, a1 = {};

    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);

    pmt0 = create_pmt(8, 100, 101, 102, 0x100, 0x1800);
    pmt1 = create_pmt(8, 200, 201, 202, 0x100, 0x500);
    pmt2 = create_pmt(8, 300, 301, 302, 0x500, 0x100);
    pmt3 = create_pmt(8, 400, 401, 402, 0x600, 0x601);
    pmt4 = create_pmt(8, 500, 501, 502, 0x500, 0x500);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    memset(&d1.pmt, -1, sizeof(d1.pmt));
    d0.id = 0;
    d1.id = 1;
    d0.enabled = d1.enabled = 1;
    ddci_devices[0] = &d0;
    ddci_devices[1] = &d1;

    // Save a channel for pmt4, we'll check that it is not assigned to
    // any DDCI adapter even though its CAID matches etc.
    Sddci_channel *c4 = &channels[pmt4->sid];
    c4->sid = pmt4->sid;
    c4->ddcis = 0;

    int dvbca_id = add_ca(&dvbca);
    // DD 0 - 0x100, DD 1 - 0x500
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);
    add_caid_mask(dvbca_id, 1, 0x500, 0xFFFF);
    ca0.id = 0;
    ca1.id = 1;
    ca0.enabled = ca1.enabled = 1;
    ca0.state = CA_STATE_ACTIVE;
    ca1.state = CA_STATE_INITIALIZED;
    d0.max_channels = d1.max_channels = 1;
    ca_devices[0] = &ca0;
    ca_devices[1] = &ca1;
    // No matching DDCI
    ASSERT(ddci_process_pmt(&ad, pmt3, 0) == TABLES_RESULT_ERROR_RETRY,
           "DDCI not ready, expected retry");

    ca0.state = CA_STATE_INITIALIZED;
    ASSERT(ddci_process_pmt(&ad, pmt3, 0) == TABLES_RESULT_ERROR_NORETRY,
           "DDCI ready, expected no retry");

    ASSERT(ddci_process_pmt(&ad, pmt4, 0) == TABLES_RESULT_ERROR_NORETRY,
           "Channel not assigned to any DDCI adapter, expected no retry");

    // One matching channel
    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "DDCI matching DD 0");
    ASSERT(d0.pmt[0].id == 0, "PMT 0 using DDCI 0");
    ASSERT(ddci_process_pmt(&ad, pmt1, 0) == TABLES_RESULT_OK,
           "DDCI matching DD 1");
    ASSERT(d1.pmt[0].id == 1, "PMT 1 using DDCI 1");
    d0.max_channels = d1.max_channels = 2;

    // Multiple PMTs
    Sddci_channel *c = &channels[pmt2->sid];
    c->sid = pmt2->sid;
    c->locked = 1;
    c->ddci[c->ddcis++].ddci = 1;

    pmt_add_stream_pid(pmt2, 0xFF, 2, false, true);
    pmt_add_caid(pmt2, 0x502, 0xFE, NULL, 0);

    ASSERT(ddci_process_pmt(&ad, pmt2, 0) == TABLES_RESULT_OK,
           "DDCI matching DD 0 for second PMT");
    ASSERT(d1.pmt[1].id == 2, "PMT 2 using DDCI 1");

    // make sure we still have pids enabled from the first PMT
    int ec = 0, k;
    int pmt_pids[MAX_ADAPTERS];
    memset(pmt_pids, 0, sizeof(pmt_pids));
    for (k = 0; k < 2; k++) {
        for (const auto &u : ddci_devices[k]->mapping) {
            ec++;
            for (const auto &elem : u.second.pmt)
                pmt_pids[elem]++;
        }
    }
    ASSERT(ec > 3, "Deleted Pids from the previously added PMT");
    ASSERT(pmt_pids[0] > 0, "PMT 0 expected to have pids");
    ASSERT(pmt_pids[1] > 0, "PMT 1 expected to have pids");
    ASSERT(pmt_pids[2] > 0, "PMT 2 expected to have pids");

    ASSERT(get_pid_mapping_allddci(ad.id, 0xFF) != -1,
           "Newly added pid not found in mapping table");
    ASSERT(get_pid_mapping_allddci(ad.id, 0xFE) != -1,
           "Newly added capid not found in mapping table");

    LOG("Printing mapping table BEFORE deleting PMTs");
    dump_mapping_table();
    ddci_del_pmt(&ad, pmt1);
    ddci_del_pmt(&ad, pmt0);
    ddci_del_pmt(&ad, pmt2);
    LOG("Printing mapping table AFTER deleting PMTs");
    dump_mapping_table();
    ec = static_cast<int>(d0.mapping.size() + d1.mapping.size());
    ASSERT(ec == 0, "No pid should be enabled");
    channels.clear();
    filters.destroy_all();
    return 0;
}

int test_copy_ts_from_ddci() {
    ddci_device_t d = {};
    adapter ad = {}, ad0 = {};
    uint8_t buf[188 * 10], buf2[188 * 10];
    memset(buf, 0, sizeof(buf));
    memset(buf2, 0, sizeof(buf2));
    d.id = 0;
    d.enabled = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;

    create_adapter(&ad, 1);
    create_adapter(&ad0, 0);
    ad.buf = buf2;
    ad.lbuf = sizeof(buf2);
    int pid = 1000;
    __attribute__((unused)) int ad_pos = 0;
    buf[0] = buf2[0] = 0x47;
    add_pid_mapping_table(2, pid, 9, &d,
                          0); // forcing mapping to a different pid
    add_pid_mapping_table(1, pid, 0, &d, 0);
    int new_pid = -1;
    ASSERT(get_pid_mapping_allddci(1, pid, &new_pid) != -1,
           "Pid not found in mapping table");
    ASSERT(new_pid == 1001, "Unexpected pid found after conflict");
    ad.rlen = 188;
    set_pid_ts(buf, new_pid);
    set_pid_ts(buf2, 0x1FFF);
    fifo_push(&d.fifo, buf, 188);
    uint16_t mapping[8192];
    memset(mapping, 0, sizeof(mapping));
    mapping[new_pid] = static_cast<uint16_t>(pid);

    if (push_ts_to_adapter(&d, &ad, mapping))
        LOG_AND_RETURN(1, "could not copy the packet to the adapter");
    if (PID_FROM_TS(buf2) != pid)
        LOG_AND_RETURN(1, "found pid %d expected %d", PID_FROM_TS(buf2), pid);

    free_fifo(&d.fifo);
    channels.clear();
    return 0;
}

static size_t bl_have(ddci_device_t *d) {
    std::lock_guard<std::mutex> lock(d->push_mutex);
    return (size_t)fifo_used(&d->push_backlog);
}

// Bounded pipe read: returns bytes read, never blocks past 5s idle.
static size_t bl_read_exact(int fd, uint8_t *dst, size_t len) {
    size_t off = 0;
    struct pollfd pfd = {fd, POLLIN, 0};
    while (off < len) {
        if (poll(&pfd, 1, 5000) <= 0)
            break;
        ssize_t r = read(fd, dst + off, len - off);
        if (r <= 0)
            break;
        off += (size_t)r;
    }
    return off;
}

static int is_err = 0;
static int expected_pid = 0;
static int did_write = 0;
struct pushed_packet {
    int pid;
    bool marker;
};
static std::vector<pushed_packet> pushed_pids;
static ssize_t cap_writev(int, const struct iovec *io, int len) {
    ssize_t bytes = 0;
    for (int i = 0; i < len; i++) {
        auto *b = static_cast<unsigned char *>(io[i].iov_base);
        for (size_t off = 0; off < io[i].iov_len; off += 188) {
            if (off + 188 > io[i].iov_len)
                break;
            if (b[off] != 0x47)
                continue;
            pushed_pids.push_back({PID_FROM_TS(b + off), b[off + 4] == 0xAA});
        }
        bytes += static_cast<ssize_t>(io[i].iov_len);
    }
    return bytes;
}
static ssize_t xwritev(int, const struct iovec *io, int len) {
    unsigned char *b = reinterpret_cast<unsigned char *>(io[0].iov_base);
    LOGM("called writev with len %d, first pid %d", len, PID_FROM_TS(b));
    did_write = 1;
    if (len < 2) {
        is_err = 1;
        LOG_AND_RETURN(
            -1, "writev did not receive proper arguments, expected 2, got %d",
            len);
    }

    if (PID_FROM_TS(b) != expected_pid) {
        is_err = 1;
        LOG_AND_RETURN(-1,
                       "writev did not receive proper TS, expected %d, got %d",
                       expected_pid, PID_FROM_TS(b));
    }
    return len * 188;
}

// the last iovec passed to writev(), captured by xwritev_last
static int last_iov_len = -1;
static uint8_t last_iov[188];
static ssize_t xwritev_last(int, const struct iovec *io, int len) {
    int i, total = 0;
    did_write = 1;
    for (i = 0; i < len; i++)
        total += static_cast<int>(io[i].iov_len);
    last_iov_len = static_cast<int>(io[len - 1].iov_len);
    if (last_iov_len == 188)
        memcpy(last_iov, io[len - 1].iov_base, 188);
    return total;
}

// every write to the CI must end with exactly one null packet, so the
// 128 byte DMA granularity of the driver never cuts a real packet (#1437)
int test_ddci_process_ts_null_tail() {
    ddci_device_t d = {};
    uint8_t buf[188 * 10];
    adapter ad = {}, ad2 = {}, ad0 = {};
    int i;
    memset(buf, 0, sizeof(buf));
    d.id = 2;
    d.enabled = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    create_adapter(&ad0, 0);
    create_adapter(&ad, 1);
    create_adapter(&ad2, 2);
    ad.buf = buf;
    ad.lbuf = sizeof(buf);
    for (i = 0; i < ad.lbuf; i += 188) {
        buf[i] = 0x47;
        set_pid_ts(buf + i, 2121); // unmapped pid
    }

    SPMT *save = pmts[0];
    pmts.slot(0) = nullptr;
    add_pid_mapping_table(1, 1000, 0, &d, 0);
    ad.rlen = ad.lbuf - 188;
    set_pid_ts(buf, 1000);
    d.read_index[1] = d.read_index[2] = d.fifo.write_index = 188;
    _writev = xwritev_last;
    did_write = 0;
    last_iov_len = -1;
    ddci_process_ts(&ad, &d);
    if (!did_write)
        LOG_AND_RETURN(1, "no writev called");
    if (last_iov_len != 188)
        LOG_AND_RETURN(1, "expected a single 188 byte packet last, got %d",
                       last_iov_len);
    if (last_iov[0] != 0x47 || PID_FROM_TS(last_iov) != 8191)
        LOG_AND_RETURN(1, "last packet is not a null packet (pid %d)",
                       PID_FROM_TS(last_iov));
    if ((last_iov[3] & 0x30) != 0x10)
        LOG_AND_RETURN(1, "null packet must carry payload only, got %02X",
                       last_iov[3]);
    free_fifo(&d.fifo);
    pmts.slot(0) = save;
    _writev = writev;
    channels.clear();
    ddci_devices[0] = nullptr;
    a[0] = nullptr;
    a[1] = nullptr;
    a[2] = nullptr;
    return 0;
}

int test_ddci_process_ts() {
    ddci_device_t d = {};
    uint8_t buf[188 * 10];
    uint8_t fifo[188 * 3];
    int i;
    adapter ad = {}, ad2 = {}, ad0 = {};
    memset(buf, 0, sizeof(buf));
    memset(fifo, 0, sizeof(fifo));
    d.id = 2;
    d.enabled = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    create_adapter(&ad0, 0);
    create_adapter(&ad, 1);
    create_adapter(&ad2, 2);
    ad.buf = buf;
    ad.lbuf = sizeof(buf);
    for (i = 0; i < ad.lbuf; i += 188) {
        buf[i] = 0x47;
        set_pid_ts(buf + i, 2121); // unmapped pid
    }

    SPMT *save = pmts[0];
    pmts.slot(0) = nullptr;
    add_pid_mapping_table(5, 1000, 0, &d, 0);
    add_pid_mapping_table(5, 2000, 0, &d, 0);
    int new_pid = add_pid_mapping_table(1, 1000, 0, &d, 0);
    int new_pid2 = add_pid_mapping_table(1, 2000, 0, &d, 0);
    ad.rlen = ad.lbuf - 188; // allow just 2 packets
    set_pid_ts(buf, 1000);
    set_pid_ts(buf + 2 * 188, 2000);
    // Prevents resetting read_index to write_index
    d.read_index[1] = d.read_index[2] = d.fifo.write_index = 188;

    set_pid_ts(fifo, new_pid); // first packet, expected 1000
    set_pid_ts(fifo + 188, new_pid2);
    set_pid_ts(fifo + 376, new_pid2);
    fifo_push(&d.fifo, fifo, sizeof(fifo));
    expected_pid = new_pid;
    _writev = xwritev;
    is_err = 0;
    did_write = 0;
    ddci_process_ts(&ad, &d);
    if (is_err)
        LOG_AND_RETURN(1, "is_err is set");
    if (!did_write)
        LOG_AND_RETURN(1, "no writev called");
    if (PID_FROM_TS(ad.buf) != 1000)
        LOG_AND_RETURN(1, "expected pid 1000 in the adapter buffer, got %d",
                       PID_FROM_TS(ad.buf));
    if (PID_FROM_TS(ad.buf + 2 * 188) != 2000)
        LOG_AND_RETURN(1, "expected pid 2000 in the adapter buffer, got %d",
                       PID_FROM_TS(ad.buf + 2 * 188));
    free_fifo(&d.fifo);
    pmts.slot(0) = save;
    _writev = writev;
    ddci_devices[0] = nullptr;
    a[0] = nullptr;
    a[1] = nullptr;
    a[2] = nullptr;
    return 0;
}
// The tuner PAT drops at the push: pid 0 maps to ddci 0,
// which reads as unmapped at the rewrite check.
int test_ddci_process_ts_drops_tuner_pat() {
    ddci_device_t d = {};
    uint8_t buf[188 * 2];
    adapter ad = {}, ad2 = {};
    memset(buf, 0, sizeof(buf));
    d.id = 2;
    d.enabled = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad, 1);
    create_adapter(&ad2, 2);
    ad.buf = buf;
    ad.lbuf = sizeof(buf);
    ad.rlen = sizeof(buf);
    buf[0] = 0x47;
    set_pid_ts(buf, 0);
    memset(buf + 4, 0xAA, 8);
    buf[188] = 0x47;
    set_pid_ts(buf + 188, 1000);
    add_pid_mapping_table(1, 0, 0, &d, 1);
    int ddci_pid = add_pid_mapping_table(1, 1000, 0, &d, 1);
    ASSERT(ddci_pid > 0, "stream pid mapped");
    SPMT *save = pmts[0];
    pmts.slot(0) = nullptr;
    pushed_pids.clear();
    _writev = cap_writev;
    ddci_process_ts(&ad, &d);
    _writev = writev;
    pmts.slot(0) = save;
    bool saw_stream = false, saw_tuner_pat = false;
    for (auto &pp : pushed_pids) {
        if (pp.pid == ddci_pid)
            saw_stream = true;
        if (pp.pid == 0 && pp.marker)
            saw_tuner_pat = true;
    }
    free_fifo(&d.fifo);
    ddci_devices[2] = nullptr;
    a[1] = nullptr;
    a[2] = nullptr;
    ASSERT(saw_stream, "mapped stream pid pushed");
    ASSERT(!saw_tuner_pat, "tuner PAT dropped at the push");
    return 0;
}

// #1565: the device generates its own SDT on pid 17, so the
// transponder SDT must drop at the tuner like the PAT does.
int find_ddci_pid(ddci_device_t *d, int pid);
int del_pmt_mapping_table(ddci_device_t *d, int ad, int pmt);
int test_ddci_process_ts_drops_transponder_sdt() {
    ddci_device_t d = {};
    uint8_t buf[188 * 2];
    adapter ad = {}, ad2 = {};
    memset(buf, 0, sizeof(buf));
    d.id = 2;
    d.enabled = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad, 1);
    create_adapter(&ad2, 2);
    ad.buf = buf;
    ad.lbuf = sizeof(buf);
    ad.rlen = sizeof(buf);
    buf[0] = 0x47;
    set_pid_ts(buf, 1000);
    memset(buf + 4, 0xAA, 8);
    buf[188] = 0x47;
    set_pid_ts(buf + 188, 17);
    memset(buf + 188 + 4, 0xAA, 8);
    int ddci_pid = add_pid_mapping_table(1, 1000, 0, &d, 1);
    ASSERT(ddci_pid > 0, "stream pid mapped");
    int sdt_ddci = add_pid_mapping_table(1, 17, 0, &d, 1);
    ASSERT(sdt_ddci == 0, "transponder SDT maps to ddci 0 like PAT");
    SPMT *save = pmts[0];
    pmts.slot(0) = nullptr;
    pushed_pids.clear();
    _writev = cap_writev;
    ddci_process_ts(&ad, &d);
    _writev = writev;
    pmts.slot(0) = save;
    bool saw_stream = false, saw_transponder_sdt = false;
    for (auto &pp : pushed_pids) {
        if (pp.pid == ddci_pid && pp.marker)
            saw_stream = true;
        if (pp.pid == 17 && pp.marker)
            saw_transponder_sdt = true;
    }
    free_fifo(&d.fifo);
    ddci_devices[2] = nullptr;
    a[1] = nullptr;
    a[2] = nullptr;
    ASSERT(saw_stream, "mapped stream pid pushed");
    ASSERT(!saw_transponder_sdt, "transponder SDT dropped at the push");
    ASSERT(PID_FROM_TS(buf + 188) == 17, "tuner keeps its SDT for clients");
    return 0;
}

// #1565: ddci pids 17/18 carry the generated SDT/EIT, so no
// collision remap may land on them.
int test_ddci_find_ddci_pid_skips_generated_psi() {
    ddci_device_t d = {};
    d.id = 2;
    for (int pid = 1; pid <= 16; pid++)
        add_pid_mapping_table(2, pid, 0, &d, 0);
    int remapped = find_ddci_pid(&d, 1);
    del_pmt_mapping_table(&d, 2, 0);
    ASSERT(remapped == 19, "remap skips reserved ddci pids 17 and 18");
    return 0;
}

// #1565 follow-up: NIT on two tuners must not collide with the
// generated SDT/EIT (tuner B used to land on 17, then 18).
int test_ddci_nit_two_tuners_skips_generated_psi() {
    ddci_device_t d = {};
    d.id = 2;
    int first = add_pid_mapping_table(1, 16, 0, &d, 0);
    int second = add_pid_mapping_table(2, 16, 1, &d, 0);
    int eit = add_pid_mapping_table(1, 18, 0, &d, 0);
    del_pmt_mapping_table(&d, 1, 0);
    del_pmt_mapping_table(&d, 2, 1);
    ASSERT(first == 16, "first tuner NIT keeps pid 16");
    ASSERT(second == 19, "second tuner NIT skips 17 and 18");
    ASSERT(eit == 0, "transponder EIT drops like PAT/SDT");
    return 0;
}
// The dump locks each device itself: calling it with d->mutex held
// must return (a hang here fails via the ctest timeout).
int test_dump_mapping_table_nested() {
    ddci_device_t d = {};
    d.id = 2;
    d.enabled = 1;
    d.max_channels = MAX_CHANNELS_ON_CI;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    add_pid_mapping_table(1, 1000, 0, &d, 0);
    {
        std::lock_guard<SMutex> lock(d.mutex);
        dump_mapping_table();
    }
    ddci_devices[2] = nullptr;
    ASSERT(d.mapping.size() == 1, "mapping intact after nested dump");
    return 0;
}
// Stop joins the push thread before closing its fd (surfcu-4):
// the stop lands promptly, closes the fd, and is idempotent.
int test_ddci_push_stop_joins_first() {
    ddci_device_t d = {};
    adapter ad2 = {};
    uint8_t pkt[188];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x47;
    d.id = 2;
    d.enabled = 1;
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    fifo_push(&d.push_backlog, pkt, sizeof(pkt));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for push fd");
    // Non-blocking like the loopback DVR: a blocking CBR quantum
    // could wedge the join if the runner stalls past the arm cap.
    int flags = fcntl(fds[1], F_GETFL, 0);
    ASSERT(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0, "nonblock push");
    ad2.fe = fds[1];
    ddci_push_start(&d);
    ddci_push_stop(&d);
    ddci_push_stop(&d); // idempotent: already joined
    int closed_fd = fds[1];
    close(fds[0]);
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    ASSERT(ad2.fe == -1, "push fd blanked after stop");
    ASSERT(fcntl(closed_fd, F_GETFD) < 0, "push fd closed after stop");
    ASSERT(!d.push_thread.joinable(), "push thread reaped");
    return 0;
}
// Loopback queues PSI+TS for the push thread: no writev, and no
// null tail (the FPGA-granularity tail is hardware-only, #1437).
int test_ddci_process_ts_loopback_queue() {
    ddci_device_t d = {};
    uint8_t buf[188 * 10];
    int i;
    adapter ad = {}, ad2 = {}, ad0 = {};
    memset(buf, 0, sizeof(buf));
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    create_adapter(&ad0, 0);
    create_adapter(&ad, 1);
    create_adapter(&ad2, 2);
    ad.buf = buf;
    ad.lbuf = sizeof(buf);
    for (i = 0; i < ad.lbuf; i += 188) {
        buf[i] = 0x47;
        set_pid_ts(buf + i, 2121); // unmapped pid
    }

    SPMT *save = pmts[0];
    pmts.slot(0) = nullptr;
    int new_pid = add_pid_mapping_table(1, 1000, 0, &d, 0);
    ad.rlen = ad.lbuf - 188;
    set_pid_ts(buf, 1000);
    d.read_index[1] = d.read_index[2] = d.fifo.write_index = 188;
    d.psi_changed = true; // force PAT/SDT on this tick
    auto save_enigma = opts.enigma;
    opts.enigma = 0; // keep the kick watchdog inert
    _writev = xwritev;
    is_err = 0;
    did_write = 0;
    ddci_process_ts(&ad, &d);
    opts.enigma = save_enigma;
    if (is_err)
        LOG_AND_RETURN(1, "is_err is set");
    if (did_write)
        LOG_AND_RETURN(1, "loopback must not writev");
    size_t used = fifo_used(&d.push_backlog);
    if (used < 188)
        LOG_AND_RETURN(1, "expected queued bytes, got %zu", used);
    void *head = nullptr;
    if (fifo_peek(&d.push_backlog, &head, 188, 0) != 188)
        LOG_AND_RETURN(1, "head peek got short read");
    if (PID_FROM_TS(reinterpret_cast<uint8_t *>(head)) != 0)
        LOG_AND_RETURN(1, "PSI (PAT pid 0) must lead the backlog");
    void *tail = nullptr;
    size_t got = fifo_peek(&d.push_backlog, &tail, 188, (size_t)(used - 188));
    if (got != 188)
        LOG_AND_RETURN(1, "tail peek got %zu bytes", got);
    auto *tail_ts = reinterpret_cast<uint8_t *>(tail);
    if (PID_FROM_TS(tail_ts) == 8191)
        LOG_AND_RETURN(1, "loopback queued a null tail");
    void *all = nullptr;
    if (fifo_peek(&d.push_backlog, &all, (size_t)used, 0) != (size_t)used)
        LOG_AND_RETURN(1, "backlog peek got short read");
    auto *bytes = reinterpret_cast<uint8_t *>(all);
    bool found = false;
    for (size_t off = 0; off < used; off++)
        if (bytes[off] == 0x47 && PID_FROM_TS(bytes + off) == new_pid) {
            found = true;
            break;
        }
    if (!found)
        LOG_AND_RETURN(1, "mapped pid %d missing from backlog", new_pid);
    free_fifo(&d.push_backlog);
    free_fifo(&d.fifo);
    pmts.slot(0) = save;
    _writev = writev;
    ddci_devices[0] = nullptr;
    a[0] = nullptr;
    a[1] = nullptr;
    a[2] = nullptr;
    return 0;
}
// Two tuners on one CI: stopping the first must not remove pid 0 from the CI
// adapter, or the next service never reaches the CAM. (#1217)
int test_psi_pids_survive_a_channel_change() {
    SPMT *pmt_a, *pmt_b;
    ddci_device_t d = {};
    ca_device_t ca0 = {};
    adapter ci = {}, ad_a = {}, ad_b = {};

    // earlier tests leave stack adapters and CA devices in the global arrays
    for (auto &slot : a)
        slot = nullptr;
    memset(ca_devices, 0, sizeof(ca_devices));
    channels.clear();

    create_adapter(&ci, 8);
    create_adapter(&ad_a, 2);
    create_adapter(&ad_b, 4);

    // as at runtime, post_tune() adds pid 0 as a default pid, so it outlives
    // the DDCI mappings (loopback only: hardware CI takes no defaults)
    auto saved_enigma = opts.enigma;
    opts.enigma = 1;
    ci.type = ADAPTER_CI;

    pmt_a = create_pmt(2, 600, 601, 602, 0x100, 0x100);
    pmt_b = create_pmt(4, 700, 701, 702, 0x100, 0x100);
    // create_pmt() derives the PMT pid from the PMT id, which is 0 here
    pmt_a->pid = 600;
    pmt_b->pid = 700;

    memset(&d.pmt, -1, sizeof(d.pmt));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    d.id = ci.id;
    d.enabled = 1;
    d.loopback = 1;
    d.max_channels = 2;
    ddci_devices[ci.id] = &d;
    post_tune(&ci);

    int ca_id = add_ca(&dvbca);
    add_caid_mask(ca_id, ci.id, 0x100, 0xFFFF);
    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    ca_devices[0] = &ca0;

    ASSERT(ddci_process_pmt(&ad_a, pmt_a, 0) == TABLES_RESULT_OK,
           "the first PMT should be registered");
    ASSERT(ddci_process_pmt(&ad_b, pmt_b, 0) == TABLES_RESULT_OK,
           "the second PMT should be registered");
    ASSERT(find_pid(d.id, 0) != NULL, "pid 0 should be on the CI adapter");

    // the first tuner goes away, the second keeps streaming
    ddci_del_pmt(&ad_a, pmt_a);

    SPid *p = find_pid(d.id, 0);
    ASSERT(p && p->flags != PID_STATE_DELETED,
           "pid 0 was lost with the first PMT, the CI adapter can no longer "
           "read the PAT it generates");
    ddci_del_pmt(&ad_b, pmt_b);
    del_ca(&dvbca);
    pmt_del(pmt_a->id);
    pmt_del(pmt_b->id);
    filters.destroy_all();
    channels.clear();
    a[2] = nullptr;
    a[4] = nullptr;
    a[8] = nullptr;
    opts.enigma = saved_enigma;
    return 0;
}

int test_create_pat() {
    ddci_device_t d = {};
    uint8_t psi[188];
    uint8_t packet[188];
    int pid = 4096;
    int pmt_id = pmt_add(0, 0x66, pid);
    int16_t cc;
    int psi_len;
    SFilter f;
    adapter ad = {};
    create_adapter(&ad, 0);

    d.id = 0;
    d.enabled = 1;
    d.max_channels = 1;
    SPMT *pmt = get_pmt(pmt_id);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;

    add_pid_mapping_table(9, pid, 0, &d, 0);
    int dpid = add_pid_mapping_table(0, pid, 0, &d, 0);
    f.flags = FILTER_CRC;
    f.id = 0;
    f.adapter = 0;
    d.pmt[0].id = pmt->id;
    psi_len = ddci_create_pat(&d, psi);
    cc = 1;
    buffer_to_ts(packet, 188, psi, psi_len, &cc, 0);
    int len = assemble_packet(&f, packet);
    if (!len)
        return 1;
    int new_sid = packet[17] * 256 + packet[18];
    int new_pid = packet[19] * 256 + packet[20];
    new_pid &= 0x1FFF;
    if (new_pid != dpid)
        LOG_AND_RETURN(1, "PAT pid %d != mapping table pid %d", new_pid, dpid);
    if (new_sid != pmt->sid)
        LOG_AND_RETURN(1, "PAT sid %d != pmt sid %d", new_sid, pmt->sid);
    return 0;
}

int test_create_sdt() {
    // Create an adapter
    adapter ad = {};
    create_adapter(&ad, 0);

    // Create a DDCI device
    ddci_device_t d = {};
    d.id = 0;
    d.enabled = 1;
    d.max_channels = 2;
    memset(&d.pmt, -1, sizeof(d.pmt));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;

    // Create two PMTs (SID 0x100 and 0x101)
    int pid1 = 4096;
    int pid2 = 4097;
    int sid1 = 0x100;
    int sid2 = 0x101;
    int pmt_id1 = pmt_add(ad.id, sid1, pid1);
    int pmt_id2 = pmt_add(ad.id, sid2, pid2);
    add_pid_mapping_table(ad.id, pid1, pmt_id1, &d, 0);
    add_pid_mapping_table(ad.id, pid2, pmt_id2, &d, 0);
    d.pmt[0].id = pmt_id1;
    d.pmt[1].id = pmt_id2;

    /*ASSERT(ddci_process_pmt(&ad, pmt1) == TABLES_RESULT_OK,
           "Adding PMT1 to DD");
    ASSERT(ddci_process_pmt(&ad, pmt2) == TABLES_RESULT_OK,
           "Adding PMT2 to DD");*/

    // Create the SDT
    uint8_t sdt[188];
    memset(&sdt, 0, sizeof(sdt));
    int sdt_len = ddci_create_sdt(&d, sdt);
    LOG("SDT length: %d", sdt_len);
    _hexdump("SDT", sdt, sdt_len);

    // Create the TS packet
    SFilter f;
    f.flags = FILTER_CRC;
    f.id = 0;
    f.adapter = 0;
    uint8_t packet[188];
    int16_t cc = 1;
    int ts_len = buffer_to_ts(packet, 188, sdt, sdt_len, &cc, 17);
    LOG("TS length: %d", ts_len);
    _hexdump("TS", packet, ts_len);
    int len = assemble_packet(&f, packet);
    LOG("Packet length %d", len);
    if (!len)
        return 1;

    // Check that the SDT contains two services with running status = 4 and
    // free CA mode = 1
    int sdt_sid1 = (packet[16] << 8) + packet[17];
    int sdt_running_status1 = packet[19] >> 5;
    int sdt_free_CA_mode1 = (packet[19] & (1 << 4)) > 0;
    ASSERT(sdt_sid1 == 0x100, "SDT SID 1 != 0x100");
    ASSERT(sdt_running_status1 == 4, "SDT SID 1 running_status != 4");
    ASSERT(sdt_free_CA_mode1 != 0, "SDT SID 1 free_CA_mode != 1");
    int sdt_sid2 = (packet[21] << 8) + packet[22];
    int sdt_running_status2 = packet[24] >> 5;
    int sdt_free_CA_mode2 = (packet[24] & (1 << 4)) > 0;
    ASSERT(sdt_sid2 == 0x101, "SDT SID 1 != 0x101");
    ASSERT(sdt_running_status2 == 4, "SDT SID 1 running_status != 4");
    ASSERT(sdt_free_CA_mode2 != 0, "SDT SID 1 free_CA_mode != 1");

    // do not leave the stack adapter behind for later tests
    a[0] = nullptr;
    return 0;
}

int test_create_sdt_with_real_data() {
    // PMTs with real SDT data (parsed from the transponder) must produce an
    // SDT carrying the real tsid/onid, per-service flags and a
    // service_descriptor (#1377: Conax CAM needs more than the minimal SDT)
    // Other tests also use adapter 2, but with different sids, and lookup
    // is by (adapter, sid), so process_sdt() matches the PMTs created here.
    adapter ad = {};
    create_adapter(&ad, 2);

    ddci_device_t d = {};
    d.id = 0;
    d.enabled = 1;
    d.max_channels = 2;
    memset(&d.pmt, -1, sizeof(d.pmt));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;

    int pid1 = 4096, pid2 = 4097, sid1 = 0x100, sid2 = 0x101;
    int pmt_id1 = pmt_add(ad.id, sid1, pid1);
    int pmt_id2 = pmt_add(ad.id, sid2, pid2);
    add_pid_mapping_table(ad.id, pid1, pmt_id1, &d, 0);
    add_pid_mapping_table(ad.id, pid2, pmt_id2, &d, 0);
    d.pmt[0].id = pmt_id1;
    d.pmt[1].id = pmt_id2;

    // Real SDT section as seen on the transponder: tsid 7900, onid 156
    uint8_t section[256];
    uint8_t *b = section;
    *b++ = 0x42;
    *b++ = 0xF0;
    *b++ = 0x00;
    uint8_t *section_start = b;
    copy16(b, 0, 7900);
    b += 2;
    *b++ = 0xC1;
    *b++ = 0x00;
    *b++ = 0x00;
    copy16(b, 0, 156);
    b += 2;
    *b++ = 0xFF;
    // service 1: EIT schedule+pf, running 4, CA 1
    const char *prov = "Pyur", *name1 = "RTL HD", *name2 = "Test SD";
    copy16(b, 0, sid1);
    b += 2;
    *b++ = 0x03;
    *b++ = (4 << 5) | (1 << 4);
    uint8_t *dlen = b++;
    *b++ = 0x48;
    uint8_t *sdlen = b++;
    *b++ = 0x19;
    *b++ = static_cast<uint8_t>(strlen(prov));
    memcpy(b, prov, strlen(prov));
    b += strlen(prov);
    *b++ = static_cast<uint8_t>(strlen(name1));
    memcpy(b, name1, strlen(name1));
    b += strlen(name1);
    *sdlen = static_cast<uint8_t>(b - sdlen - 1);
    *dlen = static_cast<uint8_t>(b - dlen - 1);
    // service 2: no EIT, running 4, CA 0
    copy16(b, 0, sid2);
    b += 2;
    *b++ = 0x00;
    *b++ = (4 << 5) | (0 << 4);
    dlen = b++;
    *b++ = 0x48;
    sdlen = b++;
    *b++ = 0x01;
    *b++ = static_cast<uint8_t>(strlen(prov));
    memcpy(b, prov, strlen(prov));
    b += strlen(prov);
    *b++ = static_cast<uint8_t>(strlen(name2));
    memcpy(b, name2, strlen(name2));
    b += strlen(name2);
    *sdlen = static_cast<uint8_t>(b - sdlen - 1);
    *dlen = static_cast<uint8_t>(b - dlen - 1);
    int section_length = static_cast<int>(b - section_start + 4);
    *(section_start - 2) |= static_cast<uint8_t>((section_length >> 8) & 0x0F);
    *(section_start - 1) = static_cast<uint8_t>(section_length & 0xFF);
    copy32(b, 0, crc_32(section, b - section));
    b += 4;

    section[5] &= 0xfe;
    process_sdt(0, section, static_cast<int>(b - section), &ad);
    ASSERT(!get_pmt(pmt_id1)->has_sdt, "next SDT updated the service");
    section[5] |= 1;
    ASSERT(process_sdt(0, section, static_cast<int>(b - section), &ad) == 0,
           "process_sdt failed");

    SPMT *pmt1 = get_pmt(pmt_id1);
    ASSERT(pmt1->has_sdt, "PMT1 has no SDT data");
    ASSERT(pmt1->sdt_service_type == 0x19, "PMT1 service_type != 0x19");
    ASSERT(pmt1->sdt_running_status == 4, "PMT1 running_status != 4");
    ASSERT(pmt1->sdt_ca_mode == 1, "PMT1 ca_mode != 1");
    ASSERT(pmt1->sdt_eit_schedule == 1 && pmt1->sdt_eit_pf == 1,
           "PMT1 EIT flags != 1");
    ASSERT(pmt1->sdt_tsid == 7900 && pmt1->sdt_onid == 156,
           "PMT1 tsid/onid != 7900/156");
    ASSERT(!strcmp(pmt1->name, "RTL HD"), "PMT1 name != RTL HD");

    // Generate the DDCI SDT
    uint8_t sdt[512];
    memset(sdt, 0, sizeof(sdt));
    int sdt_len = ddci_create_sdt(&d, sdt);
    // SDT version bumped, PAT version untouched: only SDT content changed
    ASSERT(d.sdt_ver == 1, "SDT version not bumped on new data");
    ASSERT(d.ver == 0, "PAT version bumped by SDT-only change");

    // tsid/onid
    ASSERT(((sdt[4] << 8) | sdt[5]) == 7900, "generated tsid != 7900");
    ASSERT(((sdt[9] << 8) | sdt[10]) == 156, "generated onid != 156");
    // service 1 at offset 12
    uint8_t *s = sdt + 12;
    ASSERT(((s[0] << 8) | s[1]) == sid1, "generated SID 1");
    ASSERT(s[2] == 0x03, "generated EIT flags 1 != 0x03");
    ASSERT((s[3] >> 5) == 4 && ((s[3] >> 4) & 1) == 1,
           "generated running/CA 1 != 4/1");
    int dl1 = ((s[3] & 0xF) << 8) | s[4];
    ASSERT(dl1 > 0 && s[5] == 0x48, "generated service_descriptor 1 missing");
    ASSERT(s[7] == 0x19, "generated service_type 1 != 0x19");
    // service 2
    s += 5 + dl1;
    ASSERT(((s[0] << 8) | s[1]) == sid2, "generated SID 2");
    ASSERT(s[2] == 0x00, "generated EIT flags 2 != 0x00");
    ASSERT((s[3] >> 5) == 4 && ((s[3] >> 4) & 1) == 0,
           "generated running/CA 2 != 4/0");
    int dl2 = ((s[3] & 0xF) << 8) | s[4];
    ASSERT(dl2 > 0 && s[5] == 0x48, "generated service_descriptor 2 missing");

    // section length and CRC must be valid
    int gen_len = ((sdt[2] & 0xF) << 8) | sdt[3];
    ASSERT(gen_len + 3 == sdt_len - 1, "generated section_length mismatch");
    uint8_t packet[188 * 4];
    int16_t cc = 1;
    int ts_len = buffer_to_ts(packet, sizeof(packet), sdt, sdt_len, &cc, 17);
    SFilter f{};
    f.flags = FILTER_CRC;
    int off = 0, asm_len = 0;
    while (off < ts_len) {
        asm_len = assemble_packet(&f, packet + off);
        off += 188;
    }
    ASSERT(asm_len > 0, "generated SDT CRC check failed");

    // second generation without changes keeps the version
    ddci_create_sdt(&d, sdt);
    ASSERT(d.sdt_ver == 1, "SDT version bumped without changes");

    // do not leave the stack adapter behind for later tests
    a[2] = nullptr;
    return 0;
}

int test_create_pmt() {
    ddci_device_t d = {};
    uint8_t psi[188];
    uint8_t packet[188];
    adapter ad = {};
    int16_t cc;
    int psi_len;
    SFilter *f = new SFilter();
    d.id = 0;
    d.enabled = 1;
    a[0] = nullptr;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    int pid = 1023;
    int capid = 0x100;
    int dpid = add_pid_mapping_table(0, pid, 0, &d, 0);
    int dcapid = add_pid_mapping_table(0, capid, 0, &d, 0);
    f->flags = FILTER_CRC;
    f->id = 0;
    f->adapter = 0;
    f->pid = pid;
    f->next_filter = -1;
    f->enabled = 1;
    filters.slot(0) = f;
    SPMT *pmt = create_pmt(0, 0x66, pid, 0x55, 0x100, 0x500);
    d.pmt[0].id = pmt->id; // set to pmt 1
    pmt->pid = pid - 1;
    pmt->version = 0;
    strcpy((char *)pmt->name, "TEST CHANNEL HD");
    ddci_pmt_t dp = {};
    dp.pcr_pid = 8191;
    ca_devices[0] = NULL;
    ca_devices[1] = NULL;

    psi_len = ddci_create_pmt(&d, pmt, psi, sizeof(psi), &dp);
    cc = 1;
    _hexdump("PACK: ", psi, psi_len);
    buffer_to_ts(packet, 188, psi, psi_len, &cc, 0x63);
    _hexdump("TS: ", packet, 188);
    int len = assemble_packet(f, packet);
    if (!len) {
        LOG("Assemble packet failed");
        return 1;
    }
    int new_pid = packet[30] * 256 + packet[31];
    int new_capid = packet[21] * 256 + packet[22];
    new_pid &= 0x1FFF;
    new_capid &= 0x1FFF;
    if (new_pid != dpid)
        LOG_AND_RETURN(1, "PMT stream pid %04X != mapping table pid %04X",
                       new_pid, dpid);
    if (new_capid != dcapid)
        LOG_AND_RETURN(1, "PMT PSI pid %04X != mapping table pid %04X",
                       new_capid, dcapid);

    // Verify stream PID descriptors
    int es_info_len = packet[38];
    ASSERT_EQUAL(es_info_len, 6, "es info length mismatch");
    int ca_descriptor_type = packet[39];
    ASSERT_EQUAL(ca_descriptor_type, 0x09, "descriptor type mismatch");
    int ca_descriptor_len = packet[40];
    ASSERT_EQUAL(ca_descriptor_len, 4, "descriptor length mismatch");
    int ca_descriptor_caid = packet[41] * 256 + packet[42];
    int ca_descriptor_capid = (packet[43] & 0x1F) * 256 + packet[44];
    ASSERT_EQUAL(ca_descriptor_caid, 0x0B00, "descriptor CA system mismatch");
    ASSERT_EQUAL(ca_descriptor_capid, 0x0573, "descriptor CA PID mismatch");

    SPMT *new_pmt = get_pmt(pmt_add(0, 200, 200));
    ad.id = 0;
    ad.enabled = 1;
    a[0] = &ad;
    ad.pids[0].pid = pid;
    ad.pids[0].flags = 1;

    ad.active_pmts = 1;
    ad.active_pmt[0] = pmt->id;

    process_pmt(0, psi + 1, psi_len, new_pmt);
    delete filters[0];
    filters.slot(0) = nullptr;
    ASSERT_EQUAL(
        pmt->stream_pids.size(), new_pmt->stream_pids.size(),
        "Number of streampids does not matches between generated PMT and "
        "read PMT");
    ASSERT_EQUAL(pmt->caids, new_pmt->caids,
                 "Number of caids does not matches "
                 "between generated PMT and read PMT");

    a[0] = nullptr;
    return 0;
}

// The rebuilt PMT must emit mapped DDCI pids in the stream-level CA
// descriptors too, never the raw source ECM pids.
// Provider PMT with a stream and an ECM on pid 17: both drop at the
// push, so the generated PMT skips them (never pid 0) with PCR null.
int test_ddci_create_pmt_skips_dropped_pids() {
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {}, a0 = {};

    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    SPMT *pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    pmt_add_stream_pid(pmt0, 17, 2, false, true);
    pmt_add_caid(pmt0, 0x200, 17, NULL, 0);
    pmt0->pcr_pid = 17;
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d0;

    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    memset(ca_devices, 0, sizeof(ca_devices));
    ca_devices[0] = &ca0;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);

    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK, "slot expected");
    ASSERT(d0.pmt[0].pcr_pid == 0x1FFF, "dropped PCR reads null, not PAT pid");
    ASSERT(section_pcr_pid(&d0, pmt0) == 0x1FFF, "section PCR must be null");

    uint8_t psi[1500];
    int psi_len = ddci_create_pmt(&d0, pmt0, psi, sizeof(psi), &d0.pmt[0]);
    ASSERT(psi_len > 0, "ddci_create_pmt failed");

    uint8_t *b = psi + 1; // section start
    int pi_len = ((b[10] & 0xF) << 8) | b[11];
    uint8_t *es = b + 12 + pi_len;
    uint8_t *end = psi + psi_len - 4; // before the CRC
    int prog_ca = 0, es_count = 0;
    for (uint8_t *dd = b + 12; dd + 2 <= es && dd + 2 + dd[1] <= es;
         dd += 2 + dd[1]) {
        if (dd[0] == 0x09 && dd[1] >= 4) {
            int capid = ((dd[4] & 0x1F) << 8) | dd[5];
            ASSERT(capid != 0, "program ECM must not be pid 0");
            prog_ca++;
        }
    }
    while (es + 5 <= end) {
        int es_pid = ((es[1] & 0x1F) << 8) | es[2];
        ASSERT(es_pid != 0, "stream pid must not be pid 0");
        es_count++;
        int es_len = ((es[3] & 0xF) << 8) | es[4];
        es += 5 + es_len;
    }
    ASSERT(prog_ca == pmt0->caids - 1, "exactly the dropped ECM skipped");
    ASSERT(es_count == 2, "dropped stream skipped, the rest kept");
    ddci_devices[0] = NULL;
    a[8] = nullptr;
    a[0] = nullptr;
    return 0;
}

int test_create_pmt_maps_es_ecm_pids() {
    ddci_device_t d = {};
    uint8_t psi[512];
    d.id = 0;
    d.enabled = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    a[0] = nullptr;
    // free, not just NULL: earlier tests never released their PMTs
    pmts.destroy_all();
    ca_devices[0] = NULL;
    ca_devices[1] = NULL;

    SPMT *pmt = create_pmt(0, 0x66, 1023, 0x55, 0x100, 0x500);
    // occupy ddci pid 0x0573 from another adapter so the ECM pid remaps
    add_pid_mapping_table(1, 0x0573, 99, &d, 0);
    int mapped = add_pid_mapping_table(0, 0x0573, pmt->id, &d, 0);
    ASSERT(mapped >= 0 && mapped != 0x0573, "ECM pid should be remapped");

    ddci_pmt_t dp = {};
    dp.pcr_pid = 8191;
    int psi_len = ddci_create_pmt(&d, pmt, psi, sizeof(psi), &dp);
    ASSERT(psi_len > 0, "ddci_create_pmt failed");

    uint8_t *b = psi + 1; // section start
    int pi_len = ((b[10] & 0xF) << 8) | b[11];
    uint8_t *es = b + 12 + pi_len;
    uint8_t *end = psi + psi_len - 4; // before the CRC
    int found = 0;
    while (es + 5 <= end) {
        int es_len = ((es[3] & 0xF) << 8) | es[4];
        uint8_t *dd = es + 5;
        uint8_t *dd_end = dd + es_len;
        while (dd + 2 <= dd_end && dd + 2 + dd[1] <= dd_end) {
            if (dd[0] == 0x09 && dd[1] >= 4) {
                int capid = ((dd[4] & 0x1F) << 8) | dd[5];
                ASSERT(capid == mapped, "ES ECM pid should be mapped");
                found++;
            }
            dd += 2 + dd[1];
        }
        es = dd_end;
    }
    ASSERT(found == 1, "expected one ES CA descriptor");
    pmts.destroy_all();
    return 0;
}

// Hands a CAT section to the DDCI as the CAT of filter 0's adapter.
static int ddci_feed_cat(const uint8_t *b, int len, ddci_device_t *d) {
    SFilter *f = get_filter(0);
    SCat cat;
    store_cat(cat, b, len);
    return ddci_process_cat(d, f ? f->adapter : 0, cat);
}

int test_process_cat() {
    // Copied from Wireshark, PID 1 from 10934V @ 0.8W
    uint8_t cat[] = {0x01, 0xb0, 0x21, 0xff, 0xff, 0xc5, 0x00, 0x00, 0x09,
                     0x04, 0x0b, 0x00, 0xe0, 0x30, 0x09, 0x04, 0x09, 0x3e,
                     0xe0, 0xc1, 0x09, 0x04, 0x09, 0x40, 0xe0, 0xc2, 0x09,
                     0x04, 0x18, 0x8a, 0xe0, 0x31, 0xd9, 0x66, 0x34, 0x3b};

    // Fixtures
    ddci_device_t d = {};
    d.id = 0;
    d.enabled = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    SFilter *f = new SFilter();
    f->flags = FILTER_CRC;
    f->id = 0;
    f->adapter = 0;
    f->pid = 1234;
    f->next_filter = -1;
    f->enabled = 1;
    filters.slot(0) = f;

    // Process the CAT
    ddci_feed_cat(cat, sizeof(cat) / sizeof(uint8_t), &d);

    // Check that each PID was mapped to the adapter
    ASSERT(get_pid_mapping_allddci(0, 48) != -1, "EMM PID 48 not mapped");
    ASSERT(get_pid_mapping_allddci(0, 193) != -1, "EMM PID 48 not mapped");
    ASSERT(get_pid_mapping_allddci(0, 194) != -1, "EMM PID 48 not mapped");
    ASSERT(get_pid_mapping_allddci(0, 49) != -1, "EMM PID 48 not mapped");

    // The CAT-listed EMMs are also tracked for the update sweep.
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 48)) > 0, "EMM PID 48 not tracked");
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 193)) > 0, "EMM PID 193 not tracked");
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 194)) > 0, "EMM PID 194 not tracked");
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 49)) > 0, "EMM PID 49 not tracked");

    // Reset fixtures
    delete filters[0];
    filters.slot(0) = nullptr;

    return 0;
}

// A CAT claiming EMMs on a fixed table pid (here 16, taken by NIT)
// is broken SI: the CAT still processes, only the claim is moot.
int test_process_cat_fixed_pid_emm_ignored() {
    uint8_t cat[] = {0x01, 0xb0, 0x21, 0xff, 0xff, 0xc5, 0x00, 0x00, 0x09,
                     0x04, 0x0b, 0x00, 0xe0, 0x10, 0x09, 0x04, 0x09, 0x3e,
                     0xe0, 0xc1, 0x09, 0x04, 0x09, 0x40, 0xe0, 0xc2, 0x09,
                     0x04, 0x18, 0x8a, 0xe0, 0x31, 0xd9, 0x66, 0x34, 0x3b};

    ddci_device_t d = {};
    d.id = 0;
    d.enabled = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    add_pid_mapping_table(0, 16, 0, &d, 1);
    SFilter *f = new SFilter();
    f->flags = FILTER_CRC;
    f->id = 0;
    f->adapter = 0;
    f->pid = 1234;
    f->next_filter = -1;
    f->enabled = 1;
    filters.slot(0) = f;

    ddci_feed_cat(cat, sizeof(cat) / sizeof(uint8_t), &d);

    ASSERT(get_pid_mapping_allddci(0, 193) != -1,
           "normal EMM still mapped past a fixed-pid claim");
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 193)) > 0, "EMM PID 193 tracked");
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 16)) == 0,
           "fixed table pid not EMM-tracked");

    delete filters[0];
    filters.slot(0) = nullptr;
    ddci_devices[0] = NULL;

    return 0;
}

// A CAT claiming EMMs on generated SDT/EIT pids is broken SI like a
// fixed-table claim: the CAT processes, only the claims are moot.
int test_process_cat_generated_pid_emm_ignored() {
    uint8_t cat[] = {0x01, 0xb0, 0x21, 0xff, 0xff, 0xc5, 0x00, 0x00, 0x09,
                     0x04, 0x0b, 0x00, 0xe0, 0x11, 0x09, 0x04, 0x09, 0x3e,
                     0xe0, 0xc1, 0x09, 0x04, 0x09, 0x40, 0xe0, 0xc2, 0x09,
                     0x04, 0x18, 0x8a, 0xe0, 0x12, 0xd9, 0x66, 0x34, 0x3b};

    ddci_device_t d = {};
    d.id = 0;
    d.enabled = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    SFilter *f = new SFilter();
    f->flags = FILTER_CRC;
    f->id = 0;
    f->adapter = 0;
    f->pid = 1234;
    f->next_filter = -1;
    f->enabled = 1;
    filters.slot(0) = f;

    ddci_feed_cat(cat, sizeof(cat) / sizeof(uint8_t), &d);

    ASSERT(get_pid_mapping_allddci(0, 193) != -1,
           "normal EMM still mapped past a generated-pid claim");
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 193)) > 0, "EMM PID 193 tracked");
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 17)) == 0,
           "generated SDT pid not EMM-tracked");
    ASSERT(d.emm_pids.count(MAKE_KEY(0, 18)) == 0,
           "generated EIT pid not EMM-tracked");
    ASSERT(get_pid_mapping_allddci(0, 17) == -1, "no mapping for EMM on 17");
    ASSERT(get_pid_mapping_allddci(0, 18) == -1, "no mapping for EMM on 18");

    delete filters[0];
    filters.slot(0) = nullptr;
    ddci_devices[0] = NULL;

    return 0;
}

// A PMT registered on the CI before its transponder SDT was parsed must pick
// up the service name once it is known. (#1217)
int test_ci_pmt_name_is_refreshed() {
    SPMT *src, *ci_pmt;
    ddci_device_t d = {};
    ca_device_t ca0 = {};
    adapter ci = {}, ad = {};
    uint8_t buf[4096];
    int i;

    // earlier tests leave stack adapters and CA devices in the global arrays
    for (auto &slot : a)
        slot = nullptr;
    memset(ca_devices, 0, sizeof(ca_devices));
    channels.clear();

    create_adapter(&ci, 8);
    create_adapter(&ad, 2);

    // a sid no other test in this binary uses: they leave their PMTs in
    // pmts[] and get_all_pmt_for_sid() returns the first match
    src = create_pmt(2, 1601, 601, 602, 0x100, 0x100);
    src->pid = 600;

    memset(&d.pmt, -1, sizeof(d.pmt));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    d.id = ci.id;
    d.enabled = 1;
    d.max_channels = 2;
    ddci_devices[ci.id] = &d;

    int ca_id = add_ca(&dvbca);
    add_caid_mask(ca_id, ci.id, 0x100, 0xFFFF);
    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    ca_devices[0] = &ca0;

    ASSERT(ddci_process_pmt(&ad, src, 0) == TABLES_RESULT_OK,
           "the PMT should be registered");

    // the PMT the CI adapter parses back from the generated PAT: same sid,
    // its own pid, and no name yet
    ci_pmt = create_pmt(ci.id, 1601, 611, 612, 0x100, 0x100);
    ci_pmt->pid = 800;
    ci_pmt->name[0] = 0;
    ASSERT(get_all_pmt_for_sid(ci.id, 1601) == ci_pmt,
           "the CI-side PMT should be found by its sid");

    // each channel has its own 100 ms clock and getTick() is only a
    // few ms into a test run, so age them by hand
    for (i = 0; i < d.max_channels; i++)
        d.pmt[i].last_pmt = getTick() - 1000;
    ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(ci_pmt->name[0] == 0,
           "the CI-side PMT should stay unnamed while the source is unnamed");

    // the transponder SDT arrives and names the source service
    safe_strncpy(src->name, "beIN SPORTS 1");
    safe_strncpy(src->provider, "Digital Platform");

    for (i = 0; i < d.max_channels; i++)
        d.pmt[i].last_pmt = getTick() - 1000;
    ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(!strcmp(ci_pmt->name, "beIN SPORTS 1"),
           "the CI-side PMT should take the name of the source service");
    ASSERT(!strcmp(ci_pmt->provider, "Digital Platform"),
           "the CI-side PMT should take the provider as well");

    ddci_del_pmt(&ad, src);
    del_ca(&dvbca);
    pmt_del(src->id);
    pmt_del(ci_pmt->id);
    filters.destroy_all();
    return 0;
}

// A tick emits only the processed adapter's channels, each on its own
// 100 ms clock: the PMT tables stay same-thread reads, needing no lock.
int test_ddci_add_psi_per_channel_pmt() {
    ddci_device_t d = {};
    ca_device_t ca0 = {};
    adapter adA = {}, adB = {}, ci = {};
    uint8_t buf[4096];
    int i, ia = -1, ib = -1;

    for (auto &slot : a)
        slot = nullptr;
    memset(ca_devices, 0, sizeof(ca_devices));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    channels.clear();

    create_adapter(&adA, 2);
    create_adapter(&adB, 3);
    create_adapter(&ci, 8);

    SPMT *pmtA = create_pmt(2, 1701, 701, 702, 0x100, 0x100);
    SPMT *pmtB = create_pmt(3, 1702, 711, 712, 0x100, 0x100);

    memset(&d.pmt, -1, sizeof(d.pmt));
    d.id = ci.id;
    d.enabled = 1;
    d.max_channels = 2;
    ddci_devices[ci.id] = &d;

    int ca_id = add_ca(&dvbca);
    add_caid_mask(ca_id, ci.id, 0x100, 0xFFFF);
    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    ca_devices[0] = &ca0;

    ASSERT(ddci_process_pmt(&adA, pmtA, 0) == TABLES_RESULT_OK,
           "adapter A program should register");
    ASSERT(ddci_process_pmt(&adB, pmtB, 0) == TABLES_RESULT_OK,
           "adapter B program should register");
    for (i = 0; i < d.max_channels; i++) {
        if (d.pmt[i].id == pmtA->id)
            ia = i;
        if (d.pmt[i].id == pmtB->id)
            ib = i;
    }
    ASSERT(ia >= 0 && ib >= 0 && ia != ib, "both programs should slot");

    // The per-channel continuity counter only advances when its PMT
    // section is actually emitted.
    d.pmt[ia].cc = 5;
    d.pmt[ib].cc = 7;
    d.pmt[ia].last_pmt = d.pmt[ib].last_pmt = getTick() - 1000;
    ddci_add_psi(&d, buf, sizeof(buf), &adA);
    ASSERT(d.pmt[ia].cc == 6 && d.pmt[ib].cc == 7,
           "A tick emits only the processed adapter's PMT");

    ddci_add_psi(&d, buf, sizeof(buf), &adA);
    ASSERT(d.pmt[ia].cc == 6,
           "an immediate re-tick is held back by the channel's own clock");

    ddci_add_psi(&d, buf, sizeof(buf), &adB);
    ASSERT(d.pmt[ia].cc == 6 && d.pmt[ib].cc == 8,
           "A's emission does not delay B's own clock");

    ddci_del_pmt(&adA, pmtA);
    ddci_del_pmt(&adB, pmtB);
    del_ca(&dvbca);
    pmt_del(pmtA->id);
    pmt_del(pmtB->id);
    filters.destroy_all();
    return 0;
}

// True when a TS buffer carries a packet on pid
static bool has_pid(const uint8_t *buf, int len, int pid) {
    for (int i = 0; i + DVB_FRAME <= len; i += DVB_FRAME)
        if (buf[i] == 0x47 && PID_FROM_TS(buf + i) == pid)
            return true;
    return false;
}

// A channel joining or leaving sends the PAT on the next write instead of
// waiting for the 500 ms PAT timer, so the CAM sees the change at once.
int test_channel_change_sends_pat_immediately() {
    SPMT *pmt0, *pmt1;
    ddci_device_t d = {};
    ca_device_t ca0 = {};
    adapter ci = {}, ad = {};
    uint8_t buf[8192];

    for (auto &slot : a)
        slot = nullptr;
    memset(ca_devices, 0, sizeof(ca_devices));
    channels.clear();
    create_adapter(&ci, 8);
    create_adapter(&ad, 2);
    pmt0 = create_pmt(2, 1801, 801, 802, 0x100, 0x100);
    pmt1 = create_pmt(2, 1802, 803, 804, 0x100, 0x100);

    memset(&d.pmt, -1, sizeof(d.pmt));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    d.id = ci.id;
    d.enabled = 1;
    d.max_channels = 2;
    ddci_devices[ci.id] = &d;
    int ca_id = add_ca(&dvbca);
    add_caid_mask(ca_id, ci.id, 0x100, 0xFFFF);
    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    ca_devices[0] = &ca0;

    // Regression proof: the has_pid() == true asserts (PAT 0, SDT 17) fail
    // without the change; the negative ones guard against over-sending.
    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "PMT 0 should be registered");
    ddci_add_psi(&d, buf, sizeof(buf), &ad);

    // all timers are fresh: a plain write carries no PAT/SDT
    int len = ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(!has_pid(buf, len, 0), "no PAT expected while the timer runs");
    ASSERT(!has_pid(buf, len, 17), "no SDT expected while the timer runs");

    // a joining channel sends PAT and SDT at once
    ASSERT(ddci_process_pmt(&ad, pmt1, 0) == TABLES_RESULT_OK,
           "PMT 1 should be registered");
    len = ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(has_pid(buf, len, 0), "PAT expected right after a join");
    ASSERT(has_pid(buf, len, 17), "SDT expected right after a join");
    len = ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(!has_pid(buf, len, 0), "the immediate PAT is sent only once");

    // a re-send of a registered PMT is not a channel change
    ASSERT(ddci_process_pmt(&ad, pmt1, 1) == TABLES_RESULT_OK,
           "re-send of PMT 1 should succeed");
    len = ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(!has_pid(buf, len, 0), "a re-send must not force a PAT");

    // a leaving channel sends PAT and SDT at once
    ddci_del_pmt(&ad, pmt0);
    len = ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(has_pid(buf, len, 0), "PAT expected right after a leave");
    ASSERT(has_pid(buf, len, 17), "SDT expected right after a leave");

    // a write too short for the PAT keeps the pending change for the next
    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "PMT 0 should register again");
    len = ddci_add_psi(&d, buf, DVB_FRAME - 1, &ad);
    ASSERT(len <= 0, "nothing fits in a short buffer");
    len = ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(has_pid(buf, len, 0), "PAT expected after a short write");

    // a leave through the no-mapping sweep also sends PAT at once
    int pid0 = pmt0->pid;
    pmt0->pid = 7777; // no mapping for this pid
    ddci_del_pmt(&ad, pmt0);
    pmt0->pid = pid0;
    del_pmt_mapping_table(&d, ad.id, pmt0->id);
    len = ddci_add_psi(&d, buf, sizeof(buf), &ad);
    ASSERT(has_pid(buf, len, 0), "PAT expected after a no-mapping leave");

    ddci_del_pmt(&ad, pmt1);
    del_ca(&dvbca);
    pmt_del(pmt0->id);
    pmt_del(pmt1->id);
    filters.destroy_all();
    channels.clear();
    ddci_devices[ci.id] = NULL;
    ca_devices[0] = NULL;
    a[2] = nullptr;
    a[8] = nullptr;
    return 0;
}

// A candidate DDCI that is already full must retry later, not burn the SID:
// filling dd0 then adding another PMT for it returns RETRY.
int test_ddci_full_device_retries() {
    SPMT *pmt0, *pmt1;
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {};

    // Adapters of previous tests lived on their stacks
    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 8);
    pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    pmt1 = create_pmt(8, 700, 701, 702, 0x100, 0x100);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    memset(ca_devices, 0, sizeof(ca_devices));
    ddci_devices[0] = &d0;
    Sddci_channel *c0 = &channels[pmt0->sid];
    c0->sid = pmt0->sid;
    c0->locked = 1;
    c0->ddci[c0->ddcis++].ddci = 0;
    Sddci_channel *c1 = &channels[pmt1->sid];
    c1->sid = pmt1->sid;
    c1->locked = 1;
    c1->ddci[c1->ddcis++].ddci = 0;

    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);
    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    ca_devices[0] = &ca0;

    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "first PMT must take the only slot");
    ASSERT(ddci_process_pmt(&ad, pmt1, 0) == TABLES_RESULT_ERROR_RETRY,
           "second PMT for a full device must retry, not burn the SID");

    del_ca(&dvbca);
    return 0;
}

// A PMT matching a ready DDCI must proceed while another DDCI is still
// initializing; only PMTs with no ready match wait for it.
int test_initializing_ddci_does_not_block_others() {
    SPMT *pmt_dd0, *pmt_dd1, *pmt_both, *pmt_nomatch;
    ddci_device_t d0 = {}, d1 = {};
    ca_device_t ca0 = {}, ca1 = {};
    adapter ad = {}, a0 = {}, a1 = {};

    for (auto &slot : a)
        slot = nullptr;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    memset(ca_devices, 0, sizeof(ca_devices));
    channels.clear();

    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);

    pmt_dd0 = create_pmt(8, 810, 811, 812, 0x100, 0x100);
    pmt_dd1 = create_pmt(8, 820, 821, 822, 0x500, 0x500);
    pmt_both = create_pmt(8, 840, 841, 842, 0x100, 0x500);
    pmt_nomatch = create_pmt(8, 830, 831, 832, 0x600, 0x600);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    memset(&d1.pmt, -1, sizeof(d1.pmt));
    d0.id = 0;
    d1.id = 1;
    d0.enabled = d1.enabled = 1;
    d0.max_channels = d1.max_channels = 2;
    ddci_devices[0] = &d0;
    ddci_devices[1] = &d1;

    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);
    add_caid_mask(dvbca_id, 1, 0x500, 0xFFFF);
    ca0.id = 0;
    ca1.id = 1;
    ca0.enabled = ca1.enabled = 1;
    ca_devices[0] = &ca0;
    ca_devices[1] = &ca1;

    // initializing DDCI first, ready match second
    ca0.state = CA_STATE_ACTIVE;
    ca1.state = CA_STATE_INITIALIZED;
    ASSERT(ddci_process_pmt(&ad, pmt_dd1, 0) == TABLES_RESULT_OK,
           "PMT matching the ready DDCI must not wait for DDCI 0");
    ASSERT(channels[pmt_dd1->sid].ddcis == 1,
           "initializing DDCI must be excluded from candidates");
    ASSERT(d1.channels == 1 && d0.channels == 0,
           "PMT must run on the ready DDCI 1");
    ASSERT(ddci_process_pmt(&ad, pmt_both, 0) == TABLES_RESULT_OK,
           "dual-CAID PMT must proceed on the ready DDCI");
    ASSERT(ddci_process_pmt(&ad, pmt_dd0, 0) == TABLES_RESULT_ERROR_RETRY,
           "PMT matching only the initializing DDCI must retry");
    ddci_del_pmt(&ad, pmt_dd1);
    ddci_del_pmt(&ad, pmt_both);
    ASSERT(d0.channels == 0 && d1.channels == 0,
           "expected 0 running channels after delete");
    channels.clear();

    // ready match first, initializing DDCI second
    ca0.state = CA_STATE_INITIALIZED;
    ca1.state = CA_STATE_ACTIVE;
    ASSERT(ddci_process_pmt(&ad, pmt_dd0, 0) == TABLES_RESULT_OK,
           "PMT matching the ready DDCI must not wait for DDCI 1");
    ASSERT(channels[pmt_dd0->sid].ddcis == 1,
           "initializing DDCI must be excluded from candidates");
    ASSERT(d0.channels == 1 && d1.channels == 0,
           "PMT must run on the ready DDCI 0");
    ASSERT(ddci_process_pmt(&ad, pmt_nomatch, 0) == TABLES_RESULT_ERROR_RETRY,
           "PMT with no ready match must retry while a DDCI initializes");
    ddci_del_pmt(&ad, pmt_dd0);
    ASSERT(d0.channels == 0 && d1.channels == 0,
           "expected 0 running channels after delete");
    channels.clear();

    ca1.state = CA_STATE_INITIALIZED;
    ASSERT(ddci_process_pmt(&ad, pmt_nomatch, 0) == TABLES_RESULT_ERROR_NORETRY,
           "PMT with no match must not retry once all DDCIs are ready");
    channels.clear();

    // full ready DDCI + initializing DDCI: the dual PMT retries, then uses
    // the late DDCI once ready instead of starving on stale candidates.
    d0.max_channels = d1.max_channels = 1;
    ca0.state = CA_STATE_INITIALIZED;
    ca1.state = CA_STATE_ACTIVE;
    ASSERT(ddci_process_pmt(&ad, pmt_dd0, 0) == TABLES_RESULT_OK,
           "setup: fill the only slot of DDCI 0");
    ASSERT(ddci_process_pmt(&ad, pmt_both, 0) == TABLES_RESULT_ERROR_RETRY,
           "dual PMT must retry while its only ready match is full");
    ca1.state = CA_STATE_INITIALIZED;
    ASSERT(ddci_process_pmt(&ad, pmt_both, 0) == TABLES_RESULT_OK,
           "dual PMT must move to the late-ready DDCI");
    ASSERT(channels[pmt_both->sid].ddcis == 2,
           "rebuilt candidates must include the late-ready DDCI");
    ASSERT(d1.channels == 1, "dual PMT must run on DDCI 1");
    ddci_del_pmt(&ad, pmt_both);
    ddci_del_pmt(&ad, pmt_dd0);
    ASSERT(d0.channels == 0 && d1.channels == 0,
           "expected 0 running channels after delete");

    del_ca(&dvbca);
    pmt_del(pmt_dd0->id);
    pmt_del(pmt_dd1->id);
    pmt_del(pmt_both->id);
    pmt_del(pmt_nomatch->id);
    channels.clear();
    filters.destroy_all();
    ddci_devices[0] = ddci_devices[1] = NULL;
    ca_devices[0] = ca_devices[1] = NULL;
    a[0] = nullptr;
    a[1] = nullptr;
    a[8] = nullptr;
    return 0;
}

// New channels go to the least used DDCI (#1216), the first on a tie;
// a configured but initializing DDCI no longer holds them back.
int test_ddci_least_used_device() {
    SPMT *pmt[5];
    ddci_device_t d0 = {}, d1 = {};
    ca_device_t ca0 = {}, ca1 = {};
    adapter ad = {}, a0 = {}, a1 = {};

    for (auto &slot : a)
        slot = nullptr;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    memset(ca_devices, 0, sizeof(ca_devices));
    channels.clear();
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    for (int i = 0; i < 5; i++)
        pmt[i] = create_pmt(8, 900 + 10 * i, 901 + 10 * i, 902 + 10 * i, 0x100,
                            0x100);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    memset(&d1.pmt, -1, sizeof(d1.pmt));
    d0.id = 0;
    d1.id = 1;
    d0.enabled = d1.enabled = 1;
    d0.max_channels = d1.max_channels = 3;
    ddci_devices[0] = &d0;
    ddci_devices[1] = &d1;

    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);
    add_caid_mask(dvbca_id, 1, 0x100, 0xFFFF);
    ca0.id = 0;
    ca1.id = 1;
    ca0.enabled = ca1.enabled = 1;
    ca0.state = ca1.state = CA_STATE_INITIALIZED;
    ca_devices[0] = &ca0;
    ca_devices[1] = &ca1;

    ASSERT(ddci_process_pmt(&ad, pmt[0], 0) == TABLES_RESULT_OK, "first");
    ASSERT(d0.channels == 1 && d1.channels == 0, "first goes to DDCI 0");
    ASSERT(ddci_process_pmt(&ad, pmt[1], 0) == TABLES_RESULT_OK, "second");
    ASSERT(d0.channels == 1 && d1.channels == 1,
           "second goes to the idle DDCI 1, not the first fit");
    ASSERT(ddci_process_pmt(&ad, pmt[2], 0) == TABLES_RESULT_OK, "third");
    ASSERT(d0.channels == 2 && d1.channels == 1,
           "a tie keeps the configured order");
    ddci_del_pmt(&ad, pmt[0]);
    ddci_del_pmt(&ad, pmt[2]);
    ASSERT(ddci_process_pmt(&ad, pmt[3], 0) == TABLES_RESULT_OK, "fourth");
    ASSERT(d0.channels == 1 && d1.channels == 1,
           "after leaves the emptier DDCI 0 is used again");

    // A channel listed for both DDCIs while DDCI 0 initializes runs on
    // DDCI 1 instead of waiting, even though DDCI 0 is emptier.
    ddci_del_pmt(&ad, pmt[3]);
    Sddci_channel *c = &channels[pmt[4]->sid];
    c->sid = pmt[4]->sid;
    c->locked = 1;
    c->ddci[c->ddcis++].ddci = 0;
    c->ddci[c->ddcis++].ddci = 1;
    ca0.state = CA_STATE_ACTIVE;
    ASSERT(ddci_process_pmt(&ad, pmt[4], 0) == TABLES_RESULT_OK,
           "the ready DDCI takes it");
    ASSERT(d0.channels == 0 && d1.channels == 2, "it runs on DDCI 1");
    ddci_del_pmt(&ad, pmt[4]);
    ddci_del_pmt(&ad, pmt[1]);

    del_ca(&dvbca);
    for (auto *p : pmt)
        pmt_del(p->id);
    channels.clear();
    filters.destroy_all();
    ddci_devices[0] = ddci_devices[1] = NULL;
    ca_devices[0] = ca_devices[1] = NULL;
    a[0] = nullptr;
    a[1] = nullptr;
    a[8] = nullptr;
    return 0;
}

// Copied from Wireshark, PID 1 from 10934V @ 0.8W: EMM pids 48, 193, 194, 49
static uint8_t emm_cat[] = {
    0x01, 0xb0, 0x21, 0xff, 0xff, 0xc5, 0x00, 0x00, 0x09, 0x04, 0x0b, 0x00,
    0xe0, 0x30, 0x09, 0x04, 0x09, 0x3e, 0xe0, 0xc1, 0x09, 0x04, 0x09, 0x40,
    0xe0, 0xc2, 0x09, 0x04, 0x18, 0x8a, 0xe0, 0x31, 0xd9, 0x66, 0x34, 0x3b};

// One DDCI device for CAID 0x100 with two channels, and the CAT filter.
static void emm_fixture(ddci_device_t *d, ca_device_t *ca, SFilter *f) {
    memset(ddci_devices, 0, sizeof(ddci_devices));
    memset(&d->pmt, -1, sizeof(d->pmt));
    d->id = 0;
    d->enabled = 1;
    d->max_channels = 2;
    ddci_devices[0] = d;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);
    // The CAM also takes emm_cat's CAIDs, so their EMMs reach it.
    for (int caid : {0x0B00, 0x093E, 0x0940, 0x188A})
        add_caid_mask(dvbca_id, 0, caid, 0xFFFF);
    ca->id = 0;
    ca->enabled = 1;
    ca->state = CA_STATE_INITIALIZED;
    ca_devices[0] = ca;
    f->flags = FILTER_CRC;
    f->id = 0;
    f->pid = 1;
    f->next_filter = -1;
    f->enabled = 1;
    filters.slot(0) = f;
}

static void emm_fixture_reset() {
    delete filters[0];
    filters.slot(0) = nullptr;
    ca_devices[0] = NULL;
    ddci_devices[0] = NULL;
    a.fill(nullptr); // the tests' adapters lived on their stack
}

// emm_cat at version 3, with its 188A EMM moved from pid 49 to 50.
static void bump_emm_cat(uint8_t *cat) {
    memcpy(cat, emm_cat, sizeof(emm_cat));
    cat[5] = 0xc7;
    cat[31] = 0x32;
}

// True when ddci_add_psi wrote a TS packet on pid 1.
static bool psi_has_cat(ddci_device_t *d, adapter *ad) {
    static uint8_t ts[188 * 64];
    int len = ddci_add_psi(d, ts, sizeof(ts), ad);
    for (int i = 0; i + 188 <= len; i += 188)
        if (PID_FROM_TS(ts + i) == 1)
            return true;
    return false;
}

// Only CAIDs the CAM handles reach it, in a CAT generated on their ddpids.
int test_ddci_cat_only_cam_caids() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    emm_fixture(&d, &ca, f);
    int ica = add_ca(&dvbca); // the CAM now takes only 0100 and 188A
    add_caid_mask(ica, 0, 0x100, 0xFFFF);
    add_caid_mask(ica, 0, 0x188A, 0xFFFF);

    SPMT *p1 = create_pmt(1, 4000, 4001, 4002, 0x100, 0x100);
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "p1");
    ASSERT(!psi_has_cat(&d, &a1), "no CAT before the owner's arrives");
    uint8_t empty[16];
    ASSERT_EQUAL(ddci_create_cat(&d, empty), 13, "an empty CAT is header+CRC");
    f->adapter = 1;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT(get_pid_mapping_allddci(1, 49) != -1, "188A EMM pid 49 mapped");
    for (int pid : {48, 193, 194})
        ASSERT_EQUAL(get_pid_mapping_allddci(1, pid), -1,
                     "EMMs of CAIDs the CAM lacks stay off the DDCI");
    const std::vector<uint8_t> want = {0x09, 0x04, 0x18, 0x8a, 0xe0, 0x31};
    ASSERT(d.cat_desc == want, "only the 188A descriptor goes to the CAM");

    uint8_t b[64];
    int n = ddci_create_cat(&d, b);
    ASSERT_EQUAL(n, 1 + 8 + 6 + 4, "pointer, header, descriptor, CRC");
    ASSERT_EQUAL(b[1], 1, "CAT table id");
    ASSERT_EQUAL(((b[2] & 0x0F) << 8) | b[3], 5 + 6 + 4, "section length");
    ASSERT_EQUAL((b[6] >> 1) & 0x1F, d.cat_ver, "generated version");
    ASSERT(!memcmp(b + 9, want.data(), want.size()), "descriptor copied");
    uint32_t crc = static_cast<uint32_t>(b[n - 4] << 24 | b[n - 3] << 16 |
                                         b[n - 2] << 8 | b[n - 1]);
    ASSERT(crc == crc_32(b + 1, n - 5), "CRC covers the section");
    ASSERT(psi_has_cat(&d, &a1) && !d.cat_changed, "CAT sent on pid 1");

    ddci_del_pmt(&a1, p1);
    ASSERT(d.mapping.empty(), "nothing left mapped");
    ASSERT(!d.has_cat_owner && !d.cat_processed && d.cat_desc.empty(),
           "the idle device keeps no CAT state");
    emm_fixture_reset();
    return 0;
}

// A new CAT version swaps the EMM pids; a stream pid it drops stays mapped.
int test_ddci_cat_version_change() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    emm_fixture(&d, &ca, f);

    // pid 48 is also an elementary stream of p1
    SPMT *p1 = create_pmt(1, 4100, 48, 4102, 0x100, 0x100);
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "p1");
    f->adapter = 1;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    int ver = d.cat_ver;
    ASSERT(get_pid_mapping_allddci(1, 49) != -1, "EMM pid 49 mapped");
    d.cat_changed = false;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT(d.cat_ver == ver && !d.cat_changed, "a repeat changes nothing");

    uint8_t cat[sizeof(emm_cat)];
    bump_emm_cat(cat);
    cat[13] = 0x33; // the 0B00 EMM leaves pid 48 too
    cat[5] &= 0xfe;
    ddci_feed_cat(cat, sizeof(cat), &d);
    ASSERT(d.cat_ver == ver && !d.cat_changed &&
               get_pid_mapping_allddci(1, 49) != -1 &&
               get_pid_mapping_allddci(1, 50) == -1,
           "next CAT changed the CAM's EMM mappings");
    cat[5] |= 1;
    ddci_feed_cat(cat, sizeof(cat), &d);
    ASSERT_EQUAL(get_pid_mapping_allddci(1, 49), -1, "old EMM pid 49 gone");
    ASSERT(get_pid_mapping_allddci(1, 50) != -1, "new EMM pid 50 mapped");
    ASSERT(d.emm_pids.count(MAKE_KEY(1, 50)) &&
               !d.emm_pids.count(MAKE_KEY(1, 49)),
           "EMM tracking follows the CAT");
    ASSERT(get_pid_mapping_allddci(1, 48) != -1, "stream pid 48 kept");
    ASSERT(!d.emm_pids.count(MAKE_KEY(1, 48)), "48 is no longer an EMM");
    ASSERT(d.cat_ver == ((ver + 1) & 0x1F) && d.cat_changed,
           "the generated CAT bumps its version");

    ddci_del_pmt(&a1, p1);
    ASSERT(d.mapping.empty(), "nothing left mapped");
    emm_fixture_reset();
    return 0;
}

// An EMM pid taken on the DDCI moves to a free ddpid, written in the CAT.
int test_ddci_cat_emm_pid_remapped() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {}, a2 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    create_adapter(&a2, 2);
    emm_fixture(&d, &ca, f);

    SPMT *p1 = create_pmt(1, 4200, 4201, 4202, 0x100, 0x100);
    SPMT *p2 = create_pmt(2, 4300, 49, 4302, 0x100, 0x100);
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "p1");
    ASSERT_EQUAL(ddci_process_pmt(&a2, p2, 0), TABLES_RESULT_OK, "p2");
    int dpid = -1;
    ASSERT(get_pid_mapping_allddci(2, 49, &dpid) == 0 && dpid == 49,
           "ad 2's stream holds ddpid 49");
    f->adapter = 1;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT(get_pid_mapping_allddci(1, 49, &dpid) == 0 && dpid != 49,
           "the owner's EMM pid 49 moves");
    ASSERT(get_pid_mapping_allddci(1, 48) != -1, "the other EMMs still map");
    ASSERT_EQUAL((int)d.cat_desc.size(), 4 * 6, "all four descriptors kept");
    const uint8_t *x = d.cat_desc.data() + 18; // the 188A descriptor
    ASSERT(x[2] == 0x18 && x[3] == 0x8a, "188A descriptor last");
    ASSERT_EQUAL((x[4] & 0x1F) << 8 | x[5], dpid, "CAT points at the ddpid");

    ddci_del_pmt(&a2, p2);
    ddci_del_pmt(&a1, p1);
    ASSERT(d.mapping.empty(), "nothing left mapped");
    emm_fixture_reset();
    return 0;
}

// Descriptors past the 1024-byte CAT section limit are dropped, unmapped.
int test_ddci_cat_section_limit() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    emm_fixture(&d, &ca, f);

    // Five 257-byte 0B00 descriptors on EMM pids 300..304: only three fit.
    std::vector<uint8_t> cat = {0x01, 0, 0, 0xff, 0xff, 0xc1, 0, 0};
    for (int pid = 300; pid < 305; pid++) {
        cat.insert(cat.end(), {0x09, 0xff, 0x0b, 0x00,
                               static_cast<uint8_t>(0xe0 | (pid >> 8)),
                               static_cast<uint8_t>(pid & 0xff)});
        cat.insert(cat.end(), 0xff - 4, 0x55);
    }
    cat.insert(cat.end(), 4, 0); // CRC, not checked here
    int cat_len = static_cast<int>(cat.size()) - 3;
    cat[1] = static_cast<uint8_t>(0xb0 | (cat_len >> 8));
    cat[2] = static_cast<uint8_t>(cat_len & 0xff);

    SPMT *p1 = create_pmt(1, 4500, 4501, 4502, 0x100, 0x100);
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "p1");
    f->adapter = 1;
    ddci_feed_cat(cat.data(), static_cast<int>(cat.size()), &d);
    ASSERT_EQUAL((int)d.cat_desc.size(), 3 * 257, "three descriptors fit");
    for (int pid : {300, 301, 302})
        ASSERT(get_pid_mapping_allddci(1, pid) != -1, "kept EMM mapped");
    for (int pid : {303, 304})
        ASSERT_EQUAL(get_pid_mapping_allddci(1, pid), -1,
                     "a dropped descriptor's EMM stays off the DDCI");
    uint8_t b[1500];
    int n = ddci_create_cat(&d, b);
    ASSERT(((b[2] & 0x0F) << 8 | b[3]) <= 1021 && n <= 1025,
           "the section stays within 1024 bytes");

    ddci_del_pmt(&a1, p1);
    ASSERT(d.mapping.empty(), "nothing left mapped");
    emm_fixture_reset();
    return 0;
}

// A dropped EMM pid streamed outside slot 0 is released with its stream.
int test_ddci_cat_dropped_emm_no_leak() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    emm_fixture(&d, &ca, f);

    SPMT *p1 = create_pmt(1, 4600, 4601, 4602, 0x100, 0x100);
    SPMT *p1b = create_pmt(1, 4700, 49, 4702, 0x100, 0x100);
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "p1");
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1b, 0), TABLES_RESULT_OK, "p1b");
    ASSERT_EQUAL(d.pmt[1].id, p1b->id, "p1b holds slot 1");
    f->adapter = 1;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ddci_del_pmt(&a1, p1);
    ASSERT(d.pmt[0].id == -1 && d.cat_owner == 1, "slot 0 empty, ad 1 owns");

    uint8_t cat[sizeof(emm_cat)];
    memcpy(cat, emm_cat, sizeof(cat));
    cat[5] = 0xc7; // version 3, still listing pid 49
    ddci_feed_cat(cat, sizeof(cat), &d);
    bump_emm_cat(cat);
    cat[5] = 0xc9; // version 4: pid 49 leaves for 50
    ddci_feed_cat(cat, sizeof(cat), &d);
    ASSERT(get_pid_mapping_allddci(1, 49) != -1, "p1b still streams pid 49");

    ddci_del_pmt(&a1, p1b);
    ASSERT_EQUAL(get_pid_mapping_allddci(1, 49), -1,
                 "pid 49 goes with its last stream");
    ASSERT(d.mapping.empty(), "nothing left mapped");
    emm_fixture_reset();
    return 0;
}

// The CAT reaches the DDCI only from an adapter whose pid 1 it maps.
int test_ddci_cat_op_needs_pid1() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    emm_fixture(&d, &ca, f);

    ASSERT_EQUAL(store_cat(a0.cat, emm_cat, sizeof(emm_cat)), 1, "a0 CAT");
    ddci_cat(&a0);
    ASSERT(!d.cat_processed, "an adapter without DDCI PMTs fed the CAM");

    SPMT *p1 = create_pmt(1, 4500, 4501, 4502, 0x100, 0x100);
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "p1");
    ASSERT_EQUAL(a1.cat_users.load(), 1, "pid 1 mapped, a1 needs its CAT");
    ASSERT_EQUAL(a0.cat_users.load(), 0, "a0 does not need its CAT");
    ASSERT_EQUAL(store_cat(a1.cat, emm_cat, sizeof(emm_cat)), 1, "a1 CAT");
    ddci_cat(&a1);
    ASSERT(d.cat_processed, "the owner's CAT did not reach the DDCI");
    ASSERT(get_pid_mapping_allddci(1, 49) != -1, "EMM pid 49 not mapped");
    ASSERT_EQUAL(get_pid_mapping_allddci(0, 49), -1, "a0 got an EMM pid");

    ddci_del_pmt(&a1, p1);
    ASSERT_EQUAL(a1.cat_users.load(), 0, "pid 1 released, CAT not needed");
    emm_fixture_reset();
    return 0;
}

// With -disable_cat nothing from the CAT reaches the CAM.
int test_ddci_cat_disabled() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    emm_fixture(&d, &ca, f);
    d.disable_cat = 1;

    SPMT *p1 = create_pmt(1, 4400, 4401, 4402, 0x100, 0x100);
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "p1");
    f->adapter = 1;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT(!d.cat_processed && d.emm_pids.empty(), "CAT not processed");
    ASSERT_EQUAL(get_pid_mapping_allddci(1, 49), -1, "no EMM pid mapped");
    ASSERT(!psi_has_cat(&d, &a1), "no CAT sent");
    ASSERT(d.mapping.count(MAKE_KEY(1, 1)), "PID 1 is still owned");
    ASSERT_EQUAL(a1.cat_users.load(), 0, "no CAT filter with -disable_cat");

    ddci_del_pmt(&a1, p1);
    emm_fixture_reset();
    return 0;
}

// The CAT owner's EMM pids must leave with their adapter even when another
// adapter holds slot 0, and promote the surviving adapter to own CAT/TDT.
int test_emm_pids_leave_with_their_adapter() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {}, a2 = {}, a3 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    create_adapter(&a2, 2);
    create_adapter(&a3, 3);
    emm_fixture(&d, &ca, f);
    SPMT *pa = create_pmt(1, 2100, 2101, 2102, 0x100, 0x100);
    SPMT *pb = create_pmt(2, 2200, 2201, 2202, 0x100, 0x100);
    SPMT *pc = create_pmt(3, 2300, 2301, 2302, 0x100, 0x100);

    // Adapter 2 claims slot 0 and CAT ownership; adapter 1 joins slot 1.
    ASSERT(ddci_process_pmt(&a2, pb, 0) == TABLES_RESULT_OK, "PMT b on DDCI");
    ASSERT(ddci_process_pmt(&a1, pa, 0) == TABLES_RESULT_OK, "PMT a on DDCI");
    ASSERT(d.has_cat_owner && d.cat_owner == 2, "adapter 2 owns CAT");
    f->adapter = 2;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT(get_pid_mapping_allddci(2, 48) != -1, "EMM pid mapped for ad 2");

    // Adapter 2 leaves: its EMMs go and adapter 1 is promoted to CAT owner.
    ddci_del_pmt(&a2, pb);
    ASSERT(get_pid_mapping_allddci(2, 48) == -1,
           "adapter 2 is gone, so are its EMM pids");
    ASSERT(d.emm_pids.empty(), "no EMM pid tracked");
    ASSERT(d.has_cat_owner && d.cat_owner == 1, "adapter 1 promoted to owner");

    // Adapter 3 takes slot 0 while adapter 1 (slot 1) owns CAT and EMMs.
    ASSERT(ddci_process_pmt(&a3, pc, 0) == TABLES_RESULT_OK, "PMT c on DDCI");
    ASSERT(d.pmt[0].id == pc->id, "adapter 3 holds slot 0");
    f->adapter = 1;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT(get_pid_mapping_allddci(1, 48) != -1,
           "adapter 1's CAT takes the EMM pids while slot 0 is adapter 3");

    // Adapter 1 leaves: its EMMs leave too and adapter 3 is promoted.
    ddci_del_pmt(&a1, pa);
    ASSERT(get_pid_mapping_allddci(1, 48) == -1,
           "adapter 1 is gone, so are its EMM pids");
    ASSERT(d.has_cat_owner && d.cat_owner == 3, "adapter 3 promoted to owner");
    f->adapter = 3;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT(get_pid_mapping_allddci(3, 48) != -1,
           "the promoted owner's CAT maps EMM pids again");
    ddci_del_pmt(&a3, pc);
    ASSERT(d.mapping.empty(), "nothing left mapped");
    ASSERT(!d.has_cat_owner, "owner cleared when idle");
    emm_fixture_reset();
    return 0;
}

// An adapter that still has a PMT keeps its EMM pids.
int test_emm_pids_stay_while_their_adapter_has_a_pmt() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    emm_fixture(&d, &ca, f);
    SPMT *pa = create_pmt(1, 2400, 2401, 2402, 0x100, 0x100);
    SPMT *pb = create_pmt(1, 2500, 2501, 2502, 0x100, 0x100);

    ASSERT(ddci_process_pmt(&a1, pa, 0) == TABLES_RESULT_OK, "PMT a on DDCI");
    ASSERT(ddci_process_pmt(&a1, pb, 0) == TABLES_RESULT_OK, "PMT b on DDCI");
    f->adapter = 1;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ddci_del_pmt(&a1, pa);
    ASSERT(get_pid_mapping_allddci(1, 48) != -1,
           "PMT b still runs on adapter 1");
    ASSERT(d.emm_pids.count(MAKE_KEY(1, 48)) > 0, "EMM pid 48 tracked");
    ddci_del_pmt(&a1, pb);
    ASSERT(d.mapping.empty(), "nothing left mapped");
    ASSERT(d.emm_pids.empty(), "no EMM pid tracked");
    emm_fixture_reset();
    return 0;
}

// CAPMT lists the PMT's own pids verbatim: shadows already carry
// ddci pids, so mappings must not rewrite them a second time.
int test_capmt_lists_pmt_pids() {
    ddci_device_t d0 = {};
    adapter ad = {}, a0 = {};
    for (int i = 0; i < MAX_ADAPTERS; i++)
        a[static_cast<size_t>(i)] = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 2;
    ddci_devices[0] = &d0;
    SPMT *pmt = create_pmt(8, 600, 601, 602, 0x100, 0x100);

    add_pid_mapping_table(9, 601, 999, &d0, 0);
    add_pid_mapping_table(9, 256, 999, &d0, 0);
    ASSERT(add_pid_mapping_table(8, 601, pmt->id, &d0, 0) == 602,
           "video collides up");
    ASSERT(add_pid_mapping_table(8, 602, pmt->id, &d0, 0) == 603,
           "audio collides up");
    ASSERT(add_pid_mapping_table(8, 256, pmt->id, &d0, 0) == 257,
           "ECM collides up");
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.pmt[0].id = pmt->id;

    uint8_t out[1024];
    int n = CAPMT_add_PMT(out, sizeof(out), pmt, CA_PMT_CMD_ID_OK_DESCRAMBLING,
                          0, 0);
    ASSERT(n == 24, "two entries of 12 bytes");
    ASSERT(out[0] == 2, "video type first");
    ASSERT(((out[1] << 8) | out[2]) == 601, "video pid verbatim");
    int l1 = (out[3] << 8) | out[4];
    ASSERT(out[5] == CA_PMT_CMD_ID_OK_DESCRAMBLING, "cmd id");
    ASSERT(out[6] == 0x09, "CA descriptor tag");
    ASSERT(((out[10] << 8) | out[11]) == 0x100, "ECM pid verbatim");
    int o2 = 5 + l1;
    ASSERT(out[o2] == 6, "audio type second");
    ASSERT(((out[o2 + 1] << 8) | out[o2 + 2]) == 602, "audio pid verbatim");

    ddci_devices[0] = nullptr;
    a[0] = nullptr;
    a[8] = nullptr;
    return 0;
}

int test_dvbca_ci_adapter_no_routing() {
    SPMT *pmt0;
    adapter ad = {};
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    for (int i = 0; i < MAX_ADAPTERS; i++) {
        a[static_cast<size_t>(i)] = nullptr;
        ca_devices[i] = nullptr;
    }
    create_adapter(&ad, 8);
    pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    dev.id = 8;
    dev.fd = -1;
    dev.state = CA_STATE_INITIALIZED;
    dev.linked_adapter = 7;
    dev.max_ca_pmt = 1;
    dev.capmt[0].pmt_id = PMT_INVALID;
    for (int &id : dev.capmt[0].other_id)
        id = PMT_INVALID;
    ca_devices[8] = &dev;
    // Same slot 0 the global dvbca_id points at in tests.
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 8, 0x100, 0xFFFF);
    opts.enigma = 1;

    // CI adapters drive their own stack without moving the tsmux link.
    ad.type = ADAPTER_CI;
    // rc 1 proves send attempted: an empty table cannot decline, and
    // the failure is only the missing CA session in the fixture.
    ASSERT(dvbca.ca_add_pmt(&ad, pmt0, 0) == 1, "CI add reaches send");
    ASSERT(dev.linked_adapter == 7, "CI adapter does not steal the link");

    // Live adapters still route the CI to their tuner.
    ad.type = ADAPTER_DVB;
    ASSERT(dvbca.ca_add_pmt(&ad, pmt0, 0) == 1, "live add reaches send");
    ASSERT(dev.linked_adapter == 8, "live adapter moves the link");

    opts.enigma = 0;
    del_ca(&dvbca);
    ca_devices[8] = nullptr;
    a[8] = nullptr;
    return 0;
}

extern void set_disable(int i, bool v);

#ifndef DISABLE_LINUXDVB
int test_ddci_pick_free_slot() {
    adapter ad = {};
    for (int i = 0; i < MAX_ADAPTERS; i++) {
        a[static_cast<size_t>(i)] = nullptr;
        set_disable(i, 0);
    }
    ASSERT(ddci_pick_free_slot() == 0, "empty table picks slot 0");
    create_adapter(&ad, 0);
    ad.type = ADAPTER_DVB;
    ASSERT(ddci_pick_free_slot() == 1, "occupied slot 0 skipped");
    set_disable(1, 1);
    ASSERT(ddci_pick_free_slot() == 2, "disabled slot 1 skipped");
    ad.type = 0;
    ASSERT(ddci_pick_free_slot() == 0, "typeless adapter reads free");

    ad.type = ADAPTER_DVB;
    for (int i = 1; i < MAX_ADAPTERS; i++)
        set_disable(i, 1);
    ASSERT(ddci_pick_free_slot() == -1, "no free slot picks nothing");
    for (int i = 1; i < MAX_ADAPTERS; i++)
        set_disable(i, 0);

    a[0] = nullptr;
    set_disable(1, 0);
    return 0;
}
#endif

int test_ddci_push_queue_order() {
    ddci_device_t d = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    uint8_t psi[188], ts1[188], ts2[188];
    memset(psi, 0, sizeof(psi));
    memset(ts1, 0xAA, sizeof(ts1));
    memset(ts2, 0xBB, sizeof(ts2));
    psi[0] = ts1[0] = ts2[0] = 0x47;
    set_pid_ts(psi, 0);
    set_pid_ts(ts1, 1000);
    set_pid_ts(ts2, 2000);
    struct iovec io[2] = {{ts1, sizeof(ts1)}, {ts2, sizeof(ts2)}};
    ASSERT(ddci_push_queue(&d, psi, sizeof(psi), io, 2) == 564, "queues all");
    ASSERT(bl_have(&d) == 564, "backlog holds the queued bytes");
    // PSI rides first even though the TS arrived in the same call.
    uint8_t out[564];
    void *p = nullptr;
    size_t first = fifo_peek(&d.push_backlog, &p, sizeof(out), 0);
    ASSERT(first == sizeof(out), "single-segment peek");
    memcpy(out, p, first);
    ASSERT(PID_FROM_TS(out) == 0, "psi first");
    ASSERT(PID_FROM_TS(out + 188) == 1000, "ts order kept");
    ASSERT(PID_FROM_TS(out + 376) == 2000, "ts order kept");
    free_fifo(&d.push_backlog);
    // A full ring drops newest, oldest survive and drops count up.
    create_fifo(&d.push_backlog, 376);
    ASSERT(ddci_push_queue(&d, psi, sizeof(psi), io, 2) == 376,
           "overfill queues only what fits");
    ASSERT(bl_have(&d) == 376, "ring keeps the oldest bytes");
    ASSERT(d.push_dropped == 188, "overflow counted");
    ASSERT(d.shed_bytes.load() == 0, "backpressure is not a shed");
    first = fifo_peek(&d.push_backlog, &p, sizeof(out), 0);
    ASSERT(first == 376, "single head segment");
    memcpy(out, p, first);
    ASSERT(PID_FROM_TS(out) == 0, "oldest kept first");
    ASSERT(PID_FROM_TS(out + 188) == 1000, "oldest kept in order");
    ASSERT(ddci_push_queue(&d, psi, sizeof(psi), io, 2) == 0,
           "full ring queues nothing");
    ASSERT(d.push_dropped == 752, "drops accumulate");
    ASSERT(d.shed_bytes.load() == 0, "backpressure is not a shed");
    ASSERT(bl_have(&d) == 376, "queued bytes untouched");
    free_fifo(&d.push_backlog);
    return 0;
}

int test_ddci_push_thread_roundtrip() {
    ddci_device_t d = {};
    adapter ad2 = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe as mock dvr");
    // The loopback DVR fd is non-blocking; the mock must be too,
    // or the CBR null top-up would wedge the thread on a full pipe.
    int flags = fcntl(fds[1], F_GETFL, 0);
    ASSERT(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0, "nonblock push");
    ad2.fe = fds[1];
    ddci_push_start(&d);
    // Frame-aligned like production PSI+TS; the pacer only emits
    // whole packets, so a ragged tail would stay queued by design.
    uint8_t msg[5 * 188];
    for (size_t i = 0; i < sizeof(msg); i++)
        msg[i] = (uint8_t)(i * 31 + 7);
    struct iovec io[1] = {{msg, sizeof(msg)}};
    size_t queued = ddci_push_queue(&d, nullptr, 0, io, 1);
    struct pollfd pfd = {fds[0], POLLIN, 0};
    int ready = poll(&pfd, 1, 5000);
    // Capture the drain before the stop: the join sheds the backlog,
    // so a post-stop backlog read would pass vacuously (skeptic-1).
    int drained = 0;
    for (int t = 0; t < 100 && !drained; t++) {
        drained = (bl_have(&d) == 0);
        if (!drained)
            usleep(1000);
    }
    // Join before asserting: a live thread must never see teardown.
    ddci_push_stop(&d);
    ASSERT(queued == sizeof(msg), "queued");
    ASSERT(ready > 0, "thread writes promptly");
    ASSERT(drained, "backlog drained");
    uint8_t got[sizeof(msg)];
    ASSERT(bl_read_exact(fds[0], got, sizeof(got)) == sizeof(got),
           "pipe yields queued bytes");
    ASSERT(memcmp(got, msg, sizeof(msg)) == 0, "round trip intact");
    ASSERT(d.shed_bytes.load() == 0, "clean drain sheds nothing");
    ASSERT(d.push_dropped == 0, "clean drain drops nothing");
    ASSERT(!d.push_running.load(), "loop exited");
    ASSERT(!d.push_thread.joinable(), "thread joined");
    ddci_push_stop(&d);
    close(fds[0]);
    close(fds[1]);
    ad2.fe = -1;
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    return 0;
}

// Pacer test packet: sync byte, non-null pid, and a sequence number
// the grid check uses to filter filler and verify order and loss.
static void bl_make_seq(uint8_t *pkt, int seq) {
    std::fill(pkt, pkt + 188, 0xA5);
    pkt[0] = 0x47;
    set_pid_ts(pkt, 0x100 + (seq % 0x100));
    pkt[4] = static_cast<uint8_t>(seq >> 24);
    pkt[5] = static_cast<uint8_t>(seq >> 16);
    pkt[6] = static_cast<uint8_t>(seq >> 8);
    pkt[7] = static_cast<uint8_t>(seq);
}

// Verifies the TS grid over the complete packets and collects the
// real sequence numbers in wire order; the tail holds stop raggedness.
static int bl_check_grid(const uint8_t *out, size_t len, std::vector<int> &seqs,
                         size_t &tail) {
    tail = len % 188; // the join can land mid-packet: up to 187B
    size_t body = len - tail;
    // The tail starts packet-aligned too, so it must still sync.
    if (tail > 0 && out[body] != 0x47)
        return 1;
    for (size_t off = 0; off < body; off += 188) {
        if (out[off] != 0x47)
            return 1;
        if (PID_FROM_TS(out + off) != 0x1FFF)
            seqs.push_back((out[off + 4] << 24) | (out[off + 5] << 16) |
                           (out[off + 6] << 8) | out[off + 7]);
    }
    return 0;
}

// Reads whatever the push thread emits until the backlog drains or
// the budget runs out; the caller stops the thread and checks the grid.
static void bl_read_until_drained(ddci_device_t *d, int rfd,
                                  std::vector<uint8_t> &out, int budget_ms) {
    uint8_t tmp[16384];
    struct pollfd pfd = {rfd, POLLIN, 0};
    int waited = 0;
    while (bl_have(d) > 0 && waited < budget_ms) {
        if (poll(&pfd, 1, 10) > 0) {
            ssize_t r = read(rfd, tmp, sizeof(tmp));
            if (r > 0)
                out.insert(out.end(), tmp, tmp + r);
        }
        waited += 10;
    }
}

// Reads the pipe remainder after the stop; the ring tail and the last
// filler sit unread in the kernel until this drain collects them.
static void bl_read_remainder(int rfd, std::vector<uint8_t> &out) {
    uint8_t tmp[16384];
    struct pollfd pfd = {rfd, POLLIN, 0};
    // Bounded: an undisarming pacer refills forever, so cap the
    // sink at ~3MB and let the caller's assert fail instead of hang.
    for (int n = 0; n < 200 && poll(&pfd, 1, 100) > 0; n++) {
        ssize_t r = read(rfd, tmp, sizeof(tmp));
        if (r <= 0)
            break;
        out.insert(out.end(), tmp, tmp + r);
    }
}

// Fill a non-blocking pipe until the kernel refuses; returns bytes held.
static size_t bl_fill_pipe(int wfd) {
    uint8_t fill[4096];
    memset(fill, 0xCC, sizeof(fill));
    size_t total = 0;
    ssize_t w;
    while ((w = write(wfd, fill, sizeof(fill))) > 0)
        total += (size_t)w;
    if (errno != EAGAIN)
        LOG_AND_RETURN(0, "pipe fill ended with %d, not EAGAIN", errno);
    return total;
}

int test_ddci_push_eagain_retries() {
    ddci_device_t d = {};
    adapter ad2 = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe as mock dvr");
    int flags = fcntl(fds[1], F_GETFL, 0);
    ASSERT(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0, "nonblock push");
    ad2.fe = fds[1];
    // One slot like the stb dvr: EAGAIN arrives fast, a read clears it.
    // At least 4096: the kernel rounds up to page size (16K/64K ARM64).
#ifdef F_SETPIPE_SZ
    ASSERT(fcntl(fds[1], F_SETPIPE_SZ, 4096) >= 4096, "one-slot pipe");
#endif
    size_t held = bl_fill_pipe(fds[1]);
    ASSERT(held >= 4096, "pipe holds filler");
    ddci_push_start(&d);
    uint8_t msg[5 * 188];
    for (size_t i = 0; i < sizeof(msg); i++)
        msg[i] = (uint8_t)(i * 31 + 7);
    struct iovec io[1] = {{msg, sizeof(msg)}};
    size_t queued = ddci_push_queue(&d, nullptr, 0, io, 1);
    // Full device: the thread retries until a read drains it.
    // Drain it whole: a half-freed slot still reads full.
    size_t drained = 0;
    uint8_t drain[4096];
    while (drained < held) {
        ssize_t r = read(fds[0], drain, sizeof(drain));
        if (r <= 0)
            break;
        drained += (size_t)r;
    }
    int t = 0;
    while (bl_have(&d) > 0 && t++ < 500)
        usleep(10000);
    int resumed = (bl_have(&d) == 0);
    // Join before asserting: a live thread must never see teardown.
    ddci_push_stop(&d);
    ASSERT(queued == sizeof(msg), "queued");
    ASSERT(drained == held, "read drains device");
    ASSERT(resumed, "retry pushes after the drain");
    // Pipe fully drained: only the retried message remains.
    uint8_t got[sizeof(msg)];
    ASSERT(bl_read_exact(fds[0], got, sizeof(got)) == sizeof(got),
           "retried bytes readable");
    ASSERT(memcmp(got, msg, sizeof(msg)) == 0, "retried bytes intact");
    close(fds[0]);
    close(fds[1]);
    ad2.fe = -1;
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    return 0;
}

int test_ddci_push_stop_sheds_stall() {
    ddci_device_t d = {};
    adapter ad2 = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe as mock dvr");
    int flags = fcntl(fds[1], F_GETFL, 0);
    ASSERT(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0, "nonblock push");
    ad2.fe = fds[1];
    // One slot like the stb dvr: the push stalls on the first chunk.
    // At least 4096: the kernel rounds up to page size (16K/64K ARM64).
#ifdef F_SETPIPE_SZ
    ASSERT(fcntl(fds[1], F_SETPIPE_SZ, 4096) >= 4096, "one-slot pipe");
#endif
    bl_fill_pipe(fds[1]);
    ddci_push_start(&d);
    uint8_t msg[5 * 188];
    memset(msg, 0x5A, sizeof(msg));
    struct iovec io[1] = {{msg, sizeof(msg)}};
    size_t queued = ddci_push_queue(&d, nullptr, 0, io, 1);
    // Past the arm cap: the thread must reach EAGAIN retries, so
    // the stop below sheds a genuine stall instead of idle backlog.
    usleep((DDCI_PUSH_ARM_MS + 150) * 1000);
    // No read ever comes: stop still joins instead of hanging.
    ddci_push_stop(&d);
    ASSERT(queued == sizeof(msg), "queued");
    ASSERT(!d.push_running.load(), "loop exited on stop");
    ASSERT(bl_have(&d) == 0, "stop sheds the stalled backlog");
    ASSERT(d.shed_bytes.load() == sizeof(msg), "stop shed counted");
    ASSERT(d.push_dropped == 0, "stop shed is not backpressure");
    close(fds[0]);
    close(fds[1]);
    ad2.fe = -1;
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    return 0;
}

int test_ddci_push_reserve_arm_burst() {
    ddci_device_t d = {};
    adapter ad2 = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe as mock dvr");
    int flags = fcntl(fds[1], F_GETFL, 0);
    ASSERT(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0, "nonblock push");
    ad2.fe = fds[1];
    ddci_push_start(&d);
    // Past the reserve in sequenced packets; the drain must arm at
    // once instead of waiting out the slow-stream cap (timed below).
    static const int NPKT = DDCI_PUSH_RESERVE / 188 + 1;
    std::vector<uint8_t> burst(static_cast<size_t>(NPKT) * 188);
    for (int i = 0; i < NPKT; i++)
        bl_make_seq(&burst[static_cast<size_t>(i) * 188], i);
    int64_t t0 = getTick();
    size_t queued = 0;
    int queued_pkts = 0;
    for (int k = 0; k < 4; k++) {
        int n = NPKT / 4 + (k < NPKT % 4 ? 1 : 0);
        std::array<iovec, 1> io;
        io[0] = {&burst[static_cast<size_t>(queued_pkts) * 188],
                 static_cast<size_t>(n) * 188};
        queued += ddci_push_queue(&d, nullptr, 0, io.data(), 1);
        queued_pkts += n;
        usleep(2000);
    }
    ASSERT(queued == burst.size(), "burst queued whole");
    struct pollfd pfd = {fds[0], POLLIN, 0};
    ASSERT(poll(&pfd, 1, 5000) > 0, "reserve arms the drain");
    ASSERT(getTick() - t0 < DDCI_PUSH_ARM_MS, "armed before the cap");
    // Drain alongside the pacer: a stalled reader would wedge the
    // CBR quanta on the full pipe instead of exercising the drain.
    std::vector<uint8_t> out;
    out.reserve(burst.size() * 2);
    bl_read_until_drained(&d, fds[0], out, 10000);
    ASSERT(bl_have(&d) == 0, "burst drained");
    // Trickle phase: small chunks with filler gaps between them, so
    // filler lands mid-stream; ragged filler shifts later chunks off.
    static const int NTRICKLE = 4 * 25;
    uint8_t gtmp[16384];
    for (int c = 0; c < 4; c++) {
        uint8_t chunk[25 * 188];
        for (int i = 0; i < 25; i++)
            bl_make_seq(&chunk[i * 188], NPKT + c * 25 + i);
        std::array<iovec, 1> cio = {{{chunk, sizeof(chunk)}}};
        ASSERT(ddci_push_queue(&d, nullptr, 0, cio.data(), 1) == sizeof(chunk),
               "trickle chunk queued");
        bl_read_until_drained(&d, fds[0], out, 5000);
        ASSERT(bl_have(&d) == 0, "trickle chunk drained");
        // Gap flow: keep sipping filler, short of the idle disarm.
        for (int g = 0; g < 5; g++)
            if (poll(&pfd, 1, 20) > 0) {
                ssize_t r = read(fds[0], gtmp, sizeof(gtmp));
                if (r > 0)
                    out.insert(out.end(), gtmp, gtmp + r);
            }
    }
    // Join before asserting: a live thread must never see teardown.
    ddci_push_stop(&d);
    bl_read_remainder(fds[0], out);
    std::vector<int> seqs;
    size_t tail = 0;
    ASSERT(bl_check_grid(out.data(), out.size(), seqs, tail) == 0,
           "output stays on the TS grid");
    ASSERT(seqs.size() == (size_t)(NPKT + NTRICKLE),
           "no packet lost or duplicated");
    for (int i = 0; i < NPKT + NTRICKLE; i++)
        ASSERT(seqs[static_cast<size_t>(i)] == i, "packets arrive in order");
    ASSERT(d.shed_bytes.load() == 0, "clean drain sheds nothing");
    ASSERT(d.push_dropped == 0, "clean drain drops nothing");
    ASSERT(!d.push_running.load(), "loop exited");
    ASSERT(!d.push_thread.joinable(), "thread joined");
    ddci_push_stop(&d);
    close(fds[0]);
    close(fds[1]);
    ad2.fe = -1;
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    return 0;
}

int test_ddci_push_stays_frame_aligned() {
    ddci_device_t d = {};
    adapter ad2 = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    // Small ring, head parked near the end: the queued packets
    // straddle the wrap from the very first quantum on.
    create_fifo(&d.push_backlog, 188 * 64);
    uint8_t pad[188] = {};
    pad[0] = 0x47;
    for (int i = 0; i < 60; i++)
        ASSERT(fifo_push(&d.push_backlog, pad, sizeof(pad)) == sizeof(pad),
               "park the head");
    fifo_skip_bytes(&d.push_backlog, 60 * 188);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe as mock dvr");
    int flags = fcntl(fds[1], F_GETFL, 0);
    ASSERT(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0, "nonblock push");
    // One slot off the 188B grid: the first quantum short-writes
    // mid-packet, and the slow reader keeps cutting after that.
#ifdef F_SETPIPE_SZ
    ASSERT(fcntl(fds[1], F_SETPIPE_SZ, 4096) >= 4096, "one-slot pipe");
#endif
    ad2.fe = fds[1];
    ddci_push_start(&d);
    static const int NPKT = 40;
    uint8_t burst[NPKT * 188];
    for (int i = 0; i < NPKT; i++)
        bl_make_seq(&burst[i * 188], i);
    std::array<iovec, 1> io = {{{burst, sizeof(burst)}}};
    ASSERT(ddci_push_queue(&d, nullptr, 0, io.data(), 1) == sizeof(burst),
           "burst queued whole");
    std::vector<uint8_t> out;
    uint8_t tmp[1024];
    struct pollfd pfd = {fds[0], POLLIN, 0};
    int drained = 0;
    for (int t = 0; t < 1000; t++) {
        if (poll(&pfd, 1, 10) > 0) {
            ssize_t r = read(fds[0], tmp, sizeof(tmp));
            if (r > 0)
                out.insert(out.end(), tmp, tmp + r);
        }
        if (bl_have(&d) == 0) {
            drained = 1;
            break;
        }
        usleep(5000);
    }
    // Join before asserting: a live thread must never see teardown.
    ddci_push_stop(&d);
    ASSERT(drained, "burst drained");
    bl_read_remainder(fds[0], out);
    std::vector<int> seqs;
    size_t tail = 0;
    ASSERT(bl_check_grid(out.data(), out.size(), seqs, tail) == 0,
           "output stays on the TS grid");
    ASSERT(seqs.size() == static_cast<size_t>(NPKT),
           "no packet lost or duplicated");
    for (int i = 0; i < NPKT; i++)
        ASSERT(seqs[static_cast<size_t>(i)] == i, "packets arrive in order");
    ASSERT(d.shed_bytes.load() == 0, "clean drain sheds nothing");
    ASSERT(d.push_dropped == 0, "clean drain drops nothing");
    ASSERT(!d.push_running.load(), "loop exited");
    ASSERT(!d.push_thread.joinable(), "thread joined");
    ddci_push_stop(&d);
    close(fds[0]);
    close(fds[1]);
    ad2.fe = -1;
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    return 0;
}

int test_ddci_push_idles_to_silence() {
    ddci_device_t d = {};
    adapter ad2 = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe as mock dvr");
    int flags = fcntl(fds[1], F_GETFL, 0);
    ASSERT(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0, "nonblock push");
    ad2.fe = fds[1];
    ddci_push_start(&d);
    uint8_t msg[5 * 188];
    for (int i = 0; i < 5; i++)
        bl_make_seq(&msg[i * 188], i);
    std::array<iovec, 1> io = {{{msg, sizeof(msg)}}};
    ASSERT(ddci_push_queue(&d, nullptr, 0, io.data(), 1) == sizeof(msg),
           "queued");
    int t = 0;
    while (bl_have(&d) > 0 && t++ < 500)
        usleep(10000);
    ASSERT(bl_have(&d) == 0, "drained");
    // Past the idle disarm: sink the wind-down nulls, then a
    // disarmed thread must write nothing more to the pipe.
    usleep((DDCI_PUSH_IDLE_MS + 400) * 1000);
    std::vector<uint8_t> out;
    bl_read_remainder(fds[0], out);
    struct pollfd pfd = {fds[0], POLLIN, 0};
    ASSERT(poll(&pfd, 1, 300) == 0, "disarmed thread stays silent");
    // Re-arm across the silence: the grid must continue where the
    // wind-down left it, completing any cut filler packet first.
    uint8_t msg2[5 * 188];
    for (int i = 0; i < 5; i++)
        bl_make_seq(&msg2[i * 188], 5 + i);
    std::array<iovec, 1> io2 = {{{msg2, sizeof(msg2)}}};
    ASSERT(ddci_push_queue(&d, nullptr, 0, io2.data(), 1) == sizeof(msg2),
           "re-arm queued");
    bl_read_until_drained(&d, fds[0], out, 5000);
    int redrained = (bl_have(&d) == 0);
    // Join before asserting: a live thread must never see teardown.
    ddci_push_stop(&d);
    ASSERT(redrained, "re-arm burst drained");
    bl_read_remainder(fds[0], out);
    std::vector<int> seqs;
    size_t tail = 0;
    ASSERT(bl_check_grid(out.data(), out.size(), seqs, tail) == 0,
           "grid continues across the silence gap");
    ASSERT(seqs.size() == 10, "no packet lost or duplicated");
    for (int i = 0; i < 10; i++)
        ASSERT(seqs[static_cast<size_t>(i)] == i, "packets arrive in order");
    ASSERT(!d.push_running.load(), "loop exited on stop");
    ASSERT(!d.push_thread.joinable(), "thread joined");
    ASSERT(d.shed_bytes.load() == 0, "clean drain sheds nothing");
    ASSERT(d.push_dropped == 0, "clean drain drops nothing");
    ddci_push_stop(&d);
    close(fds[0]);
    close(fds[1]);
    ad2.fe = -1;
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    return 0;
}

int test_ddci_enigma_local_loops_back() {
    SPMT *pmt0;
    ddci_device_t d0 = {};
    ca_device_t ca0 = {};
    adapter ad = {}, a0 = {};

    for (int i = 0; i < MAX_ADAPTERS; i++)
        a[static_cast<size_t>(i)] = nullptr;
    create_adapter(&ad, 8);
    create_adapter(&a0, 0);
    pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.loopback = 1;
    d0.ci_slot = 0;
    d0.max_channels = 2;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d0;

    ca0.id = 0;
    ca0.enabled = 1;
    ca0.state = CA_STATE_INITIALIZED;
    memset(ca_devices, 0, sizeof(ca_devices));
    ca_devices[0] = &ca0;
    int dvbca_id = add_ca(&dvbca);
    add_caid_mask(dvbca_id, 0, 0x100, 0xFFFF);

    opts.enigma = 1;
    ad.type = ADAPTER_DVB;
    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "local adapter must loop back when a slot is owned");
    ASSERT(d0.channels == 1, "expected 1 running channel");
    ddci_del_pmt(&ad, pmt0);
    ASSERT(d0.channels == 0, "expected 0 running channels after delete");

    // Slot or none: local PMTs are attempted, never blanket-declined.
    d0.ci_slot = -1;
    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "slotless loopback must still attempt local PMTs");
    ASSERT(d0.channels == 1, "expected 1 running channel");
    ddci_del_pmt(&ad, pmt0);
    ASSERT(d0.channels == 0, "expected 0 running channels after delete");

    ad.type = ADAPTER_SATIP;
    ASSERT(ddci_process_pmt(&ad, pmt0, 0) == TABLES_RESULT_OK,
           "non-local adapter must loop back");
    ASSERT(d0.channels == 1, "expected 1 running channel");
    ddci_del_pmt(&ad, pmt0);
    ASSERT(d0.channels == 0, "expected 0 running channels after delete");

    opts.enigma = 0;
    channels.clear();
    filters.destroy_all();
    del_ca(&dvbca);
    ddci_devices[0] = nullptr;
    ca_devices[0] = nullptr;
    a[0] = nullptr;
    a[8] = nullptr;
    return 0;
}

int test_ddci_two_loopbacks_own_distinct_slots() {
    ddci_device_t d0 = {}, d1 = {};

    memset(ddci_devices, 0, sizeof(ddci_devices));
    d0.id = 10;
    d0.enabled = 1;
    d0.loopback = 1;
    d0.ci_slot = 0;
    d1.id = 11;
    d1.enabled = 1;
    d1.loopback = 1;
    d1.ci_slot = 1;
    d0.slot_claimed.store(true);
    d1.slot_claimed.store(true);
    ddci_devices[10] = &d0;
    ddci_devices[11] = &d1;

    opts.enigma = 1;
    ASSERT(ddci_loopback_owns_slot(0), "slot 0 owned");
    ASSERT(ddci_loopback_owns_slot(1), "slot 1 owned");
    ASSERT(!ddci_loopback_owns_slot(2), "slot 2 free");
    ASSERT(ddci_loopback_slot_for(10) == 0, "adapter 10 drives slot 0");
    ASSERT(ddci_loopback_slot_for(11) == 1, "adapter 11 drives slot 1");
    ASSERT(ddci_loopback_slot_for(8) == -1, "tuner owns no slot");

    d0.slot_claimed.store(false);
    ASSERT(ddci_loopback_slot_for(10) == -1, "unclaimed loopback declines");
    d0.ci_slot = d1.ci_slot = -1;
    d1.slot_claimed.store(false);
    ASSERT(!ddci_loopback_owns_slot(0), "released slot reads free");
    ASSERT(ddci_loopback_slot_for(10) == -1, "slotless loopback declines");

    opts.enigma = 0;
    ASSERT(!ddci_loopback_owns_slot(0), "non-enigma owns nothing");
    ddci_devices[10] = nullptr;
    ddci_devices[11] = nullptr;
    return 0;
}

#ifndef DISABLE_LINUXDVB
int test_ddci_tsclk_pick() {
    ASSERT(ddci_tsclk_pick("normal high extra_high\n") == "high",
           "high wins over extra_high");
    ASSERT(ddci_tsclk_pick("normal high\n") == "high", "high wins");
    ASSERT(ddci_tsclk_pick("normal\n").empty(), "normal offers nothing");
    ASSERT(ddci_tsclk_pick("normal extra_high\n").empty(),
           "extra_high alone offers nothing");
    ASSERT(ddci_tsclk_pick("highest\n").empty(), "prefix match rejected");
    ASSERT(ddci_tsclk_pick("xhigh\n").empty(), "suffix match rejected");
    ASSERT(ddci_tsclk_pick("").empty(), "empty offers nothing");
    return 0;
}
#endif

int test_ddci_output_shed_drains_demux_and_fifo() {
    ddci_device_t d = {};
    adapter ad2 = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    // Stale output on both sides: kernel demux and queued fifo.
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe as mock demux");
    uint8_t stale[188 * 4];
    memset(stale, 0x5A, sizeof(stale));
    ASSERT(write(fds[1], stale, sizeof(stale)) ==
               static_cast<ssize_t>(sizeof(stale)),
           "stale demux bytes");
    ad2.dvr = fds[0];
    ASSERT(fifo_push(&d.fifo, stale, sizeof(stale)) == sizeof(stale),
           "stale fifo bytes");
    d.read_index[0] = 188; // a lagging cursor
    ad2.drop_buffer = 0;
    ad2.rlen = 188; // a staged-older batch length
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    ASSERT(fifo_push(&d.push_backlog, stale, sizeof(stale)) == sizeof(stale),
           "separate push backlog");
    ddci_output_shed(&ad2, &d);
    ASSERT(fifo_used(&d.fifo) == 0, "fifo shed");
    ASSERT(d.read_index[0] == 0, "cursors reset");
    ASSERT(d.shed_bytes.load() == 2 * sizeof(stale), "shed bytes counted");
    ASSERT(fifo_used(&d.push_backlog) == sizeof(stale),
           "push fifo untouched by the shed");
    ASSERT(ad2.drop_buffer == 1, "shed flags racing socketworks reads");
    ASSERT(ad2.rlen == 0, "shed invalidates the staged length");
    ASSERT(d.push_dropped == 0, "no-progress counter untouched");
    pollfd pfd = {fds[0], POLLIN, 0};
    ASSERT(poll(&pfd, 1, 0) == 0, "demux drained");
    close(fds[0]);
    close(fds[1]);
    ad2.dvr = -1;
    free_fifo(&d.fifo);
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    return 0;
}

// An empty DDCI read pushes nothing: with the drop flag armed and a
// stale staged length, the reader must skip instead of resurrecting.
int test_ddci_read_sec_data_skips_empty() {
    ddci_device_t d = {};
    adapter ad2 = {};
    d.id = 2;
    d.enabled = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad2, 2);
    ad2.enabled = 1;
    unsigned char abuf[188 * 8];
    unsigned char sbuf[188];
    ad2.buf = abuf;
    ad2.rlen = 188;
    ad2.drop_buffer = 1;
    sockets s = {};
    s.sid = 2;
    s.buf = sbuf;
    s.lbuf = 188;
    s.rlen = 0;
    s.sock = -1;
    ASSERT(ddci_read_sec_data(&s) == 0, "empty read ok");
    ASSERT(fifo_used(&d.fifo) == 0, "no stale bytes pushed");
    ASSERT(ad2.drop_buffer == 0, "the flag never survives a read");
    free_fifo(&d.fifo);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    return 0;
}

int test_ddci_push_kick_criteria() {
    ddci_device_t d = {};
    d.id = 2;
    d.enabled = 1;
    d.loopback = 1;
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    // No adapter: the kick body is skipped, but last_kick
    // still records the decision.
    a[2] = nullptr;
    uint8_t chunk[188 * 8];
    memset(chunk, 0, sizeof(chunk));
    struct iovec io[1] = {{chunk, sizeof(chunk)}};
    // Deep backlog, fresh writer: healthy buffering, no kick.
    for (int i = 0; i < 64; i++)
        fifo_push(&d.push_backlog, chunk, sizeof(chunk));
    int64_t now = getTick();
    d.last_push_write.store(now, std::memory_order_relaxed);
    d.last_kick = now - 10000;
    ddci_push_queue(&d, nullptr, 0, io, 1);
    ASSERT(d.last_kick == now - 10000, "draining writer not kicked");
    // Stale writer, old kick: kick now.
    d.last_push_write.store(now - 2000, std::memory_order_relaxed);
    ddci_push_queue(&d, nullptr, 0, io, 1);
    ASSERT(d.last_kick >= now, "stalled writer kicked");
    // Stale writer, recent kick: the min interval suppresses.
    d.last_kick = getTick();
    int64_t held = d.last_kick;
    d.last_push_write.store(held - 2000, std::memory_order_relaxed);
    ddci_push_queue(&d, nullptr, 0, io, 1);
    ASSERT(d.last_kick == held, "min interval suppresses the kick");
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    return 0;
}

// CID 915369: with the top slot already used, find_ddci_adapter
// must not register past MAX_ADAPTERS (pre-fix: a[100] OOB).
int test_find_ddci_adapter_skips_full_table() {
    adapter ad99 = {};
    create_adapter(&ad99, MAX_ADAPTERS - 1);
    auto saved_disable_dvb = opts.disable_dvb;
    auto saved_enigma = opts.enigma;
    opts.disable_dvb = 0;
    opts.enigma = 0;
    int count_before = a_count;
    g_access_hit_dvb = 1;
    find_ddci_adapter();
    g_access_hit_dvb = 0;
    a[MAX_ADAPTERS - 1] = nullptr;
    opts.disable_dvb = saved_disable_dvb;
    opts.enigma = saved_enigma;
    ASSERT(a_count <= MAX_ADAPTERS, "adapter count stays in bounds");
    ASSERT(a_count == count_before, "no register past a full table");
    return 0;
}

// CID 916032: enigma open must release D before push_start
// takes A (shed nests A->D; holding D across A would ABBA).
int ddci_open_device(adapter *ad);
int test_ddci_open_releases_d_before_push() {
    ddci_device_t d = {};
    adapter ad = {};
    d.id = 2;
    d.loopback = 1;
    d.ci_slot = -1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad, 2);
    ad.pa = 0;
    ad.fn = 0;
    auto saved_enigma = opts.enigma;
    opts.enigma = 1;
    g_open_dvb_null = 1;
    int rv = -1;
    // Main holds A: the opener blocks in push_start's A
    // acquisition, where D must already be free.
    std::unique_lock<SMutex> alock(ad.mutex);
    std::thread worker([&] { rv = ddci_open_device(&ad); });
    // 30s bound: push_running is the only observable for the
    // opener reaching push_start, and CI workers can stall threads.
    bool reached = false;
    for (int i = 0; i < 3000 && !reached; i++) {
        if (d.push_running.load())
            reached = true;
        else
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::unique_lock<SMutex> dprobe(d.mutex, std::try_to_lock);
    bool d_free = reached && dprobe.owns_lock();
    if (dprobe.owns_lock())
        dprobe.unlock();
    alock.unlock();
    worker.join();
    g_open_dvb_null = 0;
    ddci_push_stop(&d);
    if (ad.dvr >= 0)
        close(ad.dvr);
    free_fifo(&d.fifo);
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    opts.enigma = saved_enigma;
    ASSERT(reached, "opener reached push_start");
    ASSERT(d_free, "D released before push_start takes A");
    ASSERT(rv == 0, "enigma open succeeds");
    return 0;
}

static int close_dev_calls[2];
static int close_dev0(adapter *) { return ++close_dev_calls[0]; }
static int close_dev1(adapter *) { return ++close_dev_calls[1]; }

// tables_close_device() closes exactly the CAs in the adapter's mask
int test_tables_close_device_mask() {
    SCA_op op0{}, op1{};
    op0.ca_close_dev = close_dev0;
    op1.ca_close_dev = close_dev1;
    int id0 = add_ca(&op0), id1 = add_ca(&op1);
    ASSERT(id0 != id1, "two CAs registered");
    adapter ad{};
    ad.ca_mask = 1 << id1;
    close_dev_calls[0] = close_dev_calls[1] = 0;
    tables_close_device(&ad);
    del_ca(&op0);
    del_ca(&op1);
    ASSERT_EQUAL(close_dev_calls[0], 0, "CA outside the mask left alone");
    ASSERT_EQUAL(close_dev_calls[1], 1, "CA in the mask closed");
    return 0;
}

// EN 300 468 §5.2.4: EIT start_time is UTC MJD + 4-bit BCD HHMMSS.
int test_ddci_create_eit_utc_bcd() {
    const char *prev_tz = getenv("TZ");
    std::string saved_tz = prev_tz ? prev_tz : "";
    bool had_tz = prev_tz != nullptr;
    setenv("TZ", "UTC-3", 1);
    tzset();

    // 2026-11-15 00:30:45 UTC (local 03:30:45) - 1h = 2026-11-14 23:30:45 UTC.
    uint8_t eit[64] = {};
    int len =
        ddci_create_eit_at(0x1234, eit, 3, static_cast<time_t>(1794702645));
    // 2026-11-15 17:42:59 UTC - 1h = 2026-11-15 16:42:59 UTC.
    uint8_t eit2[64] = {};
    int len2 =
        ddci_create_eit_at(0x1234, eit2, 4, static_cast<time_t>(1794764579));

    if (had_tz)
        setenv("TZ", saved_tz.c_str(), 1);
    else
        unsetenv("TZ");
    tzset();

    ASSERT(len > 25, "EIT section length");
    uint16_t mjd = static_cast<uint16_t>((eit[17] << 8) | eit[18]);
    ASSERT_EQUAL(mjd, 61358, "MJD uses UTC date across midnight");
    ASSERT_EQUAL(eit[19], 0x23, "UTC hour 23 in BCD");
    ASSERT_EQUAL(eit[20], 0x30, "UTC minute 30 in BCD");
    ASSERT_EQUAL(eit[21], 0x45, "UTC second 45 in BCD");
    ASSERT_EQUAL(eit[22], 0x24, "duration 24h BCD");
    ASSERT_EQUAL(crc_32(eit + 1, len - 1), 0u, "EIT CRC valid");

    ASSERT(len2 > 25, "second EIT section length");
    uint16_t mjd2 = static_cast<uint16_t>((eit2[17] << 8) | eit2[18]);
    ASSERT_EQUAL(mjd2, 61359, "second MJD uses UTC date");
    ASSERT_EQUAL(eit2[19], 0x16, "UTC hour 16 in BCD");
    ASSERT_EQUAL(eit2[20], 0x42, "UTC minute 42 in BCD");
    ASSERT_EQUAL(eit2[21], 0x59, "UTC second 59 in BCD");
    ASSERT_EQUAL(crc_32(eit2 + 1, len2 - 1), 0u, "second EIT CRC valid");
    return 0;
}

// ISO 13818-1: PMT byte 5 sets reserved bits 0xC0 alongside current_next.
int test_ddci_create_pmt_reserved_bits() {
    ddci_device_t d0 = {};
    adapter ad = {};
    for (auto &slot : a)
        slot = nullptr;
    create_adapter(&ad, 8);
    d0.id = 0;
    d0.enabled = 1;
    ddci_pmt_t dp = {};
    dp.id = 0;
    dp.ver = 3;
    dp.pcr_pid = 601;
    SPMT *pmt0 = create_pmt(8, 600, 601, 602, 0x100, 0x100);
    uint8_t psi[1500];
    int len = ddci_create_pmt(&d0, pmt0, psi, sizeof(psi), &dp);
    ASSERT(len > 10, "PMT section expected");
    ASSERT_EQUAL(psi[6] & 0xC1, 0xC1,
                 "PMT version byte must set reserved 0xC1");
    a[8] = nullptr;
    return 0;
}

// A failed PID allocation must not leave a -1 tombstone in d->mapping.
int test_add_pid_mapping_table_no_poison_on_full() {
    ddci_device_t d = {};
    d.id = 0;
    d.enabled = 1;
    // Occupy 8190 so find_ddci_pid(8190) fails without touching 0..8189.
    ASSERT_EQUAL(add_pid_mapping_table(0, 8190, 1, &d, 0), 8190,
                 "first mapping takes 8190");
    ASSERT_EQUAL(add_pid_mapping_table(1, 8190, 2, &d, 0), -1,
                 "no free ddci_pid above 8190");
    ASSERT(d.mapping.count(MAKE_KEY(1, 8190)) == 0,
           "failed mapping must not insert a -1 entry");
    return 0;
}

// CAT parsing must stop before the 4-byte CRC and skip <32 / 0x1FFF EMMs.
int test_process_cat_bounds_and_invalid_pids() {
    ddci_device_t d = {};
    d.id = 0;
    d.enabled = 1;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[0] = &d;
    SFilter *f = new SFilter();
    f->flags = FILTER_CRC;
    f->id = 0;
    f->adapter = 0;
    f->pid = 1;
    f->next_filter = -1;
    f->enabled = 1;
    filters.slot(0) = f;

    // Truncated buffer shorter than declared section_length: ignored.
    uint8_t short_cat[] = {0x01, 0xb0, 0x0f, 0xff, 0xff, 0xc5,
                           0x00, 0x00, 0x09, 0x04, 0x0b, 0x00};
    ddci_feed_cat(short_cat, static_cast<int>(sizeof(short_cat)), &d);
    ASSERT_EQUAL(d.cat_processed, 0, "truncated CAT must be rejected");

    // CRC starts with 0x09 0x04 (would look like a CA descriptor if OOB),
    // and descriptors include bogus EMM PIDs 25 (<32) and 0x1FFF (null).
    uint8_t cat[] = {
        0x01, 0xb0, 0x1b, 0xff, 0xff, 0xc5, 0x00, 0x00, // 8B header, sec_len=27
        0x09, 0x04, 0x0b, 0x00, 0xe0, 0x19,             // bogus PID 25 (<32)
        0x09, 0x04, 0x0b, 0x00, 0xff, 0xff,             // bogus PID 0x1FFF
        0x09, 0x04, 0x0b, 0x00, 0xe0, 0x32,             // valid PID 50
        0x09, 0x04, 0x0b, 0x00,                         // 4B CRC starting 0x09
    };
    ddci_feed_cat(cat, static_cast<int>(sizeof(cat)), &d);
    ASSERT_EQUAL(d.cat_processed, 1, "valid CAT processed");
    ASSERT(get_pid_mapping_allddci(0, 50) != -1, "valid EMM PID 50 mapped");
    ASSERT_EQUAL(get_pid_mapping_allddci(0, 25), -1, "EMM PID < 32 skipped");
    ASSERT_EQUAL(get_pid_mapping_allddci(0, 0x1FFF), -1,
                 "null EMM PID 0x1FFF skipped");
    ASSERT_EQUAL(d.emm_pids.size(), 1u, "CRC bytes not parsed as EMM");

    delete filters[0];
    filters.slot(0) = nullptr;
    ddci_devices[0] = NULL;
    return 0;
}

// Secondary tuners must not spill CAT/TDT onto ddpid 2/21; leaving promotes.
int test_ddci_cat_tdt_single_owner_handover(bool full) {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {}, a2 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    create_adapter(&a2, 2);
    a1.transponder_id = 101;
    a2.transponder_id = 202;
    a2.cat_filter = -1;
    emm_fixture(&d, &ca, f);
    d.max_channels = 3;

    SPMT *p1a = create_pmt(1, 3100, 3101, 3102, 0x100, 0x100);
    SPMT *p1b = create_pmt(1, 3200, 3201, 3202, 0x100, 0x100);
    SPMT *p2 = create_pmt(2, 3300, 3301, 3302, 0x100, 0x100);
    p1a->pid = 1301;
    p1b->pid = 1302;
    p2->pid = 1303;

    ASSERT_EQUAL(ddci_process_pmt(&a1, p1a, 0), TABLES_RESULT_OK, "p1a");
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1b, 0), TABLES_RESULT_OK, "p1b");
    ASSERT_EQUAL(ddci_process_pmt(&a2, p2, 0), TABLES_RESULT_OK, "p2");

    int dpid = -1;
    // The owner's raw CAT maps to 0: dropped, the CAM gets the generated one.
    ASSERT(get_pid_mapping_allddci(1, 1, &dpid) == 0 && dpid == 0,
           "owner ad 1 feeds the generated CAT");
    ASSERT(get_pid_mapping_allddci(1, 20, &dpid) == 0 && dpid == 20,
           "owner ad 1 holds ddpid 20");
    ASSERT_EQUAL(get_pid_mapping_allddci(2, 1), -1,
                 "secondary ad 2 does not spill CAT onto ddpid 2");
    ASSERT_EQUAL(get_pid_mapping_allddci(2, 20), -1,
                 "secondary ad 2 does not spill TDT onto ddpid 21");
    ASSERT_EQUAL(d.tid, 101, "PAT TSID follows owner ad 1");

    // Non-owner CAT is ignored; owner CAT installs EMMs.
    f->adapter = 2;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT_EQUAL(d.cat_processed, 0, "non-owner CAT ignored");
    ASSERT_EQUAL(get_pid_mapping_allddci(2, 48), -1, "non-owner EMM ignored");

    f->adapter = 1;
    ddci_feed_cat(emm_cat, sizeof(emm_cat), &d);
    ASSERT_EQUAL(d.cat_processed, 1, "owner CAT processed");
    ASSERT(get_pid_mapping_allddci(1, 48) != -1, "owner EMM mapped");

    // Closing one sibling PMT keeps ad 1 as CAT/TDT owner.
    ddci_del_pmt(&a1, p1a);
    ASSERT(d.has_cat_owner && d.cat_owner == 1, "ad 1 keeps CAT ownership");
    ASSERT(get_pid_mapping_allddci(1, 1, &dpid) == 0 && dpid == 0,
           "CAT source stays while sibling p1b runs");
    ASSERT(get_pid_mapping_allddci(1, 20, &dpid) == 0 && dpid == 20,
           "ddpid 20 stays while sibling p1b runs");

    if (full) {
        int pid = 6000;
        while (mark_pid_add(7, 2, pid) == 0)
            ++pid;
        update_pids(2);
    }

    // Closing last PMT on ad 1 atomically promotes ad 2 onto ddpid 1 and 20.
    int updates = a2.pids_updates;
    ddci_del_pmt(&a1, p1b);
    ASSERT(a2.update_pending && a2.pids_updates == updates,
           "the departing thread ran the promoted adapter's PID update");
    ASSERT(!find_pid(2, 1) && !find_pid(2, 20),
           "the departing thread modified the promoted adapter's PIDs");
    ASSERT(d.has_cat_owner && d.cat_owner == 2, "ad 2 promoted to owner");
    ASSERT_EQUAL(d.cat_processed, 0, "cat_processed reset for new owner");
    ASSERT_EQUAL(d.tid, 202, "PAT TSID follows promoted ad 2");
    ASSERT(d.psi_changed, "TSID change forces PAT");
    ASSERT(get_pid_mapping_allddci(2, 1, &dpid) == 0 && dpid == 0,
           "promoted ad 2 feeds the generated CAT");
    ASSERT(get_pid_mapping_allddci(2, 20, &dpid) == 0 && dpid == 20,
           "promoted ad 2 holds ddpid 20");
    run_pending_update(&a2);
    if (full) {
        ASSERT(!a2.cat_users && !a2.update_pending, "retrying without room");
        for (int pid : {6000, 6001}) {
            mark_pid_deleted(2, 7, pid, nullptr);
            update_pids(2);
            ASSERT(a2.update_pending, "freeing a slot did not retry handover");
            run_pending_update(&a2);
        }
    }
    ASSERT(!a2.update_pending && a2.cat_users == 1 && get_filter(a2.cat_filter),
           "CAT subscription missing");
    for (int pid : {1, 20}) {
        SPid *p = find_pid(2, pid);
        ASSERT(p && p->flags == PID_STATE_ACTIVE && p->has_stream(DDCI_SID),
               "promoted adapter did not subscribe to CAT/TDT");
    }
    if (full) {
        mark_pids_deleted(2, 7, nullptr);
        update_pids(2);
        ASSERT(!a2.update_pending, "completed handover scheduled again");
    }
    store_cat(a2.cat, emm_cat, sizeof(emm_cat));
    ddci_cat(&a2);
    ASSERT(get_pid_mapping_allddci(2, 48) != -1, "promoted ad 2 EMM mapped");

    ddci_del_pmt(&a2, p2);
    ASSERT(!d.has_cat_owner, "owner cleared when last adapter leaves");
    release_cat_filter(&a2);
    ASSERT(d.mapping.empty(), "all mappings released");
    emm_fixture_reset();
    return 0;
}

// A queued handover can outlive the promoted adapter's last service.
int test_ddci_cancelled_handover() {
    ddci_device_t d{};
    ca_device_t ca{};
    adapter a0{}, a1{}, a2{};
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    create_adapter(&a2, 2);
    emm_fixture(&d, &ca, new SFilter());
    SPMT *p1 = create_pmt(1, 3500, 3501, 3502, 0x100, 0x100);
    SPMT *p2 = create_pmt(2, 3600, 3601, 3602, 0x100, 0x100);
    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "owner");
    ASSERT_EQUAL(ddci_process_pmt(&a2, p2, 0), TABLES_RESULT_OK, "secondary");
    ddci_del_pmt(&a1, p1);
    ASSERT(a2.update_pending, "missing handover");
    ddci_del_pmt(&a2, p2);
    run_pending_update(&a2);
    ASSERT(!find_pid(2, 1) && !find_pid(2, 20) && !a2.cat_users,
           "an obsolete handover restored CAT/TDT");
    emm_fixture_reset();
    return 0;
}

// Once the last adapter leaves, the next PMT's adapter becomes the owner.
int test_ddci_cat_owner_after_empty_device() {
    ddci_device_t d = {};
    ca_device_t ca = {};
    adapter a0 = {}, a1 = {}, a2 = {};
    SFilter *f = new SFilter();
    create_adapter(&a0, 0);
    create_adapter(&a1, 1);
    create_adapter(&a2, 2);
    emm_fixture(&d, &ca, f);

    SPMT *p1 = create_pmt(1, 3400, 3401, 3402, 0x100, 0x100);
    SPMT *p2 = create_pmt(2, 3500, 3501, 3502, 0x100, 0x100);
    p1->pid = 1401;
    p2->pid = 1402;

    ASSERT_EQUAL(ddci_process_pmt(&a1, p1, 0), TABLES_RESULT_OK, "p1");
    ASSERT(d.has_cat_owner && d.cat_owner == 1, "ad 1 owns CAT/TDT");
    ddci_del_pmt(&a1, p1);
    ASSERT(!d.has_cat_owner, "no owner on an empty device");

    ASSERT_EQUAL(ddci_process_pmt(&a2, p2, 0), TABLES_RESULT_OK, "p2");
    ASSERT(d.has_cat_owner && d.cat_owner == 2, "ad 2 becomes owner");
    int dpid = -1;
    ASSERT(get_pid_mapping_allddci(2, 1, &dpid) == 0 && dpid == 0,
           "ad 2 feeds the generated CAT");
    ASSERT(get_pid_mapping_allddci(2, 20, &dpid) == 0 && dpid == 20,
           "ad 2 holds ddpid 20");

    ddci_del_pmt(&a2, p2);
    ASSERT(d.mapping.empty(), "all mappings released");
    emm_fixture_reset();
    return 0;
}

// Reopening a DDCI clears its slots, so a stale CAT/TDT owner must go too.
int test_ddci_open_resets_cat_owner() {
    ddci_device_t d = {};
    adapter ad = {};
    d.id = 2;
    d.ci_slot = -1;
    d.has_cat_owner = true;
    d.cat_owner = 5;
    d.cat_processed = 1;
    create_fifo(&d.fifo, DDCI_BUFFER);
    create_fifo(&d.push_backlog, DDCI_PUSH_BACKLOG_MAX);
    memset(ddci_devices, 0, sizeof(ddci_devices));
    ddci_devices[2] = &d;
    create_adapter(&ad, 2);
    auto saved_enigma = opts.enigma;
    opts.enigma = 0;

    int rv = ddci_open_device(&ad);
    bool reset = !d.has_cat_owner && d.cat_owner == 0 && d.cat_processed == 0;

    if (ad.fe >= 0)
        close(ad.fe);
    if (ad.dvr >= 0)
        close(ad.dvr);
    free_fifo(&d.fifo);
    free_fifo(&d.push_backlog);
    ddci_devices[2] = nullptr;
    a[2] = nullptr;
    opts.enigma = saved_enigma;
    ASSERT(rv == 0, "open succeeds");
    ASSERT(reset, "open clears the CAT/TDT owner");
    return 0;
}

int main() {
    opts.log = 65535 ^ LOG_LOCK ^ LOG_UTILS;
    opts.debug = 0;
    opts.cache_dir = "/tmp";
    strcpy(thread_info[thread_index].thread_name, "test_ddci");
    TEST_FUNC(test_process_cat(), "testing CAT processing");
    TEST_FUNC(test_process_cat_fixed_pid_emm_ignored(),
              "testing CAT fixed-pid EMM claim ignored");
    TEST_FUNC(test_process_cat_generated_pid_emm_ignored(),
              "testing CAT generated-pid EMM claim ignored");
    TEST_FUNC(test_channels(), "testing test_channels");
    TEST_FUNC(test_add_del_pmt(), "testing adding and removing pmts");
    TEST_FUNC(test_ddci_channel_count(),
              "testing DDCI channel accounting on re-send and delete");
    TEST_FUNC(test_ddci_maps_nit_only_when_flowing(),
              "testing DDCI maps NIT only when the source flows it");
    TEST_FUNC(test_ddci_post_init_without_dvr_socket(),
              "testing ddci_post_init without a DVR socket");
#ifndef DISABLE_LINUXDVB
    TEST_FUNC(test_ddci_loopback_set_pid_uses_shared_demux_fd(),
              "testing loopback set_pid uses the shared demux fd");
    TEST_FUNC(test_ddci_loopback_del_pid_removes_shared_demux_pid(),
              "testing loopback del_pid removes the shared demux pid");
    TEST_FUNC(test_ddci_loopback_shed_uses_demux_counter(),
              "testing loopback shed uses the demux counter");
#endif
    TEST_FUNC(test_update_resend_keeps_slot(),
              "testing update re-send keeps the slot and drops one pid");
    TEST_FUNC(test_mandatory_pat_stays_mapped(),
              "testing mandatory PAT stays mapped across re-sends");
    TEST_FUNC(test_ddci_update_version_follows_content(),
              "testing the DDCI PMT version follows content, not re-sends");
    TEST_FUNC(test_ddci_created_pmt_is_long_section(),
              "testing the created PMT is a long section");
    TEST_FUNC(test_copy_ts_from_ddci(), "testing test_copy_ts_from_ddci");
    TEST_FUNC(test_ddci_process_ts(), "testing ddci_process_ts");
    TEST_FUNC(test_ddci_process_ts_drops_tuner_pat(),
              "testing tuner PAT dropped at the push");
    TEST_FUNC(test_ddci_process_ts_drops_transponder_sdt(),
              "testing transponder SDT dropped at the push");
    TEST_FUNC(test_ddci_find_ddci_pid_skips_generated_psi(),
              "testing remap skips reserved ddci pids 17 and 18");
    TEST_FUNC(test_ddci_nit_two_tuners_skips_generated_psi(),
              "testing two-tuner NIT skips pids 17 and 18");
    TEST_FUNC(test_ddci_push_stop_joins_first(),
              "testing push stop joins before close");
    TEST_FUNC(test_dump_mapping_table_nested(),
              "testing dump under held device mutex");
    TEST_FUNC(test_ddci_process_ts_null_tail(),
              "testing ddci_process_ts ends every write with a null packet");
    TEST_FUNC(test_ddci_process_ts_loopback_queue(),
              "testing loopback queues PSI+TS with no writev or tail");
    TEST_FUNC(test_psi_pids_survive_a_channel_change(),
              "testing that the CI keeps the pids of its generated PSI");
    TEST_FUNC(test_ci_pmt_name_is_refreshed(),
              "testing that the CI-side PMT is named once the source is");
    TEST_FUNC(test_ddci_add_psi_per_channel_pmt(),
              "testing per-channel per-adapter PMT emission");
    TEST_FUNC(test_channel_change_sends_pat_immediately(),
              "testing that a channel change sends the PAT immediately");
    TEST_FUNC(test_create_pat(), "testing create_pat");
    TEST_FUNC(test_create_sdt(), "testing create_sdt");
    TEST_FUNC(test_create_sdt_with_real_data(),
              "testing create_sdt with real data");
    TEST_FUNC(test_create_pmt(), "testing create_pmt");
    TEST_FUNC(test_create_pmt_maps_es_ecm_pids(),
              "testing that rebuilt PMTs carry mapped ES ECM pids");
    TEST_FUNC(test_ddci_create_pmt_skips_dropped_pids(),
              "testing dropped pids are skipped in generated PMTs");
    TEST_FUNC(test_ddci_full_device_retries(),
              "testing that a full DDCI device retries instead of burning");
    TEST_FUNC(test_initializing_ddci_does_not_block_others(),
              "testing that an initializing DDCI does not block the others");
    TEST_FUNC(test_ddci_least_used_device(),
              "testing that new channels go to the least used DDCI");
    TEST_FUNC(test_ddci_cat_only_cam_caids(),
              "testing the CAM only gets the CAT of its CAIDs");
    TEST_FUNC(test_ddci_cat_version_change(),
              "testing a CAT version change swaps the EMM pids");
    TEST_FUNC(test_ddci_cat_emm_pid_remapped(),
              "testing a taken EMM pid is remapped in the CAT");
    TEST_FUNC(test_ddci_cat_section_limit(),
              "testing the CAT stays within one 1024-byte section");
    TEST_FUNC(test_ddci_cat_dropped_emm_no_leak(),
              "testing a dropped EMM pid outside slot 0 does not leak");
    TEST_FUNC(test_ddci_cat_disabled(), "testing disable_cat sends no CAT");
    TEST_FUNC(test_ddci_cat_op_needs_pid1(),
              "testing the CAT reaches the DDCI only via its pid 1 mapping");
    TEST_FUNC(test_emm_pids_leave_with_their_adapter(),
              "testing EMM pids leave with their adapter");
    TEST_FUNC(test_emm_pids_stay_while_their_adapter_has_a_pmt(),
              "testing EMM pids stay while their adapter has a PMT");
    TEST_FUNC(test_ddci_enigma_local_loops_back(),
              "testing enigma loops back local PMTs without slot gate");
    TEST_FUNC(test_ddci_two_loopbacks_own_distinct_slots(),
              "testing two loopbacks own distinct CI slots");
#ifndef DISABLE_LINUXDVB
    TEST_FUNC(test_ddci_pick_free_slot(), "testing loopback slot selection");
#endif
    TEST_FUNC(test_ddci_push_queue_order(), "testing push queue order");
    TEST_FUNC(test_ddci_push_thread_roundtrip(),
              "testing push thread round trip");
    TEST_FUNC(test_ddci_push_eagain_retries(),
              "testing push EAGAIN retries after a drain");
    TEST_FUNC(test_ddci_push_stop_sheds_stall(),
              "testing push stop sheds a stall");
    TEST_FUNC(test_ddci_push_reserve_arm_burst(),
              "testing push reserve arm with a burst");
    TEST_FUNC(test_ddci_push_stays_frame_aligned(),
              "testing push output stays on the TS grid");
    TEST_FUNC(test_ddci_push_idles_to_silence(),
              "testing push disarms to silence when idle");
    TEST_FUNC(test_ddci_output_shed_drains_demux_and_fifo(),
              "testing tune shed drains demux and fifo counted");
    TEST_FUNC(test_ddci_read_sec_data_skips_empty(),
              "testing empty DDCI read pushes nothing");
    TEST_FUNC(test_ddci_push_kick_criteria(),
              "testing stall-only kick criteria");
#ifndef DISABLE_LINUXDVB
    TEST_FUNC(test_ddci_tsclk_pick(), "testing tsclk choice pick");
#endif
    TEST_FUNC(test_capmt_lists_pmt_pids(),
              "testing CAPMT lists PMT pids verbatim");
    TEST_FUNC(test_dvbca_ci_adapter_no_routing(),
              "testing CI adapters skip tsmux routing");
    TEST_FUNC(test_find_ddci_adapter_skips_full_table(),
              "testing ddci sweep skips a full table");
    TEST_FUNC(test_ddci_open_releases_d_before_push(),
              "testing enigma open drops D before push");
    TEST_FUNC(test_tables_close_device_mask(),
              "testing tables_close_device CA mask");
    TEST_FUNC(test_ddci_create_eit_utc_bcd(),
              "testing ddci_create_eit UTC MJD and BCD start_time");
    TEST_FUNC(test_ddci_create_pmt_reserved_bits(),
              "testing ddci_create_pmt sets reserved 0xC1 bits");
    TEST_FUNC(test_add_pid_mapping_table_no_poison_on_full(),
              "testing failed PID map does not poison d->mapping");
    TEST_FUNC(test_process_cat_bounds_and_invalid_pids(),
              "testing CAT bounds and invalid EMM PID filtering");
    TEST_FUNC(test_ddci_cancelled_handover(),
              "testing cancellation of a pending CAT handover");
    TEST_FUNC(test_ddci_cat_owner_after_empty_device(),
              "testing a new CAT/TDT owner after the device empties");
    TEST_FUNC(test_ddci_open_resets_cat_owner(),
              "testing DDCI open clears the CAT/TDT owner");
    TEST_FUNC(test_ddci_cat_tdt_single_owner_handover(false),
              "testing single-owner DDCI CAT/TDT reservation and handover");
    TEST_FUNC(test_ddci_cat_tdt_single_owner_handover(true),
              "testing DDCI handover as PID slots become available");
    pmts.destroy_all();
    filters.destroy_all();
    fflush(stdout);
    return 0;
}
