/*
   - * Copyright (C) 2014-2020 Catalin Toda <catalinii@yahoo.com>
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

#include "dvbapi.h"
#include "adapter.h"
#include "api/symbols.h"
#include "api/variables.h"
#include "dvb.h"
#include "minisatip.h"
#include "pmt.h"
#include "socketworks.h"
#include "tables.h"
#include "utils.h"

#include "utils/ticks.h"

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <format>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <ranges>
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

#define DEFAULT_LOG LOG_DVBAPI

// Descramble watchdog timings (ms)
constexpr int64_t DVBAPI_STALL_MS = 3000;     // scrambled packets, no decrypt
constexpr int64_t DVBAPI_KEY_GRACE_MS = 5000; // a new key waits for its CWs
constexpr int64_t DVBAPI_SCRAMBLED_RECENT_MS = 2000; // still scrambled
// Per PMT id, under its PMT lock: each restart without a decrypt since
// doubles the grace of the next key, up to 320 s
struct DvbapiWatchdog {
    int64_t decrypt_ok;
    int restarts;
};
static std::array<DvbapiWatchdog, MAX_PMT> watchdog;

// Read by the adapter threads, written by the socket thread
std::atomic<int> dvbapi_sock{-1};
std::atomic<int> sock{0};
std::atomic<int> dvbapi_is_enabled{0};
std::atomic<int> network_mode{1};
std::atomic<int> dvbapi_ca{-1};
int enabledKeys = 0;
int dvbapi_protocol_version = DVBAPI_PROTOCOL_VERSION;
int oscam_version;

int64_t dvbapi_last_close = 0;

SegmentedPool<SKey *, KEYS_BUCKETS, MAX_KEYS> keys;
unsigned char read_buffer[8192];
extern char *listmgmt_str[];

// Single write() is kernel-atomic; the failure close is idempotent.
#define TEST_WRITE(a, xlen)                                                    \
    {                                                                          \
        ssize_t x;                                                             \
        if ((x = (a)) != (xlen)) {                                             \
            LOG("write to dvbapi socket failed (%zd out of %d), closing "      \
                "socket %d, "                                                  \
                "errno %d, error: %s",                                         \
                x, (int)xlen, sock.load(), errno, strerror(errno));            \
            dvbapi_close_socket();                                             \
        }                                                                      \
    }

static inline SKey *get_key(int i) {
    if (i < 0 || i >= MAX_KEYS)
        return NULL;
    SKey *k = keys[static_cast<size_t>(i)];
    if (!k || !k->enabled)
        return NULL;
    return k;
}

// Callers may hold an adapter lock: let the socket's own thread close it,
// dvbapi_close() resets the state
void dvbapi_close_socket() {
    dvbapi_is_enabled = 0;
    sockets_force_close(dvbapi_sock);
}

// The adapter threads take ad->mutex before k->mutex. Lock the adapter of
// key k_id the same way; both locks stay free when the key is gone.
static void lock_key_adapter(int k_id, std::unique_lock<SMutex> &ad_lock,
                             std::unique_lock<SMutex> &klock) {
    for (;;) {
        SKey *k = get_key(k_id);
        if (!k)
            return;
        klock = std::unique_lock<SMutex>(k->mutex);
        if (!k->enabled) {
            klock.unlock();
            return;
        }
        int aid = k->adapter;
        adapter *ad = get_adapter_nw(aid);
        if (!ad)
            return;
        klock.unlock();
        ad_lock = std::unique_lock<SMutex>(ad->mutex);
        klock.lock();
        k = get_key(k_id);
        if (k && k->enabled && k->adapter == aid)
            return;
        // key vanished or moved adapters: drop both and retry
        klock.unlock();
        ad_lock.unlock();
    }
}

int get_index_for_filter(SKey *k, int filter) {
    int i;
    for (i = 0; i < MAX_KEY_FILTERS; i++)
        if (k->filter_id[i] == filter)
            return i;
    return -1;
}

#define dvbapi_copy32r(v, a, i)                                                \
    if (change_endianness)                                                     \
    copy32rr(v, a, i) else copy32r(v, a, i)
#define dvbapi_copy16r(v, a, i)                                                \
    if (change_endianness)                                                     \
    copy16rr(v, a, i) else copy16r(v, a, i)

int dvbapi_reply(sockets *s) {
    unsigned char *b = s->buf;
    int change_endianness = 0;
    unsigned int op;
    int _pid;
    int a_id = 0, pos = 0;
    int demux, filter;

    if (s->rlen == 0) {
        send_client_info(s);
        return 0;
    }

    while (pos < s->rlen) {
        unsigned int op1;
        b = s->buf + pos;
        copy32r(op, b, 0);
        op1 = op & 0xFFFFFF;
        change_endianness = 0;
        if (op1 == CA_SET_DESCR_X || op1 == CA_SET_DESCR_AES_X ||
            op1 == CA_SET_PID_X || op1 == DMX_STOP_X ||
            op1 == DMX_SET_FILTER_X ||
            op1 == CA_SET_DESCR_AES_X) { // change endianness
            op = 0x40000000 | ((op1 & 0xFF) << 16) | (op1 & 0xFF00) |
                 ((op1 & 0xFF0000) >> 16);
            if (!(op & 0xFF0000))
                op &= 0xFFFFFF;
            LOG("dvbapi: changing endianness from %06X to %08X", op1, op);
            // b ++;
            // pos ++;
            b[4] = b[0];
            change_endianness = 1;
        }
        LOG("dvbapi read from socket %d the following data (%d bytes), pos = "
            "%d, "
            "op %08X, key %d",
            s->sock, s->rlen, pos, op, b[4]);
        //		LOGL(3, "dvbapi read from socket %d the following data
        //(%d
        // bytes), pos = %d, op %08X, key %d -> %02X %02X %02X %02X %02X %02X
        // %02X %02X %02X %02X %02X", s->sock, s->rlen, pos, op, b[4], b[0],
        // b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10]);

        // SET_FILTER and DMX_STOP change the adapter's pids (update_pids(),
        // del_filter()); the others take just their key lock below.
        std::unique_lock<SMutex> ad_lock, key_lock;
        if (op == DVBAPI_DMX_SET_FILTER || op == DVBAPI_DMX_STOP)
            lock_key_adapter(b[4] - opts.dvbapi_offset, ad_lock, key_lock);

        switch (op) {

        case DVBAPI_SERVER_INFO: {

            if (s->rlen < 6)
                return 0;
            dvbapi_copy16r(dvbapi_protocol_version, b, 4);
            char *oscam_version_str = strstr((char *)b + 7, "build r");
            if (oscam_version_str)
                oscam_version = parse_int(oscam_version_str + 7);
            LOG("dvbapi: server version %d, build %d, found, name = %s",
                dvbapi_protocol_version, oscam_version, b + 7);
            if (dvbapi_protocol_version > DVBAPI_PROTOCOL_VERSION)
                dvbapi_protocol_version = DVBAPI_PROTOCOL_VERSION;
            dvbapi_is_enabled = 1;
            pos = static_cast<int>(6 + strlen((const char *)b + 6) + 1);
            if (oscam_version > 0 && oscam_version < 11533) {
                LOG0(
                    "Oscam build %d (< 11553) is not supported after minisatip "
                    "version 1.0.1. Upgrade your oscam binary",
                    oscam_version);
            } else {
                register_dvbapi();
            }
            break;
        }

        case DVBAPI_DMX_SET_FILTER: {
            SKey *k;
            int not_found = 1;
            int i;
            if (change_endianness)
                pos += 2; // for some reason the packet is longer with 2 bytes
            pos += 65;
            dvbapi_copy16r(_pid, b, 7);
            _pid &= 0x1FFF;
            int k_id = b[4] - opts.dvbapi_offset;
            k = get_key(k_id);
            a_id = -1;
            demux = b[5];
            filter = b[6];
            i = -1;
            int fid = -1;
            int isEMM = b[9] & b[25];
            if (isEMM >= 0x82 && isEMM <= 0x8F)
                isEMM = FILTER_EMM;
            else
                isEMM = 0;
            LOG("dvbapi set filter for pid %04X (%d), key %d, demux %d, filter "
                "%d "
                "%s%s",
                _pid, _pid, k_id, demux, filter, !k ? "(KEY NOT VALID)" : "",
                isEMM ? " EMM" : "");
            LOGM("filter: %02X %02X %02X %02X %02X, mask: %02X %02X %02X %02X "
                 "%02X",
                 b[9], b[10], b[11], b[12], b[13], b[25], b[26], b[27], b[28],
                 b[29]);

            if (k) {
                std::lock_guard<SMutex> klock(k->mutex);
                if (!k->enabled)
                    break;
                a_id = k->adapter;
                int new_filter_id = -1, fpos = -1;

                for (i = 0; i < MAX_KEY_FILTERS; i++)
                    if (k->filter_id[i] >= 0 && k->pid[i] == _pid &&
                        k->demux[i] == demux && k->filter[i] == filter) {
                        not_found = 0;
                        fpos = i;
                        new_filter_id = k->filter_id[i];
                        break;
                    }
                if (not_found) {

                    fid = add_filter_mask(k->adapter, _pid, (void *)send_ecm,
                                          (void *)k, FILTER_ADD_REMOVE | isEMM,
                                          b + 9, b + 25);
                    i = get_index_for_filter(k, -1);
                    if (i >= 0 && fid >= 0) {
                        k->filter_id[i] = fid;
                        k->filter[i] = filter;
                        k->demux[i] = demux;
                        k->pid[i] = _pid;
                        k->ecm_parity[i] = -1;
                        k->ecms++;
                        update_pids(a_id);
                    } else
                        LOG("dvbapi: DMX_SET_FILTER failed, fid %d, index %d",
                            fid, i);
                } else {
                    LOG("dvbapi: filter for pid %d and key %d already exists, "
                        "fid %d",
                        _pid, k->id, new_filter_id);

                    if (set_filter_flags(new_filter_id,
                                         FILTER_ADD_REMOVE | isEMM)) {
                        k->filter_id[fpos] = -1;
                        k->pid[fpos] = -1;
                    }
                    break;
                }
            }
            break;
        }
        case DVBAPI_DMX_STOP: {
            int i;
            int k_id = b[4] - opts.dvbapi_offset;
            demux = b[5];
            filter = b[6];
            pos += 9;
            SKey *k = get_key(k_id);
            if (!k)
                break;
            std::lock_guard<SMutex> klock(k->mutex);
            if (!k->enabled)
                break;
            a_id = k->adapter;
            dvbapi_copy16r(_pid, b, 7) _pid &= 0x1FFF;
            for (i = 0; i < MAX_KEY_FILTERS; i++)
                if (k->filter[i] == filter && k->demux[i] == demux &&
                    k->pid[i] == _pid)
                    break;
            LOG("dvbapi: received DMX_STOP for key %d, index %d, adapter %d, "
                "demux "
                "%d, filter %d, pid %X (%d)",
                k_id, i, a_id, demux, filter, _pid, _pid);
            if (i < MAX_KEY_FILTERS && i >= 0) {
                del_filter(k->filter_id[i]);
                k->filter_id[i] = -1;
                k->pid[i] = -1;
            }

            if (k) {
                if (k->ecms > 0)
                    k->ecms--;
                k->last_dmx_stop = getTick();
            }

            break;
        }
        case DVBAPI_CA_SET_PID: {
            LOG("received DVBAPI_CA_SET_PID");
            pos += 13;
            break;
        }
        case DVBAPI_CA_SET_DESCR: {
            int index, parity, k_id;
            SKey *k;
            unsigned char *cw;

            pos += 21;
            k_id = b[4] - opts.dvbapi_offset;
            dvbapi_copy32r(index, b, 5);
            dvbapi_copy32r(parity, b, 9);
            cw = b + 13;
            k = get_key(k_id);
            if (k && parity >= 0 && parity < 2) {
                std::lock_guard<SMutex> klock(k->mutex);
                if (!k->enabled)
                    break;
                int correct = (((cw[0] + cw[1] + cw[2]) & 0xFF) == cw[3]) &&
                              (((cw[4] + cw[5] + cw[6]) & 0xFF) == cw[7]);

                k->key_len = 8;
                memcpy(k->cw[parity], cw, k->key_len);

                LOG("dvbapi: received DVBAPI_CA_SET_DESCR, key %d parity %d, "
                    "index %d, algo %d, "
                    "CW %s: %02X %02X %02X %02X %02X %02X %02X %02X",
                    k_id, parity, index, k->algo, correct ? "OK" : "NOK", cw[0],
                    cw[1], cw[2], cw[3], cw[4], cw[5], cw[6], cw[7]);

                send_cw(k->pmt_id, k->is_icam ? CA_ALGO_DVBCSA_ICAM : k->algo,
                        parity, cw, NULL, 0, &k->icam_ecm);
            } else
                LOG("dvbapi: invalid DVBAPI_CA_SET_DESCR, key %d parity %d, k "
                    "%p, "
                    "index %d, CW: %02X %02X %02X %02X %02X %02X %02X %02X",
                    k_id, parity, static_cast<void *>(k), index, cw[0], cw[1],
                    cw[2], cw[3], cw[4], cw[5], cw[6], cw[7]);
            break;
        }

        case DVBAPI_ECM_INFO: {
            int pos1 = s->rlen - pos;
            SKey *k = get_key(b[4] - opts.dvbapi_offset);
            std::unique_lock<SMutex> klock;
            if (k) {
                klock = std::unique_lock<SMutex>(k->mutex);
                if (!k->enabled) {
                    klock.unlock();
                    k = nullptr;
                }
            }
            unsigned char cardsystem[255];
            unsigned char reader[255];
            unsigned char from[255];
            unsigned char protocol[255];
            unsigned char len = 0;
            unsigned char *msg[5] = {cardsystem, reader, from, protocol, NULL};
            int i = 5, j = 0;
            uint16_t sid;

            copy16r(sid, b, i);

            if (k) {
                msg[0] = k->cardsystem;
                msg[1] = k->reader;
                msg[2] = k->from;
                msg[3] = k->protocol;
                copy16r(k->caid, b, i + 2);
                copy16r(k->info_pid, b, i + 4);
                copy32r(k->prid, b, i + 6);
                copy32r(k->ecmtime, b, i + 10);
            }
            i += 14;
            while (msg[j] && i < pos1) {
                len = b[i++];
                memset(msg[j], 0, sizeof(k->cardsystem));
                if (len >= sizeof(k->cardsystem) - 2)
                    len = sizeof(k->cardsystem) - 2;
                memcpy(msg[j], b + i, len);
                msg[j][len] = 0;
                i += len;
                j++;
            }
            if (i < pos1 && k)
                k->hops = b[i++];
            pos += i;
            LOG("dvbapi: ECM_INFO: key %d, SID = %04X, CAID = %04X (%s), PID = "
                "%d "
                "(%04X), ProvID = %06X, ECM time = %d ms, reader = %s, from = "
                "%s, "
                "protocol = %s, hops = %d",
                k ? k->id : -1, sid, k ? k->caid : 0, msg[0],
                k ? k->info_pid : 0, k ? k->info_pid : 0, k ? k->prid : 0,
                k ? k->ecmtime : -1, msg[1], msg[2], msg[3], k ? k->hops : 0);
            break;
        }

        case CA_SET_DESCR_MODE: {
            int k_id, algo, mode;
            SKey *k;
            pos += 17;
            k_id = b[4] - opts.dvbapi_offset;
            dvbapi_copy32r(algo, b, 9);
            dvbapi_copy32r(mode, b, 13);
            LOG("dvbapi: received DVBAPI_CA_SET_DESCR_MODE, key %d, algo %d, "
                "mode %d",
                k_id, algo, mode);
            k = get_key(k_id);
            if (!k)
                break;
            std::lock_guard<SMutex> klock(k->mutex);
            if (!k->enabled)
                break;
            set_algo(k, algo, mode);
            break;
        }

        default: {
            LOG("dvbapi: unknown operation: %02X %02X %02X %02X %02X %02X %02X "
                "%02X "
                "%02X %02X %02X",
                b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9],
                b[10]);
            pos = s->rlen;
        }
        }
    }
    s->rlen = 0;
    return 0;
}

// Caller holds pmt->mutex of k's PMT: it walks stream_pids/CA tables.
int dvbapi_send_pmt(SKey *k, uint8_t cmd_id, int force) {
    unsigned char buf[2500];
    int len;
    uint8_t listmgmt = CLM_UPDATE;
    std::lock_guard<SMutex> lock(k->mutex);
    SPMT *pmt = get_pmt(k->pmt_id);
    if (!pmt)
        return 1;

    adapter *ad = get_adapter(k->adapter);
    int demux = 0;
    int adapter_index = 0;
    if (network_mode) {
        demux = k->id + opts.dvbapi_offset;
        adapter_index = k->id + opts.dvbapi_offset;
    } else if (ad) {
        demux = ad->demux_index();
        adapter_index = ad->pa;
    }

    if (cmd_id == CMD_ID_OK_DESCRAMBLING) {
        listmgmt = CLM_ONLY;
        for (SKey *o : keys)
            if (o->id != k->id)
                listmgmt = CLM_ADD;
    }
    memset(buf, 0, sizeof(buf));
    copy32(buf, 0, AOT_CA_PMT);
    copy16(buf, 7, k->sid);
    buf[9] = 1;
    k->demux_index = demux;
    k->adapter_index = adapter_index;

    buf[12] = cmd_id;

    copy16(buf, 13, 0x8301); // adapter_device_descriptor, works only in
                             // newer versions (> 11500)
    buf[15] = static_cast<unsigned char>(adapter_index);
    copy16(buf, 16, 0x8402); // pmt_pid_descriptor
    copy16(buf, 18, pmt->pid);

    copy16(buf, 20, 0x8601); // demux_id_descriptor
    buf[22] = static_cast<unsigned char>(demux);

    copy16(buf, 23, 0x8701); // ca_device_descriptor (caX)
    buf[25] = static_cast<unsigned char>(demux);

    len = 26 + pmt_add_ca_descriptor(pmt, buf + 26, sizeof(buf) - 26,
                                     dvbapi_ca); // CA description

    // Pids associated with the PMT
    copy16(buf, 10, len - 12);

    for (const auto &stream_pid : pmt->stream_pids) {
        if (len + 5 > (int)sizeof(buf)) {
            LOG("Key %d truncating stream list, dvbapi buffer full", k->id);
            break;
        }
        len += 5;
        uint8_t type = stream_pid.type;
        int pid = stream_pid.pid;
        buf[len - 5] = type;
        copy16(buf, len - 4, pid);
        copy16(buf, len - 2, 0);
        LOGM("Key %d adding stream pid %d (%X) type %d (%x)", k->id, pid, pid,
             type, type);
    }

    copy16(buf, 4, len - 6);

    // List-management is framing, not content: hash with it zeroed
    // so ONLY->ADD flips alone do not force a re-send.
    buf[6] = 0;
    uint32_t hash = crc_32(buf, len);
    buf[6] = listmgmt;
    if (!force && k->capmt_hash_valid && hash == k->capmt_hash) {
        LOG("dvbapi key %d: PMT %d update, CAPMT unchanged (%08X), not "
            "re-sending",
            k->id, k->pmt_id, hash);
        return 0;
    }
    if (sock > 0) {
        LOG("Sending pmt %d to dvbapi server for pid %d, Channel ID %04X, key "
            "%d, "
            "adapter %d, demux %d, using socket %d (%s)",
            k->pmt_id, k->pmt_pid, k->sid, k->id, adapter_index, demux,
            sock.load(), listmgmt_str[listmgmt]);
        TEST_WRITE(write(sock, buf, static_cast<size_t>(len)), len);
        // TEST_WRITE closes the socket on short write: baseline the
        // hash only when the bytes went out.
        if (sock > 0) {
            k->capmt_hash = hash;
            k->capmt_hash_valid = 1;
        }
    }
    return 0;
}

int dvbapi_close(sockets *s) {
    LOG("requested dvbapi close for sock %d, sock_id %d", s->id, s->sock);
    sock = -1;
    dvbapi_sock = -1;
    dvbapi_is_enabled = 0;
    // Hold the adapter (keys_del reaches update_pids via del_filter),
    // not the key: keys_del takes it, and may need pmt->mutex first.
    for (int i : std::views::iota(0, MAX_KEYS)) {
        std::unique_lock<SMutex> ad_lock, klock;
        lock_key_adapter(i, ad_lock, klock);
        if (klock.owns_lock())
            klock.unlock();
        keys_del(i);
    }

    unregister_dvbapi();
    return 0;
}

int dvbapi_timeout(sockets *) {
    //    if (!enabledKeys)
    //        return 1; // close dvbapi connection
    return 0;
}

int is_adapter_active() {
    int active_adapters = 0;
    for (adapter *ad : a)
        if (ad && ad->enabled) {
            active_adapters = 1;
            break;
        }
    return active_adapters;
}

int connect_dvbapi(void *) {
    if ((sock > 0) && dvbapi_is_enabled) // already connected
    {
        int64_t ctime = getTick();

        // Index-driven: every slot is locked, including empty ones.
        for (int i : std::views::iota(0, MAX_KEYS)) {
            // keys_del() and close_pmt_for_ca() change the key's adapter
            std::unique_lock<SMutex> ad_lock, klock;
            lock_key_adapter(i, ad_lock, klock);
            SKey *k = get_key(i);
            if (!k || !klock.owns_lock())
                continue;
            if (network_mode && k->enabled && (k->ecms == 0) &&
                (k->last_dmx_stop > 0) && (ctime - k->last_dmx_stop > 3000)) {
                int pmt_id = k->pmt_id, adapter_id = k->adapter;
                LOG("Key %d active but no active filter, closing ", i);
                keys_del(i);
                klock.unlock();

                // resent the PMT if the decrypting stops
                SPMT *pmt = get_pmt(pmt_id);
                if (pmt)
                    close_pmt_for_ca(dvbapi_ca, get_adapter(adapter_id), pmt);
            }
        }

        if (!is_adapter_active())
            dvbapi_close_socket();

        return 0;
    }

    dvbapi_is_enabled = 0;

    if (!opts.dvbapi_port || !opts.dvbapi_host[0])
        return 0;

    if (!is_adapter_active())
        return 0;

    if (sock <= 0) {
        if (opts.dvbapi_host[0] == '/') {
            network_mode = 0;
            sock = connect_local_socket(opts.dvbapi_host, 1);
        } else
            sock = tcp_connect_src(opts.dvbapi_host, opts.dvbapi_port, NULL, 0,
                                   bind_dev_ip());
        if (sock < 0) {
            LOG_AND_RETURN(0, "%s: connect to %s failed", __FUNCTION__,
                           opts.dvbapi_host);
        }
        dvbapi_sock = sockets_add(sock, NULL, -1, TYPE_TCP | TYPE_CONNECT,
                                  (socket_action)dvbapi_reply,
                                  (socket_action)dvbapi_close,
                                  (socket_action)dvbapi_timeout);
        if (dvbapi_sock < 0)
            LOG_AND_RETURN(0, "%s: sockets_add failed", __FUNCTION__);
        set_socket_buffer(dvbapi_sock, read_buffer, sizeof(read_buffer));
        sockets_timeout(dvbapi_sock, 2000); // 2s timeout to close the socket
        return 0;
    }
    return 0;
}

int poller_sock;
void init_dvbapi() {
    int sec = 1;
    poller_sock = sockets_add(SOCK_TIMEOUT, NULL, -1, TYPE_UDP, NULL, NULL,
                              (socket_action)connect_dvbapi);
    sockets_timeout(poller_sock, sec * 1000); // try to connect every 1s
    set_sockets_rtime(poller_sock, -sec * 1000);
}

void send_client_info(sockets *s) {
    char buf[1000];
    unsigned char len;
    memset(buf, 0, sizeof(buf));
    copy32(buf, 0, DVBAPI_CLIENT_INFO);
    copy16(buf, 4, dvbapi_protocol_version) len = static_cast<unsigned char>(
        sprintf(buf + 7, "%s/%s", app_name, app_version));
    buf[6] = static_cast<char>(len);
    dvbapi_is_enabled = 1;
    TEST_WRITE(write(s->sock, buf, len + 7), len + 7);
}

int send_ecm(int filter_id, unsigned char *b, int len, void *opaque) {
    SKey *k = NULL;
    SFilter *f;
    SPMT *pmt;
    uint8_t buf[1600];
    int i, pid;
    int filter, demux;
    int old_parity;
    int valid_cw;

    if (!dvbapi_is_enabled)
        return 0;
    f = get_filter(filter_id);
    if (!f)
        LOG_AND_RETURN(0, "%s: filter %d not found", __FUNCTION__, filter_id);

    pid = f->pid;

    k = (SKey *)opaque;
    if (!k || !k->enabled)
        LOG_AND_RETURN(0, "%s: key is null pid %d and filter %d", __FUNCTION__,
                       pid, filter_id);
    std::lock_guard<SMutex> klock(k->mutex);
    if (!k->enabled)
        LOG_AND_RETURN(0, "%s: key is null pid %d and filter %d", __FUNCTION__,
                       pid, filter_id);
    pmt = get_pmt(k->pmt_id);
    if (!pmt)
        LOG_AND_RETURN(0, "%s: PMT not found for pid %d and filter %d",
                       __FUNCTION__, pid, filter_id);

    i = get_index_for_filter(k, filter_id);
    if (i == -1)
        LOG_AND_RETURN(0, "%s: filter %d not found", __FUNCTION__, filter_id);

    demux = k->demux[i];
    filter = k->filter[i];

    valid_cw = pmt->cw.load() != nullptr;

    if ((getTick() - k->last_ecm > 1000) && !valid_cw)
        k->ecm_parity[i] = -1;

    if (!opts.send_all_ecm && (b[0] == 0x80 || b[0] == 0x81) &&
        (b[0] & 1) == k->ecm_parity[i])
        return 0;

    old_parity = k->ecm_parity[i];
    k->ecm_parity[i] = b[0] & 1;

    len = ((b[1] & 0xF) << 8) + b[2];
    len += 3;
    k->last_ecm = getTick();
    // Only ECMs set the iCAM mode: OSCam also filters CAT and SDT on this key,
    // and a reset between an ECM and its CW would key the CW in the wrong mode.
    if (b[0] == 0x80 || b[0] == 0x81) {
        if (len > 0x15 && b[2] - b[4] == 4) {
            k->icam_ecm = b[0x15];
            k->is_icam = k->icam_ecm ? 1 : 0;
        } else {
            k->icam_ecm = 0;
            k->is_icam = 0;
        }
    }
    LOG("dvbapi: sending ECM key %d for pid %04X (%d), ecm_parity = %d, "
        "previous parity %d, demux = %d, filter = %d, icam_ecm %d, len = %d "
        "[%02X %02X %02X "
        "%02X]",
        k->id, pid, pid, k->ecm_parity[i], old_parity, demux, filter,
        k->icam_ecm, len, b[0], b[1], b[2], b[3]);

    if (demux < 0)
        return 0;

    if (len > 559 + 3)
        return -1;

    copy32(buf, 0, DVBAPI_FILTER_DATA);
    buf[4] = static_cast<uint8_t>(demux);
    buf[5] = static_cast<uint8_t>(filter);
    memcpy(buf + 6, b, static_cast<size_t>(len));
    //	hexdump("ecm: ", buf, len + 6);
    if (sock > 0)
        TEST_WRITE(write(sock, buf, static_cast<size_t>(len + 6)), len + 6);
    return 0;
}

void set_algo(SKey *k, int algo, int mode) {
    switch (algo) {
    case CW_ALGO_CSA:
    case CW_ALGO_CSA_ALT: {
        k->algo = CA_ALGO_DVBCSA;
        break;
    }
    case CW_ALGO_DES: {
        k->algo = CA_ALGO_DES;
        break;
    }
    case CW_ALGO_AES128: {
        k->algo =
            mode == CW_ALGO_MODE_ECB ? CA_ALGO_AES128_ECB : CA_ALGO_AES128_CBC;
        break;
    }
    }
}

// Caller holds pmt->mutex of pmt_id (dvbapi_add_pmt does) for sid/pid.
int keys_add(int aid, int pmt_id) {

    SPMT *pmt = get_pmt(pmt_id);
    if (!pmt)
        LOG_AND_RETURN(-1, "%s: PMT %d not found ", __FUNCTION__, pmt_id);
    SKey *k = keys.obtain();
    if (!k)
        LOG_AND_RETURN(-1, "%s: no free key id", __FUNCTION__);
    int i = k->id;
    std::lock_guard<SMutex> lock(k->mutex);

    k->parity = -1;
    k->sid = pmt->sid;
    k->pmt_id = pmt_id;
    k->adapter = aid;
    k->adapter_index = -1;
    k->demux_index = -1;
    k->blen = 0;
    k->ver = -1;
    k->ecms = 0;
    k->last_dmx_stop = 0;
    k->onid = 0;
    k->tsid = 0;
    k->icam_ecm = 0;
    k->is_icam = 0;
    k->capmt_hash = 0;
    k->capmt_hash_valid = 0;
    k->created = getTick();
    k->stall_start = 0;
    // Slots are reused: the last channel's ECM info must not show through.
    k->caid = k->info_pid = 0;
    k->prid = 0;
    k->ecmtime = 0;
    k->hops = 0;
    k->cardsystem[0] = k->reader[0] = k->from[0] = k->protocol[0] = 0;
    memset(k->cw[0], 0, 16);
    memset(k->cw[1], 0, 16);
    memset(k->filter_id, -1, sizeof(k->filter_id));
    memset(k->filter, -1, sizeof(k->filter));
    memset(k->demux, -1, sizeof(k->demux));
    k->enabled = 1;
    __sync_add_and_fetch(&enabledKeys, 1);
    LOG("returning new key %d for adapter %d, pmt %d pid %d sid %04X", i, aid,
        pmt->id, pmt->pid, k->sid);

    return i;
}

int keys_del(int i) {
    int pmt_pid, sid;
    unsigned char buf[8] = {0x9F, 0x80, 0x3f, 4, 0x83, 2, 0, 0};
    SKey *k;
    const char *msg = "";

    k = get_key(i);
    if (!k)
        return 0;
    std::unique_lock<SMutex> lock(k->mutex);

    if (!k->enabled) {
        return 0;
    }
    k->enabled = 0;
    // current key is not disabled
    int j, ek = 0, ed = 0;
    for (SKey *o : keys)
        if (i != o->id) {
            ek++;
            if (k->demux_index == o->demux_index)
                ed++;
        }
    if (!ek) {
        buf[7] = 0xFF;
        msg = "ALL";
        if (sock > 0)
            TEST_WRITE(write(sock, buf, sizeof(buf)), sizeof(buf));
    } else if (!ed) {
        buf[7] = static_cast<unsigned char>(k->demux_index);
        msg = "DEMUX";
        if (sock > 0)
            TEST_WRITE(write(sock, buf, sizeof(buf)), sizeof(buf));
    } else { // only local socket mode where multiple channels are connected to
             // the same demux
        msg = "PMT";
        // send_pmt walks PMT tables: switch to pmt->k order, which del_pmt
        // nests the same way; the slot cannot be reused mid-teardown.
        SPMT *pmt = get_pmt(k->pmt_id);
        if (pmt) {
            lock.unlock();
            std::lock_guard<SMutex> plock(pmt->mutex);
            lock.lock();
            dvbapi_send_pmt(k, CMD_ID_NOT_SELECTED, 1);
        }
    }

    pmt_pid = k->pmt_pid;
    sid = k->sid;

    k->sid = 0;
    k->pmt_pid = 0;
    k->adapter = -1;
    k->last_dmx_stop = 0;
    k->demux_index = -1;
    k->adapter_index = -1;
    for (j = 0; j < MAX_KEY_FILTERS; j++)
        if (k->filter_id[j] >= 0)
            del_filter(k->filter_id[j]);

    k->ecmtime = 0;
    k->prid = 0;
    k->info_pid = 0;
    k->caid = 0;
    k->hops = 0;
    dvbapi_last_close = getTick();
    // Free last: teardown above must not overlap a reuse.
    k->allocated = false;

    LOG("Stopped key %d, active keys %d, sock %d, pmt pid %d, sid %04X, op %s",
        i, ek, sock.load(), pmt_pid, sid, msg);

    return 0;
}

int dvbapi_add_pmt(adapter *ad, SPMT *pmt, int update) {
    SKey *k = NULL;
    int key, pid = pmt->pid;
    std::lock_guard<SMutex> lock(pmt->mutex);

    LOG("%s: adapter %d, pmt %d, pid %d, update %d", __FUNCTION__, ad->id,
        pmt->id, pid, update);

    if (!pmt->enabled)
        LOG_AND_RETURN(TABLES_RESULT_ERROR_NORETRY,
                       "%s: PMT %d is gone, not adding a key", __FUNCTION__,
                       pmt->id);

    if (ad->type == ADAPTER_CI) {
        LOG_AND_RETURN(TABLES_RESULT_ERROR_NORETRY,
                       "%s: Disabling dvbapi on DDCI adapter %d", __FUNCTION__,
                       ad->id);
    }

    if (sock < 0) {
        LOG_AND_RETURN(TABLES_RESULT_ERROR_RETRY,
                       "%s: dvbapi socket is not open, adapter %d, pmt %d",
                       __FUNCTION__, ad->id, pmt->id);
    }

    // A PMT update re-sends on the live key, keeping the demux index
    // stable instead of leaking a key per version bump.
    SKey *old = (SKey *)pmt->opaque;
    if (old && old->id >= 0 && old->id < MAX_KEYS) {
        std::lock_guard<SMutex> oldlock(old->mutex);
        if (old->enabled && keys[static_cast<size_t>(old->id)] == old &&
            old->pmt_id == pmt->id && old->adapter == ad->id) {
            old->sid = pmt->sid;
            old->pmt_pid = pid;
            old->tsid = ad->transponder_id;
            old->last_dmx_stop = getTick();
            dvbapi_send_pmt(old, CMD_ID_OK_DESCRAMBLING, !update);
            return 0;
        }
    }

    key = keys_add(ad->id, pmt->id);
    k = get_key(key);
    if (!k)
        LOG_AND_RETURN(TABLES_RESULT_ERROR_RETRY,
                       "Could not add key for pmt %d", pmt->id);
    std::lock_guard<SMutex> klock(k->mutex);
    pmt->opaque = k;
    k->sid = pmt->sid;
    k->adapter = ad->id;
    k->pmt_pid = pid;
    k->tsid = ad->transponder_id;
    k->onid = 0;
    k->last_dmx_stop = getTick();
    dvbapi_send_pmt(k, CMD_ID_OK_DESCRAMBLING, 1);

    return 0;
}

int dvbapi_del_pmt(adapter *, SPMT *pmt) {
    std::lock_guard<SMutex> lock(pmt->mutex);
    SKey *k = (SKey *)pmt->opaque;
    if (!k)
        return 0;
    keys_del(k->id);
    pmt->opaque = NULL;
    LOG("%s: deleted key %d, PMT pid %d, sid %d (%X), PMT %d", __FUNCTION__,
        k->id, pmt->pid, pmt->sid, pmt->sid, pmt->id);
    return 0;
}

int dvbapi_init_dev(adapter *) {
    set_sockets_rtime(poller_sock, 0);
    return TABLES_RESULT_OK;
}

// A PMT that decrypted gets scrambled packets only: restart its dvbapi side,
// as a zap would. Adapter thread with ad->mutex, order ad -> pmt -> key.
void dvbapi_descramble_watchdog(adapter *ad) {
    // unregister_dvbapi() on the socket thread can reset it to -1
    int ca_idx = dvbapi_ca;
    if (!dvbapi_is_enabled || ca_idx < 0)
        return;

    int64_t now = getTick();
    for (int i = 0; i < ad->active_pmts; i++) {
        SPMT *pmt = get_pmt(ad->active_pmt[i]);
        // Its stamps are only safe to read under its own adapter's mutex
        if (!pmt || pmt->adapter != ad->id)
            continue;
        int restarts = 0;
        {
            std::lock_guard<SMutex> plock(pmt->mutex);
            // Never decrypted since its start: nothing to recover
            if (!pmt->enabled || pmt->state != PMT_RUNNING ||
                !pmt->last_decrypt_ok)
                continue;
            SKey *k = static_cast<SKey *>(pmt->opaque);
            if (!k)
                continue;
            std::lock_guard<SMutex> klock(k->mutex);
            if (!k->enabled || k->pmt_id != pmt->id)
                continue;
            // Decrypted since the last scrambled packet, or none lately
            if (now - pmt->last_scrambled_pkt > DVBAPI_SCRAMBLED_RECENT_MS ||
                pmt->last_decrypt_ok >= pmt->last_scrambled_pkt) {
                k->stall_start = 0;
                continue;
            }
            if (!k->stall_start)
                k->stall_start = now;
            auto &w = watchdog[static_cast<size_t>(pmt->id)];
            if (w.decrypt_ok != pmt->last_decrypt_ok)
                w = {pmt->last_decrypt_ok, 0};
            int64_t grace = DVBAPI_KEY_GRACE_MS << std::min(w.restarts, 6);
            if (now - k->stall_start < DVBAPI_STALL_MS ||
                now - k->created < grace)
                continue;
            restarts = ++w.restarts;
        }
        // CA_STOP and a new key; the next pass sends a fresh CAPMT
        LOG("Descramble watchdog: no CW for PMT %d, restarting it for OSCam, "
            "restart %d",
            pmt->id, restarts);
        close_pmt_for_ca(ca_idx, ad, pmt);
    }
}

static int dvbapi_ts(adapter *ad) {
    // Per adapter: each adapter thread only touches its own entry
    static std::array<int64_t, MAX_ADAPTERS> last_run{};
    int64_t now = getTick();
    if (ad->id < 0 || ad->id >= MAX_ADAPTERS ||
        now - last_run[static_cast<size_t>(ad->id)] < 100)
        return 0;
    last_run[static_cast<size_t>(ad->id)] = now;
    dvbapi_descramble_watchdog(ad);
    return 0;
}

// Set up once: the adapter threads call through it while OSCam reconnects
SCA_op dvbapi = {.ca_add_pid = NULL,
                 .ca_del_pid = NULL,
                 .ca_add_pmt = dvbapi_add_pmt,
                 .ca_del_pmt = dvbapi_del_pmt,
                 .ca_init_dev = dvbapi_init_dev,
                 .ca_close_dev = NULL,
                 .ca_ts = dvbapi_ts,
                 .ca_cat = nullptr};

void register_dvbapi() { dvbapi_ca = add_ca(&dvbapi); }

void unregister_dvbapi() {
    LOG("unregistering dvbapi as the socket is closed");
    del_ca(&dvbapi);
    dvbapi_ca = -1;
}

char *get_channel_for_key(int key, char *dest, int max_size) {
    int pmt_id = -1;
    std::string name;
    int sid = 0;
    dest[0] = 0;
    dest[max_size - 1] = 0;
    SKey *k = get_key(key);
    // Snapshot under each lock in turn, never nested: the http thread
    // owns no lock order here.
    if (k) {
        std::lock_guard<SMutex> klock(k->mutex);
        if (k->enabled)
            pmt_id = k->pmt_id;
    }
    SPMT *pmt = pmt_id >= 0 ? get_pmt(pmt_id) : NULL;
    if (!pmt)
        return dest;
    {
        std::lock_guard<SMutex> plock(pmt->mutex);
        if (!pmt->enabled)
            return dest;
        name = pmt->name;
        sid = pmt->sid;
    }
    // SID always (#1610); no SDT name reads unknown (#643).
    if (name.empty())
        name = "unknown";
    auto result =
        std::format_to_n(dest, max_size - 1, "{} (SID {})", name, sid);
    *result.out = 0;

    return dest;
}

// Slot readers for the status API; a null slot reads as zero/empty.
static SKey *get_key_nw(int i) {
    if (i < 0 || i >= MAX_KEYS)
        return NULL;
    return keys[static_cast<size_t>(i)];
}

static int get_key_enabled(int i) {
    SKey *k = get_key_nw(i);
    return k ? k->enabled.load() : 0;
}

static int get_key_hops(int i) {
    SKey *k = get_key_nw(i);
    return k ? k->hops : 0;
}

static int get_key_ecmtime(int i) {
    SKey *k = get_key_nw(i);
    return k ? k->ecmtime : 0;
}

static int get_key_pmt(int i) {
    SKey *k = get_key_nw(i);
    return k ? k->pmt_pid : 0;
}

// Live ECM/EMM pids of a key, deduplicated. filter_id is the slot
// liveness authority; pid[] may hold a stale value after free.
char *get_key_ecmpids(int i, char *dest, int max_size) {
    SKey *k = get_key_nw(i);
    int len = 0;
    dest[0] = 0;
    if (!k)
        return dest;
    for (int s = 0; s < MAX_KEY_FILTERS; s++) {
        if (k->filter_id[s] < 0 || k->pid[s] < 0)
            continue;
        int dup = 0;
        for (int t = 0; t < s; t++)
            if (k->filter_id[t] >= 0 && k->pid[t] == k->pid[s])
                dup = 1;
        if (!dup)
            strlcatf(dest, max_size, len, "%d,", k->pid[s]);
    }
    if (len > 0)
        dest[len - 1] = 0;
    return dest;
}

// OSCam's ECM_INFO CAID/ECM pid; zero until the first message.
static int get_key_caid(int i) {
    SKey *k = get_key(i);
    if (!k)
        return 0;
    std::lock_guard<SMutex> klock(k->mutex);
    return k->enabled ? k->caid : 0;
}

static int get_key_info_pid(int i) {
    SKey *k = get_key(i);
    if (!k)
        return 0;
    std::lock_guard<SMutex> klock(k->mutex);
    return k->enabled ? k->info_pid : 0;
}

static int get_key_adapter(int i) {
    SKey *k = get_key_nw(i);
    return k ? k->adapter : 0;
}

static char *get_key_cardsystem(int i, char *dest, int max_size) {
    SKey *k = get_key_nw(i);
    dest[0] = 0;
    if (k)
        _strncpy(dest, (char *)k->cardsystem, max_size - 1);
    return dest;
}

static char *get_key_reader(int i, char *dest, int max_size) {
    SKey *k = get_key_nw(i);
    dest[0] = 0;
    if (k)
        _strncpy(dest, (char *)k->reader, max_size - 1);
    return dest;
}

static char *get_key_from(int i, char *dest, int max_size) {
    SKey *k = get_key_nw(i);
    dest[0] = 0;
    if (k)
        _strncpy(dest, (char *)k->from, max_size - 1);
    return dest;
}

static char *get_key_protocol(int i, char *dest, int max_size) {
    SKey *k = get_key_nw(i);
    dest[0] = 0;
    if (k)
        _strncpy(dest, (char *)k->protocol, max_size - 1);
    return dest;
}

_symbols dvbapi_sym[] = {
    {"key_enabled", VAR_FUNCTION_INT, (void *)&get_key_enabled, 0, MAX_KEYS, 0},
    {"key_hops", VAR_FUNCTION_INT, (void *)&get_key_hops, 0, MAX_KEYS, 0},
    {"key_ecmtime", VAR_FUNCTION_INT, (void *)&get_key_ecmtime, 0, MAX_KEYS, 0},
    {"key_pmt", VAR_FUNCTION_INT, (void *)&get_key_pmt, 0, MAX_KEYS, 0},
    {"key_ecmpids", VAR_FUNCTION_STRING, (void *)&get_key_ecmpids, 0, MAX_KEYS,
     0},
    {"key_caid", VAR_FUNCTION_INT, reinterpret_cast<void *>(&get_key_caid), 0,
     MAX_KEYS, 0},
    {"key_info_pid", VAR_FUNCTION_INT,
     reinterpret_cast<void *>(&get_key_info_pid), 0, MAX_KEYS, 0},
    {"key_adapter", VAR_FUNCTION_INT, (void *)&get_key_adapter, 0, MAX_KEYS, 0},
    {"key_cardsystem", VAR_FUNCTION_STRING, (void *)&get_key_cardsystem, 0,
     MAX_KEYS, 0},
    {"key_reader", VAR_FUNCTION_STRING, (void *)&get_key_reader, 0, MAX_KEYS,
     0},
    {"key_from", VAR_FUNCTION_STRING, (void *)&get_key_from, 0, MAX_KEYS, 0},
    {"key_protocol", VAR_FUNCTION_STRING, (void *)&get_key_protocol, 0,
     MAX_KEYS, 0},
    {"key_channel", VAR_FUNCTION_STRING, (void *)&get_channel_for_key, 0,
     MAX_KEYS, 0},

    {NULL, 0, NULL, 0, 0, 0}};
