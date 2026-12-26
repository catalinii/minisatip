#ifndef ADAPTER_H
#define ADAPTER_H
#include "dvb.h"
#include "minisatip.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>
typedef struct ca_device ca_device_t;

// A CA descriptor of a CAT: pos counts every descriptor, offset is from b[0]
struct SCatEntry {
    int pos, caid, pid, offset, len;
};

// The last CAT section of an adapter; ver is -1 until one arrives
struct SCat {
    int ver = -1;
    std::vector<uint8_t> section;
    std::vector<SCatEntry> entries;

    bool is_current() const {
        return ver >= 0 && section.size() >= 8 && (section[5] & 1);
    }
};

// The current CAT assembled section by section; done is the last complete one
struct SCatTable {
    int ver = -1, last = -1, done = -1;
    std::vector<std::optional<std::vector<SCatEntry>>> parts;
};

// Tuning arguments losslessly packed into 128 bits; zero is unstamped.
typedef struct struct_tp_key {
    uint64_t hi = 0, lo = 0;
    bool operator==(const struct_tp_key &) const = default;
} STpKey;

#define MAX_ADAPTERS 100
#define MAX_SOURCES 64
#define DVR_BUFFER 30 * 1024 * 188

#define ADAPTER_BUFFER 2000 * DVB_FRAME
#define RTSP_SETUP 1
#define RTSP_PLAY 2
#define RTSP_OPTIONS 3
#define RTSP_TEARDOWN 4
#define RTSP_DESCRIBE 5

#define ADAPTER_DVB 1
#define ADAPTER_SATIP 2
#define ADAPTER_NETCV 3
#define ADAPTER_CI 4

#define TUNER_FORCE_NO 0
#define TUNER_FORCE_STRENGTH_PERCENT 1
#define TUNER_FORCE_STRENGTH_DECIBEL 2
#define TUNER_FORCE_SNR_PERCENT 4
#define TUNER_FORCE_SNR_DECIBEL 8

#define MAX_DB 65535

#define MAX_DELSYS 10
#define MAX_PMT_FOR_ADAPTER 255

#define MAX_PIDS 128
// Minimum usable pid count per adapter. A demux failure must never cap an
// adapter below this; failures below it are reported, not 200 OK.
#define MIN_ADAPTER_PIDS 16
extern SMutex ca_mask_mutex;
#define PID_STREAM_ID_UNDEFINED -1
#define PID_STATE_INACTIVE 0
#define PID_STATE_ACTIVE 1
#define PID_STATE_NEW 2
#define PID_STATE_DELETED 3

typedef struct struct_pid {
    int pid; // pid for this demux - not used
    int pmt, filter;
    char flags;                 // PID_STATE...
    int fd;                     // fd for this demux
    int cc_err, cc_err2;        // counter errors
    uint32_t packets, packets2; // how many packets for this pid arrived, used
                                // to sort the pids
    int dec_err;                // decrypt errors, continuity counters
    uint8_t is_decrypted;       // Set when first decrypted
    int cc, cc2;
    int16_t cc1; // buffer_to_ts() takes an int16_t counter
    int sock; // sock_id
#ifdef CRC_TS
    uint32_t crc;
    int count;
#endif
    std::unordered_set<int> sid;
    std::unordered_set<int> requested; // sids that listed the pid themselves
    bool psi_cached = false; // PSI only via the cached PMT, rechecked on PAT
    bool has_stream(int id) { return sid.count(id) > 0; }
    // Subscription order: ++pid_order_seq when the first client sid is
    // added, 0 when no client sid is left. Smaller wins PMT contention.
    uint32_t order = 0;
} SPid;

// Actual demux/dvr/ca device index for a physical frontend number.
inline int demux_index_for_frontend(int fn) { return fn + opts.demux_offset; }

typedef struct struct_adapter adapter;
struct dvb_frontend {
    int number;
    std::array<fe_delivery_system_t, MAX_DELSYS> sys{};
    int fd = -1; // keep-open frontend fd, -1 when not held
};

struct struct_adapter {
    // is_adapter_active() and others read it without the adapter lock
    std::atomic<char> enabled = 0;
    SMutex mutex;
    char type; // available on the system
    int fe = -1, dmx, dvr = -1;
    int pa, fn; // fn owns the demux/DVR nodes; active_frontend is the open fe
    // Mutated at discovery or under ad->mutex during dvb_open_device.
    std::vector<dvb_frontend> dvb_frontends;
    int active_frontend = -1;
    bool manual_sys = false;
    // flags

    char slow_dev;
    char err; // adapter in an error state (initialized but not working
              // correctly)
    int adapter_timeout;
    std::string adapter_name;
    char flush;
    // The adapter thread drains deferred updates and DDCI ownership changes.
    std::atomic<bool> updating_pids{false};
    std::atomic<bool> update_pending{false};
#ifndef DISABLE_DDCI
    std::atomic<bool> cat_handover_pending{false};
#endif
    int pids_updates;
    // Monotonic source for SPid.order on this adapter, atomic so
    // concurrent mark_pid_add calls never share or lose a value.
    std::atomic<uint32_t> pid_order_seq = 0;
    // 0 means unordered: skip it even when the sequence wraps.
    uint32_t next_pid_order() {
        uint32_t seq =
            pid_order_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        if (seq == 0)
            seq = pid_order_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        return seq;
    }
    // physical adapter, physical frontend number
    fe_delivery_system_t sys[MAX_DELSYS];
    transponder tp;
    STpKey applied_tp_key; // tp_key_of(tp) taken when the tune is applied
    SPid pids[MAX_PIDS];
    // Writers take ca_mask_mutex; readers re-read every pass.
    std::atomic<int> ca_mask = 0;
    int master_sid; // first SID, the one that controls the tuning
    int sid_cnt;    // number of streams
    int sock, fe_sock;
    int do_tune;
    int force_close;
    unsigned char *buf; // 7 rtp packets = MAX_PACK, 7 frames / packet
    int64_t rtime;
    int new_gs;
    int status, status_cnt, fast_status;
    int dmx_source;
    int master_source;
    int is_fbc;
    uint8_t used[MAX_ADAPTERS];
    uint16_t strength; // strength have values between 0 and 255
    uint32_t ber;
    uint16_t snr; // strength have values between 0 and 255
    uint16_t db;  // if MAX_DB then no value, else value is dB*10 of the adapter
    float strength_multiplier, // final value: strength * strength_multipler,
        snr_multiplier;        // same for snr
    int force_tuner_signal;    // Values: TUNER_FORCE_*
    float db_snr_map;          // modulation scale value for dB SNR conversion
    uint32_t pid_err, dec_err; // detect pids received but not part of any
                               // stream, decrypt errors
    diseqc diseqc_param;
    int diseqc_multi;
    int absolute_table[MAX_SOURCES];
    int old_diseqc;
    int old_hiband;
    int old_pol;
    int id;
    int rlen, lbuf; // how many bytes are received in the TS buffer, length of
                    // the buffer
    int pat_processed;
    // Current PAT version: seen sections plus the union of PMT ids.
    std::unordered_set<int> pat_sec_seen;
    std::unordered_set<uint32_t> pat_seen_pids;
    int wait_new_stream, wait_transponder_id;
    int drop_buffer; // set by tune(), the DVR socket action empties the buffer
    int threshold;
    int active_pids, max_active_pids, max_pids;
    int active_demux_pids;
    int demux_pes_pid = -1;
    bool demux_pes_deferred = false;
    int is_t2mi;
    int64_t tune_time;
    int lock_retries;        // switch resends in the current no-lock period
    int64_t lock_retry_time; // start of the current retry delay
    bool lock_retry_armed;
    pthread_t thread;
    char thread_name[5];
    char null_packets;
    int drop_encrypted;
    char failed_adapter; // failed adapters will not be closed due to timeout
                         // nor chosen in get_free_adapters
#ifndef DISABLE_PMT
    int transponder_id, pat_ver, pat_filter, sdt_filter;
    // keeps the PMTs that are present in the PAT
    int active_pmt[MAX_PMT_FOR_ADAPTER];
    int active_pmts;
    // The CAT filter exists only while DDCI maps this adapter's pid 1
    int cat_filter;
    std::atomic<int> cat_users{0};
    int64_t cat_retry = 0; // a failed CAT filter is tried again from then
    SCat cat;              // kept by process_cat() under the adapter lock
    SCatTable cat_table;
    // EMM pids of the complete CAT, sorted: a leaf lock, DDCI also runs
    // update_pids() from other adapters' threads
    SMutex emm_mutex;
    std::vector<int> emm_pids;
#endif

    int (*set_pid)(adapter *ad, int i_pid);
    int (*del_filters)(adapter *ad, int fd, int pid);
    int (*open)(adapter *ad);
    int (*post_init)(adapter *ad);
    // called after tune/set_pid/standby when the satip client completed all the
    // commands
    int (*commit)(adapter *ad);
    int (*get_signal)(adapter *ad);
    int (*wakeup)(adapter *ad, int fd, int voltage);
    // called when all the streams are closed
    int (*standby)(adapter *ad);
    // called when new tuning arguments are set
    int (*tune)(int aid, transponder *tp);
    fe_delivery_system_t (*delsys)(int aid, int fd, fe_delivery_system_t *sys);
    std::string (*name)(int aid, int fd);
    // called when the adapter is closed
    int (*close)(adapter *ad);
    void (*free)(adapter *ad);
    bool is_incompatible(int pol, const std::optional<int> &hiband,
                         int pos) const {
        return pol != old_pol ||
               (hiband.has_value() && *hiband != old_hiband) ||
               pos != old_diseqc;
    }
    int demux_index() const { return demux_index_for_frontend(fn); }
};

extern std::array<adapter *, MAX_ADAPTERS> a;
extern int fe_map[2 * MAX_ADAPTERS];
extern int a_count;
extern char absolute_switch;
extern char do_dump_pids;

int init_hw(int i);
int init_all_hw();
int getAdaptersCount();
adapter *adapter_alloc();
// a[aid] for a valid aid, allocated when missing
adapter *get_or_alloc_adapter(int aid);
void adapter_resize_buffers();
int close_adapter(int na);
void free_all_adapters();
int get_free_adapter(transponder *tp);
// Out-of-range attrs when no usable adapter can serve tp, else "" (busy).
std::string out_of_range_attrs(transponder *tp);
int set_adapter_for_stream(int sid, int aid);
void close_adapter_for_stream(int sid, int aid, int close_stream);
// 0 ok, -2 slave conflict on busy adapter, -1 pid/resource failure.
int set_adapter_parameters(int aid, int sid, transponder *tp);
void mark_pids_deleted(int aid, int sid, const char *pids);
int mark_pid_add(int sid, int aid, int _pid);
void mark_pid_deleted(int aid, int sid, int _pid, SPid *p);
// True when a real client stream (not scanner/filter/DDCI marks) owns the pid.
int spid_has_client_sid(SPid *p);
int update_pids(int aid);
void run_pending_update(adapter *ad);
int tune(int aid, int sid);
void post_tune(adapter *ad);
SPid *find_pid(int aid, int p);
adapter *get_adapter1(int aid, const char *file, int line);
inline adapter *get_configured_adapter_nw(int aid);
char *describe_adapter(int sid, int aid, char *dad, size_t ld);
void dump_pids(int aid);
void sort_pids(int aid);
void enable_adapters(char *o);
void set_unicable_adapters(char *o, int type);
void set_sources_adapters(char *o);
void set_diseqc_adapters(char *o);
void set_diseqc_timing(char *o);
void set_diseqc_multi(char *o);
void set_slave_adapters(char *o);
void set_timeout_adapters(char *o);
void set_adapter_dmxsource(char *o);
void reset_pids_type(int aid, int clear_pat);
void reset_ecm_type_for_pmt(int aid, int pmt);
int get_lnb_hiband(transponder *tp, diseqc *diseqc_param);
int get_lnb_int_freq(transponder *tp, diseqc *diseqc_param);
int delsys_match(adapter *ad, int del_sys);
int get_enabled_pids(adapter *ad, int *pids, int lpids);
int get_all_pids(adapter *ad, int *pids, int lpids);
char *get_adapter_pids(int aid, char *dest, int max_size);
int adapter_timeout(sockets *s);
void adapter_set_dvr(adapter *ad);
char is_adapter_disabled(int i);
void set_adapters_delsys(char *o);
void set_lnb_adapters(char *o);
void set_signal_multiplier(char *o);
int signal_thread(sockets *s);
int close_adapter_for_socket(sockets *s);
int compare_tunning_parameters(int aid, transponder *tp);
bool fe_pin_matches_adapter(int aid, const transponder *tp);
void request_adapter_close(adapter *ad);
int compare_slave_parameters(adapter *ad, transponder *tp);
int get_absolute_source_for_adapter(int aid, int src, int sys);
void set_absolute_src(char *o);
void adapter_commit(adapter *ad);
#define get_adapter(a) get_adapter1(a, __FILE__, __LINE__)
// a[aid] (nullptr when not allocated), nullptr for an invalid aid
inline adapter *get_adapter_slot(int aid) {
    if (aid < 0 || aid >= MAX_ADAPTERS)
        return nullptr;
    return a[static_cast<size_t>(aid)];
}
inline adapter *get_adapter_nw(int aid) {
    adapter *ad = get_adapter_slot(aid);
    return ad && ad->enabled ? ad : nullptr;
}

#endif
