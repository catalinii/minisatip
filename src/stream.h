#ifndef STREAM_H
#define STREAM_H

#include "dvb.h"
#include "socketworks.h"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <sys/socket.h>

// MAX_STREAMS, DDCI_SID should fit in adapter->sid
#define MAX_STREAMS 256
// STREAMS reserved by another modules
#define DDCI_SID (MAX_STREAMS + 1)

#define VALID_SID(i) (i >= 0 && i < MAX_STREAMS)

#define DVB_FRAME 188
#define MAX_UDP_PACKET_SIZE 1316

#define STREAM_HTTP 1
#define STREAM_RTSP_UDP 2
#define STREAM_RTSP_TCP 3
#define STREAM_RTSP_SRT 4

#define UDP_MAX_PACK 7   // maximum udp rtp packets to buffer
#define TCP_MAX_PACK 42  // maximum tcp packets for a RTP header
#define TCP_MAX_IOV 1008 // TCP_MAX_PACK * X < 1024

typedef struct struct_streams {
    std::atomic<bool> enabled{false};
    std::atomic<bool> allocated{false};
    SMutex mutex;
    int sid; // socket - <0 for invalid/not used, 0 for end of the list
    int id;  // stream index in streams_pool[], set by obtain()
    // process_dmx() reads it without the stream lock
    std::atomic<int> adapter;
    USockAddr sa; // remote address - set on accept or recvfrom on udp sockets
    int sock;     // remote tcp socket (http, rtsp)
    int rsock; // return socket handle, for rtsp over tcp, rtsp over udp or http
    int rsock_id;
    int rtcp, rtcp_sock, st_sock;
    int srt_sock;             // SRT socket for SRT transport
    std::string srt_streamid; // SRT stream ID for caller/listener correlation
    int type;
    int len;
    std::atomic<uint16_t> seq; // rtp seq id, read_rtsp() reads it unlocked
    int ssrc;                  // rtp seq id
    int64_t wtime;
    std::atomic<int64_t> rtime; // stream timeout, read_rtsp() sets it unlocked
    int64_t rtcp_wtime;
    int64_t last_init_hw;
    int do_play;
    int start_streaming;
    transponder tp;
    uint32_t sp, sb;
    int timeout;
    char useragent[40];
    // Pending RTSP error body ("Out-of-Range: ..."/"No-More: ...").
    std::string rtsp_error;
} streams;

#ifdef DISABLE_SRT
#define SRT_INVALID_SOCK -1
#endif

#define TYPE_MCAST 1
#define TYPE_UNICAST 2

typedef struct struct_rtp_prop {
    int type;
    int port;
    char dest[64];
    int ttl;
} rtp_prop;

streams *get_stream(int i);

char *describe_streams(sockets *s, std::string_view req, char *sbuf, int size);
streams *setup_stream(std::string_view str, sockets *s);
int start_play(streams *sid, sockets *s);
int decode_transport(sockets *s, std::string_view arg, char *default_rtp,
                     int start_rtp);
int streams_add();
int streams_full();
int read_dmx(sockets *s);
int stream_timeout(sockets *s);
int close_streams_for_adapter(int ad, int except);
int close_stream(int i);
void dump_streams();
streams *get_sid1(int sid, const char *file, int line);
int get_session_id(int i);
void set_session_id(int i, int id);
int fix_master_sid(int a_id);
int rtcp_confirm(sockets *s);
char *get_stream_rhost(int s_id, char *dest, int ld);
int get_stream_rport(int s_id);
std::string get_stream_pids(int id, const streams &stream);
int get_streams_for_adapter(int aid);
int find_session_id(int id);
int calculate_bw(sockets *s);

#ifndef DISABLE_SRT
#include "srt.h"
#endif

#define get_sid(a) get_sid1(a, __FILE__, __LINE__)

constexpr size_t STREAMS_BUCKETS =
    (MAX_STREAMS + kSegmentBucketSize - 1) / kSegmentBucketSize;
extern SegmentedPool<streams *, STREAMS_BUCKETS> streams_pool;

static inline streams *get_sid_nw(int i) {
    if (i < 0 || i >= MAX_STREAMS)
        return NULL;
    streams *sid = streams_pool[static_cast<size_t>(i)];
    return (sid && sid->enabled) ? sid : NULL;
}

struct BandwidthRates {
    std::atomic<std::int64_t> bw{}, dmx{};
};

struct Counter : BandwidthRates {
    std::atomic<std::int64_t> tbw{}, ns_read{}, tt{}, buffered{}, dropped{};
    std::atomic<std::uint32_t> reads{}, writes{}, fwrites{};
};

struct BandwidthSampler {
    struct Values {
        std::atomic<std::int64_t> sent_bytes{}, dmx_bytes{}, total_bytes{};
        std::atomic<std::int64_t> buffered_bytes{}, dropped_bytes{},
            read_time_us{};
        std::atomic<std::uint32_t> reads{}, writes{}, failed_writes{};
    };

    Values live{};
    void sample(std::int64_t now);
    nlohmann::json json_sample() const;

  private:
    std::int64_t last_update{};
    mutable std::mutex sample_mutex;
    Counter published{};
};

extern BandwidthSampler bandwidth_counters;

#endif
