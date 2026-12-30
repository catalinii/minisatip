#ifndef SATIPCLIENT_H
#define SATIPCLIENT_H

#include "adapter.h"

#ifndef DISABLE_SRT
#include <srt/srt.h>
#endif

#define SATIP_STR_LEN 5000
#define SATIP_MAX_STRENGTH 255
#define SATIP_MAX_QUALITY 15

#define SATIP_STATE_DISCONNECTED 0
#define SATIP_STATE_SETUP 1
#define SATIP_STATE_PLAY 2
#define SATIP_STATE_TEARDOWN 3
#define SATIP_STATE_INACTIVE 0

enum satipc_transport_type {
    SIP_TRANSPORT_UDP = 0,
    SIP_TRANSPORT_TCP = 1,
    SIP_TRANSPORT_SRT = 2
};

typedef struct struct_satipc {
    char enabled;
    SMutex mutex;
    int id;
    int lap, ldp;            // number of pids to add, number of pids to delete
    uint16_t apid[MAX_PIDS]; // pids to add
    uint16_t dpid[MAX_PIDS]; // pids to delete
    // satipc
    char sip[40];
    char source_ip[20]; // source ip address
    int sport;
    char session[18];
    int stream_id;
    int listen_udp;
    int rtcp, rtcp_sock, cseq;
    bool ignore_packets; // ignore packets coming from satip server while tuning
    int satip_fe;
    char last_cmd;
    satipc_transport_type transport_type;
    bool no_pids_all;
    char state;
    int64_t last_setup, last_connect, last_close, last_response_sent;
    uint8_t addpids, setup_pids;
    unsigned char *tcp_data;
    int tcp_size, tcp_pos, tcp_len;
    bool option_no_setup;
    uint32_t rcvp, repno, rtp_miss, rtp_ooo; // rtp statstics
    uint16_t rtp_seq;
    char static_config;
    int num_describe;
    int timeout_ms;
    // Bit Fields
    bool rtsp_socket_closed;    // is set when the adapter was closed
                                // unexpected and needs to be re-enabled
    bool keep_adapter_open;     // if set, the adapter will not be closed
                                // when the rtsp socket is being closed
    bool can_keep_adapter_open; // if set, the adapter is valid and
                                // can be restarted
    bool restart_when_tune;
    bool restart_needed;
    bool restart_pending;      // the poller closes the RTSP socket and
                               // opens the next one (restart_when_tune)
    int64_t restart_time;      // when the restart was asked for
    int pending_reconnects;    // consecutive #1634 reconnect attempts
    int64_t last_setup_reject; // tick of the last retryable SETUP reject
    bool expect_reply;

    bool want_commit;
    bool want_tune;
    bool force_pids;
    bool sent_transport;
#ifndef DISABLE_SRT
    SRTSOCKET srt_sock = SRT_INVALID_SOCK;
    int udp_sock = -1; // UDP socket for SRT
    std::string
        srt_streamid; // random SRT stream ID for caller/listener correlation
    // Set while a timeout owns the SRT restart; serializes restarts.
    bool srt_restart_claimed;
#endif
} satipc;

extern satipc *satip[];

#define MAX_SATIP_XML 20
typedef struct satip_xml_data {
    char url[100];
    char host[64];
    int port;
    char xml[4000];
    size_t xml_len;
    bool failed;
    int tuners[MAX_DVBAPI_SYSTEMS];
} Ssatip_xml_data;

void find_satip_adapter();
int satip_getxml(void *);
char *init_satip_pointer(size_t len);
int satipc_timeout(sockets *s);
void get_s2_url(adapter *ad, char *url, int url_len);
// Timeout-race helpers (defined in satipc.cpp, unit-tested).
void satipc_drop_rtsp_socket(adapter *ad, satipc *sip, int id, int fe, int dvr);
#ifndef DISABLE_SRT
void satipc_abort_srt(adapter *ad, satipc *sip, SRTSOCKET fresh);
#endif
#endif
