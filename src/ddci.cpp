/*
 * Copyright (C) 2016 Catalin Toda <catalinii@yahoo.com>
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

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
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

#include "ca.h"
#include "ddci.h"
#ifndef DISABLE_MEGASAT
#include "megasat.h"
#endif
#include "dvb.h"
#include "minisatip.h"
#include "socketworks.h"
#include "stream.h"
#include "tables.h"
#include "utils.h"
#include <algorithm>
#include <array>
#include <string>

#include "utils/fifo.h"
#include "utils/ticks.h"
#include <linux/dvb/ca.h>
#ifndef DISABLE_LINUXDVB
#include <linux/dvb/video.h>
#endif

#define DEFAULT_LOG LOG_DDCI
#define CONFIG_FILE_NAME "ddci.conf"

extern int dvbca_id;
extern SCA ca[MAX_CA];
std::unordered_map<int, Sddci_channel> channels;

#define get_ddci(i)                                                            \
    ((i >= 0 && i < MAX_ADAPTERS && ddci_devices[i] &&                         \
      ddci_devices[i]->enabled)                                                \
         ? ddci_devices[i]                                                     \
         : NULL)

int ddci_id = -1;
ddci_device_t *ddci_devices[MAX_ADAPTERS];

// get mapping from ddci, ddci_pid
ddci_mapping_table_t *get_ddci_pid(ddci_device_t *d, int dpid) {
    for (const auto &n : d->mapping) {
        if (n.second.ddci_pid == dpid)
            return (ddci_mapping_table *)&n.second;
    }

    return NULL;
}

#define get_pid_mapping(d, ad, pid) d->mapping.find(MAKE_KEY(ad, pid))
#define has_pid_mapping(d, ad, pid) (d->mapping.count(MAKE_KEY(ad, pid)) > 0)

// Fixed SI table pids: PAT (0, dropped at push for the generated
// table), CAT (1), NIT (16), TDT/TOT (20).
constexpr std::array<int, 4> DDCI_TABLE_PIDS = {0, 1, 16, 20};

[[nodiscard]] static constexpr bool ddci_is_table_pid(int pid) {
    return std::ranges::find(DDCI_TABLE_PIDS, pid) != DDCI_TABLE_PIDS.end();
}

// Pids the device generates itself (PAT, CAT, SDT, EIT): transponder
// content on them drops at the push, remaps never land on them.
[[nodiscard]] static constexpr bool ddci_is_generated_psi_pid(int pid) {
    return pid == 0 || pid == 1 || pid == 17 || pid == 18;
}

// Single-owner SI table pids: CAT=1 (feeds the generated CAT), TDT/TOT=20.
[[nodiscard]] static constexpr bool ddci_is_owner_table_pid(int pid) {
    return pid == 1 || pid == 20;
}

int find_ddci_pid(ddci_device_t *d, int pid) {
    int ddci_pid;
    if (pid < 0 || pid > 8191)
        LOG_AND_RETURN(-1, "pid %d invalid", pid);

    for (ddci_pid = pid; (ddci_pid & 0xFFFF) < 8191; ddci_pid++) {
        // #1565: reserve generated-PSI ({0,1,17,18}) and owner TDT (20).
        bool reserved = ddci_is_generated_psi_pid(ddci_pid) ||
                        (ddci_is_owner_table_pid(ddci_pid) && ddci_pid != pid);
        if (!reserved && !get_ddci_pid(d, ddci_pid)) {
            return ddci_pid;
        }
    }
    return -1;
}

static bool subscribe_source_pid(ddci_device_t *d, ddci_mapping_table_t &m) {
    if (m.pid_added >= 0)
        return true;
    if (mark_pid_add(DDCI_SID, m.ad, m.pid) < 0)
        return false;
    m.pid_added = 1;
    if (m.pid == 1 && !d->disable_cat) {
        m.cat_user = true;
        cat_filter_users(m.ad, 1);
    }
    return true;
}

int add_pid_mapping_table(int ad, int pid, int pmt, ddci_device_t *d,
                          int force_add_pid) {
    int ddci_pid = -1;
    ddci_mapping_table_t *m;
    if (!has_pid_mapping(d, ad, pid)) {
        // Generated PSI maps to 0 (dropped at push for the device
        // tables); other pids collide-remap via find_ddci_pid.
        ddci_pid = ddci_is_generated_psi_pid(pid) ? 0 : find_ddci_pid(d, pid);
        if (ddci_pid == -1)
            LOG_AND_RETURN(
                -1, "could not add pid %d and ad %d to the mapping table", pid,
                ad);
        m = &d->mapping[MAKE_KEY(ad, pid)];
        m->ad = ad;
        m->pid = pid;
        m->ddci_pid = ddci_pid;
        m->rewrite = 1;
        m->ddci = d->id;
    }
    m = &d->mapping[MAKE_KEY(ad, pid)];
    ddci_pid = m->ddci_pid;
    if (ddci_pid == -1)
        LOG_AND_RETURN(
            -1, "could not add pid %d and ad %d to the mapping table", pid, ad);

    int add_pid = 1;
    if (m->pmt.count(pmt) > 0) {
        // Already mapped: hand back the mapping, so re-sends keep the
        // stored PCR pid instead of zeroing it.
        LOGM("Adapter %d pid %d already mapped to pmt %d, already added %d", ad,
             pid, pmt, m->pid_added);
        return m->ddci_pid;
    }

    add_pid = m->pmt.size() == 0;
    m->pmt.insert(pmt);

    if (add_pid && force_add_pid)
        subscribe_source_pid(d, *m);
    if (add_pid) {
        // add the pids to the ddci adapter
        mark_pid_add(DDCI_SID, d->id, ddci_pid);
    }

    LOG("mapped adapter %d (%d) pid %d (%d) to %d, pmt %d", ad, m->ad, pid,
        m->pid, ddci_pid, pmt);
    return ddci_pid;
}

// get mapping on all ddci devices for adapter and pid
int get_pid_mapping_allddci(int ad, int pid, int *ddci_pid) {
    for (int i = 0; i < MAX_ADAPTERS; i++) {
        ddci_device_t *d = get_ddci(i);
        if (!d)
            continue;
        std::lock_guard<SMutex> lock(d->mutex);
        auto it = get_pid_mapping(d, ad, pid);
        if (it != d->mapping.end()) {
            if (ddci_pid)
                *ddci_pid = it->second.ddci_pid;
            return it->second.ddci;
        }
    }
    return -1;
}

void dump_mapping_table() {
    LOGM("Mapping Table for all devices");
    for (int j = 0; j < MAX_ADAPTERS; j++) {
        ddci_device_t *d = get_ddci(j);
        if (!d)
            continue;
        // One device at a time, ascending, never nested: callers
        // hold no D here, so concurrent dumps cannot ABBA.
        std::lock_guard<SMutex> lock(d->mutex);
        for (const auto &[key, m] : d->mapping) {
            std::string out;
            for (const auto &elem : m.pmt)
                out += std::to_string(elem) + " ";

            LOGM("DD %d, ddpid %d, adapter %d pid %d, rewrite %d: %zu PMTS "
                 "%s",
                 m.ddci, m.ddci_pid, m.ad, m.pid, m.rewrite, m.pmt.size(),
                 out.c_str());
        }
    }
    return;
}

// Client-held pid test that never touches the sid set: order is
// nonzero exactly while a client sid subscribes (adapter.h).
static bool ddci_pid_client_held(int aid, int pid) {
    SPid *sp = find_pid(aid, pid);
    return sp && sp->order != 0;
}

int set_pid_rewrite(ddci_device_t *d, int ad, int pid, int rewrite) {
    auto it = get_pid_mapping(d, ad, pid);
    if (it == d->mapping.end())
        return -1;
    it->second.rewrite = rewrite;
    return 0;
}

// Find the device holding this PMT id, locking one device at a time.
static int find_registered_ddci(int pmt_id) {
    for (int i = 0; i < MAX_ADAPTERS; i++) {
        ddci_device_t *rd = get_ddci(i);
        if (!rd)
            continue;
        std::lock_guard<SMutex> lock(rd->mutex);
        for (int j = 0; j < rd->max_channels; j++)
            if (rd->pmt[j].id == pmt_id)
                return i;
    }
    return -1;
}

int ddci_is_loopback(int id) {
    ddci_device_t *d = get_ddci(id);
    return opts.enigma && d && d->loopback;
}

// True when any enigma loopback claimed this CI slot.
int ddci_loopback_owns_slot(int slot) {
    if (!opts.enigma || slot < 0)
        return 0;
    auto it =
        std::ranges::find_if(ddci_devices, [slot](const ddci_device_t *d) {
            return d && d->loopback && d->slot_claimed.load() &&
                   d->ci_slot == slot;
        });
    return it != std::end(ddci_devices);
}

// CI slot claimed by loopback id; -1 when it claims none.
int ddci_loopback_slot_for(int id) {
    ddci_device_t *d = get_ddci(id);
    if (!opts.enigma || !d || !d->loopback || !d->slot_claimed.load())
        return -1;
    return d->ci_slot;
}

#ifndef DISABLE_LINUXDVB
// Live enigma tuner holding this CI slot; the loopback must not
// retake a slot a tuner claimed while the loopback was closed.
static bool ddci_slot_live_held(int slot) {
    if (slot < 0)
        return false;
    for (int i = 0; i < MAX_ADAPTERS; i++) {
        ca_device_t *c = ca_devices[i];
        if (c && c->fd >= 0 && c->mode == ca_mode::ENIGMA && c->ci_slot == slot)
            return true;
    }
    return false;
}

// DVR DMX_SET_SOURCE base; enigma honors the same override file.
static int ddci_dvr_source_offset(adapter *ad) {
    if (const char *env = getenv("DDCI_DVR_SOURCE"))
        return atoi(env);
    std::ifstream f("/proc/stb/frontend/dvr_source_offset");
    int off = 16;
    if (f >> off)
        return off;
    // No published offset: the loopback pair feeds itself,
    // like the published one does for its dvr elsewhere.
    return ad ? ad->fn : 16;
}
#endif

// Drop one last-user mapping entry: the DDCI-side pid, its CAT filter use,
// and the source-side pid when DDCI added it.
static void release_mapping_entry(ddci_device_t *d, int ad, int pmt,
                                  ddci_mapping_table_t *m) {
    int pid = m->pid, ddci_pid = m->ddci_pid;
    SPid *p = find_pid(d->id, ddci_pid);
    LOG("Deleting ad %d pmt %d pid %d ddci_pid %d", ad, pmt, pid, ddci_pid);
    // Shared ddci_pid (table pids mapped per tuner): drop the CI
    // entry only when no other mapping still uses it.
    bool last = true;
    for (const auto &u : d->mapping)
        if (u.second.ddci_pid == ddci_pid &&
            MAKE_KEY(u.second.ad, u.second.pid) != MAKE_KEY(ad, pid)) {
            last = false;
            break;
        }
    if (p && last)
        mark_pid_deleted(d->id, DDCI_SID, ddci_pid, NULL);
    if (m->cat_user) {
        m->cat_user = false;
        cat_filter_users(ad, -1);
    }
    if (m->pid_added >= 0) {
        LOGM("Marking pid %d deleted on adapter %d (initial ad %d pid %d)",
             ddci_pid, d->id, ad, pid);
        mark_pid_deleted(ad, DDCI_SID, pid, NULL);
    }
}

// Unmap an adapter's EMM pids with its last PMT: the CAT maps them under
// slot 0's PMT, which may be another adapter's.
static void drop_orphan_emm(ddci_device_t *d, int ad) {
    std::vector<int> pids;
    for (int key : d->emm_pids)
        if ((key >> 16) == ad)
            pids.push_back(key & 0xFFFF);
    if (pids.empty())
        return;
    for (const auto &u : d->mapping)
        if (u.second.ad == ad &&
            d->emm_pids.count(MAKE_KEY(ad, u.second.pid)) == 0)
            return;

    for (int pid : pids)
        d->emm_pids.erase(MAKE_KEY(ad, pid));
    d->cat_processed = 0;
    LOG("DDCI %d: adapter %d has no PMT left, dropping its EMM pids", d->id,
        ad);
    for (int pid : pids) {
        auto it = d->mapping.find(MAKE_KEY(ad, pid));
        if (it == d->mapping.end())
            continue;
        release_mapping_entry(d, ad, -1, &it->second);
        d->mapping.erase(it);
    }
}

// No adapter owns CAT/TDT: a (re)opened device, or its last owner left.
static void reset_cat_owner(ddci_device_t *d) {
    d->has_cat_owner = false;
    d->cat_owner = 0;
    d->cat_processed = 0;
    d->cat_desc.clear();
    d->cat_changed = false;
    d->last_cat = 0;
    d->cat_src_ver = -1;
}

// Promotes a surviving active adapter to feed the CAT and own ddpid 20 (TDT).
static int promote_cat_owner(ddci_device_t *d, int leaving_ad, int leaving_pmt) {
    int next_owner = -1, next_tid = -1;
    for (int i = 0; i < d->max_channels; i++) {
        int id = d->pmt[i].id;
        if (id < 0 || id == leaving_pmt)
            continue;
        SPMT *p = get_pmt(id);
        if (p && p->adapter != leaving_ad) {
            next_owner = p->adapter;
            next_tid = d->pmt[i].tid;
            break;
        }
    }
    if (next_owner < 0)
        return -1;
    d->has_cat_owner = true;
    d->cat_owner = next_owner;
    d->cat_processed = 0;
    // The generated PAT's TSID follows the owner, as set on the first PMT.
    if (d->tid != next_tid) {
        d->tid = next_tid;
        d->ver = (d->ver + 1) & 0xF;
        d->psi_changed = true;
    }
    for (int i = 0; i < d->max_channels; i++) {
        int id = d->pmt[i].id;
        if (id < 0 || id == leaving_pmt)
            continue;
        SPMT *p = get_pmt(id);
        if (p && p->adapter == next_owner) {
            // Reserve the device mappings now. Only the owner updates its PIDs.
            add_pid_mapping_table(next_owner, 1, id, d, 0);
            add_pid_mapping_table(next_owner, 20, id, d, 0);
        }
    }
    if (auto *ad = get_adapter_nw(next_owner)) {
        ad->cat_handover_pending = true;
        ad->update_pending = true;
    }
    LOG("DDCI %d: promoted adapter %d to CAT/TDT owner", d->id, next_owner);
    return next_owner;
}

// The source adapter holds its lock. Ownership may have changed again.
void ddci_apply_cat_handover(adapter *ad) {
    for (auto *d : ddci_devices) {
        if (!d || !d->enabled)
            continue;
        std::lock_guard<SMutex> lock(d->mutex);
        if (!d->has_cat_owner || d->cat_owner != ad->id)
            continue;
        for (int pid : {1, 20}) {
            auto it = get_pid_mapping(d, ad->id, pid);
            if (it != d->mapping.end() && !subscribe_source_pid(d, it->second))
                ad->cat_handover_pending = true;
        }
    }
    // Install the filter before the first packet on the new owner.
    if (ad->cat_users > 0)
        update_cat_filter(ad);
}

int del_pmt_mapping_table(ddci_device_t *d, int ad, int pmt) {
    std::vector<int> to_del;
    for (const auto &u : d->mapping) {
        ddci_mapping_table_t *m = (ddci_mapping_table_t *)&u.second;
        // EMM pids belong to the adapter, not to slot 0's PMT
        if (m->ad == ad && d->emm_pids.count(MAKE_KEY(ad, m->pid)) == 0) {
            m->pmt.erase(pmt);

            if (m->pmt.size() > 0)
                continue;

            to_del.push_back(m->pid);
            release_mapping_entry(d, ad, pmt, m);
        }
    }

    for (int pid : to_del)
        d->mapping.erase(MAKE_KEY(ad, pid));

    drop_orphan_emm(d, ad);
    if (d->has_cat_owner && d->cat_owner == ad && !has_pid_mapping(d, ad, 1)) {
        d->has_cat_owner = false;
        d->cat_processed = 0;
        if (promote_cat_owner(d, ad, pmt) < 0)
            reset_cat_owner(d);
    }
    return 0;
}

// Unmap this PMT's pids that the update dropped; shared entries stay
// until their last user is gone. Call with d->mutex held.
static size_t unmap_removed_pids(ddci_device_t *d, int ad, SPMT *pmt) {
    auto still_needed = [d, pmt, ad](int pid) {
        if (pid == pmt->pid || ddci_is_table_pid(pid))
            return true;
        if (d->emm_pids.count(MAKE_KEY(ad, pid)) > 0)
            return true;
        for (const auto &sp : pmt->stream_pids)
            if (sp.pid == pid)
                return true;
        for (int i = 0; i < pmt->caids; i++)
            if (pmt->ca[i]->pid == pid)
                return true;
        return false;
    };
    std::vector<int> to_del;
    for (const auto &u : d->mapping) {
        ddci_mapping_table_t *m = (ddci_mapping_table_t *)&u.second;
        if (m->ad != ad || m->pmt.count(pmt->id) == 0)
            continue;
        if (still_needed(m->pid))
            continue;
        m->pmt.erase(pmt->id);
        if (!m->pmt.empty())
            continue;
        to_del.push_back(m->pid);
        release_mapping_entry(d, ad, pmt->id, m);
    }
    for (int pid : to_del)
        d->mapping.erase(MAKE_KEY(ad, pid));
    return to_del.size();
}

int ddci_init_dev(adapter *) { return TABLES_RESULT_OK; }

int ddci_close_dev(adapter *ad) {
    if (ad->fe_sock > 0)
        sockets_del(ad->fe_sock);
    ad->fe_sock = -1;
    return TABLES_RESULT_OK;
}
SCA_op ddci;
#ifndef DISABLE_LINUXDVB
static void ddci_enigma_route_pvr(ddci_device_t *d);
static void ddci_enigma_unpause_playpump(adapter *ad);
static void ddci_enigma_prime_playpump(adapter *ad, ddci_device_t *d);
#endif

// Shared close stub: joining here runs under ad->mutex, so a
// reopen can never see a thread left over from close (F1/F3).
int ddci_close_adapter(adapter *ad) {
    if (!ad)
        return 0;
    ddci_device_t *d = ddci_devices[ad->id];
    if (d && d->loopback) {
        ddci_push_stop(d);
        d->slot_claimed.store(false);
    }
    return 0;
}

extern SMutex ca_mask_mutex;

// Skip initializing DDCIs: their CAM has not confirmed its CA list yet,
// so they only force a retry when no ready DDCI matched.
int create_channel_for_pmt(Sddci_channel *c, SPMT *pmt) {
    int i, saw_initializing = 0;
    ddci_device_t *d;
    memset(c, 0, sizeof(*c));
    for (i = 0; i < MAX_ADAPTERS; i++)
        if ((d = get_ddci(i))) {
            int j;

            // DDCI exists but not yet initialized
            if (is_ca_initializing(i)) {
                saw_initializing = 1;
                continue;
            }

            // add_caid_mask writes ad_info under ca_mask_mutex: read
            // it under the same lock so count/caid/mask stay together.
            std::lock_guard<SMutex> lock(ca_mask_mutex);
            for (j = 0; j < ca[dvbca_id].ad_info[i].caids; j++)
                if (match_caid(pmt, ca[dvbca_id].ad_info[i].caid[j],
                               ca[dvbca_id].ad_info[i].mask[j])) {
                    LOG("DDCI %d CAID %04X and mask %04X matched PMT %d", i,
                        ca[dvbca_id].ad_info[i].caid[j],
                        ca[dvbca_id].ad_info[i].mask[j], pmt->id);
                    c->ddci[c->ddcis++].ddci = static_cast<uint8_t>(i);
                    c->sid = pmt->sid;
                    safe_strncpy(c->name, pmt->name);
                }
        }
    if (c->ddcis == 0 && saw_initializing)
        return TABLES_RESULT_ERROR_RETRY;
    return 0;
}

// Picks the ready DDCI running the fewest channels, the first on a tie.
// Retries while candidates are full or initializing; NORETRY if none usable.
int find_ddci_for_pmt(Sddci_channel *c, SPMT *pmt) {
    int ddid = -100; // -100 means we didn't find a suitable device
    int saw_full = 0, saw_initializing = 0, best_channels = 0;

    int i = 0;
    for (i = 0; i < c->ddcis; i++) {
        int candidate = c->ddci[i].ddci;
        ddci_device_t *d = get_ddci(candidate);
        if (!d) {
            LOG("%s: DDCI %d not enabled, skipping", __FUNCTION__, candidate);
            continue;
        }

        if (d->channels >= d->max_channels) {
            LOG("%s: DDCI %d cannot be used for PMT %d, pid %d, sid, %d (used "
                "channels "
                "%d max %d), skipping",
                __FUNCTION__, candidate, pmt->id, pmt->pid, pmt->sid,
                d ? d->channels : -1, d ? d->max_channels : -1);
            saw_full = 1;
            continue;
        }

        // An initializing CAM runs no channels: it would always win
        if (is_ca_initializing(candidate)) {
            LOG("%s: DDCI %d is initializing, skipping", __FUNCTION__,
                candidate);
            saw_initializing = 1;
            continue;
        }

        // Least used CAM first (#1216); ties keep the configured order
        if (ddid == -100 || d->channels < best_channels) {
            ddid = candidate;
            best_channels = d->channels;
        }
    }

    if (ddid == -100) {
        if (saw_initializing) {
            LOG("%s: DDCI for PMT %d (sid %d) is initializing, retrying",
                __FUNCTION__, pmt->id, pmt->sid);
            return -TABLES_RESULT_ERROR_RETRY;
        }
        // Full candidates free up later: retry instead of disabling the PMT.
        if (saw_full) {
            LOG("%s: all DDCIs full for PMT %d (sid %d), retrying",
                __FUNCTION__, pmt->id, pmt->sid);
            return -TABLES_RESULT_ERROR_RETRY;
        }
        // Distinguish between otherwise not found and deliberately not assigned
        if (c->ddcis == 0) {
            LOG("%s: no suitable DDCI found for PMT %d (sid %d): not mapped to "
                "any DDCI "
                "device in ddci.conf",
                __FUNCTION__, pmt->id, pmt->sid);
        } else {
            LOG("%s: no suitable DDCI found for PMT %d (sid %d)", __FUNCTION__,
                pmt->id, pmt->sid);
        }

        return -TABLES_RESULT_ERROR_NORETRY;
    }
    LOG("%s: Using DDCI %d, running %d channels", __FUNCTION__, ddid,
        best_channels);
    return ddid;
}

int is_pmt_running(SPMT *pmt) {
    if (pmt->stream_pids.empty())
        return -1;
    return get_pid_mapping_allddci(pmt->adapter, pmt->stream_pids[0].pid);
}

// Find the DDCI channel for this sid, creating it on first use.
// Returns 0 with *channel set, or a TABLES_RESULT_ERROR_* code.
static int get_ddci_channel_for_pmt(SPMT *pmt, Sddci_channel **channel) {
    auto it = channels.find(pmt->sid);
    if (it == channels.end()) {
        Sddci_channel *c = &channels[pmt->sid];
        int result = create_channel_for_pmt(c, pmt);
        if (result) {
            channels.erase(pmt->sid);
            LOG_AND_RETURN(result, "DDCI not ready or busy at the moment: %s",
                           result == TABLES_RESULT_ERROR_NORETRY ? "no retry"
                                                                 : "retry");
        }
        if (c->ddcis == 0) {
            channels.erase(pmt->sid);
            LOG_AND_RETURN(TABLES_RESULT_ERROR_NORETRY,
                           "no suitable DDCI found");
        }
        *channel = c;
    } else {
        *channel = &it->second;
    }
    return TABLES_RESULT_OK;
}

// determine if the pids from this PMT needs to be added to the virtual adapter,
// also adds the PIDs to the translation table
int ddci_process_pmt(adapter *ad, SPMT *pmt, int update) {
    int i, ddid = -1;
    int rv = TABLES_RESULT_ERROR_NORETRY;
    Sddci_channel *channel;
    ddci_device_t *d;

    if ((d = get_ddci(ad->id))) {
        LOG("Skip processing pmt for ddci adapter %d", ad->id);

        return TABLES_RESULT_OK;
    }

    // A PMT update re-sends while registered: reuse its slot even if
    // the first stream pid changed, instead of failing on a full device.
    int registered = find_registered_ddci(pmt->id);
    ddid = registered;
    if (ddid == -1)
        ddid = is_pmt_running(pmt);

    LOG("%s: adapter %d, pmt %d, pid %d, sid %d, ddid %d, update %d, "
        "name: %s",
        __FUNCTION__, ad->id, pmt->id, pmt->pid, pmt->sid, ddid, update,
        pmt->name);

    if (registered == -1) {
        int result = get_ddci_channel_for_pmt(pmt, &channel);
        if (result)
            return result;

        // Determine which DDCI should handle this PMT
        if (ddid == -1)
            ddid = find_ddci_for_pmt(channel, pmt);
        // Negative return values are used to distinguish from valid return
        // values (>= 0)
        if (ddid == -TABLES_RESULT_ERROR_RETRY) {
            // Unlocked candidates may predate a DDCI that became ready
            // since, so drop them and rebuild on the next attempt.
            if (!channel->locked)
                channels.erase(pmt->sid);
            return TABLES_RESULT_ERROR_RETRY;
        } else if (ddid == -TABLES_RESULT_ERROR_NORETRY)
            return TABLES_RESULT_ERROR_NORETRY;
    } else if (is_ca_initializing(ddid)) {
        // Registered re-send during CAM init: retry instead of
        // marking a stale PMT as sent.
        return TABLES_RESULT_ERROR_RETRY;
    }

    d = get_ddci(ddid);
    if (!d) {
        LOG("Could not find ddci device for adapter %d, ddci %d", ad->id, ddid);
        return TABLES_RESULT_ERROR_NORETRY;
    }

    std::unique_lock<SMutex> lock(d->mutex);
    int pos = -1, already_registered = 0;

    for (i = 0; i < d->max_channels; i++)
        if (d->pmt[i].id == pmt->id) {
            pos = i;
            already_registered = 1;
        }

    if (pos == -1) {
        for (i = 0; i < d->max_channels; i++)
            if (d->pmt[i].id == -1) {
                pos = i;
                break;
            }
    }

    if (pos == -1) {
        LOG_AND_RETURN(TABLES_RESULT_ERROR_RETRY,
                       "No free slot found for pmt %d on DDCI %d", pmt->id,
                       d->id);
    }

    d->pmt[pos].id = pmt->id;
    d->pmt[pos].tid = ad->transponder_id;
    // No PCR until a kept stream proves one (null, never the PAT
    // pid); the stream loop below recomputes it every (re-)send.
    d->pmt[pos].pcr_pid = 0x1FFF;
    // A (re-)registered channel emits on the next tick.
    d->pmt[pos].last_pmt = 0;

    // A new service changes both PAT and SDT content, so both bump.
    d->ver = (d->ver + 1) & 0xF;
    d->sdt_ver = (d->sdt_ver + 1) & 0xF;
    // Count only new registrations: pmt_add_caid() re-sends clear ca_mask,
    // and counting re-sends used up max_channels with one real channel.
    if (!already_registered && !d->channels++) {
        // for first PMT set transponder ID
        d->tid = ad->transponder_id;
    }
    // Only a new slot forces PSI; a re-send just bumps the versions above
    if (!already_registered)
        d->psi_changed = true;

    // Count mappings this call creates, for the summary log below.
    int mapped = 0;
    auto count_new = [&](int pid) {
        auto it = get_pid_mapping(d, ad->id, pid);
        if (it == d->mapping.end() || it->second.pmt.count(pmt->id) == 0)
            mapped++;
    };

    if (!d->has_cat_owner) {
        d->has_cat_owner = true;
        d->cat_owner = ad->id;
    }

    // Map mandatory PIDs: PAT and CAT(1) map to ddci 0 (generated); CAT
    // and TDT(20) bind to cat_owner only (no ddpid 21 spill across tuners).
    for (const int pid : DDCI_TABLE_PIDS) {
        if (ddci_is_owner_table_pid(pid) && d->cat_owner != ad->id)
            continue;
        // NIT has no decrypt role: map it only when the source
        // already flows it, unlike CAT/TDT (catalinii 11-06).
        if (pid == 16 && !has_pid_mapping(d, pmt->adapter, pid) &&
            !ddci_pid_client_held(ad->id, pid))
            continue;
        if (!has_pid_mapping(d, pmt->adapter, pid)) {
            LOG("Mapping mandatory PID %d to PMT %d on DDCI %d", pid, pmt->id,
                d->id);
            count_new(pid);

            // We need to process the CAT if this is the first time we see it
            if (pid == 1) {
                d->cat_processed = 0;
            }
        }
        // Join even when mapped: every PMT must own its mandatory
        // pids or the first delete releases them globally.
        add_pid_mapping_table(ad->id, pid, pmt->id, d, 1);
    }

    LOG("found DDCI %d for pmt %d, running channels %d, max_channels %d", ddid,
        pmt->id, d->channels, d->max_channels);

    count_new(pmt->pid);
    add_pid_mapping_table(ad->id, pmt->pid, pmt->id, d, 0);
    set_pid_rewrite(d, ad->id, pmt->pid,
                    0); // do not send the PMT pid to the DDCI device

    for (i = 0; i < pmt->caids; i++) {
        LOGM("DD %d adding ECM pid %d", d->id, pmt->ca[i]->pid);
        count_new(pmt->ca[i]->pid);
        add_pid_mapping_table(ad->id, pmt->ca[i]->pid, pmt->id, d, 1);
    }

    for (const auto &stream_pid : pmt->stream_pids) {
        LOGM("DD %d adding stream pid %d %s", d->id, stream_pid.pid,
             stream_pid.pid == pmt->pcr_pid ? "PCR" : "");

        count_new(stream_pid.pid);
        int ddci_pid =
            add_pid_mapping_table(ad->id, stream_pid.pid, pmt->id, d, 0);
        // map the PCR pid as well, unless dropped (0 stays null)
        if (stream_pid.pid == pmt->pcr_pid && ddci_pid > 0) {
            d->pmt[pos].pcr_pid = ddci_pid;
        }
    }

    // Unmap pids the new PMT dropped (also self-heals stale entries
    // a reused PMT id could inherit), stopping flow to the CAM.
    size_t unmapped = unmap_removed_pids(d, ad->id, pmt);

    LOG("DDCI %d: PMT %d %s on slot %d (+%d -%zu pids), keeping ddci pids",
        d->id, pmt->id, update ? "update" : "add", pos, mapped, unmapped);

    lock.unlock();
    // update_pids stops PMTs via dvbca_del_pmt, taking ca_dev_lock;
    // send_capmt nests this mutex under it, so release ours first.
    update_pids(ad->id);
    // Settle this device's own pid adds/deletes too (loopback
    // TAPs live on the DDCI adapter).
    update_pids(ddid);
#ifndef DISABLE_LINUXDVB
    if (d->loopback && !already_registered && d->channels == 1)
        ddci_enigma_unpause_playpump(get_adapter_nw(ddid));
#endif
    rv = TABLES_RESULT_OK;
    // Dump unlocked: it locks each device itself, and holding D
    // across it would nest D->D against a concurrent dump.
    dump_mapping_table();

    return rv;
}

// if the PMT is used by the adapter, the pids will be removed from the
// translation table
int ddci_del_pmt(adapter *ad, SPMT *spmt) {
    int i, pmt = spmt->id;

    if (get_ddci(ad->id)) {
        LOG("Skip deleting pmt for ddci adapter %d", ad->id);
        return 0;
    }

    int map_ddci_pid = -1;
    int map_ddci = get_pid_mapping_allddci(ad->id, spmt->pid, &map_ddci_pid);
    ddci_device_t *d = get_ddci(map_ddci);
    if (!d) {
        dump_mapping_table();
        LOG("%s: pid mapping for adapter %d, pmt %d and pid %d not found",
            __FUNCTION__, ad->id, spmt->id, spmt->pid);
        // No mapping: still sweep every device for a slot this PMT holds,
        // otherwise the slot and channel count leak.
        for (i = 0; i < MAX_ADAPTERS; i++) {
            ddci_device_t *sd = get_ddci(i);
            if (!sd)
                continue;
            int found = 0;
            {
                std::lock_guard<SMutex> slock(sd->mutex);
                for (int j = 0; j < sd->max_channels; j++)
                    if (sd->pmt[j].id == pmt) {
                        sd->pmt[j].id = -1;
                        if (sd->channels > 0)
                            sd->channels--;
                        // Same as the mapped path: new PAT/SDT, sent at once
                        sd->ver = (sd->ver + 1) & 0xF;
                        sd->sdt_ver = (sd->sdt_ver + 1) & 0xF;
                        sd->psi_changed = true;
                        found = 1;
                    }
            }
            // update_pids can take ca_dev_lock via dvbca_del_pmt,
            // the reverse of send_capmt's nesting: run it unlocked.
            if (found && opts.enigma)
                update_pids(i);
        }
        return 0;
    }
    int did = d->id;
    std::unique_lock<SMutex> lock(d->mutex);
    // A removed service changes both PAT and SDT content, so both bump.
    d->ver = (d->ver + 1) & 0xF;
    d->sdt_ver = (d->sdt_ver + 1) & 0xF;

    // Decrement only if this PMT actually held a slot, symmetric with
    // ddci_process_pmt()
    int was_registered = 0;
    for (i = 0; i < d->max_channels; i++)
        if (d->pmt[i].id == pmt) {
            d->pmt[i].id = -1;
            was_registered = 1;
        }
    if (was_registered && d->channels > 0)
        d->channels--;
    if (was_registered)
        d->psi_changed = true;
    LOG("%s: deleting pmt id %d, sid %d (%X), pid %d, ddci %d, name %s, "
        "held a slot %d, running channels %d",
        __FUNCTION__, spmt->id, spmt->sid, spmt->sid, map_ddci_pid, map_ddci,
        spmt->name, was_registered, d->channels);

    del_pmt_mapping_table(d, ad->id, pmt);
    // update_pids dispatches to ca ops taking ca_dev_lock: holding
    // d->mutex across it would ABBA, so it stays unlocked (surfcu-5).
    lock.unlock();
    update_pids(did);
    // Dump unlocked (same D->D nesting as the add path).
    dump_mapping_table();
    return 0;
}
void set_pid_ts(unsigned char *b, int pid) {
    pid &= 0x1FFF;
    b[1] &= 0xE0;
    b[1] |= static_cast<uint8_t>((pid >> 8) & 0x1F);
    b[2] = static_cast<uint8_t>(pid & 0xFF);
}

int ddci_create_pat(ddci_device_t *d, uint8_t *b) {
    int len = 0;
    int i;
    SPMT *pmt;
    b[0] = 0;
    b[1] = 0;
    b[2] = 0xb0;
    b[3] = 0; // len
    copy16(b, 4, d->tid);
    b[6] = static_cast<uint8_t>(0xC1 | (d->ver << 1));
    b[7] = b[8] = 0;
    // Channel ID 0
    b[9] = b[10] = 0;
    // PID 16
    b[11] = 0x00;
    b[12] = 0x10;
    len = 13;
    for (i = 0; i < d->max_channels; i++)
        if ((pmt = get_pmt(d->pmt[i].id))) {
            auto it = get_pid_mapping(d, pmt->adapter, pmt->pid);
            if (it == d->mapping.end()) {
                LOG("adapter %d pid %d not found in the mapping table",
                    pmt->adapter, pmt->pid);
                continue;
            }

            copy16(b, len, pmt->sid);
            copy16(b, len + 2, 0xE000 | it->second.ddci_pid);
            len += 4;
        }
    int len1 = len;
    len += 4;
    b[2] |= static_cast<uint8_t>(len1 >> 8);
    b[3] |= static_cast<uint8_t>(len1 & 0xFF);
    uint32_t crc = crc_32(b + 1, len1 - 1);
    copy32(b, len1, crc);
    LOGM("%s: transponder %d version %d, len %d", __FUNCTION__, d->tid, d->ver,
         len1);
    char buf[500];
    sprintf(buf, "PAT Created CRC %08X: ", crc);
    hexdump((const char *)buf, b + 1, len1 - 1);
    return len;
}

// Write a DVB string (UTF-8 + 0x15 prefix, see dvb_get_string);
// returns the bytes written, 1 when empty.
static size_t dvb_put_string(uint8_t *b, const char *s) {
    size_t len = strlen(s);
    if (!len) {
        *b = 0;
        return 1;
    }
    *b++ = static_cast<uint8_t>(len + 1);
    *b++ = 0x15;
    memcpy(b, s, len);
    return len + 2;
}

int ddci_create_sdt(ddci_device_t *d, uint8_t *sdt) {
    uint8_t *b = sdt;

    *b++ = 0x00;
    // Payload
    uint8_t *payload_start = b;
    *b++ = 0x42; // table_id, current transport stream
    // section_syntax_indicator, reserved_future_use, reserved, section_length
    *b++ = 0xF0; // 11110000
    *b++ = 0x00; // 00000000
    uint8_t *section_start = b;
    // tsid/onid come from the first service with real SDT data; on
    // multi-transponder DDCI the others share these ids.
    int i, tsid = 1, onid = 0, data_mask = 0, have_ids = 0;
    SPMT *pmt;
    for (i = 0; i < d->max_channels; i++)
        if ((pmt = get_pmt(d->pmt[i].id)) && pmt->has_sdt) {
            data_mask |= 1 << i;
            if (!have_ids) {
                tsid = pmt->sdt_tsid;
                onid = pmt->sdt_onid;
                have_ids = 1;
            }
        }
    // SDT data arrives after registration: bump the version when new
    // services gain data, or the CAM keeps its cached minimal section.
    if (data_mask != d->sdt_data_mask) {
        d->sdt_data_mask = data_mask;
        d->sdt_ver = (d->sdt_ver + 1) & 0xF;
    }
    copy16(b, 0, tsid);
    b += 2;
    // reserved, version_number, current_next_indicator
    *b++ = static_cast<uint8_t>(0xC1 | (d->sdt_ver << 1));
    // section_number, last_section_number
    copy16(b, 0, 0);
    b += 2;
    // original_network_id, reserved_future_use
    copy16(b, 0, onid);
    b += 2;
    // reserved_future_use
    *b++ = 0x00;
    // describe each service
    for (i = 0; i < d->max_channels; i++) {
        if ((pmt = get_pmt(d->pmt[i].id))) {
            LOGM("Adding PMT %d to SDT, sid %d", d->pmt[i].id, pmt->sid);
            if (!has_pid_mapping(d, pmt->adapter, pmt->pid)) {
                LOG("adapter %d pid %d not found in the mapping table",
                    pmt->adapter, pmt->pid);
                continue;
            }

            // service_id
            copy16(b, 0, pmt->sid);
            b += 2;
            // reserved_future_use, EIT_schedule_flag,
            // EIT_present_following_flag
            *b++ = static_cast<uint8_t>(
                pmt->has_sdt ? ((pmt->sdt_eit_schedule.load() << 1) |
                                pmt->sdt_eit_pf.load())
                             : 0x00);
            // running_status, free_CA_mode, descriptors_length
            uint8_t r = static_cast<uint8_t>(
                (pmt->has_sdt ? pmt->sdt_running_status.load() : 4) << 5);
            r |= static_cast<uint8_t>(
                (pmt->has_sdt ? pmt->sdt_ca_mode.load() : 1) << 4);
            *b++ = r;
            uint8_t *dlen = b++;
            if (pmt->has_sdt) {
                // service_descriptor
                *b++ = 0x48;
                uint8_t *sdlen = b++;
                *b++ = pmt->sdt_service_type;
                b += dvb_put_string(b, pmt->provider);
                b += dvb_put_string(b, pmt->name);
                *sdlen = static_cast<uint8_t>(b - sdlen - 1);
            }
            *dlen = static_cast<uint8_t>(b - dlen - 1);
        }
    }
    // calculate section_length (12 bits, descriptors can push it past 255)
    ptrdiff_t section_length = b - section_start + 4;
    *(section_start - 2) |= static_cast<uint8_t>((section_length >> 8) & 0x0F);
    *(section_start - 1) = static_cast<uint8_t>(section_length & 0xFF);
    // checksum
    uint32_t crc = crc_32(payload_start, b - payload_start);
    copy32(b, 0, crc);
    b += 4;

    return static_cast<int>(b - sdt);
}

uint16_t YMDtoMJD(int Y, int M, int D) {
    int L = (M < 3) ? 1 : 0;
    return static_cast<uint16_t>(14956 + D + (int)((Y - L) * 365.25) +
                                 (int)((M + 1 + L * 12) * 30.6001));
}

static constexpr uint8_t to_bcd(int v) {
    return static_cast<uint8_t>(((v / 10) << 4) | (v % 10));
}

// Based on vdr implementation provided by Klaus Schmidinger
int ddci_create_eit_at(int sid, uint8_t *eit, int version, time_t now) {
    // EN 300 468 §5.2.4: start_time is UTC MJD + 4-bit BCD HHMMSS.
    struct tm tm_r;
    time_t t = now - 3600;
    struct tm *tm = gmtime_r(&t, &tm_r);
    if (!tm)
        return 0;
    uint16_t MJD = YMDtoMJD(tm->tm_year, tm->tm_mon + 1, tm->tm_mday);

    uint8_t *p = eit;

    *p++ = 0x00; // pointer field (payload unit start indicator is set)
    // payload:
    uint8_t *PayloadStart = p;
    *p++ = 0x4E; // TID present/following event on this transponder
    // section_syntax_indicator, reserved_future_use, reserved, section_length
    *p++ = 0xF0; // 11110000
    *p++ = 0x00; // 00000000
    uint8_t *SectionStart = p;
    // service_id
    copy16(p, 0, sid);
    p += 2;
    *p++ = static_cast<uint8_t>(0xC1 | ((version & 0x0F) << 1));
    *p++ = 0x00;       // section number
    *p++ = 0x00;       // last section number
    *p++ = 0x00;       // transport stream id
    *p++ = 0x00;       // ...
    *p++ = 0x00;       // original network id
    *p++ = 0x00;       // ...
    *p++ = 0x00;       // segment last section number
    *p++ = 0x4E;       // last table id
    *p++ = 0x00;       // event id
    *p++ = 0x01;       // ...
    copy16(p, 0, MJD); // start time (UTC)
    p += 2;
    *p++ = to_bcd(tm->tm_hour);
    *p++ = to_bcd(tm->tm_min);
    *p++ = to_bcd(tm->tm_sec);
    *p++ = 0x24;        // duration (one day, should cover everything)
    *p++ = 0x00;        // ...
    *p++ = 0x00;        // ...
    uint8_t r = 4 << 5; // running_status = 4
    r ^= 1 << 4;        // free_CA_mode = 1
    *p++ = r;
    *p++ = 0x00; // descriptors_length
    uint8_t *DescriptorsStart = p;
    *p++ = 0x55; // parental descriptor tag
    *p++ = 0x04; // descriptor length
    *p++ = '9';  // country code "902" ("All countries") -> EN 300 468 / 6.2.28;
                 // www.dvbservices.com/country_codes/index.php
    *p++ = '0';
    *p++ = '2';
    *p++ = 0; // ParentalRating
    // fill in lengths:
    *(SectionStart - 1) =
        static_cast<uint8_t>(p - SectionStart + 4); // +4 = length of CRC
    *(DescriptorsStart - 1) = static_cast<uint8_t>(p - DescriptorsStart);
    // checksum
    uint32_t crc = crc_32(PayloadStart, p - PayloadStart);
    copy32(p, 0, crc);
    p += 4;

    return static_cast<int>(p - eit);
}

int ddci_create_eit(int sid, uint8_t *eit, int version) {
    return ddci_create_eit_at(sid, eit, version, time(NULL));
}

int safe_get_pid_mapping(ddci_device_t *d, int aid, int pid) {
    auto it = get_pid_mapping(d, aid, pid);
    if (it != d->mapping.end()) {
        return it->second.ddci_pid;
    }
    return pid;
}

// CA descriptor whose ECM drops at the push: advertising it would
// point the CAM at a generated table's pid.
static bool ddci_is_dropped_ecm(ddci_device_t *d, int aid,
                                const descriptor_t &desc) {
    if (!desc.is_ca_descriptor() || desc.len < 4 || desc.data.size() < 4)
        return false;
    int raw = ((desc.data[2] & 0x1F) << 8) | desc.data[3];
    return safe_get_pid_mapping(d, aid, raw) == 0;
}

int ddci_create_pmt(ddci_device_t *d, SPMT *pmt, uint8_t *new_pmt, int pmt_size,
                    ddci_pmt_t *dp) {
    int pid = pmt->pid, pi_len = 0, i;
    uint8_t *b = new_pmt, *start_pmt, *start_pi_len;
    memset(new_pmt, 0, static_cast<size_t>(pmt_size));

    *b++ = 0;
    *b++ = 0x02;
    *b++ = 0; // len
    *b++ = 0;
    start_pmt = b;
    copy16(b, 0, pmt->sid);
    b += 2;
    *b++ = static_cast<uint8_t>(0xC1 | ((dp->ver & 0x1F) << 1));
    *b++ = 0; // section number
    *b++ = 0; // last section number
    *b++ = static_cast<uint8_t>(0xE0 | ((dp->pcr_pid >> 8) & 0xFF)); // PCR PID
    *b++ = static_cast<uint8_t>(dp->pcr_pid & 0xFF);                 // PCR PID

    start_pi_len = b;

    *b++ = 0; // PI LEN
    *b++ = 0;

    LOGM("%s: PMT %d AD %d, pid: %04X (%d), ver %d, sid %04X (%d) %s %s",
         __FUNCTION__, pmt->id, pmt->adapter, pid, pid, dp->ver, pmt->sid,
         pmt->sid, pmt->name[0] ? "channel:" : "", pmt->name);

    // Add CA IDs and CA Pids
    for (i = 0; i < pmt->caids; i++) {
        int ecm_pid = safe_get_pid_mapping(d, pmt->adapter, pmt->ca[i]->pid);
        // Dropped ECM (generated-PSI pid): the CAM gets no stream.
        if (ecm_pid == 0)
            continue;
        int private_data_len =
            static_cast<int>(pmt->ca[i]->private_data.size());
        if (b - new_pmt + 10 + private_data_len > pmt_size) {
            LOG("%s: truncating PMT %d program CA list, buffer full",
                __FUNCTION__, pmt->id);
            break;
        }
        *b++ = 0x09;
        *b++ = static_cast<uint8_t>(0x04 + private_data_len);
        copy16(b, 0, pmt->ca[i]->id);
        copy16(b, 2, ecm_pid);
        std::copy_n(pmt->ca[i]->private_data.data(), private_data_len, b + 4);
        pi_len += 6 + private_data_len;
        b += 4 + private_data_len;
        LOGM("%s: pmt %d added caid %04X, pid %04X", __FUNCTION__, pmt->id,
             pmt->ca[i]->id, pmt->ca[i]->pid);
    }
    copy16(start_pi_len, 0, pi_len);

    // Add Stream pids
    // Add CA IDs and CA Pids
    for (const auto &stream_pid : pmt->stream_pids) {
        if (get_ca_multiple_pmt(d->id)) {
            // Do not map any pids that are not requested by the client
            SPid *p = find_pid(pmt->adapter, stream_pid.pid);
            if (!p) {
                p = find_pid(pmt->adapter, 8192); // all pids are requested
            }
            if (!p || p->sid.empty()) {
                LOGM("%s: adapter %d pid %d not requested by the client",
                     __FUNCTION__, pmt->adapter, stream_pid.pid);
                continue;
            }
        }

        int ddci_stream = safe_get_pid_mapping(d, pmt->adapter, stream_pid.pid);
        // Dropped at the push (generated-PSI pid): never advertise
        // a device table's pid as a descrambled stream.
        if (ddci_stream == 0)
            continue;

        // ES info length, sans dropped-ECM CA descriptors
        int es_info_len = 0;
        for (const auto &desc : stream_pid.descriptors) {
            if (!ddci_is_dropped_ecm(d, pmt->adapter, desc))
                es_info_len += desc.len + 2;
        }
        if (b - new_pmt + 9 + es_info_len > pmt_size) {
            LOG("%s: truncating PMT %d stream list, buffer full", __FUNCTION__,
                pmt->id);
            break;
        }

        // Stream type + PID
        *b = stream_pid.type;
        copy16(b, 1, ddci_stream);
        b += 3;

        copy16(b, 0, es_info_len);
        b += 2;

        // Descriptors, remapping the ECM pid of CA descriptors
        for (const auto &desc : stream_pid.descriptors) {
            if (ddci_is_dropped_ecm(d, pmt->adapter, desc))
                continue;
            *b++ = desc.type;
            *b++ = desc.len;
            if (desc.is_ca_descriptor() && desc.len >= 4 &&
                desc.data.size() >= 4) {
                int raw = ((desc.data[2] & 0x1F) << 8) | desc.data[3];
                int mapped = safe_get_pid_mapping(d, pmt->adapter, raw);
                b[0] = desc.data[0];
                b[1] = desc.data[1];
                b[2] = (desc.data[2] & 0xE0) | ((mapped >> 8) & 0x1F);
                b[3] = static_cast<uint8_t>(mapped & 0xFF);
                memcpy(b + 4, desc.data.data() + 4, desc.len - 4);
            } else {
                memcpy(b, desc.data.data(), desc.len);
            }
            b += desc.len;
        }

        LOGM("%s: pmt %d added pid %04X, type %02X, es_len %d", __FUNCTION__,
             pmt->id, stream_pid.pid, stream_pid.type, es_info_len);
    }
    // set the length (b + 4 bytes from crc), long section
    copy16(start_pmt, -2, 0xB000 | (4 + b - start_pmt));

    uint32_t crc = crc_32(new_pmt + 1, b - new_pmt - 1);

    // Check if PMT has changed because the user may have added or removed pids
    if (dp->crc != crc) {
        LOGM("%s: PMT %d content changed, bumping ver %d -> %d", __FUNCTION__,
             pmt->id, dp->ver, (dp->ver + 1) & 0xF);
        dp->ver = (dp->ver + 1) & 0xF;
        start_pmt[2] = static_cast<uint8_t>(0xC1 | ((dp->ver & 0x1F) << 1));
        crc = crc_32(new_pmt + 1, b - new_pmt - 1);
    }
    dp->crc = crc;
    copy32(b, 0, crc);
    b += 4;
    return static_cast<int>(b - new_pmt);
}

// Copy the service name to the CI-side PMT, found by sid. The name is only
// known once the transponder SDT is parsed, so it is refreshed on every tick.
static void ddci_update_pmt_name(ddci_device_t *d, SPMT *pmt) {
    if (!pmt->name[0])
        return;

    SPMT *dpmt = get_all_pmt_for_sid(d->id, pmt->sid);
    if (!dpmt || dpmt == pmt || !strcmp(dpmt->name, pmt->name))
        return;

    LOG("DD %d: naming PMT %d (sid %d) %s", d->id, dpmt->id, dpmt->sid,
        pmt->name);
    safe_strncpy(dpmt->name, pmt->name);
    safe_strncpy(dpmt->provider, pmt->provider);
}

// PMT create/update/del all run on the owner adapter's thread,
// so this tick emits only the processed adapter's channels.
int ddci_add_psi(ddci_device_t *d, uint8_t *dst, int len, adapter *ad) {
    unsigned char psi[1500];
    int64_t ctime = getTick();
    int i, pos = 0;
    int psi_len;

    // A channel change sends PAT/SDT now; a new channel's PMT is due already.
    // Flag and timers only clear once the table was actually written.
    bool now = d->psi_changed;
    bool pat_sent = false, sdt_sent = false;
    int n;

    // Add PAT
    if (now || ctime - d->last_pat > 500) {
        psi_len = ddci_create_pat(d, psi);
        n = buffer_to_ts(dst + pos, len - pos, psi, psi_len, &d->pat_cc, 0);
        if (n > 0) {
            pos += n;
            d->last_pat = ctime;
            pat_sent = true;
        }
    }

    // Add SDT
    if (now || ctime - d->last_sdt > 500) {
        psi_len = ddci_create_sdt(d, psi);
        n = buffer_to_ts(dst + pos, len - pos, psi, psi_len, &d->sdt_cc, 17);
        if (n > 0) {
            pos += n;
            d->last_sdt = ctime;
            sdt_sent = true;
        }
    }
    if (now && pat_sent && sdt_sent)
        d->psi_changed = false;

    // Add the generated CAT once the owner's CAT was processed.
    if (d->cat_processed && !d->disable_cat &&
        (d->cat_changed || ctime - d->last_cat > 500)) {
        psi_len = ddci_create_cat(d, psi);
        n = buffer_to_ts(dst + pos, len - pos, psi, psi_len, &d->cat_cc, 1);
        if (n > 0) {
            pos += n;
            d->last_cat = ctime;
            d->cat_changed = false;
        }
    }

    // Add PMTs, each channel on its own 100 ms clock and only on
    // its owner adapter's tick (same-thread read, needs no lock).
    SPMT *pmt;
    for (i = 0; i < d->max_channels; i++) {
        if (ctime - d->pmt[i].last_pmt <= 100)
            continue;
        // Foreign channels wait for their own adapter's tick.
        if ((pmt = get_pmt(d->pmt[i].id)) && pmt->adapter == ad->id) {
            ddci_update_pmt_name(d, pmt);
            psi_len = ddci_create_pmt(d, pmt, psi, sizeof(psi), d->pmt + i);
            auto it = get_pid_mapping(d, pmt->adapter, pmt->pid);
            if (it != d->mapping.end()) {
                // Guard like PAT/SDT: a -1 would shift every
                // later byte off the 188B frame, permanently.
                n = buffer_to_ts(dst + pos, len - pos, psi, psi_len,
                                 &d->pmt[i].cc, it->second.ddci_pid);
                if (n > 0)
                    pos += n;
            } else
                LOG("%s: could not find PMT %d adapter %d and pid %d to "
                    "mapping table",
                    __FUNCTION__, d->pmt[i].id, pmt->adapter, pmt->pid);

            // Add an EIT table for each channel
            psi_len = ddci_create_eit(pmt->sid, psi, d->pmt[i].ver);
            n = buffer_to_ts(dst + pos, len - pos, psi, psi_len, &d->eit_cc,
                             18);
            if (n > 0)
                pos += n;
            d->pmt[i].last_pmt = ctime;
        }
    }
    return pos;
}

// find a position starting with *ad_pos or at the end of the ad->buf
int push_ts_to_adapter(ddci_device_t *d, adapter *ad, uint16_t *mapping) {
    int i;
    size_t popped = 0;
    for (i = 0; i < ad->lbuf - DVB_FRAME; i += DVB_FRAME) {
        if ((i < ad->rlen) && (PID_FROM_TS(ad->buf + i) != 0x1FFF))
            continue;
        size_t len = fifo_pop_offset(&d->fifo, ad->buf + i, DVB_FRAME,
                                     &d->read_index[ad->id]);
        if (len == 0)
            break;
        popped += len;
        int pid = PID_FROM_TS(ad->buf + i);
        int dpid = mapping[pid];

        // pid is not recognised mapped to this adapter, ignore it
        if (dpid == 0) {
            DEBUGM("Skipping pid %d, ddci_pid %d on adapter %d DDCI %d", pid,
                   dpid, ad->id, d->id);
            set_pid_ts(ad->buf + i, 0x1FFF);
            i -= DVB_FRAME;
            continue;
        }

        set_pid_ts(ad->buf + i, dpid);
        if (i >= ad->rlen)
            ad->rlen = i + DVB_FRAME;
        DEBUGM("DDCI %d pid %d -> AD %d pid %d, pos %d, len %zu, left %jd [ri "
               "%jd]",
               d->id, pid, ad->id, dpid, i / DVB_FRAME, len,
               d->fifo.write_index - d->read_index[ad->id],
               d->read_index[ad->id]);
        dump_packets("DDCI -> AD", ad->buf + i, DVB_FRAME, i);
    }
    DEBUGM(
        "popped %zu bytes from fifo up to index %d, rlen %d, lbuf %d, left in "
        "fifo %jd",
        popped, i, ad->rlen, ad->lbuf,
        d->fifo.write_index - d->read_index[ad->id]);
    return 0;
}

// Push loop: paced ring drain, one TS-aligned quantum per pass
// (up to DDCI_PUSH_CHUNK). Loopback only; hardware writevs inline.
static void ddci_push_loop(int id, int fe) {
    ddci_device_t *d =
        (id >= 0 && id < MAX_ADAPTERS) ? ddci_devices[id] : nullptr;
    if (!d)
        return;
    SFIFO *f = &d->push_backlog;
    // Jitter buffer: prebuffer a reserve, then pace the drain with
    // wall-clock tokens at the measured producer rate (level-aware).
    bool armed = false;
    int64_t tokens = 0, last_ms = getTick(), rate = DDCI_PUSH_RATE_INIT;
    uint64_t seen = 0;
    int64_t rate_at = last_ms, queued_since = -1, empty_since = -1;
    // Short-write tail: wire offset inside an 188B packet; the
    // cut packet's remainder stays in the ring itself.
    size_t wire_off = 0;
    while (!d->push_stop.load() && fe >= 0) {
        int64_t now = getTick();
        size_t level;
        {
            std::lock_guard<std::mutex> lock(d->push_mutex);
            level = fifo_used(f);
        }
        if (level == 0) {
            queued_since = -1;
            // Idle: disarm after DDCI_PUSH_IDLE_MS so the thread
            // stops ticking and sleeps instead.
            if (armed) {
                if (empty_since < 0)
                    empty_since = now;
                else if (now - empty_since > DDCI_PUSH_IDLE_MS) {
                    armed = false;
                    tokens = 0;
                    empty_since = -1;
                }
            }
        } else {
            if (queued_since < 0)
                queued_since = now;
            empty_since = -1;
        }
        // Refill tokens by wall clock at a level-aware rate.
        if (armed && now > last_ms) {
            int64_t eff = rate;
            if (level > DDCI_PUSH_RESERVE * 2)
                eff = rate * 2;
            else if (level > DDCI_PUSH_RESERVE)
                eff = rate * 11 / 10;
            else if (level < DDCI_PUSH_RESERVE / 2)
                eff = rate * 9 / 10;
            tokens += (now - last_ms) * eff / 1000;
            if (tokens > DDCI_PUSH_BURST)
                tokens = DDCI_PUSH_BURST;
        }
        last_ms = now;
        // Retune the drain rate to the producer every window; any
        // produced bytes count, so a radio channel retunes down.
        if (armed && now - rate_at >= DDCI_PUSH_RETUNE_MS) {
            std::lock_guard<std::mutex> lock(d->push_mutex);
            uint64_t produced = f->write_index - seen;
            int64_t measured = static_cast<int64_t>(
                produced * 1000 / static_cast<uint64_t>(now - rate_at));
            seen = f->write_index;
            rate_at = now;
            if (produced > 0)
                rate = std::min<int64_t>(
                    std::max<int64_t>(measured, DDCI_PUSH_RATE_MIN),
                    DDCI_PUSH_RATE_MAX);
        }
        void *comp_base = nullptr, *seg1 = nullptr, *seg2 = nullptr;
        size_t need = 0, head = 0, n1 = 0, n2 = 0, len = 0;
        bool stub_only = false;
        {
            std::unique_lock<std::mutex> lock(d->push_mutex);
            if (!armed && fifo_used(f) == 0)
                d->push_cv.wait(lock, [&] {
                    return d->push_stop.load() || fifo_used(f) > 0;
                });
            else
                d->push_cv.wait_for(
                    lock, std::chrono::milliseconds(DDCI_PUSH_TICK_MS), [&] {
                        return d->push_stop.load() ||
                               (armed && (tokens >= DVB_FRAME ||
                                          (wire_off != 0 &&
                                           fifo_used(f) > 0))) ||
                               (!armed && fifo_used(f) >= DDCI_PUSH_RESERVE);
                    });
            if (d->push_stop.load())
                break;
            if (!armed) {
                // Arm on a full reserve, or after DDCI_PUSH_ARM_MS of
                // queued data so slow streams are not held back.
                if (fifo_used(f) < DDCI_PUSH_RESERVE &&
                    !(fifo_used(f) > 0 && queued_since >= 0 &&
                      now - queued_since > DDCI_PUSH_ARM_MS))
                    continue;
                armed = true;
                tokens = DDCI_PUSH_BURST;
                seen = f->write_index;
                rate_at = last_ms = now;
                rate = DDCI_PUSH_RATE_INIT;
            }
            size_t budget = tokens > 0
                                ? std::min<size_t>(static_cast<size_t>(tokens),
                                                   DDCI_PUSH_CHUNK)
                                : 0;
            budget -= budget % DVB_FRAME;
            size_t used = fifo_used(f);
            // Finish a cut packet first, from the ring head itself.
            need = wire_off ? DVB_FRAME - wire_off : 0;
            if (need > 0) {
                head = fifo_peek(f, &comp_base, std::min(need, used), 0);
                // No full completion ready (dry ring or wrap-split span):
                // emit the stub alone and stay unaligned, never padded.
                stub_only = (head < need);
            }
            if (!stub_only) {
                size_t room = budget > need ? budget - need : 0;
                size_t want = std::min(used - head, room);
                if (want > 0) {
                    n1 = fifo_peek(f, &seg1, want, head);
                    n1 -= n1 % DVB_FRAME;
                    // Ring wrap: the peek stops at the ring end, so a
                    // second span picks up the packets past the wrap.
                    if (n1 < want && head + n1 < used) {
                        n2 = fifo_peek(f, &seg2, want - n1, head + n1);
                        n2 -= n2 % DVB_FRAME;
                    }
                }
                // No null top-up: the quantum carries ring bytes
                // only, the pump may run dry between quanta.
                len = need + n1 + n2;
            } else {
                len = head;
            }
            if (len == 0)
                continue;
        }
        std::array<iovec, 3> iov;
        size_t iovcnt = 0;
        size_t ring_total = 0;
        if (need > 0) {
            iov[iovcnt].iov_base = comp_base;
            iov[iovcnt].iov_len = head;
            iovcnt++;
            ring_total += head;
        }
        if (!stub_only) {
            if (n1) {
                iov[iovcnt].iov_base = seg1;
                iov[iovcnt].iov_len = n1;
                iovcnt++;
                ring_total += n1;
            }
            if (n2) {
                iov[iovcnt].iov_base = seg2;
                iov[iovcnt].iov_len = n2;
                iovcnt++;
                ring_total += n2;
            }
        }
        ssize_t w = writev(fe, iov.data(), static_cast<int>(iovcnt));
        if (w > 0) {
            d->last_push_write.store(getTick(), std::memory_order_relaxed);
            // Deduct what left the fd: EAGAIN/EINTR/short writes keep
            // their tokens instead of pacing below the measured rate.
            tokens -= w;
            // Only ring bytes went out; skipping by raw w would eat
            // unwritten bytes and break the grid.
            size_t from_ring =
                std::min(static_cast<size_t>(w), ring_total);
            if (from_ring) {
                std::lock_guard<std::mutex> lock(d->push_mutex);
                fifo_skip_bytes(f, from_ring);
            }
            // A cut packet ends mid-grid: remember it so the next
            // quantum finishes it before any fresh packet starts.
            wire_off = (wire_off + static_cast<size_t>(w)) % DVB_FRAME;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            size_t queued;
            {
                std::lock_guard<std::mutex> lock(d->push_mutex);
                queued = fifo_used(f);
            }
            if (!d->push_stop.load() && !(w < 0 && errno == EBADF))
                LOG("DDCI %d: push write %s (%zu queued)", d->id,
                    w == 0 ? "zero" : strerror(errno), queued);
            break;
        }
    }
    d->push_running.store(false);
    DEBUGM("DDCI %d: push loop exited", d->id);
}

// Starts the push thread once; the queue feeds it.
void ddci_push_start(ddci_device_t *d) {
    if (!d || d->push_running.exchange(true))
        return;
    // Reap a previous incarnation that exited on its own, so the
    // move-assign below never hits a joinable thread (terminate).
    if (d->push_thread.joinable())
        d->push_thread.join();
    // Load fe before spawn: the loop never touches ad or its
    // mutex (the adapter may die before the join lands).
    int fe = -1;
    if (adapter *ad = get_adapter_nw(d->id)) {
        std::lock_guard<SMutex> alock(ad->mutex);
        fe = ad->fe;
    }
    if (fe < 0) {
        // No fd (close raced open): stay stopped, the stall
        // kick restarts once traffic resumes.
        d->push_running.store(false);
        return;
    }
    d->push_stop.store(false);
    d->last_push_write.store(getTick(), std::memory_order_relaxed);
    d->push_thread = std::thread(ddci_push_loop, d->id, fe);
}

// Stops the push thread, then closes its fd: join first, so a
// recycled fd number never meets a racing writer (surfcu-4).
static void ddci_push_join(ddci_device_t *d, adapter *ad) {
    // Never started (hardware DDCI owns no thread): leave its fd alone.
    if (!d->push_thread.joinable())
        return;
    {
        std::lock_guard<std::mutex> lock(d->push_mutex);
        d->push_stop.store(true);
    }
    d->push_cv.notify_one();
    // Joinable unlocked: the loop takes push_mutex only, and the
    // fd is nonblocking (EAGAIN), so the join always lands.
    if (d->push_thread.joinable())
        d->push_thread.join();
    // The writer is dead: closing cannot hand its fd number to
    // a racing write. Blank under ad->mutex like the open path.
    if (ad) {
        std::lock_guard<SMutex> alock(ad->mutex);
        if (ad->fe >= 0) {
            close(ad->fe);
            ad->fe = -1;
        }
    }
}

// Micro-kick: unpause/flush the playpump in place, backlog kept.
void ddci_push_kick(adapter *ad, ddci_device_t *d) {
    if (!ad || !d || !ddci_is_loopback(d->id))
        return;
    // Try-only: queue holds d->mutex while open takes ad->mutex
    // first; blocking here would ABBA against reopen. Retried next tick.
    std::unique_lock<SMutex> lock(ad->mutex, std::try_to_lock);
    if (!lock.owns_lock() || !ad->enabled)
        return;
#ifndef DISABLE_LINUXDVB
    ddci_enigma_route_pvr(d);
    ddci_enigma_unpause_playpump(ad);
#endif
    ddci_push_start(d);
    LOG("kicked push dvr%d fd:%d", ad->fn, ad->fe);
}

// Stops the push thread, shedding the backlog; safe to call twice.
void ddci_push_stop(ddci_device_t *d) {
    if (!d)
        return;
    ddci_push_join(d, get_adapter_nw(d->id));
    // Shed here, not in the loop: the kick joins too but
    // restarts on the same backlog.
    std::lock_guard<std::mutex> lock(d->push_mutex);
    SFIFO *f = &d->push_backlog;
    size_t left = fifo_used(f);
    if (left > 0) {
        LOG("DDCI %d: push stop shedding %zu backlog bytes", d->id, left);
        d->shed_bytes += left;
    }
    fifo_reset(f);
}

// Tune shed, output side: drain the stopped demux and drop
// queued output; the push fifo keeps flowing untouched.
void ddci_output_shed(adapter *ad, ddci_device_t *d) {
    if (!ad || !d)
        return;
    // poll-gated: the demux fd blocks, and the demux is stopped
    // at idle->active, so the drain always terminates.
    size_t drained = 0;
    if (ad->dvr >= 0) {
        uint8_t tmp[188 * 100];
        pollfd pfd = {ad->dvr, POLLIN, 0};
        while (drained < DDCI_SHED_DRAIN_MAX && poll(&pfd, 1, 0) > 0) {
            ssize_t r = read(ad->dvr, tmp, sizeof(tmp));
            if (r <= 0)
                break;
            drained += static_cast<size_t>(r);
        }
    }
    // Reset under A->D; the flag catches batches staged after the
    // zero by a socketworks read racing the shed (surfcu-2).
    size_t left = 0;
    {
        std::lock_guard<SMutex> alock(ad->mutex);
        std::lock_guard<SMutex> dlock(d->mutex);
        left = fifo_used(&d->fifo);
        fifo_reset(&d->fifo);
        // At idle->active no consumer is owed bytes, so every
        // cursor resets alongside the fifo.
        memset(d->read_index, 0, sizeof(d->read_index));
        d->shed_bytes += drained + left;
        ad->rlen = 0;
        ad->drop_buffer = 1;
    }
    if (drained + left > 0)
        LOG("DDCI %d: tune shed %zu demux + %zu fifo bytes", d->id, drained,
            left);
}

// Queues fresh PSI first, then TS; pieces that do not fit are
// dropped and counted, never overwrite queued bytes.
size_t ddci_push_queue(ddci_device_t *d, uint8_t *psi, size_t psi_len,
                       struct iovec *io, int iop) {
    size_t queued = 0, backlog = 0, dropped = 0;
    {
        std::lock_guard<std::mutex> lock(d->push_mutex);
        SFIFO *f = &d->push_backlog;
        if (fifo_used(f) == 0)
            d->last_push_write.store(getTick(), std::memory_order_relaxed);
        // fifo_push is all-or-nothing without force: short
        // returns are full-ring drops, counted, never partial.
        if (psi && psi_len > 0) {
            size_t q = fifo_push(f, psi, psi_len);
            queued += q;
            dropped += psi_len - q;
        }
        for (int k = 0; k < iop; k++) {
            size_t q = fifo_push(f, io[k].iov_base, io[k].iov_len);
            queued += q;
            dropped += io[k].iov_len - q;
        }
        // Report drops as throttled totals, not per event.
        if (dropped > 0) {
            d->push_dropped += dropped;
            int64_t now = getTick();
            if (now - d->push_last_drop_log > 10000) {
                d->push_last_drop_log = now;
                LOG("DDCI %d: push ring full, dropped %jd bytes total", d->id,
                    (intmax_t)d->push_dropped);
            }
        }
        backlog = fifo_used(f);
        d->push_cv.notify_one();
    }
    // Loopback-only watchdog: only the enigma playpump needs
    // priming; hardware DDCI has no latch to re-prime.
    if (d->loopback) {
        int64_t now = getTick();
        int64_t stall =
            now - d->last_push_write.load(std::memory_order_relaxed);
        // Kick only on stalled writes; backlog with a draining
        // writer is healthy buffering (Digi 4K: 365KB), not a wedge.
        if (now - d->last_kick > DDCI_KICK_MIN_MS &&
            stall > DDCI_KICK_STALL_MS) {
            LOG("DDCI %d: kick stall=%jdms backlog=%zuKB", d->id,
                (intmax_t)stall, backlog / 1024);
            d->last_kick = now;
            ddci_push_kick(get_adapter_nw(d->id), d);
        }
    }
    return queued;
}

int ddci_process_ts(adapter *ad, ddci_device_t *d) {
    unsigned char *b;
    adapter *ad2 = get_adapter(d->id);
    int rlen = ad->rlen;
    int bytes = 0, ec = 0;
    int iop = 0, iomax = ad->rlen / 188 + 100;
    int pid, dpid, i;
    std::vector<struct iovec> iov(static_cast<size_t>(iomax));
    struct iovec *io = iov.data();
    unsigned char psi[MAX_CHANNELS_ON_CI * 1500];
    unsigned char null_tail[DVB_FRAME];
    uint16_t ad_dd_pids[8192], dd_ad_pids[8192];

    std::lock_guard<SMutex> lock(d->mutex);
    if (!d->enabled) {
        return 0;
    }

    // step 0 - create ad_dd_pid and dd_ad_pid mapping
    memset(ad_dd_pids, 0, sizeof(ad_dd_pids));
    memset(dd_ad_pids, 0, sizeof(dd_ad_pids));
    for (const auto &[key, m] : d->mapping)
        if (m.ad == ad->id && m.rewrite) {
            ad_dd_pids[m.pid] = static_cast<uint16_t>(m.ddci_pid);
            if (m.ddci_pid != 0)
                dd_ad_pids[m.ddci_pid] = static_cast<uint16_t>(m.pid);
            ec++;
            DEBUGM("Using pid %d in adapter %d as pid %d in DDCI %d", m.pid,
                   ad->id, m.ddci_pid, d->id);
        }

    if (!ad2) {
        return 0;
    }

    if (ec == 0) {
        d->read_index[ad->id] = 0;
        return 0;
    }
    // Reset to write index to prevent reading old data from the FIFO
    if (d->read_index[ad->id] == 0)
        d->read_index[ad->id] = d->fifo.write_index;

    // step 1 - fill the IO with TS packets and change the PID as
    // required by mapping table
    for (i = 0; i < rlen; i += 188) {
        b = ad->buf + i;
        if (b[0] != 0x47)
            continue;
        pid = PID_FROM_TS(b);
        dpid = ad_dd_pids[pid];
        // Unmapped, or generated PSI (PAT, CAT, SDT, EIT): the source drops
        // here, the CAM gets the generated tables (source PIDs mislead it).
        if (dpid == 0)
            continue;

        dump_packets("ddci_process_ts -> DD", b, 188, i);

        set_pid_ts(b, dpid);
        // bundle packets to stay under MAX_IOV
        if (iop - 1 >= 0 &&
            ((uint8_t *)io[iop - 1].iov_base + io[iop - 1].iov_len == b))
            io[iop - 1].iov_len += DVB_FRAME;
        else {
            io[iop].iov_base = b;
            io[iop++].iov_len = DVB_FRAME;
        }
        bytes += 188;
        DEBUGM("pos %d of %d, mapping pid %d to %d, buf pos %d", iop - 1,
               rlen / 188, pid, dpid, i / 188);
    }
    // Loopback queues PSI first for the push thread; hardware
    // writevs straight to the device like before.
    if (iop > 0) {
        int psi_len = ddci_add_psi(d, psi, sizeof(psi) - 1, ad);
        hexdump("PSI -> ", psi, psi_len);
        if (d->loopback) {
            // No null tail: it pads FPGA DMA granularity (#1437),
            // the playpump consumes raw TS like filepush.
            ddci_push_queue(d, psi, (size_t)psi_len, io, iop);
        } else {
            if (psi_len > 0) {
                io[iop].iov_base = psi;
                io[iop].iov_len = static_cast<size_t>(psi_len);
                bytes += psi_len;
                iop++;
            }

            // End every write with a null packet for the 128 byte
            // FPGA read granularity (#1437).
            memset(null_tail, 0xFF, sizeof(null_tail));
            null_tail[0] = 0x47;
            null_tail[1] = 0x1F;
            null_tail[2] = 0xFF;
            null_tail[3] = 0x10;
            io[iop].iov_base = null_tail;
            io[iop].iov_len = DVB_FRAME;
            bytes += DVB_FRAME;
            iop++;

            DEBUGM("writing %d bytes to DDCI device %d, fd %d, sock %d", bytes,
                   d->id, ad2->fe, ad2->fe_sock);
            ssize_t rb = writev(ad2->fe, io, iop);
            if (rb != bytes)
                LOG("%s: write incomplete to DDCI %d,fd %d, wrote %zd out of "
                    "%d "
                    "(iop %d%s), "
                    "errno "
                    "%d: %s",
                    __FUNCTION__, ad2->id, ad2->fe, rb, bytes, iop,
                    iop > 1024 ? " > IOV_MAX" : "", errno, strerror(errno));
        }
    }
    // mark the written TS packets as 8191 (0x1FFF)
    for (i = 0; i < iop; i++) {
        uint32_t j;
        for (j = 0; j < io[i].iov_len; j += 188)
            set_pid_ts((uint8_t *)io[i].iov_base + j, 0x1FFF);
    }

    // move back TS packets from the DDCI out buffer to the adapter buffer
    push_ts_to_adapter(d, ad, dd_ad_pids);
    return 0;
}

int ddci_ts(adapter *ad) {
    int i;

    // do not process the TS for DDCI devices
    if (ddci_devices[ad->id] && ddci_devices[ad->id]->enabled)
        return 0;

    for (i = 0; i < MAX_ADAPTERS; i++)
        if (ddci_devices[i] && ddci_devices[i]->enabled)
            ddci_process_ts(ad, ddci_devices[i]);

    return 0;
}

void ddci_init() // you can search the devices here and fill the ddci_devices,
                 // then open them here (for example independent CA devices), or
                 // use ddci_init_dev to open them (like in this module)
{
    memset(&ddci, 0, sizeof(ddci));
    ddci.ca_init_dev = ddci_init_dev;
    ddci.ca_close_dev = ddci_close_dev;
    ddci.ca_add_pmt = ddci_process_pmt;
    ddci.ca_del_pmt = ddci_del_pmt;
    ddci.ca_ts = ddci_ts;
    ddci.ca_cat = ddci_cat;

    ddci_id = add_ca(&ddci);
    LOG("Registered DDCI CA %d", ddci_id);
}

int ddci_set_pid(adapter *ad, int pid) {
#ifndef DISABLE_LINUXDVB
    // Loopback filters the read fd; hardware DDCI needs no demux filters.
    if (opts.enigma && ddci_is_loopback(ad->id)) {
        // Serialized check->shed->arm: concurrent first adds
        // must not double-shed (recursive, callers may hold A).
        std::lock_guard<SMutex> lock(ad->mutex);
        // Idle -> active on the demux counter (A-held, unlike
        // active_pids): shed stale output so the tune starts clean.
        if (ad->active_demux_pids <= 0) {
            if (ddci_device_t *dd = get_ddci(ad->id))
                ddci_output_shed(ad, dd);
        }
        // Enigma opens the read fd on the demux device: one shared
        // filter on the fd we read, first pid SET_PES, rest ADD_PID.
        int rc = dvb_demux_set_pid(ad, pid);
        LOGM("%s: loopback %d add pid %d -> %d", __FUNCTION__, ad->id, pid, rc);
        return rc;
    }
#endif
    LOGM("%s: ddci %d add pid %d", __FUNCTION__, ad->id, pid);
    return 100;
}

int ddci_del_filters(adapter *ad, [[maybe_unused]] int fd, int pid) {
#ifndef DISABLE_LINUXDVB
    if (opts.enigma && ddci_is_loopback(ad->id)) {
        // Same serialization as the add path, for the idle counter.
        std::lock_guard<SMutex> lock(ad->mutex);
        // Shared read fd: REMOVE_PID, STOP when the last pid leaves.
        int rc = dvb_demux_del_filters(ad, ad->dvr, pid);
        LOGM("%s: loopback %d del pid %d -> %d", __FUNCTION__, ad->id, pid, rc);
        return rc;
    }
#endif
    LOGM("%s: ddci %d del pid %d", __FUNCTION__, ad->id, pid);
    return 0;
}

int ddci_read_sec_data(sockets *s) {
    unsigned char *b = s->buf;

    // copy the processed data to fifo from the DDCI adapter
    adapter *ad = get_adapter(s->sid);
    if (!ad) {
        s->rlen = 0;
        return 0;
    }
    // Freshness gate: only this call's staged batch may push, so a
    // drop, an empty read, or a mid-flight shed pushes nothing.
    {
        std::lock_guard<SMutex> prelock(ad->mutex);
        ad->rlen = 0;
    }
    read_dmx(s);
    if (s->rlen != 0) {
        DEBUGM("process_dmx not called as s->rlen %d", s->rlen);
        return 0;
    }
    ddci_device_t *d = get_ddci(s->sid);
    b = ad->buf;
    size_t left = 0;
    // Re-check under A->D: a tune or shed may have invalidated this
    // batch after read_dmx staged it; drop the orphan either way.
    std::lock_guard<SMutex> alock(ad->mutex);
    if (ad->drop_buffer) {
        // Consume the flag: a shed racing this read set it, and an
        // unconsumed flag would eat the next fresh batch instead.
        ad->drop_buffer = 0;
        ad->rlen = 0;
        return 0;
    }
    int rlen = ad->rlen;
    if (!d || rlen <= 0)
        return 0;

    // Same mutex as the pop side: plain fifo indices
    // need mutual exclusion across the ddci thread.
    {
        std::lock_guard<SMutex> lock(d->mutex);
        left = fifo_push_force(&d->fifo, b, static_cast<size_t>(rlen), 1);
        if (left == 0) {
            LOG("dropping %d bytes for ddci_adapter %d", rlen, d->id);
        }
    }
    DEBUGM("pushed %zu bytes to the adapter buffer from %d [write_index %jd]",
           left, rlen, (intmax_t)d->fifo.write_index);
    dump_packets("DDCI ->FIFO ", (uint8_t *)d->fifo.data, 188, 0);
    dump_packets("SOURCE ", b, 188, 0);
    return 0;
}

int ddci_post_init(adapter *ad) {
    ddci_device_t *d = ddci_devices[ad->id];

    // Cap max_channels to MAX_CHANNELS_ON_CI
    d->max_channels = get_max_pmt_for_ca(ad->id);
    if (d->max_channels > MAX_CHANNELS_ON_CI) {
        d->max_channels = MAX_CHANNELS_ON_CI;
    }

    sockets *s = get_sockets(ad->sock);
    if (s)
        s->action = (socket_action)ddci_read_sec_data;
    if (ad->fe_sock >= 0)
        set_socket_thread(ad->fe_sock, get_socket_thread(ad->sock));
    post_tune(ad);
    if (ddci_id < 0)
        ddci_init();
    return 0;
}

ddci_device_t *ddci_alloc(int id) {
    ddci_device_t *d;

    d = ddci_devices[id] = new ddci_device_t();
    create_fifo(&d->fifo, DDCI_BUFFER);
    create_fifo(&d->push_backlog, DDCI_PUSH_BACKLOG_MAX);
    d->id = id;
    d->ci_slot = -1;
    return d;
}

#ifndef DISABLE_LINUXDVB
// Loopback open: push to the paired dvr, read TS back from it.
// Demux and dvr always share the index on both models.
static int ddci_open_enigma(adapter *ad, ddci_device_t *d) {
    char buf[100];
    // One published feed base (DVR0) for every loopback: drivers
    // drain a single playpump, so dual-CI is untested (surfcu-7).
    int dvr_offset = ddci_dvr_source_offset(ad);
    ad->dmx_source = dvr_offset;
    snprintf(buf, sizeof(buf), "/dev/dvb/adapter%d/dvr%d", ad->pa, ad->fn);
    // Nonblocking: a full playpump returns EAGAIN, retried in
    // the push loop below, so the join-first stop always lands.
    int write_fd = open(buf, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (write_fd < 0) {
        // A failed open must not hold the CI: a tuner may need it.
        d->slot_claimed.store(false);
        LOG_AND_RETURN(1, "could not open %s: %s", buf, strerror(errno));
    }
    // Filters and TS share the demux fd: dvb_demux_set_pid programs
    // ad->dvr, and the TAP output reads back from it (surfcu-6).
    snprintf(buf, sizeof(buf), "/dev/dvb/adapter%d/demux%d", ad->pa, ad->fn);
    int read_fd = open(buf, O_RDWR | O_NONBLOCK);
    if (read_fd < 0) {
        close(write_fd);
        d->slot_claimed.store(false);
        LOG_AND_RETURN(1, "could not open %s: %s", buf, strerror(errno));
    }
    if (ioctl(read_fd, DMX_SET_BUFFER_SIZE, opts.dvr_buffer) < 0)
        LOG("couldn't set DVR buffer size error %d: %s", errno, strerror(errno))
    else
        LOG("DVR buffer set to %d bytes", opts.dvr_buffer);
    dvb_set_demux_source(ad);

    // unique_lock: released before push_start below (CID 916032).
    std::unique_lock<SMutex> lock(d->mutex);
    ad->fe = write_fd;
    ad->fe_sock = -1;
    ad->dvr = read_fd;
    ad->type = ADAPTER_CI;
    ad->dmx = -1;
    ad->sys[0] = (fe_delivery_system_t)0;
    ad->adapter_timeout = 0;
    ad->active_demux_pids = 0;
    ad->demux_pes_pid = -1;
    ad->demux_pes_deferred = false;
    memset(d->pmt, -1, sizeof(d->pmt));
    d->max_channels = MAX_CHANNELS_ON_CI;
    d->channels = 0;
    d->loopback = 1;
    memset(d->read_index, 0, sizeof(d->read_index));
    d->last_pat = 0;
    d->psi_changed = false;
    d->tid = d->ver = d->sdt_ver = d->sdt_data_mask = 0;
    d->cat_ver = d->cat_cc = 0;
    reset_cat_owner(d);
    {
        // Same push_mutex as every other backlog user; d->mutex
        // outer here matches the queue's nesting, P stays a leaf.
        std::lock_guard<std::mutex> plock(d->push_mutex);
        fifo_reset(&d->push_backlog);
    }
    d->enabled = 1;
    // Retake unless a live tuner claimed it while closed; then
    // slot_for declines and init fails loud instead of sharing.
    if (!ddci_slot_live_held(d->ci_slot))
        d->slot_claimed.store(d->ci_slot >= 0);
    // Route here, not at CA time: the claim above is ours, and a
    // declined retake must not steal the live tuner's route.
    if (d->slot_claimed.load()) {
        ddci_enigma_prime_playpump(ad, d);
        ddci_enigma_route_pvr(d);
        ddci_enigma_unpause_playpump(ad);
    }
    ad->enabled = 1;
    LOG("opened enigma loopback %d push dvr%d fd:%d read fd:%d source:%d",
        ad->id, ad->fn, ad->fe, ad->dvr, ad->dmx_source);
    // CID 916032: shed nests A->D, so D must not be held while
    // push_start takes A; the device is fully initialized above.
    lock.unlock();
    ddci_push_start(d);
    return 0;
}
#endif

int ddci_open_device(adapter *ad) {
    char buf[100];
    int read_fd, write_fd;
    ddci_device_t *d = ddci_devices[ad->id];
    if (!d && !(d = ddci_alloc(ad->id))) {
        return -1;
    }
#ifndef DISABLE_LINUXDVB
    // Only the flagged loopback diverts; hardware DDCI opens below.
    // get_ddci needs enabled, unset this early, so read the flag direct.
    if (opts.enigma && d && d->loopback)
        return ddci_open_enigma(ad, d);
#endif
    LOG("DDCI opening [%d] adapter %d and frontend %d", ad->id, ad->pa, ad->fn);
    sprintf(buf, "/dev/dvb/adapter%d/sec%d", ad->pa, ad->fn);
#ifndef DDCI_TEST
    write_fd = open(buf, O_WRONLY);
    if (write_fd < 0) {
        sprintf(buf, "/dev/dvb/adapter%d/ci%d", ad->pa, ad->fn);
        write_fd = open(buf, O_WRONLY);
        if (write_fd < 0) {
            LOG("%s: could not open %s in WRONLY mode error %d: %s",
                __FUNCTION__, buf, errno, strerror(errno));
            return 1;
        }
    }

    read_fd = open(buf, O_RDONLY);
    if (read_fd < 0) {
        LOG("%s: could not open %s in RDONLY mode error %d: %s", __FUNCTION__,
            buf, errno, strerror(errno));
        if (write_fd >= 0)
            close(write_fd);
        ad->fe = -1;
        return 1;
    }
    // set input bitrate for TBS devices to 100Mbits/s
#define MODULATOR_INPUT_BITRATE 33
    //    set_property(write_fd, MODULATOR_INPUT_BITRATE, 100);
    int err;
    if ((err = set_linux_socket_nonblock(read_fd)))
        LOG("Failed to set socket %d nonblocking: %d", write_fd, err);

    if ((err = set_linux_socket_nonblock(write_fd)))
        LOG("Failed to set socket %d nonblocking: %d", write_fd, err);
#else
    int fd[2];
    if (pipe(fd) == -1) {
        LOG("pipe failed errno %d: %s", errno, strerror(errno));
        return 1;
    }
    read_fd = fd[0];
    write_fd = fd[1];

#endif
    std::lock_guard<SMutex> lock2(d->mutex);
    ad->fe = write_fd;
    // creating a non blocking socket for buffering -- not working
    ad->fe_sock = -1;
    //    ad->fe_sock = sockets_add(ad->fe, NULL, ad->id, TYPE_TCP, NULL, NULL,
    //    NULL); if(ad->fe_sock < 0)
    //        LOG_AND_RETURN(ad->fe_sock, "Failed to add sockets for the DDCI
    //        device");
    ad->dvr = read_fd;
    ad->type = ADAPTER_CI;
    ad->dmx = -1;
    ad->sys[0] = (fe_delivery_system_t)0;
    ad->adapter_timeout = 0;
    memset(d->pmt, -1, sizeof(d->pmt));
    d->max_channels = MAX_CHANNELS_ON_CI;
    d->channels = 0;
    memset(d->read_index, 0, sizeof(d->read_index));
    d->last_pat = 0;
    d->psi_changed = false;
    d->tid = d->ver = d->sdt_ver = d->sdt_data_mask = 0;
    d->cat_ver = d->cat_cc = 0;
    reset_cat_owner(d);
    {
        // Same push_mutex as every other backlog user; d->mutex
        // outer here matches the queue's nesting, P stays a leaf.
        std::lock_guard<std::mutex> plock(d->push_mutex);
        fifo_reset(&d->push_backlog);
    }
    d->enabled = 1;
    ad->enabled = 1;
    LOG("opened DDCI adapter %d fe:%d dvr:%d", ad->id, ad->fe, ad->dvr);

    return 0;
}

fe_delivery_system_t ddci_delsys(int, int, fe_delivery_system_t *) {
    return (fe_delivery_system_t)0;
}

std::string ddci_name(int, int) { return ""; }

// True when PMT id on adapter ad streams pid (PMT, ES or ECM).
static bool pmt_streams(int id, int ad, int pid) {
    SPMT *p = get_pmt(id);
    if (!p || p->adapter != ad)
        return false;
    if (p->pid == pid)
        return true;
    for (const auto &sp : p->stream_pids)
        if (sp.pid == pid)
            return true;
    for (int i = 0; i < p->caids; i++)
        if (p->ca[i]->pid == pid)
            return true;
    return false;
}

// Stops sending an EMM pid that left the owner's CAT. Streams keep it,
// minus the slot 0 PMT id the EMM was mapped under, so it goes with them.
static void release_emm(ddci_device_t *d, int ad, int pid) {
    d->emm_pids.erase(MAKE_KEY(ad, pid));
    auto it = d->mapping.find(MAKE_KEY(ad, pid));
    if (it == d->mapping.end())
        return;
    std::erase_if(it->second.pmt,
                  [ad, pid](int id) { return !pmt_streams(id, ad, pid); });
    if (!it->second.pmt.empty())
        return;
    release_mapping_entry(d, ad, -1, &it->second);
    d->mapping.erase(it);
}

int ddci_create_cat(ddci_device_t *d, uint8_t *b) {
    b[0] = 0;
    b[1] = 1;
    b[4] = b[5] = 0xFF;
    b[6] = static_cast<uint8_t>(0xC1 | (d->cat_ver << 1));
    b[7] = b[8] = 0;
    int len = 9;
    std::ranges::copy(d->cat_desc, b + len);
    len += static_cast<int>(d->cat_desc.size());
    // section_length counts from after itself through the CRC
    b[2] = static_cast<uint8_t>(0xB0 | (len >> 8));
    b[3] = static_cast<uint8_t>(len & 0xFF);
    copy32(b, len, crc_32(b + 1, len - 1));
    LOGM("%s: DDCI %d version %d, %zu descriptor bytes", __FUNCTION__, d->id,
         d->cat_ver, d->cat_desc.size());
    return len + 4;
}

// A CAT section is at most 1024 bytes: 1012 are left for descriptors.
constexpr int DDCI_CAT_DESC_MAX = 1021 - 5 - 4;

// The owner's CAT drives the CAT the CAM gets: only descriptors whose CAID
// the CAM handles, each pointing at its EMM pid's ddpid.
int ddci_process_cat(ddci_device_t *d, int aid, const SCat &cat) {
    if (!cat.is_current())
        return 0;

    std::unique_lock<SMutex> lock(d->mutex);

    if (!d->enabled)
        LOG_AND_RETURN(0, "DDCI %d no longer enabled, not processing CAT",
                       d->id);

    if (d->disable_cat)
        return 0;
    if (d->has_cat_owner && aid != d->cat_owner)
        return 0;

    // Repeats are skipped; a new owner or CAT version rebuilds.
    if (d->cat_processed && d->cat_src_ver == cat.ver)
        return 0;

    LOG("CAT DDCI %d ver %d, len %zu", d->id, cat.ver, cat.section.size());
    std::vector<const SCatEntry *> keep;
    int keep_len = 0;
    for (const auto &e : cat.entries) {
        // Any CAID passes while the CAM has not reported its list.
        bool usable = match_ca_caid(dvbca_id, d->id, e.caid);
        LOG("CAT pos %d caid %04X, pid %d%s", e.pos, e.caid, e.pid,
            usable ? "" : ", not handled by the CAM");
        if (!usable || !valid_emm_pid(e.pid))
            continue;
        if (keep_len + e.len > DDCI_CAT_DESC_MAX) {
            LOG("CAT pos %d caid %04X, pid %d dropped: CAT section full", e.pos,
                e.caid, e.pid);
            continue;
        }
        keep_len += e.len;
        keep.push_back(&e);
    }

    // Drop this adapter's EMMs the new CAT no longer lists.
    std::vector<int> stale;
    for (int key : d->emm_pids)
        if ((key >> 16) == aid &&
            std::ranges::none_of(keep, [key](const SCatEntry *e) {
                return e->pid == (key & 0xFFFF);
            }))
            stale.push_back(key & 0xFFFF);
    for (int pid : stale)
        release_emm(d, aid, pid);

    std::vector<uint8_t> desc;
    size_t kept = 0;
    for (const SCatEntry *e : keep) {
        int ddpid = add_pid_mapping_table(aid, e->pid, d->pmt[0].id, d, 1);
        if (ddpid < 0)
            continue;
        d->emm_pids.insert(MAKE_KEY(aid, e->pid));
        kept++;
        size_t at = desc.size();
        const uint8_t *src = cat.section.data() + e->offset;
        desc.insert(desc.end(), src, src + e->len);
        desc[at + 4] =
            static_cast<uint8_t>((desc[at + 4] & 0xE0) | ((ddpid >> 8) & 0x1F));
        desc[at + 5] = static_cast<uint8_t>(ddpid & 0xFF);
    }

    if (!d->cat_processed || desc != d->cat_desc) {
        d->cat_desc = std::move(desc);
        d->cat_ver = (d->cat_ver + 1) & 0x1F;
        d->cat_changed = true;
        LOG("DDCI %d: CAT ver %d for the CAM with %zu EMM pids, %zu dropped",
            d->id, d->cat_ver, kept, stale.size());
    }
    d->cat_processed = 1;
    d->cat_src_ver = cat.ver;
    lock.unlock();
    update_pids(aid);
    update_pids(d->id);
    return 0;
}

// CA op: an adapter's CAT reaches each DDCI that maps its pid 1
int ddci_cat(adapter *ad) {
    for (ddci_device_t *d : ddci_devices) {
        if (!d || !d->enabled)
            continue;
        bool mapped;
        {
            std::lock_guard<SMutex> lock(d->mutex);
            auto it = get_pid_mapping(d, ad->id, 1);
            mapped = it != d->mapping.end() && it->second.pid_added > 0;
        }
        if (mapped)
            ddci_process_cat(d, ad->id, ad->cat);
    }
    return 0;
}

void save_channels() {
    int j;
    char ddci_conf_path[256];
    snprintf(ddci_conf_path, sizeof(ddci_conf_path) - 1, "%s/%s",
             opts.cache_dir, CONFIG_FILE_NAME);

    if (!access(ddci_conf_path, R_OK)) {
        LOG("%s already exists, not saving", ddci_conf_path);
        return;
    }

    FILE *f = fopen(ddci_conf_path, "wt");
    if (!f)
        return;
    fprintf(f, "# Format: SID: DDCI1,DDCI2\n");
    fprintf(f, "# Use # for comments\n");
    fprintf(f, "# To decrypt channel with sid SID it will try in order DDCI1 "
               "then DDCI2\n");
    fprintf(f, "# To prevent the SID from using any DDCI, include an empty "
               "list (eg: SID: )\n");
    fprintf(f, "# When a new channel it will be used, minisatip will determine "
               "the matching DDCIs based on their reported CA IDs\n");

    for (const auto &[key, value] : channels) {
        fprintf(f, "%d:    ", value.sid);
        for (j = 0; j < value.ddcis; j++)
            fprintf(f, "%s%d", j ? "," : "", value.ddci[j].ddci);
        fprintf(f, " # %s\n", value.name);
    }
    fclose(f);
}
void load_channels() {
    char ddci_conf_path[256];
    snprintf(ddci_conf_path, sizeof(ddci_conf_path) - 1, "%s/%s",
             opts.cache_dir, CONFIG_FILE_NAME);

    FILE *f = fopen(ddci_conf_path, "rt");
    char line[1000];
    int nchannels = 0;
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        int pos = 0;
        char buf[1000];
        memset(buf, 0, sizeof(buf));
        char *x = strchr(line, '#');
        if (x)
            *x = 0;
        char *cc = strstr(line, ":");
        if (!cc)
            continue;

        int sid = parse_int(line);
        if (!sid)
            continue;
        Sddci_channel *c = &channels[sid];
        c->sid = sid;
        c->locked = 1;
        c->ddcis = 0; // each DDCI adapter found loads the file again
        std::string_view cc_sv = strip(cc + 1);

        auto arg = split(cc_sv, ',');
        int i = 0;
        nchannels++;
        for (const auto &arg_item : arg) {
            int v = parse_int(arg_item, -1);
            if (v >= 0 && v < MAX_ADAPTERS && c->ddcis < MAX_ADAPTERS) {
                c->ddci[c->ddcis++].ddci = static_cast<uint8_t>(v);
                strcatf(buf, pos, "%s%d", i ? "," : "", v);
            }
            i++;
        }
        LOGM("Adding channel %d: DDCIs: %s", c->sid, buf);
    }
    fclose(f);
    LOG("Loaded %d channels from %s", nchannels, ddci_conf_path);
}

void disable_cat_adapters(char *o) {
    int st, end, j;
    if (!o)
        return;

    auto arg = split(o, ',');
    for (const auto &token : arg) {
        size_t sep_pos = token.find('-');
        if (sep_pos == std::string_view::npos) {
            st = parse_int(token);
            ddci_device_t *d = ddci_alloc(st);
            if (d) {
                LOG("Disable passing the CAT to DDCI %d", d->id);
                d->disable_cat = 1;
            }
        } else {
            st = parse_int(token.substr(0, sep_pos));
            end = parse_int(token.substr(sep_pos + 1));
            for (j = st; j <= end; j++) {
                ddci_device_t *d = ddci_alloc(j);
                if (d) {
                    LOG("Disable passing the CAT to DDCI %d", d->id);
                    d->disable_cat = 1;
                }
            }
        }
    }
}

void ddci_free(adapter *ad) {
    ddci_device_t *d = ddci_devices[ad->id];
    if (!d)
        return;
    ddci_push_stop(d);
    save_channels();
}

#ifndef DISABLE_LINUXDVB
// Slurps a small proc file; empty when missing. One getline beats
// the iterator range GCC flags for null-dereference.
static std::string ddci_read_file(const char *path) {
    std::ifstream f(path);
    std::string s;
    if (f)
        std::getline(f, s, '\0');
    return s;
}

// Whole-word match in a choices file; mirrors enigma2 CI detection.
static bool ddci_choices_has(const std::string &choices, const char *word) {
    size_t len = strlen(word);
    for (size_t pos = choices.find(word); pos != std::string::npos;
         pos = choices.find(word, pos + 1)) {
        bool left_ok = pos == 0 || isspace((unsigned char)choices[pos - 1]);
        size_t end = pos + len;
        bool right_ok =
            end >= choices.size() || isspace((unsigned char)choices[end]);
        if (left_ok && right_ok)
            return true;
    }
    return false;
}

std::string ddci_tsclk_pick(const std::string &choices) {
    // Driver rejects extra_high (dmesg "invalid tsclk"), so high is max.
    if (ddci_choices_has(choices, "high"))
        return "high";
    return "";
}

// Raises the slot clock to high, saving the prior value;
// silent no-op when already high or the knob is missing.
static void ddci_enigma_set_tsclk(ddci_device_t *d) {
    if (!opts.enigma || !d || d->tsclk_saved[0] || d->ci_slot < 0)
        return;
    int slot = d->ci_slot;
    char path[64], cur[64];
    snprintf(path, sizeof(path), "/proc/stb/tsmux/ci%d_tsclk_choices", slot);
    std::string choices = ddci_read_file(path);
    if (choices.empty())
        return;
    std::string best = ddci_tsclk_pick(choices);
    if (best.empty())
        return;
    snprintf(path, sizeof(path), "/proc/stb/tsmux/ci%d_tsclk", slot);
    std::ifstream cf(path);
    cur[0] = 0;
    if (!cf || !cf.getline(cur, sizeof(cur)) || !cur[0])
        return;
    if (best == cur)
        return;
    snprintf(d->tsclk_saved, sizeof(d->tsclk_saved), "%.15s", cur);
    std::ofstream out(path);
    if (out << best) {
        LOG("DDCI %d: CI slot %d tsclk %s -> %s", d->id, slot, cur,
            best.c_str());
        return;
    }
    LOG("DDCI %d: CI slot %d tsclk write %s failed", d->id, slot, best.c_str());
    d->tsclk_saved[0] = 0;
}

static void ddci_enigma_route_pvr(ddci_device_t *d) {
    if (!opts.enigma || !d || d->ci_slot < 0)
        return;
    int slot = d->ci_slot;
    ddci_enigma_set_tsclk(d);
    // Write-acceptance beats choices files: drivers take values
    // they do not list, and flow works even unrouted.
    const char *input = "PVR";
    if (!set_ci_input_str(slot, input)) {
        input = "DVR";
        if (!set_ci_input_str(slot, input)) {
            LOG("DDCI %d: CI slot %d keeps its input, no PVR/DVR route", d->id,
                slot);
            return;
        }
    }
    LOG("DDCI %d: CI slot %d input routed to %s", d->id, slot, input);
}

// Unpause ci_playpump and suspend pacing on video0 without
// flushing in-flight TS packets of concurrent channels.
static void ddci_enigma_unpause_playpump(adapter *ad) {
    if (!opts.enigma || !ad || ad->fe < 0)
        return;
    static std::atomic<bool> busy{false};
    if (busy.exchange(true))
        return;
    int pa = ad->pa;
    std::thread([pa]() {
        auto resume = [pa]() {
            char vpath[64];
            snprintf(vpath, sizeof(vpath), "/dev/dvb/adapter%d/video0", pa);
            int fd = open(vpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0)
                return;
            ioctl(fd, VIDEO_FAST_FORWARD, 1);
            ioctl(fd, VIDEO_CONTINUE, 0);
            ioctl(fd, VIDEO_CONTINUE, 0);
            close(fd);
        };
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        char vpath[64];
        snprintf(vpath, sizeof(vpath), "/dev/dvb/adapter%d/video0", pa);
        int vfd = open(vpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (vfd >= 0) {
            std::thread([vfd, resume]() {
                ioctl(vfd, VIDEO_FREEZE, 0);
                close(vfd);
                resume();
            }).detach();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            resume();
        }
        busy.store(false);
    }).detach();
}

// Latch dvr_playpump->consumer_started = 1 before PVR routing
// diverts demux pid opens to the CI parser band.
static void ddci_enigma_prime_playpump(adapter *ad, ddci_device_t *d) {
    bool restore_ci0 = d->ci_slot > 0 && ddci_loopback_owns_slot(0);
    if (restore_ci0)
        set_ci_input_str(0, "PVR_NONE");
    if (d->ci_slot >= 0)
        set_ci_input_str(d->ci_slot, "PVR_NONE");
    dmx_pes_filter_params pes{};
    pes.pid = 0x1ffe;
    pes.input = DMX_IN_FRONTEND;
    pes.output = DMX_OUT_TSDEMUX_TAP;
    pes.pes_type = DMX_PES_OTHER;
    pes.flags = DMX_IMMEDIATE_START;
    if (ioctl(ad->dvr, DMX_SET_PES_FILTER, &pes) == 0)
        ioctl(ad->dvr, DMX_STOP, 0);
    if (ad->fe >= 0)
        ioctl(ad->fe, 0, 0);
    if (restore_ci0)
        set_ci_input_str(0, "PVR");
}

// First slot without an adapter that -e did not disable; -1 if none.
int ddci_pick_free_slot() {
    for (int i = 0; i < MAX_ADAPTERS; i++)
        if ((!a[static_cast<size_t>(i)] ||
             a[static_cast<size_t>(i)]->type == 0) &&
            !is_adapter_disabled(i))
            return i;
    return -1;
}

static bool ddci_fn_used(int fn) {
    for (int i = 0; i < MAX_ADAPTERS; i++) {
        adapter *o = a[static_cast<size_t>(i)];
        if (o && o->type && !is_adapter_disabled(i) && o->pa == 0 &&
            o->fn == fn)
            return true;
    }
    return false;
}
#endif

static void ddci_register_adapter(int id, int pa, int fn) {
    adapter *ad = get_or_alloc_adapter(id);
    ad->pa = pa;
    ad->fn = fn;
    ad->open = ddci_open_device;
    ad->commit = nullptr;
    ad->tune = nullptr;
    ad->delsys = ddci_delsys;
    ad->name = ddci_name;
    ad->post_init = ddci_post_init;
    ad->close = ddci_close_adapter;
    ad->get_signal = nullptr;
    ad->set_pid = ddci_set_pid;
    ad->del_filters = ddci_del_filters;
    ad->type = ADAPTER_CI;
    ad->drop_encrypted = 0;
    ad->free = ddci_free;
    load_channels();
    if (id + 1 > a_count)
        a_count = id + 1;
}

#ifndef DISABLE_LINUXDVB
// One loopback for ci_slot on the highest free frontend-less demux/dvr pair.
static bool ddci_add_one_enigma_loopback(int ci_slot) {
    char buf[100];
    snprintf(buf, sizeof(buf), "/dev/ci%d", ci_slot);
    if (ddci_loopback_owns_slot(ci_slot) || access(buf, R_OK | W_OK))
        return false;

    int id = ddci_pick_free_slot();
    if (id < 0) {
        LOG("no free enabled adapter slot for the enigma loopback, extend -e");
        return false;
    }

    int fn = -1;
    for (int n = 63; n >= 0; n--) {
        char dmx[64], dvr[64], fe[64];
        snprintf(dmx, sizeof(dmx), "/dev/dvb/adapter0/demux%d", n);
        snprintf(dvr, sizeof(dvr), "/dev/dvb/adapter0/dvr%d", n);
        snprintf(fe, sizeof(fe), "/dev/dvb/adapter0/frontend%d", n);
        if (!ddci_fn_used(n) && !access(dmx, R_OK) &&
            !access(dvr, R_OK | W_OK) && access(fe, R_OK)) {
            fn = n;
            break;
        }
    }
    if (fn < 0) {
        LOG("no free demux/dvr pair for the enigma loopback");
        return false;
    }

    ddci_register_adapter(id, 0, fn);
    ddci_device_t *dd = ddci_devices[id] ? ddci_devices[id] : ddci_alloc(id);
    if (dd) {
        dd->loopback = 1;
        dd->ci_slot = ci_slot;
        dd->slot_claimed.store(true);
    }
    LOG("enigma loopback adapter %d on demux %d", id, fn);
    return true;
}

static void ddci_add_enigma_loopback() {
    for (int slot = 0; slot < MAX_ENIGMA_CI_SLOTS; slot++)
        ddci_add_one_enigma_loopback(slot);
}
#endif

void find_ddci_adapter() {
    int na = -1;
    char buf[100];
    int cnt;
    int i = 0, j = 0;

    adapter *ad;
    if (opts.disable_dvb) {
        LOG("DVBCI device detection disabled");
        return;
    }

    for (i = 0; i < MAX_ADAPTERS; i++)
        if (get_adapter_slot(i))
            na = i;
    na++;
    LOGM("Starting %s with index %d", __FUNCTION__, na);

    // na in the condition: a full top stops the sweep but still
    // falls through to the loopback tail below (holes may remain).
    for (i = 0; i < MAX_ADAPTERS && na < MAX_ADAPTERS; i++)
        for (j = 0; j < MAX_ADAPTERS; j++) {
#ifndef DISABLE_MEGASAT
            if (megasat_is_tb100(i))
                continue;
#endif
            cnt = 0;
            sprintf(buf, "/dev/dvb/adapter%d/ca%d", i, j);
            if (!access(buf, R_OK))
                cnt++;

            sprintf(buf, "/dev/dvb/adapter%d/sec%d", i, j);
            if (!access(buf, R_OK))
                cnt++;
            else {
                sprintf(buf, "/dev/dvb/adapter%d/ci%d", i, j);
                if (!access(buf, R_OK))
                    cnt++;
            }
#ifdef DDCI_TEST
            cnt = 2;
#endif
            if (cnt == 2) {
                // CID 915369: top full, stop the sweep; the outer
                // condition exits and the loopback tail still runs.
                if (na >= MAX_ADAPTERS)
                    break;
                LOGM("%s: adding %d %d to the list of devices", __FUNCTION__, i,
                     j);
                ddci_register_adapter(na, i, j);
                na++;
#ifdef DDCI_TEST
                return;
#endif
            }
        }
    for (; na < MAX_ADAPTERS; na++)
        if ((ad = get_adapter_slot(na)))
            ad->pa = ad->fn = -1;
#ifndef DISABLE_LINUXDVB
    // Last: the sweep above must not see the loopback as a stale
    // entry. Single gate with tables_init (surfcu-8).
    if (opts.enigma && opts.enigma_ddci)
        ddci_add_enigma_loopback();
    else if (opts.enigma)
        LOG("enigma loopback disabled, pass --enigma-ddci to enable");
#endif
}
