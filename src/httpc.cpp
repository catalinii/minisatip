/*
 * Copyright (C) 2014-2022 Catalin Toda <catalinii@yahoo.com> et al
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
#include "httpc.h"
#include "utils/content_length.h"
#include "utils/logging/logging.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_LOG LOG_HTTP

SegmentedPool<Shttp_client *, HTTPC_BUCKETS, MAX_HTTPC> httpc;

int http_client_add() {

    Shttp_client *h = httpc.obtain();
    if (!h) {
        LOG_AND_RETURN(-1, "Could not add new http client");
    }
    int i = h->id;
    std::lock_guard<SMutex> lock(h->mutex);
    h->action = nullptr;
    h->opaque = nullptr;
    h->eof = false;
    memset(h->host, 0, sizeof(h->host));
    memset(h->req, 0, sizeof(h->req));
    h->port = 0;
    h->enabled = 1;
    LOG("returning new http client %d", i);

    return i;
}

int http_client_del(int i) {
    Shttp_client *h = get_httpc(i);
    if (!h)
        return 0;

    std::lock_guard<SMutex> lock(h->mutex);
    if (!h->enabled)
        return 0;
    h->enabled = 0;
    h->allocated = false;
    LOGM("Stopping http client %d", i);
    return 0;
}

// HTTP/1.0 permits a response delimited by EOF. A timeout is not EOF.
static int http_client_receive(int fd, void *buf, size_t len, void *opaque,
                               int *received) {
    *received = static_cast<int>(read(fd, buf, len));
    if (*received == 0 && len > 0) {
        auto *s = static_cast<sockets *>(opaque);
        if (auto *h = get_httpc(s->sid))
            h->eof = true;
    }
    return *received > 0;
}

std::optional<std::string_view> http_response_body(std::string_view response,
                                                   bool eof) {
    using namespace std::string_view_literals;
    const auto end = response.find("\r\n\r\n");
    if (end == std::string_view::npos)
        return std::nullopt;
    const auto header = response.substr(0, end);
    const auto status = header.substr(0, header.find("\r\n"));
    if (!(status.starts_with("HTTP/1.0 ") || status.starts_with("HTTP/1.1 ")) ||
        !(status.substr(9) == "200" || status.substr(9).starts_with("200 ")))
        return std::nullopt;

    // This client requests HTTP/1.0 and has no transfer coding decoder.
    for (auto part : header | std::views::split("\r\n"sv) | std::views::drop(1))
        if (starts_with_case_insensitive(std::string_view(part),
                                         "Transfer-Encoding:"))
            return std::nullopt;

    const auto body = response.substr(end + 4);
    const auto length =
        content_length(header, eof ? body.size() : std::string_view::npos);
    if (!length || *length != body.size())
        return std::nullopt;
    return body;
}

int http_client_close(sockets *s) {
    Shttp_client *h = get_httpc(s->sid);
    if (!h) {
        LOG("HTTP Client record not found for sockets id %d, http client "
            "id %d",
            s->id, s->sid);
        return 1;
    }
    if (h->action)
        h->action(NULL, 0, h->opaque, h);

    http_client_del(h->id);
    return 1;
}

void http_client_read(sockets *s) {
    Shttp_client *h = get_httpc(s->sid);
    if (!h) {
        LOG("HTTP Client record not found for sockets id %d, http client "
            "id %d",
            s->id, s->sid);
        return;
    }
    if (!s->rlen && h->req[0]) {
        char headers[500];
        sprintf(headers, "GET %s HTTP/1.0\r\n\r\n", (char *)h->req);
        LOGM("%s: sending to %d: %s", __FUNCTION__, s->sock, (char *)h->req);
        sockets_write(s->id, headers, strlen(headers));
        h->req[0] = 0;
        return;
    }
    if (h->action)
        h->action(s->buf, s->rlen, h->opaque, h);
    s->rlen = 0;
    return;
}

int http_client(char *url, http_client_action callback, void *opaque) {
    Shttp_client *h;
    int id;
    char *req;
    char *sep;
    int http_client_sock, sock;

    if (strncmp("http", url, 4))
        LOG_AND_RETURN(0, "Only http support for %s", url);

    id = http_client_add();
    h = get_httpc(id);
    if (!h)
        LOG_AND_RETURN(1, "Could not add http client");
    safe_strncpy(h->host, url + 7);
    h->port = 80;
    sep = strchr(h->host, ':');
    if (sep) {
        h->port = parse_int(sep + 1, 80);
    }
    if (!sep)
        sep = strchr(h->host, '/');
    if (!sep)
        sep = url + strlen(h->host);
    sep[0] = 0;

    req = strchr(url + 7, '/');
    if (!req)
        req = (char *)"/";

    sock = tcp_connect_src(h->host, h->port, NULL, 0, bind_dev_ip());
    if (sock < 0) {
        LOG("%s: connect to %s:%d failed", __FUNCTION__, h->host, h->port);
        http_client_del(id);
        return 1;
    }
    h->opaque = opaque;
    h->action = callback;
    safe_strncpy(h->req, req);
    http_client_sock = sockets_add(sock, nullptr, id, TYPE_TCP | TYPE_CONNECT,
                                   (socket_action)(void *)http_client_read,
                                   (socket_action)http_client_close, nullptr);
    if (http_client_sock < 0) {
        close(sock);
        http_client_del(id);
        LOG_AND_RETURN(1, "%s: sockets_add failed", __FUNCTION__);
    }
    sockets_setread(http_client_sock,
                    reinterpret_cast<void *>(http_client_receive));
    sockets_timeout(http_client_sock, 2000); // 2s timeout
    LOGM("%s url %s using handle %d s_id %d", __FUNCTION__, url, sock,
         http_client_sock);
    return 0;
}
