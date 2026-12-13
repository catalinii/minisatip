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
#include "adapter.h"
#include "ca.h"
#include "ddci.h"
#include "dvb.h"
#include "minisatip.h"
#include "socketworks.h"
#include "tables.h"
#include "utils.h"
#include "utils/testing.h"
#include "utils/ticks.h"
#include <arpa/inet.h>
#include <atomic>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/pem.h>
#include <openssl/x509_vfy.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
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
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#define DEFAULT_LOG LOG_PMT

void remove_pmt_from_device(ca_device_t *d, SPMT *pmt);
SCAPMT *add_pmt_to_capmt(ca_device_t *d, SPMT *pmt, int multiple,
                         int *rejoined = NULL);
int dvbca_del_pmt(adapter *ad, SPMT *spmt);
extern ca_device_t *ca_devices[MAX_ADAPTERS];
extern ddci_device_t *ddci_devices[MAX_ADAPTERS];
extern int dvbca_id;
extern int has_ci;
extern SCA ca[];
extern std::atomic<int> nca;
int get_active_capmts(ca_device_t *d);
int dvbca_init_dev(adapter *ad);
int dvbca_close_dev(adapter *ad);
int ca_timeout(sockets *s);
int ca_read(sockets *s);
int ca_write_apdu(ca_session_t *s, int tag, const void *data, size_t len);
int ca_read_apdu(ca_session_t *session, uint8_t *buf, int buf_len);
int verify_cb(int ok, X509_STORE_CTX *ctx);
int ca_read_tpdu(int socket, void *buf, int buf_len, sockets *ss, int *rb);
int ca_read_enigma(int socket, void *buf, int len, sockets *ss, int *rb);
int get_enabled_pmts_for_ca(ca_device_t *d);
int APP_MMI_handler(ca_session_t *session, int resource, uint8_t *buffer,
                    int len);
int APP_CA_handler(ca_session_t *session, int resource, uint8_t *data, int len);
void str2bin(uint8_t *dst, char *data, int len);
ca_session_t *find_session_for_resource(ca_device_t *d, int resource);
int ca_write_tpdu(ca_device_t *d, uint8_t tag, uint8_t *buf, size_t len);
void init_algo_aes();

ca_device_t d;

int test_multiple_pmt() {
    // adapter, sid, pmt_pid
    pmt_add(0, 100, 100);
    pmt_add(0, 200, 200);
    pmt_add(0, 300, 300);
    pmt_add(0, 400, 400);

    add_pmt_to_capmt(&d, get_pmt(0), 1);
    add_pmt_to_capmt(&d, get_pmt(1), 1);
    ASSERT(get_active_capmts(&d) == 1, "expected number of capmt ahould be 1");
    remove_pmt_from_device(&d, get_pmt(0));
    ASSERT(get_enabled_pmts_for_ca(&d) == 1, "expected capmt should be 1");
    // The partner keeps its place until a send compacts the CAPMT
    ASSERT(!PMT_ID_IS_VALID(d.capmt[0].pmt_id) && d.capmt[0].other_id[0] == 1,
           "only the partner should be active, in its place");

    ASSERT(add_pmt_to_capmt(&d, get_pmt(2), 0) == NULL, "failed adding PMT");

    return 0;
}

// Releasing a service is a CA_PMT for the same program with the command id
// set to not_selected, not a missing message.
int test_create_capmt_not_selected() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_caid(pmt, 0x0B00, 0x573, nullptr, 0);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);
    pmt_add_stream_pid(pmt, 0x502, 3, true, false);

    SCAPMT scapmt = {};
    scapmt.pmt_id = pmt_id;
    scapmt.other_id[0] = scapmt.other_id[1] = PMT_INVALID;
    scapmt.version = 2;
    scapmt.sid = 0x1234;

    uint8_t capmt[1500];
    int len = create_capmt(&scapmt, CLM_UPDATE, capmt, sizeof(capmt),
                           CA_PMT_CMD_ID_NOT_SELECTED, 0);

    ASSERT(len > 0, "create_capmt failed");
    hexdump("CAPMT: ", capmt, len);

    ASSERT(capmt[0] == CLM_UPDATE, "ca_pmt_list_management incorrect");
    int sid = (capmt[1] << 8) | capmt[2];
    ASSERT(sid == 0x1234, "program_number incorrect");
    ASSERT(capmt[11] == CA_PMT_CMD_ID_NOT_SELECTED,
           "stream PID 1 should be released");
    ASSERT(capmt[23] == CA_PMT_CMD_ID_NOT_SELECTED,
           "stream PID 2 should be released");

    return 0;
}

// The CAM is told about the release before the CAPMT is handed back.
int test_capmt_release_on_last_pmt() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    memset(dev.capmt, -1, sizeof(dev.capmt));
    dev.enabled = 1;
    dev.state = CA_STATE_INITIALIZED;
    dev.id = 0;
    dev.max_ca_pmt = 4;

    adapter ad = {};
    ad.id = 0;
    ca_devices[0] = &dev;

    int first = pmt_add(0, 0x300, 0x301);
    int second = pmt_add(0, 0x400, 0x401);
    SCAPMT *c1 = add_pmt_to_capmt(&dev, get_pmt(first), 1);
    SCAPMT *c2 = add_pmt_to_capmt(&dev, get_pmt(second), 1);
    ASSERT(c1 != c2, "the two PMTs should be in different CAPMTs");

    int version = c2->version;
    dvbca_del_pmt(&ad, get_pmt(second));
    ASSERT(!PMT_ID_IS_VALID(c2->pmt_id), "the CAPMT should have been released");
    ASSERT(c2->version == ((version + 1) & 0xF),
           "the release should be sent as a new version of the program");
    ASSERT(c1->pmt_id == first, "the other CAPMT should be left alone");

    ca_devices[0] = NULL;
    return 0;
}

// A new PMT takes an empty CAPMT first: packing restarts the running
// channel carried by the rewritten CAPMT.
int test_capmt_uses_empty_slots_first() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    memset(dev.capmt, -1, sizeof(dev.capmt));
    dev.enabled = 1;
    dev.multiple_pmt = 1;
    dev.max_ca_pmt = 4;

    int first = pmt_add(0, 500, 500);
    int second = pmt_add(0, 600, 600);

    SCAPMT *c1 = add_pmt_to_capmt(&dev, get_pmt(first), dev.multiple_pmt);
    ASSERT(c1 == dev.capmt, "the first PMT should use the first CAPMT");

    SCAPMT *c2 = add_pmt_to_capmt(&dev, get_pmt(second), dev.multiple_pmt);
    ASSERT(c2 == dev.capmt + 1,
           "the second PMT should use an empty CAPMT, not the one in use");
    ASSERT(dev.capmt[0].pmt_id == first &&
               !PMT_ID_IS_VALID(dev.capmt[0].other_id[0]),
           "the first CAPMT should be left alone");
    ASSERT(dev.capmt[1].pmt_id == second, "the second CAPMT should be used");

    // with every CAPMT taken, packing two PMTs together is the only option
    int third = pmt_add(0, 700, 700);
    int fourth = pmt_add(0, 800, 800);
    int fifth = pmt_add(0, 900, 900);
    add_pmt_to_capmt(&dev, get_pmt(third), dev.multiple_pmt);
    add_pmt_to_capmt(&dev, get_pmt(fourth), dev.multiple_pmt);
    SCAPMT *c5 = add_pmt_to_capmt(&dev, get_pmt(fifth), dev.multiple_pmt);
    ASSERT(c5 == dev.capmt, "the fifth PMT should be packed in the first "
                            "CAPMT once all of them are used");
    ASSERT(dev.capmt[0].other_id[0] == fifth, "expected the fifth PMT packed");

    // an update of a PMT keeps using the CAPMT it is already in
    ASSERT(add_pmt_to_capmt(&dev, get_pmt(second), dev.multiple_pmt) ==
               dev.capmt + 1,
           "an update should reuse the same CAPMT");

    return 0;
}

int test_create_capmt_single_clear() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);
    pmt_add_stream_pid(pmt, 0x502, 3, true, false);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt_id;
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x1234;

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len > 0, "create_capmt failed");
    hexdump("CAPMT: ", capmt, len);

    ASSERT(capmt[0] == CLM_ONLY, "ca_pmt_list_management incorrect");
    int sid = (capmt[1] << 8) | capmt[2];
    ASSERT(sid == 0x1234, "program_number incorrect");
    uint8_t version = (capmt[3] & 0x3E) >> 1;
    ASSERT(version == 1, "version incorrect");
    bool current_next_indicator = (capmt[3] & 1) == 1;
    ASSERT(current_next_indicator == true, "current next indicator wrong");
    int pi_len = (capmt[4] << 8) | capmt[5];
    ASSERT(pi_len == 0, "program info length incorrect");
    ASSERT(capmt[6] == 2, "stream PID 1 service type incorrect");
    ASSERT(capmt[11] == 3, "stream PID 2 service type incorrect");

    return 0;
}

// The CAPMT content hash ignores version and list-management but
// flips on any other byte, so identical updates are skipped.
int test_capmt_content_hash_masks_version_and_listmgmt() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);
    pmt_add_stream_pid(pmt, 0x502, 3, true, false);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt_id;
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x1234;

    uint8_t capmt[1500], other[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(len > 0, "create_capmt failed");
    uint8_t ver_byte = capmt[3];
    uint32_t hash = capmt_content_hash(capmt, len);
    ASSERT(hash != 0, "hash should be non-trivial");
    ASSERT(capmt_content_hash(capmt, len) == hash, "hash should be stable");
    ASSERT(capmt[3] == ver_byte, "hash must restore the version byte");

    memcpy(other, capmt, static_cast<size_t>(len));
    other[3] ^= 0x3E; // version bits only
    ASSERT(capmt_content_hash(other, len) == hash,
           "version-only change must not flip the hash");
    ASSERT(other[3] == (capmt[3] ^ 0x3E), "test setup broken");

    memcpy(other, capmt, static_cast<size_t>(len));
    other[3] ^= 0x01; // current/next bit is content, not version
    ASSERT(capmt_content_hash(other, len) != hash,
           "non-version bit change must flip the hash");

    memcpy(other, capmt, static_cast<size_t>(len));
    other[0] ^= 0xFF; // list management
    ASSERT(capmt_content_hash(other, len) == hash,
           "list management change must not flip the hash");
    ASSERT(other[0] == (capmt[0] ^ 0xFF), "test setup broken");

    int ulen = create_capmt(&scampt, CLM_UPDATE, other, sizeof(other),
                            CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(ulen == len, "ONLY and UPDATE builds must match in length");
    ASSERT(capmt_content_hash(other, ulen) == hash,
           "ONLY->UPDATE flip alone must not flip the hash");

    memcpy(other, capmt, static_cast<size_t>(len));
    other[len - 1] ^= 0xFF; // stream tail
    ASSERT(capmt_content_hash(other, len) != hash,
           "content change must flip the hash");

    return 0;
}

int test_create_capmt_single_pmt_scrambled() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_caid(pmt, 0x0B00, 0x573, nullptr, 0);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);
    pmt_add_stream_pid(pmt, 0x502, 3, true, false);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt_id;
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x1234;

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len > 0, "create_capmt failed");
    hexdump("CAPMT: ", capmt, len);

    // Descriptors should have been added on the stream-level, not program level
    int pi_len = (capmt[4] << 8) | capmt[5];
    ASSERT(pi_len == 0, "program info length incorrect");
    ASSERT(capmt[6] == 2, "stream PID 1 service type incorrect");
    int stream1_es_len = (capmt[9] << 8) | capmt[10];
    ASSERT(stream1_es_len == 7, "stream PID 1 ES info length incorrect");
    ASSERT(capmt[18] == 3, "stream PID 2 service type incorrect");
    int stream2_es_len = (capmt[21] << 8) | capmt[22];
    ASSERT(stream2_es_len == 7, "stream PID 1 ES info length incorrect");

    return 0;
}

// With ** every CAPMT carries up to 3 programs, packed evenly
int test_capmt_packs_three_pmts() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    memset(dev.capmt, -1, sizeof(dev.capmt));
    dev.enabled = 1;
    dev.multiple_pmt = 2;
    dev.max_ca_pmt = 2;

    int ids[7];
    for (int i = 0; i < 7; i++)
        ids[i] = pmt_add(0, 1000 + i, 1000 + i);

    for (int i = 0; i < 6; i++)
        ASSERT(add_pmt_to_capmt(&dev, get_pmt(ids[i]), dev.multiple_pmt) ==
                   dev.capmt + i % 2,
               "PMTs should alternate between the two CAPMTs");
    ASSERT(dev.capmt[0].pmt_id == ids[0] &&
               dev.capmt[0].other_id[0] == ids[2] &&
               dev.capmt[0].other_id[1] == ids[4],
           "first CAPMT should carry PMTs 0, 2 and 4");
    ASSERT(capmt_pmt_count(dev.capmt + 1) == 3, "second CAPMT should be full");
    ASSERT(get_enabled_pmts_for_ca(&dev) == 6, "expected 6 enabled PMTs");
    ASSERT(add_pmt_to_capmt(&dev, get_pmt(ids[6]), dev.multiple_pmt) == NULL,
           "a seventh PMT should not fit");

    // Removing the first program leaves its place empty
    remove_pmt_from_device(&dev, get_pmt(ids[0]));
    ASSERT(!PMT_ID_IS_VALID(dev.capmt[0].pmt_id) &&
               dev.capmt[0].other_id[0] == ids[2] &&
               dev.capmt[0].other_id[1] == ids[4],
           "partners should keep their places");

    // Removing a middle partner keeps the order of the rest
    remove_pmt_from_device(&dev, get_pmt(ids[3]));
    ASSERT(dev.capmt[1].pmt_id == ids[1] &&
               !PMT_ID_IS_VALID(dev.capmt[1].other_id[0]) &&
               dev.capmt[1].other_id[1] == ids[5],
           "middle partner should be removed in place");

    // The freed place is reused in place
    ASSERT(add_pmt_to_capmt(&dev, get_pmt(ids[6]), dev.multiple_pmt) ==
               dev.capmt,
           "a freed place should be reused");
    ASSERT(dev.capmt[0].pmt_id == ids[6], "PMT 6 should fill the first place");
    return 0;
}

// One '*' still packs at most 2 programs per CAPMT
int test_capmt_single_star_packs_two() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    memset(dev.capmt, -1, sizeof(dev.capmt));
    dev.enabled = 1;
    dev.multiple_pmt = 1;
    dev.max_ca_pmt = 1;

    int first = pmt_add(0, 1100, 1100), second = pmt_add(0, 1101, 1101),
        third = pmt_add(0, 1102, 1102);
    ASSERT(add_pmt_to_capmt(&dev, get_pmt(first), 1) == dev.capmt, "first PMT");
    ASSERT(add_pmt_to_capmt(&dev, get_pmt(second), 1) == dev.capmt,
           "packed PMT");
    ASSERT(add_pmt_to_capmt(&dev, get_pmt(third), 1) == NULL,
           "a third PMT should not fit with a single '*'");
    return 0;
}

// A CAPMT with 3 programs lists the streams of all of them
int test_create_capmt_three_pmts() {
    int p[3];
    for (int i = 0; i < 3; i++) {
        p[i] = pmt_add(0, 0x300 + i, 0x310 + i);
        SPMT *pmt = get_pmt(p[i]);
        pmt_add_caid(pmt, 0x0664, 0x700 + i, nullptr, 0);
        pmt_add_stream_pid(pmt, 0x800 + i * 0x10, 2, false, true);
        pmt_add_stream_pid(pmt, 0x801 + i * 0x10, 3, true, false);
    }
    SCAPMT scapmt = {};
    scapmt.pmt_id = p[0];
    scapmt.other_id[0] = p[1];
    scapmt.other_id[1] = p[2];
    scapmt.version = 1;
    scapmt.sid = 0x1234;

    uint8_t capmt[1500];
    int len = create_capmt(&scapmt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(len > 0, "create_capmt failed");
    hexdump("CAPMT: ", capmt, len);

    // 6 bytes header, then 12 bytes per stream (5 + 7 ES info)
    ASSERT_EQUAL(len, 6 + 6 * 12, "expected 6 streams in the CAPMT");
    for (int i = 0; i < 6; i++) {
        int pid = ((capmt[6 + i * 12 + 1] & 0x1F) << 8) | capmt[6 + i * 12 + 2];
        int ecm =
            ((capmt[6 + i * 12 + 10] & 0x1F) << 8) | capmt[6 + i * 12 + 11];
        ASSERT_EQUAL(pid, 0x800 + (i / 2) * 0x10 + i % 2, "stream pid order");
        ASSERT_EQUAL(ecm, 0x700 + i / 2, "each stream keeps its own ECM pid");
    }
    return 0;
}

int test_create_capmt_multiple_pmt_scrambled() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_caid(pmt, 0x0B00, 0x573, nullptr, 0);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);
    pmt_add_stream_pid(pmt, 0x502, 3, true, false);

    pmt_id = pmt_add(0, 0x200, 0x201);
    SPMT *other = get_pmt(pmt_id);
    ASSERT(other, "PMT not found");
    pmt_add_caid(other, 0x0B01, 0xABC, nullptr, 0);
    pmt_add_stream_pid(other, 0x601, 2, false, true);
    pmt_add_stream_pid(other, 0x602, 3, true, false);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt->id;
    scampt.other_id[0] = other->id;
    scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x1234;

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len > 0, "create_capmt failed");
    hexdump("CAPMT: ", capmt, len);

    // Descriptors should have been added on the stream-level, not program level
    int pi_len = (capmt[4] << 8) | capmt[5];
    ASSERT(pi_len == 0, "program info length incorrect");
    ASSERT(capmt[6] == 2, "stream PID 1 service type incorrect");
    int stream1_es_len = (capmt[9] << 8) | capmt[10];
    ASSERT(stream1_es_len == 7, "stream PID 1 ES info length incorrect");
    ASSERT(capmt[18] == 3, "stream PID 2 service type incorrect");
    int stream2_es_len = (capmt[21] << 8) | capmt[22];
    ASSERT(stream2_es_len == 7, "stream PID 1 ES info length incorrect");

    // Stream PIDs from other PMT should be present too
    ASSERT(capmt[30] == 2, "stream PID 3 service type incorrect");
    int stream3_es_len = (capmt[33] << 8) | capmt[34];
    ASSERT(stream3_es_len == 7, "stream PID 3 ES info length incorrect");
    ASSERT(capmt[42] == 3, "stream PID 3 service type incorrect");
    int stream4_es_len = (capmt[45] << 8) | capmt[46];
    ASSERT(stream4_es_len == 7, "stream PID 4 ES info length incorrect");
    return 0;
}

int test_create_capmt_different_listmgmt() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt_id;
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x1234;

    uint8_t capmt[1500];
    int len;

    // Test CLM_FIRST
    len = create_capmt(&scampt, CLM_FIRST, capmt, sizeof(capmt),
                       CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(len > 0, "create_capmt failed for CLM_FIRST");
    ASSERT(capmt[0] == CLM_FIRST, "listmgmt should be CLM_FIRST");

    // Test CLM_LAST
    len = create_capmt(&scampt, CLM_LAST, capmt, sizeof(capmt),
                       CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(len > 0, "create_capmt failed for CLM_LAST");
    ASSERT(capmt[0] == CLM_LAST, "listmgmt should be CLM_LAST");

    // Test CLM_ADD
    len = create_capmt(&scampt, CLM_ADD, capmt, sizeof(capmt),
                       CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(len > 0, "create_capmt failed for CLM_ADD");
    ASSERT(capmt[0] == CLM_ADD, "listmgmt should be CLM_ADD");

    // Test CLM_UPDATE
    len = create_capmt(&scampt, CLM_UPDATE, capmt, sizeof(capmt),
                       CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(len > 0, "create_capmt failed for CLM_UPDATE");
    ASSERT(capmt[0] == CLM_UPDATE, "listmgmt should be CLM_UPDATE");

    // Test CLM_MORE
    len = create_capmt(&scampt, CLM_MORE, capmt, sizeof(capmt),
                       CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(len > 0, "create_capmt failed for CLM_MORE");
    ASSERT(capmt[0] == CLM_MORE, "listmgmt should be CLM_MORE");

    return 0;
}

int test_create_capmt_different_cmd_ids() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_caid(pmt, 0x0B00, 0x573, nullptr, 0);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt_id;
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x1234;

    uint8_t capmt[1500];
    int len;

    // Test CMD_ID_OK_MMI
    len =
        create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt), CMD_ID_OK_MMI, 0);
    ASSERT(len > 0, "create_capmt failed for CMD_ID_OK_MMI");
    // cmd_id is at position 11 (after stream type, pid, and es_info_length)
    ASSERT(capmt[11] == CMD_ID_OK_MMI, "cmd_id should be CMD_ID_OK_MMI");

    // Test CMD_ID_QUERY
    len =
        create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt), CMD_ID_QUERY, 0);
    ASSERT(len > 0, "create_capmt failed for CMD_ID_QUERY");
    ASSERT(capmt[11] == CMD_ID_QUERY, "cmd_id should be CMD_ID_QUERY");

    // Test CMD_ID_NOT_SELECTED
    len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                       CMD_ID_NOT_SELECTED, 0);
    ASSERT(len > 0, "create_capmt failed for CMD_ID_NOT_SELECTED");
    ASSERT(capmt[11] == CMD_ID_NOT_SELECTED,
           "cmd_id should be CMD_ID_NOT_SELECTED");

    return 0;
}

int test_create_capmt_invalid_pmt() {
    SCAPMT scampt = {};
    scampt.pmt_id = 9999; // invalid PMT ID
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x1234;

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len == 1, "create_capmt should return 1 (error) for invalid PMT");

    return 0;
}

int test_create_capmt_max_version() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt_id;
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 15; // max 4-bit version
    scampt.sid = 0x1234;

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len > 0, "create_capmt failed");
    uint8_t version = (capmt[3] & 0x3E) >> 1;
    ASSERT(version == 15, "version should be 15");

    return 0;
}

int test_create_capmt_large_sid() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt_id;
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0xFFFF; // max 16-bit SID

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len > 0, "create_capmt failed");
    int sid = (capmt[1] << 8) | capmt[2];
    ASSERT(sid == 0xFFFF, "SID should be 0xFFFF");

    return 0;
}

int test_create_capmt_both_pmt_and_other_with_caids() {
    // Both PMTs have CAIDs - basic test case
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    for (int i = 0; i < 8; i++) {
        pmt_add_caid(pmt, 0x0B00 + i, 0x570 + i, nullptr, 0);
    }
    pmt_add_stream_pid(pmt, 0x501, 2, false, true);
    pmt_add_stream_pid(pmt, 0x502, 3, true, false);

    int other_pmt_id = pmt_add(0, 0x200, 0x201);
    SPMT *other = get_pmt(other_pmt_id);
    for (int i = 0; i < 8; i++) {
        pmt_add_caid(other, 0x0C00 + i, 0x670 + i, nullptr, 0);
    }
    pmt_add_stream_pid(other, 0x601, 2, false, true);
    pmt_add_stream_pid(other, 0x602, 3, true, false);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt->id;
    scampt.other_id[0] = other->id;
    scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x1234;

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len > 0, "create_capmt failed");
    ASSERT(len < 1500, "CAPMT exceeds 1500 bytes");
    hexdump("CAPMT both PMT and other with 8 CAIDs each: ", capmt, len);

    LOG("CAPMT size with 4 streams and 16 CAIDs total: %d bytes", len);

    // Header checks
    ASSERT(capmt[0] == CLM_ONLY, "ca_pmt_list_management incorrect");
    int sid = (capmt[1] << 8) | capmt[2];
    ASSERT(sid == 0x1234, "program_number incorrect");

    return 0;
}

int test_create_capmt_both_pmt_and_other_many_streams() {
    // Both PMTs with many streams and CAIDs
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    for (int i = 0; i < 10; i++) {
        pmt_add_caid(pmt, 0x0B00 + i, 0x570 + i, nullptr, 0);
    }
    for (int i = 0; i < 8; i++) {
        pmt_add_stream_pid(pmt, 0x500 + i, (i % 2 == 0) ? 2 : 3, (i % 2 == 1),
                           (i % 2 == 0));
    }

    int other_pmt_id = pmt_add(0, 0x200, 0x201);
    SPMT *other = get_pmt(other_pmt_id);
    for (int i = 0; i < 10; i++) {
        pmt_add_caid(other, 0x0C00 + i, 0x670 + i, nullptr, 0);
    }
    for (int i = 0; i < 8; i++) {
        pmt_add_stream_pid(other, 0x600 + i, (i % 2 == 0) ? 2 : 3, (i % 2 == 1),
                           (i % 2 == 0));
    }

    SCAPMT scampt = {};
    scampt.pmt_id = pmt->id;
    scampt.other_id[0] = other->id;
    scampt.other_id[1] = PMT_INVALID;
    scampt.version = 5;
    scampt.sid = 0xABCD;

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len > 0, "create_capmt failed");
    ASSERT(len < 1500, "CAPMT must be smaller than 1500 bytes");
    hexdump("CAPMT with 16 streams and 20 CAIDs: ", capmt, len);

    LOG("CAPMT size with 16 streams and 20 CAIDs total: %d bytes", len);

    return 0;
}

int test_create_capmt_size_near_limit() {
    // Stress test: maximize size while staying under 1500 bytes
    // Each stream gets all CAIDs, so we need to balance streams vs CAIDs
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    // Add 10 CAIDs to primary PMT
    for (int i = 0; i < 10; i++) {
        pmt_add_caid(pmt, 0x0B00 + i, 0x570 + i, nullptr, 0);
    }
    // Add 11 streams to primary PMT
    for (int i = 0; i < 11; i++) {
        pmt_add_stream_pid(pmt, 0x500 + i, (i % 2 == 0) ? 2 : 3, (i % 2 == 1),
                           (i % 2 == 0));
    }

    int other_pmt_id = pmt_add(0, 0x200, 0x201);
    SPMT *other = get_pmt(other_pmt_id);
    // Add 10 CAIDs to other PMT
    for (int i = 0; i < 10; i++) {
        pmt_add_caid(other, 0x0C00 + i, 0x670 + i, nullptr, 0);
    }
    // Add 11 streams to other PMT
    for (int i = 0; i < 11; i++) {
        pmt_add_stream_pid(other, 0x600 + i, (i % 2 == 0) ? 2 : 3, (i % 2 == 1),
                           (i % 2 == 0));
    }

    SCAPMT scampt = {};
    scampt.pmt_id = pmt->id;
    scampt.other_id[0] = other->id;
    scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x9999;

    uint8_t capmt[1500];
    int len = create_capmt(&scampt, CLM_ONLY, capmt, sizeof(capmt),
                           CMD_ID_OK_DESCRAMBLING, 0);

    ASSERT(len > 0, "create_capmt failed");
    ASSERT(len < 1500, "CAPMT must be smaller than 1500 bytes");
    ASSERT(len > 1200, "CAPMT should be close to 1500 bytes limit");

    LOG("CAPMT size with 22 streams and 20 CAIDs total: %d bytes", len);

    return 0;
}

// A CAPMT that does not fit must truncate, never overrun its buffer.
int test_create_capmt_respects_length() {
    int pmt_id = pmt_add(0, 0x100, 0x101);
    SPMT *pmt = get_pmt(pmt_id);
    uint8_t priv[64];
    memset(priv, 0xAB, sizeof(priv));
    for (int i = 0; i < MAX_CAID; i++)
        pmt_add_caid(pmt, 0x0B00 + i, 0x570 + i, priv, sizeof(priv));
    for (int i = 0; i < 20; i++)
        pmt_add_stream_pid(pmt, 0x500 + i, 2, false, true);

    SCAPMT scampt = {};
    scampt.pmt_id = pmt->id;
    scampt.other_id[0] = scampt.other_id[1] = PMT_INVALID;
    scampt.version = 1;
    scampt.sid = 0x9999;
    uint8_t capmt[128];
    memset(capmt, 0xAA, sizeof(capmt));
    int len =
        create_capmt(&scampt, CLM_ONLY, capmt, 40, CMD_ID_OK_DESCRAMBLING, 0);
    ASSERT(len > 0 && len <= 40, "CAPMT must respect its length");
    return 0;
}

int test_get_authdata_filename() {
    const char *expected_file_name = "/tmp/ci_auth_Conax_CSP_CIPLUS_CAM_4.bin";
    char actual_filename[FILENAME_MAX];
    get_authdata_filename(actual_filename, sizeof(actual_filename), 4,
                          "Conax CSP CIPLUS CAM");
    LOG("Expected file name: %s", expected_file_name)
    LOG("File name: %s", actual_filename);
    ASSERT(strcmp(actual_filename, expected_file_name) == 0,
           "Auth data filename mismatch");

    return 0;
}

int test_get_ca_caids_string() {
    char caid_string[64];
    ca_devices[0] = alloc_ca_device();

    // No CAIDs
    ca_devices[0]->caids = 0;
    get_ca_caids_string(0, caid_string, 64);
    LOG("CAID string: %s", caid_string);
    ASSERT(strcmp(caid_string, "") == 0, "invalid empty CAID string");

    // One CAID
    ca_devices[0]->caids = 1;
    ca_devices[0]->caid[0] = 0x0B00;
    get_ca_caids_string(0, caid_string, 64);
    LOG("CAID string: %s", caid_string);
    ASSERT(strcmp(caid_string, "0B00") == 0, "invalid single CAID string");

    // Multiple CAIDs
    ca_devices[0]->caids = 3;
    ca_devices[0]->caid[1] = 0x0B01;
    ca_devices[0]->caid[2] = 0x0B02;
    get_ca_caids_string(0, caid_string, 64);
    LOG("CAID string: %s", caid_string);
    ASSERT(strcmp(caid_string, "0B00, 0B01, 0B02") == 0,
           "invalid single CAID string");

    free(ca_devices[0]);
    ca_devices[0] = nullptr;

    return 0;
}

int test_set_ca_channels_parsing() {
    for (int i = 0; i < MAX_ADAPTERS; ++i) {
        ca_devices[i] = nullptr;
    }

    char config[] = "0:*2-0B00-0500";
    set_ca_channels(config);

    ASSERT(ca_devices[0] != nullptr, "Expected ca_devices[0] to be allocated");
    ASSERT(ca_devices[0]->multiple_pmt == 1, "Expected multiple_pmt to be 1");
    ASSERT(ca_devices[0]->max_ca_pmt == 2, "Expected max_ca_pmt to be 2");
    ASSERT(ca_devices[0]->caids == 2, "Expected 2 CAIDs to be parsed");
    ASSERT(ca_devices[0]->caid[0] == 0x0B00,
           "Expected first CAID to be 0x0B00");
    ASSERT(ca_devices[0]->has_forced_caids == 1,
           "Expected has_forced_caids to be 1");

    free(ca_devices[0]);
    ca_devices[0] = nullptr;

    char config_wide[] = "1:2-10900-0500";
    set_ca_channels(config_wide);
    ASSERT_EQUAL(ca_devices[1]->caids, 1, "CAID over 16 bits skipped");
    ASSERT_EQUAL(ca_devices[1]->caid[0], 0x0500, "Valid CAID kept");
    free(ca_devices[1]);
    ca_devices[1] = nullptr;

    // ** packs 3 programs per CAPMT; more stars are capped
    char config3[] = "8:**2";
    set_ca_channels(config3);
    ASSERT(ca_devices[8] && ca_devices[8]->multiple_pmt == 2 &&
               ca_devices[8]->max_ca_pmt == 2,
           "Expected 2 CAPMTs with 3 PMTs each");
    ca_devices[8]->enabled = 1;
    ASSERT_EQUAL(get_max_pmt_for_ca(8), 6, "Expected 6 channels on CA 8");
    free(ca_devices[8]);
    ca_devices[8] = nullptr;

    char config4[] = "8:****1";
    set_ca_channels(config4);
    ASSERT(ca_devices[8] &&
               ca_devices[8]->multiple_pmt == MAX_PMT_PER_CAPMT - 1,
           "Expected the number of stars to be capped");
    free(ca_devices[8]);
    ca_devices[8] = nullptr;

    // Test MAX_CAID bounds protection
    char config_overflow[] =
        "0:*2-0100-0200-0300-0400-0500-0600-0700-0800-0900-0A00-0B00-0C00-0D00-"
        "0E00-0F00-1000-1100-1200-1300-1400-1500-1600";
    set_ca_channels(config_overflow);
    ASSERT(ca_devices[0] != nullptr,
           "Expected ca_devices[0] to be allocated on overflow test");
    ASSERT(ca_devices[0]->caids == MAX_CAID,
           "Expected caids to be clamped to MAX_CAID");
    ASSERT(ca_devices[0]->caid[MAX_CAID - 1] == 0x1400,
           "Expected 20th CAID to be 0x1400");

    free(ca_devices[0]);
    ca_devices[0] = nullptr;

    return 0;
}

// A CA that only counts how often a PMT is released on it
static int fake_ca_del_calls;
static int fake_ca_add_pmt(adapter *ad, SPMT *pmt, int update) {
    (void)ad;
    (void)pmt;
    (void)update;
    return TABLES_RESULT_OK;
}
static int fake_ca_del_pmt(adapter *, SPMT *) {
    fake_ca_del_calls++;
    return TABLES_RESULT_OK;
}
static SCA_op fake_ca_op = {.ca_add_pid = NULL,
                            .ca_del_pid = NULL,
                            .ca_add_pmt = fake_ca_add_pmt,
                            .ca_del_pmt = fake_ca_del_pmt,
                            .ca_init_dev = NULL,
                            .ca_close_dev = NULL,
                            .ca_ts = NULL,
                            .ca_cat = nullptr};

// pmt_add_caid() clears ca_mask to force a re-send. A PMT stopped before that
// re-send happens must still be released on the CA that holds it (#1442)
extern int pmt_del(int id);

int test_close_pmt_after_caid_update() {
    uint8_t priv[1] = {0};
    adapter ad = {};
    ad.enabled = 1;
    ad.id = 5;
    ad.type = ADAPTER_DVB;
    a[5] = &ad;

    int ica = add_ca(&fake_ca_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ASSERT(ca[ica].op.load() == &fake_ca_op, "add_ca did not publish the op");
    ad.ca_mask = 1 << ica;

    int id = pmt_add(ad.id, 0x2000, 0x2001);
    ASSERT(id >= 0, "could not create the PMT");
    SPMT *pmt = get_pmt(id);
    pmt_add_caid(pmt, 0x0664, 0x1F06, priv, 0);
    send_pmt_to_cas(&ad, pmt);
    ASSERT(pmt->ca_mask & (1 << ica), "PMT was not sent to the CA");

    // a new CA descriptor turns up, the PMT is due for a re-send ...
    pmt_add_caid(pmt, 0x06EE, 0x1F07, priv, 0);
    ASSERT_EQUAL(pmt->ca_mask, 0, "pmt_add_caid() expected to clear ca_mask");

    // ... but it is stopped before the re-send
    fake_ca_del_calls = 0;
    close_pmt_for_cas(&ad, pmt);
    ASSERT_EQUAL(fake_ca_del_calls, 1,
                 "the CA holding the PMT was not told that it stopped");
    ASSERT_EQUAL(pmt->ca_registered_mask, 0,
                 "the CA registration was not cleared");

    // nothing left to release
    close_pmt_for_cas(&ad, pmt);
    ASSERT_EQUAL(fake_ca_del_calls, 1, "the PMT was released twice");

    pmt_del(id);
    del_ca(&fake_ca_op);
    a[5] = nullptr;
    return 0;
}

// Fake CAM slot for testing the reset-and-wait policy.
static int fake_resets;
static int fake_queries_until_ready;
static int fake_present;
static int fake_fail_reset;
static int fake_fail_info;

static int fake_ca_reset(int fd) {
    (void)fd;
    fake_resets++;
    return fake_fail_reset ? -1 : 0;
}

static int fake_ca_slot_info(int fd, struct ca_slot_info *info) {
    (void)fd;
    if (fake_fail_info)
        return -1;
    info->type = CA_CI_LINK;
    info->flags = 0;
    if (fake_present)
        info->flags |= CA_CI_MODULE_PRESENT;
    if (fake_queries_until_ready <= 0)
        info->flags |= CA_CI_MODULE_READY;
    else
        fake_queries_until_ready--;
    return 0;
}

static void fake_ca_sleep(int ms) { (void)ms; }

static void reset_fake_cam(int present, int queries_until_ready) {
    fake_resets = 0;
    fake_present = present;
    fake_queries_until_ready = queries_until_ready;
    fake_fail_reset = 0;
    fake_fail_info = 0;
}

int test_ca_reset_ready_immediately() {
    struct ca_slot_info info;
    reset_fake_cam(1, 0);
    int rv = ca_reset_and_wait_ready(-1, &info, 4, 3, 10, fake_ca_reset,
                                     fake_ca_slot_info, fake_ca_sleep);
    ASSERT_EQUAL(rv, 0, "expected ready");
    ASSERT_EQUAL(fake_resets, 1, "expected a single reset");
    return 0;
}

// A CAM that misses the first reset becomes ready after a retry.
int test_ca_reset_retries_present_module() {
    struct ca_slot_info info;
    reset_fake_cam(1, 25);
    int rv = ca_reset_and_wait_ready(-1, &info, 4, 3, 10, fake_ca_reset,
                                     fake_ca_slot_info, fake_ca_sleep);
    ASSERT_EQUAL(rv, 0, "expected ready after retry");
    ASSERT_EQUAL(fake_resets, 3, "expected resets until ready");
    return 0;
}

// No module in the slot: fail fast without further resets.
int test_ca_reset_no_module_no_retry() {
    struct ca_slot_info info;
    reset_fake_cam(0, 1000000);
    int rv = ca_reset_and_wait_ready(-1, &info, 4, 3, 10, fake_ca_reset,
                                     fake_ca_slot_info, fake_ca_sleep);
    ASSERT_EQUAL(rv, 1, "expected timeout");
    ASSERT_EQUAL(fake_resets, 1, "expected no retry without a module");
    return 0;
}

// A stuck module exhausts all attempts and then gives up.
int test_ca_reset_gives_up_after_attempts() {
    struct ca_slot_info info;
    reset_fake_cam(1, 1000000);
    int rv = ca_reset_and_wait_ready(-1, &info, 4, 3, 10, fake_ca_reset,
                                     fake_ca_slot_info, fake_ca_sleep);
    ASSERT_EQUAL(rv, 1, "expected timeout");
    ASSERT_EQUAL(fake_resets, 3, "expected all attempts used");
    return 0;
}

int test_ca_reset_io_error() {
    struct ca_slot_info info;
    reset_fake_cam(1, 0);
    fake_fail_info = 1;
    ASSERT_EQUAL(ca_reset_and_wait_ready(-1, &info, 4, 3, 10, fake_ca_reset,
                                         fake_ca_slot_info, fake_ca_sleep),
                 -1, "expected io error from slot info");
    reset_fake_cam(1, 0);
    fake_fail_reset = 1;
    ASSERT_EQUAL(ca_reset_and_wait_ready(-1, &info, 4, 3, 10, fake_ca_reset,
                                         fake_ca_slot_info, fake_ca_sleep),
                 -1, "expected io error from reset");
    return 0;
}

// A reconnect is due only for an enabled, down device
// whose fixed retry interval has elapsed.
int test_ca_reconnect_due() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    ASSERT(!ca_reconnect_due(NULL, 1000), "null device not due");
    dev.fd = -1;
    ASSERT(!ca_reconnect_due(&dev, 1000), "disabled device not due");
    dev.enabled = 1;
    dev.fd = 5;
    ASSERT(!ca_reconnect_due(&dev, 1000), "live device not due");
    dev.fd = -1;
    dev.reconnect_next_try = 2000;
    ASSERT(!ca_reconnect_due(&dev, 1000), "interval not elapsed");
    ASSERT(ca_reconnect_due(&dev, 2000), "due at the deadline");
    ASSERT(ca_reconnect_due(&dev, 9000), "due after the deadline");
    return 0;
}

// Teardown drops volatile CAM state but keeps the device enabled
// so the reconnect poller picks it up again.
int test_ca_teardown_releases_pmts() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    memset(dev.capmt, -1, sizeof(dev.capmt));
    dev.enabled = 1;
    dev.max_ca_pmt = MAX_CA_PMT;
    dev.state = CA_STATE_INITIALIZED;
    dev.fd = 42;
    dev.sock = 43;
    dev.id = 2;
    dev.caids = 3;
    dev.poll_fails = 2;
    dev.datetime_next_send = 1234;
    dev.pending_tag = TAG_CA_INFO_ENQUIRY;
    dev.pending_session = 3;
    dev.pending_since = 999;
    dev.sessions[0].handler.resource = 0x1234;
    dev.sessions[0].session_number = 7;
    memset(dev.key, 0xAB, sizeof(dev.key));
    memset(dev.iv, 0xCD, sizeof(dev.iv));

    int first = pmt_add(0, 0x500, 0x501);
    int second = pmt_add(0, 0x600, 0x601);
    dev.capmt[0].pmt_id = first;
    dev.capmt[0].other_id[0] = second;
    int mask = 1 << dvbca_id;
    for (int id : {first, second}) {
        SPMT *pmt = get_pmt(id);
        ASSERT(pmt, "PMT not found");
        pmt->ca_mask = mask | 0x40;
        pmt->ca_registered_mask = mask | 0x40;
        pmt->disabled_ca_mask = mask | 0x40;
        pmt->update_cw = 0;
    }

    ca_teardown(&dev);

    ASSERT_EQUAL(dev.enabled, 1, "enabled stays sticky");
    ASSERT_EQUAL(dev.state, CA_STATE_INACTIVE, "state reset");
    ASSERT_EQUAL(dev.fd, -1, "fd reset");
    ASSERT_EQUAL(dev.sock, -1, "sock reset");
    ASSERT_EQUAL(dev.caids, 0u, "caids cleared");
    ASSERT_EQUAL(dev.poll_fails, 0, "poll fails cleared");
    ASSERT_EQUAL(dev.datetime_next_send, 0, "datetime resend due");
    ASSERT_EQUAL(dev.pending_tag, 0, "pending tag cleared");
    ASSERT_EQUAL(dev.pending_session, 0, "pending session cleared");
    ASSERT_EQUAL(dev.pending_since, -1, "pending anchor cleared");
    for (int i = 0; i < MAX_SESSIONS; i++)
        ASSERT(dev.sessions[i].handler.resource == 0 &&
                   dev.sessions[i].session_number == 0,
               "sessions cleared");
    static const uint8_t zero_key[2][16] = {};
    ASSERT(memcmp(dev.key, zero_key, sizeof(dev.key)) == 0 &&
               memcmp(dev.iv, zero_key, sizeof(dev.iv)) == 0,
           "keys cleared");
    for (int i = 0; i < MAX_CA_PMT; i++)
        ASSERT(!PMT_ID_IS_VALID(dev.capmt[i].pmt_id) &&
                   !PMT_ID_IS_VALID(dev.capmt[i].other_id[0]),
               "capmt table wiped");
    for (int id : {first, second}) {
        SPMT *pmt = get_pmt(id);
        ASSERT_EQUAL(pmt->ca_mask, 0x40, "pmt released for resend");
        ASSERT_EQUAL(pmt->ca_registered_mask, 0x40, "registration cleared");
        ASSERT_EQUAL(pmt->disabled_ca_mask, 0x40, "disabled bit cleared");
        ASSERT_EQUAL(pmt->update_cw, 1, "stale cw disabled");
    }
    // Idempotent and NULL-safe: a second teardown changes nothing.
    ca_teardown(&dev);
    ASSERT_EQUAL(dev.state, CA_STATE_INACTIVE, "second teardown stable");
    ca_teardown(NULL);
    ca_release_pmts(NULL);
    return 0;
}

int test_ca_close_null_safe() {
    ASSERT_EQUAL(ca_close(NULL), 0, "null socket");
    sockets s{};
    s.sid = -1;
    ASSERT_EQUAL(ca_close(&s), 0, "negative sid");
    s.sid = MAX_ADAPTERS;
    ASSERT_EQUAL(ca_close(&s), 0, "sid out of range");
    s.sid = 9;
    ca_device_t *saved = ca_devices[9];
    ca_devices[9] = NULL;
    ASSERT_EQUAL(ca_close(&s), 0, "no device");

    // Happy path: the current socket tears the device down.
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    memset(dev.capmt, -1, sizeof(dev.capmt));
    dev.enabled = 1;
    dev.state = CA_STATE_INITIALIZED;
    dev.fd = 42;
    dev.sock = 41;
    dev.sessions[0].handler.resource = 0x1234;
    memset(dev.key, 0xAB, sizeof(dev.key));
    ca_devices[9] = &dev;
    s.id = 41;
    ASSERT_EQUAL(ca_close(&s), 0, "close runs teardown");
    ASSERT_EQUAL(dev.state, CA_STATE_INACTIVE, "state reset");
    ASSERT_EQUAL(dev.fd, -1, "fd reset");
    ASSERT_EQUAL(dev.sock, -1, "sock reset");
    ASSERT_EQUAL(dev.enabled, 1, "enabled stays sticky");
    ASSERT_EQUAL(dev.sessions[0].handler.resource, 0, "sessions cleared");
    static const uint8_t zero_key[2][16] = {};
    ASSERT(memcmp(dev.key, zero_key, sizeof(dev.key)) == 0, "keys cleared");

    // Stale generation: an old socket must not wipe the new state.
    dev.state = CA_STATE_INITIALIZED;
    dev.sock = 43;
    ASSERT_EQUAL(ca_close(&s), 0, "stale close skipped");
    ASSERT_EQUAL(dev.state, CA_STATE_INITIALIZED, "new state kept");
    ca_devices[9] = saved;
    return 0;
}

// A disconnected but enabled CA counts as initializing so PMTs
// keep retrying instead of being disabled while it reconnects.
int test_is_ca_initializing_reconnect_pending() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    ca_device_t *saved = ca_devices[7];
    ca_devices[7] = &dev;
    dev.enabled = 1;
    dev.state = CA_STATE_INACTIVE;
    ASSERT_EQUAL(is_ca_initializing(7), 1, "reconnect pending retries");
    dev.state = CA_STATE_ACTIVE;
    ASSERT_EQUAL(is_ca_initializing(7), 1, "activating retries");
    dev.state = CA_STATE_INITIALIZED;
    ASSERT_EQUAL(is_ca_initializing(7), 0, "initialized runs");
    dev.enabled = 0;
    dev.state = CA_STATE_INACTIVE;
    ASSERT_EQUAL(is_ca_initializing(7), 0, "disabled skips");
    ca_devices[7] = NULL;
    ASSERT_EQUAL(is_ca_initializing(7), 0, "missing device skips");
    ASSERT_EQUAL(is_ca_initializing(-1), 0, "negative index skips");
    ASSERT_EQUAL(is_ca_initializing(MAX_ADAPTERS), 0, "index over range skips");
    ca_devices[7] = saved;
    return 0;
}

// Slot flags decide presence: present or ready proceeds, empty defers.
int test_ca_slot_has_module() {
    struct ca_slot_info info;
    memset(&info, 0, sizeof(info));
    ASSERT(!ca_slot_has_module(NULL), "null has no module");
    ASSERT(!ca_slot_has_module(&info), "empty slot defers");
    info.flags = CA_CI_MODULE_PRESENT;
    ASSERT(ca_slot_has_module(&info), "present proceeds");
    info.flags = CA_CI_MODULE_READY;
    ASSERT(ca_slot_has_module(&info), "ready proceeds");
    return 0;
}

// Failed init drops the handle but stays enabled for the poller.
int test_ca_init_failed() {
    ASSERT_EQUAL(ca_init_failed(NULL), TABLES_RESULT_ERROR_RETRY,
                 "null retries");
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.fd = -1;
    dev.sock = 5;
    dev.state = CA_STATE_ACTIVE;
    ASSERT_EQUAL(ca_init_failed(&dev), TABLES_RESULT_ERROR_RETRY, "retry");
    ASSERT_EQUAL(dev.enabled, 1, "stays enabled");
    ASSERT_EQUAL(dev.fd, -1, "fd dropped");
    ASSERT_EQUAL(dev.sock, -1, "sock dropped");
    ASSERT_EQUAL(dev.state, CA_STATE_INACTIVE, "state reset");

    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for fd cleanup");
    dev.fd = fds[1];
    ASSERT_EQUAL(ca_init_failed(&dev), TABLES_RESULT_ERROR_RETRY,
                 "open fd retries");
    ASSERT_EQUAL(dev.fd, -1, "open fd dropped");
    ASSERT(fcntl(fds[1], F_GETFL) == -1 && errno == EBADF, "fd really closed");
    close(fds[0]);
    return 0;
}

// The poller skips future/disabled devices and re-arms failures.
int test_ca_reconnect_poller() {
    adapter ad = {};
    ad.id = 60;
    ad.pa = 99;
    ad.type = ADAPTER_DVB;
    ad.enabled = 1;
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.enabled = 1;
    dev.fd = -1;
    adapter *saved_a = a[60];
    ca_device_t *saved_c = ca_devices[60];
    a[60] = &ad;
    ca_devices[60] = &dev;

    int64_t next = getTick() + 60000;
    dev.reconnect_next_try = next;
    ca_reconnect(NULL);
    ASSERT_EQUAL(dev.reconnect_next_try, next, "future interval skipped");

    ad.enabled = 0;
    dev.reconnect_next_try = 0;
    ca_reconnect(NULL);
    ASSERT_EQUAL(dev.reconnect_next_try, 0, "disabled adapter skipped");
    ad.enabled = 1;

    int64_t before = getTick();
    ca_reconnect(NULL); // open fails: no /dev/dvb/adapter99 node
    ASSERT(dev.reconnect_next_try >= before + CA_RECONNECT_INTERVAL_MS,
           "failure re-arms the timer");
    ASSERT(dev.reconnect_next_try <= getTick() + CA_RECONNECT_INTERVAL_MS,
           "re-arm is one interval out");

    a[60] = saved_a;
    ca_devices[60] = saved_c;
    return 0;
}

// Keepalive failures count to a close; any success resets the count.
int test_ca_keepalive_counts_failures() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    ca_device_t *saved = ca_devices[61];
    ca_devices[61] = &dev;
    dev.enabled = 1;
    dev.state = CA_STATE_ACTIVE;
    dev.fd = -1; // every write fails without an EIO close (EBADF)
    int sp[2];
    ASSERT(pipe(sp) == 0, "pipe for close observation");
    int id = sockets_add(sp[0], NULL, 61, TYPE_TCP, NULL, NULL, NULL);
    ASSERT(id >= 0, "socket added");
    dev.sock = id;
    sockets ss{};
    ss.sid = 61;
    ca_timeout(&ss);
    ASSERT_EQUAL(dev.poll_fails, 1, "first failure counts");
    ca_timeout(&ss);
    ASSERT_EQUAL(dev.poll_fails, 2, "second failure counts");
    ca_timeout(&ss);
    ASSERT_EQUAL(dev.poll_fails, 0, "third failure closes and resets");
    ASSERT_EQUAL(get_sockets(id)->force_close, 1, "close was requested");
    sockets_del(id); // closes sp[0]
    close(sp[1]);
    dev.sock = -1;

    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for successful write");
    dev.fd = fds[1];
    dev.poll_fails = 2;
    ca_timeout(&ss);
    ASSERT_EQUAL(dev.poll_fails, 0, "success resets the count");
    close(fds[0]);
    close(fds[1]);
    ca_devices[61] = saved;
    return 0;
}

static int track_stub_cb(ca_session_t *s, int r, uint8_t *b, int l) {
    (void)s;
    (void)r;
    (void)b;
    (void)l;
    return 0;
}

// EC root and leaf, valid 2020-2120, made with openssl req/x509
static const char test_root_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBhjCCASugAwIBAgIUKQkp+3p1pO9a6CfHquU7+/sbbvAwCgYIKoZIzj0EAwIw\n"
    "DzENMAsGA1UEAwwEcm9vdDAgFw0yMDAxMDEwMDAwMDBaGA8yMTIwMDEwMTAwMDAw\n"
    "MFowDzENMAsGA1UEAwwEcm9vdDBZMBMGByqGSM49AgEGCCqGSM49AwEHA0IABDfb\n"
    "lIWPsaxzsQ5rFAtzUUtkHyfAkCLKJtSZp9EL/tSupNDou6Tyo2yjlq/8L1ljIuk1\n"
    "6K463luGuMtLHpd02iCjYzBhMB0GA1UdDgQWBBQWqsaUArWpHNSFzOS7aYnZgH8w\n"
    "6zAfBgNVHSMEGDAWgBQWqsaUArWpHNSFzOS7aYnZgH8w6zAPBgNVHRMBAf8EBTAD\n"
    "AQH/MA4GA1UdDwEB/wQEAwICBDAKBggqhkjOPQQDAgNJADBGAiEAktZ2nbq2NssF\n"
    "4OOE06o8T/An0Fd/fJiehWsPDEuL3n4CIQCDAPwFVmc//C7NGP+k4WveR1bW+DNV\n"
    "Wgl3zL6NGIo/Cw==\n"
    "-----END CERTIFICATE-----\n";
static const char test_leaf_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBZTCCAQqgAwIBAgIUfXnE8UlZWKGNiup5S0yWpLTCRHAwCgYIKoZIzj0EAwIw\n"
    "DzENMAsGA1UEAwwEcm9vdDAgFw0yMDAxMDEwMDAwMDBaGA8yMTIwMDEwMTAwMDAw\n"
    "MFowDzENMAsGA1UEAwwEbGVhZjBZMBMGByqGSM49AgEGCCqGSM49AwEHA0IABDa6\n"
    "nSfI7WtBjdRv+I8BGqEN2MpnRgMgor/nZ6zKk3H7E3cn6MG6HRfatwUayNr47Lyb\n"
    "ZllNdvbWEZIemrlQaUijQjBAMB0GA1UdDgQWBBRvY1+DkGMbl/AZwK7SZmta3lje\n"
    "/jAfBgNVHSMEGDAWgBQWqsaUArWpHNSFzOS7aYnZgH8w6zAKBggqhkjOPQQDAgNJ\n"
    "ADBGAiEA9TQ4tnzltNVeD7G3LVz0sIj4OJ/7WHAadJHtlbgNFkICIQDlNu6+VJOX\n"
    "qjkPITscgKY5A+SakTZ6BuAWBOcavNWkOw==\n"
    "-----END CERTIFICATE-----\n";

static X509 *pem_cert(const char *pem) {
    BIO *bio = BIO_new_mem_buf(pem, -1);
    X509 *cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    BIO_free(bio);
    return cert;
}

// A chain that verifies must pass the CI+ verify callback
int test_ci_cert_verify_cb() {
    X509 *root = pem_cert(test_root_pem), *leaf = pem_cert(test_leaf_pem);
    ASSERT(root && leaf, "test certificates parsed");
    X509_STORE *store = X509_STORE_new();
    X509_STORE_add_cert(store, root);
    int results[2];
    for (int i = 0; i < 2; i++) {
        X509_STORE_CTX *ctx = X509_STORE_CTX_new();
        X509_STORE_CTX_init(ctx, store, i ? root : leaf, NULL);
        X509_STORE_CTX_set_verify_cb(ctx, verify_cb);
        results[i] = X509_verify_cert(ctx);
        X509_STORE_CTX_free(ctx);
    }
    X509_STORE_free(store);
    X509_free(root);
    X509_free(leaf);
    ASSERT_EQUAL(results[0], 1, "leaf signed by the root verifies");
    ASSERT_EQUAL(results[1], 1, "root verifies");
    return 0;
}

// A CAPMT over 4 KB is written whole
int test_ca_large_capmt() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for SPDU writes");
    dev.fd = fds[1];
    dev.id = 66;
    dev.mode = ca_mode::ENIGMA; // SPDUs go to dev.fd as they are
    ca_session_t s{};
    s.ca = &dev;
    s.session_number = 1;
    s.handler.name = "test";
    std::vector<uint8_t> capmt(6000, 0x5A);
    ASSERT_EQUAL(ca_write_apdu(&s, TAG_CA_PMT, capmt.data(), capmt.size()), 0,
                 "large CAPMT written");
    std::vector<uint8_t> out(8192);
    ssize_t n = read(fds[0], out.data(), out.size());
    // SPDU tag and length, session number, APDU tag, 3-byte length
    ASSERT_EQUAL(n, 1 + 1 + 2 + 3 + 3 + 6000, "whole SPDU written");
    ASSERT_EQUAL(out[static_cast<size_t>(n) - 1], 0x5A, "CAPMT tail intact");
    close(fds[0]);
    close(fds[1]);
    return 0;
}

// Command watchdog: an unanswered command resets the CAM.
int test_ca_cmd_watchdog() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    ca_device_t *saved = ca_devices[65];
    ca_devices[65] = &dev;
    auto saved_enigma = opts.enigma;
    opts.enigma = 0;
    dev.enabled = 1;
    dev.id = 65;
    dev.state = CA_STATE_ACTIVE;
    int sp[2];
    ASSERT(pipe(sp) == 0, "pipe for close observation");
    int id = sockets_add(sp[0], NULL, 65, TYPE_TCP, NULL, NULL, NULL);
    ASSERT(id >= 0, "socket added");
    sockets *ss = get_sockets(id);
    ASSERT(ss, "socket found");
    dev.sock = id;
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for TPDU writes");
    dev.fd = fds[1];
    const int64_t t0 = 1000000;

    ca_cmd_watchdog(NULL, t0);
    dev.pending_tag = TAG_CA_INFO_ENQUIRY;
    dev.pending_session = 3;
    dev.pending_since = t0;
    ca_cmd_watchdog(&dev, t0 + 1000);
    ASSERT_EQUAL(ss->force_close, 0, "fresh command not closed");
    ASSERT(dev.pending_tag != 0, "fresh command stays tracked");

    dev.pending_tag = TAG_PROFILE_ENQUIRY;
    dev.pending_session = 1;
    dev.pending_since = t0;
    ca_cmd_watchdog(&dev, t0 + CA_CMD_TIMEOUT_MS);
    ASSERT_EQUAL(ss->force_close, 1, "stale command resets");
    ASSERT_EQUAL(dev.pending_tag, 0, "reset clears pending");
    ASSERT_EQUAL(dev.pending_since, -1, "reset disarms");
    ss->force_close = 0;

    dev.pending_since = t0; // stalled init: nothing pending, quiet since t0
    ca_cmd_watchdog(&dev, t0 + CA_CMD_TIMEOUT_MS);
    ASSERT_EQUAL(ss->force_close, 1, "stalled init resets");
    ASSERT_EQUAL(dev.pending_since, -1, "init reset disarms");
    ss->force_close = 0;

    dev.state = CA_STATE_INITIALIZED;
    dev.pending_since = t0;
    ca_cmd_watchdog(&dev, t0 + 10 * CA_CMD_TIMEOUT_MS);
    ASSERT_EQUAL(ss->force_close, 0, "initialized idles quietly");
    ASSERT_EQUAL(dev.pending_since, t0, "quiet keeps anchor");

    dev.pending_tag = TAG_CA_INFO_ENQUIRY; // post-init commands still guarded
    dev.pending_session = 3;
    dev.pending_since = t0;
    ca_cmd_watchdog(&dev, t0 + CA_CMD_TIMEOUT_MS);
    ASSERT_EQUAL(ss->force_close, 1, "post-init stale resets");
    ss->force_close = 0;

    dev.state = CA_STATE_ACTIVE;
    dev.pending_since = -1; // fully unarmed: late ticks stay quiet
    ca_cmd_watchdog(&dev, t0 + 10 * CA_CMD_TIMEOUT_MS);
    ASSERT_EQUAL(ss->force_close, 0, "unarmed never resets");

    dev.pending_tag = TAG_CA_INFO_ENQUIRY; // tick-zero anchor still arms
    dev.pending_session = 3;
    dev.pending_since = 0;
    ca_cmd_watchdog(&dev, CA_CMD_TIMEOUT_MS);
    ASSERT_EQUAL(ss->force_close, 1, "zero anchor fires");
    ss->force_close = 0;

    ca_session_t rs{};
    rs.ca = &dev;
    rs.session_number = 3;
    rs.handler.callback = track_stub_cb;
    // MKRID(3, 1, 1) is EN50221_APP_CA_RESOURCEID (ca.cpp-local).
    dev.sessions[2].handler.resource = MKRID(3, 1, 1);
    dev.sessions[2].ca = &dev;
    dev.sessions[2].session_number = 3;
    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_CA_INFO_ENQUIRY, NULL, 0),
                 0, "tracked send succeeds");
    ASSERT_EQUAL(dev.pending_tag, TAG_CA_INFO_ENQUIRY, "tracked send arms");
    ASSERT_EQUAL(dev.pending_session, 3, "armed on its session");
    int64_t since = dev.pending_since;
    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_CA_INFO_ENQUIRY, NULL, 0),
                 0, "repeat succeeds");
    ASSERT_EQUAL(dev.pending_since, since, "repeat keeps deadline");
    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_CA_PMT, NULL, 0), 0,
                 "one-way send succeeds");
    ASSERT_EQUAL(dev.pending_tag, TAG_CA_INFO_ENQUIRY, "one-way keeps tag");
    ASSERT_EQUAL(dev.pending_since, since, "one-way keeps deadline");

    uint8_t wrong[] = {0x9F, 0x80, 0x21, 0x00}; // APP_INFO, not our reply
    ASSERT_EQUAL(ca_read_apdu(&rs, wrong, sizeof(wrong)), 0, "wrong parsed");
    ASSERT(dev.pending_tag != 0, "wrong reply keeps pending");
    uint8_t right[] = {0x9F, 0x80, 0x31, 0x00}; // CA_INFO, our reply
    rs.session_number = 5;
    ASSERT_EQUAL(ca_read_apdu(&rs, right, sizeof(right)), 0, "off parsed");
    ASSERT(dev.pending_tag != 0, "off-session reply keeps pending");
    rs.session_number = 3;
    ASSERT_EQUAL(ca_read_apdu(&rs, right, sizeof(right)), 0, "reply parsed");
    ASSERT_EQUAL(dev.pending_tag, 0, "reply disarms");
    ASSERT_EQUAL(dev.pending_since, since, "reply keeps anchor");

    dev.sessions[4].handler.resource = MKRID(3, 1, 1);
    dev.sessions[4].ca = &dev;
    dev.sessions[4].session_number = 5;
    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_CA_INFO_ENQUIRY, NULL, 0),
                 0, "rearm succeeds");
    int64_t aged = dev.pending_since - 5000;
    dev.pending_since = aged;
    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[4], TAG_CA_INFO_ENQUIRY, NULL, 0),
                 0, "second send succeeds");
    ASSERT_EQUAL(dev.pending_session, 5, "newer session supersedes");
    ASSERT(dev.pending_since > aged, "supersede refreshes deadline");
    rs.session_number = 3;
    ASSERT_EQUAL(ca_read_apdu(&rs, right, sizeof(right)), 0, "old parsed");
    ASSERT(dev.pending_tag != 0, "old session cannot disarm");
    rs.session_number = 5;
    ASSERT_EQUAL(ca_read_apdu(&rs, right, sizeof(right)), 0, "new parsed");
    ASSERT_EQUAL(dev.pending_tag, 0, "newer session disarms");
    rs.session_number = 3;

    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_CA_INFO_ENQUIRY, NULL, 0),
                 0, "rearm2 succeeds");
    int64_t aged2 = dev.pending_since - 5000;
    dev.pending_since = aged2;
    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_PROFILE_ENQUIRY, NULL, 0),
                 0, "other tag succeeds");
    ASSERT_EQUAL(dev.pending_tag, TAG_PROFILE_ENQUIRY, "other tag supersedes");
    ASSERT(dev.pending_since > aged2, "overwrite refreshes deadline");
    uint8_t prof2[] = {0x9F, 0x80, 0x11, 0x00}; // PROFILE, our reply
    ASSERT_EQUAL(ca_read_apdu(&rs, prof2, sizeof(prof2)), 0, "other parsed");
    ASSERT_EQUAL(dev.pending_tag, 0, "other reply disarms");

    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_PROFILE_ENQUIRY, NULL, 0),
                 0, "profile send succeeds");
    ASSERT_EQUAL(dev.pending_tag, TAG_PROFILE_ENQUIRY, "profile send arms");
    uint8_t prof[] = {0x9F, 0x80, 0x11, 0x00}; // PROFILE, our reply
    ASSERT_EQUAL(ca_read_apdu(&rs, prof, sizeof(prof)), 0, "profile parsed");
    ASSERT_EQUAL(dev.pending_tag, 0, "profile reply disarms");

    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_APP_INFO_ENQUIRY, NULL, 0),
                 0, "appinfo send succeeds");
    ASSERT_EQUAL(dev.pending_tag, TAG_APP_INFO_ENQUIRY, "appinfo send arms");
    uint8_t appinfo[] = {0x9F, 0x80, 0x21, 0x00}; // APP_INFO, our reply
    ASSERT_EQUAL(ca_read_apdu(&rs, appinfo, sizeof(appinfo)), 0,
                 "appinfo parsed");
    ASSERT_EQUAL(dev.pending_tag, 0, "appinfo reply disarms");

    ASSERT_EQUAL(
        ca_write_apdu(&dev.sessions[2], CIPLUS_TAG_OPERATOR_INFO_REQ, NULL, 0),
        0, "oprf send succeeds");
    ASSERT_EQUAL(dev.pending_tag, CIPLUS_TAG_OPERATOR_INFO_REQ, "oprf arms");
    uint8_t info[] = {0x9F, 0x9C, 0x05, 0x00}; // OPERATOR_INFO, our reply
    ASSERT_EQUAL(ca_read_apdu(&rs, info, sizeof(info)), 0, "oprf parsed");
    ASSERT_EQUAL(dev.pending_tag, 0, "oprf reply disarms");

    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2],
                               CIPLUS_TAG_OPERATOR_SEARCH_START, NULL, 0),
                 0, "search send succeeds");
    ASSERT_EQUAL(dev.pending_tag, CIPLUS_TAG_OPERATOR_SEARCH_START,
                 "search arms");
    uint8_t searching[] = {0x9F, 0x9C, 0x07, 0x00}; // SEARCH_STATUS, progress
    ASSERT_EQUAL(ca_read_apdu(&rs, searching, sizeof(searching)), 0,
                 "search parsed");
    ASSERT_EQUAL(dev.pending_tag, 0, "search reply disarms");

    ASSERT_EQUAL(ca_write_apdu(&dev.sessions[2], TAG_CA_INFO, NULL, 0), 0,
                 "reply-tag send succeeds");
    ASSERT_EQUAL(dev.pending_tag, 0, "reply tag never arms");
    dev.fd = -1;
    ASSERT(ca_write_apdu(&dev.sessions[2], TAG_CA_INFO_ENQUIRY, NULL, 0) != 0,
           "failed write errors");
    ASSERT_EQUAL(dev.pending_tag, 0, "failed write never arms");
    dev.fd = fds[1];

    dev.pending_tag = CIPLUS_TAG_OPERATOR_SEARCH_START;
    dev.pending_session = 3;
    uint8_t tune[] = {0x9F, 0x9C, 0x09, 0x00}; // TUNE ends the search ladder
    ASSERT_EQUAL(ca_read_apdu(&rs, tune, sizeof(tune)), 0, "ladder parsed");
    ASSERT_EQUAL(dev.pending_tag, 0, "ladder reply disarms");
    ASSERT_EQUAL(dev.pending_session, 0, "ladder clears session");

    dev.pending_tag = TAG_CA_INFO_ENQUIRY;
    dev.pending_session = 3;
    dev.pending_since = t0;
    unsigned char close4[4] = {ST_CLOSE_SESSION_REQUEST, 0x02, 0x00, 0x04};
    sockets cs{};
    cs.sid = 65;
    cs.rlen = 4;
    cs.buf = close4;
    ASSERT_EQUAL(ca_read(&cs), 0, "other close parsed");
    ASSERT_EQUAL(dev.pending_tag, TAG_CA_INFO_ENQUIRY, "other keeps pending");
    ASSERT_EQUAL(dev.pending_since, t0, "other keeps deadline");

    unsigned char close3[4] = {ST_CLOSE_SESSION_REQUEST, 0x02, 0x00, 0x03};
    cs.buf = close3;
    cs.rlen = 4;
    int64_t lo = getTick();
    ASSERT_EQUAL(ca_read(&cs), 0, "close parsed");
    int64_t hi = getTick();
    ASSERT_EQUAL(dev.pending_tag, 0, "close clears pending");
    ASSERT(dev.pending_since >= lo && dev.pending_since <= hi,
           "close restarts anchor");

    dev.state = CA_STATE_ACTIVE; // stale anchor, then a close, then a tick
    dev.pending_since = t0;
    lo = getTick();
    cs.buf = close3;
    cs.rlen = 4;
    ASSERT_EQUAL(ca_read(&cs), 0, "second close parsed");
    hi = getTick();
    ca_cmd_watchdog(&dev, hi + 1000);
    ASSERT_EQUAL(ss->force_close, 0, "no instant reset");
    ca_cmd_watchdog(&dev, hi + CA_CMD_TIMEOUT_MS);
    ASSERT_EQUAL(ss->force_close, 1, "quiet after close resets");

    opts.enigma = saved_enigma;
    sockets_del(id); // closes sp[0]
    close(sp[1]);
    close(fds[0]);
    close(fds[1]);
    ca_devices[65] = saved;
    return 0;
}

// TPDU reads: guards drop, EAGAIN stays up, EOF tears down.
int test_ca_read_tpdu_outcomes() {
    int rb = -1;
    uint8_t buf[64];
    ASSERT_EQUAL(ca_read_tpdu(0, buf, sizeof(buf), NULL, &rb), 0,
                 "null sockets");
    ASSERT_EQUAL(rb, 0, "nothing read");
    ASSERT_EQUAL(ca_read_tpdu(0, buf, sizeof(buf), NULL, NULL), 0,
                 "null length");
    sockets ss{};
    ss.sid = -1;
    ASSERT_EQUAL(ca_read_tpdu(0, buf, sizeof(buf), &ss, &rb), 0, "bad sid");
    ca_device_t *saved = ca_devices[62];
    ca_devices[62] = NULL;
    ss.sid = 62;
    ASSERT_EQUAL(ca_read_tpdu(0, buf, sizeof(buf), &ss, &rb), 0, "no device");

    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.fd = -1;
    ca_devices[62] = &dev;
    ASSERT_EQUAL(ca_read_tpdu(0, buf, sizeof(buf), &ss, &rb), 0, "no fd");

    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for read outcomes");
    int flags = fcntl(fds[0], F_GETFL);
    fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
    dev.fd = fds[0];
    ASSERT_EQUAL(ca_read_tpdu(0, buf, sizeof(buf), &ss, &rb), 1,
                 "EAGAIN stays up");
    ASSERT_EQUAL(rb, 0, "nothing buffered");
    uint8_t one = 0x00;
    ASSERT(write(fds[1], &one, 1) == 1, "one byte queued");
    dev.poll_fails = 5;
    ASSERT_EQUAL(ca_read_tpdu(0, buf, sizeof(buf), &ss, &rb), 1,
                 "short read parses");
    ASSERT_EQUAL(dev.poll_fails, 0, "traffic resets the counter");
    close(fds[1]); // read end now hits EOF
    ASSERT_EQUAL(ca_read_tpdu(0, buf, sizeof(buf), &ss, &rb), 0,
                 "EOF tears down");
    ASSERT_EQUAL(errno, EIO, "errno set for the socket layer");
    close(fds[0]);
    ca_devices[62] = saved;
    return 0;
}

// Enigma removal (POLLPRI, alone or ORed) requests a full close.
int test_ca_read_enigma_removal() {
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for enigma reads");
    int flags = fcntl(fds[0], F_GETFL);
    fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
    int id = sockets_add(fds[0], NULL, 63, TYPE_TCP, NULL, NULL, NULL);
    ASSERT(id >= 0, "socket added");
    sockets *ss = get_sockets(id);
    ASSERT(ss, "socket registered");
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.enabled = 1;
    dev.state = CA_STATE_ACTIVE;
    dev.sock = id;
    ca_device_t *saved = ca_devices[63];
    ca_devices[63] = &dev;
    uint8_t buf[64];
    int rb = -1;

    ss->revents = POLLIN | POLLPRI; // empty read takes the rl <= 0 path
    ASSERT_EQUAL(ca_read_enigma(fds[0], buf, sizeof(buf), ss, &rb), 1,
                 "removal read ok");
    ASSERT_EQUAL(ss->force_close, 1, "removal requests close");

    ss->force_close = 0;
    ss->revents = POLLIN;
    ASSERT_EQUAL(ca_read_enigma(fds[0], buf, sizeof(buf), ss, &rb), 1,
                 "plain poll quiet");
    ASSERT_EQUAL(ss->force_close, 0, "no close without PRI");

    ss->revents = POLLPRI;
    ASSERT_EQUAL(ca_read_enigma(fds[0], buf, sizeof(buf), ss, &rb), 1,
                 "pure PRI requests close");
    ASSERT_EQUAL(ss->force_close, 1, "close on pure PRI");

    ss->force_close = 0;
    dev.state = CA_STATE_INACTIVE;
    ASSERT_EQUAL(ca_read_enigma(fds[0], buf, sizeof(buf), ss, &rb), 1,
                 "inactive stays quiet");
    ASSERT_EQUAL(ss->force_close, 0, "no close when inactive");
    dev.state = CA_STATE_ACTIVE;

    ss->sid = -1;
    ss->revents = POLLPRI;
    ASSERT_EQUAL(ca_read_enigma(fds[0], buf, sizeof(buf), ss, &rb), 1,
                 "bad sid guarded");
    ASSERT_EQUAL(ca_read_enigma(fds[0], buf, sizeof(buf), NULL, &rb), 0,
                 "null sockets guarded");
    ASSERT_EQUAL(ca_read_enigma(fds[0], buf, sizeof(buf), ss, NULL), 0,
                 "null length guarded");

    ca_devices[63] = saved;
    sockets_del(id); // closes fds[0]
    close(fds[1]);
    return 0;
}

// Re-init of a live device keeps the tables bit; bad input is rejected.
int test_dvbca_init_dev_guards() {
    adapter ad = {};
    ad.id = 64;
    ad.type = ADAPTER_DVB;
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.state = CA_STATE_INITIALIZED;
    ca_device_t *saved = ca_devices[64];
    ca_devices[64] = &dev;
    ASSERT_EQUAL(dvbca_init_dev(&ad), TABLES_RESULT_OK, "live device ok");
    ASSERT_EQUAL(ad.ca_mask, (int)(1ULL << dvbca_id), "tables bit kept");
    ASSERT_EQUAL(dvbca_init_dev(NULL), TABLES_RESULT_ERROR_NORETRY,
                 "null adapter");
    ad.type = ADAPTER_SATIP;
    ad.id = 65;
    ASSERT_EQUAL(dvbca_init_dev(&ad), TABLES_RESULT_ERROR_NORETRY,
                 "wrong adapter type");
    ad.id = -1;
    ASSERT_EQUAL(dvbca_init_dev(&ad), TABLES_RESULT_ERROR_NORETRY,
                 "negative adapter id");
    ad.id = MAX_ADAPTERS;
    ASSERT_EQUAL(dvbca_init_dev(&ad), TABLES_RESULT_ERROR_NORETRY,
                 "adapter id out of range");
    ASSERT_EQUAL(dvbca_close_dev(NULL), 1, "close null adapter");
    ASSERT_EQUAL(dvbca_close_dev(&ad), 1, "close adapter id out of range");
    ca_devices[64] = saved;
    return 0;
}

// Shared mask clearer: drops the CA bit, disabled bit only on request.
int test_tables_clear_pmt_ca_masks() {
    int id = pmt_add(0, 0x800, 0x801);
    SPMT *pmt = get_pmt(id);
    ASSERT(pmt, "PMT not found");
    tables_clear_pmt_ca_masks(NULL, 0x1, 1);
    pmt->ca_mask = 0x41;
    pmt->ca_registered_mask = 0x41;
    pmt->disabled_ca_mask = 0x41;
    tables_clear_pmt_ca_masks(pmt, 0x1, 0);
    ASSERT_EQUAL(pmt->ca_mask, 0x40, "ca bit cleared");
    ASSERT_EQUAL(pmt->ca_registered_mask, 0x40, "registered bit cleared");
    ASSERT_EQUAL(pmt->disabled_ca_mask, 0x41, "disabled bit kept");
    tables_clear_pmt_ca_masks(pmt, 0x1, 1);
    ASSERT_EQUAL(pmt->disabled_ca_mask, 0x40, "disabled bit cleared");
    return 0;
}

// Timeout guards and branches: INACTIVE polls, enigma skips,
// datetime re-arms even with no session to send on.
int test_ca_timeout_branches() {
    ASSERT_EQUAL(ca_timeout(NULL), 0, "null sockets");
    sockets ss{};
    ss.sid = -1;
    ASSERT_EQUAL(ca_timeout(&ss), 0, "negative sid");
    ss.sid = MAX_ADAPTERS;
    ASSERT_EQUAL(ca_timeout(&ss), 0, "sid out of range");
    ca_device_t *saved = ca_devices[66];
    ca_devices[66] = NULL;
    ss.sid = 66;
    ASSERT_EQUAL(ca_timeout(&ss), 0, "no device");

    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.enabled = 1;
    ca_devices[66] = &dev;
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for INACTIVE poll");
    dev.fd = fds[1];
    dev.state = CA_STATE_INACTIVE;
    ASSERT_EQUAL(ca_timeout(&ss), 0, "INACTIVE polls cleanly");
    ASSERT_EQUAL(dev.poll_fails, 0, "INACTIVE poll succeeds");
    close(fds[0]);
    close(fds[1]);

    auto saved_enigma = opts.enigma;
    opts.enigma = 1;
    dev.fd = -1;
    dev.state = CA_STATE_ACTIVE;
    dev.poll_fails = 0;
    dev.mode = ca_mode::ENIGMA;
    ASSERT_EQUAL(ca_timeout(&ss), 0, "enigma skips keepalive");
    ASSERT_EQUAL(dev.poll_fails, 0, "enigma counts nothing");
    opts.enigma = saved_enigma;
    dev.mode = ca_mode::DVB;

    dev.state = CA_STATE_INITIALIZED;
    dev.datetime_response_interval = 30000;
    // -1, not 0: getTick() starts at 0, so 0 would not be past due.
    dev.datetime_next_send = -1;
    int64_t before = getTick();
    ASSERT_EQUAL(ca_timeout(&ss), 0, "datetime branch runs");
    ASSERT(dev.datetime_next_send >= before + 30000, "datetime re-armed");
    ca_devices[66] = saved;
    return 0;
}

// ca_read guards: bad sockets never reach the parser.
int test_ca_read_guards() {
    ASSERT_EQUAL(ca_read(NULL), 0, "null sockets");
    sockets ss{};
    ss.sid = -1;
    ASSERT_EQUAL(ca_read(&ss), 0, "negative sid");
    ss.sid = MAX_ADAPTERS;
    ASSERT_EQUAL(ca_read(&ss), 0, "sid out of range");
    ca_device_t *saved = ca_devices[67];
    ca_devices[67] = NULL;
    ss.sid = 67;
    ASSERT_EQUAL(ca_read(&ss), 0, "no device");
    ca_devices[67] = saved;
    return 0;
}

// The CAM name stays inside ci_name, however long the CAM says it is.
int test_ca_app_info_name_bounds() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.id = 71;
    dev.fd = -1;
    ca_device_t *saved = ca_devices[71];
    ca_devices[71] = &dev;
    sockets cs{};
    cs.sid = 71;

    // ST_OPEN_SESSION_REQUEST for the Application Information resource
    unsigned char open_ai[6] = {0x91, 0x04, 0x00, 0x02, 0x00, 0x41};
    cs.buf = open_ai;
    cs.rlen = sizeof(open_ai);
    ASSERT_EQUAL(ca_read(&cs), 0, "open AI session parsed");
    ASSERT_EQUAL(dev.sessions[0].handler.resource, 0x20041, "AI session");

    // ST_SESSION_NUMBER 1, APP_INFO tag, length 206, name length 200
    unsigned char info[4 + 5 + 206];
    memset(info, 'A', sizeof(info));
    unsigned char head[] = {0x90, 0x02, 0x00, 0x01, 0x9F, 0x80, 0x21, 0x81,
                            0xCE, 0x01, 0x00, 0x00, 0x00, 0x00, 0xC8};
    memcpy(info, head, sizeof(head));
    strcpy(dev.cam_menu_string, "menu");
    cs.buf = info;
    cs.rlen = sizeof(info);
    ASSERT_EQUAL(ca_read(&cs), 0, "long app info parsed");
    ASSERT_EQUAL(strlen(dev.ci_name), sizeof(dev.ci_name) - 1, "name cut");
    ASSERT(!strcmp(dev.cam_menu_string, "menu"), "field after ci_name kept");

    // APP_INFO of 3 bytes: too short for the name length byte
    unsigned char short_info[] = {0x90, 0x02, 0x00, 0x01, 0x9F, 0x80,
                                  0x21, 0x03, 0x01, 0x00, 0x00};
    strcpy(dev.ci_name, "keep");
    cs.buf = short_info;
    cs.rlen = sizeof(short_info);
    ASSERT_EQUAL(ca_read(&cs), 0, "short app info parsed");
    ASSERT(!strcmp(dev.ci_name, "keep"), "short app info ignored");
    ASSERT(!strcmp(dev.cam_menu_string, "menu"), "short info stays inside");

    ca_devices[71] = saved;
    return 0;
}

// With every session in use an open request is refused, and neither log
// line looks up the missing session.
int test_ca_open_session_table_full() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    // garbage where sessions[-2] would be read from
    memset(&dev.private_data, 0xAB, sizeof(dev.private_data));
    for (int i = 0; i < MAX_SESSIONS; i++)
        dev.sessions[i].handler.resource = 0x20041;
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for the response");
    dev.id = 72;
    dev.fd = fds[1];
    ca_device_t *saved = ca_devices[72];
    ca_devices[72] = &dev;
    auto saved_enigma = opts.enigma;
    auto saved_debug = opts.debug;
    opts.enigma = 1; // SPDUs go to the fd unwrapped
    dev.mode = ca_mode::ENIGMA;
    opts.debug |= LOG_DVBCA;

    unsigned char open_ai[6] = {0x91, 0x04, 0x00, 0x02, 0x00, 0x41};
    sockets cs{};
    cs.sid = 72;
    cs.buf = open_ai;
    cs.rlen = sizeof(open_ai);
    ca_read(&cs);
    unsigned char rsp[16] = {};
    ASSERT_EQUAL(read(fds[0], rsp, sizeof(rsp)), 9, "response written");
    ASSERT_EQUAL(rsp[0], ST_OPEN_SESSION_RESPONSE, "open session response");
    ASSERT_EQUAL(rsp[2], 0xF0, "refused");

    opts.enigma = saved_enigma;
    opts.debug = saved_debug;
    close(fds[0]);
    close(fds[1]);
    ca_devices[72] = saved;
    return 0;
}

// A resource without a handler is refused, so no APDU can reach a session
// whose callback is NULL.
int test_ca_open_session_unknown_resource() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    int fds[2];
    ASSERT(pipe(fds) == 0, "pipe for the response");
    dev.id = 73;
    dev.fd = fds[1];
    ca_device_t *saved = ca_devices[73];
    ca_devices[73] = &dev;
    auto saved_enigma = opts.enigma;
    opts.enigma = 1; // SPDUs go to the fd unwrapped
    dev.mode = ca_mode::ENIGMA;

    // ST_OPEN_SESSION_REQUEST for TS 103 205 MMI, which has no handler
    unsigned char open_mmi[6] = {0x91, 0x04, 0x00, 0x40, 0x00, 0x81};
    sockets cs{};
    cs.sid = 73;
    cs.buf = open_mmi;
    cs.rlen = sizeof(open_mmi);
    ca_read(&cs);
    unsigned char rsp[16] = {};
    ASSERT_EQUAL(read(fds[0], rsp, sizeof(rsp)), 9, "response written");
    ASSERT_EQUAL(rsp[0], ST_OPEN_SESSION_RESPONSE, "open session response");
    ASSERT_EQUAL(rsp[2], 0xF0, "unknown resource refused");
    ASSERT_EQUAL(dev.sessions[0].handler.resource, 0, "no session opened");

    // An APDU for that session number must not reach a NULL callback:
    // before the fix this crashed in ca_read()
    unsigned char apdu[] = {0x90, 0x02, 0x00, 0x01, 0x9F, 0x88, 0x01, 0x00};
    cs.buf = apdu;
    cs.rlen = sizeof(apdu);
    ca_read(&cs);

    opts.enigma = saved_enigma;
    close(fds[0]);
    close(fds[1]);
    ca_devices[73] = saved;
    return 0;
}

// A recovered device clears its retry timer on the success path.
int test_ca_reconnect_success() {
    adapter ad = {};
    ad.id = 68;
    ad.type = ADAPTER_DVB;
    ad.enabled = 1;
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.enabled = 1;
    dev.state = CA_STATE_INITIALIZED;
    dev.fd = -1;
    // -1, not 0 or 1: 0 would pass without a clear, and 1 may
    // not be due yet since getTick() starts at 0 (see timeout test).
    dev.reconnect_next_try = -1;
    adapter *saved_a = a[68];
    ca_device_t *saved_c = ca_devices[68];
    a[68] = &ad;
    ca_devices[68] = &dev;
    ca_reconnect(NULL);
    ASSERT_EQUAL(dev.reconnect_next_try, 0, "timer cleared on success");
    ASSERT_EQUAL(ad.ca_mask, (int)(1ULL << dvbca_id), "tables bit set");
    a[68] = saved_a;
    ca_devices[68] = saved_c;
    return 0;
}

// Any traffic is a sign of life: failures reset and an idle
// device goes active again, even for an unknown tag.
int test_ca_read_resets_fails() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.state = CA_STATE_INACTIVE;
    dev.poll_fails = 5;
    unsigned char buf[4] = {0x00, 0x00, 0x00, 0x00};
    sockets ss{};
    ss.sid = 69;
    ss.buf = buf;
    ss.rlen = sizeof(buf);
    ca_device_t *saved = ca_devices[69];
    ca_devices[69] = &dev;
    int rv = ca_read(&ss);
    ca_devices[69] = saved;
    ASSERT_EQUAL(rv, 0, "unknown tag dropped");
    ASSERT_EQUAL(dev.state, CA_STATE_ACTIVE, "inactive->active");
    ASSERT_EQUAL(dev.poll_fails, 0, "fails reset");
    return 0;
}

static int epoch_fake_teardown;
static int epoch_fake_add_pmt(adapter *ad, SPMT *pmt, int update) {
    (void)ad;
    (void)update;
    if (epoch_fake_teardown) // teardown landing mid-send clears now
        tables_clear_pmt_ca_masks(pmt, 1ULL << 1, 1);
    return TABLES_RESULT_OK;
}

// A teardown clearing masks between send and mask-set must not
// leave the PMT marked as sent on the dead CAM.
int test_send_skips_stale_set() {
    // SCA cannot be copied (atomic members): save the fields used here
    SCA_AD saved_info[MAX_ADAPTERS];
    memcpy(saved_info, ca[1].ad_info, sizeof(saved_info));
    SCA_op *saved_op = ca[1].op.load();
    int saved_id = ca[1].id;
    uint8_t saved_enabled = ca[1].enabled;
    int saved_nca = nca;
    SCA_op fake_op{};
    fake_op.ca_add_pmt = epoch_fake_add_pmt;
    memset(ca[1].ad_info, 0, sizeof(ca[1].ad_info));
    ca[1].enabled = 1;
    ca[1].id = 1;
    ca[1].op.store(&fake_op);
    // ca[0] stays disabled (globals start zeroed), so only slot 1 sends.
    nca = 2;
    adapter ad = {};
    ad.id = 0;
    ad.ca_mask = 1 << 1;

    epoch_fake_teardown = 1;
    SPMT *pmt = get_pmt(pmt_add(0, 0x600, 0x601));
    pmt_add_caid(pmt, 0x0B00, 0x573, nullptr, 0);
    send_pmt_to_cas(&ad, pmt);
    ASSERT(!(pmt->ca_mask & (1 << 1)), "stale ca_mask skipped");
    ASSERT(!(pmt->ca_registered_mask & (1 << 1)), "stale register skipped");

    epoch_fake_teardown = 0; // control: a quiet send still sets
    SPMT *pmt2 = get_pmt(pmt_add(0, 0x610, 0x611));
    pmt_add_caid(pmt2, 0x0B00, 0x573, nullptr, 0);
    send_pmt_to_cas(&ad, pmt2);
    ASSERT(pmt2->ca_mask & (1 << 1), "quiet send sets ca_mask");
    ASSERT(pmt2->ca_registered_mask & (1 << 1), "quiet send registers");

    memcpy(ca[1].ad_info, saved_info, sizeof(saved_info));
    ca[1].op.store(saved_op);
    ca[1].id = saved_id;
    ca[1].enabled = saved_enabled;
    nca = saved_nca;
    return 0;
}

// A CAM-controlled session number outside 1..MAX_SESSIONS is
// dropped instead of indexing the session table out of bounds.
int test_ca_read_bad_session() {
    ca_device_t dev;
    memset(&dev, 0, sizeof(dev));
    // Sentinels around the session table: a private_data fill below
    // and uri_mask above catch a sessions+-1 call-through or clobber.
    ASSERT(offsetof(ca_device_t, sessions) ==
               offsetof(ca_device_t, private_data) + sizeof(dev.private_data),
           "sessions follow private_data");
    ASSERT(offsetof(ca_device_t, uri_mask) ==
               offsetof(ca_device_t, sessions) + sizeof(dev.sessions),
           "uri_mask follows sessions");
    memset(&dev.private_data, 0xAB, sizeof(dev.private_data));
    dev.uri_mask = 0x5A5A5A5A;
    dev.fd = -1;
    dev.state = CA_STATE_ACTIVE;
    unsigned char close65[4] = {ST_CLOSE_SESSION_REQUEST, 0x02, 0x00, 65};
    unsigned char close0[4] = {ST_CLOSE_SESSION_REQUEST, 0x02, 0x00, 0x00};
    unsigned char num99[4] = {ST_SESSION_NUMBER, 0x02, 0x00, 99};
    unsigned char num1[4] = {ST_SESSION_NUMBER, 0x02, 0x00, 0x01};
    sockets ss{};
    ss.sid = 70;
    ss.rlen = 4;
    ca_device_t *saved = ca_devices[70];
    ca_devices[70] = &dev;
    ss.buf = close65;
    ASSERT_EQUAL(ca_read(&ss), 0, "close session 65 dropped");
    ASSERT_EQUAL(dev.uri_mask, 0x5A5A5A5A, "uri_mask sentinel intact");
    ss.buf = close0;
    ss.rlen = 4;
    ASSERT_EQUAL(ca_read(&ss), 0, "close session 0 dropped");
    ASSERT((uintptr_t)dev.private_data.rsa_device_key == 0xABABABABABABABABULL,
           "head sentinel intact");
    ss.buf = num99;
    ss.rlen = 4;
    ASSERT_EQUAL(ca_read(&ss), 0, "apdu session 99 dropped");
    ss.buf = num1;
    ss.rlen = 4;
    ASSERT_EQUAL(ca_read(&ss), 0, "valid session still dispatched");
    ASSERT_EQUAL(dev.sessions[0].handler.resource, 0, "table untouched");
    ca_devices[70] = saved;
    return 0;
}

int dvbca_process_pmt(adapter *ad, SPMT *spmt, int update);

// A CAM on a pipe that packs 3 programs in one CAPMT; every CAPMT
// written to it can be read back and counted.
struct packing_cam {
    ca_device_t dev;
    adapter ad;
    int fds[2];
    int sock;
    int next_pid;
};
static packing_cam *pcam;

static int packing_cam_open() {
    pcam = new packing_cam();
    memset(&pcam->dev, 0, sizeof(pcam->dev));
    memset(pcam->dev.capmt, -1, sizeof(pcam->dev.capmt));
    ca_device_t &dev = pcam->dev;
    dev.enabled = 1;
    dev.id = 3;
    dev.state = CA_STATE_INITIALIZED;
    dev.multiple_pmt = 2;
    dev.max_ca_pmt = 1;
    dev.sessions[1].handler.resource = MKRID(3, 1, 1); // CA support
    dev.sessions[1].session_number = 2;
    dev.sessions[1].ca = &dev;
    ASSERT(pipe(pcam->fds) == 0, "pipe for the fake CAM");
    fcntl(pcam->fds[0], F_SETFL, O_NONBLOCK);
    dev.fd = pcam->fds[1];
    int sp[2];
    ASSERT(pipe(sp) == 0, "pipe for the CA socket");
    pcam->sock = sockets_add(sp[0], NULL, 3, TYPE_TCP, NULL, NULL, NULL);
    close(sp[1]);
    ASSERT(pcam->sock >= 0, "CA socket added");
    sockets_timeout(pcam->sock, 1000);
    dev.sock = pcam->sock;
    pcam->ad.id = 3;
    pcam->ad.enabled = 1;
    pcam->next_pid = 0x1000;
    a[3] = &pcam->ad;
    ca_devices[3] = &dev;
    opts.enigma = 0;
    return 0;
}

static void packing_cam_close() {
    a[3] = nullptr;
    ca_devices[3] = NULL;
    sockets_del(pcam->sock);
    close(pcam->fds[0]);
    close(pcam->fds[1]);
    delete pcam;
    pcam = NULL;
}

// A scrambled program with video and audio, both streaming
static SPMT *packing_program(int sid) {
    SPMT *pmt = get_pmt(pmt_add(3, sid, sid));
    pmt_add_caid(pmt, 0x0B00, 0x573, nullptr, 0);
    for (int video = 1; video >= 0; video--) {
        int pid = pcam->next_pid++;
        pmt_add_stream_pid(pmt, pid, video ? 2 : 3, !video, video);
        for (auto &p : pcam->ad.pids)
            if (p.flags <= PID_STATE_INACTIVE) {
                p.pid = pid;
                p.flags = 1;
                break;
            }
    }
    return pmt;
}

// Drains the fake CAM: returns the CAPMTs written, keeps the last one
static int read_capmts(std::vector<uint8_t> *last = nullptr) {
    std::vector<uint8_t> all;
    uint8_t buf[4096];
    ssize_t n;
    while ((n = read(pcam->fds[0], buf, sizeof(buf))) > 0)
        all.insert(all.end(), buf, buf + n);
    int count = 0;
    for (size_t i = 0; i + 4 < all.size(); i++) {
        if (all[i] != 0x9F || all[i + 1] != 0x80 || all[i + 2] != 0x32)
            continue;
        size_t p = i + 3, len = all[p++];
        if (len & 0x80) {
            int bytes = len & 0x7F;
            for (len = 0; bytes-- > 0;)
                len = (len << 8) | all[p++];
        }
        if (last && p + len <= all.size())
            last->assign(all.data() + p, all.data() + p + len);
        count++;
        i = p + len - 1;
    }
    return count;
}

// List-management byte of every CAPMT written, in write order
static std::vector<int> read_capmt_mgmts() {
    std::vector<uint8_t> all;
    uint8_t buf[4096];
    ssize_t n;
    while ((n = read(pcam->fds[0], buf, sizeof(buf))) > 0)
        all.insert(all.end(), buf, buf + n);
    std::vector<int> mgmts;
    for (size_t i = 0; i + 4 < all.size(); i++) {
        if (all[i] != 0x9F || all[i + 1] != 0x80 || all[i + 2] != 0x32)
            continue;
        size_t p = i + 3, len = all[p++];
        if (len & 0x80) {
            int bytes = len & 0x7F;
            for (len = 0; bytes-- > 0;)
                len = (len << 8) | all[p++];
        }
        if (p < all.size())
            mgmts.push_back(all[p]);
        i = p + len - 1;
    }
    return mgmts;
}

// True when the CAPMT lists this elementary stream
static int capmt_lists_pid(const std::vector<uint8_t> &c, int pid) {
    for (size_t i = 6; i + 4 < c.size();) {
        if (((c[i + 1] & 0x1F) << 8 | c[i + 2]) == pid)
            return 1;
        i += 5 + static_cast<size_t>((c[i + 3] & 0x0F) << 8 | c[i + 4]);
    }
    return 0;
}

// Partner joins each send at once; later programs keep the running number
int test_capmt_joins_send_at_once() {
    packing_cam_open();
    SCAPMT *c = pcam->dev.capmt;
    SPMT *p1 = packing_program(0x2001), *p2 = packing_program(0x2002),
         *p3 = packing_program(0x2003);

    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p1, 0), 0, "first join");
    ASSERT_EQUAL(read_capmts(), 1, "a fresh CAPMT is sent at once");
    ASSERT_EQUAL(c->sid, 0x2001, "a fresh CAPMT takes the real sid");

    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p2, 0), 0, "second join");
    ASSERT_EQUAL(read_capmts(), 1, "a partner join is sent at once");
    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p3, 0), 0, "third join");
    ASSERT_EQUAL(read_capmts(), 1, "each join is its own send");
    ASSERT_EQUAL(c->sid, 0x2001, "partners keep the running program number");

    ca_timeout(get_sockets(pcam->sock));
    ASSERT_EQUAL(read_capmts(), 0, "the timeout sends no CAPMT");
    packing_cam_close();
    return 0;
}

// A partner leaving sends nothing and its streams stay listed, so a
// later no-op update of a partner is still suppressed.
int test_capmt_partner_leave_is_lazy() {
    packing_cam_open();
    SPMT *p1 = packing_program(0x2101), *p2 = packing_program(0x2102),
         *p3 = packing_program(0x2103);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    dvbca_process_pmt(&pcam->ad, p2, 0);
    dvbca_process_pmt(&pcam->ad, p3, 0);
    std::vector<uint8_t> before;
    ASSERT_EQUAL(read_capmts(&before), 3, "setup sends three CAPMTs");
    int version = pcam->dev.capmt[0].version;

    ASSERT_EQUAL(dvbca_del_pmt(&pcam->ad, p2), 0, "partner leaves");
    ASSERT_EQUAL(read_capmts(), 0, "a partner leave sends nothing");
    ASSERT_EQUAL(pcam->dev.capmt[0].version, version, "version untouched");

    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p1, 1), 0, "no-op update");
    ASSERT_EQUAL(read_capmts(), 0,
                 "the left streams still count, so nothing changed");
    ASSERT(capmt_lists_pid(before, p2->stream_pids[0].pid),
           "the CAM still runs the left program");
    packing_cam_close();
    return 0;
}

// A zap inside a packed CAPMT is one send: the new program takes the
// left one's place and the others keep their order.
int test_capmt_zap_is_one_send() {
    packing_cam_open();
    SPMT *p1 = packing_program(0x2201), *p2 = packing_program(0x2202),
         *p3 = packing_program(0x2203), *p4 = packing_program(0x2204);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    dvbca_process_pmt(&pcam->ad, p2, 0);
    dvbca_process_pmt(&pcam->ad, p3, 0);
    read_capmts();

    dvbca_del_pmt(&pcam->ad, p2);
    dvbca_process_pmt(&pcam->ad, p4, 0);
    ASSERT_EQUAL(pcam->dev.capmt[0].other_id[0], p4->id,
                 "the new program takes the left one's place");
    std::vector<uint8_t> last;
    ASSERT_EQUAL(read_capmts(&last), 1, "the zap is a single CAPMT");
    ASSERT(!capmt_lists_pid(last, p2->stream_pids[0].pid),
           "the left program is dropped by that send");
    ASSERT(capmt_lists_pid(last, p1->stream_pids[0].pid) &&
               capmt_lists_pid(last, p3->stream_pids[0].pid) &&
               capmt_lists_pid(last, p4->stream_pids[0].pid),
           "the running programs and the new one are listed");
    ASSERT_EQUAL(pcam->dev.capmt[0].sid, 0x2201, "program number kept");
    packing_cam_close();
    return 0;
}

// The first program leaving keeps the CAPMT running under the same
// program number; the next send compacts the places.
int test_capmt_first_leave_keeps_program() {
    packing_cam_open();
    SCAPMT *c = pcam->dev.capmt;
    SPMT *p1 = packing_program(0x2301), *p2 = packing_program(0x2302),
         *p3 = packing_program(0x2303);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    dvbca_process_pmt(&pcam->ad, p2, 0);
    read_capmts();

    dvbca_del_pmt(&pcam->ad, p1);
    ASSERT_EQUAL(read_capmts(), 0, "the first program leaves lazily");
    ASSERT(!PMT_ID_IS_VALID(c->pmt_id) && c->other_id[0] == p2->id,
           "the partner keeps its place");
    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p2, 1), 0,
                 "an update without the first program in place");
    ASSERT_EQUAL(read_capmts(), 0, "and it changes nothing");

    dvbca_process_pmt(&pcam->ad, p3, 0);
    ASSERT_EQUAL(read_capmts(), 1, "a join rewrites once");
    ASSERT_EQUAL(c->pmt_id, p3->id, "the join fills the first place");
    ASSERT_EQUAL(c->sid, 0x2301, "the program number is kept");
    packing_cam_close();
    return 0;
}

// The last program leaving releases the CAPMT without the streams kept
// for left partners, and forgets them.
int test_capmt_last_leave_drops_kept() {
    packing_cam_open();
    SCAPMT *c = pcam->dev.capmt;
    SPMT *p1 = packing_program(0x2501), *p2 = packing_program(0x2502);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    dvbca_process_pmt(&pcam->ad, p2, 0);
    read_capmts();
    dvbca_del_pmt(&pcam->ad, p2);

    std::vector<uint8_t> last;
    dvbca_del_pmt(&pcam->ad, p1);
    ASSERT_EQUAL(read_capmts(&last), 1, "the release is sent at once");
    ASSERT(capmt_lists_pid(last, p1->stream_pids[0].pid) &&
               !capmt_lists_pid(last, p2->stream_pids[0].pid),
           "only the last program is released");
    ASSERT_EQUAL(last[11], CA_PMT_CMD_ID_NOT_SELECTED, "as not selected");
    ASSERT_EQUAL(capmt_pmt_count(c), 0, "the CAPMT is free");
    for (int len : c->sent_es_len)
        ASSERT(len <= 0, "nothing is kept for the next channel");
    packing_cam_close();
    return 0;
}

// With 2 CAPMTs, a program back before the next send returns to its
// kept place instead of the least loaded CAPMT: nothing is sent.
int test_capmt_rejoin_takes_kept_place() {
    packing_cam_open();
    pcam->dev.max_ca_pmt = 2;
    SCAPMT *c0 = pcam->dev.capmt, *c1 = pcam->dev.capmt + 1;
    SPMT *p[6];
    for (int i = 0; i < 6; i++)
        p[i] = packing_program(0x2801 + i);
    for (int i = 0; i < 5; i++)
        ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p[i], 0), 0, "join");
    ASSERT(capmt_has_pmt(c0, p[2]->id) && capmt_pmt_count(c0) == 3 &&
               capmt_has_pmt(c1, p[3]->id) && capmt_pmt_count(c1) == 2,
           "PMTs 0, 2, 4 in the first CAPMT, 1 and 3 in the second");
    read_capmts();

    dvbca_del_pmt(&pcam->ad, p[3]);
    dvbca_del_pmt(&pcam->ad, p[2]);
    ASSERT_EQUAL(read_capmts(), 0, "both leave lazily");
    ASSERT(capmt_pmt_count(c1) < capmt_pmt_count(c0),
           "the second CAPMT is now the least loaded");

    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p[2], 0), 0, "rejoin");
    ASSERT(capmt_has_pmt(c0, p[2]->id), "back in its own CAPMT");
    ASSERT(!capmt_has_pmt(c1, p[2]->id), "not in the least loaded one");
    ASSERT_EQUAL(read_capmts(), 0, "the CAPMT is unchanged, nothing sent");

    // A different program does not take a kept place it does not match
    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p[5], 0), 0, "new program");
    ASSERT(capmt_has_pmt(c1, p[5]->id), "it goes to the least loaded");
    std::vector<uint8_t> last;
    ASSERT_EQUAL(read_capmts(&last), 1, "and rewrites that CAPMT once");
    ASSERT(!capmt_lists_pid(last, p[3]->stream_pids[0].pid),
           "dropping the left program it replaced");
    packing_cam_close();
    return 0;
}

// Guard against over-suppression, not the fix: a kept-place rejoin whose
// CAPMT changed (renumbered here) must still send once.
int test_capmt_changed_rejoin_still_sends() {
    packing_cam_open();
    SCAPMT *c = pcam->dev.capmt;
    SPMT *p1 = packing_program(0x2a01), *p2 = packing_program(0x2a02);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    dvbca_process_pmt(&pcam->ad, p2, 0);
    read_capmts();
    dvbca_del_pmt(&pcam->ad, p2);
    ASSERT_EQUAL(read_capmts(), 0, "the partner leaves lazily");

    c->sid = 0x2a0f;
    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p2, 0), 0, "rejoin");
    ASSERT_EQUAL(c->other_id[0], p2->id, "back in its kept place");
    std::vector<uint8_t> last;
    ASSERT_EQUAL(read_capmts(&last), 1, "the changed CAPMT is sent once");
    ASSERT_EQUAL((last[1] << 8 | last[2]), 0x2a0f, "with the new number");
    ASSERT(capmt_lists_pid(last, p1->stream_pids[0].pid) &&
               capmt_lists_pid(last, p2->stream_pids[0].pid),
           "both programs listed");
    packing_cam_close();
    return 0;
}

// A failed CAPMT write is reported as a retry and keeps no place, so
// the next PMT pass registers the program from scratch.
int test_capmt_write_failure_retries() {
    packing_cam_open();
    SPMT *p1 = packing_program(0x2b01);
    int fd = pcam->dev.fd;
    pcam->dev.fd = -1;
    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p1, 0), TABLES_RESULT_ERROR_RETRY,
                 "a failed write asks to retry");
    ASSERT_EQUAL(capmt_pmt_count(pcam->dev.capmt), 0, "no place is kept");

    pcam->dev.fd = fd;
    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p1, 0), 0, "the retry");
    ASSERT_EQUAL(read_capmts(), 1, "sends the CAPMT");
    ASSERT(capmt_has_pmt(pcam->dev.capmt, p1->id), "and registers it");
    packing_cam_close();
    return 0;
}

// Loopback CAPMT sends at once; holding it starves the TAPs
// and deadlocks the retry, so the CAM never starts.
int test_loopback_capmt_sends_at_once() {
    packing_cam_open();
    ddci_device_t loop = {};
    loop.id = 3;
    loop.enabled = 1;
    loop.loopback = 1;
    ddci_devices[3] = &loop;
    auto saved_enigma = opts.enigma;
    opts.enigma = 1;
    pcam->dev.mode = ca_mode::ENIGMA_DDCI;
    SPMT *p1 = packing_program(0x2c01);
    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p1, 0), 0, "loopback join sends");
    ASSERT_EQUAL(read_capmts(), 1, "CAPMT written at once");
    opts.enigma = saved_enigma;
    ddci_devices[3] = nullptr;
    packing_cam_close();
    return 0;
}

// ca_info on a fresh CA session re-sends the running CAPMT.
int test_capmt_resend_after_ca_session_reset() {
    packing_cam_open();
    ca_device_t &dev = pcam->dev;
    SPMT *p1 = packing_program(0x2d01), *p2 = packing_program(0x2d02);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    dvbca_process_pmt(&pcam->ad, p2, 0);
    ASSERT_EQUAL(read_capmts(), 2, "setup sends two CAPMTs");

    dev.fresh_ca_session = 1;
    ca_session_t s = {};
    s.ca = &dev;
    s.session_number = 2;
    uint8_t ca_info[2] = {0x0B, 0x00}; // one CAID: 0x0B00
    APP_CA_handler(&s, TAG_CA_INFO, ca_info, sizeof(ca_info));

    std::vector<uint8_t> last;
    ASSERT_EQUAL(read_capmts(&last), 1, "the reset re-sends the CAPMT");
    ASSERT(capmt_lists_pid(last, p1->stream_pids[0].pid) &&
               capmt_lists_pid(last, p2->stream_pids[0].pid),
           "both running programs are re-sent");

    APP_CA_handler(&s, TAG_CA_INFO, ca_info, sizeof(ca_info));
    ASSERT_EQUAL(read_capmts(), 0, "repeated ca_info does not resend");
    packing_cam_close();
    return 0;
}

// Two unpacked CAPMTs rebuild as ONLY for the first, ADD for the rest
int test_capmt_resend_only_then_add() {
    packing_cam_open();
    ca_device_t &dev = pcam->dev;
    dev.multiple_pmt = 0;
    dev.max_ca_pmt = 2;
    SPMT *p1 = packing_program(0x2d01), *p2 = packing_program(0x2d02);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    dvbca_process_pmt(&pcam->ad, p2, 0);
    ASSERT_EQUAL(read_capmts(), 2, "setup sends two CAPMTs");

    dev.fresh_ca_session = 1;
    ca_session_t s = {};
    s.ca = &dev;
    s.session_number = 2;
    uint8_t ca_info[2] = {0x0B, 0x00}; // one CAID: 0x0B00
    APP_CA_handler(&s, TAG_CA_INFO, ca_info, sizeof(ca_info));

    std::vector<int> mgmts = read_capmt_mgmts();
    ASSERT_EQUAL((int)mgmts.size(), 2, "both CAPMTs are re-sent");
    ASSERT(mgmts[0] == CLM_ONLY && mgmts[1] == CLM_ADD,
           "first re-send is ONLY, the rest ADD");
    packing_cam_close();
    return 0;
}

// A PMT stopped while the session is down must not come back
int test_capmt_no_resend_for_stopped_pmt() {
    packing_cam_open();
    ca_device_t &dev = pcam->dev;
    SPMT *p1 = packing_program(0x2d01);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    ASSERT_EQUAL(read_capmts(), 1, "setup sends the CAPMT");

    dev.state = CA_STATE_ACTIVE; // session down
    dvbca_del_pmt(&pcam->ad, p1);
    ASSERT_EQUAL(read_capmts(), 0, "no NOT_SELECTED while the session is down");

    dev.fresh_ca_session = 1;
    ca_session_t s = {};
    s.ca = &dev;
    s.session_number = 2;
    uint8_t ca_info[2] = {0x0B, 0x00}; // one CAID: 0x0B00
    APP_CA_handler(&s, TAG_CA_INFO, ca_info, sizeof(ca_info));
    ASSERT_EQUAL(read_capmts(), 0, "stopped PMT is not re-sent");
    packing_cam_close();
    return 0;
}

// A PMT deleted while the session is down writes no CAPMT at all
int test_capmt_no_resend_for_deleted_pmt() {
    packing_cam_open();
    ca_device_t &dev = pcam->dev;
    SPMT *p1 = packing_program(0x2d01);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    ASSERT_EQUAL(read_capmts(), 1, "setup sends the CAPMT");

    dev.state = CA_STATE_ACTIVE; // session down
    pmt_del(p1->id);

    dev.fresh_ca_session = 1;
    ca_session_t s = {};
    s.ca = &dev;
    s.session_number = 2;
    uint8_t ca_info[2] = {0x0B, 0x00}; // one CAID: 0x0B00
    APP_CA_handler(&s, TAG_CA_INFO, ca_info, sizeof(ca_info));
    ASSERT_EQUAL(read_capmts(), 0, "deleted PMT writes no CAPMT");
    packing_cam_close();
    return 0;
}

// ca_info with nothing running sends nothing
int test_capmt_ca_info_without_pmts_sends_nothing() {
    packing_cam_open();
    ca_device_t &dev = pcam->dev;
    dev.fresh_ca_session = 1;
    ca_session_t s = {};
    s.ca = &dev;
    s.session_number = 2;
    uint8_t ca_info[2] = {0x0B, 0x00}; // one CAID: 0x0B00
    APP_CA_handler(&s, TAG_CA_INFO, ca_info, sizeof(ca_info));
    ASSERT_EQUAL(read_capmts(), 0, "nothing active, nothing sent");
    packing_cam_close();
    return 0;
}

// A failed resend clears the tables masks so the normal path retries
int test_capmt_failed_resend_retries_via_tables() {
    packing_cam_open();
    ca_device_t &dev = pcam->dev;
    SPMT *p1 = packing_program(0x2d01);
    dvbca_process_pmt(&pcam->ad, p1, 0);
    ASSERT_EQUAL(read_capmts(), 1, "setup sends the CAPMT");
    int mask = 1 << dvbca_id;
    p1->ca_mask |= mask;

    dev.fresh_ca_session = 1;
    dev.fd = -1; // the resend write fails
    ca_session_t s = {};
    s.ca = &dev;
    s.session_number = 2;
    uint8_t ca_info[2] = {0x0B, 0x00}; // one CAID: 0x0B00
    APP_CA_handler(&s, TAG_CA_INFO, ca_info, sizeof(ca_info));
    dev.fd = pcam->fds[1];

    ASSERT_EQUAL(read_capmts(), 0, "failed resend writes nothing");
    ASSERT(!(p1->ca_mask & mask), "tables mask cleared for the retry");
    packing_cam_close();
    return 0;
}

#ifndef DISABLE_DDCI
// Loopback owns its stored CI slot; the enigma tuner on that slot
// stands down so /dev/ciX is driven only by the DDCI adapter.
int test_loopback_owns_ci_slot() {
    auto saved_enigma = opts.enigma;
    int saved_has_ci = has_ci;
    ddci_device_t *saved_ddci[MAX_ADAPTERS];
    memcpy(saved_ddci, ddci_devices, sizeof(saved_ddci));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    opts.enigma = 1;
    has_ci = 1;
    ASSERT_EQUAL(ddci_loopback_owns_slot(1), 0, "no loopback claims nothing");

    ddci_device_t loop = {};
    loop.id = 71;
    loop.loopback = 1;
    loop.slot_claimed.store(true);
    loop.ci_slot = 1;
    ddci_devices[71] = &loop;
    ASSERT_EQUAL(ddci_loopback_owns_slot(1), 1, "stored claim is read");
    loop.slot_claimed.store(false);
    ASSERT_EQUAL(ddci_loopback_owns_slot(1), 0, "close releases the claim");
    loop.slot_claimed.store(true);

    adapter tuner = {};
    tuner.id = 1;
    tuner.type = ADAPTER_DVB;
    ca_device_t *saved_ca1 = ca_devices[1];
    ca_devices[1] = nullptr;
    ASSERT_EQUAL(dvbca_init_dev(&tuner), TABLES_RESULT_ERROR_NORETRY,
                 "owned slot stands down");
    ASSERT(ca_devices[1] == nullptr, "no CA device opened for it");

    adapter other = {};
    other.id = 72;
    other.type = ADAPTER_DVB;
    ca_device_t *saved_ca72 = ca_devices[72];
    ca_devices[72] = nullptr;
    ASSERT_EQUAL(dvbca_init_dev(&other), TABLES_RESULT_OK,
                 "other slots still probe");
    ca_devices[72] = saved_ca72;

    ca_devices[1] = saved_ca1;

    memcpy(ddci_devices, saved_ddci, sizeof(saved_ddci));
    opts.enigma = saved_enigma;
    has_ci = saved_has_ci;
    return 0;
}

int test_loopback_init_without_stack_fails_loud() {
    auto saved_enigma = opts.enigma;
    int saved_has_ci = has_ci;
    ddci_device_t *saved_ddci[MAX_ADAPTERS];
    memcpy(saved_ddci, ddci_devices, sizeof(saved_ddci));
    memset(ddci_devices, 0, sizeof(ddci_devices));
    opts.enigma = 1;
    has_ci = 1;
    ddci_device_t loop = {};
    loop.id = 73;
    loop.enabled = 1;
    loop.loopback = 1;
    loop.slot_claimed.store(true);
    loop.ci_slot = 7; // no /dev/ci7 in test envs
    ddci_devices[73] = &loop;
    ca_device_t *saved_ca73 = ca_devices[73];
    ca_devices[73] = nullptr;
    adapter ad = {};
    ad.id = 73;
    ad.type = ADAPTER_DVB;
    ASSERT_EQUAL(dvbca_init_dev(&ad), TABLES_RESULT_ERROR_NORETRY,
                 "missing stack fails loud");
    ASSERT(ca_devices[73] == nullptr, "no CA device opened for it");
    ca_devices[73] = saved_ca73;
    memcpy(ddci_devices, saved_ddci, sizeof(saved_ddci));
    opts.enigma = saved_enigma;
    has_ci = saved_has_ci;
    return 0;
}
#endif

// CAPMT 0 = {1, 3}, CAPMT 1 = {2}: zapping 3 -> 4 -> 3 -> 4 restarts
// a resident once; the zaps back return to kept places.
int test_capmt_zap_back_keeps_places() {
    packing_cam_open();
    pcam->dev.max_ca_pmt = 2;
    SCAPMT *c0 = pcam->dev.capmt, *c1 = pcam->dev.capmt + 1;
    SPMT *ch1 = packing_program(0x2901), *ch2 = packing_program(0x2902),
         *ch3 = packing_program(0x2903), *ch4 = packing_program(0x2904);
    dvbca_process_pmt(&pcam->ad, ch1, 0);
    dvbca_process_pmt(&pcam->ad, ch2, 0);
    dvbca_process_pmt(&pcam->ad, ch3, 0);
    ASSERT(capmt_has_pmt(c0, ch1->id) && capmt_has_pmt(c0, ch3->id) &&
               capmt_has_pmt(c1, ch2->id) && capmt_pmt_count(c1) == 1,
           "CAPMT 0 carries channels 1 and 3, CAPMT 1 channel 2");
    read_capmts();

    dvbca_del_pmt(&pcam->ad, ch3);
    dvbca_process_pmt(&pcam->ad, ch4, 0);
    ASSERT(capmt_has_pmt(c1, ch4->id),
           "on a tie the CAPMT without kept places takes channel 4");
    std::vector<uint8_t> last;
    ASSERT_EQUAL(read_capmts(&last), 1, "the first zap is one send");
    ASSERT(capmt_lists_pid(last, ch2->stream_pids[0].pid) &&
               capmt_lists_pid(last, ch4->stream_pids[0].pid),
           "on CAPMT 1, next to channel 2");

    for (int i = 0; i < 2; i++) {
        dvbca_del_pmt(&pcam->ad, ch4);
        dvbca_process_pmt(&pcam->ad, ch3, 0);
        ASSERT(capmt_has_pmt(c0, ch3->id), "channel 3 back in CAPMT 0");
        dvbca_del_pmt(&pcam->ad, ch3);
        dvbca_process_pmt(&pcam->ad, ch4, 0);
        ASSERT(capmt_has_pmt(c1, ch4->id), "channel 4 back in CAPMT 1");
        ASSERT_EQUAL(read_capmts(), 0, "zapping back sends nothing");
    }
    packing_cam_close();
    return 0;
}

// Short or truncated MMI APDUs must not read past the buffer or send replies;
// choice_nb bounds the number of items read when != 0xFF.
int test_mmi_short_apdus_and_choice_bounds() {
    ca_clear_mmi_messages();
    packing_cam_open();
    ca_session_t *s = &pcam->dev.sessions[1];
    uint8_t drain[256];

    // 0-byte and 1-byte buffers on heap so ASan catches any out-of-bounds read.
    for (int tag :
         {TAG_DISPLAY_CONTROL, TAG_ENQUIRY, TAG_MENU_LAST, TAG_LIST_LAST}) {
        std::vector<uint8_t> empty;
        APP_MMI_handler(s, tag, empty.data(), 0);
        ASSERT(read(pcam->fds[0], drain, sizeof(drain)) < 0,
               "empty MMI APDU sends no reply");
    }
    for (int tag : {TAG_DISPLAY_CONTROL, TAG_ENQUIRY}) {
        std::vector<uint8_t> one = {0x01};
        APP_MMI_handler(s, tag, one.data(), 1);
        ASSERT(read(pcam->fds[0], drain, sizeof(drain)) < 0,
               "1-byte display_control/enquiry sends no reply");
    }

    // Truncated 0x82 length at the end of a menu item must not read past max.
    std::vector<uint8_t> trunc_len = {0xFF, 0x9F, 0x88, 0x03, 0x82, 0x00};
    APP_MMI_handler(s, TAG_MENU_LAST, trunc_len.data(),
                    static_cast<int>(trunc_len.size()));
    ssize_t trunc_n = read(pcam->fds[0], drain, sizeof(drain));
    ASSERT(trunc_n > 0, "truncated menu still closes the MMI session");
    while (read(pcam->fds[0], drain, sizeof(drain)) > 0) {
    }
    ASSERT(get_json_mmi().find("\"messages\":[]") != std::string::npos,
           "truncated menu with <3 header lines must not be recorded");

    // choice_nb = 1 means 4 text lines (title, subtitle, bottom, 1 choice);
    // test 0x81 long-form length and ensure trailing 0x82 header is ignored.
    std::vector<uint8_t> menu = {1};
    for (int i = 0; i < 3; i++) {
        menu.insert(menu.end(), {0x9F, 0x88, 0x03, 0x01, 'A'});
    }
    menu.insert(menu.end(), {0x9F, 0x88, 0x03, 0x81, 0x01, 'B'});
    menu.insert(menu.end(), {0x9F, 0x88, 0x03, 0x82});
    APP_MMI_handler(s, TAG_MENU_LAST, menu.data(),
                    static_cast<int>(menu.size()));
    ssize_t menu_n = read(pcam->fds[0], drain, sizeof(drain));
    ASSERT(menu_n > 0, "valid choice_nb=1 menu sends close reply");
    while (read(pcam->fds[0], drain, sizeof(drain)) > 0) {
    }
    std::string menu_json = get_json_mmi();
    ASSERT(menu_json.find("\"title\":\"A\",\"subtitle\":\"A\",\"bottom\":\"A\","
                          "\"items\":[\"B\"]") != std::string::npos,
           "choice_nb=1 with 0x81 item must record 1 item and ignore trailer");

    // Outer ca_read_apdu length exceeding SPDU buffer must be dropped safely.
    sockets cs{};
    cs.sid = pcam->dev.id;
    unsigned char open_mmi[6] = {0x91, 0x04, 0x00, 0x40, 0x00, 0x41};
    cs.buf = open_mmi;
    cs.rlen = sizeof(open_mmi);
    ASSERT_EQUAL(ca_read(&cs), 0, "open MMI session parsed");
    while (read(pcam->fds[0], drain, sizeof(drain)) > 0) {
    }
    std::vector<uint8_t> bad_apdu = {0x90, 0x02, 0x00, 0x01, 0x9F, 0x88, 0x07,
                                     0x81, 0xC8, 0x00, 0x04, 'P',  'I',  'N'};
    cs.buf = bad_apdu.data();
    cs.rlen = static_cast<int>(bad_apdu.size());
    ASSERT_EQUAL(ca_read(&cs), 0, "inflated outer APDU handled");
    ASSERT(read(pcam->fds[0], drain, sizeof(drain)) < 0,
           "inflated outer APDU must be dropped before APP_MMI_handler");
    ASSERT(get_json_mmi().find("\"last_seq\":1") != std::string::npos,
           "inflated outer APDU must not record an MMI message");

    packing_cam_close();
    ca_clear_mmi_messages();
    return 0;
}

static void append_mmi_line(std::vector<uint8_t> &apdu,
                            std::initializer_list<uint8_t> bytes,
                            uint32_t tag = TAG_TEXT_LAST) {
    // One allocation; growing from {0xFF} trips GCC 16 -Warray-bounds
    apdu.reserve(apdu.size() + 4 + bytes.size());
    apdu.push_back(static_cast<uint8_t>((tag >> 16) & 0xFF));
    apdu.push_back(static_cast<uint8_t>((tag >> 8) & 0xFF));
    apdu.push_back(static_cast<uint8_t>(tag & 0xFF));
    apdu.push_back(static_cast<uint8_t>(bytes.size()));
    apdu.insert(apdu.end(), bytes.begin(), bytes.end());
}

static std::vector<uint8_t> drain_cam_pipe(int fd) {
    std::vector<uint8_t> out;
    uint8_t buf[256];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        out.insert(out.end(), buf, buf + n);
    }
    return out;
}

static bool has_apdu_tag(const std::vector<uint8_t> &buf, uint32_t tag) {
    uint8_t t0 = static_cast<uint8_t>((tag >> 16) & 0xFF);
    uint8_t t1 = static_cast<uint8_t>((tag >> 8) & 0xFF);
    uint8_t t2 = static_cast<uint8_t>(tag & 0xFF);
    for (size_t i = 0; i + 2 < buf.size(); ++i) {
        if (buf[i] == t0 && buf[i + 1] == t1 && buf[i + 2] == t2)
            return true;
    }
    return false;
}

int test_mmi_json_empty() {
    ca_clear_mmi_messages();
    std::string json = get_json_mmi();
    const char *expected =
        "{\n\"last_changed\":0,\n\"last_seq\":0,\n\"messages\":[]\n}\n";
    ASSERT(json == expected, "empty get_json_mmi() output mismatch");
    return 0;
}

int test_mmi_enquiry_auto_answered_and_manual() {
    ca_clear_mmi_messages();
    packing_cam_open();
    ca_session_t *s = &pcam->dev.sessions[1];
    s->session_number = 3;

    // Empty pin_str with answer_length == 0 must not send TAG_ANSWER.
    pcam->dev.pin_str[0] = '\0';
    std::vector<uint8_t> enq0 = {0x00, 0, 'I', 'n', 'f', 'o'};
    APP_MMI_handler(s, TAG_ENQUIRY, enq0.data(), static_cast<int>(enq0.size()));
    std::vector<uint8_t> r0 = drain_cam_pipe(pcam->fds[0]);
    ASSERT(!has_apdu_tag(r0, TAG_ANSWER) && has_apdu_tag(r0, TAG_CLOSE_MMI),
           "0-length manual enquiry must send CLOSE without ANSWER");

    // Empty pin_str with answer_length == 4 must not send TAG_ANSWER.
    std::vector<uint8_t> enq1 = {0x01, 4,   'E', 'n', 't', 'e', 'r', ' ',
                                 'P',  'I', 'N', ':', ' ', '"', '1', '"'};
    APP_MMI_handler(s, TAG_ENQUIRY, enq1.data(), static_cast<int>(enq1.size()));
    std::vector<uint8_t> r1 = drain_cam_pipe(pcam->fds[0]);
    ASSERT(!has_apdu_tag(r1, TAG_ANSWER) && has_apdu_tag(r1, TAG_CLOSE_MMI),
           "manual enquiry must send CLOSE without ANSWER");

    // Configured pin_str with mismatched answer_length == 6 -> manual.
    strcpy(pcam->dev.pin_str, "9876");
    std::vector<uint8_t> enq_mis = {0x01, 6, 'P', 'I', 'N', '6'};
    APP_MMI_handler(s, TAG_ENQUIRY, enq_mis.data(),
                    static_cast<int>(enq_mis.size()));
    std::vector<uint8_t> r2 = drain_cam_pipe(pcam->fds[0]);
    ASSERT(!has_apdu_tag(r2, TAG_ANSWER) && has_apdu_tag(r2, TAG_CLOSE_MMI),
           "mismatched PIN length must not send ANSWER");

    // Configured pin_str matching answer_length == 4 -> sends TAG_ANSWER.
    std::vector<uint8_t> enq2 = {0x00, 4, 'P', 'I', 'N'};
    APP_MMI_handler(s, TAG_ENQUIRY, enq2.data(), static_cast<int>(enq2.size()));
    std::vector<uint8_t> r3 = drain_cam_pipe(pcam->fds[0]);
    ASSERT(has_apdu_tag(r3, TAG_ANSWER) && has_apdu_tag(r3, TAG_CLOSE_MMI),
           "matching PIN length must send both ANSWER and CLOSE");

    std::string json = get_json_mmi();
    ASSERT(json.find("\"last_seq\":4") != std::string::npos,
           "last_seq should be 4 after four enquiries");
    ASSERT(json.find("\"seq\":1") != std::string::npos &&
               json.find("\"blind\":0,\"auto_answered\":false,"
                         "\"text\":\"Info\"") != std::string::npos,
           "0-length enquiry with empty pin_str must have auto_answered:false");
    ASSERT(json.find("\"seq\":2") != std::string::npos &&
               json.find("\"blind\":1,\"auto_answered\":false,"
                         "\"text\":\"Enter PIN: \\\"1\\\"\"") !=
                   std::string::npos,
           "second enquiry should have auto_answered:false and escaped quotes");
    ASSERT(json.find("\"seq\":3") != std::string::npos &&
               json.find("\"blind\":1,\"auto_answered\":false,"
                         "\"text\":\"PIN6\"") != std::string::npos,
           "mismatched PIN length should have auto_answered:false");
    ASSERT(json.find("\"seq\":4") != std::string::npos &&
               json.find("\"blind\":0,\"auto_answered\":true,"
                         "\"text\":\"PIN\"") != std::string::npos,
           "fourth enquiry should have auto_answered:true");
    ASSERT(json.find("9876") == std::string::npos &&
               json.find("answer_length") == std::string::npos,
           "PIN value and answer_length oracle must never appear in /mmi.json");

    packing_cam_close();
    ca_clear_mmi_messages();
    return 0;
}

int test_mmi_menu_and_list_charset_and_0xff() {
    ca_clear_mmi_messages();
    packing_cam_open();
    ca_session_t *s = &pcam->dev.sessions[1];
    s->session_number = 2;

    // Menu with choice_nb = 0xFF, split title (TEXT_MORE + TEXT_LAST),
    // Latin-1 high bytes, 0x8A CR/LF + 0x86/0x87 emphasis, and >255-byte cap.
    std::vector<uint8_t> menu = {0xFF};
    append_mmi_line(menu, {0x10, 0x00, 0x01, 'M', 'e'}, TAG_TEXT_MORE);
    append_mmi_line(menu, {'n', 0xFC}, TAG_TEXT_LAST); // joined -> "Menü"
    append_mmi_line(menu, {'S', 'u', 'b'});
    append_mmi_line(menu, {'O', 'K'});
    append_mmi_line(menu, {'T', 'e', 's', 't', ' ', 0xE4, 0xF6, 0xFC});
    append_mmi_line(
        menu, {0x01, 0x86, 'L', 'i', 'n', 'e', '1', 0x87, 0x8A, 'L', '2'});
    // Overlong item: 200 'X' via 0x81 length in TEXT_MORE + 100 'X' in
    // TEXT_LAST.
    menu.insert(menu.end(), {0x9F, 0x88, 0x04, 0x81, 200});
    menu.insert(menu.end(), 200, 'X');
    menu.insert(menu.end(), {0x9F, 0x88, 0x03, 100});
    menu.insert(menu.end(), 100, 'X');
    menu.insert(menu.end(), {0x00, 0x00}); // 2 trailing padding bytes
    APP_MMI_handler(s, TAG_MENU_LAST, menu.data(),
                    static_cast<int>(menu.size()));
    drain_cam_pipe(pcam->fds[0]);

    // List with choice_nb = 1 plus trailing bytes after the 1st item.
    std::vector<uint8_t> list_apdu = {0x01};
    append_mmi_line(list_apdu, {'L', 'i', 's', 't'});
    append_mmi_line(list_apdu, {'S', '2'});
    append_mmi_line(list_apdu, {'B', '2'});
    append_mmi_line(list_apdu, {'O', 'n', 'l', 'y'});
    append_mmi_line(list_apdu, {'E', 'x', 't', 'r', 'a'});
    APP_MMI_handler(s, TAG_LIST_LAST, list_apdu.data(),
                    static_cast<int>(list_apdu.size()));
    drain_cam_pipe(pcam->fds[0]);

    std::string json = get_json_mmi();
    std::string x255(MAX_MMI_TEXT_LEN, 'X');
    std::string x256(MAX_MMI_TEXT_LEN + 1, 'X');
    ASSERT(json.find("\"type\":\"menu\",\"title\":\"Men\xC3\xBC\","
                     "\"subtitle\":\"Sub\",\"bottom\":\"OK\","
                     "\"items\":[\"Test \xC3\xA4\xC3\xB6\xC3\xBC\","
                     "\"Line1\\nL2\",\"" +
                     x255 + "\"]") != std::string::npos,
           "menu should join TEXT_MORE+TEXT_LAST, strip C0/0x86/0x87, map 0x8A "
           "to \\n, and cap joined item at 255 bytes");
    ASSERT(json.find(x256) == std::string::npos,
           "joined item must not exceed MAX_MMI_TEXT_LEN");
    ASSERT(json.find("\"type\":\"list\",\"title\":\"List\","
                     "\"subtitle\":\"S2\",\"bottom\":\"B2\","
                     "\"items\":[\"Only\"]") != std::string::npos,
           "list with choice_nb=1 must stop after 1 item and ignore extra");
    ASSERT(json.find("Extra") == std::string::npos,
           "trailing item past choice_nb must not be recorded");

    packing_cam_close();
    ca_clear_mmi_messages();
    return 0;
}

int test_mmi_bad_text_tag_rejected() {
    ca_clear_mmi_messages();
    packing_cam_open();
    ca_session_t *s = &pcam->dev.sessions[1];

    std::vector<uint8_t> bad_menu = {0x01};
    append_mmi_line(bad_menu, {'T'});
    append_mmi_line(bad_menu, {'S'}, 0x9F8899); // invalid text tag
    append_mmi_line(bad_menu, {'B'});
    append_mmi_line(bad_menu, {'I'});
    APP_MMI_handler(s, TAG_MENU_LAST, bad_menu.data(),
                    static_cast<int>(bad_menu.size()));
    drain_cam_pipe(pcam->fds[0]);

    std::string json = get_json_mmi();
    ASSERT(json.find("\"messages\":[]") != std::string::npos,
           "menu with invalid text tag must not be recorded");

    packing_cam_close();
    ca_clear_mmi_messages();
    return 0;
}

int test_mmi_ring_eviction_and_teardown() {
    ca_clear_mmi_messages();
    packing_cam_open();
    ca_session_t *s = &pcam->dev.sessions[1];

    for (int i = 1; i <= 18; ++i) {
        char label[16];
        int n = snprintf(label, sizeof(label), "Prompt-%d", i);
        std::vector<uint8_t> enq = {0x00, 4};
        enq.insert(enq.end(), label, label + n);
        APP_MMI_handler(s, TAG_ENQUIRY, enq.data(),
                        static_cast<int>(enq.size()));
        drain_cam_pipe(pcam->fds[0]);
    }

    std::string json = get_json_mmi();
    ASSERT(json.find("\"last_seq\":18") != std::string::npos,
           "last_seq should be 18 after 18 messages");
    ASSERT(json.find("\"Prompt-1\"") == std::string::npos &&
               json.find("\"Prompt-2\"") == std::string::npos,
           "oldest 2 messages should be evicted when ring cap is 16");
    ASSERT(json.find("\"seq\":3") != std::string::npos &&
               json.find("\"Prompt-3\"") != std::string::npos &&
               json.find("\"seq\":18") != std::string::npos &&
               json.find("\"Prompt-18\"") != std::string::npos,
           "messages 3..18 should remain in ring buffer");

    // Teardown clears messages for this CA slot and advances last_seq once.
    ca_teardown(&pcam->dev);
    std::string after = get_json_mmi();
    ASSERT(after.find("\"last_seq\":19") != std::string::npos,
           "ca_teardown should bump last_seq when removing slot messages");
    ASSERT(after.find("\"messages\":[]") != std::string::npos,
           "ca_teardown should clear slot messages");

    // Second teardown on an empty ring must not bump last_seq.
    ca_teardown(&pcam->dev);
    ASSERT(get_json_mmi().find("\"last_seq\":19") != std::string::npos,
           "ca_teardown on empty ring must not bump last_seq");

    packing_cam_close();
    ca_clear_mmi_messages();
    return 0;
}

// Forced -c CAIDs must survive ca_teardown(), while CAM-reported ones clear.
int test_ca_teardown_preserves_forced_caids() {
    ca_device_t dev{};
    dev.id = 0;
    dev.has_forced_caids = 1;
    dev.caids = 2;
    dev.caid[0] = 0x0664;
    dev.caid[1] = 0x0B00;
    ca_teardown(&dev);
    ASSERT_EQUAL(dev.caids, 2, "forced CAIDs preserved across teardown");
    ASSERT_EQUAL(dev.caid[0], 0x0664, "first forced CAID intact");

    dev.has_forced_caids = 0;
    ca_teardown(&dev);
    ASSERT_EQUAL(dev.caids, 0, "non-forced CAIDs cleared on teardown");
    return 0;
}

// A CI+ AES-128 key starting with 0x00 must still replay on PMT join.
int test_dvbca_replays_ciplus_key_with_leading_zero() {
    if (!get_op_for_algo(CA_ALGO_AES128_CBC))
        init_algo_aes();
    packing_cam_open();
    memset(pcam->dev.key, 0, sizeof(pcam->dev.key));
    memset(pcam->dev.iv, 0, sizeof(pcam->dev.iv));
    pcam->dev.key[0][15] = 0x42; // leading zero, non-zero tail
    pcam->dev.key[1][7] = 0x99;

    SPMT *p = packing_program(0x2801);
    ASSERT_EQUAL(dvbca_process_pmt(&pcam->ad, p, 0), 0, "PMT join succeeds");
    drain_cam_pipe(pcam->fds[0]);

    // send_cw() returns 1 ("already exist") when the key was already replayed.
    ASSERT_EQUAL(send_cw(p->id, CA_ALGO_AES128_CBC, 0, pcam->dev.key[0],
                         pcam->dev.iv[0], 3600, NULL),
                 1, "even key with leading 0x00 replayed");
    ASSERT_EQUAL(send_cw(p->id, CA_ALGO_AES128_CBC, 1, pcam->dev.key[1],
                         pcam->dev.iv[1], 3600, NULL),
                 1, "odd key with leading 0x00 replayed");
    packing_cam_close();
    return 0;
}

// Session slot 0 (wire session 1) must be found by find_session_for_resource.
int test_find_session_for_resource_slot_zero() {
    ca_device_t dev{};
    dev.sessions[0].handler.resource = 0x00030041;
    ASSERT(find_session_for_resource(&dev, 0x00030041) == &dev.sessions[0],
           "session slot 0 found");
    return 0;
}

// get_bin_from_nibble() must only accept hex digits 0-9, A-F, a-f.
int test_str2bin_rejects_non_hex() {
    char text[] = "0aF9gGzZ";
    uint8_t out[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    str2bin(out, text, 8);
    ASSERT_EQUAL(out[0], 0x0A, "0a decoded");
    ASSERT_EQUAL(out[1], 0xF9, "F9 decoded");
    ASSERT_EQUAL(out[2], 0x00, "gG rejected as 0");
    ASSERT_EQUAL(out[3], 0x00, "zZ rejected as 0");
    return 0;
}

// Transient EAGAIN on a non-blocking CA fd must retry until writable.
int test_ca_write_tpdu_retries_eagain() {
    int fds[2];
    ASSERT_EQUAL(pipe(fds), 0, "pipe created");
    int flags = fcntl(fds[1], F_GETFL, 0);
    ASSERT(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0, "non-blocking");

    uint8_t fill[4096];
    memset(fill, 0xAA, sizeof(fill));
    while (write(fds[1], fill, sizeof(fill)) > 0) {
    }
    ASSERT(errno == EAGAIN || errno == EWOULDBLOCK, "pipe filled to EAGAIN");

    ca_device_t dev{};
    dev.id = 67;
    dev.fd = fds[1];
    dev.mode = ca_mode::DVB;
    uint8_t payload[4] = {1, 2, 3, 4};

    std::thread drainer([fd = fds[0]] {
        usleep(10000);
        uint8_t buf[4096];
        while (true) {
            struct pollfd pfd = {fd, POLLIN, 0};
            if (poll(&pfd, 1, 20) <= 0)
                break;
            if (read(fd, buf, sizeof(buf)) <= 0)
                break;
        }
    });
    int rc = ca_write_tpdu(&dev, T_DATA_LAST, payload, sizeof(payload));
    close(fds[1]);
    drainer.join();
    close(fds[0]);
    ASSERT_EQUAL(rc, 0, "TPDU write succeeded after EAGAIN cleared");
    return 0;
}

int main() {
    opts.log = 1;
    opts.debug = 255;
    opts.cache_dir = "/tmp";

    strcpy(thread_info[thread_index].thread_name, "test_ca");
    memset(&d, 0, sizeof(d));
    memset(d.capmt, -1, sizeof(d.capmt));
    d.enabled = 1;
    d.multiple_pmt = 1;
    d.max_ca_pmt = 1;

    TEST_FUNC(test_set_ca_channels_parsing(),
              "testing set_ca_channels parsing");
    TEST_FUNC(test_get_ca_caids_string(), "testing CAID string generation");
    TEST_FUNC(test_multiple_pmt(), "testing CA multiple pmt");
    memset(d.capmt, -1, sizeof(d.capmt));
    TEST_FUNC(test_capmt_uses_empty_slots_first(),
              "testing that a new PMT uses an empty CAPMT when there is one");
    TEST_FUNC(test_capmt_packs_three_pmts(),
              "testing that ** packs 3 PMTs in every CAPMT");
    TEST_FUNC(test_capmt_single_star_packs_two(),
              "testing that a single * packs at most 2 PMTs");
    TEST_FUNC(test_create_capmt_three_pmts(),
              "testing create_capmt with 3 PMTs");
    TEST_FUNC(test_capmt_release_on_last_pmt(),
              "testing that the last PMT of a CAPMT is released on the CAM");
    TEST_FUNC(test_capmt_joins_send_at_once(),
              "testing that partner joins are each sent at once");
    TEST_FUNC(test_capmt_partner_leave_is_lazy(),
              "testing that a partner leave does not rewrite the CAPMT");
    TEST_FUNC(test_capmt_zap_is_one_send(),
              "testing that a zap in a packed CAPMT is one send");
    TEST_FUNC(test_capmt_first_leave_keeps_program(),
              "testing that the first program leaving keeps the CAPMT");
    TEST_FUNC(test_capmt_last_leave_drops_kept(),
              "testing that the release drops the left partners");
    TEST_FUNC(test_capmt_rejoin_takes_kept_place(),
              "testing that a rejoin returns to its kept place");
    TEST_FUNC(test_capmt_zap_back_keeps_places(),
              "testing that zapping back and forth keeps kept places");
    TEST_FUNC(test_capmt_changed_rejoin_still_sends(),
              "testing that a changed rejoin is not suppressed");
    TEST_FUNC(test_capmt_write_failure_retries(),
              "testing that a failed CAPMT write is retried");
    TEST_FUNC(test_loopback_capmt_sends_at_once(),
              "testing that loopback CAPMT is not held");
    TEST_FUNC(test_capmt_resend_after_ca_session_reset(),
              "testing that a CA session reset re-sends the CAPMT");
    TEST_FUNC(test_capmt_resend_only_then_add(),
              "testing that the resend rebuilds with ONLY then ADD");
    TEST_FUNC(test_capmt_no_resend_for_stopped_pmt(),
              "testing that a PMT stopped while down is not re-sent");
    TEST_FUNC(test_capmt_no_resend_for_deleted_pmt(),
              "testing that a PMT deleted while down writes no CAPMT");
    TEST_FUNC(test_capmt_ca_info_without_pmts_sends_nothing(),
              "testing that ca_info with nothing active sends nothing");
    TEST_FUNC(test_capmt_failed_resend_retries_via_tables(),
              "testing that a failed resend clears the tables masks");
#ifndef DISABLE_DDCI
    TEST_FUNC(test_loopback_owns_ci_slot(),
              "testing that the tuner yields its CI slot to the loopback");
    TEST_FUNC(test_loopback_init_without_stack_fails_loud(),
              "testing loopback init without a stack fails loud");
#endif
    TEST_FUNC(test_get_authdata_filename(), "testing filename helper function");
    TEST_FUNC(test_capmt_content_hash_masks_version_and_listmgmt(),
              "testing the CAPMT hash masks version and listmgmt");
    TEST_FUNC(test_create_capmt_single_clear(),
              "testing create_capmt with single PMT without CA descriptors");
    TEST_FUNC(test_create_capmt_single_pmt_scrambled(),
              "testing create_capmt with single PMT with program-level CA "
              "descriptors");
    TEST_FUNC(test_create_capmt_multiple_pmt_scrambled(),
              "testing create_capmt with multiple PMTs with program-level CA "
              "descriptors");
    TEST_FUNC(test_create_capmt_both_pmt_and_other_with_caids(),
              "testing create_capmt with both PMT and other with CAIDs");
    TEST_FUNC(test_create_capmt_both_pmt_and_other_many_streams(),
              "testing create_capmt with both PMT and other with many streams");
    TEST_FUNC(test_create_capmt_not_selected(),
              "testing create_capmt with the not_selected command id");
    TEST_FUNC(test_create_capmt_size_near_limit(),
              "testing create_capmt size near 1500 byte limit");
    TEST_FUNC(test_create_capmt_respects_length(),
              "testing create_capmt truncates to its length");
    TEST_FUNC(
        test_close_pmt_after_caid_update(),
        "testing CA release of a PMT stopped after a CA descriptor update");
    TEST_FUNC(test_ca_reset_ready_immediately(),
              "testing CAM ready after a single reset");
    TEST_FUNC(test_ca_reset_retries_present_module(),
              "testing CAM reset retry when the module misses a reset");
    TEST_FUNC(test_ca_reset_no_module_no_retry(),
              "testing no CAM reset retry without a module");
    TEST_FUNC(test_ca_reset_gives_up_after_attempts(),
              "testing CAM reset gives up after all attempts");
    TEST_FUNC(test_ca_reset_io_error(), "testing CAM reset io errors");
    TEST_FUNC(test_ca_reconnect_due(), "testing reconnect due gating");
    TEST_FUNC(test_ca_teardown_releases_pmts(),
              "testing teardown releases PMTs for resend");
    TEST_FUNC(test_ca_close_null_safe(), "testing ca_close guards");
    TEST_FUNC(test_is_ca_initializing_reconnect_pending(),
              "testing reconnect pending counts as initializing");
    TEST_FUNC(test_ca_slot_has_module(), "testing slot presence flags");
    TEST_FUNC(test_ca_init_failed(), "testing failed init stays enabled");
    TEST_FUNC(test_ca_reconnect_poller(), "testing reconnect poller gating");
    TEST_FUNC(test_ca_keepalive_counts_failures(),
              "testing keepalive failure counting");
    TEST_FUNC(test_ca_cmd_watchdog(), "testing command watchdog");
    TEST_FUNC(test_ci_cert_verify_cb(), "testing the CI+ certificate callback");
    TEST_FUNC(test_ca_large_capmt(), "testing a CAPMT over 4 KB");
    TEST_FUNC(test_ca_read_tpdu_outcomes(), "testing TPDU read outcomes");
    TEST_FUNC(test_ca_read_enigma_removal(), "testing enigma removal close");
    TEST_FUNC(test_dvbca_init_dev_guards(), "testing init device guards");
    TEST_FUNC(test_tables_clear_pmt_ca_masks(), "testing shared mask clearer");
    TEST_FUNC(test_ca_timeout_branches(), "testing timeout branches");
    TEST_FUNC(test_ca_read_guards(), "testing ca_read guards");
    TEST_FUNC(test_ca_app_info_name_bounds(), "testing CAM name bounds");
    TEST_FUNC(test_ca_open_session_table_full(),
              "testing an open session request with no free session");
    TEST_FUNC(test_ca_open_session_unknown_resource(),
              "testing an open session request for an unknown resource");
    TEST_FUNC(test_ca_reconnect_success(), "testing reconnect success path");
    TEST_FUNC(test_ca_read_resets_fails(), "testing ca_read sign of life");
    TEST_FUNC(test_send_skips_stale_set(), "testing stale mask-set skip");
    TEST_FUNC(test_ca_read_bad_session(), "testing bad session drop");
    TEST_FUNC(test_mmi_short_apdus_and_choice_bounds(),
              "testing MMI short APDU and choice_nb bounds");
    TEST_FUNC(test_mmi_json_empty(), "testing empty /mmi.json output");
    TEST_FUNC(test_mmi_enquiry_auto_answered_and_manual(),
              "testing MMI enquiry recording and PIN privacy");
    TEST_FUNC(test_mmi_menu_and_list_charset_and_0xff(),
              "testing MMI menu/list charset decoding and choice_nb=0xFF");
    TEST_FUNC(test_mmi_bad_text_tag_rejected(),
              "testing MMI menu with invalid text tag is rejected");
    TEST_FUNC(test_mmi_ring_eviction_and_teardown(),
              "testing MMI ring buffer eviction and ca_teardown clear");
    TEST_FUNC(test_ca_teardown_preserves_forced_caids(),
              "testing ca_teardown preserves forced -c CAIDs");
    TEST_FUNC(test_dvbca_replays_ciplus_key_with_leading_zero(),
              "testing CI+ key replay when first byte is 0x00");
    TEST_FUNC(test_find_session_for_resource_slot_zero(),
              "testing find_session_for_resource checks slot 0");
    TEST_FUNC(test_str2bin_rejects_non_hex(),
              "testing str2bin rejects non-hex characters");
    TEST_FUNC(test_ca_write_tpdu_retries_eagain(),
              "testing ca_write_tpdu retries transient EAGAIN");
    free_all_adapters();
    pmts.destroy_all();
    fflush(stdout);
    return 0;
}
