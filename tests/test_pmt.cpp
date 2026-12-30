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
#include "tables.h"
#include "utils.h"
#include "utils/testing.h"
#include "utils/ticks.h"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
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
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#define DEFAULT_LOG LOG_PMT

// Forward declarations
descriptor_t create_descriptor(const uint8_t *data);
void cache_pmt_for_adapter(adapter *ad, SPMT *pmt);
void pmt_add_active_pmt(adapter *ad, int pmt_id);
void start_active_pmts(adapter *ad);
SPMT *get_pmt_for_sid_pid(int aid, int sid, int pid);
int decrypt_batch(SPMT *pmt);

// pmts[id] for an id from pmt_add(); unlike get_pmt(), also when disabled
static SPMT *pmt_slot(int id) { return pmts[static_cast<size_t>(id)]; }

uint8_t packet[188] = {
    0x47, 0x40, 0xff, 0x99, 0x14, 0x4c, 0x83, 0x7f, 0x46, 0xba, 0xb8, 0x12,
    0xfb, 0x83, 0xf7, 0x50, 0x9c, 0x73, 0x55, 0xe1, 0x8a, 0x1a, 0x54, 0x66,
    0x87, 0xb1, 0xd6, 0x04, 0x10, 0xc4, 0xa9, 0xb8, 0x53, 0x4e, 0x75, 0x11,
    0xcd, 0xaf, 0xd7, 0x05, 0x9c, 0xea, 0x08, 0x65, 0x3b, 0x36, 0x62, 0xac,
    0xb2, 0x2c, 0xd3, 0x42, 0xb8, 0xfd, 0x67, 0x4d, 0xbf, 0xa3, 0x04, 0x4d,
    0x0c, 0x0b, 0xb6, 0x70, 0x3f, 0xaf, 0xcc, 0x26, 0x8c, 0xf2, 0x92, 0x7d,
    0x64, 0x37, 0x18, 0x48, 0x0b, 0xd5, 0xd6, 0x50, 0x2c, 0x79, 0xc5, 0xd9,
    0x30, 0xb9, 0xb5, 0x9f, 0xca, 0x12, 0x0a, 0x10, 0xf2, 0x36, 0xa2, 0x23,
    0x3c, 0xc9, 0xb7, 0x70, 0x08, 0xfb, 0x94, 0x1d, 0x36, 0x79, 0x04, 0x5e,
    0xe6, 0x70, 0xfa, 0xaf, 0xe4, 0x12, 0x51, 0xad, 0x53, 0xb1, 0x48, 0xb7,
    0x25, 0x67, 0x3c, 0xf5, 0x6f, 0x47, 0xe2, 0x97, 0xe4, 0x93, 0xcb, 0x87,
    0x4f, 0x77, 0x49, 0x7a, 0x7b, 0x7e, 0x26, 0xe0, 0xc9, 0xb4, 0x6e, 0x6a,
    0x52, 0xb8, 0xab, 0x25, 0xbf, 0x33, 0xb9, 0x4b, 0x25, 0x39, 0x26, 0x24,
    0xaa, 0xa6, 0x19, 0xe1, 0x3f, 0xbd, 0x33, 0x7f, 0xd9, 0xa5, 0xb4, 0x25,
    0x44, 0xb1, 0x45, 0xee, 0xee, 0x25, 0x04, 0x47, 0xcd, 0x63, 0x81, 0x03,
    0x15, 0x59, 0x58, 0x1d, 0x00, 0x00, 0x00, 0x00};
uint8_t cw0[] = {0x64, 0xBB, 0x0E, 0x2D, 0x98, 0xAD, 0x8C, 0xD1};
uint8_t cw1[] = {0x77, 0xC1, 0x1F, 0x57, 0x96, 0xFB, 0xC3, 0x54};
uint8_t cw_invalid[] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};

extern SCW *cws[MAX_CW];

int test_descriptor_equality() {
    const uint8_t descr1_data[] = {0x09, 0x04, 0x0B, 0x00, 0x05, 0x73};
    descriptor_t descr1 = create_descriptor(descr1_data);

    // other type
    const uint8_t descr2_data[] = {0x01, 0x04, 0x0B, 0x00, 0x05, 0x73};
    descriptor_t descr2 = create_descriptor(descr2_data);

    // other length
    const uint8_t descr3_data[] = {0x09, 0x02, 0x0B, 0x00};
    descriptor_t descr3 = create_descriptor(descr3_data);

    // other data
    const uint8_t descr4_data[] = {0x09, 0x04, 0x0B, 0x00, 0x05, 0xAB};
    descriptor_t descr4 = create_descriptor(descr4_data);

    // identical
    const uint8_t descr5_data[] = {0x09, 0x04, 0x0B, 0x00, 0x05, 0x73};
    descriptor_t descr5 = create_descriptor(descr5_data);

    ASSERT(descr1 != descr2, "descr1 and descr2 should not match");
    ASSERT(descr1 != descr3, "descr1 and descr3 should not match");
    ASSERT(descr1 != descr4, "descr1 and descr4 should not match");
    ASSERT(descr1 == descr1, "descr1 should match itself");
    ASSERT(descr1 == descr5, "descr1 and descr5 should match");

    return 0;
}

int test_descriptor_caid_capid_getters() {
    const uint8_t descr1_data[] = {0x09, 0x04, 0x0B, 0x00, 0x05, 0x73};
    descriptor_t descr1 = create_descriptor(descr1_data);

    ASSERT(descr1.get_ca_descriptor_caid() == 0x0B00, "CAID mismatch");
    ASSERT(descr1.get_ca_descriptor_capid() == 0x0573, "CA PID mismatch");

    return 0;
}

int test_decrypt() {
    size_t i, max_len = 1000;
    opts.adapter_buffer = 188 * 1000;
    a[0] = adapter_alloc();
    a[0]->id = 0;
    a[0]->pids[0].pid = 0xff;
    a[0]->pids[0].flags = 1;
    a[0]->pids[0].pmt = 0;
    a[0]->enabled = 1;
    pmt_add(0, 0, 100);
    // Claims reference listed streams; the decrypt path skips stale ones.
    pmt_add_stream_pid(pmts[0], 0xff, 2, false, true);
    for (i = 0; i < max_len; i++) {
        memcpy(a[0]->buf + i * sizeof(packet), packet, sizeof(packet));
    }
    a[0]->rlen = static_cast<int>(max_len * sizeof(packet));
    init_algo();
    uint8_t ecm = 0;
    send_cw(0, CA_ALGO_DVBCSA, 0, cw_invalid, NULL, 25, &ecm);
    send_cw(0, CA_ALGO_DVBCSA, 0, cw0, NULL, 25, &ecm);
    send_cw(0, CA_ALGO_DVBCSA, 1, cw1, NULL, 25, &ecm);
    send_cw(0, CA_ALGO_DVBCSA, 0, cw_invalid, NULL, 25, &ecm);

    SPMT_batch batch[1] = {{.data = packet, .len = sizeof(packet)}};
    ASSERT(0 != test_decrypt_packet(cws[0], batch, 1),
           "test_decrypt_packet expected to fail");
    ASSERT(0 == test_decrypt_packet(cws[1], batch, 1),
           "test_decrypt_packet expected to work");

    // Without a packet start the CW cannot be verified: no decrypt stamp
    for (i = 0; i < max_len; i++)
        a[0]->buf[i * sizeof(packet) + 1] &= static_cast<uint8_t>(~0x40);
    SPMT *pmt_t1 = pmts[0];
    pmt_t1->last_scrambled_pkt = pmt_t1->last_decrypt_ok = -1;
    pmt_decrypt_stream(a[0]);
    SPMT *pmt_t2 = pmts[0];
    ASSERT(pmt_t2->last_scrambled_pkt >= 0, "scrambled packets stamped");
    ASSERT_EQUAL(pmt_t2->last_decrypt_ok, -1, "unverified CW not stamped");
    for (i = 0; i < max_len; i++)
        memcpy(a[0]->buf + i * sizeof(packet), packet, sizeof(packet));

    pmt_decrypt_stream(a[0]);
    uint8_t *b = a[0]->buf + (max_len - 1) * sizeof(packet);
    ASSERT(b[4] + b[5] + b[6] == 1, "MPEG header expected");
    SPMT *dec_pmt = pmts[0];
    ASSERT(dec_pmt->last_decrypt_ok >= dec_pmt->last_scrambled_pkt,
           "a verified decrypt is stamped");
    hexdump("adapter buffer ", a[0]->buf, 188);
    free(a[0]->buf);
    delete a[0];
    a[0] = nullptr;
    delete pmts[0];
    pmts.slot(0) = nullptr;
    return 0;
}

int test_wait_pusi() {
    int i, max_len = 3 * 188;
    opts.adapter_buffer = 188 * 1000;
    a[0] = adapter_alloc();
    a[0]->id = 0;
    a[0]->pids[0].pid = 0xff;
    a[0]->pids[0].flags = 1;
    a[0]->pids[0].pmt = 0;
    a[0]->enabled = 1;
    memset(a[0]->buf, 0, static_cast<size_t>(a[0]->lbuf));
    for (i = 0; i < max_len; i += 188) {
        uint8_t *b = a[0]->buf + i;
        b[0] = 0x47;
        b[1] = 0x00; // no packet start
        b[2] = 0xFF; // pid
        b[3] = 0xC0; // encrypted + parity 1
    }
    // second packet changes parity
    a[0]->buf[1 * 188 + 3] = 0x80;

    // keep the same parity
    a[0]->buf[2 * 188 + 3] = 0x80;
    a[0]->buf[2 * 188 + 1] |= 0x40;

    ASSERT(wait_pusi(a[0], 1 * 188) == 0, "wait_pusi failed");
    ASSERT(wait_pusi(a[0], 2 * 188) == 1, "getItem should not fail");
    ASSERT(wait_pusi(a[0], 3 * 188) == 0, "getItem should not fail");
    free(a[0]->buf);
    delete a[0];
    a[0] = nullptr;
    return 0;
}

int test_assemble_packet_adaptation() {
    unsigned char ts_packet[] = {
        0x47, 0x41, 0x33, 0x3f, 0x68, 0x0,  0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0x0,  0x2,  0xb0, 0x4b, 0x4,  0xdd, 0xc7, 0x0,  0x0,  0xe3, 0xef,
        0xf0, 0x0,  0x1b, 0xe3, 0xef, 0xf0, 0x18, 0x28, 0x4,  0x64, 0x0,  0x28,
        0x3f, 0x9,  0x4,  0x9,  0x6a, 0xe5, 0x6b, 0x9,  0x4,  0x9,  0x58, 0xe5,
        0xcf, 0x9,  0x4,  0x6,  0xcd, 0xe6, 0x33, 0x6,  0xe4, 0x53, 0xf0, 0x1c,
        0xa,  0x4,  0x65, 0x6e, 0x67, 0x0,  0x6a, 0x2,  0x40, 0x8,  0x9,  0x4,
        0x9,  0x6a, 0xe5, 0x6b, 0x9,  0x4,  0x9,  0x58, 0xe5, 0xcf, 0x9,  0x4,
        0x6,  0xcd, 0xe6, 0x33, 0xc9, 0x52, 0xa8, 0xed};
    SFilter f;
    f.id = 0;
    f.flags = FILTER_CRC;
    int data = assemble_packet(&f, ts_packet);
    ASSERT_EQUAL(data, 78, "asemble_packet failed when using adaptation")
    ASSERT_EQUAL(f.data[0], 0x02,
                 "asemble_packet failed when using adaptation on first byte")
    return 0;
}

int test_assemble_packet() {
    unsigned char ts_packet[] = {
        0x47, 0x46, 0x31, 0x14, 0x0,  0x80, 0x70, 0x78, 0x41, 0x0,  0x2,  0x0,
        0x55, 0x4,  0x8,  0x40, 0x6f, 0x5a, 0x1d, 0xe8, 0x21, 0x5e, 0xda, 0x28,
        0xab, 0xbe, 0xe4, 0xe2, 0x6f, 0x8e, 0xbb, 0x2f, 0x2,  0xa0, 0x91, 0xe6,
        0x51, 0x81, 0xe,  0x93, 0xcf, 0xf7, 0x71, 0x56, 0x2d, 0x56, 0xf4, 0x94,
        0xbb, 0xd0, 0x9d, 0xb3, 0x3c, 0x6f, 0xc7, 0xc3, 0x19, 0xc8, 0x38, 0xed,
        0x1f, 0x3d, 0x26, 0x33, 0x65, 0xde, 0xb2, 0xc1, 0xf5, 0x5e, 0x1a, 0x2e,
        0x9e, 0xa3, 0x30, 0x3,  0x3f, 0x50, 0xa9, 0xf,  0x15, 0x2,  0x86, 0xb2,
        0x55, 0xf1, 0xbf, 0x6e, 0x6e, 0x5,  0x1,  0x9b, 0xd4, 0xc5, 0x55, 0xe3,
        0x96, 0xeb, 0x5d, 0xd2, 0xfc, 0x23, 0xfa, 0xb1, 0xa,  0x67, 0xfe, 0x6a,
        0xde, 0x56, 0x30, 0xee, 0x51, 0xc1, 0x96, 0x31, 0xe0, 0x8b, 0x25, 0x14,
        0x1,  0xcb, 0xcb, 0x86, 0xbd, 0x10, 0xf6, 0xf9, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    SFilter f;
    f.id = 0;
    f.flags = 0;
    int data = assemble_packet(&f, ts_packet);
    ASSERT_EQUAL(data, 123, "asemble_packet failed without adaptation")
    ASSERT_EQUAL(
        f.data[0], 0x80,
        "asemble_packet failed without adaptation failed on first byte")
    return 0;
}

int test_assemble_multi_packet() {
    unsigned char p1[] = {
        0x47, 0x40, 0x11, 0x12, 0x0,  0x42, 0xf1, 0x5,  0x0,  0xe8, 0xc5, 0x0,
        0x0,  0x0,  0x1,  0xff, 0x0,  0xd2, 0xfd, 0x80, 0x12, 0x48, 0x10, 0x1,
        0x4,  0x44, 0x49, 0x47, 0x49, 0x9,  0x46, 0x69, 0x6c, 0x6d, 0x20, 0x43,
        0x61, 0x66, 0x65, 0x1,  0x57, 0xfd, 0x90, 0x14, 0x48, 0x12, 0x1,  0x4,
        0x44, 0x49, 0x47, 0x49, 0xb,  0x46, 0x49, 0x4c, 0x4d, 0x20, 0x4e, 0x4f,
        0x57, 0x20, 0x48, 0x44, 0x1,  0x72, 0xfd, 0x80, 0x12, 0x48, 0x10, 0x1,
        0x4,  0x44, 0x49, 0x47, 0x49, 0x9,  0x41, 0x58, 0x4e, 0x20, 0x57, 0x68,
        0x69, 0x74, 0x65, 0x1,  0x7c, 0xfd, 0x80, 0x14, 0x48, 0x12, 0x1,  0x4,
        0x44, 0x49, 0x47, 0x49, 0xb,  0x4e, 0x69, 0x63, 0x6b, 0x65, 0x6c, 0x6f,
        0x64, 0x65, 0x6f, 0x6e, 0x1,  0xa6, 0xfd, 0x80, 0x12, 0x48, 0x10, 0x1,
        0x4,  0x44, 0x49, 0x47, 0x49, 0x9,  0x4e, 0x69, 0x63, 0x6b, 0x74, 0x6f,
        0x6f, 0x6e, 0x73, 0x1,  0xcc, 0xff, 0x80, 0xe,  0x48, 0xc,  0x1,  0x4,
        0x44, 0x49, 0x47, 0x49, 0x5,  0x4d, 0x45, 0x5a, 0x5a, 0x4f, 0x2,  0x61,
        0xfd, 0x80, 0xc,  0x48, 0xa,  0x1,  0x4,  0x44, 0x49, 0x47, 0x49, 0x3,
        0x43, 0x4e, 0x4e, 0x2,  0x83, 0xfd, 0x90, 0x14, 0x48, 0x12, 0x1,  0x4,
        0x44, 0x49, 0x47, 0x49, 0xb,  0x53, 0x75, 0x70};
    unsigned char p2[] = {
        0x47, 0x0,  0x11, 0x11, 0x65, 0x72, 0x4f, 0x4e, 0x45, 0x20, 0x48, 0x44,
        0x2,  0x8c, 0xfd, 0x90, 0xf,  0x48, 0xd,  0x1,  0x4,  0x44, 0x49, 0x47,
        0x49, 0x6,  0x48, 0x42, 0x4f, 0x20, 0x48, 0x44, 0x1f, 0x18, 0xfd, 0x80,
        0x13, 0x48, 0x11, 0x6,  0x4,  0x44, 0x49, 0x47, 0x49, 0xa,  0x53, 0x57,
        0x20, 0x44, 0x4c, 0x20, 0x53, 0x4d, 0x49, 0x54, 0x1f, 0x4a, 0xfd, 0x80,
        0x14, 0x48, 0x12, 0x6,  0x4,  0x44, 0x49, 0x47, 0x49, 0xb,  0x53, 0x57,
        0x20, 0x53, 0x6d, 0x61, 0x72, 0x74, 0x44, 0x54, 0x56, 0x31, 0x62, 0xad,
        0xf5, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    SFilter f;
    f.id = 0;
    f.enabled = 1;
    f.flags = FILTER_CRC;
    int data = assemble_packet(&f, p1);
    ASSERT_EQUAL(data, 0,
                 "asemble_packet expected length 0 for the first packet")
    data = assemble_packet(&f, p2);
    printf("Got %d from assemble_packet\n", data);
    ASSERT_EQUAL(data, 264, "asemble_packet failed for multi-packet")
    ASSERT_EQUAL(
        f.data[0], 0x42,
        "asemble_packet failed without adaptation failed on first byte")
    return 0;
}

int test_emulate_add_all_pids() {
    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    SPMT *pmt = new SPMT();
    pmts.slot(0) = pmt;
    pmt->enabled = 1;
    pmt->adapter = 0;
    opts.emulate_pids_all = 1;
    SStreamPid sp{.type = 1,
                  .pid = 100,
                  .is_audio = false,
                  .is_video = false,
                  .descriptors = {}};
    pmt->stream_pids.push_back(sp);
    SStreamPid sp1{.type = 1,
                   .pid = 101,
                   .is_audio = false,
                   .is_video = false,
                   .descriptors = {}};
    pmt->stream_pids.push_back(sp1);
    pmt_add_caid(pmt, 0x0B00, 200, NULL, 0); // ECM pid
    ad.active_pmts = 1;
    ad.active_pmt[0] = 0;
    mark_pid_add(0, ad.id, 8192);
    mark_pid_add(1, ad.id, 8192);
    mark_pid_add(2, ad.id, 101);
    update_pids(ad.id);
    int pids[] = {100, 0, 1, 16, 200};
    for (auto pid : pids) {
        SPid *p = find_pid(ad.id, pid);
        ASSERT(p, "emulate_add_all_pids did not add the pid");
        ASSERT_EQUAL(p->pid, pid, "emulate_add_all_pids failed");
        ASSERT_EQUAL(p->sid.count(0), 1,
                     "emulate_add_all_pids failed to set first stream");
        ASSERT_EQUAL(p->sid.count(1), 1,
                     "emulate_add_all_pids failed to set second stream");
    }
    SPid *p = find_pid(ad.id, 101); // pid 101 should have sid 0, 1. 2

    ASSERT(p->has_stream(2) && p->has_stream(0) && p->has_stream(1),
           "Expected 3 sids to be set fo pid 101");
    opts.emulate_pids_all = 0;
    delete pmts[0];
    pmts.slot(0) = nullptr;
    return 0;
}

// First PAT after (re)init (pat_processed == 0, every CI channel change):
// a PMT missing from it must still retire its CA registration.

extern int process_pat(int filter, unsigned char *b, int len, void *opaque);

static int fake_ca_del_calls;
static int fake_ca_last_del_pmt;

static int fake_ca_add_pmt(adapter *ad, SPMT *pmt, int update) {
    (void)ad;
    (void)pmt;
    (void)update;
    return TABLES_RESULT_OK;
}

static int fake_ca_del_pmt(adapter *, SPMT *pmt) {
    fake_ca_del_calls++;
    fake_ca_last_del_pmt = pmt->id;
    return TABLES_RESULT_OK;
}

static int fake_ca_init_dev(adapter *) { return TABLES_RESULT_OK; }
static int fake_ca_close_dev(adapter *) { return TABLES_RESULT_OK; }

static SCA_op fake_ca_op = {.ca_add_pid = NULL,
                            .ca_del_pid = NULL,
                            .ca_add_pmt = fake_ca_add_pmt,
                            .ca_del_pmt = fake_ca_del_pmt,
                            .ca_init_dev = fake_ca_init_dev,
                            .ca_close_dev = fake_ca_close_dev,
                            .ca_ts = NULL,
                            .ca_cat = nullptr};

// Builds a minimal PAT section as process_pat() expects to receive it.
static int build_pat(uint8_t *b, int tsid, int version, const int *sids,
                     const int *pids, int n) {
    int i, len = 8 + 4 * n + 4;
    b[0] = 0x00; // table_id
    b[1] = 0xb0 | (((len - 3) >> 8) & 0x0f);
    b[2] = static_cast<uint8_t>((len - 3) & 0xff);
    b[3] = static_cast<uint8_t>((tsid >> 8) & 0xff);
    b[4] = static_cast<uint8_t>(tsid & 0xff);
    b[5] = static_cast<uint8_t>(0xc1 | ((version & 0x1f) << 1));
    b[6] = 0; // section_number
    b[7] = 0; // last_section_number
    for (i = 0; i < n; i++) {
        b[8 + i * 4] = static_cast<uint8_t>((sids[i] >> 8) & 0xff);
        b[9 + i * 4] = static_cast<uint8_t>(sids[i] & 0xff);
        b[10 + i * 4] = static_cast<uint8_t>(0xe0 | ((pids[i] >> 8) & 0x1f));
        b[11 + i * 4] = static_cast<uint8_t>(pids[i] & 0xff);
    }
    memset(b + 8 + 4 * n, 0, 4); // CRC, not verified on this path
    return len;
}

// Builds a minimal PMT section: one program CA descriptor plus
// audio/video streams without ES descriptors.
static int build_pmt(uint8_t *b, int sid, int version, int pcr, uint16_t caid,
                     uint16_t ecm, const int *types, const int *pids, int n) {
    int pi_len = caid ? 6 : 0;
    int len = 12 + pi_len + 5 * n + 4;
    b[0] = 0x02; // table_id
    b[1] = 0xb0 | (((len - 3) >> 8) & 0x0f);
    b[2] = static_cast<uint8_t>((len - 3) & 0xff);
    b[3] = static_cast<uint8_t>((sid >> 8) & 0xff);
    b[4] = static_cast<uint8_t>(sid & 0xff);
    b[5] = static_cast<uint8_t>(0xc1 | ((version & 0x1f) << 1));
    b[6] = 0; // section_number
    b[7] = 0; // last_section_number
    b[8] = static_cast<uint8_t>(0xe0 | ((pcr >> 8) & 0x1f));
    b[9] = static_cast<uint8_t>(pcr & 0xff);
    b[10] = static_cast<uint8_t>(0xf0 | ((pi_len >> 8) & 0x0f));
    b[11] = static_cast<uint8_t>(pi_len & 0xff);
    if (caid) {
        b[12] = 0x09;
        b[13] = 0x04;
        b[14] = static_cast<uint8_t>((caid >> 8) & 0xff);
        b[15] = static_cast<uint8_t>(caid & 0xff);
        b[16] = static_cast<uint8_t>(0xe0 | ((ecm >> 8) & 0x1f));
        b[17] = static_cast<uint8_t>(ecm & 0xff);
    }
    for (int i = 0; i < n; i++) {
        int o = 12 + pi_len + 5 * i;
        b[o] = static_cast<uint8_t>(types[i]);
        b[o + 1] = static_cast<uint8_t>(0xe0 | ((pids[i] >> 8) & 0x1f));
        b[o + 2] = static_cast<uint8_t>(pids[i] & 0xff);
        b[o + 3] = 0xf0;
        b[o + 4] = 0x00; // es_len
    }
    // Real trailing CRC: it covers the version byte, so it differs per
    // version exactly as on the wire.
    copy32(b, 12 + pi_len + 5 * n, crc_32(b, 12 + pi_len + 5 * n));
    return len;
}

int test_parse_cat() {
    // Version 5: a private descriptor, CA 0x0664 on 1541, a CA descriptor
    // too short for a pid, CA 0x1830 on 1542 and one cut off by the section.
    uint8_t cat[] = {0x01, 0xb0, 0x00, 0xff, 0xff, 0xcb, 0x00, 0x00, 0x5f,
                     0x02, 0x00, 0x00, 0x09, 0x04, 0x06, 0x64, 0xe6, 0x05,
                     0x09, 0x02, 0x01, 0x00, 0x09, 0x04, 0x18, 0x30, 0xe6,
                     0x06, 0x09, 0x04, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x00};
    cat[2] = sizeof(cat) - 3 - 2; // the last descriptor runs past the end
    std::vector<SCatEntry> e;
    ASSERT_EQUAL(parse_cat(cat, sizeof(cat), e), 5, "wrong CAT version");
    ASSERT_EQUAL(static_cast<int>(e.size()), 2, "expected two CA entries");
    ASSERT(e[0].pos == 1 && e[0].caid == 0x0664 && e[0].pid == 1541 &&
               e[0].offset == 12 && e[0].len == 6,
           "first CA entry wrong");
    ASSERT(e[1].pos == 3 && e[1].caid == 0x1830 && e[1].pid == 1542 &&
               e[1].offset == 22,
           "second CA entry wrong");
    ASSERT(valid_emm_pid(32) && !valid_emm_pid(31) && !valid_emm_pid(0x1FFF),
           "valid_emm_pid bounds");

    cat[0] = 0x02;
    ASSERT_EQUAL(parse_cat(cat, sizeof(cat), e), -1, "a PMT is not a CAT");
    ASSERT(e.empty(), "a rejected section leaves no entries");
    cat[0] = 0x01;
    ASSERT_EQUAL(parse_cat(cat, 20, e), -1, "a truncated CAT was accepted");
    return 0;
}

// Builds a CAT section with one CA descriptor per CAID and EMM pid.
static int build_cat(uint8_t *b, int version, const int *caids, const int *pids,
                     int n, int sec = 0, int last = 0, bool current = true) {
    int len = 8 + 6 * n + 4;
    b[0] = 0x01; // table_id
    b[1] = 0xb0 | (((len - 3) >> 8) & 0x0f);
    b[2] = static_cast<uint8_t>((len - 3) & 0xff);
    b[3] = 0xff; // reserved
    b[4] = 0xff;
    b[5] = static_cast<uint8_t>(0xc0 | ((version & 0x1f) << 1) | current);
    b[6] = static_cast<uint8_t>(sec);
    b[7] = static_cast<uint8_t>(last);
    for (int i = 0; i < n; i++) {
        uint8_t *d = b + 8 + 6 * i;
        d[0] = 0x09; // CA descriptor
        d[1] = 4;
        copy16(d, 2, caids[i]);
        d[4] = static_cast<uint8_t>(0xe0 | ((pids[i] >> 8) & 0x1f));
        d[5] = static_cast<uint8_t>(pids[i] & 0xff);
    }
    memset(b + 8 + 6 * n, 0, 4); // CRC, not verified on this path
    return len;
}

void clear_pmt_for_adapter(int aid);
int pmt_process_stream(adapter *ad);
int sync_pids(int sid, int aid, transponder *tp);
static int ca_cat_calls;
static int count_ca_cat(adapter *) {
    ca_cat_calls++;
    return 0;
}

// The CAT filter keeps the adapter's CAT and hands every section to its CAs.
int test_process_cat_store() {
    adapter ad = {};
    ad.enabled = 1;
    ad.pat_filter = ad.sdt_filter = ad.cat_filter = -1;
    a[0] = &ad;
    SCA_op op = fake_ca_op;
    op.ca_cat = count_ca_cat;
    int ica = add_ca(&op);
    ASSERT(ica >= 0, "could not register the CA");
    ad.ca_mask = 1 << ica;
    ca_cat_calls = 0;

    uint8_t cat[64];
    memset(cat, 0xAA, sizeof(cat));
    int caids[] = {0x0664};
    int pids[] = {1541};
    int len = build_cat(cat, 3, caids, pids, 1);
    process_cat(0, cat, len + 8, &ad); // bytes past the section are not kept
    ASSERT_EQUAL(ad.cat.ver, 3, "the CAT was not kept");
    ASSERT_EQUAL(static_cast<int>(ad.cat.section.size()), len,
                 "the kept section should end with its CRC");
    ASSERT(ad.cat.entries.size() == 1 && ad.cat.entries[0].pid == 1541,
           "the CA descriptor was not parsed");
    ASSERT_EQUAL(ca_cat_calls, 1, "the CA did not get the CAT");
    ASSERT_EQUAL(ad.cat_table.done, 3, "the one-section CAT is complete");

    ASSERT_EQUAL(store_cat(ad.cat, cat, len), 0, "a repeat is no change");
    process_cat(0, cat, len, &ad);
    ASSERT_EQUAL(ca_cat_calls, 2, "a repeat should reach the CA too");

    int pids2[] = {1600};
    len = build_cat(cat, 4, caids, pids2, 1);
    process_cat(0, cat, len, &ad);
    ASSERT(ad.cat.ver == 4 && ad.cat.entries[0].pid == 1600,
           "a new CAT version should replace the old one");

    ad.ca_mask = 0;
    process_cat(0, cat, len, &ad);
    ASSERT_EQUAL(ca_cat_calls, 3, "a CA not on the adapter got the CAT");

    cat[0] = 0x02;
    ASSERT_EQUAL(store_cat(ad.cat, cat, len), -1, "a PMT is not a CAT");
    ASSERT_EQUAL(ad.cat.ver, 4, "a rejected section changed the CAT");

    clear_pmt_for_adapter(ad.id);
    ASSERT_EQUAL(ad.cat.ver, -1, "a tune should forget the CAT");
    ASSERT_EQUAL(ad.cat_table.done, -1, "a tune should forget the table");

    del_ca(&op);
    a[0] = nullptr;
    return 0;
}

// A CAT counts once all sections of a current version are in.
int test_cat_sections() {
    SCatTable table;
    SCat sec;
    uint8_t b[64];
    int caids[] = {0x0664};
    int pids0[] = {1541}, pids1[] = {1600};

    int len = build_cat(b, 5, caids, pids0, 1, 0, 0, false);
    ASSERT_EQUAL(store_cat(sec, b, len), 1, "next CAT section");
    ASSERT(!add_cat_section(table, sec), "a next CAT was taken as current");

    int completed = 0;
    for (int round = 0; round < 10; round++)
        for (int s = 0; s < 2; s++) {
            len = build_cat(b, 2, caids, s ? pids1 : pids0, 1, s, 1);
            store_cat(sec, b, len);
            completed += add_cat_section(table, sec);
            if (round == 0 && s == 0)
                ASSERT_EQUAL(completed, 0, "half a CAT counted as complete");
        }
    ASSERT_EQUAL(completed, 1, "repeats of a complete CAT counted again");
    ASSERT_EQUAL(table.done, 2, "the two-section CAT is not complete");
    ASSERT(table.parts[1] && (*table.parts[1])[0].pid == 1600,
           "the second section is missing");

    // A new version replaces the old one only once complete
    len = build_cat(b, 3, caids, pids1, 1, 0, 1);
    store_cat(sec, b, len);
    ASSERT(!add_cat_section(table, sec), "half of version 3 completed it");
    ASSERT_EQUAL(table.done, 2, "the old CAT should stay until then");
    len = build_cat(b, 3, caids, pids0, 1, 1, 1);
    store_cat(sec, b, len);
    ASSERT(add_cat_section(table, sec), "version 3 did not complete");
    ASSERT_EQUAL(table.done, 3, "version 3 should be current now");
    return 0;
}

// The CAT filter exists only while somebody needs it.
int test_cat_filter_on_demand() {
    adapter ad = {};
    ad.enabled = 1;
    ad.cat_filter = -1;
    a[0] = &ad;

    update_cat_filter(&ad);
    ASSERT_EQUAL(ad.cat_filter, -1, "a CAT filter nobody needs");

    cat_filter_users(ad.id, 1);
    update_cat_filter(&ad);
    ASSERT(ad.cat_filter >= 0, "DDCI maps pid 1 but there is no CAT filter");
    SFilter *f = get_filter(ad.cat_filter);
    ASSERT(f && f->pid == 1, "the CAT filter is not on pid 1");
    cat_filter_users(ad.id, -1);
    update_cat_filter(&ad);
    ASSERT_EQUAL(ad.cat_filter, -1, "the CAT filter outlived its users");
    opts.emulate_pids_all = 1;
    update_cat_filter(&ad);
    ASSERT(ad.cat_filter >= 0, "emulation needs the CAT filter");
    opts.emulate_pids_all = 0;
    update_cat_filter(&ad);
    ASSERT_EQUAL(ad.cat_filter, -1, "the CAT filter outlived emulation");

    // No free filter: logged and tried again later, not lost
    std::vector<int> taken;
    for (int id; (id = add_filter(ad.id, 4000, nullptr, nullptr, 0)) >= 0;)
        taken.push_back(id);
    ASSERT(!taken.empty(), "could not fill the filter pool");
    cat_filter_users(ad.id, 1);
    update_cat_filter(&ad);
    ASSERT_EQUAL(ad.cat_filter, -1, "a filter from a full pool");
    ASSERT(ad.cat_retry > getTick(), "no retry after a failed CAT filter");
    del_filter(taken.back());
    taken.pop_back();
    update_cat_filter(&ad);
    ASSERT_EQUAL(ad.cat_filter, -1, "tried again before the retry time");
    ad.cat_retry = 0;
    update_cat_filter(&ad);
    ASSERT(ad.cat_filter >= 0, "the retry did not add the CAT filter");

    for (int id : taken)
        del_filter(id);
    // The last user leaves and the adapter closes before another packet
    int old_id = ad.cat_filter;
    cat_filter_users(ad.id, -1);
    ad.sock = -1;
    close_adapter(ad.id);
    ASSERT_EQUAL(ad.cat_filter, -1, "the closed adapter kept the CAT filter");
    ASSERT(!get_filter(old_id), "the CAT filter is still allocated");
    a[0] = nullptr;
    return 0;
}

static bool has_sid(adapter *ad, int pid, int sid) {
    SPid *p = find_pid(ad->id, pid);
    return p && p->sid.count(sid);
}

// pids=all emulation passes the EMM pids of the CAT as well.
int test_emulate_add_emm_pids() {
    adapter ad = {};
    ad.enabled = 1;
    ad.pat_filter = ad.sdt_filter = ad.cat_filter = -1;
    a[0] = &ad;
    opts.emulate_pids_all = 1;
    mark_pid_add(0, ad.id, 8192);
    mark_pid_add(1, ad.id, 8192);
    // A running PMT whose ECM pid 1543 the CAT also lists as an EMM pid
    SPMT *pmt = new SPMT();
    pmts.slot(0) = pmt;
    pmt->enabled = 1;
    pmt->adapter = 0;
    pmt_add_caid(pmt, 0x0B01, 1543, NULL, 0);
    ad.active_pmts = 1;
    ad.active_pmt[0] = 0;

    uint8_t cat[64];
    int caids[] = {0x0664, 0x1830, 0x1833, 0x0b00, 0x0b01};
    // 1542 is shared by two CAIDs, 31 is reserved and not an EMM pid
    int pids[] = {1541, 1542, 1542, 31, 1543};
    int len = build_cat(cat, 3, caids, pids, 5);
    process_cat(0, cat, len, &ad);
    for (int pid : {1541, 1542, 1543})
        ASSERT(has_sid(&ad, pid, 0) && has_sid(&ad, pid, 1),
               "the EMM pid should go to both streams");
    ASSERT(!find_pid(ad.id, 31), "reserved pid 31 added as EMM pid");

    // A new CAT version replaces the EMM pids; stream 2 asked for 1541 itself
    mark_pid_add(2, ad.id, 1541);
    int caids2[] = {0x0664};
    int pids2[] = {1600};
    len = build_cat(cat, 4, caids2, pids2, 1);
    process_cat(0, cat, len, &ad);
    ASSERT(has_sid(&ad, 1600, 0) && has_sid(&ad, 1600, 1),
           "the EMM pid of the new CAT is missing");
    for (int pid : {1541, 1542})
        ASSERT(!has_sid(&ad, pid, 0) && !has_sid(&ad, pid, 1),
               "an EMM pid of the old CAT stayed");
    ASSERT(has_sid(&ad, 1541, 2), "stream 2 lost the pid it asked for");
    ASSERT(!find_pid(ad.id, 1542), "the old EMM pid was not released");
    ASSERT(has_sid(&ad, 1543, 0) && has_sid(&ad, 1543, 1),
           "the ECM pid of the PMT went with the old CAT");

    // An empty CAT releases them all; a next CAT is not used yet
    len = build_cat(cat, 5, caids2, pids2, 0);
    process_cat(0, cat, len, &ad);
    ASSERT(!find_pid(ad.id, 1600), "an empty CAT kept the old EMM pid");
    int pids3[] = {1650};
    len = build_cat(cat, 6, caids2, pids3, 1, 0, 0, false);
    process_cat(0, cat, len, &ad);
    ASSERT(!find_pid(ad.id, 1650), "a next CAT added its EMM pid");

    // DDCI_SID = 257 must not hide pid 49 for stream 1 behind pid 48
    mark_pid_add(DDCI_SID, ad.id, 48);
    int pids4[] = {49};
    len = build_cat(cat, 7, caids2, pids4, 1);
    process_cat(0, cat, len, &ad);
    ASSERT(has_sid(&ad, 49, 0) && has_sid(&ad, 49, 1),
           "the DDCI pid 48 hid EMM pid 49 from a stream");

    // Without emulation the CAT adds nothing
    opts.emulate_pids_all = 0;
    int pids5[] = {1700};
    len = build_cat(cat, 8, caids2, pids5, 1);
    process_cat(0, cat, len, &ad);
    ASSERT(!find_pid(ad.id, 1700), "an EMM pid was added without -k");

    delete pmts[0];
    pmts.slot(0) = nullptr;
    a[0] = nullptr;
    return 0;
}

// A PAT with a new TSID but no retune drops the EMM pids of the old CAT.
int test_emm_pids_new_tsid() {
    adapter ad = {};
    ad.enabled = 1;
    ad.pat_filter = ad.sdt_filter = ad.cat_filter = -1;
    a[0] = &ad;
    opts.emulate_pids_all = 1;
    mark_pid_add(0, ad.id, 8192);
    uint8_t pat[32], cat[32];
    int caids[] = {0x0664}, old_pid[] = {1541}, new_pid[] = {1600};

    process_pat(-1, pat, build_pat(pat, 100, 1, nullptr, nullptr, 0), &ad);
    process_cat(0, cat, build_cat(cat, 3, caids, old_pid, 1), &ad);
    ASSERT(has_sid(&ad, 1541, 0), "the EMM pid of TSID 100 is missing");
    // The same EMM pids in a new version need no update_pids()
    mark_pid_add(5, ad.id, 3000);
    process_cat(0, cat, build_cat(cat, 4, caids, old_pid, 1), &ad);
    SPid *waiting = find_pid(ad.id, 3000);
    ASSERT(waiting && waiting->flags == PID_STATE_NEW,
           "an unchanged EMM set updated the pids");
    process_pat(-1, pat, build_pat(pat, 101, 1, nullptr, nullptr, 0), &ad);
    process_cat(0, cat, build_cat(cat, 3, caids, new_pid, 1), &ad);
    ASSERT(has_sid(&ad, 1600, 0), "the EMM pid of TSID 101 is missing");
    ASSERT(!find_pid(ad.id, 1541), "the EMM pid of TSID 100 stayed");

    opts.emulate_pids_all = 0;
    a[0] = nullptr;
    return 0;
}

// With every pid slot in use an EMM pid is still replaced one for one.
int test_emm_pid_full_table() {
    adapter ad = {};
    ad.enabled = 1;
    ad.pat_filter = ad.sdt_filter = ad.cat_filter = -1;
    a[0] = &ad;
    opts.emulate_pids_all = 1;
    mark_pid_add(0, ad.id, 8192);
    uint8_t cat[32];
    int caids[] = {0x0664}, old_pid[] = {1541}, new_pid[] = {1600};

    process_cat(0, cat, build_cat(cat, 1, caids, old_pid, 1), &ad);
    ASSERT(has_sid(&ad, 1541, 0), "the first EMM pid is missing");
    int pid = 2000;
    while (mark_pid_add(3, ad.id, pid) == 0)
        pid++;
    update_pids(ad.id);
    process_cat(0, cat, build_cat(cat, 2, caids, new_pid, 1), &ad);
    ASSERT(has_sid(&ad, 1600, 0), "the new EMM pid found no slot");
    ASSERT(!find_pid(ad.id, 1541), "the old EMM pid stayed");

    opts.emulate_pids_all = 0;
    a[0] = nullptr;
    return 0;
}

// An addpids= of a pids=all stream keeps the pid when the CAT drops it.
int test_emm_pid_explicit_request() {
    adapter ad = {};
    ad.enabled = 1;
    ad.pat_filter = ad.sdt_filter = ad.cat_filter = -1;
    a[0] = &ad;
    opts.emulate_pids_all = 1;
    uint8_t cat[32];
    int caids[] = {0x0664}, old_pid[] = {1541}, new_pid[] = {1600};
    transponder tp;
    tp.pids = {8192};
    sync_pids(0, ad.id, &tp);
    process_cat(0, cat, build_cat(cat, 1, caids, old_pid, 1), &ad);
    ASSERT(has_sid(&ad, 1541, 0), "the EMM pid is missing");

    tp.pids.insert(1541); // addpids=1541
    sync_pids(0, ad.id, &tp);
    process_cat(0, cat, build_cat(cat, 2, caids, new_pid, 1), &ad);
    ASSERT(has_sid(&ad, 1600, 0), "the new EMM pid is missing");
    ASSERT(has_sid(&ad, 1541, 0), "the stream lost the pid it asked for");

    // After delpids=1541 the pid is an emulated one again
    tp.pids.erase(1541);
    sync_pids(0, ad.id, &tp);
    process_cat(0, cat, build_cat(cat, 3, caids, old_pid, 1), &ad);
    ASSERT(has_sid(&ad, 1541, 0), "the EMM pid did not come back");
    process_cat(0, cat, build_cat(cat, 4, caids, new_pid, 1), &ad);
    ASSERT(!has_sid(&ad, 1541, 0), "delpids left the pid requested");

    opts.emulate_pids_all = 0;
    a[0] = nullptr;
    return 0;
}

// A CAT that comes while another thread runs update_pids() for the adapter,
// as a DDCI handover does, still reaches the streams.
int test_emm_update_during_other_pass() {
    adapter ad = {};
    ad.enabled = 1;
    ad.pat_filter = ad.sdt_filter = ad.cat_filter = -1;
    a[0] = &ad;
    opts.emulate_pids_all = 1;
    mark_pid_add(0, ad.id, 8192);
    uint8_t cat[32];
    int caids[] = {0x0664}, old_pid[] = {1541}, new_pid[] = {1600};
    process_cat(0, cat, build_cat(cat, 1, caids, old_pid, 1), &ad);
    ASSERT(has_sid(&ad, 1541, 0), "the EMM pid is missing");

    ad.updating_pids = 1; // the other thread's pass
    process_cat(0, cat, build_cat(cat, 2, caids, new_pid, 1), &ad);
    ad.updating_pids = 0;
    process_cat(0, cat, build_cat(cat, 2, caids, new_pid, 1), &ad);
    run_pending_update(&ad);
    ASSERT(has_sid(&ad, 1600, 0), "the EMM update was lost");
    ASSERT(!ad.update_pending, "the deferred update is still pending");

    opts.emulate_pids_all = 0;
    a[0] = nullptr;
    return 0;
}

static int psi_crc(uint8_t *b, int len) {
    copy32(b, len - 4, crc_32(b, len - 4));
    return len;
}

// A TS packet starting a PSI section, stuffed with 0xFF.
static void psi_packet(uint8_t *ts, int pid, int cc, const uint8_t *d, int n) {
    memset(ts, 0xFF, DVB_FRAME);
    ts[0] = 0x47;
    ts[1] = static_cast<uint8_t>(0x40 | (pid >> 8));
    ts[2] = static_cast<uint8_t>(pid);
    ts[3] = static_cast<uint8_t>(0x10 | (cc & 0x0F));
    memcpy(ts + 4, d, static_cast<size_t>(n));
}

// Sections back to back in one packet and one that ends before the pointer
// target of the next packet all reach the CAT (H.222.0 Annex C.4).
int test_cat_sections_in_packets() {
    adapter ad = {};
    ad.enabled = 1;
    ad.pat_filter = ad.sdt_filter = ad.cat_filter = -1;
    a[0] = &ad;
    opts.emulate_pids_all = 1;
    mark_pid_add(0, ad.id, 8192);
    mark_pid_add(0, ad.id, 1);
    update_cat_filter(&ad);
    ASSERT(ad.cat_filter >= 0, "no CAT filter");
    uint8_t buf[2 * DVB_FRAME], psi[DVB_FRAME], sec[256];
    ad.buf = buf;
    int caids[35], pids[35];
    std::ranges::fill(caids, 0x0664);
    for (int i = 0; i < 35; i++)
        pids[i] = 1800 + i;
    int old_pid[] = {1541}, pid0[] = {1600}, pid1[] = {1700}, last[] = {1900};

    psi[0] = 0; // pointer field
    int n = 1 + psi_crc(psi + 1, build_cat(psi + 1, 1, caids, old_pid, 1));
    psi_packet(buf, 1, 0, psi, n);
    ad.rlen = DVB_FRAME;
    pmt_process_stream(&ad);
    ASSERT(has_sid(&ad, 1541, 0), "the CAT in one packet was not read");

    n = 1 + psi_crc(psi + 1, build_cat(psi + 1, 2, caids, pid0, 1, 0, 1));
    n += psi_crc(psi + n, build_cat(psi + n, 2, caids, pid1, 1, 1, 1));
    psi_packet(buf, 1, 1, psi, n);
    pmt_process_stream(&ad);
    ASSERT(has_sid(&ad, 1600, 0) && has_sid(&ad, 1700, 0),
           "a section after the first one in a packet was lost");
    ASSERT(!find_pid(ad.id, 1541), "version 1 stayed");

    // Section 0 ends in the second packet, before the pointer target
    int len = psi_crc(sec, build_cat(sec, 3, caids, pids, 35, 0, 1));
    int first = DVB_FRAME - 5, tail = len - first;
    psi[0] = 0;
    memcpy(psi + 1, sec, static_cast<size_t>(first));
    psi_packet(buf, 1, 2, psi, 1 + first);
    psi[0] = static_cast<uint8_t>(tail);
    memcpy(psi + 1, sec + first, static_cast<size_t>(tail));
    n = 1 + tail;
    n += psi_crc(psi + n, build_cat(psi + n, 3, caids, last, 1, 1, 1));
    psi_packet(buf + DVB_FRAME, 1, 3, psi, n);
    ad.rlen = 2 * DVB_FRAME;
    pmt_process_stream(&ad);
    ASSERT(has_sid(&ad, 1800, 0) && has_sid(&ad, 1834, 0),
           "the section before the pointer target was lost");
    ASSERT(has_sid(&ad, 1900, 0), "the section after the pointer was lost");
    ASSERT(!find_pid(ad.id, 1600), "version 2 stayed");

    del_filter(ad.cat_filter);
    opts.emulate_pids_all = 0;
    a[0] = nullptr;
    return 0;
}

#define PAT_TSID 40901
#define SID_KEPT 100
#define PID_KEPT 1000
#define SID_GONE 200
#define PID_GONE 2000

static int check_pat_drop_releases_ca(int adapter_type) {
    uint8_t priv[1] = {0};
    uint8_t pat[64];
    int sids[] = {SID_KEPT};
    int pids[] = {PID_KEPT};

    // Earlier tests leave stack SPMTs in pmts[]: detach all, never free,
    // as some entries are not ours.
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    ad.type = static_cast<char>(adapter_type);
    // ad.pat_processed stays 0: this is the first PAT after the adapter was
    // initialised, which is the case the old code did not clean up.

    int ica = add_ca(&fake_ca_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);
    ASSERT(ad.pat_filter >= 0, "could not add the PAT filter");

    // Both services are known and registered with the CA.
    int kept = pmt_add(ad.id, SID_KEPT, PID_KEPT);
    int gone = pmt_add(ad.id, SID_GONE, PID_GONE);
    ASSERT(kept >= 0 && gone >= 0, "could not create the PMTs");

    pmt_add_caid(pmt_slot(kept), 0x0664, 0x1F06, priv, 0);
    pmt_add_caid(pmt_slot(gone), 0x0664, 0x1F08, priv, 0);
    send_pmt_to_cas(&ad, pmt_slot(kept));
    send_pmt_to_cas(&ad, pmt_slot(gone));
    SPMT *pmt_t4 = pmt_slot(kept);
    ASSERT(pmt_t4->ca_mask != 0, "kept PMT was not registered with the CA");
    SPMT *pmt_t5 = pmt_slot(gone);
    ASSERT(pmt_t5->ca_mask != 0, "gone PMT was not registered with the CA");

    SPMT *pmt_t6 = pmt_slot(kept);
    pmt_t6->state = PMT_RUNNING;
    SPMT *pmt_t7 = pmt_slot(gone);
    pmt_t7->state = PMT_RUNNING;
    ad.active_pmts = 2;
    ad.active_pmt[0] = kept;
    ad.active_pmt[1] = gone;

    // The kept service is watched: subscribe its pids so the update_pids
    // tail election leaves it running with its CA registration intact.
    pmt_add_stream_pid(pmt_slot(kept), 1101, 2, false, true);
    pmt_add_stream_pid(pmt_slot(kept), 1201, 3, true, false);
    ASSERT(mark_pid_add(0, 0, PID_KEPT) == 0, "kept PMT pid should be added");
    ASSERT(mark_pid_add(0, 0, 1101) == 0, "kept video pid should be added");
    ASSERT(mark_pid_add(0, 0, 1201) == 0, "kept audio pid should be added");

    // A PAT that no longer carries SID_GONE.
    fake_ca_del_calls = 0;
    fake_ca_last_del_pmt = -1;
    int len = build_pat(pat, PAT_TSID, 1, sids, pids, 1);
    process_pat(ad.pat_filter, pat, len, &ad);

    ASSERT_EQUAL(fake_ca_del_calls, 1,
                 "the PMT missing from the PAT was not closed on the CA");
    ASSERT_EQUAL(fake_ca_last_del_pmt, gone,
                 "the wrong PMT was closed on the CA");
    SPMT *pmt_t8 = pmt_slot(gone);
    ASSERT_EQUAL(pmt_t8->ca_mask, 0,
                 "the CA registration of the dropped PMT was not released");

    // The service still present in the PAT must be left alone.
    SPMT *pmt_t9 = pmt_slot(kept);
    ASSERT(pmt_t9 != NULL && pmt_t9->enabled,
           "the PMT still present in the PAT was retired");
    SPMT *pmt_t10 = pmt_slot(kept);
    ASSERT(pmt_t10->ca_mask != 0,
           "the PMT still present in the PAT lost its CA registration");

    // A CI adapter deletes the PMT outright, any other adapter caches it.
    if (adapter_type == ADAPTER_CI) {
        SPMT *pmt_t11 = pmt_slot(gone);
        ASSERT_EQUAL(pmt_t11->enabled, 0,
                     "the dropped PMT was not deleted on a CI adapter");
    } else {
        SPMT *pmt_t12 = pmt_slot(gone);
        ASSERT_EQUAL(pmt_t12->state, PMT_CACHED,
                     "the dropped PMT was not cached");
    }

    del_ca(&fake_ca_op);
    // Only the PMTs created above are left in pmts[] at this point.
    pmts.destroy_all();
    filters.destroy_all();
    a[0] = nullptr;
    return 0;
}

int test_pat_drop_releases_ca() {
    if (check_pat_drop_releases_ca(ADAPTER_DVB))
        return 1;
    return check_pat_drop_releases_ca(ADAPTER_CI);
}

// A next table can share a packet with the current one.
int test_current_and_next_psi() {
    adapter ad{};
    ad.enabled = 1;
    ad.pat_filter = ad.sdt_filter = ad.cat_filter = -1;
    a[0] = &ad;
    auto scan = opts.pmt_scan;
    opts.pmt_scan = 1;
    for (int pid : {0, 1000, 3000})
        mark_pid_add(1, ad.id, pid);
    pmt_tune(&ad);
    update_pids(ad.id);

    uint8_t ts[DVB_FRAME];
    ad.buf = ts;
    ad.rlen = DVB_FRAME;
    auto send = [&](int pid, auto build, int current) {
        uint8_t psi[DVB_FRAME]{};
        int n = 1; // pointer_field
        for (int ver = current; ver <= 2; ++ver) {
            uint8_t *b = psi + n;
            int len = build(b, ver);
            if (ver != current)
                b[5] &= 0xfe;
            n += psi_crc(b, len);
        }
        psi_packet(ts, pid, current, psi, n);
        pmt_process_stream(&ad);
    };
    auto pat = [](uint8_t *b, int ver) {
        int sid = ver == 1 ? 10 : 11, pid = ver == 1 ? 1000 : 1001;
        return build_pat(b, 100, ver, &sid, &pid, 1);
    };
    auto pmt = [](uint8_t *b, int ver) {
        int video = ver == 1 ? 3000 : 3001, type = 0x1b;
        return build_pmt(b, 10, ver, video, 0, 0, &type, &video, 1);
    };

    send(0, pat, 1);
    ASSERT(ad.pat_ver == 1 && !find_pid(ad.id, 1001), "next PAT applied");
    send(1000, pmt, 1);
    SPMT *service = ad.active_pmts == 1 ? get_pmt(ad.active_pmt[0]) : nullptr;
    ASSERT(service && service->version == 1 &&
               service->stream_pids.size() == 1 &&
               service->stream_pids[0].pid == 3000,
           "next PMT replaced the active video PID");

    send(1000, pmt, 2);
    ASSERT(service->version == 2 && service->stream_pids.size() == 1 &&
               service->stream_pids[0].pid == 3001,
           "current PMT was skipped");
    send(0, pat, 2);
    ASSERT(ad.pat_ver == 2 && find_pid(ad.id, 1001), "current PAT was skipped");

    opts.pmt_scan = scan;
    pmts.destroy_all();
    filters.destroy_all();
    a[0] = nullptr;
    return 0;
}

// A revived PMT must get its fresh filter handed over, or start_pmt fails
// before adding the pid and the PMT pid stays out of the demux.
int test_revived_cached_pmt_gets_its_filter() {
    uint8_t pat[64];
    int sids[] = {SID_KEPT};
    int pids[] = {PID_KEPT};

    for (auto &slot : a)
        slot = nullptr;

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    ad.type = ADAPTER_DVB;
    ad.pat_filter = add_filter(ad.id, 0, (void *)process_pat, &ad,
                               FILTER_PERMANENT | FILTER_CRC);

    int id = pmt_add(ad.id, SID_KEPT, PID_KEPT);
    ASSERT(id >= 0, "could not create the PMT");
    SPMT *pmt = pmt_slot(id);
    pmt->version = 7;
    pmt->state = PMT_RUNNING;
    SStreamPid sp{.type = 2,
                  .pid = 300,
                  .is_audio = false,
                  .is_video = true,
                  .descriptors = {}};
    pmt->stream_pids.push_back(sp);

    // the client keeps streaming while the PMT is gone: the PMT pid
    // and the video pid stay subscribed (a PMT only starts with both)
    ad.pids[0].pid = 300;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].pmt = -1;
    ad.pids[0].sid.insert(0);
    ad.pids[0].order = 2;
    ad.pids[1].pid = PID_KEPT;
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].pmt = -1;
    ad.pids[1].sid.insert(0);
    ad.pids[1].order = 1;

    ad.active_pmts = 1;
    ad.active_pmt[0] = id;

    cache_pmt_for_adapter(&ad, pmt);
    ASSERT_EQUAL(pmt->state, PMT_CACHED, "PMT should be cached");
    ASSERT_EQUAL(pmt->filter, -1, "the cached PMT should have no filter");

    // the sid is back in the PAT
    int len = build_pat(pat, PAT_TSID, 1, sids, pids, 1);
    process_pat(ad.pat_filter, pat, len, &ad);

    ASSERT_EQUAL(pmt->state, PMT_RUNNING,
                 "the revived PMT should start straight from the cache");
    ASSERT(pmt->filter >= 0,
           "process_pat() should hand the new filter to the revived PMT");
    SFilter *flt_t13 = filters[static_cast<size_t>(pmt->filter)];
    ASSERT_EQUAL(flt_t13->pid, PID_KEPT,
                 "the filter should be the one for the PMT pid");
    SFilter *flt_t14 = filters[static_cast<size_t>(pmt->filter)];
    ASSERT(flt_t14->opaque == pmt, "the filter should belong to this PMT");

    // a second PAT must not add another filter for the same PMT
    int before = pmt->filter;
    len = build_pat(pat, PAT_TSID, 2, sids, pids, 1);
    process_pat(ad.pat_filter, pat, len, &ad);
    ASSERT_EQUAL(pmt->filter, before,
                 "a second PAT should reuse the filter of the revived PMT");

    // the loop pass that used to start it is now a no-op backstop
    start_active_pmts(&ad);
    ASSERT_EQUAL(pmt->state, PMT_RUNNING, "the revived PMT should stay up");
    SFilter *flt_t15 = filters[static_cast<size_t>(pmt->filter)];
    ASSERT(flt_t15->flags != 0,
           "starting the PMT should have enabled its filter");

    del_filter(ad.pat_filter);
    pmts.destroy_all();
    filters.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Two services sharing every ES pid (#1445): only the sibling whose
// PMT pid is subscribed starts, else nothing decrypts (FTA).
int test_pmt_starts_only_with_pmt_pid() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    ASSERT(aid >= 0 && bid >= 0, "could not create the PMTs");
    for (int id : {aid, bid}) {
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    }
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    // subscribe the wanted PMT pid plus the shared elementary pids
    int16_t pids[] = {52, 3301, 3401};
    for (i = 0; i < 3; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(0);
        ad.pids[i].order = static_cast<uint32_t>(i + 1);
    }

    start_active_pmts(&ad);
    SPMT *pmt_t16 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t16->state, PMT_RUNNING, "wanted PMT should run");
    SPMT *pmt_t17 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t17->state, PMT_STOPPED, "sibling PMT should wait");
    ASSERT(find_pid(0, 3301)->pmt == bid, "video pid should be claimed by B");
    ASSERT(find_pid(0, 3401)->pmt == bid, "audio pid should be claimed by B");

    // drop the PMT pid: AV stays with no rival, so the PMT stays
    find_pid(0, 52)->sid.clear();
    find_pid(0, 52)->order = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t18 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t18->state, PMT_RUNNING, "PMT should stay");
    ASSERT(find_pid(0, 3301)->pmt == bid, "video claim should be kept");
    ASSERT(find_pid(0, 3401)->pmt == bid, "audio claim should be kept");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Retune A->B completes in one pass with no sections: A stops and
// releases, B claims and starts, and the CA handover is ordered.
static int fake_ca_add_calls;
static int fake_ca_last_add_pmt;
static int fake_ca_last_add_update;

static int counting_ca_add_pmt(adapter *ad, SPMT *pmt, int update) {
    fake_ca_add_calls++;
    fake_ca_last_add_pmt = pmt->id;
    fake_ca_last_add_update = update;
    return fake_ca_add_pmt(ad, pmt, update);
}

static int fail_next_ca_add;

static int failing_ca_add_pmt(adapter *ad, SPMT *pmt, int update) {
    if (fail_next_ca_add) {
        fail_next_ca_add = 0;
        return TABLES_RESULT_ERROR_NORETRY;
    }
    return counting_ca_add_pmt(ad, pmt, update);
}

int test_retune_handover_same_loop() {
    int i;
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    SCA_op counting_op = fake_ca_op;
    counting_op.ca_add_pmt = counting_ca_add_pmt;
    int ica = add_ca(&counting_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    for (int id : {aid, bid}) {
        pmt_add_caid(pmt_slot(id), 0x0664, 0x1F06, priv, 0);
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    }
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    int16_t pids[] = {48, 3301, 3401};
    for (i = 0; i < 3; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(0);
        ad.pids[i].order = static_cast<uint32_t>(i + 1);
    }
    fake_ca_add_calls = fake_ca_del_calls = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t19 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t19->state, PMT_RUNNING, "A should run first");
    ASSERT(fake_ca_add_calls == 1 && fake_ca_last_add_pmt == aid,
           "A should be sent to the CA");

    // retune: A leaves the subscription list, B joins it
    find_pid(0, 48)->sid.clear();
    find_pid(0, 48)->order = 0;
    ad.pids[3].pid = 52;
    ad.pids[3].flags = PID_STATE_ACTIVE;
    ad.pids[3].pmt = -1;
    ad.pids[3].filter = -1;
    ad.pids[3].sid.insert(0);
    ad.pids[3].order = 4;
    fake_ca_add_calls = fake_ca_del_calls = 0;
    fake_ca_last_add_pmt = fake_ca_last_del_pmt = -1;
    start_active_pmts(&ad);

    SPMT *pmt_t20 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t20->state, PMT_STOPPED, "A should stop");
    ASSERT_EQUAL(pmt_t20->ca_mask, 0, "A should release its CA slot");
    SPMT *pmt_t22 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t22->state, PMT_RUNNING, "B should run");
    ASSERT(pmt_t22->ca_mask != 0, "B should hold a CA slot");
    ASSERT(fake_ca_del_calls == 1 && fake_ca_last_del_pmt == aid,
           "A should be closed on the CA");
    ASSERT(fake_ca_add_calls == 1 && fake_ca_last_add_pmt == bid,
           "B should be sent to the CA");
    ASSERT(find_pid(0, 3301)->pmt == bid, "video pid should move to B");

    del_ca(&counting_op);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Single-slot CAM (D6/surfcu): one slot shared by two siblings, the add
// fails while the slot is held, so the retune must release A before B.
static int single_slot_holder = -1;
static int single_slot_seq;
static int single_slot_add_seq;
static int single_slot_del_seq;
static int single_slot_failed_adds;

static int single_slot_ca_add_pmt(adapter *ad, SPMT *pmt, int update) {
    (void)ad;
    (void)update;
    if (single_slot_holder != -1 && single_slot_holder != pmt->id) {
        single_slot_failed_adds++;
        return TABLES_RESULT_ERROR_RETRY;
    }
    single_slot_holder = pmt->id;
    single_slot_add_seq = ++single_slot_seq;
    return TABLES_RESULT_OK;
}

static int single_slot_ca_del_pmt(adapter *ad, SPMT *pmt) {
    (void)ad;
    if (single_slot_holder == pmt->id) {
        single_slot_holder = -1;
        single_slot_del_seq = ++single_slot_seq;
    }
    return TABLES_RESULT_OK;
}

int test_single_slot_retune_releases_first() {
    int i;
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    SCA_op single_slot_op = fake_ca_op;
    single_slot_op.ca_add_pmt = single_slot_ca_add_pmt;
    single_slot_op.ca_del_pmt = single_slot_ca_del_pmt;
    int ica = add_ca(&single_slot_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    for (int id : {aid, bid}) {
        pmt_add_caid(pmt_slot(id), 0x0664, 0x1F06, priv, 0);
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    }
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    int16_t pids[] = {48, 3301, 3401};
    for (i = 0; i < 3; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(0);
        ad.pids[i].order = static_cast<uint32_t>(i + 1);
    }
    single_slot_holder = -1;
    single_slot_seq = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t24 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t24->state, PMT_RUNNING, "A should run first");
    ASSERT_EQUAL(single_slot_holder, aid, "A should hold the slot");

    // retune: A leaves, B joins, the shared streams stay subscribed
    find_pid(0, 48)->sid.clear();
    find_pid(0, 48)->order = 0;
    ad.pids[3].pid = 52;
    ad.pids[3].flags = PID_STATE_ACTIVE;
    ad.pids[3].pmt = -1;
    ad.pids[3].filter = -1;
    ad.pids[3].sid.insert(0);
    ad.pids[3].order = 4;
    single_slot_seq = 0;
    single_slot_add_seq = single_slot_del_seq = 0;
    single_slot_failed_adds = 0;
    start_active_pmts(&ad);

    SPMT *pmt_t25 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t25->state, PMT_STOPPED, "A should stop");
    SPMT *pmt_t26 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t26->state, PMT_RUNNING, "B should run");
    ASSERT(pmt_t26->ca_mask != 0, "B should hold a CA slot");
    ASSERT_EQUAL(single_slot_holder, bid, "B should hold the slot");
    ASSERT_EQUAL(single_slot_failed_adds, 0, "B must not see a full slot");
    ASSERT(single_slot_del_seq > 0 && single_slot_add_seq > 0 &&
               single_slot_del_seq < single_slot_add_seq,
           "the release must come before the acquire");

    del_ca(&single_slot_op);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Tvheadend mux scan (surfcu): PMT pids subscribed without any ES pid
// must not start anything; adding the streams elects the earlier one.
int test_scan_pmt_only_starts_nothing() {
    int i;
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    SCA_op counting_op = fake_ca_op;
    counting_op.ca_add_pmt = counting_ca_add_pmt;
    int ica = add_ca(&counting_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    ASSERT(aid >= 0 && bid >= 0, "could not create the PMTs");
    for (int id : {aid, bid}) {
        pmt_add_caid(pmt_slot(id), 0x0664, 0x1F06, priv, 0);
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    }
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    int16_t pids[] = {48, 52};
    for (i = 0; i < 2; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(0);
        ad.pids[i].order = static_cast<uint32_t>(i + 1);
    }
    fake_ca_add_calls = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t28 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t28->state, PMT_STOPPED, "A must not run on scan");
    SPMT *pmt_t29 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t29->state, PMT_STOPPED, "B must not run on scan");
    ASSERT_EQUAL(fake_ca_add_calls, 0, "nothing must be sent to the CA");

    // the client tunes for real: both PMT pids plus the shared streams
    int16_t es[] = {3301, 3401};
    for (i = 0; i < 2; i++) {
        ad.pids[2 + i].pid = es[i];
        ad.pids[2 + i].flags = PID_STATE_ACTIVE;
        ad.pids[2 + i].pmt = -1;
        ad.pids[2 + i].filter = -1;
        ad.pids[2 + i].sid.insert(0);
        ad.pids[2 + i].order = static_cast<uint32_t>(3 + i);
    }
    start_active_pmts(&ad);
    SPMT *pmt_t30 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t30->state, PMT_RUNNING, "earlier PMT should run");
    SPMT *pmt_t31 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t31->state, PMT_STOPPED, "later PMT should wait");

    del_ca(&counting_op);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Claims are sticky in the loop: a later-subscribed newcomer waits on
// pids held by the earlier holder. Preemption happens at parse instead.
// The active list is capped: a full active_pmts must not overflow when a new
// PMT starts.
int test_active_pmt_list_capped_at_max() {
    adapter ad = {};
    // Clear the slot on every return, early ASSERTs included
    struct clear_a0 {
        ~clear_a0() { a[0] = nullptr; }
    } clear_guard;
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.log = 1;

    int ids[MAX_PMT_FOR_ADAPTER + 1];
    for (int i = 0; i <= MAX_PMT_FOR_ADAPTER; i++)
        ids[i] = pmt_add(0, 1000 + i, 4000 + i);
    for (int i = 0; i < MAX_PMT_FOR_ADAPTER; i++)
        pmt_add_active_pmt(&ad, ids[i]);
    ASSERT(ad.active_pmts == MAX_PMT_FOR_ADAPTER, "active list must fill up");

    pmt_add_active_pmt(&ad, ids[MAX_PMT_FOR_ADAPTER]);
    ASSERT(ad.active_pmts == MAX_PMT_FOR_ADAPTER,
           "full active list must refuse");

    a[0] = nullptr;
    pmts.destroy_all();
    return 0;
}

// 19.2E 11493H (live S1+S2): A/B share AV 5121/5122 and differ only in a
// data pid. Replace-zaps follow the PMT pid; add/del hands claims over.
int test_19e_11493h_zap_flows() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int aid = pmt_add(0, 10303, 5120);
    int bid = pmt_add(0, 10304, 5130);
    ASSERT(aid >= 0 && bid >= 0, "could not create the PMTs");
    for (int id : {aid, bid}) {
        pmt_add_stream_pid(pmt_slot(id), 5121, 27, false, true);
        pmt_add_stream_pid(pmt_slot(id), 5122, 3, true, false);
    }
    pmt_add_stream_pid(pmt_slot(aid), 5124, 6, false, false);
    pmt_add_stream_pid(pmt_slot(bid), 5134, 6, false, false);
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    // S1: replace-zap follows the PMT pid both ways
    ASSERT(mark_pid_add(0, 0, 5120) == 0, "pid 5120 should be added");
    ASSERT(mark_pid_add(0, 0, 5121) == 0, "pid 5121 should be added");
    ASSERT(mark_pid_add(0, 0, 5122) == 0, "pid 5122 should be added");
    update_pids(0);
    SPMT *pmt_t32 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t32->state, PMT_RUNNING, "A should run first");
    ASSERT(find_pid(0, 5121)->pmt == aid, "A should own video");
    mark_pid_deleted(0, 0, 5120, NULL);
    ASSERT(mark_pid_add(0, 0, 5130) == 0, "pid 5130 should be added");
    update_pids(0);
    SPMT *pmt_t33 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t33->state, PMT_RUNNING, "zap should run B");
    SPMT *pmt_t34 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t34->state, PMT_STOPPED, "zap should stop A");
    ASSERT(find_pid(0, 5121)->pmt == bid, "video should move to B");
    mark_pid_deleted(0, 0, 5130, NULL);
    ASSERT(mark_pid_add(0, 0, 5120) == 0, "pid 5120 should be re-added");
    update_pids(0);
    SPMT *pmt_t35 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t35->state, PMT_RUNNING, "zap back should run A");
    ASSERT(find_pid(0, 5121)->pmt == aid, "video should move back to A");

    // S2: AV-only runs nothing, PMT-after-AV elects, del hands over
    mark_pid_deleted(0, 0, 5120, NULL);
    mark_pid_deleted(0, 0, 5121, NULL);
    mark_pid_deleted(0, 0, 5122, NULL);
    ASSERT(mark_pid_add(0, 0, 5124) == 0, "pid 5124 should be added");
    update_pids(0);
    SPMT *pmt_t36 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t36->state, PMT_STOPPED, "data-only runs nothing");
    ASSERT(mark_pid_add(0, 0, 5121) == 0, "pid 5121 should be added");
    ASSERT(mark_pid_add(0, 0, 5122) == 0, "pid 5122 should be added");
    update_pids(0);
    SPMT *pmt_t37 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t37->state, PMT_STOPPED, "AV-only runs nothing");
    SPMT *pmt_t38 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t38->state, PMT_STOPPED, "AV-only runs nothing");
    ASSERT(mark_pid_add(0, 0, 5120) == 0, "pid 5120 should be added");
    update_pids(0);
    SPMT *pmt_t39 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t39->state, PMT_RUNNING, "PMT-after-AV runs A");
    ASSERT(find_pid(0, 5124)->pmt == aid, "data is marked with its owner");
    ASSERT(mark_pid_add(0, 0, 5130) == 0, "pid 5130 should be added");
    update_pids(0);
    SPMT *pmt_t40 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t40->state, PMT_RUNNING, "first keeps running");
    SPMT *pmt_t41 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t41->state, PMT_STOPPED, "second waits");
    ASSERT(pmt_t41->best, "waiter stays in the set");
    ASSERT(find_pid(0, 5121)->pmt == aid, "video stays with A");
    mark_pid_deleted(0, 0, 5120, NULL);
    update_pids(0);
    SPMT *pmt_t43 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t43->state, PMT_RUNNING, "del hands over to B");
    SPMT *pmt_t44 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t44->state, PMT_STOPPED, "deleted PMT stops");
    ASSERT(find_pid(0, 5121)->pmt == bid, "video moves to B");
    ASSERT(find_pid(0, 5124)->pmt == -1, "released data has no owner");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// 19.2E 11582H (live S4+S5): C/D are byte-identical on distinct PMT pids,
// E/F/G/H share AV and differ in one data pid each, I is disjoint.
int test_19e_11582h_group_and_disjoint() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int cid = pmt_add(0, 10325, 5200);
    int did = pmt_add(0, 10326, 5210);
    ASSERT(cid >= 0 && did >= 0, "could not create the PMTs");
    for (int id : {cid, did}) {
        pmt_add_stream_pid(pmt_slot(id), 5201, 27, false, true);
        pmt_add_stream_pid(pmt_slot(id), 5202, 3, true, false);
        pmt_add_stream_pid(pmt_slot(id), 5204, 6, false, false);
    }
    int efgh[4];
    int sids[4] = {10327, 10328, 10329, 10330};
    int ppids[4] = {5220, 5230, 5240, 5250};
    int dpids[4] = {5225, 5235, 5245, 5255};
    for (i = 0; i < 4; i++) {
        efgh[i] = pmt_add(0, sids[i], ppids[i]);
        ASSERT(efgh[i] >= 0, "could not create the group PMT");
        pmt_add_stream_pid(pmt_slot(efgh[i]), 5221, 27, false, true);
        pmt_add_stream_pid(pmt_slot(efgh[i]), 5222, 3, true, false);
        pmt_add_stream_pid(pmt_slot(efgh[i]), dpids[i], 6, false, false);
    }
    int iid = pmt_add(0, 10331, 5260);
    ASSERT(iid >= 0, "could not create the disjoint PMT");
    pmt_add_stream_pid(pmt_slot(iid), 5261, 27, false, true);
    pmt_add_stream_pid(pmt_slot(iid), 5262, 3, true, false);
    ad.active_pmts = 7;
    ad.active_pmt[0] = cid;
    ad.active_pmt[1] = did;
    for (i = 0; i < 4; i++)
        ad.active_pmt[2 + i] = efgh[i];
    ad.active_pmt[6] = iid;

    // S4: identical pair dedupes on distinct PMT pids, del hands over
    ASSERT(mark_pid_add(0, 0, 5201) == 0, "pid 5201 should be added");
    ASSERT(mark_pid_add(0, 0, 5202) == 0, "pid 5202 should be added");
    ASSERT(mark_pid_add(0, 0, 5200) == 0, "pid 5200 should be added");
    update_pids(0);
    SPMT *pmt_t45 = pmt_slot(cid);
    ASSERT_EQUAL(pmt_t45->state, PMT_RUNNING, "C should run first");
    ASSERT(mark_pid_add(0, 0, 5210) == 0, "pid 5210 should be added");
    update_pids(0);
    SPMT *pmt_t46 = pmt_slot(cid);
    ASSERT_EQUAL(pmt_t46->state, PMT_RUNNING, "C keeps running");
    SPMT *pmt_t47 = pmt_slot(did);
    ASSERT_EQUAL(pmt_t47->state, PMT_STOPPED, "dup never starts");
    ASSERT(!pmt_t47->best, "dup drops out of the set");
    mark_pid_deleted(0, 0, 5200, NULL);
    update_pids(0);
    SPMT *pmt_t49 = pmt_slot(did);
    ASSERT_EQUAL(pmt_t49->state, PMT_RUNNING, "del hands over to D");
    ASSERT(find_pid(0, 5201)->pmt == did, "video moves to D");
    mark_pid_deleted(0, 0, 5201, NULL);
    mark_pid_deleted(0, 0, 5202, NULL);
    mark_pid_deleted(0, 0, 5210, NULL);

    // S5: group winner and disjoint coexist, AV-drop stops only the group
    ASSERT(mark_pid_add(0, 0, 5221) == 0, "pid 5221 should be added");
    ASSERT(mark_pid_add(0, 0, 5222) == 0, "pid 5222 should be added");
    for (i = 0; i < 4; i++) {
        ASSERT(mark_pid_add(0, 0, ppids[i]) == 0, "group pid added");
        update_pids(0);
    }
    SPMT *pmt_t50 = pmt_slot(efgh[0]);
    ASSERT_EQUAL(pmt_t50->state, PMT_RUNNING, "E should run");
    for (i = 1; i < 4; i++) {
        SPMT *pmt_t51 = pmt_slot(efgh[i]);
        ASSERT_EQUAL(pmt_t51->state, PMT_STOPPED, "group waits");
        SPMT *pmt_t52 = pmt_slot(efgh[i]);
        ASSERT(pmt_t52->best, "waiter stays in the set");
    }
    ASSERT(mark_pid_add(0, 0, 5260) == 0, "pid 5260 should be added");
    ASSERT(mark_pid_add(0, 0, 5261) == 0, "pid 5261 should be added");
    ASSERT(mark_pid_add(0, 0, 5262) == 0, "pid 5262 should be added");
    update_pids(0);
    SPMT *pmt_t53 = pmt_slot(iid);
    ASSERT_EQUAL(pmt_t53->state, PMT_RUNNING, "disjoint runs too");
    SPMT *pmt_t54 = pmt_slot(efgh[0]);
    ASSERT_EQUAL(pmt_t54->state, PMT_RUNNING, "E keeps running");
    ASSERT(find_pid(0, 5261)->pmt == iid, "I owns its video");
    mark_pid_deleted(0, 0, 5221, NULL);
    mark_pid_deleted(0, 0, 5222, NULL);
    update_pids(0);
    SPMT *pmt_t55 = pmt_slot(efgh[0]);
    ASSERT_EQUAL(pmt_t55->state, PMT_STOPPED, "AV-drop stops E");
    SPMT *pmt_t56 = pmt_slot(iid);
    ASSERT_EQUAL(pmt_t56->state, PMT_RUNNING, "disjoint survives");
    ASSERT(find_pid(0, 5261)->pmt == iid, "I keeps its video");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// 19.2E 11914H Sky DE (live S7): an encrypted zap sends the new PMT to the
// CA, closes the old one, and teardown closes the last one.
int test_19e_11914h_ca_send_close() {
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    SCA_op counting_op = fake_ca_op;
    counting_op.ca_add_pmt = counting_ca_add_pmt;
    int ica = add_ca(&counting_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;
    fake_ca_add_calls = 0;
    fake_ca_last_add_pmt = -1;
    fake_ca_del_calls = 0;
    fake_ca_last_del_pmt = -1;

    int jid = pmt_add(0, 13, 101);
    int kid = pmt_add(0, 17, 102);
    ASSERT(jid >= 0 && kid >= 0, "could not create the PMTs");
    pmt_add_caid(pmt_slot(jid), 0x098C, 6786, priv, 0);
    pmt_add_caid(pmt_slot(jid), 0x09F0, 8066, priv, 0);
    pmt_add_stream_pid(pmt_slot(jid), 1535, 27, false, true);
    pmt_add_caid(pmt_slot(kid), 0x098C, 6843, priv, 0);
    pmt_add_caid(pmt_slot(kid), 0x09F0, 8123, priv, 0);
    pmt_add_stream_pid(pmt_slot(kid), 1791, 27, false, true);
    ad.active_pmts = 2;
    ad.active_pmt[0] = jid;
    ad.active_pmt[1] = kid;

    ASSERT(mark_pid_add(0, 0, 101) == 0, "pid 101 should be added");
    ASSERT(mark_pid_add(0, 0, 1535) == 0, "pid 1535 should be added");
    update_pids(0);
    start_active_pmts(&ad);
    SPMT *pmt_t57 = pmt_slot(jid);
    ASSERT_EQUAL(pmt_t57->state, PMT_RUNNING, "J should run");
    ASSERT_EQUAL(fake_ca_add_calls, 1, "J should be sent once");
    ASSERT_EQUAL(fake_ca_last_add_pmt, jid, "J should be the sent PMT");

    mark_pid_deleted(0, 0, 101, NULL);
    mark_pid_deleted(0, 0, 1535, NULL);
    ASSERT(mark_pid_add(0, 0, 102) == 0, "pid 102 should be added");
    ASSERT(mark_pid_add(0, 0, 1791) == 0, "pid 1791 should be added");
    update_pids(0);
    start_active_pmts(&ad);
    SPMT *pmt_t58 = pmt_slot(kid);
    ASSERT_EQUAL(pmt_t58->state, PMT_RUNNING, "zap should run K");
    SPMT *pmt_t59 = pmt_slot(jid);
    ASSERT_EQUAL(pmt_t59->state, PMT_STOPPED, "zap should stop J");
    ASSERT_EQUAL(fake_ca_last_add_pmt, kid, "K should be sent on zap");
    ASSERT_EQUAL(fake_ca_del_calls, 1, "J should be closed on zap");
    ASSERT_EQUAL(fake_ca_last_del_pmt, jid, "closed PMT should be J");

    mark_pid_deleted(0, 0, 102, NULL);
    mark_pid_deleted(0, 0, 1791, NULL);
    update_pids(0);
    start_active_pmts(&ad);
    SPMT *pmt_t60 = pmt_slot(kid);
    ASSERT_EQUAL(pmt_t60->state, PMT_STOPPED, "teardown stops K");
    ASSERT_EQUAL(fake_ca_del_calls, 2, "teardown closes K");
    ASSERT_EQUAL(fake_ca_last_del_pmt, kid, "closed PMT should be K");

    del_ca(&counting_op);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// DDCI marks the CI adapter's pids with DDCI_SID and no client stream exists
// there, yet its PMT must start so the CA_PMT reaches the CAM.
int test_ci_adapter_pmt_starts() {
    int i;
    pmts.destroy_all();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    ad.type = ADAPTER_CI;

    int id = pmt_add(0, 16542, 67);
    ASSERT(id >= 0, "could not create the PMT");
    pmt_add_stream_pid(pmt_slot(id), 4942, 2, false, true);
    pmt_add_stream_pid(pmt_slot(id), 5042, 3, true, false);
    ad.active_pmts = 1;
    ad.active_pmt[0] = id;

    int16_t pids[] = {67, 4942, 5042};
    for (i = 0; i < 3; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(DDCI_SID);
    }

    start_active_pmts(&ad);
    SPMT *pmt_t61 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t61->state, PMT_RUNNING,
                 "the CI adapter's PMT should start");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

int test_sticky_claims_without_parse() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    for (int id : {aid, bid}) {
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    }
    // B subscribed earlier and runs; A is the later newcomer
    int16_t pids[] = {48, 52, 3301, 3401};
    uint32_t orders[] = {5, 3, 6, 7};
    for (i = 0; i < 4; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(i < 2 ? 1 - i : 0);
        if (i >= 2)
            ad.pids[i].sid.insert(1);
        ad.pids[i].order = orders[i];
    }
    ad.active_pmts = 1;
    ad.active_pmt[0] = bid;
    start_active_pmts(&ad);
    SPMT *pmt_t62 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t62->state, PMT_RUNNING, "B should run alone");

    // A arrives parsed and subscribed, but the loop must not steal for it
    ad.active_pmts = 2;
    ad.active_pmt[1] = aid;
    start_active_pmts(&ad);
    SPMT *pmt_t63 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t63->state, PMT_STOPPED, "newcomer should wait");
    SPMT *pmt_t64 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t64->state, PMT_RUNNING, "holder should keep running");
    ASSERT(find_pid(0, 3301)->pmt == bid, "video pid should stay with B");

    // steady state: no flapping between the two passes
    start_active_pmts(&ad);
    SPMT *pmt_t65 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t65->state, PMT_STOPPED, "newcomer should keep waiting");
    SPMT *pmt_t66 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t66->state, PMT_RUNNING, "holder should keep running");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Mirror image: an earlier-subscribed newcomer steals by order.
int test_earlier_newcomer_steals_by_order() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    pmt_add_stream_pid(pmt_slot(aid), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(bid), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(bid), 3401, 3, true, false);
    // B subscribed earlier but joins late; A runs holding video only.
    // Sets differ so no dedupe: the takeover must steal mid-loop.
    int16_t pids[] = {48, 52, 3301, 3401};
    uint32_t orders[] = {5, 3, 6, 7};
    for (i = 0; i < 4; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(i < 2 ? 1 - i : 0);
        if (i >= 2)
            ad.pids[i].sid.insert(1);
        ad.pids[i].order = orders[i];
    }
    ad.active_pmts = 1;
    ad.active_pmt[0] = aid;
    start_active_pmts(&ad);
    SPMT *pmt_t67 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t67->state, PMT_RUNNING, "A should run alone");
    ASSERT(find_pid(0, 3301)->pmt == aid, "A should own the video pid");

    // B arrives fully subscribed with the earlier order and takes over
    ad.active_pmts = 2;
    ad.active_pmt[1] = bid;
    start_active_pmts(&ad);
    SPMT *pmt_t68 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t68->state, PMT_RUNNING, "earlier should take over");
    SPMT *pmt_t69 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t69->state, PMT_STOPPED, "holder should step aside");
    ASSERT(find_pid(0, 3301)->pmt == bid, "video pid should move to B");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Partial overlap: the thief takes the shared pid, the holder keeps its
// own audio and both stay running.
int test_steal_splits_partial_overlap() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    pmt_add_stream_pid(pmt_slot(aid), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(aid), 3401, 3, true, false);
    pmt_add_stream_pid(pmt_slot(bid), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(bid), 3402, 3, true, false);
    int16_t pids[] = {48, 52, 3301, 3401, 3402};
    uint32_t orders[] = {5, 3, 6, 7, 8};
    int16_t sids[] = {1, 0, 0, 1, 0};
    for (i = 0; i < 5; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(sids[i]);
        if (pids[i] == 3301)
            ad.pids[i].sid.insert(1);
        ad.pids[i].order = orders[i];
    }
    ad.active_pmts = 1;
    ad.active_pmt[0] = aid;
    start_active_pmts(&ad);
    SPMT *pmt_t70 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t70->state, PMT_RUNNING, "A should run alone");

    ad.active_pmts = 2;
    ad.active_pmt[1] = bid;
    start_active_pmts(&ad);
    SPMT *pmt_t71 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t71->state, PMT_RUNNING, "earlier should run");
    SPMT *pmt_t72 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t72->state, PMT_RUNNING, "holder keeps own audio");
    ASSERT(find_pid(0, 3301)->pmt == bid, "shared video moves to B");
    ASSERT(find_pid(0, 3401)->pmt == aid, "own audio stays with A");
    ASSERT(find_pid(0, 3402)->pmt == bid, "own audio goes to B");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// SPid.order is assigned on subscription and reset on removal.
int test_pid_order_reset_on_remove() {
    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    ASSERT(mark_pid_add(0, 0, 100) == 0, "pid 100 should be added");
    ASSERT(mark_pid_add(0, 0, 101) == 0, "pid 101 should be added");
    update_pids(0);
    SPid *p100 = find_pid(0, 100);
    SPid *p101 = find_pid(0, 101);
    ASSERT(p100 && p101, "both pids should be present");
    ASSERT(p100->order > 0 && p101->order > p100->order,
           "later add should have larger order");
    uint32_t first_order = p100->order;

    mark_pid_deleted(0, 0, 100, NULL);
    update_pids(0);
    ASSERT(find_pid(0, 100) == NULL, "pid 100 should be gone");
    ASSERT(mark_pid_add(0, 0, 100) == 0, "pid 100 should be re-added");
    update_pids(0);
    p100 = find_pid(0, 100);
    ASSERT(p100 && p100->order > 0 && p100->order != first_order,
           "re-added pid should get a fresh order");

    // scanner marks carry no client sid and no order until subscribed
    ASSERT(mark_pid_add(PID_STREAM_ID_UNDEFINED, 0, 200) == 0,
           "scanner pid should be added");
    SPid *p200 = find_pid(0, 200);
    ASSERT(p200 && p200->order == 0, "scanner pid should have no order");
    ASSERT(mark_pid_add(0, 0, 200) == 0, "pid 200 should be subscribed");
    ASSERT(p200->order > 0, "subscribed pid should gain an order");

    mark_pids_deleted(0, PID_STREAM_ID_UNDEFINED, NULL);
    update_pids(0);
    a[0] = nullptr;
    return 0;
}

// D8: several SIDs on one PMT pid. The fuller pid match wins the
// shared streams outright; identical sets dedupe to the first-listed.
int test_d8_shared_pid() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    int m1 = pmt_add(0, 100, 60);
    int m2 = pmt_add(0, 200, 60);
    pmt_add_stream_pid(pmt_slot(m1), 701, 2, false, true);
    pmt_add_stream_pid(pmt_slot(m1), 711, 3, true, false);
    pmt_add_stream_pid(pmt_slot(m2), 701, 2, false, true);
    pmt_add_stream_pid(pmt_slot(m2), 712, 3, true, false);
    int m3 = pmt_add(0, 300, 61);
    int m4 = pmt_add(0, 400, 61);
    for (int id : {m3, m4}) {
        pmt_add_stream_pid(pmt_slot(id), 801, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 811, 3, true, false);
    }
    ad.active_pmts = 4;
    ad.active_pmt[0] = m1;
    ad.active_pmt[1] = m2;
    ad.active_pmt[2] = m3;
    ad.active_pmt[3] = m4;

    int16_t pids[] = {60, 701, 712, 61, 801, 811};
    for (i = 0; i < 6; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(0);
        ad.pids[i].order = static_cast<uint32_t>(i + 1);
    }
    // m2 matches the whole request (701+712) while m1 matches only
    // 701, so completeness elects m2 and m1 waits in the set.
    start_active_pmts(&ad);
    SPMT *pmt_t73 = pmt_slot(m1);
    ASSERT_EQUAL(pmt_t73->state, PMT_STOPPED, "partial match should wait");
    SPMT *pmt_t74 = pmt_slot(m2);
    ASSERT_EQUAL(pmt_t74->state, PMT_RUNNING, "full match should run");
    SPMT *pmt_t75 = pmt_slot(m3);
    ASSERT_EQUAL(pmt_t75->state, PMT_RUNNING, "first-listed should run");
    SPMT *pmt_t76 = pmt_slot(m4);
    ASSERT_EQUAL(pmt_t76->state, PMT_STOPPED, "duplicate should wait");
    ASSERT(find_pid(0, 701)->pmt == m2, "shared video goes to the full match");
    ASSERT(find_pid(0, 712)->pmt == m2, "own audio goes to the second");
    SPMT *pmt_t77 = pmt_slot(m1);
    SPMT *pmt_t78 = pmt_slot(m2);
    ASSERT(pmt_t77->best && pmt_t78->best, "different sets stay in");
    SPMT *pmt_t79 = pmt_slot(m3);
    SPMT *pmt_t80 = pmt_slot(m4);
    ASSERT(pmt_t79->best && !pmt_t80->best, "only the first-listed is best");

    // drop 712, add 711: now m1 matches fully and takes over from m2
    find_pid(0, 712)->sid.clear();
    find_pid(0, 712)->order = 0;
    ad.pids[6].pid = 711;
    ad.pids[6].flags = PID_STATE_ACTIVE;
    ad.pids[6].pmt = -1;
    ad.pids[6].filter = -1;
    ad.pids[6].sid.insert(0);
    ad.pids[6].order = 7;
    start_active_pmts(&ad);
    SPMT *pmt_t81 = pmt_slot(m1);
    ASSERT_EQUAL(pmt_t81->state, PMT_RUNNING, "m1 should run now");
    SPMT *pmt_t82 = pmt_slot(m2);
    ASSERT_EQUAL(pmt_t82->state, PMT_STOPPED, "m2 should wait claimless");
    SPMT *pmt_t83 = pmt_slot(m1);
    SPMT *pmt_t84 = pmt_slot(m2);
    ASSERT(pmt_t83->best && pmt_t84->best, "waiter stays in the set");
    ASSERT(find_pid(0, 701)->pmt == m1, "shared video moves to m1");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Same PMT pid, different stream sets: both stay in the set and sticky
// claims split the streams, each serving the pids it carries.
int test_shared_pid_split() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    int m1 = pmt_add(0, 100, 60);
    int m2 = pmt_add(0, 200, 60);
    pmt_add_stream_pid(pmt_slot(m1), 701, 2, false, true);
    pmt_add_stream_pid(pmt_slot(m1), 711, 3, true, false);
    pmt_add_stream_pid(pmt_slot(m2), 701, 2, false, true);
    pmt_add_stream_pid(pmt_slot(m2), 712, 3, true, false);
    ad.active_pmts = 2;
    ad.active_pmt[0] = m1;
    ad.active_pmt[1] = m2;

    int16_t pids[] = {60, 701, 711, 712};
    for (i = 0; i < 4; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(0);
        ad.pids[i].order = static_cast<uint32_t>(i + 1);
    }
    start_active_pmts(&ad);
    SPMT *pmt_t85 = pmt_slot(m1);
    SPMT *pmt_t86 = pmt_slot(m2);
    ASSERT(pmt_t85->best && pmt_t86->best, "both should stay in the set");
    SPMT *pmt_t87 = pmt_slot(m1);
    ASSERT_EQUAL(pmt_t87->state, PMT_RUNNING, "first contender should run");
    SPMT *pmt_t88 = pmt_slot(m2);
    ASSERT_EQUAL(pmt_t88->state, PMT_RUNNING, "second contender should run");
    ASSERT(find_pid(0, 701)->pmt == m1, "shared video goes to the first");
    ASSERT(find_pid(0, 712)->pmt == m2, "own audio goes to the second");

    // sticky claims: a second pass changes nothing
    start_active_pmts(&ad);
    SPMT *pmt_t89 = pmt_slot(m1);
    ASSERT_EQUAL(pmt_t89->state, PMT_RUNNING, "first should stay up");
    SPMT *pmt_t90 = pmt_slot(m2);
    ASSERT_EQUAL(pmt_t90->state, PMT_RUNNING, "second should stay up");
    ASSERT(find_pid(0, 701)->pmt == m1, "shared video should not move");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// 30W 12437H: 1338/6043 share pid 817 and AV, 807 is disjoint.
// Equal completeness ties keep list order, the holder keeps running.
int test_30w_shared_pmt_pid() {
    pmts.clear();
    filters.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;
    ad.pids[0].pid = 817;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].pmt = -1;
    ad.pids[0].filter = -1;
    ad.pids[0].sid.insert(0);
    ad.pids[0].order = 1;

    int ica = add_ca(&fake_ca_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    // verbatim sections from the pmt817.ts sample
    uint8_t sec6043[] = {0x02, 0xB0, 0x2A, 0x17, 0x9B, 0xE9, 0x00, 0x00, 0xFD,
                         0x30, 0xF0, 0x09, 0x09, 0x07, 0x18, 0x14, 0xE6, 0x43,
                         0x02, 0x52, 0x11, 0x1B, 0xFD, 0x30, 0xF0, 0x00, 0x0F,
                         0xFD, 0x31, 0xF0, 0x0A, 0x0A, 0x04, 0x70, 0x6F, 0x72,
                         0x00, 0x7C, 0x02, 0x00, 0x00, 0x43, 0x9A, 0x7E, 0xD6};
    uint8_t sec807[] = {
        0x02, 0xB0, 0x2D, 0x03, 0x27, 0xE9, 0x00, 0x00, 0xFF, 0x70, 0xF0, 0x00,
        0x0F, 0xFF, 0x71, 0xF0, 0x10, 0x09, 0x04, 0x18, 0x02, 0xE4, 0x06, 0x0A,
        0x04, 0x70, 0x6F, 0x72, 0x00, 0x7C, 0x02, 0x00, 0x00, 0x1B, 0xFF, 0x70,
        0xF0, 0x06, 0x09, 0x04, 0x18, 0x02, 0xE4, 0x06, 0xA0, 0x11, 0x76, 0x82};
    uint8_t sec1338[] = {
        0x02, 0xB0, 0x2D, 0x05, 0x3A, 0xE9, 0x00, 0x00, 0xFD, 0x30, 0xF0, 0x00,
        0x0F, 0xFD, 0x31, 0xF0, 0x10, 0x09, 0x04, 0x18, 0x02, 0xE4, 0xCF, 0x0A,
        0x04, 0x70, 0x6F, 0x72, 0x00, 0x7C, 0x02, 0x00, 0x00, 0x1B, 0xFD, 0x30,
        0xF0, 0x06, 0x09, 0x04, 0x18, 0x02, 0xE4, 0xCF, 0xDD, 0x41, 0xAD, 0x2C};

    int f1 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    int f2 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    int f3 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    ASSERT(f1 >= 0 && f2 >= 0 && f3 >= 0, "need three filters on pid 817");

    // higher sid parses first: the winner must not depend on arrival
    ASSERT(process_pmt(f1, sec6043, sizeof(sec6043), NULL) == 0,
           "6043 to parse");
    ASSERT(process_pmt(f2, sec1338, sizeof(sec1338), NULL) == 0,
           "1338 to parse");
    ASSERT(process_pmt(f3, sec807, sizeof(sec807), NULL) == 0, "807 to parse");

    SPMT *p1338 = get_pmt_for_sid_pid(0, 1338, 817);
    SPMT *p6043 = get_pmt_for_sid_pid(0, 6043, 817);
    SPMT *p807 = get_pmt_for_sid_pid(0, 807, 817);
    ASSERT(p1338 && p6043 && p807, "each sid should own a PMT object");
    ASSERT(p1338->stream_pids.size() == 2, "1338 should hold two streams");
    ASSERT(p6043->stream_pids.size() == 2, "6043 should hold two streams");
    ASSERT(p807->stream_pids.size() == 2, "807 should hold two streams");
    ad.active_pmts = 3;
    ad.active_pmt[0] = p1338->id;
    ad.active_pmt[1] = p6043->id;
    ad.active_pmt[2] = p807->id;

    auto carries_ecm = [](SPMT *p, int ecm) {
        for (auto &d : p->descriptors)
            if (d.type == 0x09 && d.get_ca_descriptor_capid() == ecm)
                return true;
        for (auto &sp : p->stream_pids)
            for (auto &d : sp.descriptors)
                if (d.type == 0x09 && d.get_ca_descriptor_capid() == ecm)
                    return true;
        return false;
    };
    ASSERT(carries_ecm(p1338, 1231), "1338 should carry ECM 1231");
    ASSERT(carries_ecm(p6043, 1603), "6043 should carry ECM 1603");
    ASSERT(carries_ecm(p807, 1030), "807 should carry ECM 1030");

    ASSERT(mark_pid_add(0, 0, 7472) == 0, "pid 7472 should be added");
    ASSERT(mark_pid_add(0, 0, 7473) == 0, "pid 7473 should be added");
    ASSERT(mark_pid_add(0, 0, 8048) == 0, "pid 8048 should be added");
    ASSERT(mark_pid_add(0, 0, 8049) == 0, "pid 8049 should be added");
    update_pids(0);
    ASSERT_EQUAL(p1338->state, PMT_RUNNING, "first-listed should run");
    ASSERT_EQUAL(p6043->state, PMT_STOPPED, "twin should wait");
    ASSERT_EQUAL(p807->state, PMT_RUNNING, "disjoint service should run");
    ASSERT(p6043->best, "waiter stays in the set");
    ASSERT(find_pid(0, 7472)->pmt == p1338->id, "1338 should own video");
    ASSERT(find_pid(0, 7473)->pmt == p1338->id, "1338 should own audio");
    ASSERT(find_pid(0, 8048)->pmt == p807->id, "807 should own video");
    start_active_pmts(&ad);
    ASSERT(p1338->ca_mask != 0, "loop should send the winner");
    ASSERT(p807->ca_mask != 0, "loop should send 807");
    ASSERT_EQUAL(p6043->ca_mask, 0, "waiter should never be sent");

    // zap away from the pair: only 807 keeps running
    mark_pid_deleted(0, 0, 7472, NULL);
    mark_pid_deleted(0, 0, 7473, NULL);
    update_pids(0);
    ASSERT_EQUAL(p1338->state, PMT_STOPPED, "1338 should stop");
    ASSERT_EQUAL(p807->state, PMT_RUNNING, "807 should keep running");
    ASSERT(find_pid(0, 7472) == NULL, "video pid should leave the demux");
    start_active_pmts(&ad);
    ASSERT_EQUAL(p807->state, PMT_RUNNING, "807 should stay up");
    ASSERT_EQUAL(p1338->state, PMT_STOPPED, "1338 should stay down");

    del_ca(&fake_ca_op);
    pmts.destroy_all();
    filters.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Verbatim 30W pid 817 sections for the #1515 scenarios below.
static uint8_t sec_1515_6043[] = {
    0x02, 0xB0, 0x2A, 0x17, 0x9B, 0xE9, 0x00, 0x00, 0xFD, 0x30, 0xF0, 0x09,
    0x09, 0x07, 0x18, 0x14, 0xE6, 0x43, 0x02, 0x52, 0x11, 0x1B, 0xFD, 0x30,
    0xF0, 0x00, 0x0F, 0xFD, 0x31, 0xF0, 0x0A, 0x0A, 0x04, 0x70, 0x6F, 0x72,
    0x00, 0x7C, 0x02, 0x00, 0x00, 0x43, 0x9A, 0x7E, 0xD6};
static uint8_t sec_1515_1338[] = {
    0x02, 0xB0, 0x2D, 0x05, 0x3A, 0xE9, 0x00, 0x00, 0xFD, 0x30, 0xF0, 0x00,
    0x0F, 0xFD, 0x31, 0xF0, 0x10, 0x09, 0x04, 0x18, 0x02, 0xE4, 0xCF, 0x0A,
    0x04, 0x70, 0x6F, 0x72, 0x00, 0x7C, 0x02, 0x00, 0x00, 0x1B, 0xFD, 0x30,
    0xF0, 0x06, 0x09, 0x04, 0x18, 0x02, 0xE4, 0xCF, 0xDD, 0x41, 0xAD, 0x2C};

static std::pair<uint8_t *, int> section_1515(int sid) {
    if (sid == 6043)
        return {sec_1515_6043, static_cast<int>(sizeof(sec_1515_6043))};
    return {sec_1515_1338, static_cast<int>(sizeof(sec_1515_1338))};
}

// One #1515 scenario: subscribe PMT pid + AV + given ECM pids, parse
// first, elect, parse second, elect, then the winner must run alone.
static int check_ecm_selects_service(int first_sid, int second_sid,
                                     const int *ecms, int necms,
                                     int winner_sid) {
    pmts.clear();
    filters.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    ASSERT(mark_pid_add(0, 0, 817) == 0, "pid 817 should be added");
    ASSERT(mark_pid_add(0, 0, 7472) == 0, "pid 7472 should be added");
    ASSERT(mark_pid_add(0, 0, 7473) == 0, "pid 7473 should be added");
    for (int i = 0; i < necms; i++)
        ASSERT(mark_pid_add(0, 0, ecms[i]) == 0, "ECM pid should be added");
    update_pids(0);

    int f1 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    int f2 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    ASSERT(f1 >= 0 && f2 >= 0, "need two filters on pid 817");

    auto [b1, l1] = section_1515(first_sid);
    ASSERT(process_pmt(f1, b1, l1, NULL) == 0, "first sid to parse");
    start_active_pmts(&ad);
    SPMT *pfirst = get_pmt_for_sid_pid(0, first_sid, 817);
    ASSERT(pfirst, "first sid should own a PMT object");
    ASSERT_EQUAL(pfirst->state, PMT_RUNNING, "first parsed runs alone");

    auto [b2, l2] = section_1515(second_sid);
    ASSERT(process_pmt(f2, b2, l2, NULL) == 0, "second sid to parse");
    int loser_sid = winner_sid == 1338 ? 6043 : 1338;
    SPMT *ploser = get_pmt_for_sid_pid(0, loser_sid, 817);
    ASSERT(ploser, "loser should own a PMT object");
    ASSERT_EQUAL(ploser->state, PMT_STOPPED, "handover pins loser at parse");
    start_active_pmts(&ad);
    SPMT *pwinner = get_pmt_for_sid_pid(0, winner_sid, 817);
    ASSERT(pwinner, "winner should own a PMT object");
    ASSERT_EQUAL(pwinner->state, PMT_RUNNING, "expected winner should run");
    ASSERT_EQUAL(ploser->state, PMT_STOPPED, "expected loser should wait");
    ASSERT(find_pid(0, 7472)->pmt == pwinner->id, "winner owns video");
    ASSERT(find_pid(0, 7473)->pmt == pwinner->id, "winner owns audio");

    start_active_pmts(&ad);
    ASSERT_EQUAL(pwinner->state, PMT_RUNNING, "winner should stay up");
    ASSERT_EQUAL(ploser->state, PMT_STOPPED, "loser should stay down");

    pmts.destroy_all();
    filters.destroy_all();
    a[0] = nullptr;
    return 0;
}

// #1515: 1338/6043 share pid 817 and AV with ECMs 1231/1603. One
// requested ECM selects its carrier, else the first-parsed keeps it.
int test_30w_ecm_pid_selects_service() {
    int ecm1603[] = {1603};
    int ecm1231[] = {1231};
    int both[] = {1231, 1603};
    // no ECM: completeness ties, the first-parsed keeps running
    if (check_ecm_selects_service(6043, 1338, NULL, 0, 6043))
        return 1;
    if (check_ecm_selects_service(1338, 6043, NULL, 0, 1338))
        return 1;
    // one requested ECM selects its carrier, either arrival way
    if (check_ecm_selects_service(1338, 6043, ecm1603, 1, 6043))
        return 1;
    if (check_ecm_selects_service(6043, 1338, ecm1603, 1, 6043))
        return 1;
    if (check_ecm_selects_service(6043, 1338, ecm1231, 1, 1338))
        return 1;
    if (check_ecm_selects_service(1338, 6043, ecm1231, 1, 1338))
        return 1;
    // both ECMs: completeness ties again, the first-parsed keeps it
    if (check_ecm_selects_service(6043, 1338, both, 2, 6043))
        return 1;
    if (check_ecm_selects_service(1338, 6043, both, 2, 1338))
        return 1;
    return 0;
}

// Adding the rival ECM mid-stream hands over without a reparse;
// requesting both or none ties, and the holder keeps running.
int test_30w_ecm_pid_dynamic_handover() {
    pmts.clear();
    filters.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    ASSERT(mark_pid_add(0, 0, 817) == 0, "pid 817 should be added");
    ASSERT(mark_pid_add(0, 0, 7472) == 0, "pid 7472 should be added");
    ASSERT(mark_pid_add(0, 0, 7473) == 0, "pid 7473 should be added");
    update_pids(0);

    int f1 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    int f2 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    ASSERT(f1 >= 0 && f2 >= 0, "need two filters on pid 817");
    auto [b1, l1] = section_1515(1338);
    ASSERT(process_pmt(f1, b1, l1, NULL) == 0, "1338 to parse");
    auto [b2, l2] = section_1515(6043);
    ASSERT(process_pmt(f2, b2, l2, NULL) == 0, "6043 to parse");
    update_pids(0);
    SPMT *p1338 = get_pmt_for_sid_pid(0, 1338, 817);
    SPMT *p6043 = get_pmt_for_sid_pid(0, 6043, 817);
    ASSERT(p1338 && p6043, "both sids should own a PMT object");
    ASSERT_EQUAL(p1338->state, PMT_RUNNING, "first-listed runs first");

    ASSERT(mark_pid_add(0, 0, 1603) == 0, "pid 1603 should be added");
    update_pids(0);
    ASSERT_EQUAL(p6043->state, PMT_RUNNING, "adding 1603 runs 6043");
    ASSERT_EQUAL(p1338->state, PMT_STOPPED, "adding 1603 stops 1338");
    ASSERT(find_pid(0, 7472)->pmt == p6043->id, "6043 should own video");

    ASSERT(mark_pid_add(0, 0, 1231) == 0, "pid 1231 should be added");
    update_pids(0);
    ASSERT_EQUAL(p6043->state, PMT_RUNNING, "both ECMs keep 6043");
    ASSERT_EQUAL(p1338->state, PMT_STOPPED, "both ECMs keep 1338 down");

    mark_pid_deleted(0, 0, 1231, NULL);
    update_pids(0);
    ASSERT_EQUAL(p6043->state, PMT_RUNNING, "only 1603 keeps 6043");
    mark_pid_deleted(0, 0, 1603, NULL);
    update_pids(0);
    ASSERT_EQUAL(p6043->state, PMT_RUNNING, "no ECM keeps 6043");
    ASSERT_EQUAL(p1338->state, PMT_STOPPED, "no ECM keeps 1338 down");

    pmts.destroy_all();
    filters.destroy_all();
    a[0] = nullptr;
    return 0;
}

// A NEW (not yet demuxed) ECM pid counts in neither path: the rival
// takes over only after the pid goes ACTIVE via update_pids.
int test_new_ecm_ignored_until_active() {
    pmts.clear();
    filters.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    ASSERT(mark_pid_add(0, 0, 817) == 0, "pid 817 should be added");
    ASSERT(mark_pid_add(0, 0, 7472) == 0, "pid 7472 should be added");
    ASSERT(mark_pid_add(0, 0, 7473) == 0, "pid 7473 should be added");
    update_pids(0);

    int f1 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    int f2 = add_filter(0, 817, (void *)process_pmt, NULL, 0);
    ASSERT(f1 >= 0 && f2 >= 0, "need two filters on pid 817");
    auto [b1, l1] = section_1515(1338);
    ASSERT(process_pmt(f1, b1, l1, NULL) == 0, "1338 to parse");
    start_active_pmts(&ad);
    SPMT *p1338 = get_pmt_for_sid_pid(0, 1338, 817);
    ASSERT_EQUAL(p1338->state, PMT_RUNNING, "1338 should run alone");

    ASSERT(mark_pid_add(0, 0, 1603) == 0, "pid 1603 stays NEW");
    auto [b2, l2] = section_1515(6043);
    ASSERT(process_pmt(f2, b2, l2, NULL) == 0, "6043 to parse");
    SPMT *p6043 = get_pmt_for_sid_pid(0, 6043, 817);
    ASSERT_EQUAL(p1338->state, PMT_RUNNING, "NEW ECM must not hand over");
    ASSERT_EQUAL(p6043->state, PMT_STOPPED, "6043 should wait");

    update_pids(0);
    ASSERT_EQUAL(p6043->state, PMT_RUNNING, "ACTIVE ECM runs 6043");
    ASSERT_EQUAL(p1338->state, PMT_STOPPED, "ACTIVE ECM stops 1338");

    pmts.destroy_all();
    filters.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Order outranks a requested ECM: with distinct PMT pids the earlier
// subscriber wins even when the request names the rival's ECM pid.
int test_order_beats_requested_ecm() {
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    ASSERT(aid >= 0 && bid >= 0, "could not create the PMTs");
    pmt_add_caid(pmt_slot(aid), 0x0664, 1000, priv, 0);
    pmt_add_caid(pmt_slot(bid), 0x0664, 2000, priv, 0);
    for (int id : {aid, bid}) {
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    }
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    // A subscribed first, but the request names B's ECM pid
    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 52) == 0, "pid 52 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    ASSERT(mark_pid_add(0, 0, 2000) == 0, "pid 2000 should be added");
    update_pids(0);
    SPMT *pmt_ord_a = pmt_slot(aid);
    ASSERT_EQUAL(pmt_ord_a->state, PMT_RUNNING, "earlier order runs");
    SPMT *pmt_ord_b = pmt_slot(bid);
    ASSERT_EQUAL(pmt_ord_b->state, PMT_STOPPED, "ECM cannot beat order");
    ASSERT(find_pid(0, 3301)->pmt == aid, "earlier order owns video");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Completeness outranks a requested ECM: with the same order the
// PMT serving more of the request wins over the ECM carrier.
int test_completeness_beats_requested_ecm() {
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int aid = pmt_add(0, 100, 60);
    int bid = pmt_add(0, 200, 60);
    ASSERT(aid >= 0 && bid >= 0, "could not create the PMTs");
    pmt_add_stream_pid(pmt_slot(aid), 701, 2, false, true);
    pmt_add_stream_pid(pmt_slot(aid), 711, 3, true, false);
    pmt_add_stream_pid(pmt_slot(bid), 701, 2, false, true);
    pmt_add_stream_pid(pmt_slot(bid), 712, 3, true, false);
    pmt_add_caid(pmt_slot(bid), 0x0664, 2000, priv, 0);
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    // A matches 701+711 fully, B matches 701 plus its ECM 2000
    ASSERT(mark_pid_add(0, 0, 60) == 0, "pid 60 should be added");
    ASSERT(mark_pid_add(0, 0, 701) == 0, "pid 701 should be added");
    ASSERT(mark_pid_add(0, 0, 711) == 0, "pid 711 should be added");
    ASSERT(mark_pid_add(0, 0, 2000) == 0, "pid 2000 should be added");
    update_pids(0);
    SPMT *pmt_cmp_a = pmt_slot(aid);
    ASSERT_EQUAL(pmt_cmp_a->state, PMT_RUNNING, "full match should run");
    SPMT *pmt_cmp_b = pmt_slot(bid);
    ASSERT_EQUAL(pmt_cmp_b->state, PMT_STOPPED, "partial match waits");
    ASSERT(find_pid(0, 701)->pmt == aid, "full match owns video");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Full pid-817 lineup + parse orders extracted from the four
// minisatip.N.log attachments of issue #1515 (61 PMTs each).
struct ReplayPmt {
    int sid;
    int nstreams;
    int16_t spid[5];
    uint8_t stype[5];
    int caid;
    int ecm;
};
static const ReplayPmt replay_lineup[] = {
    {4, 1, {33}, {5}, 0, 0},
    {5, 1, {34}, {5}, 0, 0},
    {18, 1, {7962}, {11}, 0, 0},
    {800, 1, {2048}, {4}, 0, 0},
    {804, 2, {6610, 6611}, {27, 15}, 6146, 920},
    {807, 2, {8049, 8048}, {15, 27}, 6146, 1030},
    {808, 2, {7984, 7985}, {27, 15}, 6146, 921},
    {809, 2, {8001, 8000}, {15, 27}, 6146, 1025},
    {815, 3, {8034, 8032, 8033}, {15, 27, 15}, 6146, 1027},
    {816, 2, {8055, 8054}, {15, 27}, 6146, 1104},
    {818, 2, {6643, 6644}, {27, 15}, 6146, 1215},
    {822, 4, {8018, 8019, 8020, 8021}, {27, 4, 4, 6}, 6146, 1029},
    {826, 2, {6145, 6146}, {27, 15}, 0, 0},
    {827, 2, {6161, 6162}, {27, 15}, 0, 0},
    {947, 2, {6560, 6561}, {27, 15}, 6146, 1125},
    {1298, 2, {7652, 7653}, {27, 15}, 6146, 1197},
    {1306, 2, {8068, 8069}, {27, 15}, 6146, 1041},
    {1309, 3, {4704, 4705, 4707}, {27, 15, 6}, 6146, 1259},
    {1310, 2, {6177, 6178}, {27, 15}, 6146, 2055},
    {1338, 2, {7473, 7472}, {15, 27}, 6146, 1231},
    {2525, 2, {4049, 4050}, {27, 4}, 0, 0},
    {2526, 2, {4052, 4051}, {15, 27}, 6164, 1926},
    {2527, 2, {4054, 4053}, {15, 27}, 6164, 1927},
    {2528, 2, {4056, 4055}, {15, 27}, 6164, 1928},
    {2529, 2, {4058, 4057}, {15, 27}, 6164, 1929},
    {2530, 4, {4061, 4060, 4071, 4059}, {15, 15, 6, 27}, 6164, 1930},
    {4702, 3, {6534, 6535, 6541}, {27, 15, 6}, 6146, 927},
    {4703, 2, {6536, 6537}, {27, 15}, 6146, 928},
    {4704, 2, {6538, 6539}, {27, 15}, 6146, 929},
    {4705, 2, {4047, 4048}, {27, 15}, 6146, 2024},
    {4706, 2, {4050, 4049}, {4, 27}, 0, 0},
    {4707, 2, {4051, 4052}, {27, 15}, 6146, 2026},
    {4708, 2, {4054, 4053}, {15, 27}, 6146, 2027},
    {4709, 2, {4055, 4056}, {27, 15}, 6146, 2028},
    {4710, 2, {4057, 4058}, {27, 15}, 6146, 2029},
    {4711, 5, {4059, 4060, 4061, 4071, 4072}, {27, 15, 15, 6, 15}, 6146, 2030},
    {4712, 1, {4062}, {2}, 0, 0},
    {4713, 1, {4064}, {15}, 6146, 2032},
    {4714, 1, {4065}, {15}, 6146, 2033},
    {4715, 1, {4066}, {15}, 6146, 2034},
    {4716, 1, {4067}, {15}, 6146, 2035},
    {4717, 1, {4068}, {15}, 6146, 2036},
    {4718, 1, {4069}, {15}, 6146, 2037},
    {4719, 1, {4070}, {15}, 6146, 2038},
    {6043, 2, {7472, 7473}, {27, 15}, 6164, 1603},
    {6044, 4, {8018, 8019, 8020, 8021}, {27, 4, 4, 6}, 6164, 1604},
    {6045, 2, {6560, 6561}, {27, 15}, 6164, 1605},
    {6046, 2, {6610, 6611}, {27, 15}, 6164, 1606},
    {6047, 2, {7652, 7653}, {27, 15}, 6164, 1607},
    {6048, 2, {6643, 6644}, {27, 15}, 6164, 1608},
    {6049, 2, {7984, 7985}, {27, 15}, 6164, 1609},
    {6053, 2, {4704, 4705}, {27, 15}, 6164, 1619},
    {6054, 1, {2048}, {4}, 0, 0},
    {6056, 2, {6145, 6146}, {27, 15}, 6164, 1621},
    {6057, 2, {6161, 6162}, {27, 15}, 6164, 1622},
    {6058, 2, {6177, 6178}, {27, 15}, 6164, 1623},
    {6085, 3, {6534, 6535, 6541}, {27, 15, 6}, 6164, 1669},
    {6086, 2, {6536, 6537}, {27, 15}, 6164, 1670},
    {6087, 2, {6538, 6539}, {27, 15}, 6164, 1671},
    {6090, 2, {8054, 8055}, {27, 15}, 6164, 1680},
    {24705, 2, {4048, 4047}, {15, 27}, 6146, 2024},
};
static const int replay_order_1[] = {
    18,   800,  804,  807,   808,  809,  815,  816,  818,  822,  826,
    827,  947,  1298, 1306,  1309, 1310, 1338, 2525, 2526, 2527, 2528,
    2529, 2530, 4702, 4703,  4704, 4705, 4706, 4707, 4708, 4709, 4710,
    4711, 4712, 4713, 4714,  4715, 4716, 4717, 4718, 4719, 6043, 6044,
    6045, 6046, 6047, 6048,  6049, 6053, 6054, 6056, 6057, 6058, 6085,
    6086, 6087, 6090, 24705, 4,    5,
};
static const int replay_order_2[] = {
    6043, 6044, 6045, 6046, 6047, 6048,  6049, 6053, 6054, 6056, 6057,
    6058, 6085, 6086, 6087, 6090, 24705, 4,    5,    18,   800,  804,
    807,  808,  809,  815,  816,  818,   822,  826,  827,  947,  1298,
    1306, 1309, 1310, 1338, 2525, 2526,  2527, 2528, 2529, 2530, 4702,
    4703, 4704, 4705, 4706, 4707, 4708,  4709, 4710, 4711, 4712, 4713,
    4714, 4715, 4716, 4717, 4718, 4719,
};
static const int replay_order_3[] = {
    1338, 2525, 2526, 2527, 2528, 2529, 2530, 4702, 4703,  4704, 4705,
    4706, 4707, 4708, 4709, 4710, 4711, 4712, 4713, 4714,  4715, 4716,
    4717, 4718, 4719, 6043, 6044, 6045, 6046, 6047, 6048,  6049, 6053,
    6054, 6056, 6057, 6058, 6085, 6086, 6087, 6090, 24705, 4,    5,
    18,   800,  804,  807,  808,  809,  815,  816,  818,   822,  826,
    827,  947,  1298, 1306, 1309, 1310,
};
static const int replay_order_4[] = {
    2528, 2529, 2530, 4702, 4703,  4704, 4705, 4706, 4707, 4708, 4709,
    4710, 4711, 4712, 4713, 4714,  4715, 4716, 4717, 4718, 4719, 6043,
    6044, 6045, 6046, 6047, 6048,  6049, 6053, 6054, 6056, 6057, 6058,
    6085, 6086, 6087, 6090, 24705, 4,    5,    18,   800,  804,  807,
    808,  809,  815,  816,  818,   822,  826,  827,  947,  1298, 1306,
    1309, 1310, 1338, 2525, 2526,  2527,
};

// One log replay: subscribe the request, create the 61 PMTs in the
// log's parse order with an election after each; the winner runs alone.
static int check_replay_issue_log(const int *order, const int *ecms, int necms,
                                  int winner_sid) {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    ASSERT(mark_pid_add(0, 0, 817) == 0, "pid 817 should be added");
    ASSERT(mark_pid_add(0, 0, 7472) == 0, "pid 7472 should be added");
    ASSERT(mark_pid_add(0, 0, 7473) == 0, "pid 7473 should be added");
    for (int i = 0; i < necms; i++)
        ASSERT(mark_pid_add(0, 0, ecms[i]) == 0, "ECM pid should be added");
    update_pids(0);

    for (int i = 0; i < 61; i++) {
        const ReplayPmt *rp = NULL;
        for (const auto &cand : replay_lineup)
            if (cand.sid == order[i])
                rp = &cand;
        ASSERT(rp, "replay sid should be in the lineup");
        int id = pmt_add(0, rp->sid, 817);
        ASSERT(id >= 0, "replay PMT should be created");
        for (int k = 0; k < rp->nstreams; k++) {
            uint8_t t = rp->stype[k];
            bool video = t == 2 || t == 27 || t == 36 || t == 15;
            bool audio = t == 129 || t == 3 || t == 4 || t == 17;
            pmt_add_stream_pid(pmt_slot(id), rp->spid[k], t, audio, video);
        }
        if (rp->caid)
            pmt_add_caid(pmt_slot(id), rp->caid, rp->ecm, nullptr, 0);
        pmt_add_active_pmt(&ad, id);
        start_active_pmts(&ad);
    }

    SPMT *pwinner = get_pmt_for_sid_pid(0, winner_sid, 817);
    ASSERT(pwinner, "winner should own a PMT object");
    ASSERT_EQUAL(pwinner->state, PMT_RUNNING, "replay winner should run");
    ASSERT(find_pid(0, 7472)->pmt == pwinner->id, "winner owns video");
    ASSERT(find_pid(0, 7473)->pmt == pwinner->id, "winner owns audio");
    int loser_sid = winner_sid == 1338 ? 6043 : 1338;
    SPMT *ploser = get_pmt_for_sid_pid(0, loser_sid, 817);
    ASSERT_EQUAL(ploser->state, PMT_STOPPED, "replay loser should wait");
    for (SPMT *pmt : pmts)
        if (pmt->adapter == 0 && pmt->sid != 1338 && pmt->sid != 6043)
            ASSERT_EQUAL(pmt->state, PMT_STOPPED, "only rivals contend");

    start_active_pmts(&ad);
    ASSERT_EQUAL(pwinner->state, PMT_RUNNING, "winner should stay up");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Replays the four issue logs: full 61-PMT lineup in each log's parse
// order. One requested ECM selects its carrier; ties keep first-parsed.
int test_30w_replay_issue_logs() {
    static const int *orders[] = {replay_order_1, replay_order_2,
                                  replay_order_3, replay_order_4};
    int ecm1603[] = {1603};
    int ecm1231[] = {1231};
    int both[] = {1231, 1603};
    for (int o = 0; o < 4; o++) {
        int first = -1;
        for (int i = 0; i < 61; i++)
            if (orders[o][i] == 1338 || orders[o][i] == 6043) {
                first = orders[o][i];
                break;
            }
        ASSERT(first > 0, "order should hold both rivals");
        if (check_replay_issue_log(orders[o], NULL, 0, first))
            return 1;
        if (check_replay_issue_log(orders[o], ecm1603, 1, 6043))
            return 1;
        if (check_replay_issue_log(orders[o], ecm1231, 1, 1338))
            return 1;
        if (check_replay_issue_log(orders[o], both, 2, first))
            return 1;
    }
    return 0;
}

// #1129 beIN: PMT 48 (sid 14101) and PMT 52 (sid 14104) share vpid and
// apid. The subscribed PMT pid decides, never the parsed-first sibling.
int test_1129_bein_shared_es() {
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int ica = add_ca(&fake_ca_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    // wrong sibling parsed first: the old master linkage latched onto it
    int ticari = pmt_add(0, 14104, 52);
    int bein = pmt_add(0, 14101, 48);
    ASSERT(ticari >= 0 && bein >= 0, "could not create the PMTs");
    for (int id : {ticari, bein}) {
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
        pmt_add_caid(pmt_slot(id), 0x0664, 0x1F00 + id, priv, 0);
    }
    ad.active_pmts = 2;
    ad.active_pmt[0] = ticari;
    ad.active_pmt[1] = bein;

    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    update_pids(0);
    SPMT *pmt_t91 = pmt_slot(bein);
    ASSERT_EQUAL(pmt_t91->state, PMT_RUNNING, "subscribed PMT should run");
    SPMT *pmt_t92 = pmt_slot(ticari);
    ASSERT_EQUAL(pmt_t92->state, PMT_STOPPED, "parsed-first should wait");
    ASSERT(find_pid(0, 3301)->pmt == bein, "subscribed PMT should own video");
    start_active_pmts(&ad);
    SPMT *pmt_t93 = pmt_slot(bein);
    ASSERT(pmt_t93->ca_mask != 0, "loop should send the winner");
    SPMT *pmt_t94 = pmt_slot(ticari);
    ASSERT_EQUAL(pmt_t94->ca_mask, 0, "loser should never be sent");

    // zap to the other sibling on the same shared streams
    mark_pid_deleted(0, 0, 48, NULL);
    ASSERT(mark_pid_add(0, 0, 52) == 0, "pid 52 should be added");
    update_pids(0);
    SPMT *pmt_t95 = pmt_slot(ticari);
    ASSERT_EQUAL(pmt_t95->state, PMT_RUNNING, "new zap should run");
    SPMT *pmt_t96 = pmt_slot(bein);
    ASSERT_EQUAL(pmt_t96->state, PMT_STOPPED, "old zap should stop");
    ASSERT(find_pid(0, 3301)->pmt == ticari, "video should move with the zap");

    del_ca(&fake_ca_op);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// #1129 Stingray: music channels share VPID 108 with different APIDs.
// NATURE ESCAPE (PMT 1908, APID 208) vs '80'ler (PMT 1922, APID 222).
int test_1129_stingray_shared_vpid() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int eighties = pmt_add(0, 200, 1922);
    int nature = pmt_add(0, 100, 1908);
    ASSERT(eighties >= 0 && nature >= 0, "could not create the PMTs");
    pmt_add_stream_pid(pmt_slot(nature), 108, 2, false, true);
    pmt_add_stream_pid(pmt_slot(nature), 208, 3, true, false);
    pmt_add_stream_pid(pmt_slot(eighties), 108, 2, false, true);
    pmt_add_stream_pid(pmt_slot(eighties), 222, 3, true, false);
    ad.active_pmts = 2;
    ad.active_pmt[0] = eighties;
    ad.active_pmt[1] = nature;

    ASSERT(mark_pid_add(0, 0, 1908) == 0, "pid 1908 should be added");
    ASSERT(mark_pid_add(0, 0, 108) == 0, "pid 108 should be added");
    ASSERT(mark_pid_add(0, 0, 208) == 0, "pid 208 should be added");
    update_pids(0);
    SPMT *pmt_t97 = pmt_slot(nature);
    ASSERT_EQUAL(pmt_t97->state, PMT_RUNNING, "subscribed PMT should run");
    SPMT *pmt_t98 = pmt_slot(eighties);
    ASSERT_EQUAL(pmt_t98->state, PMT_STOPPED, "sibling should wait");
    ASSERT(find_pid(0, 108)->pmt == nature, "shared VPID follows the sub");
    ASSERT(find_pid(0, 208)->pmt == nature, "own APID follows the sub");
    ASSERT(find_pid(0, 222) == NULL, "other APID stays out of the demux");

    // zap to '80'ler: the shared VPID moves with the subscription
    mark_pid_deleted(0, 0, 1908, NULL);
    mark_pid_deleted(0, 0, 208, NULL);
    ASSERT(mark_pid_add(0, 0, 1922) == 0, "pid 1922 should be added");
    ASSERT(mark_pid_add(0, 0, 222) == 0, "pid 222 should be added");
    update_pids(0);
    SPMT *pmt_t99 = pmt_slot(eighties);
    ASSERT_EQUAL(pmt_t99->state, PMT_RUNNING, "new zap should run");
    SPMT *pmt_t100 = pmt_slot(nature);
    ASSERT_EQUAL(pmt_t100->state, PMT_STOPPED, "old zap should stop");
    ASSERT(find_pid(0, 108)->pmt == eighties, "VPID should move with zap");
    ASSERT(find_pid(0, 222)->pmt == eighties, "new APID should be owned");

    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// A RUNNING PMT whose pids are held without any client sid (DDCI marks)
// is out of the set and must stop, releasing its CA registration.
int test_held_pids_without_client_stop_pmt() {
    int i;
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int ica = add_ca(&fake_ca_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    pmt_add_caid(pmt_slot(id), 0x0664, 0x1F06, priv, 0);
    send_pmt_to_cas(&ad, pmt_slot(id));
    SPMT *pmt_t101 = pmt_slot(id);
    ASSERT(pmt_t101->ca_mask != 0, "PMT was not registered with the CA");
    pmt_t101->state = PMT_RUNNING;
    ad.active_pmts = 1;
    ad.active_pmt[0] = id;

    int16_t pids[] = {48, 3301, 3401};
    for (i = 0; i < 3; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = id;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(DDCI_SID);
    }
    fake_ca_del_calls = 0;
    update_pids(0);
    SPMT *pmt_t103 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t103->state, PMT_STOPPED, "held PMT should stop");
    ASSERT_EQUAL(fake_ca_del_calls, 1, "held PMT should release the CA");
    SPMT *pmt_t104 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t104->ca_mask, 0, "CA registration should be gone");

    del_ca(&fake_ca_op);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// CWs are stored under the PMT they arrived for, with no master hop.
int test_cw_keyed_by_pmt() {
    int i;
    pmts.clear();
    for (i = 0; i < MAX_CW; i++)
        if (cws[i])
            cws[i]->enabled = 0;

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    init_algo();

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    uint8_t cw[8] = {0x10, 0x22, 0x34, 0x66, 0x88, 0x9A, 0xAC, 0xC6};
    ASSERT(send_cw(id, CA_ALGO_DVBCSA, 0, cw, NULL, 25, NULL) == 0,
           "send_cw should store the CW");
    int found = -1;
    for (i = 0; i < MAX_CW; i++)
        if (cws[i] && cws[i]->enabled && cws[i]->pmt == id)
            found = i;
    ASSERT(found >= 0, "CW should be keyed by the PMT id");
    ASSERT(send_cw(id, CA_ALGO_DVBCSA, 0, cw, NULL, 25, NULL) != 0,
           "duplicate CW should be rejected");

    for (i = 0; i < MAX_CW; i++)
        if (cws[i])
            cws[i]->enabled = 0;
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// An expired slot the PMT still decrypts with must not be reused for
// the next CW: the adapter thread may still read it (cw_in_use).
int test_send_cw_skips_in_use_slot() {
    int i;
    pmts.clear();
    for (i = 0; i < MAX_CW; i++)
        if (cws[i])
            cws[i]->enabled = 0;

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    init_algo();

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    SPMT *pmt = get_pmt(id);
    uint8_t cwA[8] = {0x10, 0x22, 0x34, 0x66, 0x88, 0x9A, 0xAC, 0xC6};
    uint8_t cwB[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    ASSERT(send_cw(id, CA_ALGO_DVBCSA, 0, cwA, NULL, 25, NULL) == 0,
           "send_cw should store the first CW");
    int slot = -1;
    for (i = 0; i < MAX_CW; i++)
        if (cws[i] && cws[i]->enabled && cws[i]->pmt == id)
            slot = i;
    ASSERT(slot >= 0, "first CW should be stored");

    pmt->cw.store(cws[slot]); // adapter thread picked it up (update_cw)
    cws[slot]->expiry = getTick() - 1; // ... then it expired
    ASSERT(send_cw(id, CA_ALGO_DVBCSA, 0, cwB, NULL, 25, NULL) == 0,
           "send_cw should store the second CW");
    ASSERT(!memcmp(cws[slot]->cw, cwA, 8),
           "in-use expired slot must not be reused");
    int other = -1;
    for (i = 0; i < MAX_CW; i++)
        if (i != slot && cws[i] && cws[i]->enabled && cws[i]->pmt == id &&
            !memcmp(cws[i]->cw, cwB, 8))
            other = i;
    ASSERT(other >= 0, "second CW should land in another slot");

    for (i = 0; i < MAX_CW; i++)
        if (cws[i])
            cws[i]->enabled = 0;
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// pids=all expands every known PMT pid with the requestor sid, so the
// subscribed-PMT rule still decrypts as before under claims arbitration.
int test_pids_all_expands_pmt_pids() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 1;

    int id = pmt_add(0, 100, 1000);
    ASSERT(id >= 0, "could not create the PMT");
    pmt_add_stream_pid(pmt_slot(id), 100, 2, false, true);
    ad.active_pmts = 1;
    ad.active_pmt[0] = id;

    ASSERT(mark_pid_add(0, 0, 8192) == 0, "pids=all should be added");
    update_pids(0);
    SPid *pp = find_pid(0, 1000);
    ASSERT(pp && pp->has_stream(0), "PMT pid should carry the client sid");
    SPid *ps = find_pid(0, 100);
    ASSERT(ps && ps->has_stream(0), "stream pid should carry the client sid");

    start_active_pmts(&ad);
    SPMT *pmt_t105 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t105->state, PMT_RUNNING, "PMT should run for pids=all");

    opts.emulate_pids_all = 0;
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Multi-service PMT pid: two SIDs on pid 60 parse into two PMT objects
// with their own ES lists, which is what D8 selection arbitrates.
int test_multi_service_pid_parses_per_sid() {
    pmts.clear();
    filters.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    ad.pids[0].pid = 60;
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].pmt = -1;
    ad.pids[0].filter = -1;
    ad.pids[0].sid.insert(0);
    ad.pids[0].order = 1;

    int f1 = add_filter(0, 60, (void *)process_pmt, NULL, 0);
    int f2 = add_filter(0, 60, (void *)process_pmt, NULL, 0);
    ASSERT(f1 >= 0 && f2 >= 0 && f1 != f2, "need two filters on pid 60");

    uint8_t sec[21] = {0x02, 0xB0, 0x12, 0x00, 0x64, 0xC1, 0x00,
                       0x00, 0xE2, 0xBD, 0xF0, 0x00, 0x02, 0xE2,
                       0xBD, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x00};
    ASSERT(process_pmt(f1, sec, sizeof(sec), NULL) == 0, "sid 100 to parse");
    sec[4] = 0xC8; // sid 200, video pid 702
    sec[8] = 0xE2;
    sec[9] = 0xBE;
    sec[13] = 0xE2;
    sec[14] = 0xBE;
    ASSERT(process_pmt(f2, sec, sizeof(sec), NULL) == 0, "sid 200 to parse");

    SPMT *p1 = get_pmt_for_sid_pid(0, 100, 60);
    SPMT *p2 = get_pmt_for_sid_pid(0, 200, 60);
    ASSERT(p1 && p2 && p1 != p2, "each sid should own a PMT object");
    ASSERT(p1->stream_pids.size() == 1 && p1->stream_pids[0].pid == 701,
           "sid 100 should carry pid 701");
    ASSERT(p2->stream_pids.size() == 1 && p2->stream_pids[0].pid == 702,
           "sid 200 should carry pid 702");

    pmts.destroy_all();
    filters.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Late parse handover: Q runs holding pids subscribed after P, then P
// parses. process_pmt stops Q at once; P starts on the next pass.
int test_late_parse_handover() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;

    int qid = pmt_add(0, 14104, 52);
    ASSERT(qid >= 0, "could not create Q");
    pmt_add_stream_pid(pmt_slot(qid), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(qid), 3401, 3, true, false);
    ad.active_pmts = 1;
    ad.active_pmt[0] = qid;

    int16_t pids[] = {52, 3301, 3401};
    uint32_t orders[] = {5, 6, 7};
    for (i = 0; i < 3; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = -1;
        ad.pids[i].sid.insert(1);
        if (i > 0)
            ad.pids[i].sid.insert(0);
        ad.pids[i].order = orders[i];
    }
    start_active_pmts(&ad);
    SPMT *pmt_t106 = pmt_slot(qid);
    ASSERT_EQUAL(pmt_t106->state, PMT_RUNNING, "Q should run alone");
    ASSERT(find_pid(0, 3301)->pmt == qid, "Q should own the video pid");

    // P subscribed earlier but parses only now
    ad.pids[3].pid = 48;
    ad.pids[3].flags = PID_STATE_ACTIVE;
    ad.pids[3].pmt = -1;
    ad.pids[3].filter = -1;
    ad.pids[3].sid.insert(0);
    ad.pids[3].order = 3;
    int fid = add_filter(0, 48, (void *)process_pmt, NULL, 0);
    ASSERT(fid >= 0, "could not add the PMT filter");

    uint8_t sec[26] = {0x02, 0xB0, 0x17, 0x37, 0x15, 0xC1, 0x00, 0x00, 0xEC,
                       0xE5, 0xF0, 0x00, 0x02, 0xEC, 0xE5, 0xF0, 0x00, 0x03,
                       0xED, 0x49, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x00};
    ASSERT(process_pmt(fid, sec, sizeof(sec), NULL) == 0, "P to parse");
    SPMT *p = get_pmt_for_sid_pid(0, 14101, 48);
    ASSERT(p && p->stream_pids.size() == 2, "P should hold both streams");
    SPMT *pmt_t107 = pmt_slot(qid);
    ASSERT_EQUAL(pmt_t107->state, PMT_STOPPED, "Q should stop at parse");
    ASSERT(find_pid(0, 3301)->pmt == -1, "video claim should be released");

    start_active_pmts(&ad);
    ASSERT_EQUAL(p->state, PMT_RUNNING, "P should start on next pass");
    ASSERT(find_pid(0, 3301)->pmt == p->id, "P should own the video pid");

    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Last unsubscribe deletes the pid, but the PMT stays on AV with no rival.
int test_running_pmt_pid_deleted_on_unsubscribe() {
    int i;
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    int fid = add_filter(0, 48, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t108 = pmt_slot(id);
    pmt_t108->filter = fid;
    ad.active_pmts = 1;
    ad.active_pmt[0] = id;

    int16_t pids[] = {48, 3301, 3401};
    for (i = 0; i < 3; i++) {
        ad.pids[i].pid = pids[i];
        ad.pids[i].flags = PID_STATE_ACTIVE;
        ad.pids[i].pmt = -1;
        ad.pids[i].filter = i == 0 ? fid : -1;
        ad.pids[i].sid.insert(0);
        ad.pids[i].order = static_cast<uint32_t>(i + 1);
    }
    start_active_pmts(&ad);
    SPMT *pmt_t109 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t109->state, PMT_RUNNING, "PMT should run");
    SFilter *flt_t110 = filters[static_cast<size_t>(fid)];
    ASSERT(flt_t110->flags == FILTER_CRC, "running filter keeps CRC only");

    mark_pid_deleted(0, 0, 48, NULL);
    update_pids(0);
    ASSERT(find_pid(0, 48) == NULL, "PMT pid should leave the demux");
    SPMT *pmt_t111 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t111->state, PMT_RUNNING, "PMT should stay on pid delete");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");

    start_active_pmts(&ad);
    SPMT *pmt_t112 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t112->state, PMT_RUNNING, "PMT should stay running");

    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Pid leaves and returns, AV stays with no rival: PMT runs, CA sees no churn.
int test_pmt_pid_remove_readd_no_churn() {
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    SCA_op counting_op = fake_ca_op;
    counting_op.ca_add_pmt = counting_ca_add_pmt;
    int ica = add_ca(&counting_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int id = pmt_add(0, 222, 222);
    ASSERT(id >= 0, "could not create the PMT");
    pmt_add_stream_pid(pmt_slot(id), 2221, 27, false, true);
    pmt_add_stream_pid(pmt_slot(id), 2222, 6, true, false);
    pmt_add_caid(pmt_slot(id), 0x4AFC, 2220, priv, 0);
    int fid = add_filter(0, 222, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t113 = pmt_slot(id);
    pmt_t113->filter = fid;
    ad.active_pmts = 1;
    ad.active_pmt[0] = id;

    ASSERT(mark_pid_add(0, 0, 222) == 0, "pid 222 should be added");
    ASSERT(mark_pid_add(0, 0, 2221) == 0, "pid 2221 should be added");
    ASSERT(mark_pid_add(0, 0, 2222) == 0, "pid 2222 should be added");
    update_pids(0);
    fake_ca_add_calls = fake_ca_del_calls = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t114 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t114->state, PMT_RUNNING, "PMT should run");
    ASSERT_EQUAL(fake_ca_add_calls, 1, "PMT should reach the CA once");

    // delpids=222 while the streams stay subscribed
    fake_ca_add_calls = fake_ca_del_calls = 0;
    mark_pid_deleted(0, 0, 222, NULL);
    update_pids(0);
    ASSERT(find_pid(0, 222) == NULL, "pid 222 should leave the demux");
    SPMT *pmt_t115 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t115->state, PMT_RUNNING, "PMT should stay");
    ASSERT_EQUAL(fake_ca_del_calls, 0, "PMT should not leave the CA");
    start_active_pmts(&ad);
    SPMT *pmt_t116 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t116->state, PMT_RUNNING, "PMT should stay on pass");
    ASSERT_EQUAL(fake_ca_add_calls, 0, "PMT should not be re-sent");

    // addpids=222 back: still no churn
    ASSERT(mark_pid_add(0, 0, 222) == 0, "pid 222 should be added back");
    update_pids(0);
    start_active_pmts(&ad);
    SPMT *pmt_t117 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t117->state, PMT_RUNNING, "PMT should stay");
    ASSERT_EQUAL(fake_ca_del_calls, 0, "PMT should not leave the CA");
    ASSERT_EQUAL(fake_ca_add_calls, 0, "PMT should not be re-sent");
    ASSERT(find_pid(0, 2221)->pmt == id, "video claim should be kept");

    del_ca(&counting_op);
    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Scenario 1: deleting the PMT pid stops its PMT while the streams stay
// subscribed; the sibling takes over once its own pid is subscribed.
int test_pmt_pid_delete_hands_over() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    ASSERT(aid >= 0 && bid >= 0, "could not create the PMTs");
    for (int id : {aid, bid}) {
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    }
    int fa = add_filter(0, 48, (void *)process_pmt, pmt_slot(aid), 0);
    int fb = add_filter(0, 52, (void *)process_pmt, pmt_slot(bid), 0);
    ASSERT(fa >= 0 && fb >= 0, "could not add the PMT filters");
    SPMT *pmt_t118 = pmt_slot(aid);
    pmt_t118->filter = fa;
    SPMT *pmt_t119 = pmt_slot(bid);
    pmt_t119->filter = fb;
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    update_pids(0);
    start_active_pmts(&ad);
    SPMT *pmt_t120 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t120->state, PMT_RUNNING, "A should run");
    ASSERT(find_pid(0, 3301)->pmt == aid, "A should own the video pid");

    // zap: the PMT pid leaves while the streams stay subscribed
    mark_pid_deleted(0, 0, 48, NULL);
    ASSERT(mark_pid_add(0, 0, 52) == 0, "pid 52 should be added");
    update_pids(0);
    SPMT *pmt_t121 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t121->state, PMT_STOPPED, "A should stop on pid delete");
    SPMT *pmt_t122 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t122->state, PMT_RUNNING, "B should take over at once");
    ASSERT(find_pid(0, 3301)->pmt == bid, "B should own the video pid");
    ASSERT(find_pid(0, 48) == NULL, "pid 48 should leave the demux");

    // the loop pass that used to elect B is now a no-op backstop
    start_active_pmts(&ad);
    SPMT *pmt_t123 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t123->state, PMT_RUNNING, "B should stay up");

    del_filter(fa);
    del_filter(fb);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// The update_pids tail elects synchronously but never sends: states and
// claims settle with no demux pass, CAPMTs go out on the loop instead.
int test_update_pids_tail_elects() {
    uint8_t priv[1] = {0};
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int ica = add_ca(&fake_ca_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int aid = pmt_add(0, 14101, 48);
    int bid = pmt_add(0, 14104, 52);
    ASSERT(aid >= 0 && bid >= 0, "could not create the PMTs");
    for (int id : {aid, bid}) {
        pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
        pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
        pmt_add_caid(pmt_slot(id), 0x0664, 0x1F00 + id, priv, 0);
    }
    int fa = add_filter(0, 48, (void *)process_pmt, pmt_slot(aid), 0);
    int fb = add_filter(0, 52, (void *)process_pmt, pmt_slot(bid), 0);
    ASSERT(fa >= 0 && fb >= 0, "could not add the PMT filters");
    SPMT *pmt_t124 = pmt_slot(aid);
    pmt_t124->filter = fa;
    SPMT *pmt_t125 = pmt_slot(bid);
    pmt_t125->filter = fb;
    ad.active_pmts = 2;
    ad.active_pmt[0] = aid;
    ad.active_pmt[1] = bid;

    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    update_pids(0);
    SPMT *pmt_t126 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t126->state, PMT_RUNNING, "A should run with no pump");
    ASSERT(find_pid(0, 3301)->pmt == aid, "A should own the video pid");
    SPMT *pmt_t127 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t127->ca_mask, 0, "A should be elected but unsent");
    start_active_pmts(&ad);
    SPMT *pmt_t128 = pmt_slot(aid);
    ASSERT(pmt_t128->ca_mask != 0, "the loop should send A to the CA");

    // zap: the PMT pid leaves while the streams stay subscribed
    mark_pid_deleted(0, 0, 48, NULL);
    ASSERT(mark_pid_add(0, 0, 52) == 0, "pid 52 should be added");
    fake_ca_del_calls = 0;
    fake_ca_last_del_pmt = -1;
    update_pids(0);
    SPMT *pmt_t129 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t129->state, PMT_STOPPED, "A should stop on pid delete");
    ASSERT_EQUAL(fake_ca_del_calls, 1, "A should release the CA at the tail");
    ASSERT_EQUAL(fake_ca_last_del_pmt, aid, "the wrong PMT left the CA");
    SPMT *pmt_t130 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t130->state, PMT_RUNNING,
                 "B should take over with no pump");
    ASSERT(find_pid(0, 3301)->pmt == bid, "B should own the video pid");
    SPMT *pmt_t131 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t131->ca_mask, 0, "B should be elected but unsent");
    start_active_pmts(&ad);
    SPMT *pmt_t132 = pmt_slot(bid);
    ASSERT(pmt_t132->ca_mask != 0, "the loop should send B to the CA");

    del_ca(&fake_ca_op);
    del_filter(fa);
    del_filter(fb);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// Scenario 2: deleting the streams stops the PMT even though its own pid
// stays subscribed.
int test_stream_pid_delete_stops_pmt() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    int fid = add_filter(0, 48, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t133 = pmt_slot(id);
    pmt_t133->filter = fid;
    ad.active_pmts = 1;
    ad.active_pmt[0] = id;

    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    update_pids(0);
    start_active_pmts(&ad);
    SPMT *pmt_t134 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t134->state, PMT_RUNNING, "PMT should run");

    mark_pid_deleted(0, 0, 3301, NULL);
    mark_pid_deleted(0, 0, 3401, NULL);
    update_pids(0);
    SPMT *pmt_t135 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t135->state, PMT_STOPPED, "PMT should stop");
    ASSERT(find_pid(0, 3301) == NULL, "video pid should be gone");
    SPid *pp = find_pid(0, 48);
    ASSERT(pp && pp->flags == PID_STATE_ACTIVE, "PMT pid should remain");

    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// A PMT version bump with identical content (#1346) keeps the PMT
// running: no CA delete, claims kept, the CA gets an update re-send.
int test_pmt_cosmetic_update_keeps_running() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    SCA_op counting_op = fake_ca_op;
    counting_op.ca_add_pmt = counting_ca_add_pmt;
    int ica = add_ca(&counting_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    int fid = add_filter(0, 48, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t136 = pmt_slot(id);
    pmt_t136->filter = fid;

    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    update_pids(0);

    int types[] = {2, 3};
    int spids[] = {3301, 3401};
    uint8_t sec[64];
    int len = build_pmt(sec, 100, 1, 3301, 0x0B00, 0x0C00, types, spids, 2);
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v1 to parse");
    fake_ca_add_calls = fake_ca_del_calls = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t137 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t137->state, PMT_RUNNING, "PMT should run");
    ASSERT(fake_ca_add_calls == 1, "PMT should be sent to the CA");

    len = build_pmt(sec, 100, 2, 3301, 0x0B00, 0x0C00, types, spids, 2);
    fake_ca_add_calls = fake_ca_del_calls = 0;
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v2 to parse");
    SPMT *pmt_t138 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t138->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(pmt_t138->version, 2, "version should advance");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");
    ASSERT(find_pid(0, 3401)->pmt == id, "audio claim should be kept");
    ASSERT_EQUAL(fake_ca_del_calls, 0, "CA should see no delete");

    start_active_pmts(&ad);
    SPMT *pmt_t140 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t140->state, PMT_RUNNING, "PMT should still run");
    ASSERT_EQUAL(fake_ca_add_calls, 1, "CA should see the update");
    ASSERT_EQUAL(fake_ca_last_add_update, 1, "re-send is an update");

    // v3 reorders the same streams: the CA gets a re-send, but
    // nothing is dropped or deleted.
    int types3[] = {3, 2};
    int spids3[] = {3401, 3301};
    len = build_pmt(sec, 100, 3, 3301, 0x0B00, 0x0C00, types3, spids3, 2);
    fake_ca_add_calls = fake_ca_del_calls = 0;
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v3 to parse");
    SPMT *pmt_t141 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t141->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(pmt_t141->version, 3, "version should advance");
    SPMT *pmt_t143 = pmt_slot(id);
    ASSERT_EQUAL((int)pmt_t143->stream_pids.size(), 2,
                 "streams should be intact");
    SPMT *pmt_t144 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t144->pcr_pid, 3301, "PCR should be intact");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");
    ASSERT(find_pid(0, 3401)->pmt == id, "audio claim should be kept");
    ASSERT_EQUAL(fake_ca_del_calls, 0, "CA should see no delete");
    SPMT *pmt_t145 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t145->ca_mask, 0, "CA re-send should be pending");

    start_active_pmts(&ad);
    SPMT *pmt_t146 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t146->state, PMT_RUNNING, "PMT should still run");
    ASSERT(fake_ca_add_calls == 1, "CA should see one benign re-send");

    del_ca(&counting_op);
    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// One program CA descriptor with priv_len bytes of private data and
// one video stream.
static int build_pmt_ca_private(uint8_t *b, int version, int priv_len) {
    int pi_len = 6 + priv_len;
    int len = 12 + pi_len + 5 + 4;
    memset(b, 0, static_cast<size_t>(len));
    b[0] = 0x02;
    copy16(b, 1, 0xb000 | (len - 3));
    b[4] = 100; // sid
    b[5] = static_cast<uint8_t>(0xc1 | ((version & 0x1f) << 1));
    copy16(b, 8, 0xe000 | 3301);
    copy16(b, 10, 0xf000 | pi_len);
    b[12] = 0x09;
    b[13] = static_cast<uint8_t>(4 + priv_len);
    copy16(b, 14, 0x0B00);
    copy16(b, 16, 0xe000 | 0x0C00);
    for (int i = 0; i < priv_len; i++)
        b[18 + i] = static_cast<uint8_t>(i + 1);
    b[12 + pi_len] = 2;
    copy16(b, 12 + pi_len + 1, 0xe000 | 3301);
    copy16(b, 12 + pi_len + 3, 0xf000);
    copy32(b, len - 4, crc_32(b, len - 4));
    return len;
}

// An update reuses the CA entries: longer private data must still fit.
int test_pmt_update_longer_ca_private_data() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    int fid = add_filter(0, 48, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t147 = pmt_slot(id);
    pmt_t147->filter = fid;
    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    update_pids(0);

    uint8_t sec[1024];
    int len = build_pmt_ca_private(sec, 1, 0);
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v1 to parse");
    SPMT *pmt_t148 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t148->ca[0]->private_data.size(), 0, "v1 private data");

    len = build_pmt_ca_private(sec, 2, 200);
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v2 to parse");
    SPMT *pmt_t149 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t149->caids, 1, "v2 CAIDs");
    ASSERT_EQUAL(pmt_t149->ca[0]->private_data.size(), 200, "v2 private data");
    SPMT *pmt_t151 = pmt_slot(id);
    auto &priv = pmt_t151->ca[0]->private_data;
    ASSERT(std::equal(priv.begin(), priv.end(), sec + 18), "v2 private data");

    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// A null/empty CA update on a reused entry is valid input and must
// not leave stale private data behind.
int test_pmt_add_caid_null_clears_reused_entry() {
    pmts.clear();

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    SPMT *pmt = get_pmt(id);
    ASSERT(pmt, "PMT not found");

    uint8_t priv[20];
    memset(priv, 0xA5, sizeof(priv));
    pmt_add_caid(pmt, 0x0B00, 0x573, priv, sizeof(priv));
    ASSERT_EQUAL(pmt->ca[0]->private_data.size(), 20, "filled private data");

    pmt->caids = 0; // reset_pmt_ca(): keep the entry for reuse
    pmt_add_caid(pmt, 0x0B00, 0x573, nullptr, 0);
    ASSERT_EQUAL(pmt->ca[0]->private_data.size(), 0, "cleared private data");

    pmts.destroy_all();
    return 0;
}

// A PMT version update with changed streams keeps the PMT running;
// removed pids keep stale claims the election ignores, and the CA
// gets a re-send, no delete.
int test_pmt_content_update_delta() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    SCA_op counting_op = fake_ca_op;
    counting_op.ca_add_pmt = counting_ca_add_pmt;
    int ica = add_ca(&counting_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    int fid = add_filter(0, 48, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t152 = pmt_slot(id);
    pmt_t152->filter = fid;

    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    update_pids(0);

    int types[] = {2, 3};
    int spids[] = {3301, 3401};
    uint8_t sec[64];
    int len = build_pmt(sec, 100, 1, 3301, 0x0B00, 0x0C00, types, spids, 2);
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v1 to parse");
    fake_ca_add_calls = fake_ca_del_calls = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t153 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t153->state, PMT_RUNNING, "PMT should run");
    ASSERT(fake_ca_add_calls == 1, "PMT should be sent to the CA");

    int types2[] = {2};
    int spids2[] = {3301};
    len = build_pmt(sec, 100, 2, 3301, 0x0B00, 0x0C00, types2, spids2, 1);
    fake_ca_add_calls = fake_ca_del_calls = 0;
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v2 to parse");
    SPMT *pmt_t154 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t154->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(pmt_t154->version, 2, "version should advance");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");
    // Removed pids keep a stale claim that still counts as live:
    // the election does not look inside the holder's stream list.
    ASSERT(find_pid(0, 3401)->pmt == id, "stale audio claim should linger");
    ASSERT_EQUAL(fake_ca_del_calls, 0, "CA should see no delete");
    SPMT *pmt_t156 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t156->ca_mask, 0, "CA re-send should be pending");

    start_active_pmts(&ad);
    SPMT *pmt_t157 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t157->state, PMT_RUNNING, "PMT should still run");
    ASSERT(fake_ca_add_calls == 1, "CA should see one re-send");
    SPMT *pmt_t158 = pmt_slot(id);
    ASSERT(pmt_t158->ca_mask != 0, "PMT should hold a CA slot again");
    ASSERT(find_pid(0, 3401)->pmt == id, "stale claim should survive pass");

    // v3 changes only the ECM pid: still a delta re-send, no delete.
    len = build_pmt(sec, 100, 3, 3301, 0x0B00, 0x0C01, types2, spids2, 1);
    fake_ca_add_calls = fake_ca_del_calls = 0;
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v3 to parse");
    SPMT *pmt_t159 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t159->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(pmt_t159->version, 3, "version should advance");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");
    ASSERT_EQUAL(fake_ca_del_calls, 0, "CA should see no delete");
    SPMT *pmt_t161 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t161->ca_mask, 0, "CA re-send should be pending");

    start_active_pmts(&ad);
    SPMT *pmt_t162 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t162->state, PMT_RUNNING, "PMT should still run");
    ASSERT(fake_ca_add_calls == 1, "CA should see one re-send");
    SPMT *pmt_t163 = pmt_slot(id);
    ASSERT(pmt_t163->ca_mask != 0, "PMT should hold a CA slot again");

    // v4 changes only the stream type: same pids, so the delta path
    // drops nothing but still re-sends while encrypted.
    int types4[] = {27};
    len = build_pmt(sec, 100, 4, 3301, 0x0B00, 0x0C01, types4, spids2, 1);
    fake_ca_add_calls = fake_ca_del_calls = 0;
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v4 to parse");
    SPMT *pmt_t164 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t164->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(pmt_t164->version, 4, "version should advance");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");
    ASSERT_EQUAL(fake_ca_del_calls, 0, "CA should see no delete");
    SPMT *pmt_t166 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t166->ca_mask, 0, "CA re-send should be pending");

    start_active_pmts(&ad);
    SPMT *pmt_t167 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t167->state, PMT_RUNNING, "PMT should still run");
    ASSERT(fake_ca_add_calls == 1, "CA should see one re-send");
    SPMT *pmt_t168 = pmt_slot(id);
    ASSERT(pmt_t168->ca_mask != 0, "PMT should hold a CA slot again");

    // v5 turns the service FTA: the CA registration is released, and
    // nothing is re-sent afterwards.
    len = build_pmt(sec, 100, 5, 3301, 0, 0, types4, spids2, 1);
    fake_ca_add_calls = fake_ca_del_calls = 0;
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v5 to parse");
    SPMT *pmt_t169 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t169->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(pmt_t169->version, 5, "version should advance");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");
    ASSERT_EQUAL(fake_ca_del_calls, 1, "CA registration should be released");
    SPMT *pmt_t171 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t171->ca_registered_mask, 0, "registration is gone");

    start_active_pmts(&ad);
    SPMT *pmt_t172 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t172->state, PMT_RUNNING, "PMT should still run");
    ASSERT_EQUAL(fake_ca_add_calls, 0, "FTA PMT should see no re-send");

    // A later PMT listing the dropped pid cannot steal it: the stale
    // holder still claims 3401, and its earlier order blocks the rival.
    int bid = pmt_add(0, 200, 52);
    ASSERT(bid >= 0, "could not create the second PMT");
    uint8_t priv[1] = {0};
    pmt_add_caid(pmt_slot(bid), 0x0B00, 0x0C00, priv, 0);
    pmt_add_stream_pid(pmt_slot(bid), 3401, 3, true, false);
    ASSERT(mark_pid_add(0, 0, 52) == 0, "pid 52 should be added");
    update_pids(0);
    pmt_add_active_pmt(&ad, bid);

    // Preconditions for a blocked steal: 3401 still held by A, and B
    // subscribed strictly later so order keeps the holder in place.
    ASSERT(find_pid(0, 3401)->pmt == id, "3401 should still be stale-held");
    ASSERT(find_pid(0, 48)->order < find_pid(0, 52)->order,
           "B should subscribe later than A");
    fake_ca_add_calls = fake_ca_del_calls = 0;
    start_active_pmts(&ad);
    ASSERT(find_pid(0, 3401)->pmt == id, "stale holder should keep 3401");
    SPMT *pmt_t173 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t173->state, PMT_STOPPED, "claimless rival waits stopped");
    SPMT *pmt_t174 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t174->state, PMT_RUNNING, "first PMT should still run");
    ASSERT_EQUAL(fake_ca_add_calls, 0, "stopped rival should see no CA send");

    del_ca(&counting_op);
    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// The CA add call carries update=0 on first registration and update=1
// on a PMT-update re-send; every version bump re-sends.
int test_ca_update_flag_distinguishes_resend() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    SCA_op counting_op = fake_ca_op;
    counting_op.ca_add_pmt = counting_ca_add_pmt;
    int ica = add_ca(&counting_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    int fid = add_filter(0, 48, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t175 = pmt_slot(id);
    pmt_t175->filter = fid;

    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    update_pids(0);

    int types[] = {2};
    int spids[] = {3301};
    uint8_t sec[64];
    int len = build_pmt(sec, 100, 1, 3301, 0x0B00, 0x0C00, types, spids, 1);
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v1 to parse");
    fake_ca_add_calls = 0;
    start_active_pmts(&ad);
    ASSERT_EQUAL(fake_ca_add_calls, 1, "PMT should be sent to the CA");
    ASSERT_EQUAL(fake_ca_last_add_update, 0, "first send is an add");

    len = build_pmt(sec, 100, 2, 3301, 0x0B00, 0x0C00, types, spids, 1);
    fake_ca_add_calls = 0;
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v2 to parse");
    start_active_pmts(&ad);
    ASSERT_EQUAL(fake_ca_add_calls, 1, "cosmetic bump still informs the CA");
    ASSERT_EQUAL(fake_ca_last_add_update, 1, "re-send is an update");

    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    update_pids(0);
    int types3[] = {2, 3};
    int spids3[] = {3301, 3401};
    len = build_pmt(sec, 100, 3, 3301, 0x0B00, 0x0C00, types3, spids3, 2);
    fake_ca_add_calls = 0;
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v3 to parse");
    start_active_pmts(&ad);
    ASSERT_EQUAL(fake_ca_add_calls, 1, "content change re-sends");
    ASSERT_EQUAL(fake_ca_last_add_update, 1, "re-send is an update");

    del_ca(&counting_op);
    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// A late parse whose streams are stale-held by a later PMT stops
// it: the holder counts as live, so handover applies as usual.
int test_handover_stops_stale_holder() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    // B's PMT pid first: B subscribes strictly earlier than A.
    ASSERT(mark_pid_add(0, 0, 60) == 0, "pid 60 should be added");
    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3302) == 0, "pid 3302 should be added");
    update_pids(0);
    ASSERT(find_pid(0, 60)->order < find_pid(0, 48)->order,
           "B should subscribe earlier than A");

    int aid = pmt_add(0, 100, 48);
    ASSERT(aid >= 0, "could not create PMT A");
    pmt_add_stream_pid(pmt_slot(aid), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(aid), 3302, 2, false, true);
    pmt_add_active_pmt(&ad, aid);
    start_active_pmts(&ad);
    SPMT *pmt_t176 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t176->state, PMT_RUNNING, "A should run");
    ASSERT(find_pid(0, 3301)->pmt == aid, "A should claim 3301");

    // A drops 3301 without unclaiming (post-update state).
    SPMT *pmt_t177 = pmt_slot(aid);
    for (auto it = pmt_t177->stream_pids.begin();
         it != pmt_t177->stream_pids.end(); ++it)
        if (it->pid == 3301) {
            SPMT *pmt_t179 = pmt_slot(aid);
            pmt_t179->stream_pids.erase(it);
            break;
        }

    int bid = pmt_add(0, 200, 60);
    ASSERT(bid >= 0, "could not create PMT B");
    int bfid = add_filter(0, 60, (void *)process_pmt, pmt_slot(bid), 0);
    ASSERT(bfid >= 0, "could not add the PMT filter");
    SPMT *pmt_t180 = pmt_slot(bid);
    pmt_t180->filter = bfid;
    int types[] = {2};
    int spids[] = {3301};
    uint8_t sec[64];
    int len = build_pmt(sec, 200, 1, 3301, 0, 0, types, spids, 1);
    ASSERT(process_pmt(bfid, sec, len, pmt_slot(bid)) == 0, "B to parse");
    SPMT *pmt_t181 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t181->state, PMT_STOPPED, "A must yield to handover");

    start_active_pmts(&ad);
    ASSERT(find_pid(0, 3301)->pmt == bid, "B should take 3301");
    SPMT *pmt_t182 = pmt_slot(bid);
    ASSERT_EQUAL(pmt_t182->state, PMT_RUNNING, "B should run");
    SPMT *pmt_t183 = pmt_slot(aid);
    ASSERT_EQUAL(pmt_t183->state, PMT_RUNNING, "A should run on 3302");

    del_filter(bfid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

extern ddci_device_t *ddci_devices[MAX_ADAPTERS];
extern ca_device_t *ca_devices[MAX_ADAPTERS];
extern std::unordered_map<int, Sddci_channel> channels;
extern int dvbca_id;
int dvbca_process_pmt(adapter *ad, SPMT *pmt, int update);
int dvbca_del_pmt(adapter *ad, SPMT *spmt);
int dvbca_add_pid(adapter *ad, SPMT *pmt, int pid);

static int e2e_del_calls;
static int e2e_dvbca_del_pmt(adapter *ad, SPMT *pmt) {
    e2e_del_calls++;
    return dvbca_del_pmt(ad, pmt);
}
static int e2e_ddci_del_pmt(adapter *ad, SPMT *pmt) {
    e2e_del_calls++;
    return ddci_del_pmt(ad, pmt);
}

struct e2e_apdu {
    uint8_t listmgmt;
    uint8_t cmd;
    int pids[16];
    int npids;
};

// Scan captured CA-fd bytes for ca_pmt APDUs (tag 9F8032) and parse the
// list management, command and ES pid set out of each. Our sections
// carry no private data, so the tag cannot occur spuriously inside.
static int e2e_parse_apdus(uint8_t *b, int len, struct e2e_apdu *out, int max) {
    int found = 0;
    for (int i = 0; i + 4 < len && found < max; i++) {
        if (b[i] != 0x9F || b[i + 1] != 0x80 || b[i + 2] != 0x32)
            continue;
        int p = i + 3; // ASN.1 length
        int obj_len = b[p++];
        if (obj_len & 0x80) {
            int n = obj_len & 0x7F, v = 0;
            for (int k = 0; k < n && p < len; k++)
                v = (v << 8) | b[p++];
            obj_len = v;
        }
        if (p + 6 > len)
            break;
        struct e2e_apdu *apdu = &out[found++];
        apdu->listmgmt = b[p];
        apdu->cmd = 0;
        apdu->npids = 0;
        int end = p + obj_len, q = p + 6; // skip listmgmt/sid/ver/pilen
        while (q + 5 <= end && q + 5 <= len && apdu->npids < 16) {
            apdu->pids[apdu->npids++] = (b[q + 1] << 8) | b[q + 2];
            int eslen = (b[q + 3] << 8) | b[q + 4];
            if (!apdu->cmd && eslen > 0 && q + 5 < len)
                apdu->cmd = b[q + 5];
            q += 5 + eslen;
        }
        i = q - 1;
    }
    return found;
}

static int e2e_apdu_has_pid(struct e2e_apdu *apdu, int pid) {
    for (int i = 0; i < apdu->npids; i++)
        if (apdu->pids[i] == pid)
            return 1;
    return 0;
}

static int e2e_drain(int fd, uint8_t *buf, int cap) {
    int total = 0, n;
    struct pollfd pfd = {fd, POLLIN, 0};
    while (total < cap && poll(&pfd, 1, 0) > 0) {
        n = static_cast<int>(
            read(fd, buf + total, static_cast<size_t>(cap - total)));
        if (n <= 0)
            break;
        total += n;
    }
    return total;
}

// End-to-end PMT version update across the real DDCI + DVBCA CAs, modeled
// on the #1346 capture: sid 7100 drops pid 3127 and adds 3151 (as type 4
// here, not the log's type 6, so the swap lands in the CAPMT ES loop).
// Asserts no stop/start anywhere: the PMT stays RUNNING with zero CA
// deletes, DDCI only swaps the mapping on the same slot, and the CAM
// sees exactly one UPDATE CAPMT — no NOT_SELECTED + re-ADD.
int test_pmt_update_e2e_single_capmt_update() {
    int i;
    pmts.clear();
    for (auto &slot : a)
        slot = nullptr;
    memset(ddci_devices, 0, sizeof(ddci_devices));
    memset(ca_devices, 0, sizeof(ca_devices));
    channels.clear();

    adapter ad = {}, a0 = {};
    a[8] = &ad;
    a[0] = &a0;
    ad.enabled = 1;
    ad.id = 8;
    a0.enabled = 1;
    a0.id = 0;
    opts.emulate_pids_all = 0;
    char saved_enigma = opts.enigma;
    opts.enigma = 0;

    ddci_device_t d0 = {};
    memset(&d0.pmt, -1, sizeof(d0.pmt));
    d0.id = 0;
    d0.enabled = 1;
    d0.max_channels = 1;
    ddci_devices[0] = &d0;

    ca_device_t ca8 = {};
    ca8.id = 8;
    ca8.enabled = 1;
    ca8.state = CA_STATE_INITIALIZED;
    ca8.max_ca_pmt = 4;
    memset(ca8.capmt, -1, sizeof(ca8.capmt));
    for (i = 0; i < MAX_CA_PMT; i++) {
        ca8.capmt[i].capmt_hash = 0;
        ca8.capmt[i].capmt_hash_valid = 0;
    }
    int sv[2];
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "no socketpair");
    ca8.fd = sv[0];
    ca8.sessions[0].handler.name = "test";
    ca8.sessions[1].handler.resource = MKRID(3, 1, 1);
    ca8.sessions[1].handler.name = "test";
    ca8.sessions[1].ca = &ca8;
    ca8.sessions[1].session_number = 1;
    ca_devices[8] = &ca8;

    SCA_op e2e_dvbca = {}, e2e_ddci = {};
    e2e_dvbca.ca_add_pid = dvbca_add_pid;
    e2e_dvbca.ca_add_pmt = dvbca_process_pmt;
    e2e_dvbca.ca_del_pmt = e2e_dvbca_del_pmt;
    e2e_ddci.ca_add_pmt = ddci_process_pmt;
    e2e_ddci.ca_del_pmt = e2e_ddci_del_pmt;
    int vidx = add_ca(&e2e_dvbca);
    int didx = add_ca(&e2e_ddci);
    ASSERT(vidx >= 0 && didx >= 0, "could not register the CAs");
    ad.ca_mask = (1 << vidx) | (1 << didx);
    int saved_dvbca_id = dvbca_id;
    dvbca_id = vidx;
    add_caid_mask(vidx, 8, 0x0B00, 0xFFFF);
    add_caid_mask(vidx, 0, 0x0B00, 0xFFFF);

    int id = pmt_add(8, 7100, 1025);
    ASSERT(id >= 0, "could not create the PMT");
    int fid = add_filter(8, 1025, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t184 = pmt_slot(id);
    pmt_t184->filter = fid;

    // 3151 stays unsubscribed: the client adds it after the update.
    int sub1[] = {1025, 314, 870, 873, 3127, 3128, 5100, 6403};
    for (i = 0; i < 8; i++)
        ASSERT(mark_pid_add(0, 8, sub1[i]) == 0, "pid should be added");
    update_pids(8);

    int types1[] = {27, 4, 4, 4, 6, 6, 5};
    int spids1[] = {314, 870, 873, 3127, 3128, 5100, 6403};
    uint8_t sec[256], cap[8192], psi[1500];
    struct e2e_apdu apdus[4];
    int len = build_pmt(sec, 7100, 2, 314, 0x0B00, 0x0C00, types1, spids1, 7);
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v2 to parse");
    e2e_del_calls = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t185 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t185->state, PMT_RUNNING, "PMT should run");
    ASSERT_EQUAL(e2e_del_calls, 0, "no stop on first add");

    int n = e2e_drain(sv[1], cap, sizeof(cap));
    ASSERT(n > 0, "CAM should get the first CAPMT");
    ASSERT_EQUAL(e2e_parse_apdus(cap, n, apdus, 4), 1, "one CAPMT expected");
    ASSERT_EQUAL((int)apdus[0].listmgmt, CLM_ONLY, "first send is ONLY");
    ASSERT_EQUAL((int)apdus[0].cmd, CA_PMT_CMD_ID_OK_DESCRAMBLING,
                 "first send is OK");
    ASSERT_EQUAL(apdus[0].npids, 4, "only AV streams go in the CAPMT");
    ASSERT(e2e_apdu_has_pid(&apdus[0], 3127), "3127 in first CAPMT");

    auto mapped_ddci_pid = [](int ad_id, int pid) {
        int dpid = -1;
        get_pid_mapping_allddci(ad_id, pid, &dpid);
        return dpid;
    };
    ASSERT(d0.pmt[0].id == id, "DDCI should hold the PMT on slot 0");
    ASSERT(get_pid_mapping_allddci(8, 3127) != -1, "3127 should map");
    int ddci_314 = mapped_ddci_pid(8, 314);
    int ddci_870 = mapped_ddci_pid(8, 870);
    int ddci_873 = mapped_ddci_pid(8, 873);
    int ddci_3128 = mapped_ddci_pid(8, 3128);
    ASSERT(ddci_create_pmt(&d0, pmt_slot(id), psi, sizeof(psi), &d0.pmt[0]) > 0,
           "DDCI PMT expected");
    int ver1 = d0.pmt[0].ver;

    // Version bump: 3127 disappears, 3151 appears.
    int types2[] = {27, 4, 4, 4, 6, 6, 5};
    int spids2[] = {314, 870, 873, 3151, 3128, 5100, 6403};
    len = build_pmt(sec, 7100, 3, 314, 0x0B00, 0x0C00, types2, spids2, 7);
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v3 to parse");
    SPMT *pmt_t186 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t186->state, PMT_RUNNING, "update must not stop it");
    start_active_pmts(&ad);
    SPMT *pmt_t187 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t187->state, PMT_RUNNING, "PMT should still run");
    ASSERT_EQUAL(e2e_del_calls, 0, "no stop/start on update");

    n = e2e_drain(sv[1], cap, sizeof(cap));
    ASSERT(n > 0, "CAM should get the update");
    ASSERT_EQUAL(e2e_parse_apdus(cap, n, apdus, 4), 1, "single UPDATE");
    ASSERT_EQUAL((int)apdus[0].listmgmt, CLM_UPDATE, "re-send is UPDATE");
    ASSERT_EQUAL((int)apdus[0].cmd, CA_PMT_CMD_ID_OK_DESCRAMBLING,
                 "update is OK");
    ASSERT(!e2e_apdu_has_pid(&apdus[0], 3127), "3127 must be gone");
    ASSERT(e2e_apdu_has_pid(&apdus[0], 3151), "3151 must be present");

    ASSERT(d0.pmt[0].id == id, "DDCI should keep the slot");
    ASSERT(get_pid_mapping_allddci(8, 3127) == -1, "3127 must unmap");
    ASSERT(get_pid_mapping_allddci(8, 3151) != -1, "3151 must map");
    ASSERT_EQUAL(mapped_ddci_pid(8, 314), ddci_314, "kept pids keep ddci pids");
    ASSERT_EQUAL(mapped_ddci_pid(8, 870), ddci_870, "kept pids keep ddci pids");
    ASSERT_EQUAL(mapped_ddci_pid(8, 873), ddci_873, "kept pids keep ddci pids");
    ASSERT_EQUAL(mapped_ddci_pid(8, 3128), ddci_3128,
                 "kept pids keep ddci pids");
    ASSERT(ddci_create_pmt(&d0, pmt_slot(id), psi, sizeof(psi), &d0.pmt[0]) > 0,
           "DDCI PMT expected");
    ASSERT_EQUAL(d0.pmt[0].ver, (ver1 + 1) & 0xF, "DDCI PMT bumps once");

    // The client subscribes 3151 late, as in the capture: re-parse and
    // re-send, but the identical CAPMT is skipped and nothing stops.
    ASSERT(mark_pid_add(0, 8, 3151) == 0, "client adds 3151");
    update_pids(8);
    ASSERT(process_pmt(fid, sec, len, pmt_slot(id)) == 0, "v3 repeat to parse");
    start_active_pmts(&ad);
    SPMT *pmt_t188 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t188->state, PMT_RUNNING, "PMT should still run");
    ASSERT_EQUAL(e2e_del_calls, 0, "no stop/start on pid add");
    n = e2e_drain(sv[1], cap, sizeof(cap));
    ASSERT_EQUAL(n, 0, "identical re-send writes no CAPMT");
    ASSERT(ddci_create_pmt(&d0, pmt_slot(id), psi, sizeof(psi), &d0.pmt[0]) > 0,
           "DDCI PMT expected");
    ASSERT_EQUAL(d0.pmt[0].ver, (ver1 + 1) & 0xF, "DDCI version stable");

    del_ca(&e2e_dvbca);
    del_ca(&e2e_ddci);
    dvbca_id = saved_dvbca_id;
    filters.destroy_all();
    pmts.destroy_all();
    channels.clear();
    ddci_devices[0] = NULL;
    ca_devices[8] = NULL;
    a[8] = nullptr;
    a[0] = nullptr;
    close(sv[0]);
    close(sv[1]);
    opts.enigma = saved_enigma;
    return 0;
}

// A re-send the CA rejects with NORETRY (match lost on update)
// releases the stale registration instead of leaking it.
int test_resend_rejected_releases_ca() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    SCA_op failing_op = fake_ca_op;
    failing_op.ca_add_pmt = failing_ca_add_pmt;
    int ica = add_ca(&failing_op);
    ASSERT(ica >= 0, "could not register the fake CA");
    ad.ca_mask = 1 << ica;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    uint8_t priv[1] = {0};
    pmt_add_caid(pmt_slot(id), 0x0B00, 0x0C00, priv, 0);
    pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    update_pids(0);
    pmt_add_active_pmt(&ad, id);

    fail_next_ca_add = 0;
    fake_ca_add_calls = fake_ca_del_calls = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t189 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t189->state, PMT_RUNNING, "PMT should run");
    ASSERT(pmt_t189->ca_registered_mask != 0, "PMT should be registered");

    // update clears the send mask; the re-send is rejected this time
    SPMT *pmt_t191 = pmt_slot(id);
    pmt_t191->ca_mask = 0;
    fail_next_ca_add = 1;
    fake_ca_add_calls = fake_ca_del_calls = 0;
    start_active_pmts(&ad);
    SPMT *pmt_t192 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t192->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(fake_ca_del_calls, 1, "stale registration should close");
    SPMT *pmt_t193 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t193->ca_registered_mask, 0, "registration is gone");
    ASSERT(pmt_t193->disabled_ca_mask != 0, "CA should be disabled");

    del_ca(&failing_op);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

// A CA descriptor shorter than its CAID+PID header is malformed: it
// must be skipped, not crash the malloc/memcpy below it.
int test_add_caid_rejects_negative_len() {
    uint8_t priv[1] = {0};
    pmts.clear();

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");

    pmt_add_caid(pmt_slot(id), 0x0B00, 0x0C00, priv, -1);
    SPMT *pmt_t195 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t195->caids, 0, "malformed descriptor must be skipped");

    pmt_add_caid(pmt_slot(id), 0x0B00, 0x0C00, priv, 0);
    SPMT *pmt_t196 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t196->caids, 1, "empty private data still registers");

    pmts.destroy_all();
    return 0;
}

// A PMT version update with identical content keeps the PMT running
// with its claims (#1346); stopping here was the glitch.
int test_version_update_keeps_claims() {
    pmts.clear();

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    opts.emulate_pids_all = 0;

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    pmt_add_stream_pid(pmt_slot(id), 3301, 2, false, true);
    pmt_add_stream_pid(pmt_slot(id), 3401, 3, true, false);
    SPMT *pmt_t197 = pmt_slot(id);
    pmt_t197->pcr_pid = 3301;
    int fid = add_filter(0, 48, (void *)process_pmt, pmt_slot(id), 0);
    ASSERT(fid >= 0, "could not add the PMT filter");
    SPMT *pmt_t198 = pmt_slot(id);
    pmt_t198->filter = fid;
    ad.active_pmts = 1;
    ad.active_pmt[0] = id;

    ASSERT(mark_pid_add(0, 0, 48) == 0, "pid 48 should be added");
    ASSERT(mark_pid_add(0, 0, 3301) == 0, "pid 3301 should be added");
    ASSERT(mark_pid_add(0, 0, 3401) == 0, "pid 3401 should be added");
    update_pids(0);
    start_active_pmts(&ad);
    SPMT *pmt_t199 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t199->state, PMT_RUNNING, "PMT should run");
    ASSERT(find_pid(0, 3301)->pmt == id, "PMT should own the video pid");

    uint8_t sec[26] = {0x02, 0xB0, 0x17, 0x00, 0x64, 0xC3, 0x00, 0x00, 0xEC,
                       0xE5, 0xF0, 0x00, 0x02, 0xEC, 0xE5, 0xF0, 0x00, 0x03,
                       0xED, 0x49, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x00};
    copy32(sec, 22, crc_32(sec, 22));
    // First parse on a running PMT re-sends with update=1;
    // nothing is released.
    ASSERT(process_pmt(fid, sec, sizeof(sec), pmt_slot(id)) == 0,
           "update to parse");
    SPMT *pmt_t200 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t200->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(pmt_t200->version, 1, "version should advance");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");
    ASSERT(find_pid(0, 3401)->pmt == id, "audio claim should be kept");

    // Same content, next version: still running after the re-send.
    uint8_t sec2[sizeof(sec)];
    memcpy(sec2, sec, sizeof(sec));
    sec2[5] = 0xC1 | (2 << 1);
    copy32(sec2, 22, crc_32(sec2, 22));
    ASSERT(process_pmt(fid, sec2, sizeof(sec2), pmt_slot(id)) == 0,
           "same content to parse");
    SPMT *pmt_t202 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t202->state, PMT_RUNNING, "PMT should keep running");
    ASSERT_EQUAL(pmt_t202->version, 2, "version should advance");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should be kept");

    start_active_pmts(&ad);
    SPMT *pmt_t204 = pmt_slot(id);
    ASSERT_EQUAL(pmt_t204->state, PMT_RUNNING, "PMT should still run");
    ASSERT(find_pid(0, 3301)->pmt == id, "video claim should stay kept");

    del_filter(fid);
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

int test_filter_add_del_mt() {
    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    constexpr int T = 4, K = 8;
    int fids[T][K];
    std::atomic<int> added{0};
    auto worker = [&](int t) {
        for (int k = 0; k < K; k++) {
            fids[t][k] =
                add_filter(0, 100 + t * K + k,
                           reinterpret_cast<void *>(process_pmt), nullptr, 0);
            if (fids[t][k] >= 0)
                added++;
        }
        for (int k = 0; k < K; k++)
            if (fids[t][k] >= 0)
                del_filter(fids[t][k]);
    };
    std::vector<std::thread> th;
    for (int t = 0; t < T; t++)
        th.emplace_back(worker, t);
    for (auto &t : th)
        t.join();
    ASSERT(added == T * K, "all filters added");
    for (int t = 0; t < T; t++)
        for (int k = 0; k < K; k++) {
            SFilter *f = filters[static_cast<size_t>(fids[t][k])];
            ASSERT(f && !f->enabled && !f->allocated,
                   "filter reclaimed after del");
        }
    a[0] = nullptr;
    return 0;
}

// Dropped-batch counters accumulate until a CW arrives and reset on start_pmt.
int test_late_cw_counters() {
    pmts.clear();
    for (int i = 0; i < MAX_CW; i++)
        if (cws[i])
            cws[i]->enabled = 0;

    while (getTick() == 0)
        usleep(1000);

    adapter ad = {};
    a[0] = &ad;
    ad.enabled = 1;
    ad.id = 0;
    init_algo();

    int id = pmt_add(0, 100, 48);
    ASSERT(id >= 0, "could not create the PMT");
    SPMT *pmt = get_pmt(id);
    ASSERT(pmt != nullptr, "PMT should be enabled");
    ASSERT_EQUAL(pmt->undecrypted_since, 0, "initial since should be 0");
    ASSERT_EQUAL(pmt->undecrypted_pkts, static_cast<size_t>(0),
                 "initial pkts should be 0");

    constexpr size_t kBatch1 = 3;
    constexpr size_t kBatch2 = 2;
    std::vector<uint8_t> buf(kBatch1 * DVB_FRAME + 64, 0);
    std::array<SPMT_batch, kBatch1> batch{};
    auto fill_batch = [&](size_t count) {
        for (size_t k = 0; k < count; k++) {
            std::copy_n(packet, sizeof(packet), buf.data() + k * DVB_FRAME);
            batch[k] = {.data = buf.data() + k * DVB_FRAME, .len = DVB_FRAME};
        }
        pmt->batch = batch.data();
        pmt->blen = count;
    };

    pmt->parity = 0;
    fill_batch(kBatch1);
    ASSERT_EQUAL(decrypt_batch(pmt), 1, "decrypt_batch without CW should fail");
    int64_t since = pmt->undecrypted_since;
    ASSERT(since != 0, "undecrypted_since should be set");
    ASSERT_EQUAL(pmt->undecrypted_pkts, kBatch1,
                 "undecrypted_pkts should match first batch");

    usleep(2000);
    fill_batch(kBatch2);
    ASSERT_EQUAL(decrypt_batch(pmt), 1,
                 "second decrypt_batch without CW should fail");
    ASSERT_EQUAL(pmt->undecrypted_since, since,
                 "undecrypted_since should stay at first drop");
    ASSERT_EQUAL(pmt->undecrypted_pkts, kBatch1 + kBatch2,
                 "undecrypted_pkts should accumulate");

    ASSERT_EQUAL(send_cw(id, CA_ALGO_DVBCSA, 0, cw0, nullptr, 25, nullptr), 0,
                 "send_cw should store the CW");
    fill_batch(kBatch2);
    ASSERT_EQUAL(decrypt_batch(pmt), 0, "decrypt_batch with CW should succeed");
    SCW *active = pmt->cw.load();
    ASSERT(active && active->set_time != 0,
           "used CW should have set_time stamped");
    ASSERT_EQUAL(pmt->undecrypted_since, 0,
                 "undecrypted_since should reset on CW arrival");
    ASSERT_EQUAL(pmt->undecrypted_pkts, static_cast<size_t>(0),
                 "undecrypted_pkts should reset on CW arrival");

    pmt->parity = 1;
    disable_cw(id);
    fill_batch(1);
    ASSERT_EQUAL(decrypt_batch(pmt), 1,
                 "decrypt_batch on unkeyed parity should fail");
    ASSERT(pmt->undecrypted_since != 0 && pmt->undecrypted_pkts == 1,
           "counters should be non-zero before start_pmt");
    start_pmt(pmt);
    ASSERT_EQUAL(pmt->undecrypted_since, 0,
                 "start_pmt should reset undecrypted_since");
    ASSERT_EQUAL(pmt->undecrypted_pkts, static_cast<size_t>(0),
                 "start_pmt should reset undecrypted_pkts");

    pmt->batch = nullptr;
    for (int i = 0; i < MAX_CW; i++)
        if (cws[i])
            cws[i]->enabled = 0;
    pmts.destroy_all();
    a[0] = nullptr;
    return 0;
}

static int pmt_ecm_del_calls = 0;
static int pmt_ecm_set_calls = 0;
static int pmt_ecm_last_pid = -1;

static int test_pmt_ecm_del_filters(adapter *ad, int fd, int pid) {
    (void)ad;
    (void)fd;
    pmt_ecm_last_pid = pid;
    pmt_ecm_del_calls++;
    return 0;
}

static int test_pmt_ecm_set_pid(adapter *ad, int pid) {
    pmt_ecm_set_calls++;
    SPid *p = find_pid(ad->id, pid);
    if (p)
        p->sock = 9;
    return 44;
}

// Parsing a PMT migrates an already-active PES ECM pid to a PSI section filter.
int test_process_pmt_migrates_active_ecm_pid() {
    for (auto &slot : a)
        slot = nullptr;
    pmts.destroy_all();
    filters.destroy_all();
    int saved_demux = opts.use_demux_device;
    opts.use_demux_device = USE_PES_FILTERS_AND_DEMUX;

    adapter ad = {};
    a[0] = &ad;
    ad.id = 0;
    ad.enabled = 1;
    ad.type = ADAPTER_DVB;
    ad.dvr = 12;
    ad.del_filters = test_pmt_ecm_del_filters;
    ad.set_pid = test_pmt_ecm_set_pid;

    // Client subscribed to PMT (on PSI), video (on PES), and ECM (on PES).
    ad.pids[0].flags = PID_STATE_ACTIVE;
    ad.pids[0].pid = 116;
    ad.pids[0].fd = 43;
    ad.pids[0].sock = 40;
    ad.pids[0].filter = -1;
    ad.pids[0].sid.insert(1);
    ad.pids[1].flags = PID_STATE_ACTIVE;
    ad.pids[1].pid = 2920;
    ad.pids[1].fd = 12;
    ad.pids[1].sock = -1;
    ad.pids[1].filter = -1;
    ad.pids[1].sid.insert(1);
    ad.pids[2].flags = PID_STATE_ACTIVE;
    ad.pids[2].pid = 123;
    ad.pids[2].fd = 12;
    ad.pids[2].sock = -1;
    ad.pids[2].filter = -1;
    ad.pids[2].sid.insert(1);
    ad.active_pids = 3;

    int fid = add_filter(ad.id, 116, reinterpret_cast<void *>(process_pmt),
                         nullptr, FILTER_CRC);
    ASSERT(fid >= 0, "add_filter should succeed");

    // Simulate a revived cached PMT (same version, ecm_stale == true).
    int pmt_id = pmt_add(ad.id, 4916, 116);
    ASSERT(pmt_id >= 0, "pmt_add should succeed");
    SPMT *pmt = get_pmt(pmt_id);
    pmt->version = 15;
    pmt->state = PMT_CACHED;
    pmt->ecm_stale = true;
    set_filter_opaque(fid, pmt);

    uint8_t sec[128];
    int types[] = {27};
    int spids[] = {2920};
    int len = build_pmt(sec, 4916, 15, 2920, 0x0650, 123, types, spids, 1);

    pmt_ecm_del_calls = 0;
    pmt_ecm_set_calls = 0;
    pmt_ecm_last_pid = -1;
    ASSERT(process_pmt(fid, sec, len, pmt) == 0,
           "process_pmt should succeed for revived cached PMT");
    ASSERT(pmt_ecm_del_calls == 1 && pmt_ecm_set_calls == 1 &&
               pmt_ecm_last_pid == 123,
           "process_pmt must migrate active PES ECM pid immediately");
    SPid *ecm = find_pid(ad.id, 123);
    SPid *vid = find_pid(ad.id, 2920);
    ASSERT(ecm && ecm->fd == 44 && ecm->sock == 9,
           "ECM pid should now be on PSI filter");
    ASSERT(vid && vid->fd == 12 && vid->sock == -1,
           "video pid must remain untouched on PES demux");

    // Stranded PMT/filter pid on PES demux also migrates (even without CAIDs).
    SPid *pmt_p = find_pid(ad.id, 116);
    ASSERT(pmt_p != nullptr, "PMT pid should exist");
    pmt_p->fd = 12;
    pmt_p->sock = -1;
    pmt_p->filter = fid;
    int fta_len = build_pmt(sec, 4916, 16, 2920, 0, 0, types, spids, 1);
    pmt_ecm_del_calls = 0;
    pmt_ecm_set_calls = 0;
    pmt_ecm_last_pid = -1;
    ASSERT(process_pmt(fid, sec, fta_len, pmt) == 0,
           "process_pmt should succeed for FTA PMT");
    ASSERT(pmt_ecm_del_calls == 1 && pmt_ecm_set_calls == 1 &&
               pmt_ecm_last_pid == 116,
           "process_pmt must migrate stranded PES PMT/filter pid");
    pmt_p = find_pid(ad.id, 116);
    vid = find_pid(ad.id, 2920);
    ASSERT(pmt_p && pmt_p->fd == 44 && pmt_p->sock == 9,
           "PMT pid should now be on PSI filter");
    ASSERT(vid && vid->fd == 12 && vid->sock == -1,
           "video pid must remain untouched on PES demux");

    opts.use_demux_device = saved_demux;
    filters.destroy_all();
    pmts.destroy_all();
    for (auto &slot : a)
        slot = nullptr;
    return 0;
}

int main() {
    opts.log = 255;
    opts.debug = 255;
    strcpy(thread_info[thread_index].thread_name, "test_pmt");
    TEST_FUNC(test_descriptor_equality(),
              "testing descriptor equality operator");
    TEST_FUNC(test_descriptor_caid_capid_getters(),
              "testing descriptor getters");
    TEST_FUNC(test_wait_pusi(), "testing decrypt");
    TEST_FUNC(test_decrypt(), "testing decrypt");
    TEST_FUNC(test_assemble_packet(),
              "testing assemble_packet without adaptation");
    TEST_FUNC(test_assemble_packet_adaptation(),
              "testing assemble_packet with adaptation");
    TEST_FUNC(test_assemble_multi_packet(),
              "testing assemble_packet with multiple packets");
    TEST_FUNC(test_emulate_add_all_pids(),
              "testing test_emulate_add_all_pids failed")
    TEST_FUNC(test_emulate_add_emm_pids(),
              "testing the CAT EMM pids for pids=all emulation")
    TEST_FUNC(test_emm_pids_new_tsid(), "testing EMM pids on a new TSID")
    TEST_FUNC(test_emm_pid_full_table(),
              "testing an EMM pid swap in a full pid table")
    TEST_FUNC(test_emm_pid_explicit_request(),
              "testing an addpids= next to pids=all emulation")
    TEST_FUNC(test_emm_update_during_other_pass(),
              "testing a CAT during another thread's update_pids()")
    TEST_FUNC(test_cat_sections_in_packets(),
              "testing CAT sections packed into TS packets")
    TEST_FUNC(test_parse_cat(), "testing the CAT descriptor parser")
    TEST_FUNC(test_process_cat_store(),
              "testing that the CAT filter keeps the CAT for the CAs")
    TEST_FUNC(test_cat_sections(), "testing the CAT section assembly")
    TEST_FUNC(test_cat_filter_on_demand(), "testing the on-demand CAT filter")
    TEST_FUNC(test_pat_drop_releases_ca(),
              "testing that PMTs missing from the PAT release their CA slot")
    TEST_FUNC(test_current_and_next_psi(), "testing current and next PAT/PMT")
    TEST_FUNC(test_revived_cached_pmt_gets_its_filter(),
              "testing that a revived cached PMT is given its new filter")
    TEST_FUNC(test_pmt_starts_only_with_pmt_pid(),
              "testing that the subscribed PMT pid selects the PMT")
    TEST_FUNC(test_retune_handover_same_loop(),
              "testing the single-pass retune handover with CA ordering")
    TEST_FUNC(test_single_slot_retune_releases_first(),
              "testing single-slot release before acquire on retune")
    TEST_FUNC(test_scan_pmt_only_starts_nothing(),
              "testing PMT-only scan subscriptions start nothing")
    TEST_FUNC(test_active_pmt_list_capped_at_max(),
              "testing the active PMT list refuses to overflow")
    TEST_FUNC(test_sticky_claims_without_parse(),
              "testing later order never steals from earlier holder")
    TEST_FUNC(test_earlier_newcomer_steals_by_order(),
              "testing earlier order steals from later holder")
    TEST_FUNC(test_steal_splits_partial_overlap(),
              "testing steal splits partial overlap, both run")
    TEST_FUNC(test_pid_order_reset_on_remove(),
              "testing SPid order assignment and reset")
    TEST_FUNC(test_d8_shared_pid(), "testing D8 shared pid dedupe and split")
    TEST_FUNC(test_shared_pid_split(),
              "testing same-pid different sets split streams")
    TEST_FUNC(test_30w_shared_pmt_pid(),
              "testing 30W pid 817 multi-service election")
    TEST_FUNC(test_30w_ecm_pid_selects_service(),
              "testing #1515 requested ECM selects the service")
    TEST_FUNC(test_30w_ecm_pid_dynamic_handover(),
              "testing #1515 ECM add and remove hands over")
    TEST_FUNC(test_new_ecm_ignored_until_active(),
              "testing NEW pid counts in neither path")
    TEST_FUNC(test_order_beats_requested_ecm(),
              "testing order outranks a requested ECM")
    TEST_FUNC(test_completeness_beats_requested_ecm(),
              "testing completeness outranks a requested ECM")
    TEST_FUNC(test_30w_replay_issue_logs(),
              "testing #1515 replay of the four issue logs")
    TEST_FUNC(test_1129_bein_shared_es(),
              "testing #1129 beIN shared streams elect subscribed pid")
    TEST_FUNC(test_19e_11493h_zap_flows(),
              "testing 19E 11493H replace-zap and add/del flows")
    TEST_FUNC(test_19e_11582h_group_and_disjoint(),
              "testing 19E 11582H identical pair, group and disjoint")
    TEST_FUNC(test_19e_11914h_ca_send_close(),
              "testing 19E 11914H CA send on zap and close on teardown")
    TEST_FUNC(test_ci_adapter_pmt_starts(),
              "testing that the CI adapter PMT starts")
    TEST_FUNC(test_1129_stingray_shared_vpid(),
              "testing #1129 Stingray shared VPID follows subscription")
    TEST_FUNC(test_held_pids_without_client_stop_pmt(),
              "testing stop when pids are held without a client")
    TEST_FUNC(test_cw_keyed_by_pmt(), "testing direct CW to PMT mapping")
    TEST_FUNC(test_send_cw_skips_in_use_slot(),
              "testing send_cw skips the in-use CW slot")
    TEST_FUNC(test_pids_all_expands_pmt_pids(),
              "testing pids=all PMT pid expansion")
    TEST_FUNC(test_multi_service_pid_parses_per_sid(),
              "testing per-sid PMT objects on a shared PMT pid")
    TEST_FUNC(test_late_parse_handover(),
              "testing handover when the earlier PMT parses late")
    TEST_FUNC(test_running_pmt_pid_deleted_on_unsubscribe(),
              "testing demux release on last PMT pid unsubscribe")
    TEST_FUNC(test_pmt_pid_remove_readd_no_churn(),
              "testing no churn on PMT pid remove and re-add")
    TEST_FUNC(test_pmt_pid_delete_hands_over(),
              "testing handover when the PMT pid is deleted")
    TEST_FUNC(test_update_pids_tail_elects(),
              "testing tail election with the CA send on the loop")
    TEST_FUNC(test_stream_pid_delete_stops_pmt(),
              "testing stop when the streams are deleted")
    TEST_FUNC(test_version_update_keeps_claims(),
              "testing claims survive a PMT version update")
    TEST_FUNC(test_pmt_cosmetic_update_keeps_running(),
              "testing cosmetic PMT update keeps running with a re-send")
    TEST_FUNC(test_pmt_update_longer_ca_private_data(),
              "testing a PMT update with longer CA private data");
    TEST_FUNC(test_pmt_add_caid_null_clears_reused_entry(),
              "testing a null CA update clears the reused entry");
    TEST_FUNC(test_pmt_content_update_delta(),
              "testing PMT content update keeps running with a re-send")
    TEST_FUNC(test_ca_update_flag_distinguishes_resend(),
              "testing the CA add call flags updates vs first adds")
    TEST_FUNC(test_handover_stops_stale_holder(),
              "testing handover stops holders that dropped the pid")
    TEST_FUNC(test_pmt_update_e2e_single_capmt_update(),
              "testing a version update sends one CAPMT UPDATE end to end")
    TEST_FUNC(test_resend_rejected_releases_ca(),
              "testing a rejected re-send releases the CA slot")
    TEST_FUNC(test_add_caid_rejects_negative_len(),
              "testing a short CA descriptor is skipped")
    TEST_FUNC(test_filter_add_del_mt(),
              "testing concurrent filter add and delete")
    TEST_FUNC(test_late_cw_counters(),
              "testing late CW undecrypted packet counters")
    TEST_FUNC(test_process_pmt_migrates_active_ecm_pid(),
              "testing process_pmt migrates active PES ECM pid to PSI")
    fflush(stdout);
    pmts.destroy_all();
    filters.destroy_all();
    return 0;
}
