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

#include "pmt.h"
#include "adapter.h"
#include "api/symbols.h"
#include "api/variables.h"
#include "dvb.h"
#include "dvbapi.h"
#include "minisatip.h"
#include "socketworks.h"
#include "tables.h"
#include "utils.h"

#include "utils/dvb/dvb_support.h"
#include "utils/ticks.h"

#include <algorithm>
#include <iterator>
#include <ranges>
#include <span>

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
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
#include <unordered_set>

#define DEFAULT_LOG LOG_PMT

uint16_t EMU_PIDS_ALL_ENFORCED_PIDS_LIST[] = {0, 1, 16, 17, 18, 20, 21};
SegmentedPool<SPMT *, PMTS_BUCKETS> pmts;

#define MAX_OPS 10
_SCW_op ops[MAX_OPS];

SCW *cws[MAX_CW];
SMutex cws_mutex;
int ncws;

SegmentedPool<SFilter *, FILTERS_BUCKETS, MAX_FILTERS> filters;
SMutex filters_mutex;

const char *listmgmt_str[] = {"CLM_MORE", "CLM_FIRST", "CLM_LAST",
                              "CLM_ONLY", "CLM_ADD",   "CLM_UPDATE"};

static inline SPMT *get_pmt_for_existing_pid(SPid *p) {
    SPMT *pmt = NULL;
    if (p && p->pmt >= 0 && p->pmt < (int)pmts.size()) {
        SPMT *cand = pmts[static_cast<size_t>(p->pmt)];
        if (cand && cand->enabled)
            pmt = cand;
    }
    return pmt;
}

static inline int get_adaptation_len(uint8_t *b) {
    int adapt_len = 0;
    if (b[3] & 0x20) {
        adapt_len = (b[4] < 183) ? b[4] + 5 : 188;
    } else
        adapt_len = 4;
    return adapt_len;
}

static inline int get_has_pcr(uint8_t *b) {
    if ((b[3] & 0x20) == 0 || b[4] == 0)
        return 0;
    if ((b[5] & 0x10) == 0)
        return 0;
    else
        return 1;
}

static inline void mark_pid_null(uint8_t *b) {
    b[1] |= 0x1F;
    b[2] |= 0xFF;
}

static inline void
mark_padding_header(uint8_t *b) { // Generate a clean packet without any payload
    if ((b[3] & 0x10) == 0)       // No Payload...
    {
        b[3] &= 0x3F; // clean encrypted bits and pass it
        return;
    }

    // Convert the Payload Data in Adaptation Stuffing
    int i;
    int payload = get_adaptation_len(b);
    // Case     4: No previous Adaptation field
    //         >5: Previous Adaptation field
    //      >=184: Adaptation field complete
    if (payload < 184) {
        for (i = 0; i + payload < 188; i++)
            b[payload + i] = 0xFF;

        b[4] = static_cast<uint8_t>(i + payload - 5);

        if (payload < 5) {
            b[5] = 0; // Set clean Adaptation field header
        }
    }

    // Adjust the TS header
    b[1] &= 0x3F; // Remove TEI & PUSI
                  //  b[1] &= 0x7F; // Remove TEI
                  //  b[1] &= 0xBF; // Remove PUSI
    b[3] &= 0x2F; // Set TSC not scrambled & Remove payload flag
                  //  b[3] &= 0x3F; // Set TSC not scrambled
                  //  b[3] &= 0xEF; // Remove payload flag
    b[3] |= 0x20; // Set Adaptation field only
}

static inline void
mark_pcr_only(uint8_t *b) { // Generate a clean packet with only the Adaptation
                            // field header and no payload
    if ((b[3] & 0x10) == 0) // No payload
    {
        mark_pid_null(b);
        return;
    }

    // Convert the Payload Data in Adaptation Stuffing
    uint8_t i;
    int payload = get_adaptation_len(b);
    for (i = 0; i + payload < 188; i++)
        b[payload + i] = 0xFF;
    b[4] += i; // Update the Adaptation field size

    // Adjust the TS header
    b[1] &= 0x3F; // Remove TEI & PUSI
                  //  b[1] &= 0x7F; // Remove TEI
                  //  b[1] &= 0xBF; // Remove PUSI
    b[3] &= 0x2F; // Set TSC not scrambled & Remove payload flag
                  //  b[3] &= 0x3F  // Set TSC not scrambled
                  //  b[3] &= 0xEF  // Remove payload flag
    b[5] |= 0x80; // Set the Discontinuity indicator
    b[5] &= 0x9f; // Clear Random access indicator & ES priority indicator
                  //  b[5] &= 0xBF; // Clear Random access indicator
                  //  b[5] &= 0xDF; // Clear ES priority indicator
}

int register_algo(SCW_op *o) {
    int i;
    for (i = 0; i < MAX_OPS; i++)
        if (!ops[i].enabled) {
            ops[i].op = o;
            ops[i].enabled = 1;
            return 0;
        }
    return 1;
}

#ifndef DISABLE_DVBCSA
void init_algo_csa();
#endif
#ifndef DISABLE_DVBCA
void init_algo_aes();
#endif
void init_hw_descrambler();

typedef void (*type_algo_init_func)();

// software decryption should be last, use first hardware
type_algo_init_func algo_init_func[] = {&init_hw_descrambler,
#ifndef DISABLE_DVBCSA
                                        &init_algo_csa,
#endif
#ifndef DISABLE_DVBCA
                                        &init_algo_aes,
#endif
                                        NULL};

void init_algo() {
    int i;
    for (i = 0; algo_init_func[i]; i++)
        if (algo_init_func[i])
            algo_init_func[i]();
}

SCW_op *get_op_for_algo(int algo) {
    int i;
    for (i = 0; i < MAX_OPS; i++)
        if (ops[i].enabled && ops[i].op->algo == algo)
            return ops[i].op;
    return NULL;
}

int get_mask_len(uint8_t *filter, int l) {
    int len = 0, i;
    for (i = 0; i < l; i++)
        if (filter[i] != 0)
            len = i + 1;
    return len;
}

void dump_filters(int aid) {
    for (SFilter *f : filters)
        if (f->adapter == aid)
            LOG("filter %d A: %d: pid %d, master %d, next %d, flags %d, "
                "mask_len %d, "
                "filter -> %02X %02X %02X %02X, mask ->%02X %02X %02X %02x",
                f->id, f->adapter, f->pid, f->master_filter.load(),
                f->next_filter.load(), f->flags.load(), f->mask_len.load(),
                f->filter[0], f->filter[1], f->filter[2], f->filter[3],
                f->mask[0], f->mask[1], f->mask[2], f->mask[3]);
}

void reset_filter_data(SFilter *f) {
    f->len = 0;
    // Position must be reset, otherwise residual data may be returned
    // when the filter is re-assigned to another PMT
    f->pos = 0;
    memset(f->data, 0, FILTER_PACKET_SIZE);
}

// Flag logic without get/locks: caller holds filters_mutex.
static int set_filter_flags_locked(SFilter *f, int flags);

int add_filter(int aid, int pid, void *callback, void *opaque, int flags) {
    uint8_t filter[FILTER_SIZE], mask[FILTER_SIZE];
    memset(filter, 0, sizeof(filter));
    memset(mask, 0, sizeof(mask));
    return add_filter_mask(aid, pid, callback, opaque, flags, filter, mask);
}
int add_filter_mask(int aid, int pid, void *callback, void *opaque, int flags,
                    uint8_t *filter, uint8_t *mask) {
    if (pid < 0 || pid > 8191)
        LOG_AND_RETURN(-1, "%s failed, pid %d", __FUNCTION__, pid);

    std::lock_guard<SMutex> lock(filters_mutex);
    SFilter *f = filters.obtain();
    if (!f)
        LOG_AND_RETURN(-1, "%s failed", __FUNCTION__);
    int fid = f->id;
    f->opaque = opaque;
    f->pid = pid;
    f->callback = (filter_function)callback;
    f->flags = 0;
    reset_filter_data(f);
    f->next_filter = -1;
    f->adapter = aid;
    f->master_filter = fid;

    for (SFilter *o : filters)
        if (o->id != fid && o->adapter == aid && o->pid == pid &&
            o->next_filter == -1) {
            o->next_filter = fid;
            f->master_filter = o->master_filter.load();
        }
    set_filter_flags_locked(f, flags);
    memcpy(f->filter, filter, sizeof(f->filter));
    memcpy(f->mask, mask, sizeof(f->mask));
    f->mask_len = get_mask_len(f->mask, sizeof(f->mask));

    SPid *p = find_pid(aid, pid);
    if (p)
        p->filter = fid;
    f->enabled = 1;

    LOG("new filter %d added for adapter %d, pid %d, flags %d, mask_len %d, "
        "master_filter %d",
        fid, f->adapter, pid, f->flags.load(), f->mask_len.load(),
        f->master_filter.load());

    return fid;
}

// Caller holds filters_mutex.
int reset_master_filter(int aid, int pid, int id) {
    int nf = 0;
    for (SFilter *f : filters)
        if (f->adapter == aid && f->pid == pid) {
            f->master_filter = id;
            nf++;
        }
    return nf;
}

int del_filter(int id) {
    SFilter *f;
    int pid;
    int aid = -1;
    LOG("deleting filter %d", id);
    if (id < 0 || id >= MAX_FILTERS)
        return 0;

    f = filters[static_cast<size_t>(id)];
    if (!f)
        return 0;
    std::lock_guard<SMutex> lock(filters_mutex);
    if (!f->enabled) {
        return 0;
    }
    f->enabled = false;
    set_filter_flags_locked(f, 0); // remote all pids if any
    pid = f->pid;
    aid = f->adapter;
    if (id == f->master_filter) {
        int master_filter = f->next_filter;
        SFilter *m = get_filter(master_filter);
        if (!m) // double check there is no other filter
        {
            for (SFilter *o : filters)
                if (o->id != id && o->adapter == f->adapter && o->pid == pid) {
                    m = o;
                    LOGM("warning: filter %d was also found for pid %d", m->id,
                         pid);
                    break;
                }
            SPid *p = find_pid(f->adapter, pid);
            if (p)
                p->filter = -1;
        }
        if (m) // reset master_filter for all filters
            reset_master_filter(f->adapter, pid, m->id);
    } else {
        for (SFilter *o : filters)
            if (o->adapter == f->adapter && o->pid == pid &&
                o->next_filter == f->id) {
                o->next_filter = f->next_filter.load();
                break;
            }
    }
    int last = -1;
    for (size_t j = filters.size(); j > 0; --j) {
        SFilter *o = filters[j - 1];
        if (o && o->enabled) {
            last = o->id;
            break;
        }
    }
    filters.shrink_to(static_cast<size_t>(last + 1));
    f->pid = -1;
    f->allocated = false;
    LOG("deleted filter %d, ad %d, pid %d, max filters %d", id, aid, pid,
        (int)filters.size());
    return 0;
}
int get_pid_filter(int aid, int pid) {
    for (SFilter *f : filters)
        if (f->adapter == aid && f->pid == pid) {
            LOGM("found filter %d for pid %d, master %d (max filters %d)",
                 f->id, pid, f->master_filter.load(), (int)filters.size());
            return f->master_filter;
        }
    return -1;
}

bool pmt_is_ecm_pid(adapter *ad, int pid) {
    if (!ad || pid < 0 || pid >= 0x1FFF)
        return false;
    for (int i = 0; i < ad->active_pmts; i++) {
        SPMT *pmt = get_pmt(ad->active_pmt[i]);
        if (!pmt)
            continue;
        std::lock_guard<SMutex> lock(pmt->mutex);
        if (pmt->adapter != ad->id || pmt->state == PMT_CACHED ||
            pmt->ecm_stale)
            continue;
        for (int k = 0; k < pmt->caids; k++)
            if (pmt->ca[k] && pmt->ca[k]->pid == pid)
                return true;
    }
    return false;
}

// Losslessly packs ad->tp into 128 bits, under its lock; zero if unstamped.
STpKey tp_key_of(adapter *ad) {
    std::lock_guard<SMutex> lock(ad->mutex);
    int freq = ad->tp.freq.value_or(0);
    int sr = ad->tp.sr.value_or(0);
    int sys = ad->tp.sys.value_or(SYS_UNDEFINED);
    int mtype = ad->tp.mtype.value_or(QAM_AUTO);
    int src = ad->tp.diseqc.value_or(0);
    // Presence matters: omitted pol selects a different switch bit.
    int pol_raw = ad->tp.pol.value_or(-1);
    int plp_raw = ad->tp.plp_isi.value_or(0);
    int ds = ad->tp.ds.has_value() ? (ad->tp.ds.value() & 0xFF) : 0;
    int pls_code = ad->tp.pls_code.value_or(0);
    int pls_mode = static_cast<int>(ad->tp.pls_mode.value_or(PLS_MODE_ROOT));
    if (freq <= 0 || freq >= (1 << 28) || sr < 0 || sr >= (1 << 28) ||
        sys < 0 || sys >= 64 || mtype < 0 || mtype >= 64 || pol_raw < -1 ||
        pol_raw > 4 || src < 0 || src > 255 || plp_raw < -1 ||
        plp_raw >= 65534 || pls_code < 0 || pls_code >= 524288 ||
        pls_mode < 0 || pls_mode > 2)
        return {};
    int pol = ad->tp.pol.has_value() ? pol_raw + 1 : 0;
    int plp = ad->tp.plp_isi.has_value() ? plp_raw + 2 : 0;
    STpKey key;
    key.hi = (static_cast<uint64_t>(freq) << 36) |
             (static_cast<uint64_t>(sr) << 8) |
             (static_cast<uint64_t>(sys) << 2);
    key.lo = static_cast<uint64_t>(mtype);
    key.lo = (key.lo << 4) | static_cast<uint64_t>(pol);
    key.lo = (key.lo << 8) | static_cast<uint64_t>(src);
    key.lo = (key.lo << 16) | static_cast<uint64_t>(plp);
    key.lo = (key.lo << 8) | static_cast<uint64_t>(ds);
    key.lo = (key.lo << 19) | static_cast<uint64_t>(pls_code);
    key.lo = (key.lo << 3) | static_cast<uint64_t>(pls_mode);
    return key;
}

// True while a reparsable revived PMT claims this pid: only a PMT
// whose own pid is in the demux can still be re-parsed.
bool pmt_pid_pending_parse(adapter *ad, int pid) {
    if (!ad)
        return false;
    for (int i = 0; i < ad->active_pmts; i++) {
        SPMT *pmt = get_pmt(ad->active_pmt[i]);
        if (!pmt)
            continue;
        std::lock_guard<SMutex> lock(pmt->mutex);
        if (pmt->adapter != ad->id || pmt->state == PMT_CACHED ||
            !pmt->ecm_stale || pmt->filter < 0)
            continue;
        SPid *pp = find_pid(ad->id, pmt->pid);
        if (!pp || pp->flags != PID_STATE_ACTIVE)
            continue;
        if (pmt->pid == pid)
            return true;
        for (int k = 0; k < pmt->caids; k++)
            if (pmt->ca[k] && pmt->ca[k]->pid == pid)
                return true;
    }
    return false;
}

bool pmt_is_cached_psi_pid(adapter *ad, int pid) {
    if (!ad || pid < 32 || pid >= 0x1FFF || ad->pat_processed)
        return false;
    STpKey cur;
    {
        std::lock_guard<SMutex> lock(ad->mutex);
        cur = ad->applied_tp_key;
    }
    if (cur == STpKey{})
        return false;
    for (SPMT *pmt : pmts) {
        // try_lock: never block a tune on a PMT being torn down.
        std::unique_lock<SMutex> lock(pmt->mutex, std::try_to_lock);
        if (!lock.owns_lock() || !pmt->enabled || pmt->adapter != ad->id ||
            pmt->state != PMT_CACHED || pmt->tp_key != cur)
            continue;
        if (pmt->pid == pid)
            return true;
        for (int k = 0; k < pmt->caids; k++)
            if (pmt->ca[k] && pmt->ca[k]->pid == pid)
                return true;
    }
    return false;
}

int get_active_filters_for_pid(int master_filter, int aid, int pid, int flags) {
    SFilter *f;
    int add_remove = 0;
    if (master_filter == -1)
        master_filter = get_pid_filter(aid, pid);
    for (f = get_filter(master_filter); f; f = get_filter(f->next_filter))
        if (f->flags & flags)
            add_remove++;
    LOGM("Found %d filters for adapter %d pid %d master %d with flags %d",
         add_remove, aid, pid, master_filter, flags);
    return add_remove;
}

static int set_filter_flags_locked(SFilter *f, int flags) {
    f->flags = flags;
    if (flags & FILTER_ADD_REMOVE) {
        SPid *p = find_pid(f->adapter, f->pid);
        if (!p)
            mark_pid_add(PID_STREAM_ID_UNDEFINED, f->adapter, f->pid);
    } else if (flags == 0) {
        int add_remove =
            get_active_filters_for_pid(f->master_filter, f->adapter, f->pid,
                                       FILTER_ADD_REMOVE | FILTER_PERMANENT);
        if (!add_remove) {
            SPid *p = find_pid(f->adapter, f->pid);
            if (p && p->flags != PID_STATE_DELETED && p->sid.size() == 0) {
                mark_pid_deleted(f->adapter, PID_STREAM_ID_UNDEFINED, f->pid,
                                 p);
                update_pids(f->adapter);
            } else {
                // Last software filter gone: recheck a provisional
                // PSI route on the next adapter pass.
                if (p && p->flags == PID_STATE_ACTIVE && p->psi_cached) {
                    adapter *uad = get_adapter(f->adapter);
                    if (uad)
                        uad->update_pending = true;
                }
                LOGM("pid not found or pid in use by %d streams",
                     p ? static_cast<int>(p->sid.size()) : -1);
            }
        }
    }
    return 0;
}

int set_filter_flags(int id, int flags) {
    SFilter *f = get_filter(id);
    if (!f)
        LOG_AND_RETURN(1, "%s: filter %d not found", __FUNCTION__, id)
    std::lock_guard<SMutex> lock(filters_mutex);
    if (!f->enabled)
        LOG_AND_RETURN(1, "%s: filter %d not found", __FUNCTION__, id)
    return set_filter_flags_locked(f, flags);
}

int set_filter_opaque(int id, void *opaque) {
    SFilter *f = get_filter(id);
    if (!f)
        LOG_AND_RETURN(1, "%s: filter %d not found", __FUNCTION__, id)
    std::lock_guard<SMutex> lock(filters_mutex);
    if (!f->enabled)
        LOG_AND_RETURN(1, "%s: filter %d not found", __FUNCTION__, id)
    f->opaque = opaque;
    return 0;
}

int set_filter_mask(int id, uint8_t *filter, uint8_t *mask) {
    SFilter *f = get_filter(id);
    if (!f)
        LOG_AND_RETURN(1, "%s: filter %d not found", __FUNCTION__, id);
    std::lock_guard<SMutex> lock(filters_mutex);
    if (!f->enabled) {
        LOGM("%s: filter %d not found", __FUNCTION__, id);
        return 1;
    }
    memcpy(f->filter, filter, sizeof(f->filter));
    memcpy(f->mask, mask, sizeof(f->mask));
    f->mask_len = get_mask_len(f->mask, sizeof(f->mask));
    return 0;
}

void delete_filter_for_adapter(int aid) {
    for (SFilter *f : filters)
        if (f->adapter == aid && !(f->flags & FILTER_PERMANENT))
            del_filter(f->id);
    return;
}
int match_filter(SFilter *f, unsigned char *b) {
    int i, match = 1, idx, filter;
    for (i = 0; match && (i < f->mask_len); i++) {
        if (i == 0)
            idx = i;
        else
            idx = i + 2;
        filter = f->filter[i] & f->mask[i];
        if ((b[idx] & f->mask[i]) != filter) {
            DEBUGM("filter %d, pid %d, index %d did not match: %02X & %02X != "
                   "%02X "
                   "inital filter: %02X",
                   f->id, f->pid, i, b[i + 5], f->mask[i], filter,
                   f->filter[i]);
            match = 0;
        }
    }
    if (f->flags & FILTER_REVERSE)
        match = 1 - match;
    DEBUGM(
        "filter %smatch: id %d: pid %d, flags %d, mask_len %d, filter -> %02X "
        "%02X %02X %02X %02X, mask ->%02X %02X %02X %02X %02X -> data %02X "
        "[%02x %02x] %02X %02X %02X %02X",
        match ? "" : "not ", f->id, f->pid, f->flags.load(), f->mask_len.load(),
        f->filter[0], f->filter[1], f->filter[2], f->filter[3], f->filter[4],
        f->mask[0], f->mask[1], f->mask[2], f->mask[3], f->mask[4], b[0], b[1],
        b[2], b[3], b[4], b[5], b[6]);
    return match;
}

// A section of a FILTER_CRC filter has to end in a valid CRC
static bool section_crc_ok(SFilter *f, int len) {
    if (!(f->flags & FILTER_CRC))
        return true;
    uint8_t *b = f->data;
    if (len < 4 || len > FILTER_PACKET_SIZE)
        LOG_AND_RETURN(false,
                       "CRC check: flags %d len %d not valid for pid %d "
                       "[%02X %02X %02X %02X %02X %02X]",
                       f->flags.load(), len, f->pid, b[0], b[1], b[2], b[3],
                       b[4], b[5]);
    uint32_t crc = crc_32(b, len - 4), current_crc;
    copy32r(current_crc, b, len - 4);
    if (crc != current_crc) {
        LOG("pid %d (%04X) CRC failed %08X != %08X len %d", f->pid, f->pid, crc,
            current_crc, len);
        hexdump("packet failed CRC ", b, len);
        return false;
    }
    return true;
}

// Adds PSI bytes to the filter's section and returns how many it took; the
// section is complete once pos reaches len
static int add_section_bytes(SFilter *f, const uint8_t *d, int n) {
    int used = 0;
    if (f->pos < 3) { // the header with the section length
        used = std::min(3 - f->pos, n);
        memcpy(f->data + f->pos, d, static_cast<size_t>(used));
        f->pos += used;
        if (f->pos < 3)
            return used;
        f->len = (((f->data[1] & 0x0F) << 8) | f->data[2]) + 3;
        if (f->len > FILTER_PACKET_SIZE) {
            LOG("pid %d: section of %d bytes is too long", f->pid, f->len);
            reset_filter_data(f);
            return n;
        }
    }
    int take = std::min(f->len - f->pos, n - used);
    memcpy(f->data + f->pos, d + used, static_cast<size_t>(take));
    f->pos += take;
    return used + take;
}

static bool section_complete(const SFilter *f) {
    return f->len > 0 && f->pos == f->len;
}

// Hands a complete section to the callback if it matches the filter
static void dispatch_section(SFilter *f) {
    if (match_filter(f, f->data) && section_crc_ok(f, f->len))
        f->callback(f->id, f->data, f->len, f->opaque);
    reset_filter_data(f);
}

// A PSI packet may end the running section before the pointer target and
// start several new ones after it (H.222.0 2.4.4.2, Annex C.4)
static void process_sections(SFilter *f, uint8_t *b) {
    int pid = f->pid, pos = get_adaptation_len(b);
    bool unit_start = b[1] & 0x40;
    if (pos >= DVB_FRAME)
        return;
    int next = unit_start ? pos + 1 + b[pos] : DVB_FRAME;
    if (next > DVB_FRAME) {
        reset_filter_data(f);
        return;
    }
    pos += unit_start;
    if (f->pos > 0) {
        add_section_bytes(f, b + pos, next - pos);
        if (section_complete(f)) {
            dispatch_section(f);
            if (!f->enabled || f->pid != pid) // the callback dropped it
                return;
        }
    }
    if (!unit_start)
        return;
    reset_filter_data(f); // a section cut short is lost
    for (pos = next; pos < DVB_FRAME && b[pos] != 0xFF;) {
        pos += add_section_bytes(f, b + pos, DVB_FRAME - pos);
        if (!section_complete(f))
            break; // goes on in the next packet
        dispatch_section(f);
        if (!f->enabled || f->pid != pid)
            return;
    }
}

void process_filter(SFilter *f, unsigned char *b) {
    int match = 0;
    if (!f || !f->enabled) {
        LOGM("%s: filter %d not enabled", __FUNCTION__, f->id);
        return;
    }
    if (!(f->flags & FILTER_EMM)) {
        process_sections(f, b);
        return;
    }

    int len = assemble_packet(f, b);
    DEBUGM("assemble_packet returned %d for pid %d", len, f->pid);
    if (!len)
        return;
    int i = 0, cl;
    unsigned char *data = f->data;
    while (i < len) {
        if (data[i] < 0x80 || data[i] > 0x8F)
            break;
        cl = (data[i + 1] & 0xF) * 256 + data[i + 2];
        match = match_filter(f, data + i);

        DEBUGM("EMM: match %d id: %d len: %d: %02X %02X %02X %02X %02X", match,
               f->id, cl + 3, data[i], data[i + 1], data[i + 2], data[i + 3],
               data[i + 4]);

        if (match)
            f->callback(f->id, data + i, cl + 3, f->opaque);
        i += cl + 3;
    }
}
void process_filters(adapter *ad, unsigned char *b, SPid *p) {
    int pid = PID_FROM_TS(b);
    SFilter *f;
    int filter = p->filter;
    f = get_filter(filter);
    //    LOG("got filter %d for pid (%d) %d master filter %d", filter, pid,
    //    p->pid, f ? f->master_filter : -1);
    if (!f || f->master_filter != filter || pid != f->pid) {
        p->filter = get_pid_filter(ad->id, pid);
        f = get_filter(p->filter);
    }
    while (f) {
        if (f->pid == pid)
            process_filter(f, b);
        else {
            LOG("filter %d with pid %d is wrong for pid %d", f->id, f->pid,
                pid);
            dump_filters(ad->id);
            p->filter = get_pid_filter(ad->id, pid);
        }
        f = get_filter(f->next_filter);
    }
}

char *cw_to_string(SCW *cw, char *buf) {
    if (!cw) {
        sprintf(buf, "not found");
        return buf;
    }
    int64_t ctime = getTick();
    sprintf(buf,
            "id %d, parity %d, pmt %d,%s time %jd ms ago, expiry in "
            "%jd ms, "
            "CW: %02X %02X %02X %02X %02X %02X %02X %02X",
            cw->id, cw->parity, cw->pmt,
            cw->algo == CA_ALGO_DVBCSA_ICAM ? " ICAM," : "", ctime - cw->time,
            cw->expiry - ctime, cw->cw[0], cw->cw[1], cw->cw[2], cw->cw[3],
            cw->cw[4], cw->cw[5], cw->cw[6], cw->cw[7]);
    if (cw->iv[0])
        sprintf(buf + strlen(buf),
                ", IV: %02X %02X %02X %02X %02X %02X %02X %02X", cw->iv[0],
                cw->iv[1], cw->iv[2], cw->iv[3], cw->iv[4], cw->iv[5],
                cw->iv[6], cw->iv[7]);
    return buf;
}

void clear_cw_for_pmt(int pmt_id, int parity) {
    int i;
    int64_t ctime = getTick();
    std::lock_guard<SMutex> lock(cws_mutex);
    for (i = 0; i < ncws; i++)
        if (cws[i] && cws[i]->enabled && cws[i]->pmt == pmt_id &&
            cws[i]->parity == parity) {
            LOG("disabling CW %d, parity %d created %jd ms ago", i,
                cws[i]->parity, ctime - cws[i]->time);
            if (cws[i]->op->stop_cw)
                cws[i]->op->stop_cw(cws[i], get_pmt(pmt_id));
            cws[i]->enabled = 0;
        }
    i = MAX_CW;
    while (--i >= 0)
        if (cws[i] && cws[i]->enabled)
            break;
    ncws = i + 1;
}

// returns 1 if after parity change we have no packet with start indicator
// and 0 otherwise

#define PID_INIT 1
#define PID_SET 2
#define PID_PARITY_CHANGE 0x80
int wait_pusi(adapter *ad, int len) {
    uint8_t pids[8192], parity[8192];
    int i;
    uint8_t cp, op;
    memset(pids, 0, sizeof(pids));
    memset(parity, 0, sizeof(parity));
    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_ACTIVE && (ad->pids[i].pmt >= 0) &&
            ad->pids[i].pid < 8192)
            pids[ad->pids[i].pid] = PID_INIT;
    for (i = 0; i < len; i += DVB_FRAME) {
        uint8_t *b = ad->buf + i;
        int pid = PID_FROM_TS(b);
        if ((b[3] & 0x80) && pids[pid]) {
            cp = b[3] & 0x40;
            if (pids[pid] == PID_INIT) {
                pids[pid] = PID_SET;
                parity[pid] = cp;
            }
            op = parity[pid];
            // parity change
            if (cp != op) {
                parity[pid] = cp;
                pids[pid] |= PID_PARITY_CHANGE;
            }
            // pusi
            if (b[1] & 0x40) {
                pids[pid] &= ~PID_PARITY_CHANGE & 0xFF;
            }
        }
    }
    for (i = 0; i < 8192; i++)
        if (pids[i] & PID_PARITY_CHANGE) {
            LOGM("%s: found pid %d with parity change without start indicator",
                 __FUNCTION__, i);
            return 1;
        }
    return 0;
}

void disable_cw(int pmt_id) {
    SPMT *pmt = get_pmt(pmt_id);
    if (pmt) {
        pmt->update_cw = 1;
    }
}

void cw_decrypt_stream(SCW *cw, SPMT_batch *batch, size_t len) {
    std::vector<SPMT_batch> outv(len + 1);
    SPMT_batch *out = outv.data();
    size_t i;
    for (i = 0; i < len; i++) {
        int adapt_len = get_adaptation_len(batch[i].data);
        out[i].data = batch[i].data + adapt_len;
        out[i].len = static_cast<unsigned int>(DVB_FRAME - adapt_len);
    }
    cw->op->decrypt_stream(cw, out, static_cast<int>(len));
}

// Return 0 if the packet was decrypted successfully, 1 otherwise
int test_decrypt_packet(SCW *cw, SPMT_batch *start, size_t len) {
    std::vector<uint8_t> datav(len * 188 + 256);
    uint8_t *data = datav.data();
    size_t i = 0;
    uint32_t pos = 0;
    LOGM("Testing len %zu, CW: %s", len, cw_to_string(cw, (char *)data));
    std::vector<SPMT_batch> batchv(len + 1);
    SPMT_batch *batch = batchv.data();
    for (i = 0; i < len; i++) {
        hexdump("test_decrypt_packet before: ", start[i].data, start[i].len);
        memcpy(data + pos, start[i].data, start[i].len);
        batch[i].data = data + pos;
        batch[i].len = start[i].len;
        pos += start[i].len;
        if (pos > datav.size())
            break;
    }

    cw_decrypt_stream(cw, batch, i);
    for (i = 0; i < len; i++) {
        int adapt_len = get_adaptation_len(batch[i].data);
        uint8_t *b = batch[i].data + adapt_len;
        hexdump("test_decrypt_packet after: ", batch[i].data, batch[i].len);
        if (b[0] == 0 && b[1] == 0 && b[2] == 1)
            return 0;
    }
    return 1;
}

// copy also the TS to prevent poluting the adapter buffer
size_t fill_packet_start_indicator(SPMT_batch *all, size_t max_all,
                                   SPMT_batch *start, size_t max_start) {
    size_t i = 0, s = 0;
    for (i = 0; i < max_all; i++) {
        if ((all[i].data[1] & 0xC0) == 0x40) {
            start[s].data = all[i].data;
            start[s++].len = all[i].len;
            if (s >= max_start)
                break;
        }
    }
    return s;
}

void dump_cws() {
    int i;
    char buf[200];
    int64_t ctime = getTick();
    LOG("List of CWs:");
    for (i = 0; i < ncws; i++)
        if (cws[i] && cws[i]->enabled && cws[i]->expiry > ctime) {
            LOG("* CW %d: %s", cws[i]->id, cw_to_string(cws[i], buf));
        }
}

void update_cw(SPMT *pmt) {
    SCW *cw = NULL, *old_cw = pmt->cw.load();
    char buf[300];
    int64_t ctime = getTick();
    int i = 0;
    SPMT_batch start[10];
    size_t len = fill_packet_start_indicator(pmt->batch, pmt->blen, start, 9);
    int validated = (len > 0);

    // If no CW exists and we can validate the CW, try to find one again
    // Helps for CI+ case
    if (!pmt->cw.load() && !pmt->update_cw && validated)
        pmt->update_cw = 1;

    if (!pmt->update_cw)
        return;

    // send_cw() fills cws[] from other threads (dvbapi/ca)
    std::lock_guard<SMutex> lock(cws_mutex);
    pmt->last_update_cw = ctime;

    // Find a CW that matches the stream that has start indicator (which
    // starts with 0 0 1) if no packet with start indicator found (len ==
    // 0), choose the latest CW this generally happens on parity change
    // where there are no more packets in the buffer
    pmt->cw.store(nullptr);
    for (i = 0; i < ncws; i++)
        if (cws[i] && cws[i]->enabled && pmt->parity == cws[i]->parity &&
            cws[i]->pmt == pmt->id) {
            if (ctime > cws[i]->expiry)
                continue;
            if (len && !test_decrypt_packet(cws[i], start, len)) {
                LOGM("correct CW found (len %zu): %s", len,
                     cw_to_string(cws[i], buf));
                cw = cws[i];
                break;
            }
            // if we can verify if the CW is return the latest CW
            if (len) // TEMP disabled: if (len && cw) // but don't reject failed
                     // decrypt checks
                continue;

            int change = 0;
            if (!cw) {
                cw = cws[i];
                LOGM("candidate CW %s", cw_to_string(cws[i], buf));
                continue;
            }

            // newest CW
            if (cw->time < cws[i]->time)
                change = 1;

            if (change) {
                LOGM("New candidate found: %s", cw_to_string(cws[i], buf));
                cw = cws[i];
            }
        }

    LOGL(old_cw == cw ? DEFAULT_LOG : 1,
         "found CW: %d %s for %s PMT %d, old cw %d, packets %zu, parity %d, "
         "pid %d: %s",
         cw ? cw->id : -1, validated ? "[validated]" : "[not validated]",
         pmt->name, pmt->id, old_cw ? old_cw->id : -1, pmt->blen,
         pmt->parity.load(), pmt->pid, cw_to_string(cw, buf));

    // don't search again for a CW
    pmt->update_cw = 0;
    if (!validated)
        pmt->update_cw = 1;
    pmt->cw.store(nullptr);
    if (cw) {
        int64_t now = getTick();
        pmt->cw.store(cw);

        if (!cw->set_time)
            cw->set_time = now;

        // expire all CWs set before the current CW
        if (validated) {
            for (i = 0; i < ncws; i++)
                if (cws[i] && cws[i] != cw && cws[i]->enabled &&
                    cws[i]->expiry > now && cws[i]->pmt == pmt->id &&
                    cws[i]->parity == cw->parity && cws[i]->set_time > 0) {
                    cws[i]->expiry = getTick() + 10000;
                    LOG("Expiring CW %d for pmt %d: %s", cws[i]->id, pmt->id,
                        cw_to_string(cws[i], buf));
                }
        } else {
            if (opts.debug & LOG_PMT)
                dump_cws();
        }
    } else {
        if (opts.debug & LOG_PMT)
            dump_cws();
    }
}

// An expired CW stays in pmt->cw until update_cw() picks another one and the
// adapter thread may still decrypt with it, so its slot must not be reused
static int cw_in_use(SCW *c) {
    SPMT *p = get_pmt(c->pmt);
    return p && p->cw.load() == c;
}

int send_cw(int pmt_id, int algo, int parity, uint8_t *cw, uint8_t *iv,
            int64_t expiry, void *opaque) {
    char buf[300];
    int i;
    int64_t ctime = getTick();
    SCW_op *op = get_op_for_algo(algo);
    SPMT *pmt = get_pmt(pmt_id);
    if (!pmt)
        LOG_AND_RETURN(1, "%s: pmt not found %d", __FUNCTION__, pmt_id);
    if (!op)
        LOG_AND_RETURN(3, "op not found for algo %d", algo);

    std::lock_guard<SMutex> lock(cws_mutex);
    // Re-fetch under the lock: the PMT may have been deleted and
    // re-added between the lookup above and the lock.
    pmt = get_pmt(pmt_id);
    if (!pmt)
        LOG_AND_RETURN(1, "%s: pmt %d gone", __FUNCTION__, pmt_id);
    for (i = 0; i < MAX_CW; i++)
        if (cws[i] && cws[i]->enabled && cws[i]->pmt == pmt_id &&
            cws[i]->parity == parity && ctime < cws[i]->expiry &&
            !memcmp(cw, cws[i]->cw, cws[i]->cw_len))
            LOG_AND_RETURN(1, "cw already exist at position %d: %s ", i,
                           cw_to_string(cws[i], buf));

    for (i = 0; i < MAX_CW; i++)
        if (!cws[i] || (cws[i]->algo == algo && !cw_in_use(cws[i]) &&
                        (!cws[i]->enabled || ctime > cws[i]->expiry)))
            break;
    if (i == MAX_CW) {
        LOG("CWS is full %d", i);
        dump_cws();
        return 1;
    }

    if (!cws[i]) {
        cws[i] = new SCW();
        op->create_cw(cws[i]);
    }
    SCW *c = cws[i];

    if (c->enabled && c->op->stop_cw)
        c->op->stop_cw(c, pmt);

    c->id = i;
    c->adapter = pmt->adapter;
    c->parity = parity;
    c->pmt = pmt_id;
    c->cw_len = 16;
    c->time = getTick();
    c->set_time = 0;
    c->opaque = opaque;
    if (expiry == 0)
        c->expiry = c->time + MAX_CW_TIME;
    else
        c->expiry = c->time + expiry * 1000;

    SCW *cur = pmt->cw.load();
    if (parity == pmt->parity && cur && pmt->last_update_cw > 0) {
        int res = 0;
        if (!pmt->update_cw) {
            // We set the time before the active CW
            c->time = cur->time - 1000;
            res = 1;
        }
        LOG("CW %d for PMT %d (%s) Warning! New CW using the current parity%s",
            c->id, pmt_id, pmt->name, res ? " and perhaps a fake one!" : "");
    }

    if (algo == CA_ALGO_DVBCSA || algo == CA_ALGO_DES ||
        algo == CA_ALGO_DVBCSA_ICAM)
        c->cw_len = 8;
    c->algo = algo;
    memcpy(c->cw, cw, c->cw_len);
    if (iv)
        memcpy(c->iv, iv, c->cw_len);
    else
        memset(c->iv, 0, sizeof(c->iv));
    c->op = op;
    c->op->set_cw(c, pmt);
    if (!pmt->cw.load())
        pmt->update_cw = 1;
    c->enabled = 1;
    if (i >= ncws)
        ncws = i + 1;

    LOG("CW %d for PMT %d (%s), pid %d, for %s parity, %s", c->id, pmt_id,
        pmt->name, pmt->pid, c->parity != pmt->parity ? "next" : "current",
        cw_to_string(c, buf));
    return 0;
}

// Decrypts all the packets gathered for this PMT
// If CW not found, tries to find one
// pmt->blen needs to be 0 at the end of this
int decrypt_batch(SPMT *pmt) {
    size_t i;
    SCW *old_cw = pmt->cw.load();

    if (pmt->blen <= 0) {
        return 0;
    }

    update_cw(pmt);

    int64_t now = getTick();
    SCW *cw = pmt->cw.load();
    if (!cw) {
        if (pmt->undecrypted_since == 0)
            pmt->undecrypted_since = now;
        pmt->undecrypted_pkts += pmt->blen;
        pmt->blen = 0;
        return 1;
    }

    if (pmt->undecrypted_since != 0) {
        int64_t delay = now - pmt->undecrypted_since;
        if (pmt->last_decrypt_ok == 0) {
            LOG("PMT %d (%s): first CW for parity %d after %jd ms, %zu packets "
                "not decrypted",
                pmt->id, pmt->name, pmt->parity.load(), delay,
                pmt->undecrypted_pkts);
        } else {
            LOG("PMT %d (%s): CW for parity %d late by %jd ms, %zu packets not "
                "decrypted",
                pmt->id, pmt->name, pmt->parity.load(), delay,
                pmt->undecrypted_pkts);
        }
        pmt->undecrypted_since = 0;
        pmt->undecrypted_pkts = 0;
    }

    int pid = PID_FROM_TS(pmt->batch[0].data);
    cw_decrypt_stream(cw, pmt->batch, pmt->blen);
    LOGM("pmt: decrypted pmt %d, packets %zu, CW %d, old CW %d, parity %d at "
         "len %zu, channel_id %d (pid %d)",
         pmt->id, pmt->blen, cw->id, old_cw ? old_cw->id : -1,
         pmt->parity.load(), pmt->blen, pmt->sid, pid);
    for (i = 0; i < pmt->blen; i++)
        pmt->batch[i].data[3] &= 0x3F; // clear the encrypted flags
    if (!pmt->update_cw) // the CW was verified, not just the newest one
        pmt->last_decrypt_ok = now;
    pmt->blen = 0;

    return 0;
}

// Log how early the incoming parity's CW arrived before the stream switched.
static void log_cw_margin(SPMT *pmt, int8_t cp, int64_t now) {
    int cw_id = -1;
    int64_t cw_time = 0;
    {
        std::lock_guard<SMutex> lock(cws_mutex);
        SCW *best = nullptr;
        for (int i = 0; i < ncws; i++) {
            SCW *c = cws[i];
            if (c && c->enabled && c->pmt == pmt->id && c->parity == cp &&
                c->set_time == 0 && now <= c->expiry &&
                (!best || best->time < c->time))
                best = c;
        }
        if (best) {
            cw_id = best->id;
            cw_time = best->time;
        }
    }
    if (cw_id >= 0) {
        LOGM("PMT %d (%s): CW %d for parity %d ready %jd ms before switch",
             pmt->id, pmt->name, cw_id, cp, now - cw_time);
    }
}

int pmt_decrypt_stream(adapter *ad) {
    SPMT *pmt = NULL;
    // max batch
    int i = 0;
    unsigned char *b;
    SPid *p = NULL;
    int pid;
    int8_t cp;
    int rlen = ad->rlen;
    int64_t now = getTick();
    std::vector<int> pmt_id(static_cast<size_t>(rlen / DVB_FRAME + 10), -1);
    size_t pmt_ids = 0;

    for (i = 0; i < rlen; i += DVB_FRAME) {
        b = ad->buf + i;
        if (b[0] != 0x47)
            continue;
        pid = PID_FROM_TS(b);
        if (b[3] & 0x80) {
            p = find_pid(ad->id, pid);
            pmt = get_pmt_for_existing_pid(p);
            if (!pmt) {
                DEBUGM("PMT not found for pid %d, id %d, packet %d, pos %d",
                       pid, p ? p->pmt : -3, i / 188, i);
                continue; // cannot decrypt
            }
            pmt->last_scrambled_pkt = now;

            cp = ((b[3] & 0x40) > 0);

            if (pmt->parity == -1)
                pmt->parity = cp;

            if (pmt->parity != cp) // partiy change
            {
                decrypt_batch(pmt);
                LOG("Parity change for %s PMT %d, new active parity %d pid "
                    "%d "
                    "[%02X %02X %02X %02X %02X %02X %02X]",
                    pmt->name, pmt->id, cp, pid, b[0], b[1], b[2], b[3], b[4],
                    b[5], b[6]);

                log_cw_margin(pmt, cp, now);
                pmt->parity = cp;
                disable_cw(pmt->id);
            }
            if (!pmt->batch) {
                pmt->batch_buffer.resize(
                    static_cast<size_t>(opts.adapter_buffer / 188 + 100));
                pmt->batch = pmt->batch_buffer.data();
            }

            pmt->batch[pmt->blen].data = b;
            pmt->batch[pmt->blen++].len = 188;
            pmt_id[pmt_ids++] = pmt->id;
        }
    }

    // decrypt everything that's left
    for (int id : std::span(pmt_id).first(pmt_ids)) {
        pmt = pmts[static_cast<size_t>(id)];
        if (pmt && pmt->blen > 0)
            decrypt_batch(pmt);
        if (pmt && pmt->batch != NULL)
            pmt->batch = NULL;
    }
    return 0;
}

// Release exactly this PMT's pid claims, never another PMT's.
static void release_pmt_claims(adapter *ad, SPMT *pmt) {
    for (int i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].pmt == pmt->id)
            ad->pids[i].pmt = -1;
}

// A client subscribes the pid; on a CI adapter DDCI subscribes it for the
// service it registered, so its regenerated PMT can reach the CAM.
static int pid_subscribed(adapter *ad, SPid *p) {
    if (!p)
        return 0;
    if (ad->type == ADAPTER_CI && p->sid.count(DDCI_SID))
        return 1;
    return spid_has_client_sid(p);
}

// Completeness: percent of the PMT's stream and ECM pids carrying
// any client sid (adapter-wide union; DDCI plumbing excluded).
template <typename Lookup>
static int pmt_completeness_pct(SPMT *pmt, Lookup pid_of) {
    int total = 0, matched = 0;
    for (const auto &sp : pmt->stream_pids) {
        total++;
        if (spid_has_client_sid(pid_of(sp.pid)))
            matched++;
    }
    for (int k = 0; k < pmt->caids; k++) {
        total++;
        if (spid_has_client_sid(pid_of(pmt->ca[k]->pid)))
            matched++;
    }
    return total ? matched * 100 / total : 0;
}

// Election order: earliest subscriber, then highest completeness.
// Full ties never outrank, the holder keeps its claims (#1515).
static int choice_outranks(uint32_t order, int pct, uint32_t r_order,
                           int r_pct) {
    if (order != r_order)
        return order < r_order;
    return pct > r_pct;
}

// Live AV check for the update path: NEW counts, DELETED does not.
static int has_live_av(adapter *ad, SPMT *pmt) {
    for (const auto &sp : pmt->stream_pids) {
        SPid *s;
        if (!sp.is_audio && !sp.is_video)
            continue;
        s = find_pid(ad->id, sp.pid);
        if (s && (s->flags == PID_STATE_ACTIVE || s->flags == PID_STATE_NEW) &&
            pid_subscribed(ad, s))
            return 1;
    }
    return 0;
}

// Start needs own pid + AV; a running PMT stays candidate on AV alone.
static int is_start_candidate(adapter *ad, SPid **pids, SPMT *pmt) {
    SPid *pp = pids[pmt->pid];
    if (pmt->state != PMT_RUNNING && !pid_subscribed(ad, pp))
        return 0;
    for (const auto &sp : pmt->stream_pids)
        if ((sp.is_audio || sp.is_video) && pid_subscribed(ad, pids[sp.pid]))
            return 1;
    return 0;
}

// True when the PMT owns at least one subscribed audio/video pid.
static int holds_av_claim(adapter *ad, SPid **pids, SPMT *pmt) {
    for (const auto &sp : pmt->stream_pids) {
        if (!sp.is_audio && !sp.is_video)
            continue;
        SPid *s = pids[sp.pid];
        if (s && s->pmt == pmt->id && pid_subscribed(ad, s))
            return 1;
    }
    return 0;
}

// Duplicates match as multisets on streams and CA descriptors (parse order
// is unstable); shared AV with different ECMs (30W pid 817) stays distinct.
static int same_descriptors(const std::vector<descriptor_t> &lhs,
                            const std::vector<descriptor_t> &rhs) {
    if (lhs.size() != rhs.size())
        return 0;
    std::vector<char> used(rhs.size(), 0);
    for (const auto &da : lhs) {
        size_t j;
        for (j = 0; j < rhs.size(); j++)
            if (!used[j] && da == rhs[j]) {
                used[j] = 1;
                break;
            }
        if (j == rhs.size())
            return 0;
    }
    return 1;
}

static int same_stream_pid(const SStreamPid &sa, const SStreamPid &sb) {
    return sa.pid == sb.pid && sa.type == sb.type &&
           sa.is_audio == sb.is_audio && sa.is_video == sb.is_video &&
           same_descriptors(sa.descriptors, sb.descriptors);
}

static int same_stream_pids(SPMT *lhs, SPMT *rhs) {
    if (lhs->stream_pids.size() != rhs->stream_pids.size())
        return 0;
    if (!same_descriptors(lhs->descriptors, rhs->descriptors))
        return 0;
    std::vector<char> used(rhs->stream_pids.size(), 0);
    for (const auto &sa : lhs->stream_pids) {
        size_t j;
        for (j = 0; j < rhs->stream_pids.size(); j++)
            if (!used[j] && same_stream_pid(sa, rhs->stream_pids[j])) {
                used[j] = 1;
                break;
            }
        if (j == rhs->stream_pids.size())
            return 0;
    }
    return 1;
}

// Drop the CA list so the update parse rebuilds it; entries are kept
// for reuse and never freed here (cross-thread readers hold them).
static void reset_pmt_ca(SPMT *pmt) { pmt->caids = 0; }

typedef struct {
    SPMT *pmt;
    char candidate;
    uint32_t order;
} SPmtChoice;

// Subscription gate for the late-parse handover: own PMT pid plus one
// audio/video pid subscribed by a real client.
static int is_pmt_subscribed(adapter *ad, SPMT *pmt) {
    SPid *pp = find_pid(ad->id, pmt->pid);
    if (!pp || pp->flags != PID_STATE_ACTIVE || !pid_subscribed(ad, pp))
        return 0;
    for (const auto &sp : pmt->stream_pids) {
        SPid *s;
        if (!sp.is_audio && !sp.is_video)
            continue;
        s = find_pid(ad->id, sp.pid);
        if (s && s->flags == PID_STATE_ACTIVE && pid_subscribed(ad, s))
            return 1;
    }
    return 0;
}

// A newly parsed PMT takes over only owners it outranks (order,
// then completeness): stop each of them and release their claims.
static void handover_claims_from_lower_priority(adapter *ad, SPMT *pmt) {
    // ACTIVE-only like the election snapshot, so a NEW pid never
    // boosts handover pct alone (no stop-then-reclaim transient).
    auto pid_lookup = [&](int pid) {
        SPid *p = find_pid(ad->id, pid);
        return p && p->flags == PID_STATE_ACTIVE ? p : nullptr;
    };
    SPid *pp = find_pid(ad->id, pmt->pid);
    uint32_t order = (pp && pp->order) ? pp->order : UINT32_MAX;
    int pct = pmt_completeness_pct(pmt, pid_lookup);
    for (const auto &sp : pmt->stream_pids) {
        SPid *s = find_pid(ad->id, sp.pid);
        SPMT *old;
        SPid *op;
        uint32_t old_order;
        if (!sp.is_audio && !sp.is_video)
            continue;
        if (!s || s->flags != PID_STATE_ACTIVE || s->pmt < 0)
            continue;
        old = get_pmt(s->pmt);
        if (!old || old == pmt)
            continue;
        if (old->state != PMT_RUNNING && old->state != PMT_STARTING)
            continue;
        op = find_pid(ad->id, old->pid);
        old_order = (op && op->order) ? op->order : UINT32_MAX;
        if (!choice_outranks(order, pct, old_order,
                             pmt_completeness_pct(old, pid_lookup)))
            continue; // higher or equal priority keeps its claims
        LOG("PMT %d takes over from lower-priority PMT %d", pmt->id, old->id);
        stop_pmt(old, ad);
        release_pmt_claims(ad, old);
    }
}

// Earliest subscriber wins each pid, highest completeness breaks
// order ties; full ties keep the holder (#1515).
void pmt_pid_updated_pids(adapter *ad) {
    int i;
    SPid *pids[8193];
    SPmtChoice ch[MAX_PMT_FOR_ADAPTER];
    int nch = 0;
    memset(pids, 0, sizeof(pids));

    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_ACTIVE) {
            pids[ad->pids[i].pid] = ad->pids + i;
        }
    for (i = 0; i < ad->active_pmts; i++) {
        SPMT *pmt = get_pmt(ad->active_pmt[i]);
        if (pmt)
            pmt->best = 0;
    }
    for (i = 0; i < ad->active_pmts && nch < MAX_PMT_FOR_ADAPTER; i++) {
        SPMT *pmt = get_pmt(ad->active_pmt[i]);
        SPid *pp;
        if (!pmt || !is_start_candidate(ad, pids, pmt))
            continue;
        pp = pids[pmt->pid];
        ch[nch].pmt = pmt;
        ch[nch].candidate = 1;
        ch[nch].order = (pp && pp->order) ? pp->order : UINT32_MAX;
        nch++;
    }
    auto pid_lookup = [&](int pid) {
        return (pid >= 0 && pid < 8193) ? pids[pid] : nullptr;
    };
    auto pct_of = [&](SPMT *pmt) {
        return pmt_completeness_pct(pmt, pid_lookup);
    };
    // Sort by order, then completeness, then drop later members
    // duplicating an earlier stream set (stable keeps ties listed).
    std::stable_sort(ch, ch + nch,
                     [&](const SPmtChoice &lhs, const SPmtChoice &rhs) {
                         return choice_outranks(lhs.order, pct_of(lhs.pmt),
                                                rhs.order, pct_of(rhs.pmt));
                     });
    for (i = 0; i < nch; i++) {
        int j;
        if (!ch[i].candidate)
            continue;
        ch[i].pmt->best = 1;
        for (j = i + 1; j < nch; j++) {
            if (!ch[j].candidate)
                continue;
            if (!same_stream_pids(ch[i].pmt, ch[j].pmt))
                continue;
            ch[j].candidate = 0;
            ch[j].pmt->best = 0;
        }
    }

    // Stop old PMTs that are not in the new active set anymore.
    for (i = 0; i < ad->active_pmts; i++) {
        SPMT *pmt = get_pmt(ad->active_pmt[i]);
        if (!pmt)
            continue;
        if (pmt->state != PMT_RUNNING && pmt->state != PMT_STARTING)
            continue;
        if (!pmt->best) {
            LOG("Stopping started PMT %d: %s", pmt->id, pmt->name);
            stop_pmt(pmt, ad);
            release_pmt_claims(ad, pmt);
        }
    }

    // Claim and start the set in the order decided above, so the
    // winner takes free pids deterministically in one pass.
    for (i = 0; i < nch; i++) {
        SPMT *pmt = ch[i].pmt;
        if (!ch[i].candidate)
            continue;
        int pct = pct_of(pmt);
        for (const auto &sp : pmt->stream_pids) {
            SPid *s = pids[sp.pid];
            // Every stream (data included) is marked so the decrypt
            // path finds an owner; only AV pid claims start the PMT.
            if (!s || !pid_subscribed(ad, s) || s->pmt == pmt->id)
                continue;
            // Priority steals: take over from lower-sorted holders,
            // never on a full tie (the holder keeps its claims).
            SPMT *holder = s->pmt >= 0 ? get_pmt(s->pmt) : NULL;
            if (holder) {
                SPid *hp = pids[holder->pid];
                uint32_t holder_order =
                    (hp && hp->order) ? hp->order : UINT32_MAX;
                if (!choice_outranks(ch[i].order, pct, holder_order,
                                     pct_of(holder)))
                    continue;
                LOGM("PMT %d steals pid %d from PMT %d", pmt->id, sp.pid,
                     s->pmt);
            }
            s->pmt = pmt->id;
            s->is_decrypted = 0;
            LOGM("PMT %d claimed pid %d", pmt->id, sp.pid);
#ifndef DISABLE_TABLES
            if (pmt->state != PMT_STOPPED)
                tables_add_pid(ad, pmt, sp.pid);
#endif
        }
        // A claimless member waits stopped but stays in the set: it is
        // still the elected owner if its streams get subscribed later.
        if (!holds_av_claim(ad, pids, pmt)) {
            if (pmt->state == PMT_RUNNING || pmt->state == PMT_STARTING) {
                stop_pmt(pmt, ad);
                release_pmt_claims(ad, pmt);
            }
            continue;
        }
#ifndef DISABLE_TABLES
        if (pmt->state == PMT_STOPPED)
            start_pmt(pmt);
        // No CA send here: start_active_pmts sends on the demux pass, so
        // non-demux drivers must call it after electing.
        if (pmt->state == PMT_STARTING)
            pmt->state = PMT_RUNNING;
#endif
    }
}

// Demux-pass driver: re-run the election (parses never call update_pids)
// then emit CAPMTs; pid batches elect but never send on their own.
void start_active_pmts(adapter *ad) {
    pmt_pid_updated_pids(ad);
#ifndef DISABLE_TABLES
    int n;
    { // active_pmts is adapter state, written with ad->mutex held.
        std::lock_guard<SMutex> adlock(ad->mutex);
        n = ad->active_pmts;
    }
    for (int i = 0; i < n; i++) {
        int pmt_id;
        { // Never hold ad->mutex across the PMT lock below.
            std::lock_guard<SMutex> adlock(ad->mutex);
            pmt_id = ad->active_pmt[i];
        }
        SPMT *pmt = get_pmt(pmt_id);
        if (!pmt)
            continue;
        if (pmt->state != PMT_RUNNING && pmt->state != PMT_STARTING)
            continue;
        int resend;
        { // del_ca() clears the PMT masks from the socket thread
            std::lock_guard<SMutex> lock(pmt->mutex);
            resend = ad->ca_mask != (pmt->disabled_ca_mask | pmt->ca_mask);
        }
        if (resend)
            send_pmt_to_cas(ad, pmt);
    }
#endif
}

void mark_pids_null(adapter *ad) {
    int i;
    int pids_all = 0;

    if (ad->drop_encrypted &&
        opts.pids_all_no_dec) { // Check (one time) if pids=all is activated
        SPid *p = find_pid(ad->id, 8192);
        if (p)
            pids_all = 1;
    }
    for (i = 0; i < ad->rlen; i += DVB_FRAME) {
        uint8_t *b = ad->buf + i;
        int pid = PID_FROM_TS(b);
        if (pid == 0x1FFF ||
            pids_all) // When pids=all don't drop encrypted packets
            continue;
        if ((b[3] & 0x80) == 0x80) {
            SPid *p = find_pid(ad->id, pid);
            if (opts.debug & (DEFAULT_LOG | LOG_DMX))
                LOG("Marking PID %d packet %d pos %d as NULL", pid, i / 188, i);
            if (ad->ca_mask && ad->drop_encrypted == 1) {
                // Instead of remove ALL packets, when the packet has a PCR
                // remove all payload of this packet and pass it (remove others)
                if (get_has_pcr(b)) // It has PCR
                {
                    mark_pcr_only(b);
                    // ad->flush = 1; // Not necessary as
                    // process_packets_for_stream() flush all packets.
                } else
                    mark_pid_null(b);
            }
            //  OR
            else if (ad->ca_mask && ad->drop_encrypted == 2) {
                // For ALL encrypted packets, clean all payload and convert it
                // to TS header stuffing preserving the rest of header data
                mark_padding_header(b);
            }

            ad->dec_err++;
            ad->null_packets = 1;
            if (p)
                p->dec_err++;
        } else if (pid > 0x001F && pid < 0x1FFF && ad->ca_mask) {
            SPid *p = find_pid(ad->id, pid);
            if (p && !p->is_decrypted) {
                p->is_decrypted = 1;
                p->dec_err = 0; // When starting to decrypt reset the
                                // counter of decoding errors
            }
        }
    }
}

// The EMM pids of a complete CAT, sorted and each once
static std::vector<int> cat_emm_pids(const SCatTable &table) {
    std::vector<int> pids;
    for (const auto &part : table.parts)
        if (part)
            for (const auto &e : *part)
                if (valid_emm_pid(e.pid))
                    pids.push_back(e.pid);
    std::ranges::sort(pids);
    auto [first, last] = std::ranges::unique(pids);
    pids.erase(first, last);
    return pids;
}

// A pid and a stream as one key; the sid keeps all its bits (DDCI_SID)
#define MAKE_KEY(pid, sid)                                                     \
    ((static_cast<int64_t>(pid) << 32) | static_cast<uint32_t>(sid))
bool emulate_add_all_pids(adapter *ad) {
    std::unordered_set<int64_t> pids;
    SPid *p_all = find_pid(ad->id, 8192);
    int i, j;

    if (!opts.emulate_pids_all || !p_all)
        return true;

    std::vector<int> emm_pids;
    {
        std::lock_guard<SMutex> lock(ad->emm_mutex);
        emm_pids = ad->emm_pids;
    }
    bool added = true;
    auto add = [&](int sid, int pid) {
        if (mark_pid_add(sid, ad->id, pid) < 0)
            added = false;
    };

    // cache pids states to add all streams to each new pid
    for (i = 0; i < MAX_PIDS; i++)
        if (ad->pids[i].flags == PID_STATE_ACTIVE ||
            ad->pids[i].flags == PID_STATE_NEW) {
            for (auto &sid : ad->pids[i].sid)
                pids.insert(MAKE_KEY(ad->pids[i].pid, sid));
        }
    for (auto &sid : p_all->sid) {
        for (j = 0; j < ad->active_pmts; j++) {
            SPMT *pmt = get_pmt(ad->active_pmt[j]);
            if (!pmt)
                continue;
            if (!pids.count(MAKE_KEY(pmt->pid, sid)))
                add(sid, pmt->pid);

            for (const auto &stream_pid : pmt->stream_pids) {
                if (pids.count(MAKE_KEY(stream_pid.pid, sid)))
                    continue;
                LOG("%s: adding pid %d sid %d to emulate all pids",
                    __FUNCTION__, stream_pid.pid, sid);
                add(sid, stream_pid.pid);
            }

            // The ECMs, for clients that descramble themselves
            for (int k = 0; k < pmt->caids; k++) {
                int ecm_pid = pmt->ca[k]->pid;
                if (ecm_pid >= 8191 || pids.count(MAKE_KEY(ecm_pid, sid)))
                    continue;
                LOG("%s: adding ECM pid %d sid %d to emulate all pids",
                    __FUNCTION__, ecm_pid, sid);
                add(sid, ecm_pid);
            }
        }

        // The EMMs listed in the CAT, for the same clients
        for (int emm_pid : emm_pids) {
            if (pids.count(MAKE_KEY(emm_pid, sid)))
                continue;
            LOG("%s: adding EMM pid %d sid %d to emulate all pids",
                __FUNCTION__, emm_pid, sid);
            add(sid, emm_pid);
        }

        for (auto fpid : EMU_PIDS_ALL_ENFORCED_PIDS_LIST) {
            if (pids.count(MAKE_KEY(fpid, sid)))
                continue;
            LOG("%s: adding (enforced) pid %d sid %d to emulate all "
                "pids",
                __FUNCTION__, fpid, sid);
            add(sid, fpid);
        }
        if (!ad->drop_encrypted) {
            LOG("%s: adding (enforced) pid 8191 (NULL) too", __FUNCTION__);
            if (!pids.count(MAKE_KEY(8191, sid)))
                add(sid, 8191);
        }
    }
    return added;
}
#undef MAKE_KEY

#ifdef DEBUG
void stream_statistics(adapter *ad) {
    int rlen = ad->rlen;
    for (int i = 0; i < rlen; i += DVB_FRAME) {
        uint8_t *b = ad->buf + i;
        int pid = PID_FROM_TS(b);
        if ((b[1] & 0x40) == 0)
            continue;

        b += get_adaptation_len(b);

        if ((b[0] | b[1] | b[2]) != 1)
            continue;

        uint64_t key = 0;

        for (int j = 0; j < 8; j++) {
            key = (key << 8) | b[j];
        }

        SPid *p = find_pid(ad->id, pid);
        SPMT *pmt = p ? get_pmt(p->pmt) : NULL;

        if (!pmt)
            continue;

        if (!pmt->global_start) {
            pmt->global_start = new std::unordered_map<uint64_t, int>();
            pmt->local_start = new std::unordered_map<uint64_t, int>();
        }

        (*pmt->local_start)[key] += 1;
    }
}

void print_stream_statistics(SPMT *pmt) {
    if (!pmt->global_start)
        return;
    float multiplier = (getTick() - pmt->start_time) / 10000;

    for (const auto &[key, value] : *pmt->local_start) {
        if (value > multiplier) {
            (*pmt->global_start)[key] += trunc(value / multiplier);
        }
    }
    for (const auto &[key, value] : *pmt->global_start) {
        LOG("**** PMT %d, global key %" PRIx64 " packets per 10s interval %d",
            pmt->id, key, value);
    }
    pmt->local_start->clear();
}
#else
inline void stream_statistics(adapter *) {}
inline void print_stream_statistics(SPMT *) {}
#endif

int pmt_process_stream(adapter *ad) {
    SPid *p;
    int i, pid;
    uint8_t *b;

    int rlen = ad->rlen;
    ad->null_packets = 0;

    for (i = 0; i < rlen; i += DVB_FRAME) {
        b = ad->buf + i;
        if (b[0] != 0x47) {
            DEBUGM("Non-ts packet %d, pos %d", i / 188, i);
            continue;
        }
        pid = PID_FROM_TS(b);
        p = find_pid(ad->id, pid);
        if (p && (p->filter != -1)) {
            process_filters(ad, b, p);
        }
        if (opts.emulate_pids_all && pid == 0) {
            p = find_pid(ad->id, 8192);
            if (p)
                process_filters(ad, b, p);
        }
    }
    update_cat_filter(ad);
#ifndef DISABLE_TABLES
    start_active_pmts(ad);
    stream_statistics(ad);

    if (ad->ca_mask == 0) { // no CA enabled on this adapter
        adapter_commit(ad);
        return 0;
    }

    tables_ca_ts(ad);
    pmt_decrypt_stream(ad);

    mark_pids_null(ad);

#endif
    adapter_commit(ad);

    return 0;
}

int pmt_add(int aid, int sid, int pmt_pid) {

    SPMT *pmt = pmts.obtain();
    if (!pmt) {
        LOG_AND_RETURN(-1, "PMT buffer is full, could not add new pmts");
    }
    int i = pmt->id;
    std::lock_guard<SMutex> lock(pmt->mutex);

    pmt->parity = -1;
    pmt->sid = sid;
    pmt->pid = pmt_pid;
    pmt->adapter = aid;
    pmt->update_cw = 1;
    pmt->blen = 0;
    pmt->last_update_cw = 0;
    pmt->last_decrypt_ok = pmt->last_scrambled_pkt = 0;
    pmt->undecrypted_since = 0;
    pmt->undecrypted_pkts = 0;
    pmt->filter = -1;
    pmt->version = -1;
    pmt->state = PMT_STOPPED;
    pmt->ecm_stale = false;
    pmt->tp_key = {};
    // PMT slots are reused: drop the previous key.
    pmt->cw.store(nullptr);
    pmt->opaque = NULL;
    pmt->ca_mask = pmt->disabled_ca_mask = pmt->ca_registered_mask = 0;
    pmt->best = 0;
    pmt->batch = NULL;
    memset(pmt->name, 0, sizeof(pmt->name));
    memset(pmt->provider, 0, sizeof(pmt->provider));
    // Slots are reused: drop the previous SDT state.
    pmt->has_sdt = false;
    pmt->sdt_service_type = pmt->sdt_running_status = pmt->sdt_ca_mode = 0;
    pmt->sdt_eit_schedule = pmt->sdt_eit_pf = 0;
    pmt->sdt_tsid = pmt->sdt_onid = 0;
    pmt->caids = 0;
    pmt->descriptors.clear();

    pmt->enabled = 1;

    LOG("returning new pmt %d for adapter %d, pmt pid %d, sid %d %04X", i, aid,
        pmt_pid, sid, sid);

    return i;
}

int pmt_del(int id) {
    int i;
    SPMT *pmt;
    pmt = get_pmt(id);
    if (!pmt)
        return 0;

#ifndef DISABLE_TABLES
    close_pmt_for_cas(get_adapter(pmt->adapter), pmt);
#endif
    std::lock_guard<SMutex> lock(pmt->mutex);
    if (!pmt->enabled) {
        return 0;
    }
    LOG("deleting PMT %d, name %s ", pmt->id, pmt->name);
    pmt->enabled = 0;
    adapter *ad = get_adapter_nw(pmt->adapter);
    if (ad)
        release_pmt_claims(ad, pmt);

    clear_cw_for_pmt(id, 0);
    clear_cw_for_pmt(id, 1);

    // Drop the decrypt pointer so cw_in_use() stops pinning the slot.
    pmt->cw.store(nullptr);

    pmt->sid = 0;
    pmt->pid = 0;
    pmt->adapter = -1;
    if (pmt->filter >= 0)
        del_filter(pmt->filter);
    pmt->filter = -1;

    // Updates shrink caids while keeping entries for reuse: free all slots.
    for (i = 0; i < MAX_CAID; i++)
        if (pmt->ca[i]) {
            delete pmt->ca[i];
            pmt->ca[i] = NULL;
        }
    pmt->caids = 0;
    pmt->descriptors.clear();

    pmt->stream_pids.clear();
    // Free last: teardown above must not overlap a reuse.
    pmt->allocated = false;

    return 0;
}

// Frees owned sub-objects: CA entries plus the start maps.
// batch points into batch_buffer, cw into the CW pool: untouched.
struct_pmt::~struct_pmt() {
    for (int j = 0; j < MAX_CAID; j++)
        delete ca[j];
    delete global_start;
    delete local_start;
}

void cache_pmt_for_adapter(adapter *ad, SPMT *pmt) {
    if (!pmt)
        return;
#ifndef DISABLE_TABLES
    close_pmt_for_cas(ad, pmt);
#endif
    release_pmt_claims(ad, pmt);
    // Same lock as the send path: removal tears these masks down,
    // so it bumps the epoch to invalidate in-flight sets.
    {
        std::lock_guard<SMutex> lock(pmt->mutex);
        ca_teardown_epoch++;
        pmt->disabled_ca_mask = 0;
        pmt->ca_mask = 0;
        pmt->ca_registered_mask = 0;
        pmt->state = PMT_CACHED;
        pmt->ecm_stale = true;
    }
    { // Never hold the PMT lock across the adapter lock.
        std::lock_guard<SMutex> adlock(ad->mutex);
        for (int j = 0; j < ad->active_pmts; j++)
            if (ad->active_pmt[j] == pmt->id)
                ad->active_pmt[j] = -1;
    }
    { // del_filter nests filter locks under the PMT lock.
        std::lock_guard<SMutex> lock(pmt->mutex);
        if (pmt->filter >= 0)
            del_filter(pmt->filter);
        pmt->filter = -1;
    }
}

int cache_pmts_for_adapter(int aid) {
    int i;
    adapter *ad = get_adapter(aid);
    if (!ad)
        return -1;
    for (i = 0; i < ad->active_pmts; i++) {
        cache_pmt_for_adapter(ad, get_pmt(ad->active_pmt[i]));
    }
    return 0;
}

// Publishes the adapter's EMM pids. The dropped ones leave the pids=all
// streams that did not list them; a PMT pid comes back in update_pids().
static bool replace_emm_pids(adapter *ad, std::vector<int> next) {
    std::vector<int> gone;
    {
        std::lock_guard<SMutex> lock(ad->emm_mutex);
        if (next == ad->emm_pids)
            return false;
        std::ranges::set_difference(ad->emm_pids, next,
                                    std::back_inserter(gone));
        ad->emm_pids = std::move(next);
    }
    SPid *p_all = opts.emulate_pids_all ? find_pid(ad->id, 8192) : nullptr;
    for (int pid : gone) {
        SPid *p = p_all ? find_pid(ad->id, pid) : nullptr;
        if (p)
            for (int sid : p_all->sid)
                if (!p->requested.contains(sid)) {
                    LOG("%s: removing EMM pid %d sid %d", __FUNCTION__, pid,
                        sid);
                    mark_pid_deleted(ad->id, sid, pid, p);
                }
    }
    return true;
}

void clear_pmt_for_adapter(int aid) {
    uint8_t filter[FILTER_SIZE], mask[FILTER_SIZE];
    adapter *ad = get_adapter(aid);
    if (!ad)
        return;
    cache_pmts_for_adapter(aid);
    delete_filter_for_adapter(aid);
    if (ad) {
        ad->pat_processed = 0;
        ad->transponder_id = 0;
        ad->pat_ver = 0;
        ad->pat_sec_seen.clear();
        ad->pat_seen_pids.clear();
        memset(filter, 0, FILTER_SIZE);
        memset(mask, 0, FILTER_SIZE);
        set_filter_mask(ad->pat_filter, filter, mask);
        set_filter_flags(ad->pat_filter, FILTER_PERMANENT | FILTER_CRC);
        set_filter_mask(ad->sdt_filter, filter, mask);
        set_filter_flags(ad->sdt_filter, FILTER_PERMANENT | FILTER_CRC);
        ad->cat = SCat{};
        ad->cat_table = SCatTable{};
        replace_emm_pids(ad, {}); // also on a new TSID without a retune
    }
    ad->active_pmts = 0;
    return;
}

SPMT *get_all_pmt_for_sid(int aid, int sid) {
    adapter *ad = get_adapter(aid);
    if (!ad)
        return NULL;
    for (SPMT *pmt : pmts)
        if (pmt->adapter == aid && pmt->sid == sid)
            return pmt;
    return NULL;
}

SPMT *get_pmt_for_sid_pid(int aid, int sid, int pid) {
    for (SPMT *pmt : pmts)
        if (pmt->adapter == aid && pmt->sid == sid && pmt->pid == pid)
            return pmt;
    return NULL;
}

int getEMMlen(unsigned char *b, int len) {
    int i = 0, cl, emms = 0;
    while (i < len) {
        if (b[i] < 0x80 || b[i] > 0x8F)
            break;
        cl = (b[i + 1] & 0xF) * 256 + b[i + 2];
        i += cl + 3;
        emms++;
    }
    DEBUGM("returning EMM len %d (%X) from %d, found %d emms", i, i, len, emms);
    return i;
}

int assemble_emm(SFilter *f, uint8_t *b) {
    int len = 0;
    if (b[4] == 0 && (b[5] >= 0x82 && b[5] <= 0x8F)) {
        reset_filter_data(f);
        memcpy(f->data + f->len, b + 5, 183);
        f->len += 183;
    } else {
        // f >1500
        if (f->len + 183 > FILTER_PACKET_SIZE) {
            LOG("%s: data too large %d", __FUNCTION__, f->len + 184);
            f->len = 0;
            return 0;
        }
        memcpy(f->data + f->len, b + 5, 183);
        f->len += 183;
    }
    //	hexdump("emm: ", b, 188);
    len = getEMMlen(f->data, f->len);
    if (f->len < len)
        return 0;
    //	hexdump("emm full: ", f->data + len - 188, 190);

    return len;
}

// The section that b completes; process_filter() also takes the ones after it
int assemble_normal(SFilter *f, uint8_t *b) {
    int pos = get_adaptation_len(b);
    if (b[1] & 0x40) {
        reset_filter_data(f);
        if (pos < DVB_FRAME)
            pos += 1 + b[pos]; // the pointer field
    } else if (f->pos == 0)
        return 0;
    if (pos >= DVB_FRAME)
        return 0;
    add_section_bytes(f, b + pos, DVB_FRAME - pos);
    return section_complete(f) ? f->len : 0;
}

int assemble_packet(SFilter *f, uint8_t *b) {
    int len =
        (f->flags & FILTER_EMM) ? assemble_emm(f, b) : assemble_normal(f, b);
    if (len > 0 && !section_crc_ok(f, len))
        return 0;
    return len;
}

void pmt_add_active_pmt(adapter *ad, int pmt_id) {
    // Add the pmt to the list of active PMTs if not already added
    SPMT *pmt = get_pmt(pmt_id);
    if (!pmt)
        return;
    int is_added = 0, i;
    for (i = 0; i < ad->active_pmts; i++)
        if (ad->active_pmt[i] == pmt_id)
            is_added = 1;
    if (!is_added) {
        if (ad->active_pmts >= MAX_PMT_FOR_ADAPTER) {
            LOG("adapter %d active PMT list full, dropping PMT %d", ad->id,
                pmt_id);
            return;
        }
        ad->active_pmt[ad->active_pmts++] = pmt_id;
        if (pmt->state == PMT_CACHED)
            pmt->state = PMT_STOPPED;
    }
}

// Lists the CA descriptors of a CAT section; returns its version, -1 if the
// section is not a CAT or is truncated.
int parse_cat(const uint8_t *b, int len, std::vector<SCatEntry> &entries) {
    entries.clear();
    if (!b || len < 12 || b[0] != 1)
        return -1;
    int cat_len = ((b[1] & 0x0F) << 8) | b[2];
    if (cat_len < 9 || cat_len > 1500 || cat_len + 3 > len)
        return -1;
    // Descriptors start at b[8] and span cat_len minus 5 header and 4 CRC
    // bytes.
    int desc_len = cat_len - 9;
    const uint8_t *p = b + 8;
    for (int i = 0, k = 0, es_len = 0; i + 2 <= desc_len; i += es_len, k++) {
        es_len = p[i + 1] + 2;
        if (i + es_len > desc_len)
            break;
        if (p[i] != 9 || es_len < 6)
            continue;
        entries.push_back({k, p[i + 2] * 256 + p[i + 3],
                           (p[i + 4] & 0x1F) * 256 + p[i + 5], 8 + i, es_len});
    }
    return (b[5] & 0x3E) >> 1;
}

// Keeps cat up to date with a CAT section: 1 when it changed, 0 for a
// repeat, -1 when it is no valid CAT.
int store_cat(SCat &cat, const uint8_t *b, int len) {
    if (!b || len < 3)
        return -1;
    int sec_len = (((b[1] & 0x0F) << 8) | b[2]) + 3;
    if (sec_len > len)
        return -1;
    std::span<const uint8_t> sec(b, static_cast<size_t>(sec_len));
    if (cat.ver >= 0 && std::ranges::equal(cat.section, sec))
        return 0;
    std::vector<SCatEntry> entries;
    int ver = parse_cat(b, sec_len, entries);
    if (ver < 0)
        return -1;
    cat.ver = ver;
    cat.section.assign(sec.begin(), sec.end());
    cat.entries = std::move(entries);
    return 1;
}

// Adds a section to the CAT being assembled; true once a new current version
// is complete. A next CAT (current_next_indicator 0) does not count.
bool add_cat_section(SCatTable &table, const SCat &cat) {
    if (!cat.is_current())
        return false;
    int num = cat.section[6], last = cat.section[7];
    if (num > last)
        return false;
    if (cat.ver != table.ver || last != table.last) {
        if (cat.ver == table.done)
            table.done = -1;
        table.ver = cat.ver;
        table.last = last;
        table.parts.assign(static_cast<size_t>(last) + 1, std::nullopt);
    }
    table.parts[static_cast<size_t>(num)] = cat.entries;
    if (table.ver == table.done ||
        std::ranges::any_of(table.parts, [](const auto &p) { return !p; }))
        return false;
    table.done = table.ver;
    return true;
}

// The adapter's one CAT filter: hands each section to the CAs, so DDCI sees
// the repeats it waits for after an owner change.
int process_cat(int, unsigned char *b, int len, void *opaque) {
    adapter *ad = static_cast<adapter *>(opaque);
    if (!ad->enabled)
        return 0;
    int changed = store_cat(ad->cat, b, len);
    if (changed < 0)
        return 0;
    if (changed && add_cat_section(ad->cat_table, ad->cat)) {
        LOG("CAT AD %d version %d, %d sections", ad->id, ad->cat_table.done,
            ad->cat_table.last + 1);
        for (const auto &part : ad->cat_table.parts)
            for (const auto &e : *part)
                LOG("CAT AD %d: CAID %04X EMM pid %d", ad->id, e.caid, e.pid);
        // pids=all emulation passes the EMM pids too
        if (replace_emm_pids(ad, cat_emm_pids(ad->cat_table)) &&
            opts.emulate_pids_all)
            update_pids(ad->id);
    }
#ifndef DISABLE_TABLES
    tables_ca_cat(ad);
#endif
    return 0;
}

// The CAT filter is needed for pids=all emulation and while DDCI maps the
// adapter's pid 1
static bool cat_wanted(const adapter *ad) {
    return opts.emulate_pids_all || ad->cat_users > 0;
}

// Frees the CAT filter and the CAT; also when the adapter closes, the next
// tune adds it again
void release_cat_filter(adapter *ad) {
    if (ad->cat_filter >= 0)
        del_filter(ad->cat_filter);
    ad->cat_filter = -1;
    ad->cat = SCat{};
    ad->cat_table = SCatTable{};
}

// Adds the CAT filter while it is needed and drops it afterwards; a failed
// add is tried again a second later.
void update_cat_filter(adapter *ad) {
    bool want = cat_wanted(ad);
    if (want == (ad->cat_filter >= 0))
        return;
    if (!want) {
        release_cat_filter(ad);
        return;
    }
    int64_t now = getTick();
    if (now < ad->cat_retry)
        return;
    ad->cat_filter = add_filter(ad->id, 1, (void *)process_cat, ad,
                                FILTER_PERMANENT | FILTER_CRC);
    if (ad->cat_filter < 0) {
        LOG0("AD %d: no free filter for the CAT, trying again in 1 s", ad->id);
        ad->cat_retry = now + 1000;
    }
}

// DDCI counts its pid 1 mappings; the adapter's thread adds the filter
void cat_filter_users(int aid, int delta) {
    adapter *ad = get_adapter_slot(aid);
    if (ad)
        ad->cat_users += delta;
}

// All sections 0..last of the tracked version have arrived.
static bool pat_version_complete(adapter *ad, int last) {
    int max_sec = -1;
    for (int s : ad->pat_sec_seen)
        max_sec = std::max(max_sec, s);
    return max_sec == last && ad->pat_sec_seen.size() == (size_t)last + 1;
}

int process_pat(int filter, unsigned char *b, int len, void *opaque) {
    if (len < 12 || b[0] != 0 || !(b[5] & 1))
        return 0;

    int pat_len = 0, i, tid = 0, pid, sid, ver;
    int pat_section = b[6], pat_last_section = b[7];
    if (pat_section > pat_last_section)
        LOG_AND_RETURN(0, "PAT: section %d beyond last %d", pat_section,
                       pat_last_section);
    adapter *ad = (adapter *)opaque;
    uint8_t new_filter[FILTER_SIZE], new_mask[FILTER_SIZE];
    pat_len = len - 4; // remove crc
    tid = b[3] * 256 + b[4];
    ver = (b[5] & 0x3e) >> 1;
    //	LOGM("PAT: tid %d (%d) ver %d (%d) pat_len %d : %02X %02X %02X
    //%02X %02X %02X %02X %02X", tid, ad ? ad->transponder_id : -1, ver, ad
    //? ad->pat_ver : -1, pat_len, b[0], b[1], b[2], b[3], b[4], b[5], b[6],
    // b[7]);
    if (!ad->enabled)
        LOG_AND_RETURN(0, "Adapter %d no longer enabled, not processing PAT",
                       ad->id);

    bool pat_new_version = true;
    if (ad->transponder_id == tid && ad->pat_ver == ver) {
        // Same version: only unseen sections carry new information.
        if (ad->pat_sec_seen.count(pat_section))
            LOG_AND_RETURN(0, "PAT AD %d: tsid %d version %d", ad->id, tid,
                           ver);
        pat_new_version = false;
    } else {
        // New transponder or version: restart section tracking and
        // drop the previous version's authority until complete.
        ad->pat_sec_seen.clear();
        ad->pat_seen_pids.clear();
        ad->pat_processed = 0;
    }

    if (ad->pat_processed && ad->transponder_id == tid && ad->pat_ver != ver) {
        LOG("PAT AD %d new version for transponder %d, version %d", ad->id,
            ad->transponder_id, ver);
    }

    if (ad->pat_processed && ad->transponder_id != tid) {
        LOG("PAT AD %d new transponder %d (old %d), version %d", ad->id, tid,
            ad->transponder_id, ad->pat_ver);
        clear_pmt_for_adapter(ad->id);
        ad->pat_processed = 0;
    }

    ad->pat_ver = ver;
    ad->transponder_id = tid;

    ad->pat_sec_seen.insert(pat_section);
    // Narrow the PAT filter only once the version is complete: with
    // REVERSE matching, narrowing now would reject later sections.
    memset(new_filter, 0, sizeof(new_filter));
    memset(new_mask, 0, sizeof(new_mask));
    new_filter[1] = b[3];
    new_mask[1] = 0xFF;
    new_filter[2] = b[4];
    new_mask[2] = 0xFF;
    new_filter[3] = b[5];
    new_mask[3] = 0xFF;
    // Narrow the PAT filter only once the version is complete: with
    // REVERSE matching, narrowing now would reject later sections.
    if (pat_version_complete(ad, pat_last_section)) {
        set_filter_mask(filter, new_filter, new_mask);
        set_filter_flags(filter,
                         FILTER_PERMANENT | FILTER_REVERSE | FILTER_CRC);
    }
    pat_len -= 9;
    b += 8;
    LOG("PAT Adapter %d, Transponder ID %d, version %d, len %d", ad->id, tid,
        ad->pat_ver, pat_len);
    if (pat_len > 1500)
        return 0;
    // Continuation sections of the same version only add to the set.
    if (pat_new_version)
        ad->active_pmts = 0;

    for (i = 0; i < pat_len; i += 4) {
        SPMT *existing_pmt = NULL;
        sid = b[i] * 256 + b[i + 1];
        pid = (b[i + 2] & 0x1F) * 256 + b[i + 3];
        existing_pmt = get_pmt_for_sid_pid(ad->id, sid, pid);
        LOG("Adapter %d, PMT %d sid %d (%04X), pid %d", ad->id,
            existing_pmt ? existing_pmt->id : -1, sid, sid, pid);

        if (sid > 0) {
            // Track the advertised identity, not the pool slot: a PMT
            // parsed between sections gets a slot the union predates.
            ad->pat_seen_pids.insert(((uint32_t)sid << 13) | (uint32_t)pid);
            int pmt_id = -1;
            if (existing_pmt) {
                pmt_id = existing_pmt->id;
                pmt_add_active_pmt(ad, pmt_id);
            }
            SPMT *pmt = get_pmt(pmt_id);
            if (!pmt || (pmt->filter == -1)) {
                // Reuse a pending filter for this PMT pid instead of
                // chaining another one on every PAT replay.
                int fid = -1;
                for (SFilter *o : filters)
                    if (o->adapter == ad->id && o->pid == pid &&
                        o->callback == (filter_function)process_pmt) {
                        fid = o->id;
                        break;
                    }
                if (fid < 0) {
                    memset(new_filter, 0, sizeof(new_filter));
                    memset(new_mask, 0, sizeof(new_mask));
                    new_filter[1] = b[i];
                    new_mask[1] = 0xFF;
                    new_filter[2] = b[i + 1];
                    new_mask[2] = 0xFF;
                    fid = add_filter_mask(
                        ad->id, pid, (void *)process_pmt, pmt,
                        opts.pmt_scan && (existing_pmt == NULL)
                            ? FILTER_ADD_REMOVE | FILTER_CRC
                            : 0,
                        new_filter, new_mask);
                } else
                    set_filter_opaque(fid, pmt);
                // A revived PMT keeps everything but its filter: hand the new
                // one over now so it can start straight away.
                if (pmt && fid >= 0)
                    pmt->filter = fid;
            }
        }
    }

    // Absence retires a stamp only once every section arrived: other
    // sections may still list the service on a multi-section PAT.
    bool pat_complete = pat_version_complete(ad, pat_last_section);
    if (pat_complete) {
        // A PMT missing from the PAT is never stopped by election, so
        // retire its CA registration here (cached PMTs hold none).
        STpKey cur_key;
        {
            std::lock_guard<SMutex> lock(ad->mutex);
            cur_key = ad->applied_tp_key;
        }
        for (SPMT *pmt : pmts) {
            uint32_t key =
                ((uint32_t)pmt->sid << 13) | (uint32_t)pmt->pid;
            bool seen = ad->pat_seen_pids.find(key) != ad->pat_seen_pids.end();
            if (pmt->adapter != ad->id || seen)
                continue;
            // The PAT is authoritative on its transponder: lose the stamp.
            {
                std::lock_guard<SMutex> lock(pmt->mutex);
                if (pmt->tp_key == cur_key)
                    pmt->tp_key = {};
            }
            if (pmt->state == PMT_CACHED)
                continue;
            LOG("Caching PMT %d (%s) and filter %d as it is not "
                "present in the new PAT",
                pmt->id, pmt->name, pmt->filter);
            if (ad->type == ADAPTER_CI) {
                // Do not cache PMTs for CI adapters as they are being
                // re-generated very often (on channel change)
                pmt_del(pmt->id);
            } else
                cache_pmt_for_adapter(ad, pmt);
        }
        ad->pat_processed = 1;
    }
    update_pids(ad->id);
    return 0;
}

int pmt_caid_exist(SPMT *pmt, int caid, int capid) {
    int i;

    for (i = 0; i < pmt->caids; i++) {
        if (caid == pmt->ca[i]->id && capid == pmt->ca[i]->pid)
            return 1;
    }
    return 0;
}

int is_ac3_es(unsigned char *es, int len) {
    int i, es_len, isAC3 = 0;
    for (i = 0; i < len; i += es_len) {
        es_len = es[i + 1] + 2;
        if (es[i] == 0x6A || es[i] == 0x7A)
            isAC3 = 1;
    }

    return isAC3;
}

void pmt_add_caid(SPMT *pmt, int caid, int capid, uint8_t *data, int len) {
    // Whole function: teardown races both the descriptor append
    // below and the mask reset, so cover both with one guard.
    std::lock_guard<SMutex> lock(pmt->mutex);
    if (pmt_caid_exist(pmt, caid, capid)) {
        LOGM("%s: CAID %04X CAPID %d already exists in PMT %d", __FUNCTION__,
             caid, capid, pmt->id);
        return;
    }
    if (pmt->caids >= MAX_CAID) {
        LOG("Too many CAIDs for pmt %d, discarding %04X", pmt->id, caid);
        return;
    }
    // A short descriptor has no valid CAID/PID either: skip it instead
    // of copying a negative length below.
    if (len < 0) {
        LOG("PMT %d discarding CA descriptor with length %d", pmt->id, len);
        return;
    }

    LOG("PMT %d PI pos %d caid %04X => pid %04X (%d), index %d", pmt->id,
        pmt->caids + 1, caid, capid, capid, pmt->caids);

    // Updates reuse the entry, so its private data is sized on every copy
    if (!pmt->ca[pmt->caids])
        pmt->ca[pmt->caids] = new SPMTCA();

    pmt->ca[pmt->caids]->id = caid;
    pmt->ca[pmt->caids]->pid = capid;
    // Null/empty input is valid: clear instead of forming a null
    // range, and drop stale bytes on the entry-reuse path.
    if (len > 0 && data)
        pmt->ca[pmt->caids]->private_data.assign(data, data + len);
    else
        pmt->ca[pmt->caids]->private_data.clear();
    pmt->caids++;
    // Force a re-send; same demux thread as the send path, so no
    // epoch bump is needed (unlike cross-thread clearers).
    pmt->ca_mask = 0;
    pmt->disabled_ca_mask = 0;
}

descriptor_t create_descriptor(const uint8_t *data) {
    descriptor_t desc;
    desc.type = data[0];
    desc.len = data[1];
    desc.data.reserve(desc.len);

    for (int i = 0; i < desc.len; i++) {
        desc.data.push_back(data[i + 2]);
    }

    return desc;
}

bool pmt_add_descriptors(SPMT *pmt, unsigned char *pi, int len) {
    int pi_len;

    for (int i = 0; i < len; i += pi_len + 2) {
        if (i + 2 > len)
            return false;
        pi_len = pi[i + 1];
        if (i + 2 + pi_len > len)
            return false;
        // A CA descriptor carries at least CAID plus CAPID.
        if (pi[i] == 0x09 && pi_len < 4)
            return false;

        // Store all descriptors (skipping already existing)
        descriptor_t d = create_descriptor(pi + i);

        if (std::find(pmt->descriptors.cbegin(), pmt->descriptors.cend(), d) !=
            pmt->descriptors.cend()) {
            LOGM("PMT %d already has descriptor with type %d, len %d", pmt->id,
                 d.type, d.len);
            continue;
        }

        pmt->descriptors.push_back(d);

        // Handle CA descriptors separately
        if (d.is_ca_descriptor()) {
            int caid = pi[i + 2] * 256 + pi[i + 3];
            int capid = (pi[i + 4] & 0x1F) * 256 + pi[i + 5];
            pmt_add_caid(pmt, caid, capid, pi + i + 6, pi_len - 4);
        }
    }
    return true;
}

bool pmt_add_stream_pid_descriptors(SPMT *pmt, SStreamPid &sp,
                                    unsigned char *es, int len) {
    int es_len;

    for (int i = 0; i < len; i += es_len + 2) {
        if (i + 2 > len)
            return false;
        es_len = es[i + 1];
        if (i + 2 + es_len > len)
            return false;
        // A CA descriptor carries at least CAID plus CAPID.
        if (es[i] == 0x09 && es_len < 4)
            return false;

        descriptor_t d = create_descriptor(es + i);

        if (std::find(sp.descriptors.cbegin(), sp.descriptors.cend(), d) !=
            sp.descriptors.cend()) {
            LOGM("PMT %d pid %d already has descriptor with type %d, len %d",
                 pmt->id, sp.pid, d.type, d.len);
            continue;
        }

        sp.descriptors.push_back(d);

        // Handle CA descriptors separately
        if (d.is_ca_descriptor()) {
            int caid = es[i + 2] * 256 + es[i + 3];
            int capid = (es[i + 4] & 0x1F) * 256 + es[i + 5];
            pmt_add_caid(pmt, caid, capid, es + i + 6, es_len - 4);
        }
    }
    return true;
}

size_t pmt_add_stream_pid(SPMT *pmt, int pid, uint8_t type, bool is_audio,
                          bool is_video) {
    pmt->stream_pids.push_back({.type = type,
                                .pid = pid,
                                .is_audio = is_audio,
                                .is_video = is_video,
                                .descriptors = {}});

    return pmt->stream_pids.size() - 1;
}

int process_pmt(int filter, unsigned char *b, int len, void *opaque) {
    int pi_len = 0, isAC3, pmt_len = 0, i, es_len, ver, pcr_pid = 0;
    unsigned char *pmt_b, *pi;
    int pid, spid, sid;
    uint8_t stype;
    SPid *p;
    SFilter *f;
    adapter *ad = NULL;
    SPMT *pmt = (SPMT *)opaque;

    if (len < 16 || b[0] != 2 || !(b[5] & 1))
        return 0;

    f = get_filter(filter);
    if (!f)
        LOG_AND_RETURN(0, "%s: filter %d not found", __FUNCTION__, filter);

    pid = f->pid;
    ver = (b[5] & 0x3e) >> 1;
    sid = b[3] * 256 + b[4];

    ad = get_adapter(f->adapter);
    if (!ad)
        LOG_AND_RETURN(0, "Adapter %d does not exist", f->adapter);

    if (!pmt) {
        pmt = get_pmt(pmt_add(f->adapter, sid, pid));
        set_filter_opaque(filter, pmt);
    }

    if (!pmt || !pmt->enabled) {
        LOG("PMT %d does not exist", pmt ? pmt->id : -1);
        return 0;
    }
    pmt->filter = filter;
    pmt_add_active_pmt(ad, pmt->id);

    bool ecm_stale;
    {
        std::lock_guard<SMutex> lock(pmt->mutex);
        ecm_stale = pmt->ecm_stale;
    }
    if (!ecm_stale && pmt->version == ver) {
        // Already processed
        return 0;
    }

    if (!(p = find_pid(ad->id, pid)))
        return -1;

    // A running PMT keeps its state and claims; the parse clears the
    // send masks so the CAs get an update=1 re-send on the next pass.
    int was_running = pmt->state == PMT_RUNNING || pmt->state == PMT_STARTING;
    int old_registered = 0;
    if (was_running)
        old_registered = pmt->ca_registered_mask;
    else
        release_pmt_claims(ad, pmt);
    // Snapshot the claims so a truncated parse can put them back: the
    // rebuild below overwrites them in place as it goes.
    uint16_t saved_caids = pmt->caids;
    int saved_ca_id[MAX_CAID], saved_ca_pid[MAX_CAID];
    std::vector<uint8_t> saved_ca_data[MAX_CAID];
    for (int k = 0; k < saved_caids; k++)
        if (pmt->ca[k]) {
            saved_ca_id[k] = pmt->ca[k]->id;
            saved_ca_pid[k] = pmt->ca[k]->pid;
            saved_ca_data[k] = pmt->ca[k]->private_data;
        }
    reset_pmt_ca(pmt);

    pmt_len = ((b[1] & 0xF) << 8) + b[2];
    pi_len = ((b[10] & 0xF) << 8) + b[11];
    pcr_pid = ((b[8] & 0x1F) << 8) + b[9];

    int old_ver = pmt->version;
    pmt->sid = sid;
    pmt->version = ver;
    pmt->pcr_pid = pcr_pid;

    LOG("new PMT %d AD %d, pid: %04X (%d), filter %d, len %d, pi_len %d, "
        "ver %d, pcr %d, sid %04X (%d)%s%s%s",
        pmt->id, ad->id, pid, pid, filter, pmt_len, pi_len, ver, pcr_pid,
        pmt->sid, pmt->sid, pmt->name[0] ? " channel: " : "", pmt->name,
        old_ver != -1 && old_ver != ver ? " UPDATE" : "");
    pi = b + 12;
    pmt_b = b + 3;

    pmt->descriptors.clear();
    pmt->stream_pids.clear();

    es_len = 0;
    bool es_truncated = (9 + pi_len > pmt_len - 4);
    // Add PMT level desciptors from program info
    if (pi_len > 0 && pi_len < pmt_len &&
        !pmt_add_descriptors(pmt, pi, pi_len))
        es_truncated = true;
    for (i = 9 + pi_len; i < pmt_len - 4; i += (es_len) + 5) // reading streams
    {
        es_len = (pmt_b[i + 3] & 0xF) * 256 + pmt_b[i + 4];
        stype = pmt_b[i];
        spid = (pmt_b[i + 1] & 0x1F) * 256 + pmt_b[i + 2];
        isAC3 = 0;
        if (stype == 6)
            isAC3 = is_ac3_es(pmt_b + i + 5, es_len);
        else if (stype == 129)
            isAC3 = 1;
        if (pcr_pid == spid)
            pcr_pid = 0;

        bool is_video =
            (stype == 2) || (stype == 27) || (stype == 36) || (stype == 15);
        bool is_audio = isAC3 || (stype == 3) || (stype == 4) || (stype == 17);

        size_t stream_pid_id =
            pmt_add_stream_pid(pmt, spid, stype, is_audio, is_video);

        LOG("PMT pid %d - stream pid %04X (%d), type %d%s, es_len %d, pos "
            "%d, "
            "caids %d",
            pid, spid, spid, stype, isAC3 ? " [AC3]" : "", es_len, i,
            pmt->caids);

        if ((es_len + i + 5 > pmt_len - 4) || (es_len < 0)) {
            LOGM("pmt processing complete, es_len + i %d, len %d, es_len %d",
                 es_len + i, pmt_len, es_len);
            es_truncated = true;
            break;
        }

        if (!is_audio && !is_video) {
            // Not retained, but the loop bounds still gate the stamp.
            for (int j = 0; j < es_len; j += pmt_b[i + 6 + j] + 2) {
                if (j + 2 > es_len || j + 2 + pmt_b[i + 6 + j] > es_len ||
                    (pmt_b[i + 5 + j] == 0x09 && pmt_b[i + 6 + j] < 4)) {
                    es_truncated = true;
                    break;
                }
            }
            continue;
        }

        // Add stream-level descriptors from elementary stream info
        if (!pmt_add_stream_pid_descriptors(
                pmt, pmt->stream_pids[stream_pid_id], pmt_b + i + 5, es_len))
            es_truncated = true;
    }
    // Add the PCR pid if it's independent
    if (pcr_pid > 0 && pcr_pid < 8191)
        pmt_add_stream_pid(pmt, pcr_pid, 0, false, false);

    STpKey tp_key;
    {
        std::lock_guard<SMutex> lock(ad->mutex);
        tp_key = ad->applied_tp_key;
    }
    {
        std::lock_guard<SMutex> lock(pmt->mutex);
        if (es_truncated) {
            // Partial parse: keep the old claims pending and publish
            // no stamp, so a complete same-version retry still parses.
            for (int k = 0; k < saved_caids; k++)
                if (pmt->ca[k]) {
                    pmt->ca[k]->id = saved_ca_id[k];
                    pmt->ca[k]->pid = saved_ca_pid[k];
                    pmt->ca[k]->private_data = saved_ca_data[k];
                }
            pmt->caids = saved_caids;
            pmt->ecm_stale = true;
            pmt->tp_key = {};
        } else {
            pmt->ecm_stale = false;
            pmt->tp_key = tp_key;
        }
    }
    // Fresh ECM data can settle pids opened provisionally via the cache.
    ad->update_pending = true;

    if (was_running) {
        // Every new version re-sends with update=1; each CA skips
        // identical work itself.
        pmt->ca_registered_mask = old_registered;
        if (pmt->caids == 0) {
            // Newly FTA: nothing to re-send, so release the
            // stale CA registrations instead of leaking them.
#ifndef DISABLE_TABLES
            close_pmt_for_cas(ad, pmt);
#endif
        } else {
            pmt->ca_mask = 0;
            pmt->disabled_ca_mask = 0;
        }
    }

    // Late parse handover: a pid below may be owned by a running PMT
    // subscribed after this one. Stop it; this PMT starts next pass.
    if (is_pmt_subscribed(ad, pmt))
        handover_claims_from_lower_priority(ad, pmt);

    if (!pmt->state)
        set_filter_flags(filter, 0);

    return 0;
}

int process_sdt(int, unsigned char *sdt, int len, void *opaque) {
    int i, j, tsid, sdt_len, sid, desc_loop_len, desc_len, status;
    SPMT *pmt;
    unsigned char *b;

    if (len < 15 || sdt[0] != 0x42 || !(sdt[5] & 1))
        return 0;

    adapter *ad = (adapter *)opaque;
    tsid = sdt[3] * 256 + sdt[4];

    sdt_len = (sdt[1] & 0xF) * 256 + sdt[2];
    i = 11;
    DEBUGM("Processing SDT for transponder %d (%x) with length %d, sdt[5] "
           "%02X",
           tsid, tsid, sdt_len, sdt[5]);

    for (i = 11; i < sdt_len - 1; i += desc_loop_len) {
        b = sdt + i;
        sid = b[0] * 256 + b[1];
        status = b[3] >> 4;
        desc_loop_len = (b[3] & 0xF) * 256 + b[4];
        desc_loop_len += 5;
        pmt = get_all_pmt_for_sid(ad->id, sid);
        DEBUGM("Detected service ID %d (%X) status:%d CA:%d, pos %d len %d",
               sid, sid, (status >> 1), (status & 0x1), i, desc_loop_len);
        if (!pmt) {
            DEBUGM("%s: no PMT found for sid %d (%X)", __FUNCTION__, sid, sid);
            continue;
        }
        pmt->sdt_running_status = (b[3] >> 5) & 0x7;
        pmt->sdt_ca_mode = (b[3] >> 4) & 0x1;
        pmt->sdt_eit_schedule = (b[2] >> 1) & 0x1;
        pmt->sdt_eit_pf = b[2] & 0x1;
        pmt->sdt_tsid = tsid;
        pmt->sdt_onid = sdt[8] * 256 + sdt[9];
        pmt->has_sdt = true;
        for (j = 5; j < desc_loop_len; j += desc_len) {
            unsigned char *c = b + j;
            desc_len = c[1];
            desc_len += 2;
            if (c[0] == 0x48) {
                pmt->sdt_service_type = c[2];
                if (!pmt->name[0]) {
                    size_t name_size = sizeof(pmt->name) - 1;
                    c += 3;
                    dvb_get_string(pmt->provider, name_size, c + 1, c[0]);
                    c += c[0] + 1;
                    dvb_get_string(pmt->name, name_size, c + 1, c[0]);
                    LOG("SDT PMT %d: name %s provider %s, sid: %d (%X)",
                        pmt->id, pmt->name, pmt->provider, sid, sid);
                }
            }
        }
    }
    return 0;
}

void start_pmt(SPMT *pmt) {
    LOGM("starting PMT %d, pid %d, sid %d, filter %d for channel: %s", pmt->id,
         pmt->pid, pmt->sid, pmt->filter, pmt->name);
    pmt->state = PMT_STARTING;
    pmt->start_time = getTick();
    pmt->last_decrypt_ok = pmt->last_scrambled_pkt = 0;
    pmt->undecrypted_since = 0;
    pmt->undecrypted_pkts = 0;

    // No ADD_REMOVE: the client subscription holds the pid in the demux,
    // so the last unsubscribe deletes it; the CA send follows on the pass.
    set_filter_flags(pmt->filter, FILTER_CRC);
}

void stop_pmt(SPMT *pmt, [[maybe_unused]] adapter *ad) {
    if (!pmt->state)
        return;
    LOGM("stopping PMT %d pid %d sid %d filter %d for channel %s", pmt->id,
         pmt->pid, pmt->sid, pmt->filter, pmt->name);
    pmt->state = PMT_STOPPING;
    set_filter_flags(pmt->filter, 0);
#ifndef DISABLE_TABLES
    close_pmt_for_cas(ad, pmt);
#endif
    pmt->state = PMT_STOPPED;
    print_stream_statistics(pmt);
}

void pmt_pid_add(adapter *ad, int pid) {
    SPid *cp;
    if (!ad)
        return;
    cp = find_pid(ad->id, pid);
    if (!cp)
        return;

    cp->filter = get_pid_filter(ad->id, pid);
}

void pmt_pid_del(adapter *ad, int pid) {
    int ep, i;
    SPid *p;
    if (!ad) // || ad->do_tune)
        return;

    // filter code

    p = find_pid(ad->id, pid);
    if (!p)
        return;
    // Own pid deleted: keep while AV stays, the election steals for rivals.
    for (i = 0; i < ad->active_pmts; i++) {
        SPMT *own = get_pmt(ad->active_pmt[i]);
        if (own && own->pid == pid &&
            (own->state == PMT_RUNNING || own->state == PMT_STARTING)) {
            if (has_live_av(ad, own)) {
                LOG("PMT %d keeps running without pid %d", own->id, pid);
                continue;
            }
            stop_pmt(own, ad);
            release_pmt_claims(ad, own);
        }
    }
    SPMT *pmt = get_pmt(p->pmt);
    if (pmt)
        LOGM("%s: pid %d adapter %d pmt %d, channel %s", __FUNCTION__, pid,
             ad->id, p->pmt, pmt->name)
    else
        return;

#ifndef DISABLE_TABLES
    // Tolerates stale claims (update dropped the pid): the stop check
    // below runs over current streams either way.
    tables_del_pid(ad, pmt, pid);
#endif

    ep = 0;
    for (const auto &stream_pid : pmt->stream_pids) {
        if (stream_pid.pid != pid && (p = find_pid(ad->id, stream_pid.pid)) &&
            (p->flags == PID_STATE_ACTIVE || p->flags == PID_STATE_NEW)) {
            LOGM("found active pid %d for pmt id %d, pid %d", stream_pid.pid,
                 pmt->id, pmt->pid);
            ep++;
        }
    }

    if (!ep) {
        stop_pmt(pmt, ad);
        release_pmt_claims(ad, pmt);
    }
}

int pmt_init_device([[maybe_unused]] adapter *ad) {
#ifndef DISABLE_TABLES
    tables_init_device(ad);
#endif
    return 0;
}

int pmt_close_device([[maybe_unused]] adapter *ad) {
#ifndef DISABLE_TABLES
    tables_close_device(ad);
#endif
    return 0;
}
int pmt_tune(adapter *ad) {
    if (ad->pat_filter == -1)
        ad->pat_filter = add_filter(ad->id, 0, (void *)process_pat, ad,
                                    FILTER_PERMANENT | FILTER_CRC);

    if (ad->sdt_filter == -1)
        ad->sdt_filter = add_filter(ad->id, 17, (void *)process_sdt, ad,
                                    FILTER_PERMANENT | FILTER_CRC);

    update_cat_filter(ad);
    clear_pmt_for_adapter(ad->id);
    return 0;
}

int pmt_add_ca_descriptor(SPMT *pmt, uint8_t *buf, int buf_len,
                          [[maybe_unused]] int ca_id) {
    int i, len = 0;
    for (i = 0; i < pmt->caids; i++) {
#ifndef DISABLE_TABLES
        if (!match_ca_caid(ca_id, pmt->adapter, pmt->ca[i]->id)) {
            DEBUGM("SCA %d cannot handle CAID %04X, skipping", ca_id,
                   pmt->ca[i]->id);
            continue;
        }
#endif
        int private_data_len =
            static_cast<int>(pmt->ca[i]->private_data.size());
        if (len + 6 + private_data_len > buf_len) {
            LOG("PMT %d CA descriptor %d does not fit, truncating at %d",
                pmt->id, i, len);
            break;
        }
        buf[len] = 0x09;
        buf[len + 1] = static_cast<uint8_t>(0x04 + private_data_len);
        copy16(buf, len + 2, pmt->ca[i]->id);
        copy16(buf, len + 4, pmt->ca[i]->pid);
        std::copy_n(pmt->ca[i]->private_data.data(), private_data_len,
                    buf + len + 6);
        len += 6 + private_data_len;
        LOGM("PMT %d added caid %04X, pid %04X, pos %d", pmt->id,
             pmt->ca[i]->id, pmt->ca[i]->pid, len);
    }
    return len;
}

char *get_channel_for_adapter(int aid, char *dest, int max_size) {
    int i, pos = 0;
    adapter *ad;
    dest[0] = 0;
    ad = get_adapter_nw(aid);
    if (!ad)
        return dest;

    for (i = 0; i < ad->active_pmts; i++) {
        int p = ad->active_pmt[i];
        SPMT *pmt = get_pmt(p);
        if (pmt && pmt->state == PMT_RUNNING && pmt->name[0])
            strlcatf(dest, max_size, pos, "%s,", pmt->name);
    }

    if (pos > 0)
        dest[pos - 1] = 0;
    return dest;
}

char *get_pmt_for_adapter(int aid, char *dest, int max_size) {
    int i, pos = 0;
    adapter *ad;
    dest[0] = 0;
    ad = get_adapter_nw(aid);
    if (!ad)
        return dest;

    for (i = 0; i < ad->active_pmts; i++) {
        int p = ad->active_pmt[i];
        SPMT *pmt = get_pmt(p);
        if (pmt && pmt->state == PMT_RUNNING)
            strlcatf(dest, max_size, pos, "%d,", pmt->pid);
    }

    if (pos > 0)
        dest[pos - 1] = 0;
    return dest;
}

int pmt_init() {
    init_algo();
#ifndef DISABLE_TABLES
    tables_init();
#endif
    return 0;
}

_symbols pmt_sym[] = {{"ad_channel", VAR_FUNCTION_STRING,
                       (void *)&get_channel_for_adapter, 0, MAX_ADAPTERS, 0},
                      {"ad_pmt", VAR_FUNCTION_STRING,
                       (void *)&get_pmt_for_adapter, 0, MAX_STREAMS, 0},
                      {NULL, 0, NULL, 0, 0, 0}};
