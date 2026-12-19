#if !defined(DISABLE_DVBCA) || !defined(DISABLE_DVBAPI)

#ifndef TABLES_H
#define TABLES_H

#include "adapter.h"
#include "pmt.h"

#include <atomic>

#define MAX_CA 8

#define TABLES_RESULT_OK 0
#define TABLES_RESULT_ERROR_RETRY 1
#define TABLES_RESULT_ERROR_NORETRY 2

#define TABLES_CHANNEL_ENCRYPTED 1
#define TABLES_CHANNEL_DECRYPTED 2

typedef int (*ca_pmt_action)(adapter *ad, SPMT *pmt);
typedef int (*ca_pmt_add_action)(adapter *ad, SPMT *pmt, int update);
typedef int (*ca_pid_action)(adapter *ad, SPMT *pmt, int pid);
typedef int (*ca_device_action)(adapter *ad);

typedef struct struct_CA_op {
    ca_pid_action ca_add_pid, ca_del_pid;
    ca_pmt_add_action ca_add_pmt;
    ca_pmt_action ca_del_pmt;
    ca_device_action ca_init_dev, ca_close_dev, ca_ts;
    ca_device_action ca_cat; // a CAT section arrived, kept in ad->cat
} SCA_op;

typedef struct struct_CA_AD {
    int caid[MAX_CAID], mask[MAX_CAID];
    int caids;

} SCA_AD;

typedef struct struct_CA {
    std::atomic<uint8_t> enabled; // set last, the adapter threads read ca[]
    // Written once per generation in add_ca(), read lock-free by send/close.
    std::atomic<SCA_op *> op;
    int id;
    SCA_AD ad_info[MAX_ADAPTERS];
} SCA;
int add_ca(SCA_op *op);
void del_ca(SCA_op *op);
void tables_clear_pmt_ca_masks(SPMT *pmt, int mask, int clear_disabled);
// Counts mask teardowns; only touch with the PMT lock held.
// Sends capture it to skip a set made stale by a teardown.
extern std::atomic<uint32_t> ca_teardown_epoch;
void add_caid_mask(int ica, int aid, int caid, int mask);
void init_ca_device(SCA *c); //  calls table_init_device for all the devices
int tables_init_device(adapter *ad);
int tables_close_device(adapter *ad);
int tables_init();
void tables_add_pid(adapter *ad, SPMT *pmt, int pid);
void tables_del_pid(adapter *ad, SPMT *pmt, int pid);
int send_pmt_to_cas(adapter *ad, SPMT *pmt);
void close_pmt_for_ca(int i, adapter *ad, SPMT *pmt);
int close_pmt_for_cas(adapter *ad, SPMT *pmt);
void tables_ca_ts(adapter *ad);
void tables_ca_cat(adapter *ad);
int match_caid(SPMT *pmt, int caid, int mask);
int match_ca_caid(int ica, int aid, int caid);

#endif

#endif
