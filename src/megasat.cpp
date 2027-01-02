#ifndef DISABLE_MEGASAT

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "adapter.h"
#include "dvb.h"
#include "megasat.h"
#include "socketworks.h"
#include "stream.h"
#include "utils.h"

#define DEFAULT_LOG LOG_DVB
constexpr unsigned long kLpuIocReset = _IOW('L', 0x3d, uint32_t);
constexpr unsigned long kLpuIocGetCfg = _IOR('L', 0x3c, uint32_t);
constexpr unsigned long kLpuIocSetCfg = _IOW('L', 0x3b, uint32_t);
constexpr size_t kTb100ReadChunk = DVB_FRAME * 1024;

int dvb_set_pid(adapter *a, int i_pid);
int dvb_del_filters(adapter *ad, int fd, int pid);
int dvb_commit(adapter *ad);
int dvb_tune(int aid, transponder *tp);
fe_delivery_system_t dvb_delsys(int aid, int fd, fe_delivery_system_t *sys);
std::string dvb_name(int aid, int fd);
int dvb_get_signal(adapter *ad);

namespace {

std::array<std::atomic<bool>, MAX_ADAPTERS> g_active{};
std::array<std::atomic<bool>, MAX_ADAPTERS> g_first_packet_logged{};

bool is_ms_active(int aid) {
    return aid >= 0 && aid < MAX_ADAPTERS &&
           g_active[static_cast<size_t>(aid)].load(std::memory_order_acquire);
}

int megasat_hw_init(int fd) {
    uint32_t cfg = 0;
    ioctl(fd, kLpuIocReset, 0);
    ioctl(fd, kLpuIocGetCfg, &cfg);
    return ioctl(fd, kLpuIocSetCfg, 0);
}

int megasat_open_device(adapter *ad) {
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
    auto idx = static_cast<size_t>(ad->id);
    g_first_packet_logged[idx].store(false, std::memory_order_relaxed);
    g_active[idx].store(true, std::memory_order_release);
    ad->dvr = fd;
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
} // namespace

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

size_t megasat_clamp_read_len(size_t len) {
    return std::min(len - (len % DVB_FRAME), kTb100ReadChunk);
}

int megasat_dummy_read(int, void *, size_t, void *ss, int *rv) {
    if (ss)
        megasat_read_dmx(static_cast<sockets *>(ss));
    if (rv)
        *rv = 0;
    return 1;
}

int megasat_read_dmx(sockets *s) {
    adapter *ad = get_adapter(s->sid);
    if (!ad || !is_ms_active(ad->id))
        return read_dmx(s);
    if (!ad->buf || ad->lbuf < DVB_FRAME)
        return 0;

    size_t max_read = megasat_clamp_read_len(static_cast<size_t>(ad->lbuf));
    ssize_t n = read(s->sock, ad->buf, max_read);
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
    n -= (n % DVB_FRAME);
    if (n < DVB_FRAME)
        return 0;
    auto idx = static_cast<size_t>(ad->id);
    if (!g_first_packet_logged[idx].exchange(true, std::memory_order_relaxed))
        LOG("Megasat TB100: First direct read on adapter %d (bytes=%zd, "
            "sync=0x%02x)",
            ad->id, n, ad->buf[0]);
    unsigned char *orig_s_buf = s->buf;
    int orig_s_lbuf = s->lbuf;
    s->buf = ad->buf;
    s->lbuf = static_cast<int>(n);
    s->rlen = static_cast<int>(n);
    read_dmx(s);
    s->buf = orig_s_buf;
    s->lbuf = orig_s_lbuf;
    s->rlen = 0;
    return 1;
}

void megasat_setup_dvr(adapter *ad) {
    if (!ad || ad->sock < 0 || !is_ms_active(ad->id))
        return;
    if (sockets *s = get_sockets(ad->sock)) {
        static unsigned char ms_dummy[16];
        s->action = reinterpret_cast<socket_action>(megasat_read_dmx);
        set_socket_buffer(ad->sock, ms_dummy, 8);
        sockets_setread(ad->sock, reinterpret_cast<void *>(megasat_dummy_read));
    }
}

int megasat_close(adapter *ad) {
    if (ad && ad->id >= 0 && ad->id < MAX_ADAPTERS)
        g_active[static_cast<size_t>(ad->id)].store(false,
                                                    std::memory_order_release);
    return 0;
}

void find_megasat_adapter() {
    char buf[128];
    int na = a_count;
    for (int i = 0; i < MAX_ADAPTERS && na < MAX_ADAPTERS; i++) {
        snprintf(buf, sizeof(buf), "/dev/dvb/adapter%d/frontend%d", i, 0);
        if (access(buf, R_OK) != 0)
            continue;
        snprintf(buf, sizeof(buf), "/dev/dvb/adapter%d/sec%d", i, 0);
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
