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
#include "stream.h"
#include "adapter.h"
#include "api/symbols.h"
#include "dvb.h"
#include "minisatip.h"
#include "pmt.h"
#include "socketworks.h"
#include "srt.h"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <ranges>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifndef DISABLE_SRT
#include <srt/srt.h>
#endif

#include "utils/ticks.h"

#define DEFAULT_LOG LOG_STREAM

SegmentedPool<streams *, STREAMS_BUCKETS> streams_pool;
SMutex bw_mutex;
extern int tuner_s2, tuner_t, tuner_c, tuner_t2, tuner_c2;
int pmt_process_stream(adapter *ad);

streams *get_stream(int i) { return get_sid_nw(i); }

streams *get_sid1(int sid, const char *file, int line) {
    streams *s = get_sid_nw(sid);
    if (!s) {
        LOG("%s:%d get_sid returns NULL for s_id = %d", file, line, sid);
        return NULL;
    }
    return s;
}

char *describe_streams(sockets *s, std::string_view req, char *sbuf, int size) {
    char dad[1000], localhost[100];
    int sidf, do_play = 0, streams_enabled = 0;
    streams *sid;
    int do_all = 1;
    int is_ipv6 = 0;

    if (s->sid == -1 && req.contains('?'))
        setup_stream(req, s);

    sidf = get_session_id(s->sid);
    sid = get_sid(s->sid);
    if (sid)
        do_play = sid->do_play;

    get_sock_shost(s->sock, localhost, sizeof(localhost));
    is_ipv6 = strchr(localhost, ':') != NULL;

    snprintf(
        sbuf, static_cast<size_t>(size - 1),
        "v=0\r\no=- %010d %010d IN %s %s\r\ns=SatIPServer:1 %d,%d,%d\r\nt=0 "
        "0\r\n",
        sidf, sidf, is_ipv6 ? "IP6" : "IP4", localhost, tuner_s2,
        tuner_t + tuner_t2, tuner_c + tuner_c2);
    if (req.contains('?'))
        do_all = 0;

    auto stream_id_pos = req.find("stream=");
    if (stream_id_pos != std::string_view::npos) {
        do_all = 0;
        sid = get_sid(parse_int(req.substr(stream_id_pos + 7)) - 1);
        if (sid == NULL)
            return NULL;
    }

    if (do_all) {
        for (streams *sid2 : streams_pool) {
            int slen = static_cast<int>(strlen(sbuf));
            streams_enabled++;
            strlcatf(
                sbuf, size, slen,
                "m=video %d RTP/AVP 33\r\nc=IN IP4 "
                "0.0.0.0\r\na=control:stream=%d\r\na=fmtp:33 "
                "%s\r\na=%s\r\n",
                get_sockaddr_port(sid2->sa), sid2->id + 1,
                describe_adapter(sid2->id, sid2->adapter, dad, sizeof(dad)),
                sid2->do_play ? "sendonly" : "inactive");
            if (size - slen < 10)
                LOG_AND_RETURN(sbuf, "DESCRIBE BUFFER is full");
        }
    }
    if (!streams_enabled) {
        int slen = static_cast<int>(strlen(sbuf));
        int s_id = 1;
        char *tp;
        if (sid) {
            s_id = sid->sid + 1;
            do_play = sid->do_play;
            tp = describe_adapter(sid->sid, sid->adapter, dad, sizeof(dad));
        } else
            return NULL;

        strlcatf(sbuf, size, slen,
                 "m=video 0 RTP/AVP 33\r\nc=IN IP4 "
                 "0.0.0.0\r\na=control:stream=%d\r\na=fmtp:33 "
                 "%s\r\nb=AS:5000\r\na=%s\r\n",
                 s_id, tp, do_play ? "sendonly" : "inactive");
    }
    return sbuf;
}

// we need to keep the pids from SETUP and PLAY into sid->tp
void set_stream_parameters(int s_id, transponder *t) {
    streams *sid;

    sid = get_sid(s_id);
    if (!sid || !sid->enabled)
        return;

    copy_dvb_parameters(t, &sid->tp);
}

streams *setup_stream(std::string_view str, sockets *s) {
    streams *sid;

    transponder t;
    streams *exist_sid = (s->sid >= 0) ? get_sid(s->sid) : nullptr;
    if (exist_sid) {
        std::lock_guard<SMutex> lock(exist_sid->mutex);
        t = exist_sid->tp;
    }
    detect_dvb_parameters(str, &t);
    LOG("Setup stream sid %d parameters, sock_id %d, handle %d", s->sid, s->id,
        s->sock);
    if (!exist_sid) // create the stream
    {
        int s_id = streams_add();
        if (!(sid = get_sid(s_id)))
            LOG_AND_RETURN(NULL, "Could not add a new stream");

        std::lock_guard<SMutex> lock(sid->mutex);

        s->sid = s_id;
        sid->sock = s->sock;

        if (sid->st_sock == -1) {

            if (0 > (sid->st_sock = sockets_add(SOCK_TIMEOUT, NULL, sid->sid,
                                                TYPE_UDP, NULL, NULL,
                                                (socket_action)stream_timeout)))
                LOG_AND_RETURN(NULL,
                               "sockets_add failed for stream timeout sid %d",
                               sid->sid);
            sockets_timeout(sid->st_sock, 200);
        }

        LOG("Setup stream done: sid %d for sock %d handle %d", s_id, s->id,
            s->sock);
    }
    if (!(sid = get_sid(s->sid)))
        LOG_AND_RETURN(NULL,
                       "stream sid %d not enabled for sock_id %d handle %d",
                       s->sid, s->id, s->sock);

    std::lock_guard<SMutex> lock(sid->mutex);
    set_stream_parameters(s->sid, &t);
    sid->do_play = 0;
    sid->rtsp_error.clear();

    if (sid->adapter >= 0 &&
        !strncasecmp((const char *)s->buf, "SETUP", 5)) // SETUP after PLAY
    {
        int ad = sid->adapter;
        // Keep the adapter when only the PIDs change on the same mux
        bool same_mux = !compare_tunning_parameters(ad, &sid->tp) &&
                        fe_pin_matches_adapter(ad, &sid->tp);
        if (str.find("addpids") == std::string_view::npos &&
            str.find("delpids") == std::string_view::npos && !same_mux) {
            close_adapter_for_stream(sid->sid, ad, 0);
            sid->adapter = -1;
        }
    }

    return sid;
}

int start_play(streams *sid, sockets *s) {
    int a_id;
    adapter *ad;
    std::lock_guard<SMutex> lock(sid->mutex);
    // Drop any previous failure body so errors never echo stale text.
    sid->rtsp_error.clear();

    if (sid->type == 0 && s->type == TYPE_HTTP) {
        sid->type = STREAM_HTTP;
        sid->rsock = s->sock;
        sid->rsock_id = s->id;
        memcpy(&sid->sa, &s->sa, sizeof(s->sa));
    }

    if (sid->type == 0) {
        //			LOG("Assuming RTSP over TCP for stream %d, most
        // likely
        // transport was not specified", sid->sid); sid->type
        // =
        // STREAM_RTSP_TCP; 			sid->rsock = s->sock;
        LOG_AND_RETURN(-454,
                       "No Transport header was specified, for stream sid %d",
                       sid->sid);
    }

    LOG("Play for stream sid %d, type %d, rsock %d, adapter %d, sock_id %d, "
        "rsock_id %d, handle %d",
        s->sid, sid->type, sid->rsock, sid->adapter.load(), s->id,
        sid->rsock_id, s->sock);
    ad = get_adapter(sid->adapter);

    if (compare_tunning_parameters(
            sid->adapter,
            &sid->tp)) // close the adapter that is required to be closed
    {
        if (ad && !compare_slave_parameters(ad, &sid->tp)) {
            close_adapter_for_stream(sid->sid, ad->id, 0);
        }
        ad = get_adapter(sid->adapter);
    }
    // TO DO: if a slave adapter changes the band, pol or diseqc, detach it from
    // the adapter and find a new one for it the same applies to a stream from a
    // master adapter where there are already slave adapters using it.

    // check if the adapter is not valid or if a slave SID is trying to change
    // frequency
    if (!ad ||
        (compare_tunning_parameters(sid->adapter, &sid->tp) &&
         ad->master_sid !=
             sid->sid)) // associate the adapter only at play (not at setup)
    {
        if (sid->tp.sys.value_or(SYS_UNDEFINED) == SYS_UNDEFINED &&
            sid->tp.freq.value_or(0) ==
                0) // play streams with no real parameters ==>
                   // sending empty packets to the dest
        {
            sid->do_play = 1;
            LOG_AND_RETURN(
                0, "Tune requested with no real parameters, ignoring ...");
        }
        if (ad) {
            LOG("slave stream tuning to a new frequency, finding a new "
                "adapter");
            close_adapter_for_stream(sid->sid, ad->id, 0);
        }
        a_id = get_free_adapter(&sid->tp);
        LOG("Got adapter %d on sid %d socket %d", a_id, sid->sid, s->id);
        if (a_id < 0) {
            std::string oor = out_of_range_attrs(&sid->tp);
            if (!oor.empty()) {
                sid->rtsp_error = "Out-of-Range: " + oor;
                return -403;
            }
            sid->rtsp_error = "No-More: frontends";
            return -503;
        }
        sid->adapter = a_id;
        set_adapter_for_stream(sid->sid, a_id);
    }
    int par = set_adapter_parameters(sid->adapter, s->sid, &sid->tp);
    if (par == -2) {
        sid->rtsp_error = "No-More: frontends";
        return -503;
    }
    if (par < 0) {
        sid->rtsp_error = "No-More: pids";
        return -503;
    }

    if (get_socket_thread(sid->st_sock) == get_tid()) {
        ad = get_adapter(sid->adapter);

        // the stream timeout thread will be running in the same thread with the
        // adapter
        if (ad)
            set_socket_thread(sid->st_sock, get_socket_thread(ad->sock));
    }
    bool pids_empty_or_zero =
        sid->tp.pids.empty() ||
        (sid->tp.pids.size() == 1 && sid->tp.pids.contains(0));
    if (pids_empty_or_zero)
        s->flush_enqued_data = 1;
    sid->do_play = 1;
    if (s->type != TYPE_HTTP)
        sid->start_streaming = 0;

    ad = get_adapter(sid->adapter);
    if (ad && ad->do_tune)
        s->flush_enqued_data = 1;

    return tune(sid->adapter, s->sid);
}

int close_stream_for_socket(sockets *s) {
    streams *sid = get_sid(s->sid);
    LOG("%s: start close_stream_for_socket for id %d %p", __FUNCTION__, s->sid,
        static_cast<void *>(sid));
    if (sid)
        sid->timeout = 1;
    return 0;
}

int close_stream(int i) {
    LOG("closing stream %d", i);
    if (i < 0 || i >= MAX_STREAMS)
        return 0;

    streams *sid = streams_pool[static_cast<size_t>(i)];
    if (!sid)
        return 0;
    int ad, rsock_id, type, rtcp_sock, rtcp, st_sock, rsock;
    [[maybe_unused]] int srt_sock; // only read when SRT is enabled
    { // Disable under own lock; never hold it across adapter calls.
        std::lock_guard<SMutex> lock(sid->mutex);
        if (!sid->enabled)
            return 0;
        sid->enabled = 0;
        ad = sid->adapter;
        rsock_id = sid->rsock_id;
        type = sid->type;
        srt_sock = sid->srt_sock;
        rtcp_sock = sid->rtcp_sock;
        rtcp = sid->rtcp;
        st_sock = sid->st_sock;
        rsock = sid->rsock;
    }

    // Detach the sockets before the poller threads start deleting them
    sockets_del_for_sid(i);

    sockets_set_flush_enqued_data(rsock_id);
    if (type == STREAM_RTSP_UDP && rsock_id > 0) {
        LOG("Closing RTP sock %d handle %d", rsock_id, rsock);
        sockets_force_close(rsock_id);
    }
#ifndef DISABLE_SRT
    if (type == STREAM_RTSP_SRT && srt_sock > 0)
        srt_pending_return(srt_sock, sid->srt_streamid);
#endif

    if (rtcp_sock > 0 || rtcp > 0) {
        LOG("Closing RTCP sock %d handle %d", rtcp_sock, rtcp);
        sockets_force_close(rtcp_sock);
    }

    if (st_sock > 0)
        sockets_force_close(st_sock);

    if (ad >= 0)
        close_adapter_for_stream(i, ad, 1);

    // Exclusive now (disabled, unclaimable): cleanup needs no lock.
    sid->adapter = -1;
    sid->start_streaming = 0;
    sid->timeout = 0;
    sid->rsock = -1;
    sid->srt_sock = -1;
    sid->rtcp_sock = -1;
    sid->rtcp = -1;
    sid->st_sock = -1;
    sid->allocated = false;

    LOG("closed stream %d", i);
    return 0;
}

static int decode_transport_srt([[maybe_unused]] streams *sid,
                                [[maybe_unused]] std::string_view arg) {
#ifndef DISABLE_SRT
    if (!srt_listener_is_init())
        LOG_AND_RETURN(-1, "SRT listener not initialized");
    // Parse streamid from Transport header: RTP/AVP/SRT;srt_streamid=<id>
    std::string transport_str(arg);
    std::string streamid;
    auto pos = transport_str.find("srt_streamid=");
    if (pos != std::string::npos) {
        auto val_start = pos + 13; // strlen("srt_streamid=")
        auto val_end = transport_str.find(';', val_start);
        streamid = transport_str.substr(val_start, val_end == std::string::npos
                                                       ? std::string::npos
                                                       : val_end - val_start);
    }
    if (streamid.empty())
        LOG_AND_RETURN(-1, "SRT transport missing srt_streamid= parameter");

    sid->type = STREAM_RTSP_SRT;

    // Re-PLAY with the same transport: the pending entry was consumed by
    // the first PLAY, so reuse the attached socket while it is connected.
    if (sid->srt_streamid == streamid &&
        srt_socket_is_connected(sid->srt_sock)) {
        LOG("SRT stream setup for sid %d, srt_streamid='%s', srt_sock=%d "
            "(reused)",
            sid->sid, streamid.c_str(), sid->srt_sock);
        return 0;
    }

    // Try to take SRT socket from pending map (may have been queued by accept)
    SRTSOCKET srt_sock = srt_pending_take(streamid);
    if (srt_sock == SRT_INVALID_SOCK)
        LOG_AND_RETURN(
            -1, "Failed finding pending SRT socket for sid %d, srt_streamid %s",
            sid->sid, streamid.c_str());

    // Replacing the transport: hand the previous socket back to the pool
    // (closes it when no longer connected) instead of leaking it.
    if (sid->srt_sock > 0 && sid->srt_sock != srt_sock)
        srt_pending_return(sid->srt_sock, sid->srt_streamid);
    sid->srt_streamid = streamid;
    sid->srt_sock = srt_sock;
    LOG("SRT stream setup for sid %d, srt_streamid='%s', srt_sock=%d "
        "(from pending)",
        sid->sid, sid->srt_streamid.c_str(), sid->srt_sock);
    return 0;
#else
    LOG0("SRT not supported, install libsrt-openssl-dev");
    return -1;
#endif
}

// True when both numeric addresses parse as the same IP family.
static bool same_ip_family(const char *first, const char *second) {
    struct in_addr a4, b4;
    bool a_is_4 = inet_pton(AF_INET, first, &a4) == 1;
    if (a_is_4 != (inet_pton(AF_INET, second, &b4) == 1))
        return false;
    if (a_is_4)
        return true;
    struct in6_addr a6, b6;
    return inet_pton(AF_INET6, first, &a6) == 1 &&
           inet_pton(AF_INET6, second, &b6) == 1;
}

int decode_transport(sockets *s, std::string_view arg, char *default_rtp,
                     int start_rtp) {
    char ra[50];
    rtp_prop p;
    streams *sid = get_sid(s->sid);
    if (!sid) {
        LOG("Error: No stream to set transport to, sock_id %d, arg %.*s ",
            s->id, !arg.empty() ? (int)arg.size() : 4,
            !arg.empty() ? arg.data() : "NULL");
        return -1;
    }
    std::unique_lock<SMutex> lock(sid->mutex);
    memset(&p, 0, sizeof(p));
    if (!arg.empty()) {
        if (arg.contains("RTP/AVP/SRT")) {
            LOG("Assuming SRT transport for stream sid %d, arg %.*s", sid->sid,
                (int)arg.size(), arg.data());
            return decode_transport_srt(sid, arg);
        }
        if (arg.contains("RTP/AVP/TCP")) {
            LOG("Assuming RTSP over TCP for stream sid %d, arg %.*s", sid->sid,
                (int)arg.size(), arg.data());
            sid->type = STREAM_RTSP_TCP;
            sid->rsock = s->sock;
            sid->rsock_id = s->id;
            memcpy(&sid->sa, &s->sa, sizeof(s->sa));
            if (!set_linux_socket_nonblock(s->sock))
                s->nonblock = 1;
            if (opts.output_buffer > 0)
                set_socket_send_buffer(s->sock, opts.output_buffer);
            return 0;
        }

        auto arg2 = split(arg, ';');
        for (auto it = arg2.rbegin(); it != arg2.rend(); ++it) {
            const auto &token = *it;
            if (token == "multicast")
                p.type = TYPE_MCAST;
            if (token == "unicast")
                p.type = TYPE_UNICAST;
            if (token.size() >= 4 && token.substr(0, 4) == "ttl=")
                p.ttl = parse_int(token.substr(4));
            if (token.size() >= 12 && token.substr(0, 12) == "client_port=")
                p.port = parse_int(token.substr(12));
            if (token.size() >= 5 && token.substr(0, 5) == "port=")
                p.port = parse_int(token.substr(5));
            if (token.size() >= 12 && token.substr(0, 12) == "destination=") {
                std::string dest_str(token.substr(12));
                safe_strncpy(p.dest, dest_str.c_str());
            }
        }
    }
    if (default_rtp)
        safe_strncpy(p.dest, default_rtp);
    if (!p.dest[0] && p.type == TYPE_UNICAST)
        get_sockaddr_host(s->sa, p.dest, sizeof(p.dest) - 1);
    if (!p.dest[0])
        safe_strncpy(p.dest, opts.disc_host);
    if (p.port == 0)
        p.port = start_rtp;
    LOG("decode_transport ->type %d, ttl %d new socket to: %s:%d", p.type,
        p.ttl, p.dest, p.port);
    if (sid->type != 0) {
        if (sid->type == STREAM_RTSP_UDP && sid->rsock >= 0) {
            int oldport = get_stream_rport(sid->sid);
            char *oldhost = get_stream_rhost(sid->sid, ra, sizeof(ra) - 1);

            if (p.port == oldport && !strcmp(p.dest, oldhost))
                LOG("Transport for this connection is already setup to "
                    "%s:%d, "
                    "leaving "
                    "as it is: sid = %d, handle %d",
                    p.dest, p.port, sid->sid, sid->rsock)
            else {
                LOG("Stream has already a transport header associated with "
                    "it "
                    "to %s:%d "
                    "- sid = %d type = %d, closing %d",
                    oldhost, oldport, sid->sid, sid->type, sid->rsock);
                int old_rsock_id = sid->rsock_id;
                sid->rsock = -1;
                sid->rsock_id = -1;
                sid->type = 0;
                // The demux thread locks the RTP socket before the stream, so
                // delete the old socket with the stream unlocked.
                lock.unlock();
                sockets_del(old_rsock_id);
                lock.lock();
                if (!sid->enabled)
                    LOG_AND_RETURN(-1,
                                   "stream %d closed while changing transport",
                                   sid->sid);
            }
        }
    }

    if (sid->type == 0) {
        USockAddr sa;
        char src_ip[MAX_HOST] = "";
        // Unicast keeps --bind; multicast keeps the old path.
        char *rtp_src = bind_dev_ip();
        if (p.type != TYPE_MCAST && opts.bind)
            rtp_src = opts.bind;
        // Prefer RTSP-local over --bind: equal when --bind is specific,
        // better for ANY/hostname, and fixes the no-flags case.
        if (p.type != TYPE_MCAST && s->sock >= 0 &&
            strcmp(get_sock_shost(s->sock, src_ip, sizeof(src_ip)), "none") &&
            same_ip_family(src_ip, p.dest))
            rtp_src = src_ip;

        sid->type = STREAM_RTSP_UDP;
        if (sid->rtcp_sock > 0 || sid->rtcp) {
            sockets_del(sid->rtcp_sock);
            sid->rtcp_sock = -1;
            sid->rtcp = -1;
        }

        if ((sid->rsock =
                 udp_bind_connect(rtp_src, opts.start_rtp + (sid->sid * 2),
                                  p.dest, p.port, &sid->sa)) < 0)
            LOG_AND_RETURN(-1,
                           "decode_transport failed: UDP connection on rtp "
                           "port to %s:%d failed",
                           p.dest, p.port);

        if ((sid->rsock_id =
                 sockets_add(sid->rsock, &sid->sa, sid->sid, TYPE_RTP, NULL,
                             (socket_action)close_stream_for_socket, NULL)) < 0)
            LOG_AND_RETURN(-1, "RTP sockets_add failed");

        if (opts.output_buffer > 0)
            set_socket_send_buffer(sid->rsock, opts.output_buffer);
        set_socket_dscp(sid->rsock, IPTOS_DSCP_EF, 7);

        if ((sid->rtcp =
                 udp_bind_connect(rtp_src, opts.start_rtp + (sid->sid * 2) + 1,
                                  p.dest, p.port + 1, &sa)) < 1)
            LOG_AND_RETURN(
                -1,
                "decode_transport failed: UDP connection on rtcp port to "
                "%s:%d failed",
                p.dest, p.port + 1);

        set_linux_socket_timeout(sid->rtcp);
        set_socket_dscp(sid->rtcp, IPTOS_DSCP_EF, 6);

        if ((sid->rtcp_sock = sockets_add(sid->rtcp, &sa, sid->sid, TYPE_RTCP,
                                          (socket_action)rtcp_confirm, NULL,
                                          NULL)) < 0) // read rtcp
            LOG_AND_RETURN(-1, "RTCP sockets_add failed");

        for (streams *sid2 : streams_pool)
            if (sid2->id != sid->sid &&
                get_sockaddr_port(sid2->sa) == get_sockaddr_port(sid->sa)) {
                char h1[100], h2[100];
                get_sockaddr_host(sid->sa, h1, sizeof(h1));
                get_sockaddr_host(sid2->sa, h2, sizeof(h2));
                if (!strncmp(h1, h2, sizeof(h1))) {
                    LOG("Detected stream with the same destination as sid "
                        "%d: "
                        "sid %d -> "
                        "%s:%d, aid: %d",
                        sid->sid, sid2->id, p.dest, p.port,
                        sid2->adapter.load());
                    close_stream(sid2->id);
                }
            }
    }

    return 0;
}

int streams_add() {
    streams *ss = streams_pool.obtain();
    if (!ss)
        LOG_AND_RETURN(-1, "streams_add failed");
    int i = ss->id;
    std::lock_guard<SMutex> lock(ss->mutex);
    ss->sid = i;
    ss->adapter = -1;
    ss->rtsp_error.clear();
    ss->rsock = -1;
    ss->rsock_id = -1;
    ss->type = 0;
    ss->do_play = 0;
    ss->sp = ss->sb = 0;
    ss->tp.clear();
    ss->useragent[0] = 0;
    ss->len = 0;
    ss->st_sock = -1;
    ss->srt_sock = SRT_INVALID_SOCK;
    /* coverity[DC.WEAK_CRYPTO] */
    ss->ssrc = static_cast<int>(random());
    ss->timeout = opts.timeout_sec;
    ss->seq = 0;
    ss->wtime = ss->rtcp_wtime = ss->rtime = getTick();
    ss->enabled = 1;

    return i;
}

int streams_full() {
    // Iteration covers the live range; unpublished slots count as free.
    if (streams_pool.size() < MAX_STREAMS)
        return 0;
    size_t n = std::min(streams_pool.size(), streams_pool.capacity());
    for (size_t index = 0; index < n; ++index) {
        streams *sid = streams_pool[index];
        if (!sid || !sid->enabled)
            return 0;
    }
    return 1;
}

int
// close all streams for adapter, excepting except
close_streams_for_adapter(int ad, int except) {
    if (ad < 0)
        return 0;
    for (streams *sid : streams_pool)
        if (sid->adapter == ad)
            if (except < 0 || except != sid->id)
                close_stream(sid->id);
    return 0;
}

// Counted by the stream and adapter threads, read by calculate_bw()
std::atomic<int64_t> bw, bw_dmx, buffered_bytes, dropped_bytes, nsecs;
std::atomic<uint32_t> reads, writes, failed_writes;
int64_t tbw, bwtt;

int64_t c_tbw, c_bw, c_bw_dmx, c_buffered, c_tt, c_dropped, c_ns_read;
uint32_t c_reads, c_writes, c_failed_writes;

uint64_t last_sd;

size_t enqueue_rtp_header(streams *sid, struct iovec *iov, int liov,
                          int iiov_rtp_header, char *rtp_buf) {
    int i;
    size_t total_len = 0, len = 0;
    struct timespec ts;
    uint32_t timestamp;

    for (i = iiov_rtp_header + 1; i < liov; i++)
        total_len += iov[i].iov_len;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    timestamp = static_cast<uint32_t>(
        (uint32_t)(90000 *
                   ((ts.tv_sec * 1000000ll + ts.tv_nsec / 1000) / 1000000ll)) +
        (9 * ((ts.tv_sec * 1000000ll + ts.tv_nsec / 1000) % 1000000ll)) /
            100); // 90 kHz Clock

    if (sid->type == STREAM_RTSP_TCP) {
        rtp_buf[0] = 0x24;
        rtp_buf[1] = 0;
        copy16(rtp_buf, 2, total_len + 12);
        len = 4;
    }

    copy16(rtp_buf, len + 0, (uint32_t)0x8021);
    uint16_t seq = sid->seq; // one read: copy16() evaluates its value twice
    copy16(rtp_buf, len + 2, seq);
    copy32(rtp_buf, len + 4, timestamp);
    copy32(rtp_buf, len + 8, sid->ssrc);
    len += 12;
    iov[iiov_rtp_header].iov_base = rtp_buf;
    iov[iiov_rtp_header].iov_len = len;
    sid->seq = (seq + 1) & 0xFFFF; // rollover

    return len;
}

int send_rtcp(int s_id, int64_t ctime) {
    int rv = 0;
    size_t len, total_len = 0;
    char dad[1000];
    char ra[50];
    unsigned char rtcp_buf[1600];
    unsigned char *rtcp = rtcp_buf + 4;
    streams *sid = get_sid(s_id);
    unsigned long long ntp;
    struct timeval tv;

    if (!sid)
        LOG_AND_RETURN(0, "Stream sid is null for s_id %d", s_id);

    gettimeofday(&tv, NULL);
    ntp = (((unsigned long long)tv.tv_sec + 2208988800ULL) << 32) |
          (((unsigned long long)tv.tv_usec << 32) / 1000000ULL);

    char *description = describe_adapter(s_id, sid->adapter, dad, sizeof(dad));
    size_t la = strlen(description);
    if (la > sizeof(rtcp_buf) - 78)
        la = sizeof(rtcp_buf) - 80;
    len = la + 16;
    if (len % 4 > 0)
        len = len - (len % 4) + 4;
    //      LOG("send_rtcp (sid: %d)-> %s",s_id,a);
    // rtp header
    rtcp[0] = 0x80; // Begin Sender Report
    rtcp[1] = 0xC8;
    rtcp[2] = 0;
    rtcp[3] = 6;
    copy32(rtcp, 4, sid->ssrc);
    copy32(rtcp, 8, (int)(ntp >> 32));
    copy32(rtcp, 12, ctime);
    copy32(rtcp, 16, sid->wtime);
    copy32(rtcp, 20, sid->sp);
    copy32(rtcp, 24, sid->sb);
    rtcp[28] = 0x81; // Begin Source Description
    rtcp[29] = 0xCA;
    rtcp[30] = 0;
    rtcp[31] = 5;
    copy32(rtcp, 32, sid->ssrc);
    rtcp[36] = 1;
    rtcp[37] = 10;
    rtcp[38] = 'm';
    rtcp[39] = 'i';
    rtcp[40] = 'n';
    rtcp[41] = 'i';
    rtcp[42] = 's';
    rtcp[43] = 'a';
    rtcp[44] = 't';
    rtcp[45] = 'i';
    rtcp[46] = 'p';
    copy32(rtcp, 47, 0);
    rtcp[51] = 0;
    rtcp[52] = 0x80;
    rtcp[53] = 0xCC;
    copy16(rtcp, 54, ((la + 16 + 3) / 4) - 1);
    copy32(rtcp, 56, sid->ssrc);
    rtcp[60] = 'S';
    rtcp[61] = 'E';
    rtcp[62] = 'S';
    rtcp[63] = '1';
    rtcp[64] = 0;
    rtcp[65] = 0;
    copy16(rtcp, 66, la);
    memcpy(rtcp + 68, description, la);
    memset(rtcp + 68 + la, 0, 4); // padding to the next 32-bit word
    total_len = len + 52;
    if (sid->type == STREAM_RTSP_UDP)
        rv = sockets_write(sid->rtcp_sock, rtcp, total_len);
    else {
        rtcp_buf[0] = 0x24;
        rtcp_buf[1] = 1;
        copy16(rtcp_buf, 2, total_len);
        total_len += 4;
        rv = sockets_write(sid->rsock_id, rtcp_buf, total_len);
    }

    sid->rtcp_wtime = ctime;
    DEBUGM("%s: sent %zu bytes for sid %d, handle %d seq %d => %s:%d",
           __FUNCTION__, total_len, sid->sid, sid->rsock, sid->seq - 1,
           get_stream_rhost(sid->sid, ra, sizeof(ra)),
           get_stream_rport(sid->sid));

    //	sid->sp = 0;
    //	sid->sb = 0;
    return rv;
}

int flush_stream(streams *sid, struct iovec *iov, int iiov, int64_t ctime) {
    int rv = 0;
    char ra[50];

#ifndef DISABLE_SRT
    if (sid->type == STREAM_RTSP_SRT) {
        // Send raw TS data over SRT, chunked to max MAX_UDP_PACKET_SIZE bytes
        // (7 * 188)
        int srt_failed = 0;
        for (int i = 0; i < iiov && !srt_failed; i++) {
            const char *data = (const char *)iov[i].iov_base;
            int remaining = static_cast<int>(iov[i].iov_len);
            while (remaining > 0 && !srt_failed) {
                int chunk = remaining > MAX_UDP_PACKET_SIZE
                                ? MAX_UDP_PACKET_SIZE
                                : remaining;
                int sent = srt_send(sid->srt_sock, data, chunk);
                if (sent > 0) {
                    rv += sent;
                    data += sent;
                    remaining -= sent;
                } else {
                    LOG("SRT send failed for sid %d: %s", sid->sid,
                        srt_getlasterror_str());
                    sid->timeout = 1;
                    srt_failed = 1;
                }
            }
        }
        if (rv > 0) {
            bw += rv;
            writes++;
        } else if (srt_failed) {
            failed_writes++;
        }
    } else
#endif
    {
        rv = sockets_writev(sid->rsock_id, iov, iiov);
    }

    if (rv > 0 && sid->start_streaming == 0) {
        sid->start_streaming = 1;
        LOG("Start streaming for stream sid %d, len %d to handle %d => "
            "%s:%d",
            sid->sid, rv, sid->rsock,
            get_stream_rhost(sid->sid, ra, sizeof(ra)),
            get_stream_rport(sid->sid));
    }

    DEBUGM("%s: sent %d bytes for sid %d, handle %d, sock_id %d, seq %d => "
           "%s:%d",
           __FUNCTION__, rv, sid->sid, sid->rsock, sid->rsock_id,
           sid->seq.load(), get_stream_rhost(sid->sid, ra, sizeof(ra)),
           get_stream_rport(sid->sid));

    sid->wtime = ctime;
    sid->len = 0;

    if (rv > 0) {
        sid->sp++;
        sid->sb += static_cast<uint32_t>(rv);
    }
    return rv;
}

#undef DEFAULT_LOG
#define DEFAULT_LOG LOG_DMX

int check_new_transponder(adapter *ad, int rlen) {
    unsigned char *b;
    int tid = 0;
    int i;

    for (i = 0; i < rlen; i += 188) {
        b = ad->buf + i;
        if (b[0] == 0x47 && b[1] == 0x40 &&
            b[2] == 0) // pid 0, calculate transponder_id
        {
            tid = b[8] * 256 + b[9];
            if (tid != ad->wait_transponder_id) {
                ad->wait_transponder_id = tid;
                LOG("Got the new transponder %04X %d, position %d, %jd ms "
                    "after tune",
                    tid, tid, i, getTick() - ad->tune_time);
                memmove(ad->buf, ad->buf + i, static_cast<size_t>(rlen - i));
                return rlen - i;
            } else
                LOGM("Got old transponder id %04X %d, position %d, %jd ms "
                     "after tune",
                     tid, tid, i, getTick() - ad->tune_time);
        }
    }
    return 0;
}

int check_cc(adapter *ad) {
    int i;
    int cc, cc_before;
    SPid *p;
    int pid;
    int packet_no_sid = 0;
    unsigned char *b;

    if ((p = find_pid(ad->id, 8192)))
        return 0;

    for (i = 0; i < ad->rlen; i += DVB_FRAME) {
        b = ad->buf + i;
        if (b[1] & 0x80)
            continue;

        pid = PID_FROM_TS(b);
        if (pid == 8191)
            continue;

        if ((opts.debug & LOG_DMX) == LOG_DMX)
            _dump_packets("check_cc -> ", b, 188, i);

        p = find_pid(ad->id, pid);

        if ((!p)) {
            LOGM("%s: pid %03d not found", __FUNCTION__, pid);
            ad->pid_err++;
            packet_no_sid++;
            continue;
        }

        p->packets++;

        if (b[3] & 0x10) {
            cc_before = p->cc;
            cc = b[3] & 0xF;
            if (p->cc < 0 || p->cc > 15)
                p->cc = cc;
            else
                p->cc = (p->cc + 1) % 16;

            if (p->cc != cc) {
                LOG("PID Continuity error (adapter %d, pos %d): pid: %03d, "
                    "Expected "
                    "CC: %X, Actual CC: %X, CC Before %X %s",
                    ad->id, i / DVB_FRAME, pid, p->cc, cc, cc_before,
                    (b[3] & 0x80) ? "encrypted" : "");
                p->cc_err++;
            }
            p->cc = cc;
        }
        if (p->sid.size() == 0)
            packet_no_sid++;
#ifdef CRC_TS
        if (p) {
            char buf[1024];
            int len = 0, i;
            uint32_t crc = crc_32(b, 188);
            p->crc ^= crc;
            if (p->count + 1 >= CRC_TS) {
                hexdump("packet", b, 188);
                LOG("pid %d cnt %d count %d cc %d err %d crc %08X ", p->pid,
                    p->packets, p->count, p->cc, p->cc_err, p->crc);
                //			LOG("count %d", p->cnt);
                p->count = 0;
                p->cc_crc = 0;
            }

            if ((p->count < 15) && (p->cc == 0))
                p->crc = 0;
            if (p->cc == 0 && ((CRC_TS % 16) == 0)) {
                LOG("Reseting count from %d, CRC_TS %d", p->count, CRC_TS);
                p->count = 0;
            }
            p->count++;
        }
#endif
    }
    return packet_no_sid;
}

void check_cc2(adapter *ad) {
    int i;
    int cc, cc_before;
    SPid *p;
    int pid;
    unsigned char *b;

    if ((p = find_pid(ad->id, 8192)))
        return;

    for (i = 0; i < ad->rlen; i += DVB_FRAME) {
        b = ad->buf + i;
        if (b[1] & 0x80)
            continue;

        pid = PID_FROM_TS(b);
        if (pid == 8191)
            continue;

        if ((opts.debug & LOG_DMX) == LOG_DMX)
            _dump_packets("check_cc2 -> ", b, 188, i);

        p = find_pid(ad->id, pid);
        if (!p)
            continue;

        p->packets2++;

        if (b[3] & 0x10) {
            cc_before = p->cc2;
            cc = b[3] & 0xF;
            if (p->cc2 < 0 || p->cc2 > 15)
                p->cc2 = cc;
            else
                p->cc2 = (p->cc2 + 1) % 16;

            if (p->cc2 != cc) {
                LOGM("PID Continuity error post-processing (adapter %d, pos "
                     "%d): pid: %03d, Expected CC: %X, Actual CC: %X, CC "
                     "Before %X %s",
                     ad->id, i / DVB_FRAME, pid, p->cc2, cc, cc_before,
                     (b[3] & 0x80) ? "encrypted" : "");
                p->cc_err2++;
            }
            p->cc2 = cc;
        }
    }
}

// Locks used structs in order (sockets -> stream -> adapter) to
// avoid races. Requires the adapter lock not held on entry.
int process_packets_for_stream(streams *sid, adapter *ad) {
    int i, st_id = sid->sid;
    SPid *p;
    uint8_t *b;
    constexpr int max_iov = TCP_MAX_IOV;
    char pids[8193];
    struct iovec iov[max_iov + 1];
    char rtp_buf[16 * (max_iov + 1)];
    size_t rtp_pos = 0;
    int iiov = 1;
    int last_rtp_header = 0;
    int64_t rtime = ad->rtime;
    int total_len = 0;
    int max_pack = TCP_MAX_PACK;

    sockets *s = nullptr;
    if (sid->type != STREAM_RTSP_SRT) {
        s = get_sockets(sid->rsock_id);
        if (!s)
            LOG_AND_RETURN(0, "Stream %d rsock id not found %d", st_id,
                           sid->rsock_id);
    }
    // Lock ordering: socket -> stream -> adapter
    std::unique_lock<SMutex> lock(s ? s->mutex : sid->mutex, std::defer_lock);
    lock.lock();
    if (s && !s->enabled)
        LOG_AND_RETURN(0, "rsock %d disabled for stream %d", sid->rsock_id,
                       st_id);
    // For SRT, sid->mutex is already locked as the first lock above
    std::unique_lock<SMutex> lock2(sid->mutex, std::defer_lock);
    if (s)
        lock2.lock();
    if (!sid->enabled)
        LOG_AND_RETURN(0, "stream disabled %d for addapter %d", st_id, ad->id);
    std::lock_guard<SMutex> lock3(ad->mutex);
    if (!ad->enabled)
        return 0;

    memset(iov, 0, sizeof(iov));
    memset(pids, 0, sizeof(pids));

    // cache the pids for this stream
    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_ACTIVE) {
            p = &ad->pids[i];
            if (p->has_stream(st_id))
                pids[p->pid] = 1;
        }

    if (sid->type == STREAM_RTSP_UDP) {
        max_pack = UDP_MAX_PACK;
        //		max_iov = max_pack;
    }

    if (sid->type == STREAM_RTSP_SRT) {
        iiov = 0;     // no RTP header slot
        max_pack = 0; // no RTP batching
    }

    if (sid->type == STREAM_HTTP) {
        iiov = 0;
        max_pack = 0;
    }

    for (i = 0; i < ad->rlen; i += DVB_FRAME) {
        int rtp_added = 0;
        b = ad->buf + i;
        if (b[0] != 0x47) {
            LOG("Non TS packet found %02X, pos %d", b[0], i / DVB_FRAME);
            continue;
        }
        int _pid = PID_FROM_TS(b);
        if (!pids[_pid] && !pids[8192])
            continue;

        if (total_len && max_pack && (total_len / DVB_FRAME % max_pack == 0)) {
            rtp_pos += enqueue_rtp_header(sid, iov, iiov, last_rtp_header,
                                          rtp_buf + rtp_pos);
            last_rtp_header = iiov;
            iiov++;
            rtp_added = 1;
        }

        // unlikely: if the rtp header was just enqueued try to flush if
        // there is not enough iiov left
        if ((rtp_added || !max_pack) && (iiov >= max_iov)) {
            LOG("stream sid %d, flushing intermediary stream iiov %d "
                "max_iiov "
                "%d, "
                "total_len %d",
                st_id, iiov - 1, max_iov, total_len);
            // iiov was incremented previously
            flush_stream(sid, iov, max_pack ? iiov - 1 : iiov, rtime);
            iiov = max_pack ? 1 : 0;
            last_rtp_header = 0;
            rtp_pos = 0;
            total_len = 0;
        }

        total_len += DVB_FRAME;
        // try to increase iov_len if the previous packet ends before the
        // currnet one
        if (iiov - 1 >= 0 &&
            ((uint8_t *)iov[iiov - 1].iov_base + iov[iiov - 1].iov_len) == b)
            iov[iiov - 1].iov_len += DVB_FRAME;
        else {
            iov[iiov].iov_base = b;
            iov[iiov++].iov_len = DVB_FRAME;
        }
    }

    //    if (iiov == 0)
    //        return 0;
    if ((sid->type == STREAM_RTSP_UDP || sid->type == STREAM_RTSP_TCP))
        enqueue_rtp_header(sid, iov, iiov, last_rtp_header, rtp_buf + rtp_pos);

    LOGM("Processing done sid %d at pos %d, rtp header %d, rtp_pos %zu, "
         "total_len "
         "%d, rlen %d",
         st_id, iiov, last_rtp_header, rtp_pos, total_len, ad->rlen);
    flush_stream(sid, iov, iiov, rtime);
    return 0;
}
// tune() must not take the socket lock, so the flush it asks for happens
// here, under the socket and the adapter lock
static int drop_after_tune(adapter *ad, sockets *s) {
    if (!ad->drop_buffer)
        return 0;
    ad->drop_buffer = 0;
    s->rlen = 0;
    return 1;
}

int process_dmx(sockets *s) {
    adapter *ad;
    int64_t stime;
    int rlen = s->rlen;

    ad = get_adapter(s->sid);
    if (!ad) {
        s->rlen = 0;
        return 0;
    }
    std::unique_lock<SMutex> lock(ad->mutex);
    if (!ad->enabled) {
        s->rlen = 0;
        return 0;
    }
    if (drop_after_tune(ad, s))
        return 0;
    run_pending_update(ad);

    int64_t ms_ago = s->rtime - ad->rtime;
    ad->rtime = s->rtime;
    ad->rlen = rlen;
    stime = getTickUs();
    if (ad->type != ADAPTER_CI)
        bw_dmx += rlen;

    LOGM("process_dmx start called for adapter %d -> %d out of %d bytes "
         "read, "
         "%jd ms ago",
         ad->id, rlen, s->lbuf, ms_ago);

    check_cc(ad);

#ifndef DISABLE_TABLES
    pmt_process_stream(ad);
#endif

    check_cc2(ad);

    lock.unlock();

    for (streams *sid : streams_pool)
        if (sid->adapter == ad->id)
            process_packets_for_stream(sid, ad);

    nsecs += getTickUs() - stime;
    reads++;
    s->rlen = 0;
    //      if(!found)LOG("pid not found = %d -> 1:%d 2:%d
    //      1&1f=%d",pid,s->buf[1],s->buf[2],s->buf[1]&0x1f); LOG("done send
    //      stream");
    return 0;
}

// lock order: socket -> stream -> adapter
// after stream or adapter, avoid locking socket

int read_dmx(sockets *s) {
    static thread_local int cnt;
    adapter *ad;
    int send = 0, force_send = 0;
    int threshold = opts.udp_threshold;
    int64_t rtime = getTick();

    if (s->rlen % DVB_FRAME != 0)
        //		s->rlen = ((int) s->rlen / DVB_FRAME) * DVB_FRAME;
        return 0;

    if (s->rlen == s->lbuf)
        cnt++;
    else
        cnt = 0;
    ad = get_adapter(s->sid);
    if (!ad) {
        s->rlen = 0;
        return 0;
    }

    // tune() and other threads change these fields under the adapter lock;
    // process_dmx() takes it again
    std::unique_lock<SMutex> lock(ad->mutex);
    if (drop_after_tune(ad, s))
        return 0;
    threshold = ad->threshold;

    if (rtime - ad->rtime > threshold)
        send = 1;

    // No wait more than the PCR interval (around 40ms for DVB)
    if ((rtime - ad->rtime > 40) || (rtime - ad->rtime > 4 * threshold))
        force_send = 1;

    if (s->lbuf - s->rlen <= 7 * DVB_FRAME)
        force_send = 1;

    if (ad->wait_new_stream && !ad->tune_time)
        ad->tune_time = rtime;

    if (ad->wait_new_stream &&
        (rtime - ad->tune_time < 200)) // check new transponder
    {
        int new_rlen = check_new_transponder(ad, s->rlen);
        if (!new_rlen) {
            LOGM("Flushing adapter %d buffer of %d bytes after the tune "
                 "%jd ms "
                 "ago",
                 ad->id, s->rlen, rtime - ad->tune_time);
            s->rlen = 0;
            return 0;
        }
        s->rlen = new_rlen;
    }
    ad->tune_time = 0;
    ad->wait_new_stream = 0;

    if (ad->flush)
        force_send = 1;

#ifndef DISABLE_PMT
    if (!force_send && wait_pusi(ad, s->rlen))
        send = 0;
#endif

    LOGM("read_dmx send=%d, force_send=%d, cnt %d called for adapter %d -> "
         "%d "
         "out "
         "of %d bytes read, %jd ms ago (%jd %jd)",
         send, force_send, cnt, ad->id, s->rlen, s->lbuf, rtime - ad->rtime,
         rtime, ad->rtime);

    if (!send && !force_send)
        return 0;

    ad->flush = 0;
    lock.unlock();
    process_dmx(s);
    return 0;
}
#undef DEFAULT_LOG
#define DEFAULT_LOG LOG_STREAM

int calculate_bw(sockets *s) {
    int64_t c_time = getTick();

    s->rtime = c_time;
    if (bwtt > c_time)
        bwtt = c_time;
    if (c_time - bwtt > 1000) {
        bwtt = c_time;
        tbw += bw;
        if (!reads)
            reads = 1;
        if (bw > 2000 || bw_dmx > 2000) {
            std::lock_guard<SMutex> lock(bw_mutex);
            c_bw = bw / 1024;
            c_bw_dmx = bw_dmx / 1024;
            c_tbw = tbw / 1024576;
            c_ns_read = nsecs / reads;
            c_reads = reads;
            c_writes = writes;
            c_failed_writes = failed_writes;
            c_tt = nsecs / 1000;
            c_buffered = buffered_bytes;
            c_dropped = dropped_bytes;
            LOG("BW %jd KB/s, DMX %jd KB/s, Buffered %.1f MB, Dropped: "
                "%.1f "
                "MB, ns/read %jd, r: %d, w: %d fw: %d, tt: %jd ms, memory "
                "%jd "
                "MB",
                c_bw, c_bw_dmx, 1.0 * static_cast<double>(c_buffered) / 1048576,
                1.0 * static_cast<double>(c_dropped) / 1048576, c_ns_read,
                c_reads, c_writes, c_failed_writes, c_tt,
                get_allocated_memory() / 1048576);
        }
        bw = 0;
        bw_dmx = 0;
        failed_writes = 0;
        nsecs = 0;
        reads = 0;
        writes = 0;
        buffered_bytes = 0;
        dropped_bytes = 0;
    }
    join_exited_threads();
    return 0;
}

int stream_timeout(sockets *s) {
    char ra[50];
    struct iovec iov[10];
    char rtp_buf[20];
    int64_t ctime, rttime, rtime;
    streams *sid;

    ctime = getTick();
    s->rtime = ctime;

    if (!(sid = get_sid(s->sid)))
        return 0;

    std::unique_lock<SMutex> lock(sid->mutex);
    if (sid->timeout == 1) {
        LOG("Stream forced close requested for sid %d", sid->sid);
        lock.unlock();
        close_stream(sid->sid);
        return 0;
    }

    if (sid->type != STREAM_HTTP && sid->type != STREAM_RTSP_SRT) {
        rttime = sid->rtcp_wtime, rtime = sid->wtime;

        if (sid->do_play && ctime - rtime > 1000) {
            LOG("no data sent for more than 1s sid: %d for %s:%d", sid->sid,
                get_stream_rhost(sid->sid, ra, sizeof(ra)),
                get_stream_rport(sid->sid));
            enqueue_rtp_header(sid, iov, 1, 0, rtp_buf);
            flush_stream(sid, iov, 1, ctime);
        }
        if (sid->do_play && ctime - rttime >= 200)
            send_rtcp(sid->sid, ctime);
        // check stream timeout, and allow 10s more to respond
        if (sid->timeout > 0 && (ctime - sid->rtime > sid->timeout + 10000)) {
            LOG("Stream timeout sid %d, closing (ctime %jd , sid->rtime "
                "%jd, "
                "sid->timeout %d)",
                sid->sid, ctime, sid->rtime.load(), sid->timeout);

            lock.unlock();
            close_stream(sid->sid); // do not lock before this
        }
    }

    return 0;
}

void dump_streams() {
    char ra[50];
    if (!opts.log)
        return;
    LOG("Dumping streams:");
    for (streams *sid : streams_pool)
        LOG("%d|  a:%d rsock:%d type:%d play:%d remote:%s:%d", sid->id,
            sid->adapter.load(), sid->rsock, sid->type, sid->do_play,
            get_stream_rhost(sid->sid, ra, sizeof(ra)),
            get_stream_rport(sid->sid));
}

int get_session_id(int i) {
    streams *sid = get_sid(i);
    if (!sid)
        return 0;
    return sid->ssrc;
}

void set_session_id(int i, int id) {
    streams *sid = get_sid(i);
    if (!sid)
        return;
    if (sid->ssrc != id) {
        LOG("Forcing session id %d on stream sid %d", id, i);
        sid->ssrc = id;
    }
}

int fix_master_sid(int a_id) {
    adapter *ad;
    ad = get_adapter(a_id);

    if (!ad || ad->master_sid != -1)
        return 0;
    if (ad->sid_cnt < 1)
        return 0;
    for (streams *sid : streams_pool)
        if (sid->adapter == a_id) {
            LOG("fix master_sid to %d for adapter %d", sid->sid, a_id);
            ad->master_sid = sid->id;
        }
    return 0;
}

int find_session_id(int id) {
    for (streams *sid : streams_pool)
        if (sid->ssrc == id) {
            sid->rtime = getTick();
            LOG("recovered session id from a closed connection, sid %d , "
                "id: "
                "%d",
                sid->id, id);
            return sid->id;
        }
    return -1;
}

int rtcp_confirm(sockets *s) {
    streams *sid;
    char ra[50];

    sid = get_sid(s->sid);
    if (!sid)
        return 0;
    LOG("%s: called for stream sid %d from %s:%d", __FUNCTION__, s->sid,
        get_stream_rhost(sid->sid, ra, sizeof(ra) - 1),
        get_stream_rport(sid->sid) + 1);

    LOGM("Acknowledging stream sid %d via rtcp packet", s->sid);
    sid->rtime = s->rtime;
    return 0;
}

int get_streams_for_adapter(int aid) {
    int sa = 0;
    for (streams *sid : streams_pool)
        if (sid->adapter == aid)
            sa++;
    return sa;
}

char *get_stream_rhost(int s_id, char *dest, int ld) {
    streams *sid = get_sid_nw(s_id);
    dest[0] = 0;
    if (!sid)
        return dest;
    return get_sockaddr_host(sid->sa, dest, static_cast<socklen_t>(ld));
}

int get_stream_rport(int s_id) {
    streams *sid = get_sid_nw(s_id);
    if (!sid)
        return 0;
    return get_sockaddr_port(sid->sa);
}

static std::string get_stream_protocol(int s_id) {
    const auto *s = get_sid_nw(s_id);
    if (!s)
        return {};

    switch (s->type) {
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

static std::string stream_pids(int s_id) {
    const auto *s = get_sid_nw(s_id);
    if (!s)
        return {};

    auto *ad = get_adapter(s->adapter);
    if (!ad)
        return {};

    std::string result;
    for (auto &entry : ad->pids) {
        if (entry.flags != PID_STATE_ACTIVE || !entry.has_stream(s_id))
            continue;
        if (!result.empty())
            result += ',';
        result += entry.pid == 8192 ? "all" : std::to_string(entry.pid);
    }
    return result;
}

char *get_stream_pids(int s_id, char *dest, int max_size) {
    int len = 0;
    int i;
    streams *s = get_sid_nw(s_id);
    adapter *ad;
    dest[0] = 0;

    if (!s)
        return dest;

    ad = get_adapter(s->adapter);

    if (!ad)
        return dest;

    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_ACTIVE) {
            if (ad->pids[i].has_stream(s_id)) {
                if (ad->pids[i].pid == 8192)
                    strlcatf(dest, max_size, len, "all,");
                else
                    strlcatf(dest, max_size, len, "%d,", ad->pids[i].pid);
            }
        }
    if (len > 0) {
        len--;
        dest[len] = 0;
    }
    return dest;
}

static std::string stream_rhost(int id) {
    std::array<char, INET6_ADDRSTRLEN> host{};
    get_stream_rhost(id, host.data(), static_cast<int>(host.size()));
    return host.data();
}

int get_stream_overflow(int s_id) {
    streams *sid = get_sid_nw(s_id);
    if (!sid)
        return 0;
    sockets *s = get_sockets(sid->rsock_id);
    return s ? s->overflow : -1;
}

int get_stream_buffered_size(int s_id) {
    streams *sid = get_sid_nw(s_id);
    if (!sid)
        return 0;
    sockets *s = get_sockets(sid->rsock_id);
    if (!s)
        return 0;
    return static_cast<int>(queued_bytes(s));
}

namespace {
struct StreamStatus {
    bool present{};
    int enabled{}, play{}, adapter{}, rport{}, overflow{}, buffered{};
    std::string useragent, rhost, proto, pids;
};

StreamStatus capture_stream(int id) {
    const auto *slot = streams_pool[static_cast<std::size_t>(id)];
    if (!slot)
        return {};
    StreamStatus status;
    status.present = true;
    status.enabled = slot->enabled.load();
    status.play = slot->do_play;
    status.adapter = slot->adapter.load();
    status.useragent = state_text(slot->useragent);
    if (status.enabled) {
        status.rhost = stream_rhost(id);
        status.rport = get_stream_rport(id);
        status.proto = get_stream_protocol(id);
        status.pids = stream_pids(id);
        status.overflow = get_stream_overflow(id);
        status.buffered = get_stream_buffered_size(id);
    }
    return status;
}

constexpr StateMember<StreamStatus> stream_columns[] = {
    StateMember<StreamStatus>::field<&StreamStatus::enabled>("enabled"),
    StateMember<StreamStatus>::field<&StreamStatus::play>("play"),
    StateMember<StreamStatus>::field<&StreamStatus::adapter>("adapter"),
    StateMember<StreamStatus>::field<&StreamStatus::useragent>("useragent"),
    StateMember<StreamStatus>::field<&StreamStatus::rhost>("rhost"),
    StateMember<StreamStatus>::field<&StreamStatus::rport>("rport"),
    StateMember<StreamStatus>::field<&StreamStatus::proto>("proto"),
    StateMember<StreamStatus>::field<&StreamStatus::pids>("pids"),
    StateMember<StreamStatus>::field<&StreamStatus::overflow>("overflow"),
    StateMember<StreamStatus>::field<&StreamStatus::buffered>("buffered"),
};
} // namespace

constinit const StateGroup stream_status =
    StateExport<capture_stream, stream_columns>::group("streams", "st_",
                                                       MAX_STREAMS);
