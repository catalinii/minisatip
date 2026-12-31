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
#include "pmt.h"
#include "satipc.h"
#include "utils.h"
#include "utils/testing.h"

#include "httpc.h"
#include <array>
#include <cstring>
#include <fcntl.h>
#include <ranges>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

extern int satip_getxml_data(void *data, int len, void *opaque,
                             Shttp_client *h);
extern void satipc_get_pids(adapter *ad, satipc *sip, char *url, int size,
                            int send_pids);
extern int satipc_reply(sockets *s);
extern int satip_close_device(adapter *ad);
extern int satipc_set_pid(adapter *ad, int pid);
extern int satipc_del_filters(adapter *ad, int fd, int pid);
extern void set_adapter_signal(adapter *ad, char *b);
extern void tune_url(adapter *ad, char *url, int url_len);
extern void disable_satip_server(char *host, int port);
extern void find_adapters();

int test_get_s2_url_multistream_isi() {
    adapter ad = {};
    ad.tp.clear();

    satipc sip = {};
    sip.enabled = 1;
    sip.satip_fe = 0;
    ad.id = 0;
    satip[0] = &sip;

    ad.tp.diseqc = 1;
    ad.tp.freq = 11362000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.mtype = QPSK;
    ad.tp.pol = 2; // H
    ad.tp.sr = 22000000;
    ad.tp.fec = FEC_2_3;
    ad.tp.ro = ROLLOFF_35;
    ad.tp.plts = PILOT_OFF;
    ad.tp.plp_isi = 3;

    char url[1000];
    get_s2_url(&ad, url, sizeof(url));

    ASSERT(strstr(url, "&isi=3") != NULL,
           "ISI parameter missing from proxy URL");

    satip[0] = NULL;
    return 0;
}

int test_get_s2_url_pls_mode_root() {
    adapter ad = {};
    ad.tp.clear();

    satipc sip = {};
    sip.enabled = 1;
    sip.satip_fe = 0;
    ad.id = 0;
    satip[0] = &sip;

    ad.tp.diseqc = 1;
    ad.tp.freq = 11362000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.mtype = QPSK;
    ad.tp.pol = 2;
    ad.tp.sr = 22000000;
    ad.tp.fec = FEC_2_3;
    ad.tp.ro = ROLLOFF_35;
    ad.tp.plts = PILOT_OFF;
    ad.tp.plp_isi = 0;
    ad.tp.pls_mode = PLS_MODE_ROOT;
    ad.tp.pls_code = 42;

    char url[1000];
    get_s2_url(&ad, url, sizeof(url));

    ASSERT(strstr(url, "&plsm=root") != NULL,
           "PLS mode ROOT missing from proxy URL");
    ASSERT(strstr(url, "&plsc=42") != NULL,
           "PLS code missing from proxy URL when pls_mode is ROOT");

    satip[0] = NULL;
    return 0;
}

int test_get_s2_url_pls_mode_gold() {
    adapter ad = {};
    ad.tp.clear();

    satipc sip = {};
    sip.enabled = 1;
    sip.satip_fe = 0;
    ad.id = 0;
    satip[0] = &sip;

    ad.tp.diseqc = 1;
    ad.tp.freq = 11362000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.mtype = QPSK;
    ad.tp.pol = 2;
    ad.tp.sr = 22000000;
    ad.tp.fec = FEC_2_3;
    ad.tp.ro = ROLLOFF_35;
    ad.tp.plts = PILOT_OFF;
    ad.tp.plp_isi = 5;
    ad.tp.pls_mode = PLS_MODE_GOLD;
    ad.tp.pls_code = 100;

    char url[1000];
    get_s2_url(&ad, url, sizeof(url));

    ASSERT(strstr(url, "&isi=5") != NULL,
           "ISI parameter missing from proxy URL");
    ASSERT(strstr(url, "&plsm=gold") != NULL,
           "PLS mode GOLD missing from proxy URL");
    ASSERT(strstr(url, "&plsc=100") != NULL,
           "PLS code missing from proxy URL when pls_mode is GOLD");

    satip[0] = NULL;
    return 0;
}

int test_get_s2_url_no_multistream() {
    adapter ad = {};
    ad.tp.clear();

    satipc sip = {};
    sip.enabled = 1;
    sip.satip_fe = 0;
    ad.id = 0;
    satip[0] = &sip;

    ad.tp.diseqc = 1;
    ad.tp.freq = 11362000;
    ad.tp.sys = SYS_DVBS2;
    ad.tp.mtype = QPSK;
    ad.tp.pol = 2;
    ad.tp.sr = 22000000;
    ad.tp.fec = FEC_2_3;
    ad.tp.ro = ROLLOFF_35;
    ad.tp.plts = PILOT_OFF;
    // plp_isi, pls_mode, pls_code left as std::nullopt

    char url[1000];
    get_s2_url(&ad, url, sizeof(url));

    ASSERT(strstr(url, "isi") == NULL, "ISI should not appear when unset");
    ASSERT(strstr(url, "plsm") == NULL,
           "PLS mode should not appear when unset");
    ASSERT(strstr(url, "plsc") == NULL,
           "PLS code should not appear when unset");

    satip[0] = NULL;
    return 0;
}

static int fetch_description(Ssatip_xml_data &desc, std::string response,
                             bool eof) {
    sockets s{};
    s.sid = http_client_add();
    auto *h = get_httpc(s.sid);
    ASSERT(h && !h->eof, "fresh client must start without EOF");
    strcpy(h->host, "1.2.3.4");
    h->action = satip_getxml_data;
    h->opaque = &desc;

    ASSERT(!response.empty(), "response must have a final byte");
    const size_t last = response.size() - 1;
    s.buf = reinterpret_cast<unsigned char *>(response.data());
    s.rlen = static_cast<int>(last);
    http_client_read(&s);
    s.buf += last;
    s.rlen = 1;
    http_client_read(&s);
    h->eof = eof;
    http_client_close(&s);
    ASSERT(!get_httpc(s.sid), "closing must release the client");
    return 0;
}

static int configured_tuners(bool emulating = false) {
    int count = 0;
    for (int i = 0; i < MAX_ADAPTERS; ++i) {
        auto *ad = get_adapter_slot(i);
        if (ad && ad->type == ADAPTER_SATIP && satip[i] &&
            (!emulating || ad->emulate_pids_all) &&
            !strcmp(satip[i]->sip, "1.2.3.4"))
            ++count;
    }
    return count;
}

static adapter *satip_adapter(std::string_view host) {
    for (const int i : std::views::iota(0, MAX_ADAPTERS)) {
        adapter *ad = get_adapter_slot(i);
        if (ad && ad->type == ADAPTER_SATIP && satip[i] &&
            host == satip[i]->sip)
            return ad;
    }
    return nullptr;
}

static void add_servers(std::string servers,
                        void (*find)() = find_satip_adapter) {
    const auto saved = opts.satip_servers;
    opts.satip_servers = servers.data();
    find();
    opts.satip_servers = saved;
}

// The pids= (all) or addpids=/delpids= part of the next PLAY
static std::string pids_url(adapter *ad, satipc *sip, bool all) {
    std::array<char, 1000> url{};
    satipc_get_pids(ad, sip, url.data(), static_cast<int>(url.size()), all);
    return url.data();
}

static bool lists_pid(std::string_view url, int pid) {
    const auto list = "," + std::string(url.substr(url.find('=') + 1)) + ",";
    return list.contains("," + std::to_string(pid) + ",");
}

// ~ in -s marks the server, -k alone does not reach a SAT>IP server. The
// first PLAY lists the PSI pids, a CAT adds its EMM pid later.
int test_satipc_emulating_server() {
    const auto saved_emulate = opts.emulate_pids_all;
    const auto saved_disable_dvb = opts.disable_dvb;
    opts.emulate_pids_all = 1; // -k
    opts.disable_dvb = 1;      // no tuners of this machine
    add_servers("~dvbs2:5.6.7.8:554,5.6.7.9", find_adapters);
    opts.emulate_pids_all = saved_emulate;
    opts.disable_dvb = saved_disable_dvb;
    adapter *ad = satip_adapter("5.6.7.8");
    const adapter *plain = satip_adapter("5.6.7.9");
    ASSERT(ad && plain, "the servers were not added");
    ASSERT(ad->emulate_pids_all, "~ did not set the emulation");
    ASSERT(!plain->emulate_pids_all, "-k reached a server without ~");

    satipc *sip = satip[ad->id];
    ad->enabled = 1;
    sip->enabled = 1;
    ASSERT_EQUAL(mark_pid_add(0, ad->id, 8192), 0, "could not add pids=all");
    update_pids(ad->id);
    const std::string play = pids_url(ad, sip, true); // the PLAY of a tune
    ASSERT(play.starts_with("pids="), "the PLAY has no pids=");
    for (const int pid : {0, 1, 16, 17, 18, 20, 21})
        ASSERT(lists_pid(play, pid), "the PLAY misses a PSI pid");
    ASSERT(!play.contains("all") && !play.contains("none"),
           "the PLAY asked for pids=all or none");

    // CAT version 1: CAID 0x0664 with EMM pid 1541 (no CRC check here)
    std::array<uint8_t, 18> cat{0x01, 0xb0, 0x0f, 0xff, 0xff, 0xc3, 0, 0, 0x09,
                                4,    0x06, 0x64, 0xe6, 0x05, 0,    0, 0, 0};
    process_cat(0, cat.data(), static_cast<int>(cat.size()), ad);
    ASSERT(pids_url(ad, sip, false) == "addpids=1541",
           "the EMM pid did not reach it");

    mark_pids_deleted(ad->id, -1, nullptr);
    update_pids(ad->id);
    release_cat_filter(ad);
    ad->emm_pids.clear();
    sip->ldp = 0; // the delpids of the cleanup above
    ad->enabled = 0;
    sip->enabled = 0;
    for (std::string host : {"5.6.7.8", "5.6.7.9"})
        disable_satip_server(host.data(), 554);
    return 0;
}

int test_satip_getxml_data_parsing() {
    const std::string xml =
        "<root><satip:X_SATIPCAP>DVBS2-4,DVBT-2</satip:X_SATIPCAP></root>";
    const std::string header =
        "HTTP/1.0 200 OK\r\nContent-Length: " + std::to_string(xml.size()) +
        "\r\n\r\n";
    Ssatip_xml_data s{};
    TEST_FUNC(fetch_description(s, header + xml, false), "complete body");
    ASSERT(s.tuners[SYS_DVBS2] == 4, "Expected 4 tuners for DVBS2");
    ASSERT(s.tuners[SYS_DVBT] == 2, "Expected 2 tuners for DVBT");
    ASSERT_EQUAL(configured_tuners(), 6, "initial configuration");

    const std::string shorter =
        "<root><satip:X_SATIPCAP>DVBS2-1</satip:X_SATIPCAP></root>";
    const std::string no_length = "HTTP/1.0 200 OK\r\n\r\n";
    for (const auto &response :
         {header + xml.substr(0, xml.find(',')), header + shorter,
          no_length + xml.substr(0, xml.find(',')),
          no_length + shorter.substr(0, shorter.find("</root>")),
          "HTTP/1.0 404 Not Found\r\n\r\n" + shorter,
          "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + shorter,
          "HTTP/1.0 200 OK\r\nContent-Length: bad\r\n\r\n" + shorter,
          no_length + shorter + std::string(4000, ' ')}) {
        Ssatip_xml_data interrupted{};
        TEST_FUNC(fetch_description(interrupted, response, true),
                  "bad download");
        ASSERT_EQUAL(configured_tuners(), 6,
                     "preserve the previous configuration");
    }
    Ssatip_xml_data timed_out{};
    TEST_FUNC(fetch_description(timed_out, no_length + shorter, false),
              "timeout before EOF");
    ASSERT_EQUAL(configured_tuners(), 6,
                 "timeout cannot finalize an unframed body");
    Ssatip_xml_data retry{};
    TEST_FUNC(fetch_description(retry, no_length + shorter, true),
              "complete close-delimited response");
    ASSERT_EQUAL(configured_tuners(), 1,
                 "a successful retry updates the tuners");
    ASSERT_EQUAL(configured_tuners(true), 0, "a server without ~ emulates");
    return 0;
}

// A ~ from -s stays when the XML of the server adds its tuners again
int test_satip_getxml_keeps_emulation() {
    std::string host = "1.2.3.4";
    disable_satip_server(host.data(), 554);
    add_servers("~1.2.3.4");
    ASSERT_EQUAL(configured_tuners(true), 1, "~ did not set the emulation");
    const std::string xml =
        "<root><satip:X_SATIPCAP>DVBS2-3</satip:X_SATIPCAP></root>";
    Ssatip_xml_data s{};
    TEST_FUNC(fetch_description(s, "HTTP/1.0 200 OK\r\n\r\n" + xml, true),
              "three tuners");
    ASSERT_EQUAL(configured_tuners(), 3, "the XML did not add the tuners");
    ASSERT_EQUAL(configured_tuners(true), 3, "the XML dropped the ~");
    return 0;
}

// A tuner= string with fewer than three numbers leaves the signal alone
int test_set_adapter_signal_short_tuner() {
    adapter ad = {};
    ad.strength_multiplier = ad.snr_multiplier = 1;
    ad.strength = 100;
    ad.snr = 10;
    char cut[] = "ver=1.0;src=1;tuner=1,200;pids=0";
    set_adapter_signal(&ad, cut);
    ASSERT_EQUAL(ad.strength, 100, "strength changed by a short string");
    ASSERT_EQUAL(ad.snr, 10, "quality changed by a short string");
    char full[] = "ver=1.0;src=1;tuner=1,200,1,12,10744,h,dvbs2;pids=0";
    set_adapter_signal(&ad, full);
    ASSERT_EQUAL(ad.strength, 200, "strength not read");
    ASSERT_EQUAL(ad.snr, 12, "quality not read");
    return 0;
}

// An unknown delivery system gives an empty tune string
int test_tune_url_unknown_system() {
    adapter ad = {};
    char url[100];
    memset(url, 'x', sizeof(url));
    tune_url(&ad, url, sizeof(url) - 1);
    ASSERT_EQUAL(url[0], 0, "tune string not terminated");
    return 0;
}

// A ~ server gets the pids the emulation added, never pids=all.
int test_satipc_get_pids_emulated() {
    adapter ad{};
    ad.id = 0;
    ad.enabled = 1;
    adapter *saved = a[0];
    a[0] = &ad;
    for (int pid : {8192, 0, 1, 100}) {
        ASSERT_EQUAL(mark_pid_add(0, 0, pid), 0, "could not add the pid");
        find_pid(0, pid)->flags = PID_STATE_ACTIVE;
    }
    satipc sip{};
    ASSERT(pids_url(&ad, &sip, true) == "pids=all",
           "a plain server gets pids=all");

    ad.emulate_pids_all = 1;
    ASSERT(pids_url(&ad, &sip, true) == "pids=0,1,100",
           "an emulating server gets the added pids instead of all");
    a[0] = saved;
    return 0;
}

int test_satipc_get_pids_add_and_del() {
    adapter ad = {};
    ad.id = 0; // no adapter registered, get_adapter_pids returns ""
    char url[1000];

    // combined add + delete must separate the parameters with '&'
    satipc sip_add_del = {};
    sip_add_del.lap = 1;
    sip_add_del.apid[0] = 202;
    sip_add_del.ldp = 2;
    sip_add_del.dpid[0] = 201;
    sip_add_del.dpid[1] = 213;
    url[0] = 0;
    satipc_get_pids(&ad, &sip_add_del, url, sizeof(url), 0);
    ASSERT(strcmp(url, "addpids=202&delpids=201,213") == 0,
           "addpids and delpids parameters must be separated by '&'");
    ASSERT(sip_add_del.lap == 0 && sip_add_del.ldp == 0,
           "pending add/del pids must be cleared after building the URL");

    // add-only must not gain a separator
    satipc sip_add = {};
    sip_add.lap = 2;
    sip_add.apid[0] = 2211;
    sip_add.apid[1] = 2212;
    url[0] = 0;
    satipc_get_pids(&ad, &sip_add, url, sizeof(url), 0);
    ASSERT(strcmp(url, "addpids=2211,2212") == 0,
           "add-only URL must be plain addpids=");

    // del-only must not gain a leading separator
    satipc sip_del = {};
    sip_del.ldp = 1;
    sip_del.dpid[0] = 18;
    url[0] = 0;
    satipc_get_pids(&ad, &sip_del, url, sizeof(url), 0);
    ASSERT(strcmp(url, "delpids=18") == 0,
           "del-only URL must be plain delpids=");

    return 0;
}

int test_satipc_reply_empty_buffer_ignored() {
    adapter ad = {};
    satipc sip = {};
    adapter *saved_a = a[0];
    satipc *saved_sip = satip[0];
    int sp[2];
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair failed");

    ad.id = 0;
    ad.enabled = 1;
    sip.enabled = 1;
    a[0] = &ad;
    satip[0] = &sip;
    int id = sockets_add(sp[0], NULL, 0, TYPE_TCP, NULL, NULL, NULL);
    ASSERT(id >= 0, "sockets_add failed");
    sockets *s = get_sockets(id);
    static unsigned char empty[1] = {0};
    s->buf = empty;
    s->lbuf = sizeof(empty);
    s->rlen = 0;
    s->flags = 0;
    satipc_reply(s);
    ASSERT_EQUAL(s->flags, 0, "empty buffer must not grow the socket buffer");
    ASSERT(s->buf == empty, "empty buffer must leave the socket buffer alone");
    sockets_del(id);
    close(sp[1]);
    a[0] = saved_a;
    satip[0] = saved_sip;
    return 0;
}

static void send_rtsp_reply(sockets *s, char *buf, const char *reply) {
    strcpy(buf, reply);
    s->rlen = static_cast<int>(strlen(buf));
    satipc_reply(s);
}

static int queue_has(uint16_t *q, int n, int pid) {
    for (int i = 0; i < n; i++)
        if (q[i] == pid)
            return 1;
    return 0;
}

// Cancelling a queued pid must drop only that pid; the swap
// must move the last valid entry, not read past it.
int test_satipc_cancel_keeps_queued_pids() {
    adapter ad = {};
    ad.id = 0;
    ad.err = 0;
    satipc *saved_sip = satip[0];

    satipc sip_add = {};
    sip_add.enabled = 1;
    satip[0] = &sip_add;
    satipc_set_pid(&ad, 100);
    satipc_set_pid(&ad, 200);
    satipc_set_pid(&ad, 300);
    satipc_del_filters(&ad, 100, 100);
    ASSERT(sip_add.lap == 2, "cancel shrinks the add queue by one");
    ASSERT(queue_has(sip_add.apid, sip_add.lap, 200), "keeps pid 200");
    ASSERT(queue_has(sip_add.apid, sip_add.lap, 300), "keeps pid 300");

    satipc sip_del = {};
    sip_del.enabled = 1;
    satip[0] = &sip_del;
    satipc_del_filters(&ad, 100, 400);
    satipc_del_filters(&ad, 100, 500);
    satipc_del_filters(&ad, 100, 600);
    satipc_set_pid(&ad, 400);
    ASSERT(sip_del.ldp == 2, "cancel shrinks the del queue by one");
    ASSERT(queue_has(sip_del.dpid, sip_del.ldp, 500), "keeps pid 500");
    ASSERT(queue_has(sip_del.dpid, sip_del.ldp, 600), "keeps pid 600");

    satip[0] = saved_sip;
    return 0;
}

// satip_close_device() runs under the adapter lock, so it must leave the
// sockets to the poller, detached from the adapter, and hand over ad->fe.
int test_satip_close_device_defers_sockets() {
    adapter ad = {};
    satipc sip = {};
    adapter *saved_a = a[0];
    satipc *saved_sip = satip[0];
    int rtsp[2], rtcp[2];
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, rtsp) == 0, "socketpair failed");
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, rtcp) == 0, "socketpair failed");

    ad.id = 0;
    ad.enabled = 1;
    sip.enabled = 1;
    a[0] = &ad;
    satip[0] = &sip;
    // satip_close_device() skips id 0, which the server's listener holds
    int first =
        sockets_add(open("/dev/null", O_RDONLY), NULL, -1, 0, NULL, NULL, NULL);
    ad.fe = rtsp[0];
    ad.fe_sock = sockets_add(rtsp[0], NULL, 0, TYPE_TCP, NULL, NULL, NULL);
    sip.rtcp_sock = sockets_add(rtcp[0], NULL, 0, TYPE_TCP, NULL, NULL, NULL);
    ASSERT(ad.fe_sock > 0 && sip.rtcp_sock > 0, "sockets_add failed");
    int fe_sock = ad.fe_sock, rtcp_sock = sip.rtcp_sock;

    satip_close_device(&ad);
    ASSERT_EQUAL(ad.fe, -1, "ad->fe would be closed twice");
    for (int id : {fe_sock, rtcp_sock}) {
        sockets *s = get_sockets(id);
        ASSERT(s != NULL, "socket deleted under the adapter lock");
        ASSERT_EQUAL(s->force_close, 1, "socket not left to the poller");
        ASSERT_EQUAL(s->sid, -1, "socket still attached to the adapter");
        sockets_del(id);
    }
    ASSERT(fcntl(rtsp[0], F_GETFD) == -1, "RTSP handle not closed");
    sockets_del(first);
    close(rtsp[1]);
    close(rtcp[1]);
    a[0] = saved_a;
    satip[0] = saved_sip;
    return 0;
}

int test_satipc_reject_teardown_then_retry() {
    adapter ad = {};
    satipc sip = {};
    sockets s = {};
    char buf[512];
    adapter *saved_a = a[0];
    satipc *saved_sip = satip[0];

    ad.id = 0;
    ad.enabled = 1;
    ad.tp.clear();
    ad.tp.freq = 11362000;
    ad.sid_cnt = 1;
    ad.sock = -1;
    ad.fe_sock = -1;
    sip.enabled = 1;
    sip.state = SATIP_STATE_PLAY;
    sip.stream_id = 308;
    strcpy(sip.session, "EDCD7C81");
    a[0] = &ad;
    satip[0] = &sip;

    s.sid = 0;
    s.id = 1;
    s.sock = -1;
    s.buf = (unsigned char *)buf;

    // 503 to PLAY releases the session, then retries like 454
    send_rtsp_reply(&s, buf,
                    "RTSP/1.0 503 Service Unavailable\r\nCSeq: 110\r\n\r\n");
    ASSERT(ad.err == 0, "503 must not flag the adapter in error");
    ASSERT(sip.state == SATIP_STATE_TEARDOWN, "503 must move to TEARDOWN");
    ASSERT(sip.stream_id == -1, "TEARDOWN must drop the stream");

    // The TEARDOWN reply restarts the session with a fresh SETUP
    sip.ignore_packets = false;
    send_rtsp_reply(&s, buf, "RTSP/1.0 200 OK\r\nCSeq: 111\r\n\r\n");
    ASSERT(sip.state == SATIP_STATE_SETUP,
           "TEARDOWN reply must restart the session");
    ASSERT(sip.ignore_packets, "a fresh SETUP must follow the teardown");

    // 503 with no session retries the SETUP at once
    sip.stream_id = -1;
    sip.state = SATIP_STATE_SETUP;
    sip.ignore_packets = false;
    send_rtsp_reply(&s, buf,
                    "RTSP/1.0 503 Service Unavailable\r\nCSeq: 112\r\n\r\n");
    ASSERT(sip.state == SATIP_STATE_SETUP,
           "503 without session must retry SETUP");
    ASSERT(sip.ignore_packets, "SETUP must go out right after the 503");

    // 503 while in error stays parked
    ad.err = 1;
    sip.state = SATIP_STATE_SETUP;
    sip.ignore_packets = false;
    send_rtsp_reply(&s, buf,
                    "RTSP/1.0 503 Service Unavailable\r\nCSeq: 113\r\n\r\n");
    ASSERT(sip.state == SATIP_STATE_INACTIVE,
           "503 must not retry while in error");
    ASSERT(!sip.ignore_packets, "no SETUP may follow while in error");

    // TEARDOWN completing while in error must not restart the session
    ad.err = 0;
    sip.state = SATIP_STATE_PLAY;
    sip.stream_id = 310;
    strcpy(sip.session, "AA112233");
    send_rtsp_reply(&s, buf,
                    "RTSP/1.0 503 Service Unavailable\r\nCSeq: 114\r\n\r\n");
    ASSERT(sip.state == SATIP_STATE_TEARDOWN, "503 must move to TEARDOWN");
    ad.err = 1; // error raised while the TEARDOWN was in flight
    sip.ignore_packets = false;
    send_rtsp_reply(&s, buf, "RTSP/1.0 200 OK\r\nCSeq: 115\r\n\r\n");
    ASSERT(sip.state == SATIP_STATE_INACTIVE,
           "TEARDOWN reply must park the adapter while in error");
    ASSERT(!sip.ignore_packets, "no SETUP may restart while in error");

    // 454 without error still restarts the session (expiry recovery)
    ad.err = 0;
    sip.state = SATIP_STATE_PLAY;
    sip.stream_id = 309;
    send_rtsp_reply(&s, buf,
                    "RTSP/1.0 454 Session Not Found\r\nCSeq: 116\r\n\r\n");
    ASSERT(sip.state == SATIP_STATE_SETUP,
           "454 must restart the session when healthy");

    // 454 while in error stays parked
    ad.err = 1;
    sip.state = SATIP_STATE_INACTIVE;
    sip.ignore_packets = false;
    send_rtsp_reply(&s, buf,
                    "RTSP/1.0 454 Session Not Found\r\nCSeq: 117\r\n\r\n");
    ASSERT(sip.state == SATIP_STATE_INACTIVE,
           "454 must not restart while in error");
    ASSERT(!sip.ignore_packets, "no SETUP may follow while in error");

    a[0] = saved_a;
    satip[0] = saved_sip;
    return 0;
}

int main() {
    opts.log = 1;
    opts.debug = 255;
    strcpy(thread_info[thread_index].thread_name, "test_satipc");

    TEST_FUNC(test_get_s2_url_multistream_isi(),
              "test get_s2_url forwards ISI parameter");
    TEST_FUNC(test_get_s2_url_pls_mode_root(),
              "test get_s2_url forwards PLS code with ROOT mode");
    TEST_FUNC(test_get_s2_url_pls_mode_gold(),
              "test get_s2_url forwards PLS code with GOLD mode");
    TEST_FUNC(test_get_s2_url_no_multistream(),
              "test get_s2_url omits multistream params when unset");
    TEST_FUNC(test_satipc_emulating_server(),
              "test a ~ server from -s gets the PSI and EMM pids");
    TEST_FUNC(test_satip_getxml_data_parsing(),
              "test satip_getxml_data parses satipcap delivery systems");
    TEST_FUNC(test_satip_getxml_keeps_emulation(),
              "test the XML keeps the ~ of a server");
    TEST_FUNC(test_set_adapter_signal_short_tuner(),
              "testing a short tuner= string from the server");
    TEST_FUNC(test_tune_url_unknown_system(),
              "testing the tune string for an unknown system");
    TEST_FUNC(test_satipc_get_pids_emulated(),
              "test a ~ SAT>IP server gets the emulated pids, not all");
    TEST_FUNC(test_satipc_get_pids_add_and_del(),
              "test satipc_get_pids separates addpids/delpids with '&'");
    TEST_FUNC(test_satip_close_device_defers_sockets(),
              "testing satip_close_device leaves its sockets to the poller");
    TEST_FUNC(test_satipc_reject_teardown_then_retry(),
              "test rejected SETUP tears down and retries");
    TEST_FUNC(test_satipc_cancel_keeps_queued_pids(),
              "test cancelling a queued pid keeps the rest");
    TEST_FUNC(test_satipc_reply_empty_buffer_ignored(),
              "test satipc_reply ignores an empty buffer");

    fflush(stdout);
    free_all_adapters();
    return 0;
}
