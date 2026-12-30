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
#include "satipc.h"
#include "api/symbols.h"
#include "api/variables.h"
#include "dvb.h"
#include "dvbapi.h"
#include "httpc.h"
#include "minisatip.h"
#include "pmt.h"
#include "socketworks.h"
#include "srt.h"
#include "utils.h"
#include "utils/ticks.h"

#include <sstream>
#include <string>
#include <string_view>
#include <utility>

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
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef DISABLE_SRT
#include <srt/srt.h>
#define SRT_LATENCY_MS 1000
#endif

#define TCP_DATA_SIZE                                                          \
    ((ADAPTER_BUFFER / MAX_UDP_PACKET_SIZE) * (MAX_UDP_PACKET_SIZE + 16) * 3)
#define TCP_DATA_MAX (TCP_DATA_SIZE * 8)
#define MAKE_ITEM(a, b) ((a << 16) | (b))

#if defined(__APPLE__) || defined(__SH4__)
#define MAX_RTP_MSG                                                            \
    1 // read 1 UDP datagrams at one time (no recvmmsg() support!)
int recvmmsg0(int sockfd, struct mmsghdr *msgvec, unsigned int vlen) {
    if (vlen < 1)
        return 0;
    msgvec->msg_len =
        readv(sockfd, msgvec->msg_hdr.msg_iov, msgvec->msg_hdr.msg_iovlen);
    return 1;
}
#define recvmmsg(a, b, c, d, e) recvmmsg0(a, b, c)
#else
#define MAX_RTP_MSG                                                            \
    25 // max number of UDP datagrams (with MAX_UDP_PACKET_SIZE bytes of
       // payload) to be read at one time
#endif

const char *str_transport_type[] = {"UDP", "TCP", "SRT"};

extern const char *fe_delsys[];
int satip_post_init(adapter *ad);
void satipc_close_rtsp_socket(adapter *ad, satipc *sip);
int satipc_open_rtsp_socket(adapter *ad, satipc *sip, bool is_init);
constexpr int kMaxPendingReconnects = 5;
constexpr int kPendingReconnectDelayMs = 1000;

#define DEFAULT_LOG LOG_SATIPC

satipc *satip[MAX_ADAPTERS];

satipc *get_configured_satip(int aid) {
    if (aid < 0 || aid >= MAX_ADAPTERS || !satip[aid]) {
        return NULL;
    }
    return satip[aid];
}

satipc *get_satip1(int aid, const char *file, int line) {
    if (aid < 0 || aid >= MAX_ADAPTERS || !satip[aid] || !satip[aid]->enabled) {
        LOG("%s:%d: %s returns NULL for id %d", file, line, __FUNCTION__, aid);
        return NULL;
    }
    return satip[aid];
}
#define get_satip(a) get_satip1(a, __FILE__, __LINE__)

#define get_ad_and_sipr(id, val)                                               \
    {                                                                          \
        ad = get_adapter(id);                                                  \
        sip = get_satip(id);                                                   \
        if (!ad || !sip)                                                       \
            return val;                                                        \
    }

#define get_ad_and_sip(id)                                                     \
    {                                                                          \
        ad = get_adapter(id);                                                  \
        sip = get_satip(id);                                                   \
        if (!ad || !sip)                                                       \
            return;                                                            \
    }

int http_request(adapter *ad, char *url, const char *method);

int satipc_request(adapter *ad);
int satipc_send_teardown(adapter *ad, satipc *sip);
void set_adapter_signal(adapter *ad, char *b);

void handle_client_capabilities(satipc *sip, char *buf) {
    char *sep = strstr(buf, "minisatip");
    if (sep) {
        sip->option_no_setup = true;
        sip->addpids = 1;
    }
    sep = strstr(buf, "enigma");
    if (sep && !sip->restart_when_tune) {
        LOG("Setting adapter %d to restart every time the transponder is "
            "changed",
            sip->id);
        sip->restart_when_tune = true;
        if (sip->transport_type == SIP_TRANSPORT_UDP) {
            sip->transport_type = SIP_TRANSPORT_TCP;
            sip->restart_needed = true;
            LOG("adapter %d is not RTSP over TCP, switching", sip->id);
        }
        sip->option_no_setup = true;
    }
}

// Finds a text/parameters body line (spec 3.5.14: Out-of-Range, No-More).
static const char *rtsp_body_param(const char *buf, const char *name) {
    const char *body = strstr(buf, "\r\n\r\n");
    if (!body)
        return nullptr;
    return strstr(body + 4, name);
}

// Fatal rejection: release the server session and park the adapter.
// A later tune() clears ad->err and starts over.
static void satipc_give_up(adapter *ad, satipc *sip, int rc) {
    if (sip->stream_id != -1) {
        sip->state = SATIP_STATE_TEARDOWN;
        satipc_send_teardown(ad, sip);
    } else {
        sip->state = SATIP_STATE_INACTIVE;
    }
    ad->err = 1;
    LOG("satipc %d: request failed fatally (rc %d)", sip->id, rc);
}

// This could be the response of a both SETUP or PLAY
int satipc_handle_setup(adapter *ad, satipc *sip, char *buf) {
    size_t i;
    char *timeout;

    if ((timeout = strstr(buf, "timeout="))) {
        int tmout;
        timeout += strlen("timeout=");
        tmout = parse_int(timeout, 30);
        sockets_timeout(ad->fe_sock, tmout * 500); // 2 times 30s
        sip->timeout_ms = tmout * 1000;
    }

    auto arg = split(std::string_view(buf), ' ');

    std::string_view sess;
    std::string_view sid;
    for (i = 0; i < arg.size(); i++)
        if (starts_with_case_insensitive(arg[i], "Session:"))
            sess = header_parameter(arg, i);
        else if (starts_with_case_insensitive(arg[i], "com.ses.streamID:"))
            sid = header_parameter(arg, i);

    if (!ad->err && !sid.empty() && !sess.empty()) {
        std::string sess_str(sess);
        size_t semi = sess_str.find(';');
        if (semi != std::string::npos) {
            sess_str = sess_str.substr(0, semi);
        }
        safe_strncpy(sip->session, sess_str.c_str());
        if (sip->stream_id == -1)
            sip->stream_id = parse_int(sid);
        sip->pending_reconnects = 0;
        sip->last_setup_reject = 0;
        LOG("satipc: session set for adapter %d to %s with stream_id %d",
            ad->id, sip->session, sip->stream_id);
    }

    return 0;
}

// Handle the response of PLAY
int satipc_handle_play(adapter *ad, satipc *sip) {
    if (sip->ignore_packets) {
        LOG("accepting packets from RTSP server");
        sip->ignore_packets = false;
        ad->wait_new_stream = 1;
    }

    if (!sip->want_tune && sip->last_cmd == RTSP_PLAY) {
        sip->can_keep_adapter_open = true;
    }
    return 0;
}

int satipc_reply(sockets *s) {
    if (!s->rlen) // nothing buffered (EOF), nothing to parse
        return 0;
    adapter *ad;
    satipc *sip;
    char *sep;
    int is_transport = 0;
    int rc = 0;
    __attribute__((unused)) int rv;
    get_ad_and_sipr(s->sid, 1);
    // tune(), update_pids() and satipc_commit() change this state under it
    std::lock_guard<SMutex> lock(ad->mutex);

    const int capacity =
        sip->transport_type == SIP_TRANSPORT_TCP ? sip->tcp_size : 10240;
    if (!socket_frame_ready(s, capacity, FrameType::RtspResponse))
        return 0;
    s->rlen = 0;
    sip->keep_adapter_open = false;

    // Parse RTSP return code
    sep = strstr((char *)s->buf, "RTSP/1.0");
    if (sep)
        rc = parse_int(sep + 9);

    LOG("satipc_reply (adapter %d): sock %d (receiving from handle %d, state "
        "%d): "
        "[[ code %d ]]",
        s->sid, s->sock, s->id, sip->state, rc);
    LOGM("%s", s->buf);

    is_transport = strstr((char *)s->buf, "Transport:") != NULL;
    handle_client_capabilities(sip, (char *)s->buf);

    if (sip->last_cmd == RTSP_DESCRIBE) {
        set_adapter_signal(ad, (char *)s->buf);
    }

    sip->expect_reply = false;

    // Fritzbox did reply 408 when mtype is missing
    if (rc == 408) {
        sip->state = SATIP_STATE_SETUP;
        sip->force_pids = true; // resend full pids, deltas are lost
        sip->last_setup = -10000;
        // quirk for Aurora client missing mtype
        if (ad->tp.mtype.value_or(QAM_AUTO) == QAM_AUTO)
            ad->tp.mtype = QAM_256;
    }

    if (rc == 404) {
        // Session is gone server-side: start over, unless we gave up
        sip->state = ad->err ? SATIP_STATE_INACTIVE : SATIP_STATE_SETUP;
        if (!ad->err)
            sip->force_pids = true; // resend full pids, deltas are lost
    }

    // quirk for Geniatech EyeTV Netstream 4C when fe=x is in the URL
    if (rc == 503)
        if (ad->sys[0] == SYS_DVBC_ANNEX_A || ad->sys[0] == SYS_DVBC2)
            sip->satip_fe = 0;

    if (rc == 454) {
        // Session expired server-side: start over, unless we gave up
        sip->state = ad->err ? SATIP_STATE_INACTIVE : SATIP_STATE_SETUP;
        if (!ad->err)
            sip->force_pids = true; // resend full pids, deltas are lost
    } else if (rc == 403 || rc == 500) {
        // Permanent refusal (bad params / broken server): identical
        // retries are futile, so release the session and give up.
        if (rc == 403) {
            if (const char *oor =
                    rtsp_body_param((char *)s->buf, "Out-of-Range:")) {
                char attrs[96];
                snprintf(attrs, sizeof(attrs), "%.*s",
                         (int)strcspn(oor, "\r\n"), oor);
                LOG("satipc %d: server reports %s", sip->id, attrs);
            }
        }
        satipc_give_up(ad, sip, rc);
    } else if (rc == 503 || rc == 405 || rc == 400) {
        const char *nomore =
            rc == 503 ? rtsp_body_param((char *)s->buf, "No-More:") : nullptr;
        if (nomore && strstr(nomore, "pids")) {
            // Server cannot take our pid list: retrying it is futile.
            satipc_give_up(ad, sip, rc);
        } else {
            // Server refuses the request: release the session if any, then
            // retry like a session loss, unless we gave up (#904)
            if (ad->err) {
                sip->state = SATIP_STATE_INACTIVE;
            } else if (sip->stream_id == -1) {
                // Pace and cap the #1634 pending-tune reconnects.
                sip->last_setup_reject = getTick();
                sip->state = SATIP_STATE_SETUP;
            } else {
                sip->state = SATIP_STATE_TEARDOWN;
                satipc_send_teardown(ad, sip);
            }
            if (!ad->err)
                sip->force_pids = true; // resend full pids, deltas are lost
            LOG("satipc %d: request rejected (rc %d), retrying", sip->id, rc);
        }
    } else if (rc != 200) {
        if (rc != 0) // AVM Fritz!Box workaround sdp reply without header
        {
            LOG("marking device %d as error, rc = %d", sip->id, rc);
            ad->err = 1;
        } else
            LOG("marking device %d not as error but reply is unexpected, "
                "rc = %d",
                sip->id, rc);
    }
    LOG("satipc %d, expect_reply %d, want_tune %d want commit %d, state %d, "
        "is_transport %d",
        sip->id, sip->expect_reply, sip->want_tune, sip->want_commit,
        sip->state, is_transport);

    if (rc == 200) {
        if (is_transport)
            satipc_handle_setup(ad, sip, (char *)s->buf);

        switch (sip->state) {
        case SATIP_STATE_SETUP:
            if (sip->last_cmd == RTSP_SETUP)
                sip->state = SATIP_STATE_PLAY;
            break;
        case SATIP_STATE_PLAY:
            satipc_handle_play(ad, sip);
            break;
        case SATIP_STATE_TEARDOWN:
            if (sip->last_cmd == RTSP_TEARDOWN)
                sip->state = SATIP_STATE_INACTIVE;
            break;
        }
    }

    satipc_request(ad);

    return 0;
}

// Reconnect a pending tune, keeping the RTP sockets (#1634).
// Caller holds ad->mutex; counts the attempt against the cap.
static bool satipc_reopen_pending_tune(adapter *ad, satipc *sip) {
    const int dvr = ad->dvr;
    const int sock = ad->sock;
    sip->pending_reconnects++;
    satipc_close_rtsp_socket(ad, sip);
    ad->dvr = -1; // keep RTP sockets: open must not re-add the DVR
    const int fd = satipc_open_rtsp_socket(ad, sip, false);
    const bool reopened = fd >= 0 && ad->fe_sock >= 0;
    if (!reopened && fd >= 0 && ad->fe >= 0) {
        close(ad->fe); // untracked: sockets_add failed, raw fd remains
        ad->fe = -1;
    }
    ad->dvr = dvr;
    ad->sock = sock;
    if (reopened)
        satip_post_init(ad);
    return reopened;
}

// Delayed #1634 reconnect after a retryable reject; nonzero deletes
// the SOCK_TIMEOUT timer that fired it.
int satipc_pending_reconnect_timeout(sockets *s) {
    adapter *ad = get_adapter(s->sid);
    satipc *sip = ad ? get_satip(s->sid) : nullptr;
    if (!ad || !sip)
        return 1;
    bool reopened = false;
    {
        std::lock_guard<SMutex> lock(ad->mutex);
        if (!ad->enabled || ad->err || ad->sid_cnt == 0 ||
            sip->stream_id != -1 || sip->transport_type != SIP_TRANSPORT_UDP)
            return 1;
        reopened = satipc_reopen_pending_tune(ad, sip);
    }
    if (!reopened)
        close_adapter(s->sid);
    return 1;
}

int satipc_close(sockets *s) {
    LOG("satip_close called for adapter %d, socket_id %d, handle %d "
        "timeout %d",
        s->sid, s->id, s->sock, s->timeout_ms.load());
    adapter *ad = get_adapter(s->sid);
    satipc *sip = ad ? get_satip(s->sid) : nullptr;
    // Server closed RTSP while a stream waits for its session (#1634):
    // reconnect and re-SETUP, keeping the RTP sockets.
    if (ad && sip) {
        bool reopened = false;
        bool delayed = false;
        {
            std::lock_guard<SMutex> lock(ad->mutex);
            const bool pending =
                !ad->err && sip->transport_type == SIP_TRANSPORT_UDP &&
                s->id == ad->fe_sock && ad->sid_cnt > 0 && sip->stream_id == -1;
            if (pending && sip->pending_reconnects >= kMaxPendingReconnects) {
                LOG("satipc %d: giving up after %d pending reconnects", sip->id,
                    sip->pending_reconnects);
                sip->pending_reconnects = 0;
            } else if (pending && sip->last_setup_reject > 0) {
                const int dvr = ad->dvr;
                const int sock = ad->sock;
                satipc_close_rtsp_socket(ad, sip);
                ad->dvr = dvr;
                ad->sock = sock;
                const int timer = sockets_add(
                    SOCK_TIMEOUT, NULL, ad->id, TYPE_UDP, NULL, NULL,
                    (socket_action)satipc_pending_reconnect_timeout);
                if (timer >= 0) {
                    ad->fe_sock = timer;
                    sockets_timeout(timer, kPendingReconnectDelayMs);
                    delayed = true;
                } else {
                    reopened = satipc_reopen_pending_tune(ad, sip);
                }
            } else if (pending) {
                reopened = satipc_reopen_pending_tune(ad, sip);
            }
        }
        if (reopened || delayed)
            return 0;
    }
    close_adapter(s->sid);
    return 0;
}
void satipc_close_rtsp_socket(adapter *ad, satipc *sip) {
    sip->restart_needed = false;
    sip->state = SATIP_STATE_DISCONNECTED;
    sip->rtsp_socket_closed = true;
    sip->want_tune = true;
    sip->want_commit = true;
    sip->last_close = getTick();
    sip->sent_transport = false;
    sip->expect_reply = false;
    sip->last_response_sent = 0;
    sip->stream_id = -1;
    sip->session[0] = 0;
    sip->tcp_len = sip->tcp_pos = 0;
    if (sip->transport_type == SIP_TRANSPORT_TCP)
        ad->dvr = -1;
    else {
        ad->fe = -1;
    }
    ad->sock = -1;
}

int satipc_open_rtsp_socket(adapter *ad, satipc *sip, bool is_init) {
    sip->last_connect = getTick();
    if (sip->source_ip[0] && bind_dev_ip())
        LOG("per-server source %s overrides --bind-dev source %s",
            sip->source_ip, bind_dev_ip());
    int s = tcp_connect_src(
        sip->sip, sip->sport, NULL, 1,
        sip->source_ip[0] ? sip->source_ip : bind_dev_ip()); // blocking socket
    if (s < 0)
        LOG_AND_RETURN(s, "could not connect to %s:%d, error %s", sip->sip,
                       sip->sport, strerror(errno));
    ad->fe = s;
    sip->rtsp_socket_closed = false;

    if (sip->transport_type == SIP_TRANSPORT_TCP) {
        ad->dvr = ad->fe;
        ad->fe = -1;
        if (opts.satipc_buffer > 0)
            set_socket_receive_buffer(ad->dvr, opts.satipc_buffer);
        ad->fe_sock = sockets_add(SOCK_TIMEOUT, NULL, ad->id, TYPE_UDP, NULL,
                                  NULL, (socket_action)satipc_timeout);
    } else {
        ad->fe_sock = sockets_add(
            ad->fe, NULL, ad->id, TYPE_TCP, (socket_action)satipc_reply,
            (socket_action)satipc_close, (socket_action)satipc_timeout);
    }
    sockets_timeout(ad->fe_sock,
                    25000); // 25s
    // Skip adapter_set_dvr during init_hw since it will be called by init_hw
    // itself
    if (ad->dvr >= 0 && !is_init) {
        adapter_set_dvr(ad);
        satip_post_init(ad);
    }
    LOG("satipc: connected to SAT>IP server %s port %d %s handle %d %s %s",
        sip->sip, sip->sport, str_transport_type[sip->transport_type], s,
        sip->source_ip[0] ? "from source" : "",
        sip->source_ip[0] ? sip->source_ip : "");
    return s;
}

int satipc_close_rtsp(sockets *s) {
    adapter *ad;
    satipc *sip;
    get_ad_and_sipr(s->sid, 1);
    LOG("adapter %d satip rtsp sock %d, handle %d, keep_open %d, "
        "restart_needed %d",
        s->sid, s->id, s->sock, sip->keep_adapter_open, sip->restart_needed);
    if (sip->keep_adapter_open || sip->restart_needed) {
#ifndef DISABLE_SRT
        if (sip->transport_type == SIP_TRANSPORT_SRT) {
            s->sock = -1; // prevent framework from closing UDP fd that SRT owns
            // Don't close SRT socket, keep it for reuse
        }
#endif
        // A tune is waiting for the restart: open the next connection here,
        // under the lock like satipc_tune() did, so it cannot overlap one
        std::lock_guard<SMutex> lock(ad->mutex);
        satipc_close_rtsp_socket(ad, sip);
        bool reopen = sip->restart_pending && ad->enabled;
        sip->restart_pending = false;
        // stays flagged for the retry of satipc_timeout() if it fails
        if (reopen)
            satipc_open_rtsp_socket(ad, sip, false);
    } else
        close_adapter_for_socket(s);
    return 0;
}

#ifndef DISABLE_SRT
static int satipc_open_srt(adapter *ad, satipc *sip);
#endif

int satipc_send_options(adapter *ad) {
    http_request(ad, NULL, (char *)"OPTIONS");
    return 0;
}

int satipc_timeout(sockets *s) {
    adapter *ad;
    satipc *sip;
    get_ad_and_sipr(s->sid, 1);
    // Decide under ad->mutex, act below without it: holding adapter
    // across socket calls ABBA-deadlocks vs sockets_del->close_adapter.
    bool reopen_rtsp = false;
    bool restart_srt = false;
    bool restart_conn = false;
    bool busy = false;
    int sock_to_del = -1;
    {
        std::lock_guard<SMutex> lock(ad->mutex);
        if (sip->restart_pending && getTick() - sip->restart_time > 5000) {
            // the poller never closed the old socket, start over
            LOG("satipc %d: the RTSP socket was not closed for 5 s, "
                "reconnecting",
                sip->id);
            sip->restart_pending = false;
            satipc_close_rtsp_socket(ad, sip);
        }
        if (sip->rtsp_socket_closed) {
            // Claim the reopen so a concurrent timeout opens only once.
            sip->rtsp_socket_closed = false;
            reopen_rtsp = true;
        }
#ifndef DISABLE_SRT
        // srt_socket_is_connected is a lock-free SRT state query. The
        // claim serializes restarts across concurrent timeouts.
        else if (sip->transport_type == SIP_TRANSPORT_SRT &&
                 !sip->srt_restart_claimed &&
                 (sip->srt_sock == SRT_INVALID_SOCK ||
                  !srt_socket_is_connected(sip->srt_sock))) {
            sip->srt_restart_claimed = true;
            restart_srt = true;
        }
#endif
        if (!reopen_rtsp && !restart_srt) {
            // restart the connection we did not receive a response for
            // more than 10 seconds from the server
            if (sip->expect_reply &&
                (getTick() - sip->last_response_sent > sip->timeout_ms)) {
                LOG("satipc %d: no response was received from the server "
                    "for more than %jd ms, closing connection",
                    sip->id, getTick() - sip->last_response_sent);
                sip->restart_needed = true;
                sock_to_del = ad->sock;
                sip->state = SATIP_STATE_DISCONNECTED;
                restart_conn = true;
            }
            if (sip->want_tune || sip->lap || sip->ldp) {
                LOG("satipc %d no timeout will be performed as we have "
                    "operations in queue tune %d lap %d ldp %d",
                    sip->id, sip->want_tune, sip->lap, sip->ldp);
                busy = true;
            }
        }
    }

    if (reopen_rtsp) {
        // is_init=false for reconnection
        if (satipc_open_rtsp_socket(ad, sip, false) < 0) {
            std::lock_guard<SMutex> lock(ad->mutex);
            sip->rtsp_socket_closed = true; // retry on the next timeout
            return 0;
        }
        // The adapter may have closed while unlocked: drop what was
        // just installed instead of resurrecting it outside close.
        bool closed;
        int installed, fe, dvr;
        {
            std::lock_guard<SMutex> lock(ad->mutex);
            closed = !ad->enabled;
            installed = ad->fe_sock;
            fe = ad->fe;
            dvr = ad->dvr;
        }
        if (closed)
            satipc_drop_rtsp_socket(ad, sip, installed, fe, dvr);
        return 0;
    }
#ifndef DISABLE_SRT
    // Check and restart SRT connection if it is broken
    if (restart_srt) {
        LOG("SRT connection lost for adapter %d. Restarting SRT.", ad->id);
        // Return 0: a nonzero timeout return deletes the RTSP socket.
        int srv = satipc_open_srt(ad, sip);
        // The adapter may have closed while unlocked: release what the
        // open published instead of stranding it on a dead adapter.
        bool closed = false;
        SRTSOCKET fresh = SRT_INVALID_SOCK;
        {
            std::lock_guard<SMutex> lock(ad->mutex);
            if (srv == 0) {
                closed = !ad->enabled;
                fresh = sip->srt_sock;
            }
        }
        if (closed)
            satipc_abort_srt(ad, sip, fresh);
        {
            std::lock_guard<SMutex> lock(ad->mutex);
            sip->srt_restart_claimed = false;
        }
        return 0;
    }
#endif // DISABLE_SRT
    if (restart_conn) {
        // Re-check under the lock: a reopen may have replaced ad->sock
        // after the snapshot, and the old id may since be reused.
        std::unique_lock<SMutex> lock(ad->mutex);
        bool same = (ad->sock == sock_to_del);
        lock.unlock();
        if (same)
            sockets_del(sock_to_del);
    }
    if (busy)
        return 0;
    LOG("satipc: Sent keep-alive to the satip server %s:%d, adapter %d, "
        "socket_id %d, handle %d, timeout %d",
        ad ? sip->sip : NULL, ad ? sip->sport : 0, s->sid, s->id, s->sock,
        s->timeout_ms.load());

    satipc_send_options(ad);

    s->rtime = getTick();
    return 0;
}

void set_adapter_signal(adapter *ad, char *b) {
    int strength, status, quality;
    char *tun, *signal = NULL;

    tun = strstr(b, "tuner=");
    if (tun)
        signal = strchr(tun, ',');
    if (signal &&
        sscanf(signal + 1, "%d,%d,%d", &strength, &status, &quality) == 3) {
        // Workaround for faulty servers (level=0)
        // Ex. XORO:
        // "SES1....ver=1.0;src=1;tuner=1,0,1,15,10744,h,dvbs,qpsk,off,0.35,22000,56;pids=0,100,200,400,500,600,17,16"
        if (strength == 0 && status > 0 && quality > 0)
            strength = 1;
        // Workaround for faulty servers (quality=0)
        // Ex. AVM 6490:
        // "SES1....ver=1.2;src=1;tuner=1,106,1,0,538.00,8,dvbc,256qam,6900,,,,1;pids=0,118,2351,2352"
        if (quality == 0 && strength > 0 && status > 0)
            quality = 7;

        // Ignore server signal strength if multipliers are set to 0
        if (ad->strength_multiplier == 0 && ad->snr_multiplier == 0) {
            LOG("satipc: Ignoring server signal status since both "
                "strength_multiplier and snr_multiplier are 0");
            strength = SATIP_MAX_STRENGTH;
            quality = SATIP_MAX_QUALITY;
        }

        if (ad->strength != strength || ad->snr != quality)
            LOG("satipc: Received signal status from the server for "
                "adapter "
                "%d, "
                "stength=%d status=%d quality=%d",
                ad->id, strength, status, quality);

        ad->strength = static_cast<uint16_t>(strength);
        ad->status = status ? FE_HAS_LOCK : 0;
        ad->snr = static_cast<uint16_t>(quality);
    }
}

int satipc_rtcp_reply(sockets *s) {
    unsigned char *b = s->buf;
    int rlen = s->rlen;
    adapter *ad;
    satipc *sip;
    get_ad_and_sipr(s->sid, 0);
    std::lock_guard<SMutex> lock(ad->mutex);
    int rp;
    int sm;

    s->rlen = 0;
    sip->rtsp_socket_closed = false;
    //	LOG("satip_rtcp_reply called");
    if (b[0] == 0x80 && b[1] == 0xC8) {
        uint32_t sr_packets;
        copy32r(sr_packets, b, 20);

        if (sip->transport_type == SIP_TRANSPORT_UDP &&
            ((++sip->repno % 100) == 0)) // every 20s
            LOG("satipc: rtp report, adapter %d: rtcp missing packets %d, "
                "rtp "
                "missing %d, rtp ooo %d, pid unknown %d",
                ad->id, sr_packets - sip->rcvp, sip->rtp_miss, sip->rtp_ooo,
                ad->pid_err);
    }

    // Parse SAT>IP RTCP APP packets

    for (sm = 0, rp = 0; sm < rlen; sm++) {
        if (b[sm] != 'S' || b[sm + 1] != 'E' || b[sm + 2] != 'S' ||
            b[sm + 3] != '1')
            continue;
        DEBUGM("satipc: satipc_rtcp_reply SES1 match at %d", sm);
        sm += 4;
        if (b[sm] == 0 && b[sm + 1] == 0) {
            rp = (b[sm + 2] << 8) | b[sm + 3];
            sm += 4;
            break;
        }
    }

    if (rp && rlen > sm + rp)
        set_adapter_signal(ad, (char *)b + sm);
    else
        set_adapter_signal(ad, (char *)b);

    return 0;
}

#ifndef DISABLE_SRT
int satipc_srt_read(int, void *buf, int len, sockets *ss, int *rb) {
    adapter *ad;
    satipc *sip;
    get_ad_and_sipr(ss->sid, 0);

    *rb = 0;

    // Check if SRT socket is connected before attempting to read
    if (!srt_socket_is_connected(sip->srt_sock)) {
        return 1; // Not connected yet, no data available
    }

    // SRT_EASYNCRCV is returned while the rendezvous handshake is in progress
    // and when the receive buffer is empty — both cases just keep polling.
    int total = 0;
    while (total + MAX_UDP_PACKET_SIZE <= len) {
        int ret =
            srt_recv(sip->srt_sock, (char *)buf + total, MAX_UDP_PACKET_SIZE);
        if (ret > 0) {
            total += ret;
        } else {
            if (srt_getlasterror(NULL) == SRT_EASYNCRCV) {
                break; // no more data available
            }
            LOG("SRT recv failed for adapter %d, socket %d: %s", ad->id,
                sip->srt_sock, srt_getlasterror_str());
            break;
        }
    }

    *rb = total;
    if (total > 0)
        ad->flush = (total + MAX_UDP_PACKET_SIZE <= len) ? 0 : 1;
    return 1;
}

static int satipc_open_srt(adapter *ad, satipc *sip) {
    // Check if we have an existing socket and it\'s still connected
    if (sip->transport_type != SIP_TRANSPORT_SRT)
        return 0;
    if (sip->srt_sock != SRT_INVALID_SOCK &&
        srt_socket_is_connected(sip->srt_sock)) {
        LOG("Reusing existing SRT socket %d for adapter %d", sip->srt_sock,
            ad->id);
        ad->dvr = sip->udp_sock;
        return 0;
    }

    // Close old socket if it exists but is not connected
    if (sip->srt_sock != SRT_INVALID_SOCK) {
        LOG("Closing old SRT socket %d (not connected)", sip->srt_sock);
        srt_close(sip->srt_sock);
        sip->srt_sock = SRT_INVALID_SOCK;
    }

    // Handle stale UDP socket: if ad->dvr points to an old UDP socket, close it
    // and replace the socket tracking with SOCK_TIMEOUT
    if (sip->udp_sock >= 0 && ad->dvr == sip->udp_sock) {
        LOG("Closing stale UDP socket %d for adapter %d", sip->udp_sock,
            ad->id);
        // If there\'s a socket tracking this handle, replace it with
        // SOCK_TIMEOUT
        if (ad->sock >= 0) {
            sockets_set_handle(ad->sock, SOCK_TIMEOUT);
        }
        sip->udp_sock = -1;
        ad->dvr = -1;
    }

    // Create UDP socket with ephemeral port (port 0 lets OS assign available
    // port)
    int udp_sock = udp_bind(bind_dev_ip(), 0, opts.use_ipv4_only);
    if (udp_sock < 0)
        LOG_AND_RETURN(2, "SRT UDP bind failed on ephemeral port");

    sip->srt_sock = srt_create_socket();
    if (sip->srt_sock == SRT_INVALID_SOCK) {
        close(udp_sock);
        LOG_AND_RETURN(2, "srt_create_socket failed: %s",
                       srt_getlasterror_str());
    }

    int latency = SRT_LATENCY_MS;
    srt_setsockflag(sip->srt_sock, SRTO_LATENCY, &latency, sizeof(latency));
    // No SRTO_RENDEZVOUS — caller mode (default)
    // Blocking mode for sync connect
    sip->srt_streamid = std::to_string(get_random_uint32());
    srt_setsockflag(sip->srt_sock, SRTO_STREAMID, sip->srt_streamid.c_str(),
                    static_cast<int>(sip->srt_streamid.size()));

    if (srt_bind_acquire(sip->srt_sock, udp_sock) == SRT_ERROR) {
        LOG("srt_bind_acquire failed: %s", srt_getlasterror_str());
        srt_close(sip->srt_sock);
        sip->srt_sock = SRT_INVALID_SOCK;
        sip->srt_streamid.clear();
        close(udp_sock);
        return 2;
    }
    // SRT now owns udp_sock
    sip->udp_sock = udp_sock;
    ad->dvr = udp_sock;

    // If we had replaced the socket with SOCK_TIMEOUT, now swap it with the new
    // handle
    if (ad->sock >= 0) {
        sockets_set_handle(ad->sock, udp_sock);
    }

    // Connect to server\'s SRT port (same as RTSP port) - synchronous, blocking
    USockAddr sa;
    memset(&sa, 0, sizeof(sa));
    fill_sockaddr(&sa, sip->sip, sip->sport, opts.use_ipv4_only);
    if (srt_connect(sip->srt_sock, &sa.sa, SOCKADDR_SIZE(sa)) == SRT_ERROR) {
        LOG("SRT connect to %s:%d failed: %s", sip->sip, sip->sport,
            srt_getlasterror_str());
        srt_close(sip->srt_sock);
        sip->srt_sock = SRT_INVALID_SOCK;
        sip->srt_streamid.clear();
        // srt_close also closes the acquired UDP socket: drop tracking.
        if (ad->sock >= 0) {
            sockets_set_handle(ad->sock, SOCK_TIMEOUT);
        }
        sip->udp_sock = -1;
        ad->dvr = -1;
        return 2;
    }

    // Make the socket non-blocking for read after connect
    int recv_no = 0;
    srt_setsockflag(sip->srt_sock, SRTO_RCVSYN, &recv_no, sizeof(recv_no));

    LOG("SRT connected for adapter %d to %s:%d, streamid=%s, srt_sock=%d",
        ad->id, sip->sip, sip->sport, sip->srt_streamid.c_str(), sip->srt_sock);

    return 0;
}
#endif

int satipc_setup_rtp_udp_sockets(adapter *ad, satipc *sip) {
    if (sip->transport_type != SIP_TRANSPORT_UDP)
        return 0;

    sip->listen_udp = opts.start_rtp + 1000 + ad->id * 2;
    ad->dvr = udp_bind(bind_dev_ip(), sip->listen_udp, opts.use_ipv4_only);
    if (ad->dvr < 0)
        LOG_AND_RETURN(-1, "Could not listen on port %d: err %d: %s",
                       sip->listen_udp, errno, strerror(errno));

    sip->rtcp =
        udp_bind(bind_dev_ip(), sip->listen_udp + 1, opts.use_ipv4_only);
    if (sip->rtcp < 0) {
        close(ad->dvr);
        ad->dvr = -1;
        LOG_AND_RETURN(-1, "Could not listen on port %d: err %d: %s",
                       sip->listen_udp + 1, errno, strerror(errno));
    }

    sip->rtcp_sock = -1;
    sip->rtcp_sock = sockets_add(sip->rtcp, NULL, ad->id, TYPE_TCP,
                                 (socket_action)satipc_rtcp_reply,
                                 (socket_action)satipc_close, NULL);
    if (sip->rtcp_sock < 0) {
        LOG("Could not add RTCP socket %d", sip->rtcp);
        close(ad->dvr);
        ad->dvr = -1;
        close(sip->rtcp);
        sip->rtcp = -1;
        return -1;
    }
    if (opts.satipc_buffer > 0)
        set_socket_receive_buffer(ad->dvr, opts.satipc_buffer);
    return 0;
}

// Drop an RTSP socket installed by a failed or raced open: only the
// expected entry and fds are released, then the closed flag returns.
void satipc_drop_rtsp_socket(adapter *ad, satipc *sip, int id, int fe,
                             int dvr) {
    if (id >= 0) {
        // No teardown: drop the close callback and just untrack/close
        // instead of re-entering close_adapter while opening.
        sockets_setclose(id, NULL);
        sockets_del(id); // also closes ad->fe (close_unix_socket)
    }
    std::lock_guard<SMutex> lock(ad->mutex);
    if (ad->fe_sock != id || ad->fe != fe)
        return; // replaced meanwhile, the new owner handles it
    if (id < 0 && fe >= 0)
        close(fe); // untracked: sockets_add failed, raw fd remains
    if (sip->transport_type == SIP_TRANSPORT_TCP && ad->dvr == dvr && dvr >= 0)
        close(dvr); // TCP dvr was never tracked, close released it nowhere
    ad->fe_sock = -1;
    ad->fe = -1;
    if (sip->transport_type == SIP_TRANSPORT_TCP)
        ad->dvr = -1;
    sip->rtsp_socket_closed = true;
}

#ifndef DISABLE_SRT
// Release SRT state published while its adapter was closing; only the
// expected socket is touched, so a concurrent reopen is never harmed.
void satipc_abort_srt(adapter *ad, satipc *sip, SRTSOCKET fresh) {
    if (sip->srt_sock != fresh || fresh == SRT_INVALID_SOCK)
        return;
    srt_close(sip->srt_sock);
    sip->srt_sock = SRT_INVALID_SOCK;
    sip->srt_streamid.clear();
    if (ad->sock >= 0)
        sockets_set_handle(ad->sock, SOCK_TIMEOUT);
    sip->udp_sock = -1;
    ad->dvr = -1;
}
#endif

int satipc_open_device(adapter *ad) {
    satipc *sip = satip[ad->id];
    if (!sip)
        return 1;

    int64_t ctime = getTick();
    if ((sip->last_connect > 0) && (ctime - sip->last_connect < 5000))
        return 3;

    sip->last_connect = ctime;

    // s is the RTSP socket handle
    // is_init=true to skip adapter_set_dvr since it will be called by init_hw
    int s = satipc_open_rtsp_socket(ad, sip, true);

    if (s < 0)
        return 2;

#ifndef DISABLE_SRT
    if (sip->transport_type == SIP_TRANSPORT_SRT) {
        int rv = satipc_open_srt(ad, sip);
        if (rv) {
            satipc_drop_rtsp_socket(ad, sip, ad->fe_sock, ad->fe, ad->dvr);
            return rv;
        }
    }
#endif
    if (sip->transport_type == SIP_TRANSPORT_UDP) {
        int rv = satipc_setup_rtp_udp_sockets(ad, sip);
        if (rv) {
            satipc_drop_rtsp_socket(ad, sip, ad->fe_sock, ad->fe, ad->dvr);
            return rv;
        }
    }
    sip->session[0] = 0;
    sip->lap = 0;
    sip->ldp = 0;
    sip->cseq = 1;
    ad->err = 0;
    sip->tcp_pos = sip->tcp_len = 0;
    sip->expect_reply = false;
    sip->last_response_sent = 0;
    sip->last_connect = 0;
    sip->sent_transport = false;
    sip->stream_id = -1;
    sip->want_commit = false;
    sip->rcvp = sip->repno = 0;
    sip->rtp_miss = sip->rtp_ooo = 0;
    sip->rtp_seq = 0xFFFF;
    sip->ignore_packets = true;
    sip->num_describe = 0;
    sip->force_pids = false;
    sip->last_setup = -10000;
    sip->last_cmd = 0;
    sip->enabled = 1;
    sip->rtsp_socket_closed = false;
    sip->last_close = 0;
    sip->timeout_ms = 30000;
    sip->state = SATIP_STATE_SETUP;
    return 0;
}

int satip_close_device(adapter *ad) {
    satipc *sip = get_satip(ad->id);
    if (!sip)
        return 0;

    LOG("satip device %s:%d is closing", sip->sip, sip->sport);
    sip->restart_pending = false;
    if (sip->state == SATIP_STATE_PLAY) {
        sip->state = SATIP_STATE_TEARDOWN;
        satipc_request(ad);
    }
    // close_adapter() holds the adapter lock: let the poller delete the
    // sockets, detached so their close callbacks leave the adapter alone
    if (ad->fe_sock > 0) {
        set_sockets_sid(ad->fe_sock, -1);
        sockets_force_close(ad->fe_sock);
        ad->fe = -1; // the RTSP socket owns it, do not close it twice
    }
    if (sip->rtcp_sock > 0) {
        set_sockets_sid(sip->rtcp_sock, -1);
        sockets_force_close(sip->rtcp_sock);
    }
    ad->fe_sock = -1;
    sip->rtcp_sock = -1;
    sip->enabled = 0;
    sip->state = SATIP_STATE_DISCONNECTED;
    return 0;
}

int satip_standby_device(adapter *ad) {
    satipc *sip;
    if (!ad)
        return 0;

    sip = get_satip(ad->id);
    if (!sip)
        return 0;

    LOG("satip device %s:%d going to standby (expect_reply %d)", sip->sip,
        sip->sport, sip->expect_reply);
    if (sip->state == SATIP_STATE_PLAY) {
        sip->state = SATIP_STATE_TEARDOWN;
        satipc_request(ad);
    }
    ad->err = 0;
    sip->sent_transport = false; // send Transport: at the next tune
    sip->lap = sip->ldp = 0;
    if (sip->restart_when_tune) {
        LOG("All stream closed, restarting satip adapter %d", sip->id);
        // Force close the previous RTSP socket. The adapter lock is held
        // here: the poller closes it, deleting would lock the socket after it.
        sip->restart_needed = true;
        sip->restart_pending = false; // no tune is waiting for it
        sockets_force_close(ad->sock);
        sip->state = SATIP_STATE_DISCONNECTED;
    }
    return 0;
}

//  This function uses recvmmsg() syscall to read from the socket [1 ..
//  MAX_RTP_MSG] RTP datagrams in one shot
int satipc_read(int socket, void *buf, int len, sockets *ss, int *rb) {
    uint8_t buf1[20 * MAX_RTP_MSG];
    int i, rr, num_msg = 0, size_msg = 0;
    int force_ok = 0;
    int check_holes = 0;
    void *holes[MAX_RTP_MSG];
    struct mmsghdr messages[MAX_RTP_MSG] = {};
    // RTP Header + Payload (up to MAX_UDP_PACKET_SIZE bytes) for each UDP
    // datagram
    struct iovec iovs[(MAX_RTP_MSG * 2) + 1] = {};
    uint16_t seq;
    adapter *ad;
    satipc *sip;
    get_ad_and_sipr(ss->sid, 0);

    // Prepare receiving multibuffer
    for (i = 0; i < MAX_RTP_MSG && size_msg < len; i++) {
        num_msg++;
        size_msg += MAX_UDP_PACKET_SIZE;
        if (size_msg >
            len) { // Insufficient space to receive a 7*188 Bytes TS packet
            size_msg -= MAX_UDP_PACKET_SIZE;
            num_msg--;
            break;
        }

        struct iovec *iov =
            &iovs[i * 2]; // stripping out RTP header, to leave continous
                          // payload data over the same buffer
        iov[0].iov_base = buf1 + (i * 20); // RTP header slice
        iov[0].iov_len = 12;
        iov[1].iov_base =
            (char *)buf +
            (i * MAX_UDP_PACKET_SIZE); // PAYLOAD slice in the READ BUFFER
        iov[1].iov_len = MAX_UDP_PACKET_SIZE;
        iov[2].iov_base = NULL;
        iov[2].iov_len = 0;

        struct mmsghdr *msg = &messages[i];
        msg->msg_hdr.msg_iov = iov;
        msg->msg_hdr.msg_iovlen = 2;

        holes[i] = NULL;
    }

    *rb = 0;

    if (size_msg <= 0) {
        LOG("satipc_read: Error allocating memory!")
        return 0;
    }

    rr = recvmmsg(socket, messages, static_cast<unsigned int>(num_msg),
                  MSG_DONTWAIT, NULL);
    if (rr <= 0) {
        DEBUGM("satipc_read: read error or zero datagrams")
        return 0;
    }

    size_msg -=
        (num_msg - rr) * MAX_UDP_PACKET_SIZE; // update the theoretical total
                                              // size of the read buffer

    // It checks if the read is full, because in that case there is a high
    // probability that there are still pending packets in the buffer, so
    // then the output buffer will be flushed to avoid waiting at the next
    // read.
    if (num_msg > 1 && rr == num_msg) {
        DEBUGM("satipc_read: read full, so flushing output");
        ad->flush = 1;
    }

    // Loop over all datagrams received
    ad = get_adapter(ss->sid);
    uint8_t *bf1 = buf1;
    for (i = 0; i < rr; i++) {
        struct mmsghdr *msg = &messages[i];
        struct iovec *iov = &iovs[i * 2];
        int dlen = 0;

        if (msg->msg_len > 0) {
            sip->rcvp++;

            copy16r(seq, bf1, 2);
            if (sip->rtp_seq == 0xFFFF)
                sip->rtp_seq = seq;
            if (seq > sip->rtp_seq)
                sip->rtp_miss++;
            else if (seq < sip->rtp_seq)
                sip->rtp_ooo++;
            sip->rtp_seq = (seq + 1) & 0xFFFF;

            dlen = static_cast<int>(msg->msg_len - 12);

            // Free incomplete or erroneous reads
            if (dlen < 0 || dlen > MAX_UDP_PACKET_SIZE)
                dlen = 0;

            // Workaround for some poor SAT>IP servers (ex. XORO).
            //      Some servers send KEEP-ALIVE RTP packets without valid
            //      TS payload. Then RTP packets received without valid TS
            //      data are discarded.
            uint8_t *b = (uint8_t *)iov[1].iov_base;
            if (dlen > 0 && dlen < DVB_FRAME && b[0] != 0x47) {
                LOGM("discarding RTP packet without valid TS payload (sock "
                     "%d, "
                     "socket_id "
                     "%d) [len=%d]",
                     socket, ss->id, dlen);
                force_ok = 1;
                dlen = 0;
            }

            if (ad && sip->ignore_packets) {
                force_ok = 1;
                dlen = 0;
            }
        }

        // Clear empty unused buffer space (after all it will be removed)
        if (dlen < (int)iov[1].iov_len) {
            int aligned_len = (188 * (dlen / 188));
            // memset(iov[1].iov_base + aligned_len, 0xFF,
            //        iov[1].iov_len - aligned_len);  // Not necessary
            holes[i] = (char *)iov[1].iov_base + aligned_len;
            check_holes = 1;
        }
        *rb += static_cast<int>(iov[1].iov_len);
        bf1 += 20;
    }

    // Remove holes if they exist
    if (check_holes && *rb > 0) {
        for (i = rr - 1; i >= 0;
             i--) { // loop in reverse order (i = 0; i < rr; i++)
            if (holes[i] == NULL)
                continue;

            struct iovec *iov = &iovs[i * 2];
            // end of the iovec slice
            uint8_t *ib = (uint8_t *)iov[1].iov_base + iov[1].iov_len;
            int hole_size = static_cast<int>(ib - (uint8_t *)holes[i]);

            if (i + 1 < rr) { // move data only if not in the last multibuffer
                              // slice (in this case only adjust the end)
                // copy data until the end of the buffer over the empty
                // space to free the hole
                uint8_t *eb = (uint8_t *)iovs[1].iov_base +
                              *rb; // current end of the read buffer
                uint8_t *sb = (uint8_t *)holes[i]; // end of the valid read data
                // skip just the hole of the chunk
                memmove(sb, ib, static_cast<size_t>(eb - ib));
            }
            *rb -= hole_size;
        }
    }

    return (force_ok || (*rb >= 0));
}

int process_rtsp_tcp(sockets *ss, unsigned char *rtsp, int rtsp_len, void *buf,
                     int len) {
    int nl = 0;
    unsigned char tmp_char;
    satipc *sip = get_satip(ss->sid);
    adapter *ad = get_adapter(ss->sid);
    if (!ad || !sip)
        return 0;

    if (sip->ignore_packets)
        return 0;

    if (rtsp[1] == 1) {
        tmp_char = rtsp[rtsp_len + 4];
        rtsp[rtsp_len + 4] = 0;
        set_adapter_signal(ad, (char *)rtsp + 4);
        rtsp[rtsp_len + 4] = tmp_char;
        return 0;
    } else if (rtsp[1] == 0) {
        nl = rtsp_len - 12;
        if (nl > len)
            nl = len;

        if (nl > 0)
            memcpy(buf, rtsp + 16, static_cast<size_t>(nl));
    } else
        LOG("Not processing packet as the type is %02X (not 0 or 1)", rtsp[1]);

    return nl;
}

int first;
int satipc_tcp_read(int socket, void *buf, int len, sockets *ss, int *rb) {
    unsigned char *rtsp;
    int pos;
    int rtsp_len;
    int tmp_len = 0;
    adapter *ad;
    satipc *sip;
    int skipped_bytes = 0;
    get_ad_and_sipr(ss->sid, 0);
    *rb = 0;
    DEBUGM("start satipc_tcp_read tcp_pos %d tcp_len %d tcp_size %d, buffer "
           "len %d",
           sip->tcp_pos, sip->tcp_len, sip->tcp_size, len);
    if (!sip->tcp_data) {
        sip->tcp_size = TCP_DATA_SIZE;
        sip->tcp_data = (uint8_t *)malloc(TCP_DATA_SIZE + 3);
        if (!sip->tcp_data)
            LOG_AND_RETURN(-1, "Cannot alloc memory for tcp_data with size %d",
                           sip->tcp_size);
        memset(sip->tcp_data, 0, TCP_DATA_SIZE + 2);
    }

    if (sip->tcp_len == sip->tcp_size && sip->tcp_pos) {
        int nl = sip->tcp_len - sip->tcp_pos;
        memmove(sip->tcp_data, sip->tcp_data + sip->tcp_pos,
                static_cast<size_t>(nl));
        DEBUGM("Moved from the position %d, length %d", sip->tcp_pos, nl);
        sip->tcp_pos = 0;
        sip->tcp_len = nl;
    }
    uint8_t *tmp_b = sip->tcp_data + sip->tcp_len;
    int expected_len = sip->tcp_size - sip->tcp_len;
    if (expected_len > 0) {
        int err;
        tmp_len = static_cast<int>(read(socket, sip->tcp_data + sip->tcp_len,
                                        static_cast<size_t>(expected_len)));
        err = errno;

        DEBUGM("read %d (from %d) from rtsp socket %d (id %d) [%02X %02X, "
               "%02X "
               "%02X]",
               tmp_len, sip->tcp_size - sip->tcp_len, socket, ss->id, tmp_b[0],
               tmp_b[1], tmp_b[2], tmp_b[3]);
        if (tmp_len <= 0) {
            LOG("read %d from RTSP sock %d, handle %d, errno %d, %s", tmp_len,
                ss->id, socket, err, strerror(err));
            errno = err;
            if (sip->can_keep_adapter_open) {
                sip->keep_adapter_open = true;
            }
            return 0;
        }
        sip->tcp_data[sip->tcp_len + tmp_len] = 0;
    } else if (len > 65535) {
        tmp_b = sip->tcp_data + sip->tcp_pos;
        LOGM("buffer is full, skipping read, %d, pos %d [%02X %02X, %02X "
             "%02X]",
             sip->tcp_size, sip->tcp_pos, tmp_b[0], tmp_b[1], tmp_b[2],
             tmp_b[3]);
    }
    pos = 0;
    sip->tcp_len += tmp_len;
    while (sip->tcp_pos < sip->tcp_len - 6) {
        rtsp = sip->tcp_data + sip->tcp_pos;
        if ((rtsp[0] == 0x24) && (rtsp[1] < 2) && (rtsp[4] == 0x80) &&
            ((rtsp[5] == 0x21) || (rtsp[5] == 0xC8))) {
            copy16r(rtsp_len, rtsp, 2);
            DEBUGM("found at pos %d, rtsp_len %d, len %d", sip->tcp_pos,
                   rtsp_len, sip->tcp_len);

            if (rtsp_len < 0 || rtsp_len > 0xFFFF) {
                skipped_bytes++;
                sip->tcp_pos++;
                continue;
            }

            if (skipped_bytes) {
                LOG("%s: skipped %d bytes", __FUNCTION__, skipped_bytes);
                skipped_bytes = 0;
            }

            if (rtsp_len + 4 + sip->tcp_pos >
                sip->tcp_len) // expecting more data in the buffer
            {
                DEBUGM("The curent chunk is not completely read @ pos %d, "
                       "tcp_pos %d, "
                       "required %d len %d tcp_len %d, tcp_size %d, left to "
                       "read %d",
                       pos, sip->tcp_pos, rtsp_len - 12, len, sip->tcp_len,
                       sip->tcp_size,
                       rtsp_len + 4 + sip->tcp_pos - sip->tcp_len);
                break;
            }

            if (rtsp[1] == 0 &&
                (rtsp_len - 12 + pos > len)) // destination buffer full
            {
                DEBUGM("Destination buffer is full @ pos %d, tcp_pos %d, "
                       "required %d "
                       "len %d",
                       pos, sip->tcp_pos, rtsp_len - 12, len);
                ad->flush = 1;
                break;
            }
            sip->tcp_pos += rtsp_len + 4;
            DEBUGM("ad %d processed %d, socket %d", ad->id, rtsp_len, socket);
            char *bpos = (char *)buf + pos;
            pos +=
                process_rtsp_tcp(ss, rtsp, rtsp_len, (void *)bpos, len - pos);
            *rb = pos;
        } else if (!strncmp((char *)rtsp, "RTSP", 4)) {
            if (skipped_bytes) {
                LOG("%s: skipped %d bytes", __FUNCTION__, skipped_bytes);
                skipped_bytes = 0;
            }
            const std::string_view data(
                reinterpret_cast<const char *>(rtsp),
                static_cast<size_t>(sip->tcp_len - sip->tcp_pos));
            // The next read can compact this frame to the start of the buffer.
            const int frame_size = rtsp_http_frame_size(
                data, sip->tcp_size, FrameType::RtspResponse);
            if (frame_size == 0)
                break;
            if (frame_size < 0) {
                LOG("Invalid RTSP reply framing on adapter %d", ad->id);
                sip->tcp_pos = sip->tcp_len = 0;
                sip->keep_adapter_open = sip->can_keep_adapter_open;
                *rb = 0;
                return 0;
            }

            // Value-init: ~sockets frees buf/fifo/prio_data, so unset
            // members must start null, not as stack garbage (#1557).
            sockets tmp_sock{};
            tmp_sock.buf = rtsp;
            tmp_sock.rlen = frame_size;
            tmp_sock.sid = ss->sid;
            tmp_sock.sock = ad->dvr;
            tmp_sock.id = ss->id;
            LOGM("sending %d bytes to satipc_reply, pos %d, tcp_len %d",
                 frame_size, sip->tcp_pos, sip->tcp_len);
            sip->tcp_pos += frame_size;
            const auto saved = std::exchange(rtsp[frame_size], 0);
            satipc_reply(&tmp_sock);
            rtsp[frame_size] = saved;
        } else {
            DEBUGM("ignoring byte %02X", rtsp[0]);
            skipped_bytes++;
            sip->tcp_pos++;
        }
    }

    if (sip->tcp_pos == sip->tcp_len)
        sip->tcp_pos = sip->tcp_len = 0;
    DEBUGM("%s: returning %d bytes", __FUNCTION__, *rb);

    return (*rb >= 0);
}

int satip_post_init(adapter *ad) {
    satipc *sip;
    if (!ad)
        return 0;

    sip = get_satip(ad->id);
    if (!sip)
        return 0;

#ifndef DISABLE_SRT
    if (sip->transport_type == SIP_TRANSPORT_SRT) {
        sockets_setread(ad->sock, (void *)satipc_srt_read);
        sockets_set_close_handle(ad->sock, false);
    } else
#endif
        if (sip->transport_type == SIP_TRANSPORT_TCP)
        sockets_setread(ad->sock, (void *)satipc_tcp_read);
    else {
        sockets_setread(ad->sock, (void *)satipc_read);
        set_socket_thread(sip->rtcp_sock, get_socket_thread(ad->sock));
    }

    sockets_setclose(ad->sock, (void *)satipc_close_rtsp);
    set_socket_thread(ad->fe_sock, ad->thread);

    sip->state = SATIP_STATE_SETUP;
    satipc_request(ad);
    return 0;
}

int satipc_set_pid(adapter *ad, int pid) {
    int i;
    satipc *sip;
    sip = get_satip(ad->id);
    int aid = ad->id;
    LOG("satipc: set_pid for adapter %d, pid %d, err %d (lap=%d)", aid, pid,
        sip ? ad->err : -2, sip ? sip->lap : -1);
    if (!sip || ad->err) // error reported, return error
        return 0;
    for (i = 0; i < sip->ldp; i++) {
        if (sip->dpid[i] == pid) {
            if (i + 1 == sip->ldp)
                sip->ldp--;
            else
                sip->dpid[i] = sip->dpid[--sip->ldp];
            LOGM("satipc: set_pid for pid %d already in the delete list! "
                 "(ldp=%d)",
                 pid, sip->ldp);
            return aid + 100;
        }
    }
    if (sip->lap >= MAX_PIDS) { // send the whole list instead
        sip->force_pids = true;
        return aid + 100;
    }
    sip->apid[sip->lap] = static_cast<uint16_t>(pid);
    sip->lap++;
    return aid + 100;
}

int satipc_del_filters(adapter *ad, int fd, int pid) {
    int i;
    satipc *sip = get_satip(ad->id);
    fd -= 100;
    LOG("satipc: del_pid for aid %d, pid %d, err %d (ldp=%d)", fd, pid,
        sip ? ad->err : -2, sip ? sip->ldp : -1);
    if (!sip || ad->err) // error reported, return error
        return 0;
    for (i = 0; i < sip->lap; i++) {
        if (sip->apid[i] == pid) {
            if (i + 1 == sip->lap)
                sip->lap--;
            else
                sip->apid[i] = sip->apid[--sip->lap];
            LOGM("satipc: del_pid for pid %d already in the add list! "
                 "(lap=%d)",
                 pid, sip->lap);
            return 0;
        }
    }
    if (sip->ldp >= MAX_PIDS) { // send the whole list instead
        sip->force_pids = true;
        return 0;
    }
    sip->dpid[sip->ldp] = static_cast<uint16_t>(pid);
    sip->ldp++;
    return 0;
}

#define FILL(req, val)                                                         \
    do {                                                                       \
        auto fill_ = (val);                                                    \
        if (fill_.has_value())                                                 \
            strlcatf(url, url_len, len, req, *fill_);                          \
    } while (0)

// String sibling: reverse_lookup yields "" for AUTO/missing entries, and an
// empty value must be omitted like the old default checks did.
#define FILL_STR(req, val)                                                     \
    do {                                                                       \
        auto fill_ = (val);                                                    \
        if (fill_.has_value() && (*fill_)[0])                                  \
            strlcatf(url, url_len, len, req, *fill_);                          \
    } while (0)

void get_s2_url(adapter *ad, char *url, int url_len) {
    int len = 0;
    transponder *tp = &ad->tp;
    satipc *sip = get_satip(ad->id);
    if (!sip)
        return;
    url[0] = 0;
    std::optional<int> satip_fe =
        (sip->satip_fe > 0) ? std::make_optional(sip->satip_fe) : std::nullopt;

    FILL("src=%d", tp->diseqc);
    FILL("&fe=%d", satip_fe);
    FILL("&freq=%d",
         tp->freq ? std::make_optional(*tp->freq / 1000) : std::nullopt);
    FILL_STR("&msys=%s",
             tp->sys ? std::make_optional(
                           fe_delsys_map.reverse_lookup(*tp->sys).data())
                     : std::nullopt);
    FILL_STR("&mtype=%s",
             tp->mtype
                 ? std::make_optional(
                       fe_modulation_map.reverse_lookup(*tp->mtype).data())
                 : std::nullopt);
    FILL_STR(
        "&pol=%s",
        tp->pol ? std::make_optional(fe_pol_map.reverse_lookup(*tp->pol).data())
                : std::nullopt);
    FILL("&sr=%d", tp->sr ? std::make_optional(*tp->sr / 1000) : std::nullopt);
    FILL_STR(
        "&fec=%s",
        tp->fec ? std::make_optional(fe_fec_map.reverse_lookup(*tp->fec).data())
                : std::nullopt);
    FILL_STR("&ro=%s", tp->ro
                           ? std::make_optional(
                                 fe_rolloff_map.reverse_lookup(*tp->ro).data())
                           : std::nullopt);
    FILL_STR("&plts=%s",
             tp->plts ? std::make_optional(
                            fe_pilot_map.reverse_lookup(*tp->plts).data())
                      : std::nullopt);
    FILL("&isi=%d", tp->plp_isi);
    FILL_STR("&plsm=%s",
             tp->pls_mode
                 ? std::make_optional(
                       fe_pls_mode_map.reverse_lookup(*tp->pls_mode).data())
                 : std::nullopt);
    FILL("&plsc=%d", tp->pls_code);
    url[len] = 0;
}

void get_c2_url(adapter *ad, char *url, int url_len) {
    int len = 0;
    transponder *tp = &ad->tp;
    satipc *sip = get_satip(ad->id);
    if (!sip)
        return;
    url[0] = 0;
    std::optional<int> satip_fe =
        (sip->satip_fe > 0) ? std::make_optional(sip->satip_fe) : std::nullopt;

    FILL("freq=%.1f",
         tp->freq ? std::make_optional(*tp->freq / 1000.0) : std::nullopt);
    FILL("&fe=%d", satip_fe);
    FILL("&sr=%d", tp->sr ? std::make_optional(*tp->sr / 1000) : std::nullopt);
    FILL_STR("&msys=%s",
             tp->sys ? std::make_optional(
                           fe_delsys_map.reverse_lookup(*tp->sys).data())
                     : std::nullopt);
    FILL_STR("&mtype=%s",
             tp->mtype
                 ? std::make_optional(
                       fe_modulation_map.reverse_lookup(*tp->mtype).data())
                 : std::nullopt);
    FILL_STR("&gi=%s", tp->gi ? std::make_optional(
                                    fe_gi_map.reverse_lookup(*tp->gi).data())
                              : std::nullopt);
    FILL_STR(
        "&fec=%s",
        tp->fec ? std::make_optional(fe_fec_map.reverse_lookup(*tp->fec).data())
                : std::nullopt);
    FILL_STR("&tmode=%s",
             tp->tmode ? std::make_optional(
                             fe_tmode_map.reverse_lookup(*tp->tmode).data())
                       : std::nullopt);
    FILL("&specinv=%d", tp->inversion && *tp->inversion != INVERSION_AUTO
                            ? tp->inversion
                            : std::nullopt);
    FILL("&t2id=%d", tp->t2id);
    FILL("&sm=%d", tp->sm);
    FILL("&plp=%d", tp->plp_isi);
    url[len] = 0;
}

void get_t2_url(adapter *ad, char *url, int url_len) {
    int len = 0;
    transponder *tp = &ad->tp;
    satipc *sip = get_satip(ad->id);
    if (!sip)
        return;
    url[0] = 0;
    std::optional<int> satip_fe =
        (sip->satip_fe > 0) ? std::make_optional(sip->satip_fe) : std::nullopt;

    FILL("freq=%.1f",
         tp->freq ? std::make_optional(*tp->freq / 1000.0) : std::nullopt);
    FILL("&fe=%d", satip_fe);
    FILL("&bw=%d",
         tp->bw ? std::make_optional(*tp->bw / 1000000) : std::nullopt);
    FILL_STR("&msys=%s",
             tp->sys ? std::make_optional(
                           fe_delsys_map.reverse_lookup(*tp->sys).data())
                     : std::nullopt);
    FILL_STR("&mtype=%s",
             tp->mtype
                 ? std::make_optional(
                       fe_modulation_map.reverse_lookup(*tp->mtype).data())
                 : std::nullopt);
    FILL_STR("&gi=%s", tp->gi ? std::make_optional(
                                    fe_gi_map.reverse_lookup(*tp->gi).data())
                              : std::nullopt);
    FILL_STR("&tmode=%s",
             tp->tmode ? std::make_optional(
                             fe_tmode_map.reverse_lookup(*tp->tmode).data())
                       : std::nullopt);
    FILL("&specinv=%d", tp->inversion && *tp->inversion != INVERSION_AUTO
                            ? tp->inversion
                            : std::nullopt);
    FILL("&c2tft=%d", tp->c2tft);
    FILL("&ds=%d", tp->ds);
    FILL("&plp=%d", tp->plp_isi);
    url[len] = 0;
}

#undef FILL

int http_request(adapter *ad, char *url, const char *method) {
    char session[200];
    char buf[2048];
    char sid[40];
    const char *qm;
    int ptr = 0;
    int lb, remote_socket;
    static constexpr char format[] =
        "%s rtsp://%s:%d/%s%s%s RTSP/1.0\r\nCSeq: %d%s\r\n\r\n";
    satipc *sip = get_satip(ad->id);
    if (!sip)
        return 0;

    if (sip->expect_reply) {
        LOG("%s: not sending method %s: url %s", __FUNCTION__, method, url);
        return 0;
    }

    session[0] = 0;
    sid[0] = 0;
    remote_socket =
        (sip->transport_type == SIP_TRANSPORT_TCP) ? ad->sock : ad->fe_sock;

    if (!sip->sent_transport && (method[0] == 'S' || method[0] == 'P')) {
        sip->last_setup = getTick();
        sip->sent_transport = true;
        sip->stream_id = -1;
        ad->err = 0;
        sip->session[0] = 0;
#ifndef DISABLE_SRT
        if (sip->transport_type == SIP_TRANSPORT_SRT)
            strcatf(session, ptr, "\r\nTransport: RTP/AVP/SRT;srt_streamid=%s",
                    sip->srt_streamid.c_str());
        else
#endif
            if (sip->transport_type == SIP_TRANSPORT_TCP)
            strcatf(session, ptr, "\r\nTransport: RTP/AVP/TCP;interleaved=0-1");
        else
            strcatf(session, ptr,
                    "\r\nTransport: RTP/AVP;unicast;client_port=%d-%d",
                    sip->listen_udp, sip->listen_udp + 1);
    }
    if (sip->session[0])
        strcatf(session, ptr, "\r\nSession: %s", sip->session);

    ptr = static_cast<int>(strlen(session));

    if (strcmp(method, "OPTIONS") == 0) {
        strcatf(session, ptr, "\r\nUser-Agent: %s %s", app_name, app_version);
        sip->last_cmd = RTSP_OPTIONS;
    }

    if (strcmp(method, "DESCRIBE") == 0) {
        strcatf(session, ptr, "\r\nAccept: application/sdp");
        sip->last_cmd = RTSP_DESCRIBE;
    }

    if (!strcmp(method, "PLAY"))
        sip->last_cmd = RTSP_PLAY;
    else if (!strcmp(method, "TEARDOWN"))
        sip->last_cmd = RTSP_TEARDOWN;
    else if (!strcmp(method, "SETUP"))
        sip->last_cmd = RTSP_SETUP;

    qm = "?";
    if (!url || !url[0])
        qm = "";

    if (!url)
        url = (char *)"";

    if (sip->stream_id != -1)
        sprintf(sid, "stream=%d", sip->stream_id);

    lb = snprintf(buf, sizeof(buf), format, method, sip->sip, sip->sport, sid,
                  qm, url, sip->cseq++, session);

    LOG("satipc_http_request (adapter %d): sock %d: [[ %s %s ]]", ad->id,
        remote_socket, method, url);
    LOGM("%s", buf); // LOGM->LOG

    if (remote_socket >= 0) {
        sockets_write(remote_socket, buf, static_cast<size_t>(lb));
        sip->expect_reply = true;
        sip->last_response_sent = getTick();
    } else
        LOG("%s: remote socket is -1", __FUNCTION__);
    return 0;
}

void tune_url(adapter *ad, char *url, int url_len) {
    url[0] = 0;
    switch (ad->sys[0]) {
    case SYS_DVBS2:
    case SYS_DVBS:
        get_s2_url(ad, url, url_len);
        break;
    case SYS_DVBC2:
    case SYS_DVBC_ANNEX_A:
        get_c2_url(ad, url, url_len);
        break;
    case SYS_DVBT2:
    case SYS_DVBT:
    case SYS_ISDBT:
        get_t2_url(ad, url, url_len);
        break;
    default:
        LOG("No system specified %d", ad->sys[0]);
        break;
    }
}

// Sends the SETUP command and force sending the transport

int satipc_send_setup(adapter *ad, satipc *sip) {
    char url[1000];
    tune_url(ad, url, sizeof(url) - 1);
    int len = static_cast<int>(strlen(url));

    // ignore all the packets until we handle 200 for the next PLAY
    sip->ignore_packets = true;
    // ask the next PLAY command to send the pids
    sip->want_tune = false;
    sip->want_commit = true;

    sip->sent_transport = false;
    strcatf(url, len, "&pids=none");
    http_request(ad, url, "SETUP");
    return 0;
}

void satipc_get_pids(adapter *ad, satipc *sip, char *url, int size,
                     int send_pids) {
    char tmp_url[1000];
    int len = 0;

    // Use pids= only when forced to use pids=
    if (sip->force_pids) {
        send_pids = 1;
        sip->force_pids = false; // one shot: full list goes out once
    }

    if (!sip->lap && !sip->ldp)
        send_pids = 1;

    get_adapter_pids(ad->id, tmp_url, sizeof(tmp_url));
    if ((!strcmp(tmp_url, "all") || !strcmp(tmp_url, "none"))) {
        send_pids = 1;
    }
    if (!strcmp(tmp_url, "all") && sip->no_pids_all) {
        int tmp_len = 0;
        strcatf(tmp_url, tmp_len,
                "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20");
    }

    if (send_pids) {
        strlcatf(url, size, len, "pids=");
        _strncpy(url + len, tmp_url, size - len);
        sip->lap = 0;
        sip->ldp = 0;
        return;
    }

    if (sip->lap) {
        int i;
        strlcatf(url, size, len, "addpids=");
        for (i = 0; i < sip->lap; i++)
            strlcatf(url, size, len, "%d,", sip->apid[i]);
        url[--len] = 0;
        sip->lap = 0;
    }

    if (sip->ldp) {
        int i;
        if (len > 0) // an addpids= parameter was already written above
            strlcatf(url, size, len, "&");
        strlcatf(url, size, len, "delpids=");
        for (i = 0; i < sip->ldp; i++)
            strlcatf(url, size, len, "%d,", sip->dpid[i]);
        url[--len] = 0;
        sip->ldp = 0;
    }
    return;
}
int satipc_send_play(adapter *ad) {
    char url[1000];
    satipc *sip = get_satip(ad->id);
    int len = 0;

    if (!sip)
        return 0;

    url[0] = 0;
    if (sip->want_tune + sip->lap + sip->ldp + sip->force_pids == 0)
        LOG_AND_RETURN(0, "adapter %d: Nothing to commit", ad->id);
    int use_pids = 0;

    if (sip->want_tune || !sip->sent_transport) {
        tune_url(ad, url, sizeof(url) - 1);
        sip->ignore_packets = true;

        len = static_cast<int>(strlen(url));
        strcatf(url, len, "&");
        use_pids = 1;
    }

    satipc_get_pids(ad, sip, url + len, static_cast<int>(sizeof(url)) - len,
                    use_pids);
    sip->want_tune = false;
    http_request(ad, url, "PLAY");
    return 0;
}
int satipc_send_teardown(adapter *ad, satipc *sip) {
    if (sip->stream_id != -1) {
        http_request(ad, NULL, "TEARDOWN");
    } else
        LOG("Unable to send TEARDOWN for adapter %d (stream_id %d)", ad->id,
            sip->stream_id);
    sip->session[0] = 0;
    sip->stream_id = -1;
    sip->sent_transport = false;
    return 0;
}

int satipc_send_describe(adapter *ad, satipc *sip) {
    // Use describe to get the signal of the adapter
    if (sip->expect_reply || ad->strength || sip->state != SATIP_STATE_PLAY)
        return 0;

    sip->num_describe++;
    if (sip->num_describe < 4 && sip->num_describe >= 0)
        http_request(ad, NULL, "DESCRIBE");
    else
        sip->num_describe = 0;

    return 0;
}
// The following flags are used to make a decision upon the request:
// - want_tune: if new tuning parameters are set
// - want_commit: pids or tuning parameters have changed
// -
int satipc_request(adapter *ad) {
    int err = 0;
    satipc *sip = get_satip(ad->id);
    if (!sip)
        return 0;

    LOG("satipc: request for adapter %d, state %d, freq %d, pids to add %d, "
        "pids to delete %d, expect_reply %d, want_tune %d, "
        "last_cmd %d, "
        "sent_transport %d, closed_rtsp %d",
        ad->id, sip->state, ad->tp.freq.value_or(0), sip->lap, sip->ldp,
        sip->expect_reply, sip->want_tune, sip->last_cmd, sip->sent_transport,
        sip->rtsp_socket_closed);

    if (sip->rtsp_socket_closed || sip->restart_pending)
        return 0;

    if ((ad->tp.freq.value_or(0) == 0) &&
        ((sip->state == SATIP_STATE_INACTIVE) ||
         (sip->state == SATIP_STATE_SETUP) || (sip->state == SATIP_STATE_PLAY)))
        return 0;

    if (!ad->sid_cnt &&
        (sip->state == SATIP_STATE_SETUP || sip->state == SATIP_STATE_PLAY))
        return 0;

    std::lock_guard<SMutex> lock(sip->mutex);

    if (sip->expect_reply) {
        return 0;
    }

    // if TEARDOWN has been recently received then re-start the session,
    // unless the adapter is in error state after giving up (#904)
    if (sip->state == SATIP_STATE_INACTIVE && !ad->err &&
        sip->last_cmd == RTSP_TEARDOWN)
        sip->state = SATIP_STATE_SETUP;

    // set the init parameters
    if (sip->state == SATIP_STATE_SETUP) {
        sip->sent_transport = false;
        sip->stream_id = -1;
        sip->session[0] = 0;
        sip->want_tune = true;
        sip->want_commit = true;
    }

    // PLAY contains the setup details as well
    if (sip->state == SATIP_STATE_SETUP && sip->option_no_setup) {
        sip->state = SATIP_STATE_PLAY;
    }

    if (sip->sent_transport == 0) {
#ifndef DISABLE_SRT
        // No SRT socket, no SETUP: never advertise a dead streamid, the
        // timeout path retries.
        if (satipc_open_srt(ad, sip))
            return 0;
#endif
    }

    LOGM("satipc: for adapter %d, executing state %d", ad->id, sip->state);
    switch (sip->state) {
    case SATIP_STATE_SETUP:
        err = satipc_send_setup(ad, sip);
        break;

    case SATIP_STATE_PLAY:
        err = satipc_send_play(ad);
        break;

    case SATIP_STATE_TEARDOWN:
        err = satipc_send_teardown(ad, sip);
        break;
    }

    if (err) {
        return 0;
    }

    satipc_send_describe(ad, sip);

    return 0;
}

int satipc_commit(adapter *ad) {
    satipc *sip = get_satip(ad->id);
    if (!sip)
        LOG_AND_RETURN(0, "No satip client found for adapter %d", ad->id);

    LOG("satipc: commit on freq %d, sys %d for adapter %d (expect reply "
        "%d)",
        ad->tp.freq.value_or(0) / 1000, ad->tp.sys.value_or(SYS_UNDEFINED),
        ad->id, sip->expect_reply);

    sip->want_commit = true;

    return satipc_request(ad);
}
int satipc_tune(int aid, transponder *) {
    adapter *ad;
    satipc *sip;
    get_ad_and_sipr(aid, 1);
    LOG("satipc: tuning to freq %d, sys %d for adapter %d (state %d, "
        "expect_reply %d)",
        ad->tp.freq.value_or(0) / 1000, ad->tp.sys.value_or(SYS_UNDEFINED), aid,
        sip->state, sip->expect_reply);
    ad->err = 0;
    sip->want_commit = false;
    sip->want_tune = true;
    // ignore all the packets until we get 200 from the server
    sip->ignore_packets = true;
    sip->lap = 0;
    sip->ldp = 0;
    if (sip->restart_when_tune) {
        if (!sip->rtsp_socket_closed && ad->sock >= 0) {
            LOG("Restart needed for satip adapter %d", sip->id);
            sip->state = SATIP_STATE_TEARDOWN;
            satipc_request(ad);
            sip->restart_needed = true;
            // Tune holds the adapter and stream locks and deleting the socket
            // would lock it after them: the poller closes the old one and
            // satipc_close_rtsp() starts the new one
            sip->restart_pending = true;
            sip->restart_time = getTick();
            sockets_force_close(ad->sock);
            sip->state = SATIP_STATE_DISCONNECTED;
        } else if (!sip->restart_pending) {
            // Start a new rtsp socket
            satipc_open_rtsp_socket(ad, sip,
                                    false); // is_init=false for tune restart
        }
    }
    // if TEARDOWN has been already sent and session was destroyed, re-start the
    // session
    if (sip->state == SATIP_STATE_INACTIVE && !sip->restart_pending)
        sip->state = SATIP_STATE_SETUP;

    return 0;
}

fe_delivery_system_t satipc_delsys(int, int, fe_delivery_system_t *) {
    return (fe_delivery_system_t)0;
}

std::string satipc_name(int aid, int) {
    adapter *ad = get_adapter(aid);
    satipc *sip = get_configured_satip(aid);

    if (!ad)
        return "";
    if (!sip)
        return "";

    std::ostringstream ss;
    ss << "[" << fe_delsys_map.reverse_lookup((fe_delivery_system_t)ad->sys[0]) << "] ";
    ss << sip->sip << ":" << sip->sport << " @ "
       << str_transport_type[sip->transport_type];
    return ss.str();
}

void satipc_free(adapter *) {}

int add_satip_server(char *host, int port, int fe, uint8_t delsys,
                     char *source_ip, satipc_transport_type transport,
                     bool no_pids_all) {
    int i, k;
    adapter *ad;
    satipc *sip;
    for (i = 0; i < MAX_ADAPTERS; i++) {
        adapter *slot = get_adapter_slot(i);
        if (!slot || slot->type == 0) {
            if (is_adapter_disabled(i))
                continue;
            if (!slot)
                slot = get_or_alloc_adapter(i);
            if (!satip[i]) {
                satip[i] = new satipc();
            }
            if (slot && satip[i])
                break;
        }
    }
    if (i == MAX_ADAPTERS)
        LOG_AND_RETURN(1, "MAX_ADAPTERS reached");

    sip = satip[i];
    ad = get_adapter_slot(i);
    std::lock_guard<SMutex> lock(ad->mutex);
    ad->id = i;
    ad->open = satipc_open_device;
    ad->set_pid = satipc_set_pid;
    ad->del_filters = satipc_del_filters;
    ad->commit = satipc_commit;
    ad->tune = satipc_tune;
    ad->delsys = satipc_delsys;
    ad->name = satipc_name;
    ad->post_init = satip_post_init;
    ad->standby = satip_standby_device;
    ad->close = satip_close_device;
    ad->free = satipc_free;
    ad->type = ADAPTER_SATIP;

    for (k = 0; k < 10; k++)
        ad->sys[k] = (fe_delivery_system_t)0;

    ad->sys[0] = (fe_delivery_system_t)delsys;
    ad->tp.sys = (fe_delivery_system_t)delsys;
    safe_strncpy(sip->sip, host);
    sip->satip_fe = fe;
    sip->static_config = 1;
    sip->sport = port;
    sip->source_ip[0] = 0;
    if (source_ip) {
        safe_strncpy(sip->source_ip, source_ip);
    }

    if (ad->sys[0] == SYS_DVBS2)
        ad->sys[1] = SYS_DVBS;
    if (ad->sys[0] == SYS_DVBT2)
        ad->sys[1] = SYS_DVBT;
    if (ad->sys[0] == SYS_DVBC2)
        ad->sys[1] = SYS_DVBC_ANNEX_A;
    sip->addpids = 1;
    sip->setup_pids = 0;
    sip->tcp_size = 0;
    sip->tcp_data = NULL;
    sip->transport_type = transport;
    sip->no_pids_all = no_pids_all;

    if (i + 1 > a_count)
        a_count = i + 1; // update adapter counter

    ad->adapter_name = ad->name(i, ad->fe);

    LOG("AD%d: Satip device %s port %d delsys %d: %s %s, fe %d, total "
        "number "
        "of "
        "devices %d",
        ad->id, sip->sip, sip->sport, ad->sys[0],
        fe_delsys_map.reverse_lookup(ad->sys[0]).data(),
        fe_delsys_map.reverse_lookup(ad->sys[1]).data(), sip->satip_fe,
        a_count);

    return sip->id;
}

// [*][~][DELSYS:][FE_ID@][source_ip/]host[:port]
void find_satip_adapter() {
    char host[100];
    char source_ip[100];
    int port;
    bool no_pids_all;
    int fe;
    uint8_t delsys;

    if (!opts.satip_servers || !opts.satip_servers[0])
        return;

    auto arg = split(opts.satip_servers, ',');

    for (const auto &token_val : arg) {
        std::string_view token = token_val;
        satipc_transport_type transport =
            opts.satip_rtsp_over_tcp ? SIP_TRANSPORT_TCP : SIP_TRANSPORT_UDP;
        no_pids_all = false;

        if (!token.empty() && token[0] == '^') {
            token.remove_prefix(1);
#ifdef DISABLE_SRT
            FAIL("SRT support is disabled, install libsrt-openssl-dev");
#else
            transport = SIP_TRANSPORT_SRT;
#endif
        }
        if (!token.empty() && token[0] == '*') {
            if (transport == SIP_TRANSPORT_TCP)
                transport = SIP_TRANSPORT_UDP;
            else if (transport == SIP_TRANSPORT_UDP)
                transport = SIP_TRANSPORT_TCP;
            token.remove_prefix(1);
        }
        if (!token.empty() && token[0] == '~') {
            no_pids_all = true;
            token.remove_prefix(1);
        }

        size_t sep1 = token.find(':');
        size_t sep2 = std::string_view::npos;
        if (sep1 != std::string_view::npos) {
            sep2 = token.find(':', sep1 + 1);
        }

        std::string_view system_part = "";
        std::string_view host_part = "";
        std::string_view port_part = "";

        std::string_view first_segment =
            (sep1 != std::string_view::npos) ? token.substr(0, sep1) : token;
        if (fe_delsys_map.lookup(first_segment).has_value()) {
            system_part = first_segment;
            if (sep1 == std::string_view::npos) {
                LOG("Found only the system for satip adapter %.*s",
                    (int)token.size(), token.data());
                continue;
            }
            if (sep2 != std::string_view::npos) {
                host_part = token.substr(sep1 + 1, sep2 - sep1 - 1);
                port_part = token.substr(sep2 + 1);
            } else {
                host_part = token.substr(sep1 + 1);
            }
        } else {
            if (sep1 != std::string_view::npos) {
                host_part = token.substr(0, sep1);
                port_part = token.substr(sep1 + 1);
            } else {
                host_part = token;
            }
        }

        if (system_part.empty())
            system_part = "dvbs2";
        if (port_part.empty())
            port_part = "554";

        delsys = fe_delsys_map.lookup(system_part).value_or(SYS_UNDEFINED);
        port = parse_int(port_part);

        fe = -1;
        source_ip[0] = 0;

        std::string_view actual_host = host_part;
        size_t at_pos = actual_host.find('@');
        if (at_pos != std::string_view::npos) {
            fe = parse_int(actual_host.substr(0, at_pos));
            actual_host = actual_host.substr(at_pos + 1);
        }

        size_t slash_pos = actual_host.find('/');
        if (slash_pos != std::string_view::npos) {
            std::string source_ip_str(actual_host.substr(0, slash_pos));
            safe_strncpy(source_ip, source_ip_str.c_str());
            actual_host = actual_host.substr(slash_pos + 1);
        }

        std::string host_str(actual_host);
        safe_strncpy(host, host_str.c_str());

        add_satip_server(host, port, fe, delsys, source_ip, transport,
                         no_pids_all);
    }
}

void detect_tuners_satip(char *host, int port, int *tuners) {
    size_t i;
    for (i = 0; i < MAX_ADAPTERS; i++)
        if (satip[i] && a[i]) {
            if (!strcmp(satip[i]->sip, host) && (satip[i]->sport == port))
                tuners[a[i]->sys[0]]++;
        }
}

void disable_satip_server(char *host, int port) {
    size_t i;
    for (i = 0; i < MAX_ADAPTERS; i++)
        if (satip[i] && a[i] && a[i]->type == ADAPTER_SATIP) {
            if (!strcmp(satip[i]->sip, host) && (satip[i]->sport == port)) {
                a[i]->type = 0;
                if (a[i]->enabled)
                    request_adapter_close(a[i]);
            }
        }
}

Ssatip_xml_data sxd[MAX_SATIP_XML];
const char *satip_delsys[] = {
    "undefined", "DVBC",  "ATSCC", "DVBT",  "DSS",    "DVBS",  "DVBS2", "DVBH",
    "ISDBT",     "ISDBS", "ISDBC", "ATSCT", "ATSCMH", "DMBTH", "CMMB",  "DAB",
    "DVBT2",     "TURBO", "DVBCC", "DVBC2", NULL,     NULL,    NULL,    NULL};

int satip_getxml_data(void *data, int len, void *opaque, Shttp_client *h) {
    auto *s = static_cast<Ssatip_xml_data *>(opaque);
    if (s->failed)
        return 0;
    if (!data) {
        const std::string_view response(s->xml, s->xml_len);
        const auto body = http_response_body(response, h->eof);
        if (!body) {
            LOG("Incomplete or invalid HTTP response for %s", s->url);
            return 0;
        }
        const auto start = body->find("<satip:X_SATIPCAP");
        const auto tag = body->find('>', start);
        const auto end = body->find("</satip:X_SATIPCAP>", tag);
        if (end == std::string_view::npos ||
            (body->contains("<root") &&
             body->find("</root>", end) == std::string_view::npos)) {
            LOG("Incomplete SAT>IP description for %s", s->url);
            return 0;
        }

        uint8_t order[MAX_DVBAPI_SYSTEMS];
        int i_order = 0;
        int i, j;
        safe_strncpy(s->host, h->host);
        s->port = 554;
        const auto header = response.substr(0, response.size() - body->size());
        constexpr std::string_view port_field = "X-SATIP-RTSP-Port:";
        const auto port = header.find(port_field);
        if (port != std::string_view::npos)
            s->port = parse_int(header.substr(port + port_field.size()), 554);

        auto arg = split(body->substr(tag + 1, end - tag - 1), ',');
        for (const auto &arg_item : arg) {
            size_t dash = arg_item.find('-');
            std::string_view system_name = (dash != std::string_view::npos)
                                               ? arg_item.substr(0, dash)
                                               : arg_item;
            auto ds_opt = fe_delsys_map.lookup(system_name);
            if (!ds_opt) {
                LOG("Could not determine the delivery system for %.*s",
                    (int)arg_item.size(), arg_item.data());
                continue;
            }
            fe_delivery_system_t ds = ds_opt.value();
            int t = parse_int((dash != std::string_view::npos)
                                  ? arg_item.substr(dash + 1)
                                  : "",
                              -1);
            if (ds < 0 || ds >= MAX_DVBAPI_SYSTEMS || t < 0 ||
                i_order >= (int)sizeof(order)) {
                LOG("Could not determine the delivery system for %.*s (%d) "
                    "tuners %d, "
                    "order %d",
                    (int)arg_item.size(), arg_item.data(), ds, t, i_order);
                continue;
            }
            s->tuners[ds] = t;
            order[i_order++] = ds;
            LOGM("%s: %d tuners for %s", satip_delsys[ds], t, s->url);
        }
        int tuners[MAX_DVBAPI_SYSTEMS];
        memset(tuners, 0, sizeof(tuners));
        detect_tuners_satip(s->host, s->port, tuners);
        if (memcmp(tuners, s->tuners, sizeof(tuners))) {
            int fe = 0;
            LOG("updating tuners for %s, host: %s, satip port %d", s->url,
                s->host, s->port);
            disable_satip_server(s->host, s->port);
            for (i = 0; i < i_order; i++) {
                uint8_t ds = order[i];
                for (j = 0; j < s->tuners[ds]; j++)
                    add_satip_server(s->host, s->port, fe++, ds, NULL,
                                     opts.satip_rtsp_over_tcp
                                         ? SIP_TRANSPORT_TCP
                                         : SIP_TRANSPORT_UDP,
                                     0);
            }
            getAdaptersCount();
        } else
            LOG("No change for satip xml: %s", s->url);
        return 0;
    }
    if (len < 0 || static_cast<size_t>(len) >= sizeof(s->xml) - s->xml_len ||
        memchr(data, 0, static_cast<size_t>(len))) {
        s->failed = true;
        LOG("Invalid or oversized response for %s", s->url);
        return 0;
    }
    memcpy(s->xml + s->xml_len, data, static_cast<size_t>(len));
    s->xml_len += static_cast<size_t>(len);
    s->xml[s->xml_len] = 0;
    return 0;
}

int satip_getxml(void *) {
    size_t i;
    if (!opts.satip_xml)
        return 1;
    memset(sxd, 0, sizeof(sxd));
    auto arg = split(opts.satip_xml, ',');
    for (i = 0; i < arg.size() && i < MAX_SATIP_XML; i++) {
        std::string url_str(arg[i]);
        safe_strncpy(sxd[i].url, url_str.c_str());
        http_client(sxd[i].url, satip_getxml_data, &sxd[i]);
    }
    return 0;
}

char *init_satip_pointer(size_t len) {
    char *p = (char *)malloc(len);
    if (p)
        p[0] = 0;
    else
        LOG("could not allocate %zu bytes for satip pointers", len);
    return p;
}

_symbols satipc_sym[] = {{"ad_satip", VAR_AARRAY_STRING, satip, 1, MAX_ADAPTERS,
                          offsetof(satipc, sip)},
                         {"ad_satip_transport_type", VAR_AARRAY_INT, satip, 1,
                          MAX_ADAPTERS, offsetof(satipc, transport_type)},
                         {NULL, 0, NULL, 0, 0, 0}};
