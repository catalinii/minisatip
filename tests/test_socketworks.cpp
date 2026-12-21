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
#include "ddci.h"
#include "dvb.h"
#include "minisatip.h"
#include "socketworks.h"
#include "utils.h"
#include "utils/testing.h"
#include <arpa/inet.h>
#include <ctype.h>
#ifdef SO_BINDTODEVICE
#include <dlfcn.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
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
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <thread>

#define DEFAULT_LOG LOG_DVBCA

int read_fd, id;
int test_socket_enque_highprio() {
    sockets *ss = sockets_pool[static_cast<size_t>(id)];
    struct iovec iov[2];
    iov[0].iov_base = (void *)"test1";
    iov[0].iov_len = 5;
    iov[1].iov_base = (void *)"test2";
    iov[1].iov_len = 5;
    socket_enque_highprio(ss, iov, 2);
    iov[0].iov_base = (void *)"test3";
    socket_enque_highprio(ss, iov, 1);
    if (strncmp((char *)ss->prio_data, "test1test2test3", ss->prio_data_len))
        LOG_AND_RETURN(1, "expected != the actual result: %s len %zu",
                       ss->prio_data, ss->prio_data_len);
    free(ss->prio_data);
    ss->prio_data_len = 0;
    ss->prio_data = NULL;
    return 0;
}

// A reply with a file body exceeds any small fixed queue
int test_socket_enque_highprio_large() {
    sockets *ss = sockets_pool[static_cast<size_t>(id)];
    std::vector<char> body(30000, 'x');
    struct iovec iov[2];
    iov[0].iov_base = (void *)"head";
    iov[0].iov_len = 4;
    iov[1].iov_base = body.data();
    iov[1].iov_len = body.size();
    ASSERT_EQUAL(socket_enque_highprio(ss, iov, 2), 0, "large reply queued");
    ASSERT_EQUAL(ss->prio_data_len, 30004, "whole reply queued");
    ASSERT(ss->prio_data[29999] == 'x' && ss->prio_data[30003] == 'x',
           "reply copied completely");
    std::vector<char> huge(1024 * 1024, 'y');
    iov[0].iov_base = huge.data();
    iov[0].iov_len = huge.size();
    ASSERT_EQUAL(socket_enque_highprio(ss, iov, 1), -1, "queue is capped");
    ASSERT_EQUAL(ss->prio_data_len, 30004, "capped reply is dropped");
    free(ss->prio_data);
    ss->prio_data_len = 0;
    ss->prio_data = NULL;
    return 0;
}

int test_socket_writev_flush_enqued() {
    struct iovec iov[2];
    char buf[100];
    uint8_t start_rtsp_frame[] = {0x24, 0x0, 1, 2, 0x80, 0x21};
    int rv;
    memset(buf, 0, sizeof(buf));
    memset(&iov, 0, sizeof(iov));
    sockets *ss = sockets_pool[static_cast<size_t>(id)];
    create_fifo(&ss->fifo, 100);

    // flush enqued data (everything after 0x24 is not written)
    ss->fifo.write_index = 1;
    ss->fifo.read_index = 0; // trigger buffering
    char *data = (char *)ss->fifo.data;
    data[0] = '0';
    sockets_write(id, (void *)"1", 1);
    sockets_write(id, start_rtsp_frame, sizeof(start_rtsp_frame));
    sockets_write(id, buf, sizeof(buf) / 2);
    ss->flush_enqued_data = 1;
    sockets_write(id, (void *)"2", 1);
    flush_socket(ss);
    if (3 != (rv = static_cast<int>(read(read_fd, buf, sizeof(buf)))))
        LOG_AND_RETURN(2, "read unexpected number of bytes %d", rv);
    if (strncmp(buf, "012", 3))
        LOG_AND_RETURN(2, "unexpected result: 012 != %s", buf);

    free_fifo(&ss->fifo);
    return 0;
}

int find_next_rtsp_header(SFIFO *fifo);

// Less than one header in the FIFO must not wrap the search window
int test_find_rtsp_header_short_fifo() {
    SFIFO fifo{};
    uint8_t frame[] = {0x24, 0x0, 1, 2, 0x80, 0x21, 0, 0};
    ASSERT_EQUAL(find_next_rtsp_header(&fifo), -1, "unallocated FIFO");
    create_fifo(&fifo, 100);
    fifo_push(&fifo, frame, 4);
    ASSERT_EQUAL(find_next_rtsp_header(&fifo), -1, "header cut short");
    fifo_push(&fifo, frame + 4, 4);
    ASSERT_EQUAL(find_next_rtsp_header(&fifo), 0, "complete header found");
    free_fifo(&fifo);
    return 0;
}

uint8_t test_buf[1000];
int buf_pos;
int to_write;

// simulates a write to the buffer
// assumes all data to write is less than the buffer size
ssize_t writev_test(int, const struct iovec *iov, int iiov) {
    int i;
    int left = to_write;
    int old_pos = buf_pos;
    for (i = 0; i < iiov; i++) {
        int w = static_cast<int>(
            std::min(static_cast<size_t>(left), iov[i].iov_len));
        memcpy(test_buf + buf_pos, iov[i].iov_base, static_cast<size_t>(w));
        left -= w;
        buf_pos += w;
    }
    return buf_pos - old_pos;
}

int test_socket_buffering() {
    struct iovec iov[3];
    char buf[255];
    uint8_t start_rtsp_frame[] = {0x24, 0x0, 1, 2, 0x80, 0x21};
    int i;
    // account for 9 missing bytes at offset 50 (prio data + start_rtsp_frame)
    for (size_t j = 0; j < sizeof(buf); j++)
        if (j < 50)
            buf[j] = static_cast<char>(j);
        else
            buf[j] = static_cast<char>(j + 9);

    memset(&iov, 0, sizeof(iov));
    sockets *ss = sockets_pool[static_cast<size_t>(id)];
    create_fifo(&ss->fifo, 100);
    ss->fifo.write_index = 50;
    ss->fifo.read_index = 50;
    _writev = writev_test;
    // test writing flushing multiple packets at once
    to_write = 1;
    for (i = 0; i < 10; i++) {
        if (i == 5)
            sockets_write(id, start_rtsp_frame, sizeof(start_rtsp_frame));
        sockets_write(id, buf + i * 10, 10);
    }

    ASSERT_EQUAL(ss->overflow, 10, "Expected overflow");
    // prio data
    iov[0].iov_base = (void *)"XYZ";
    iov[0].iov_len = 3;
    sockets_writev_prio(id, iov, 1, 1);
    _hexdump("buffered data: ", ss->fifo.data, 100);
    // trigger partial write
    to_write = 47;
    flush_socket(ss);
    to_write = 5;
    flush_socket(ss);
    to_write = 5;
    flush_socket(ss);
    to_write = 50;
    flush_socket(ss);
    _hexdump("read data: ", test_buf, 95);

    for (i = 0; i < 90; i++) {
        char message[100];
        sprintf(message,
                "Invalid value found in the buffer at position %d: %02X", i,
                test_buf[i]);
        if (i < 50 || i > 58)
            ASSERT(test_buf[i] == i, message);
    }
    ASSERT(memcmp(test_buf + 50, start_rtsp_frame, sizeof(start_rtsp_frame)),
           "RTSP frame not found at expected position");

    // test copy_iovec_to_fifo
    iov[0].iov_base = buf;
    iov[0].iov_len = 10;
    iov[1].iov_base = buf + 10;
    iov[1].iov_len = 10;
    iov[2].iov_base = buf + 20;
    iov[2].iov_len = 10;
    ss->fifo.read_index = ss->fifo.write_index = 0;
    copy_iovec_to_fifo(&ss->fifo, 0, iov, 3);
    ASSERT(!memcmp(buf, ss->fifo.data, fifo_used(&ss->fifo)),
           "copy_iovec_to_fifo failed with 0 offset");
    ss->fifo.read_index = ss->fifo.write_index = 0;
    copy_iovec_to_fifo(&ss->fifo, 19, iov, 3);
    ASSERT(!memcmp(buf + 19, ss->fifo.data, fifo_used(&ss->fifo)),
           "copy_iovec_to_fifo failed with custom offset offset");

    free_fifo(&ss->fifo);

    return 0;
}

int test_bind_dev() {
    char ip[MAX_HOST], baseline[MAX_HOST];
    char *saved_bind = opts.bind;
    char *saved_http = opts.bind_http;
    char *saved_dev = opts.bind_dev;
    char *saved_disc = opts.disc_host;
    int saved_ipv4 = opts.use_ipv4_only;
    opts.bind = opts.bind_http = opts.bind_dev = NULL;
    opts.disc_host = (char *)"239.255.255.250";
    opts.use_ipv4_only = 1;

    ASSERT(get_dev_ip(NULL, ip, sizeof(ip)), "NULL dev must fail");
    ASSERT(get_dev_ip((char *)"", ip, sizeof(ip)), "empty dev must fail");
    ASSERT(get_dev_ip((char *)"lo", NULL, 10), "NULL buf must fail");
    ASSERT(get_dev_ip((char *)"lo", ip, 4), "short buf must fail");
    ASSERT(!validate_bind_dev((char *)"eth0"), "eth0 must validate");
    ASSERT(validate_bind_dev(NULL), "NULL must not validate");
    ASSERT(validate_bind_dev((char *)""), "empty must not validate");
    ASSERT(!validate_bind_dev((char *)"123456789012345"), "15 chars must pass");
    ASSERT(validate_bind_dev((char *)"1234567890123456"), "16 chars must fail");
    ASSERT(validate_bind_dev((char *)"a/b"), "slash must not validate");
    ASSERT(validate_bind_dev((char *)"a\nb"), "newline must not validate");

    char *dev = NULL;
    if (!get_dev_ip((char *)"lo", ip, sizeof(ip)))
        dev = (char *)"lo";
    else if (!get_dev_ip((char *)"lo0", ip, sizeof(ip)))
        dev = (char *)"lo0";
    if (!dev) {
        opts.bind = saved_bind;
        opts.bind_http = saved_http;
        opts.bind_dev = saved_dev;
        opts.disc_host = saved_disc;
        opts.use_ipv4_only = saved_ipv4;
        LOG("no loopback device, skipping bind-dev test");
        return 0;
    }

    safe_strncpy(baseline, getlocalip());

    opts.bind = (char *)"127.0.0.2";
    opts.bind_dev = dev;
    ASSERT(resolve_bind_opts(), "bind + bind-dev must conflict");
    opts.bind = NULL;
    opts.bind_http = (char *)"127.0.0.2";
    ASSERT(resolve_bind_opts(), "bind-http + bind-dev must conflict");
    opts.bind_http = NULL;
    opts.bind_dev = (char *)"no-such-dev-xyz";
    ASSERT(resolve_bind_opts(), "unknown dev must fail");

    opts.bind_dev = dev;
    ASSERT(!resolve_bind_opts(), "loopback dev must resolve");
    ASSERT(opts.bind && !strcmp(opts.bind, ip), "bind must hold dev IP");
    ASSERT(opts.bind_http && !strcmp(opts.bind_http, ip),
           "bind-http must hold dev IP");
    ASSERT(bind_dev_ip() && !strcmp(bind_dev_ip(), ip),
           "source IP must be dev IP");
    ASSERT(!strcmp(getlocalip(), baseline),
           "bind-dev must not affect getlocalip");
    ASSERT(!resolve_bind_opts(), "second resolve must be idempotent");
    ASSERT(opts.bind && !strcmp(opts.bind, ip), "bind must keep dev IP");

    opts.bind = (char *)"";
    opts.bind_http = (char *)"";
    opts.bind_dev = (char *)"";
    ASSERT(!resolve_bind_opts(), "empty strings must resolve");
    ASSERT(!opts.bind && !opts.bind_http && !opts.bind_dev && !bind_dev_ip(),
           "empty strings must normalize to NULL");
    opts.bind_dev = dev;
    ASSERT(!resolve_bind_opts(), "loopback dev must resolve again");

    int fd = tcp_listen(opts.bind, 0, 1);
    char tcp_host[100] = {0};
    const char *tcp_got =
        fd >= 0 ? get_sock_shost(fd, tcp_host, sizeof(tcp_host)) : NULL;
#ifdef SO_BINDTODEVICE
    int soft = -2, dev_ok = -1;
    if (fd >= 0) {
        int t = socket(AF_INET, SOCK_STREAM, 0);
        if (t >= 0) {
            soft = set_socket_bind_dev(t);
            close(t);
        }
        if (soft == 0)
            dev_ok = socket_bind_dev_ok(fd) ? 1 : 0;
    }
#endif
    int afd = tcp_listen(NULL, 0, 1);
    char any_host[100] = {0};
    const char *any_got =
        afd >= 0 ? get_sock_shost(afd, any_host, sizeof(any_host)) : NULL;
    int ufd = udp_bind(opts.bind, 0, 1);
    char udp_host[100] = {0};
    const char *udp_got =
        ufd >= 0 ? get_sock_shost(ufd, udp_host, sizeof(udp_host)) : NULL;
    int cfd = -1;
    char conn_host[100] = {0};
    if (fd >= 0) {
        int port = get_sock_sport(fd);
        if (port > 0)
            cfd = tcp_connect_src(ip, port, NULL, 1, bind_dev_ip());
        if (cfd >= 0)
            get_sock_shost(cfd, conn_host, sizeof(conn_host));
    }
    if (fd >= 0)
        close(fd);
    if (afd >= 0)
        close(afd);
    if (ufd >= 0)
        close(ufd);
    if (cfd >= 0)
        close(cfd);
    ASSERT(tcp_got && !strcmp(tcp_host, ip), "tcp_listen must bind dev IP");
    ASSERT(any_got && !strcmp(any_host, "0.0.0.0"),
           "NULL must bind ANY without substitution");
    ASSERT(udp_got && !strcmp(udp_host, ip), "udp_bind must bind dev IP");
    ASSERT(cfd >= 0, "connect with explicit source must succeed");
    ASSERT(!strcmp(conn_host, ip), "connect must source dev IP");
#ifdef SO_BINDTODEVICE
    ASSERT(soft == 0 || soft == 1, "valid dev must apply or degrade");
    if (soft == 0)
        ASSERT(dev_ok == 1, "device restriction not applied");
#endif

    int mfd = udp_bind(opts.disc_host, 0, 1);
    if (mfd >= 0)
        close(mfd);
    ASSERT(mfd >= 0, "multicast bind with dev IP must succeed");

    USockAddr usa;
    int usock = udp_bind_connect(ip, 0, (char *)"127.0.0.1", 9, &usa);
    char usrc[100] = {0};
    const char *usrc_got =
        usock >= 0 ? get_sock_shost(usock, usrc, sizeof(usrc)) : NULL;
    if (usock >= 0)
        close(usock);
    ASSERT(usrc_got && !strcmp(usrc, ip), "udp_bind_connect must bind src IP");

    opts.use_ipv4_only = 0;
    int v6fd = tcp_listen(NULL, 0, 0);
    int v6skip = -1;
    if (v6fd >= 0) {
        int v6port = get_sock_sport(v6fd);
        if (v6port > 0)
            v6skip = tcp_connect_src((char *)"::1", v6port, NULL, 1,
                                     (char *)"127.0.0.1");
    }
    opts.use_ipv4_only = 1;
    int v4fd = tcp_listen((char *)"127.0.0.1", 0, 1);
    int v4skip = -1, badsrc = -1;
    if (v4fd >= 0) {
        int v4port = get_sock_sport(v4fd);
        if (v4port > 0) {
            v4skip = tcp_connect_src((char *)"127.0.0.1", v4port, NULL, 1,
                                     (char *)"::1");
            badsrc = tcp_connect_src((char *)"127.0.0.1", v4port, NULL, 1,
                                     (char *)"no-such-src-xyz.invalid");
        }
    }
    if (v6fd >= 0)
        close(v6fd);
    if (v4fd >= 0)
        close(v4fd);
    if (v6skip >= 0)
        close(v6skip);
    if (v4skip >= 0)
        close(v4skip);
    if (v6fd >= 0) {
        ASSERT(v6skip >= 0, "IPv4 source on IPv6 dest must be skipped");
    } else {
        LOG("no IPv6 listener, skipping v6 family test");
    }
    ASSERT(v4skip >= 0, "IPv6 source on IPv4 dest must be skipped");
    ASSERT(badsrc < 0, "garbage source must fail");

    opts.bind = (char *)"127.0.0.2";
    opts.bind_http = NULL;
    opts.bind_dev = NULL;
    ASSERT(!resolve_bind_opts(), "bind alone must resolve");
    ASSERT(opts.bind_http && !strcmp(opts.bind_http, "127.0.0.2"),
           "bind-http must default to bind");
    ASSERT(!bind_dev_ip(), "no source IP without bind-dev");
    int efd = tcp_listen(opts.bind, 0, 1);
    char exp_host[100] = {0};
    const char *exp_got =
        efd >= 0 ? get_sock_shost(efd, exp_host, sizeof(exp_host)) : NULL;
    if (efd >= 0)
        close(efd);
    ASSERT(exp_got && !strcmp(exp_host, "127.0.0.2"),
           "bind must be used as-is");

    opts.bind = opts.bind_http = opts.bind_dev = NULL;
    ASSERT(!resolve_bind_opts(), "empty opts must resolve");
    ASSERT(!opts.bind && !opts.bind_http && !bind_dev_ip(),
           "empty opts must stay NULL");

    opts.bind = saved_bind;
    opts.bind_http = saved_http;
    opts.bind_dev = saved_dev;
    opts.disc_host = saved_disc;
    opts.use_ipv4_only = saved_ipv4;
    return 0;
}

// udp_bind_connect must skip a valid wrong-family source (ANY fallback)
// and fail a garbage one, like tcp_connect_src does.
int test_udp_bind_connect_src_family() {
    int saved_ipv4 = opts.use_ipv4_only;
    opts.use_ipv4_only = 0;
    int v6fd = tcp_listen(NULL, 0, 0);
    if (v6fd >= 0) {
        int v6port = get_sock_sport(v6fd);
        if (v6port > 0) {
            USockAddr usa;
            int fd = udp_bind_connect((char *)"127.0.0.1", 0, (char *)"::1",
                                      v6port, &usa);
            int family = -1;
            if (fd >= 0) {
                USockAddr local;
                socklen_t len = sizeof(local);
                if (getsockname(fd, &local.sa, &len) == 0)
                    family = local.sa.sa_family;
                close(fd);
            }
            ASSERT(family == AF_INET6,
                   "IPv4 source on IPv6 dest must be skipped");
        }
        close(v6fd);
    } else {
        LOG("no IPv6 listener, skipping v6 family test");
    }
    opts.use_ipv4_only = 1;

    USockAddr usa2;
    int bad = udp_bind_connect((char *)"no-such-src-xyz.invalid", 0,
                               (char *)"127.0.0.1", 9, &usa2);
    if (bad >= 0)
        close(bad);
    ASSERT(bad < 0, "garbage source must fail");

    opts.use_ipv4_only = saved_ipv4;
    return 0;
}

#ifdef SO_BINDTODEVICE
// Interposes libc getsockopt so socket_bind_dev_ok is testable without
// root: only SO_BINDTODEVICE queries are faked, the rest are forwarded.
static char mock_bind_dev[IFNAMSIZ];
static int mock_bind_dev_set = 0;
extern "C" int getsockopt(int sockfd, int level, int optname, void *optval,
                          socklen_t *optlen) {
    static int (*real_getsockopt)(int, int, int, void *, socklen_t *) = NULL;
    if (!real_getsockopt)
        real_getsockopt = (int (*)(int, int, int, void *, socklen_t *))dlsym(
            RTLD_NEXT, "getsockopt");
    if (level == SOL_SOCKET && optname == SO_BINDTODEVICE &&
        mock_bind_dev_set) {
        size_t n = strlen(mock_bind_dev) + 1;
        if (n > *optlen)
            n = *optlen;
        memcpy(optval, mock_bind_dev, n);
        return 0;
    }
    return real_getsockopt(sockfd, level, optname, optval, optlen);
}

// Locks in exact-match semantics: a bound device matches even with
// unrelated bytes past the NUL in the option buffer, others do not.
int test_socket_bind_dev_ok_compare() {
    char *saved = opts.bind_dev;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT(fd >= 0, "socket failed");
    static char devbuf[24];
    memset(devbuf, 0, sizeof(devbuf));
    strcpy(devbuf, "eth0");
    devbuf[5] = 'X';
    devbuf[6] = 'Y';
    snprintf(mock_bind_dev, sizeof(mock_bind_dev), "eth0");
    mock_bind_dev_set = 1;
    opts.bind_dev = devbuf;
    ASSERT(socket_bind_dev_ok(fd) == 1, "bound device must match exactly");
    snprintf(mock_bind_dev, sizeof(mock_bind_dev), "wlan9");
    ASSERT(socket_bind_dev_ok(fd) == 0, "other device must not match");
    mock_bind_dev_set = 0;
    opts.bind_dev = NULL;
    ASSERT(socket_bind_dev_ok(fd) == 1, "unset bind-dev must pass");
    opts.bind_dev = saved;
    close(fd);
    return 0;
}
#endif

extern std::atomic<int> run_loop;

static int eof_action_calls = 0;
static int eof_count_action(void *p) {
    (void)p;
    eof_action_calls++;
    return 0;
}

// EOF with production-like stale errno: read() returning 0 never
// touches errno, which often still holds EWOULDBLOCK at that point.
static int eof_stale_errno_read(int sock, void *buf, size_t len, void *ss,
                                int *rv) {
    (void)sock;
    (void)buf;
    (void)len;
    (void)ss;
    errno = EWOULDBLOCK;
    *rv = 0;
    return 0;
}

static void stop_loop_after(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    run_loop = 0;
}

// EOF on an HTTP socket must close it without dispatching the action.
int test_eof_does_not_dispatch_action() {
    // Last test: dismantles the shared pipe fixture from main().
    sockets_del(id);
    close(read_fd);
    eof_action_calls = 0;
    int sp[2];
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair failed");
    int eof_id =
        sockets_add(sp[0], NULL, -1, TYPE_HTTP, eof_count_action, NULL, NULL);
    ASSERT(eof_id >= 0, "sockets_add failed");
    get_sockets(eof_id)->read = eof_stale_errno_read;
    close(sp[1]); // peer gone, our end stays poll-readable
    run_loop = 1;
    std::thread stopper(stop_loop_after, 300);
    select_and_execute(NULL);
    stopper.join();
    run_loop = 1;
    ASSERT(eof_action_calls == 0, "action must not run on EOF");
    ASSERT(get_sockets(eof_id) == NULL, "EOF socket must be closed");
    return 0;
}

static int dtor_close_calls = 0;
static int dtor_close_cb(void *ss) {
    (void)ss;
    ++dtor_close_calls;
    return 0;
}

// The destructor skips close, closes the fd, frees buf/prio (LSan).
int test_sockets_destructor() {
    dtor_close_calls = 0;
    int p[2];
    ASSERT(pipe(p) == 0, "pipe failed");
    {
        sockets s = {};
        s.enabled = true;
        s.close = dtor_close_cb;
        s.sock = p[0];
        s.close_unix_socket = true;
        s.flags = 1;
        s.buf = static_cast<unsigned char *>(malloc(16));
        s.prio_data = static_cast<uint8_t *>(malloc(8));
    }
    ASSERT_EQUAL(dtor_close_calls, 0, "destructor must not run close");
    ASSERT(fcntl(p[0], F_GETFD) == -1, "destructor left the fd open");
    close(p[1]);
    return 0;
}

// A flush that finds its socket deleted since leaves the slot alone.
int test_flush_socket_deleted() {
    int sp[2];
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair failed");
    int sock_id = sockets_add(sp[0], NULL, -1, TYPE_TCP, NULL, NULL, NULL);
    ASSERT(sock_id >= 0, "sockets_add failed");
    sockets *ss = get_sockets(sock_id);
    ASSERT(ss, "get_sockets failed");
    ss->flush_enqued_data = 1; // sockets_del() leaves it set
    sockets_del(sock_id);
    ASSERT_EQUAL(ss->flush_enqued_data, 1, "flag cleared, no stale flush");
    ASSERT_EQUAL(flush_socket(ss), 0, "deleted socket not flushed");
    close(sp[1]);
    return 0;
}

// The memory of the BW log counts every FIFO, socket fifos included.
int test_fifo_memory_counted() {
    int sp[2];
    ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair failed");
    int sock_id = sockets_add(sp[0], NULL, -1, TYPE_TCP, NULL, NULL, NULL);
    ASSERT(sock_id >= 0, "sockets_add failed");
    sockets *ss = get_sockets(sock_id);
    ASSERT(ss, "get_sockets failed");
    uint64_t before = get_allocated_memory();
    SFIFO plain{};
    create_fifo(&plain, 100);
    ASSERT_EQUAL(get_allocated_memory() - before, uint64_t{100},
                 "a plain FIFO is not counted");
    free_fifo(&plain);
    ASSERT_EQUAL(get_allocated_memory(), before, "a freed FIFO still counts");

    int saved = opts.max_sbuf;
    opts.max_sbuf = 1;
    char data[16] = {};
    struct iovec iov{data, sizeof(data)};
    copy_iovec_to_fifo(&ss->fifo, 0, &iov, 1);
    copy_iovec_to_fifo(&ss->fifo, 0, &iov, 1);
    opts.max_sbuf = saved;
    ASSERT_EQUAL(get_allocated_memory() - before, uint64_t{1048576},
                 "the fifo is not counted once");
    sockets_del(sock_id);
    ASSERT_EQUAL(get_allocated_memory(), before, "a deleted fifo still counts");
    close(sp[1]);
    return 0;
}

int main() {
    opts.log = 1; // LOG_UTILS | LOG_SOCKET;
    strcpy(thread_info[thread_index].thread_name, "test_socketworks");
    _writev = writev;
    int fd[2];
    if (pipe(fd) == -1) {
        LOG("pipe failed errno %d: %s", errno, strerror(errno));
        return 1;
    }
    read_fd = fd[0];
    id = sockets_add(fd[1], NULL, -1, TYPE_UDP, NULL, NULL, NULL);
    TEST_FUNC(test_socket_enque_highprio(),
              "testing test_socket_enque_highprio");
    TEST_FUNC(test_socket_enque_highprio_large(),
              "testing a large high priority reply");
    TEST_FUNC(test_socket_writev_flush_enqued(),
              "testing socket_writev with flushing the queue");
    TEST_FUNC(test_find_rtsp_header_short_fifo(),
              "testing the RTSP header search on a short FIFO");
    TEST_FUNC(test_socket_buffering(), "testing socket buffering and flushing");
    TEST_FUNC(test_bind_dev(), "testing bind-dev handling");
    TEST_FUNC(test_udp_bind_connect_src_family(),
              "testing udp_bind_connect source family handling");
#ifdef SO_BINDTODEVICE
    TEST_FUNC(test_socket_bind_dev_ok_compare(),
              "testing bind-dev compare stops at NUL");
#endif
    TEST_FUNC(test_eof_does_not_dispatch_action(),
              "testing EOF closes the socket without dispatching action");
    TEST_FUNC(test_sockets_destructor(),
              "testing sockets destructor closes and frees");
    TEST_FUNC(test_flush_socket_deleted(),
              "testing flush of a socket deleted since");
    TEST_FUNC(test_fifo_memory_counted(),
              "testing the FIFO memory counts every FIFO");
    fflush(stdout);
    free_all_adapters();
    return 0;
}
