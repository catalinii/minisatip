#ifndef DISABLE_MEGASAT

#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "adapter.h"
#include "dvb.h"
#include "megasat.h"
#include "socketworks.h"
#include "stream.h"
#include "utils.h"

#define DEFAULT_LOG LOG_DVB
#define LPU_IOC_RESET 0x40044c3d
#define LPU_IOC_GET_CFG 0x80044c3c
#define LPU_IOC_SET_CFG 0x40044c3b
#define TB100_READ_CHUNK (188 * 1024)

int dvb_set_pid(adapter *a, int i_pid);
int dvb_del_filters(adapter *ad, int fd, int pid);
int dvb_commit(adapter *ad);
int dvb_tune(int aid, transponder *tp);
fe_delivery_system_t dvb_delsys(int aid, int fd, fe_delivery_system_t *sys);
std::string dvb_name(int aid, int fd);
int dvb_get_signal(adapter *ad);

struct megasat_priv {
    int first_packet_logged;
};

static megasat_priv *g_ms[MAX_ADAPTERS] = {};

static megasat_priv *get_ms(int aid) {
    return (aid >= 0 && aid < MAX_ADAPTERS) ? g_ms[aid] : nullptr;
}

int megasat_is_tb100(int pa) {
    char path[128], link[256];
    snprintf(path, sizeof(path), "/sys/class/dvb/dvb%d.frontend0/device/driver",
             pa);
    ssize_t len = readlink(path, link, sizeof(link) - 1);
    if (len > 0) {
        link[len] = '\0';
        if (strstr(link, "tb100") != NULL)
            return 1;
    }
    return 0;
}

static int megasat_hw_init(int fd) {
    uint32_t cfg = 0;
    ioctl(fd, LPU_IOC_RESET, 0);
    ioctl(fd, LPU_IOC_GET_CFG, &cfg);
    return ioctl(fd, LPU_IOC_SET_CFG, 0);
}

static int megasat_open_device(adapter *ad) {
    char buf[128], sec_path[128];
    snprintf(buf, sizeof(buf), "/dev/dvb/adapter%d/frontend%d", ad->pa, ad->fn);
    ad->fe = open(buf, O_RDWR | O_NONBLOCK);
    snprintf(sec_path, sizeof(sec_path), "/dev/dvb/adapter%d/sec0", ad->pa);
    int fd = open(sec_path, O_RDONLY | O_NONBLOCK);
    if (ad->fe < 0 || fd < 0) {
        if (ad->fe >= 0)
            close(ad->fe);
        if (fd >= 0)
            close(fd);
        ad->fe = ad->dvr = -1;
        return 1;
    }
    if (megasat_hw_init(fd) < 0) {
        LOG("Megasat TB100: LPU_IOC_SET_CFG failed on %s: %s", sec_path,
            strerror(errno));
        close(ad->fe);
        close(fd);
        ad->fe = ad->dvr = -1;
        return 1;
    }
    megasat_priv *priv = new megasat_priv();
    if (!priv) {
        close(ad->fe);
        close(fd);
        ad->fe = ad->dvr = -1;
        return 1;
    }
    priv->first_packet_logged = 0;
    ad->dvr = fd;
    g_ms[ad->id] = priv;
    ad->active_frontend = ad->fn;
    ad->type = ADAPTER_DVB;
    ad->dmx = -1;
    ad->active_demux_pids = 0;
    ad->demux_pes_pid = -1;
    ad->demux_pes_deferred = false;
    dvb_set_demux_source(ad);
    LOG("Megasat TB100: Direct LPU read active on adapter %d (%s)", ad->id,
        sec_path);
    return 0;
}

size_t megasat_clamp_read_len(size_t len) {
    return std::min(len - (len % 188), static_cast<size_t>(TB100_READ_CHUNK));
}

int megasat_dummy_read(int, void *, size_t, void *ss, int *rv) {
    if (ss)
        megasat_read_dmx((sockets *)ss);
    if (rv)
        *rv = 0;
    return 1;
}

int megasat_read_dmx(sockets *s) {
    adapter *ad = get_adapter(s->sid);
    megasat_priv *priv = ad ? get_ms(ad->id) : nullptr;
    if (!ad || !priv)
        return read_dmx(s);
    if (!ad->buf || ad->lbuf < 188)
        return 0;

    int max_read =
        static_cast<int>(megasat_clamp_read_len(static_cast<size_t>(ad->lbuf)));
    ssize_t n = read(s->sock, ad->buf, static_cast<size_t>(max_read));
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return 0;
        if (errno == EPIPE || errno == EIO) {
            LOG("Megasat TB100: LPU overflow on adapter %d (errno=%d), "
                "resetting...",
                ad->id, errno);
            megasat_hw_init(s->sock);
            return 0;
        }
        return 0;
    }
    n -= (n % 188);
    if (n < 188)
        return 0;

    if (!priv->first_packet_logged) {
        LOG("Megasat TB100: First direct read on adapter %d (bytes=%zd, "
            "sync=0x%02x)",
            ad->id, n, ad->buf[0]);
        priv->first_packet_logged = 1;
    }

    unsigned char *orig_s_buf = s->buf;
    int orig_s_lbuf = s->lbuf;
    s->buf = ad->buf;
    s->lbuf = (int)n;
    s->rlen = (int)n;
    read_dmx(s);
    s->buf = orig_s_buf;
    s->lbuf = orig_s_lbuf;
    s->rlen = 0;
    return 1;
}

void megasat_setup_dvr(adapter *ad) {
    if (!ad || ad->sock < 0 || !get_ms(ad->id))
        return;
    if (sockets *s = get_sockets(ad->sock)) {
        static unsigned char ms_dummy[16];
        s->action = (socket_action)megasat_read_dmx;
        set_socket_buffer(ad->sock, ms_dummy, 8);
        sockets_setread(ad->sock, (void *)megasat_dummy_read);
    }
}

int megasat_close(adapter *ad) {
    if (megasat_priv *priv = ad ? get_ms(ad->id) : nullptr) {
        delete priv;
        g_ms[ad->id] = nullptr;
    }
    return 0;
}

void find_megasat_adapter() {
    char buf[128];
    int na = a_count;
    for (int i = 0; i < MAX_ADAPTERS && na < MAX_ADAPTERS; i++) {
        sprintf(buf, "/dev/dvb/adapter%d/frontend%d", i, 0);
        if (access(buf, R_OK) != 0)
            continue;
        sprintf(buf, "/dev/dvb/adapter%d/sec%d", i, 0);
        if (access(buf, R_OK) != 0 || !megasat_is_tb100(i))
            continue;
        adapter *ad = get_or_alloc_adapter(na);
        ad->pa = i;
        ad->fn = 0;
        ad->dvb_frontends.push_back({0, {}});
        ad->open = megasat_open_device;
        ad->set_pid = dvb_set_pid;
        ad->del_filters = dvb_del_filters;
        ad->commit = dvb_commit;
        ad->tune = dvb_tune;
        ad->delsys = dvb_delsys;
        ad->name = dvb_name;
        ad->close = megasat_close;
        ad->get_signal = dvb_get_signal;
        ad->type = ADAPTER_DVB;
        na++;
        a_count = na;
    }
    for (; na < MAX_ADAPTERS; na++)
        if (adapter *ad = get_adapter_slot(na))
            ad->pa = ad->fn = -1;
}
#endif
