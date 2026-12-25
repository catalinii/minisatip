#ifndef HTTPC_H
#define HTTPC_H

#include "socketworks.h"
#include "utils.h"

#define MAX_HTTPC 100

struct struct_http_client;
typedef int (*http_client_action)(void *s, int len, void *opaque,
                                  struct struct_http_client *h);

typedef struct struct_http_client {
    std::atomic<bool> enabled{false};
    std::atomic<bool> allocated{false};
    SMutex mutex;
    bool eof;
    http_client_action action;
    void *opaque;
    char host[64];
    char req[200];
    int port;
    int id;
} Shttp_client;

constexpr size_t HTTPC_BUCKETS =
    (MAX_HTTPC + kSegmentBucketSize - 1) / kSegmentBucketSize;
extern SegmentedPool<Shttp_client *, HTTPC_BUCKETS, MAX_HTTPC> httpc;

static inline Shttp_client *get_httpc(int i) {
    if (i < 0 || i >= MAX_HTTPC)
        return NULL;
    Shttp_client *h = httpc[static_cast<size_t>(i)];
    return (h && h->enabled) ? h : NULL;
}

std::optional<std::string_view> http_response_body(std::string_view response,
                                                   bool eof);
int http_client(char *url, http_client_action callback, void *opaque);
int http_client_add();
int http_client_del(int i);
int http_client_close(sockets *s);
void http_client_read(sockets *s);

#endif
