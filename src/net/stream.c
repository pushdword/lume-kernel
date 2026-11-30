#include "lume/abi.h"
#include "lume/early.h"
#include "lume/net.h"
#include "lume/net_tools.h"
#include "lume/socket_file.h"
#include "lume/counter.h"
#include "lume/worker.h"
#include "lume/net_limits.h"
#include "lume/owner_retirement.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include <string.h>

#define STREAM_RECEIVE_BYTES LUME_NET_TCP_WINDOW
#define STREAM_PAGE_BYTES 4096u
#define STREAM_PACKET_COUNT 4u

_Static_assert(STREAM_RECEIVE_BYTES >= TCP_WND && !(STREAM_RECEIVE_BYTES % STREAM_PAGE_BYTES),
               "TCP receive storage must cover the advertised window");

static void stream_pause(void)
{
    uint64_t frequency = lume_counter_frequency();
    uint64_t ticks = frequency / 1000 + (frequency % 1000 != 0);
    (void)lume_worker_pause(lume_counter_read() + ticks);
}

struct stream
{
    struct tcp_pcb *pcb;
    struct udp_pcb *udp;
    struct stream *pending;
    ip_addr_t peer;
    u16_t peer_port;
    unsigned owner, handle, first, count;
    unsigned error, failure, data_pages;
    bool connected, eof, failed, listening, write_closed, closing;
    unsigned char *data;
    unsigned packet_first, packets;
    unsigned packet_count[STREAM_PACKET_COUNT];
};
static struct stream streams[LUME_NET_STREAM_LIMIT];
static unsigned sequence;
static unsigned receive_pages;
static unsigned protocol_active;
static bool retirement_pending;
static struct lume_owner_retirements retired_owners;

static bool owner_retired(unsigned owner)
{
    return lume_owner_retired(&retired_owners, owner);
}

static bool stream_closing(const struct stream *stream)
{
    return stream->closing || owner_retired(stream->owner);
}

struct stream_view
{
    unsigned owner, handle, flags;
    bool busy, needs_poll;
};

static struct stream_view stream_views[LUME_NET_STREAM_LIMIT];
static uint32_t busy_views[(LUME_NET_STREAM_LIMIT + 31u) / 32u];
static uint32_t polling_views[(LUME_NET_STREAM_LIMIT + 31u) / 32u];

static unsigned stream_flags(const struct stream *stream)
{
    if (!stream->owner || stream_closing(stream))
        return 0;
    unsigned flags = 0;
    if (stream->count || stream->packets || stream->eof || stream->pending)
        flags |= LUME_STREAM_READABLE;
    if (stream->connected && !stream->failed && !stream->write_closed &&
        (stream->udp || (stream->pcb && tcp_sndbuf(stream->pcb))))
        flags |= LUME_STREAM_WRITABLE;
    if (stream->failed)
        flags |= LUME_STREAM_ERROR;
    if (stream->eof)
        flags |= LUME_STREAM_HANGUP;
    return flags;
}

struct stream_publication
{
    struct stream_view view;
    unsigned slot, notify_owner, notify_handle;
};

static void publish_view(void *context)
{
    struct stream_publication *publication = context;
    unsigned slot = publication->slot, word = slot / 32u;
    uint32_t bit = UINT32_C(1) << (slot % 32u);
    stream_views[slot] = publication->view;
    busy_views[word] = (busy_views[word] & ~bit) | (publication->view.busy ? bit : 0);
    polling_views[word] = (polling_views[word] & ~bit) | (publication->view.needs_poll ? bit : 0);
    if (publication->notify_owner)
    {
        lume_socket_stream_notify(publication->notify_owner, publication->notify_handle);
        lume_tasks_stream_notify(publication->notify_owner, publication->notify_handle);
    }
}

/* The NETWORK owner publishes protocol snapshots before notifying scheduler
 * readers. Polling never dereferences a PCB or a receive allocation. */
static void publish_stream(struct stream *stream, unsigned notify_owner, unsigned notify_handle)
{
    struct stream_publication publication = {
        .slot = (unsigned)(stream - streams),
        .notify_owner = notify_owner,
        .notify_handle = notify_handle,
        .view = {.owner = stream_closing(stream) ? 0 : stream->owner,
                 .handle = stream->handle,
                 .flags = stream_flags(stream),
                 .busy = stream->owner != 0,
                 .needs_poll = stream->owner &&
                               (stream_closing(stream) || stream->count || stream->packets ||
                                (stream->pcb && (stream->pcb->unacked || stream->pcb->unsent)))}};
    const struct stream_view *old = stream_views + publication.slot;
    if (!notify_owner && old->owner == publication.view.owner &&
        old->handle == publication.view.handle && (publication.view.flags & ~old->flags))
    {
        publication.notify_owner = publication.view.owner;
        publication.notify_handle = publication.view.handle;
    }
    if (!notify_owner && old->owner == publication.view.owner &&
        old->handle == publication.view.handle && old->flags == publication.view.flags &&
        old->busy == publication.view.busy && old->needs_poll == publication.view.needs_poll)
        return;
    lume_worker_scheduler(publish_view, &publication);
}

void lume_stream_publish(void)
{
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        publish_stream(streams + i, 0, 0);
}

static void release_receive_buffer(const struct stream *stream)
{
    for (unsigned i = 0; i < stream->data_pages; ++i)
        if (!lume_page_free((uintptr_t)stream->data + (uint64_t)i * STREAM_PAGE_BYTES))
            lume_fail("stream receive buffer release");
    receive_pages -= stream->data_pages;
}

static bool receive_buffer(struct stream *stream, unsigned pages)
{
    if (pages <= stream->data_pages)
        return true;
    if (pages - stream->data_pages > LUME_NET_RECEIVE_PAGES - receive_pages)
        return false;
    uint64_t memory = lume_pages_alloc_span(pages);
    if (!memory)
        return false;
    unsigned char *data = (void *)(uintptr_t)memory;
    if (stream->count)
    {
        unsigned end = stream->data_pages * STREAM_PAGE_BYTES - stream->first;
        unsigned first = stream->count < end ? stream->count : end;
        lume_worker_copy(data, stream->data + stream->first, first);
        lume_worker_copy(data + first, stream->data, stream->count - first);
    }
    release_receive_buffer(stream);
    stream->data = data;
    stream->data_pages = pages;
    stream->first = 0;
    receive_pages += pages;
    return true;
}

static unsigned socket_error(err_t error, bool established)
{
    switch (error)
    {
    case ERR_OK:
        return 0;
    case ERR_MEM:
        return LUME_ENOMEM;
    case ERR_BUF:
        return LUME_ENOBUFS;
    case ERR_TIMEOUT:
        return LUME_ETIMEDOUT;
    case ERR_RTE:
        return LUME_ENETUNREACH;
    case ERR_INPROGRESS:
        return LUME_EINPROGRESS;
    case ERR_VAL:
    case ERR_ARG:
        return LUME_EINVAL;
    case ERR_WOULDBLOCK:
        return LUME_EAGAIN;
    case ERR_USE:
        return LUME_EADDRINUSE;
    case ERR_ALREADY:
        return LUME_EALREADY;
    case ERR_ISCONN:
        return LUME_EISCONN;
    case ERR_CONN:
        return LUME_ENOTCONN;
    case ERR_ABRT:
        return LUME_ECONNABORTED;
    case ERR_RST:
        return established ? LUME_ECONNRESET : LUME_ECONNREFUSED;
    case ERR_CLSD:
        return LUME_ECONNRESET;
    default:
        return LUME_EIO;
    }
}

static void stream_failure(struct stream *stream, err_t error)
{
    unsigned native = socket_error(error, stream->connected);
    if (!native)
        native = LUME_EIO;
    if (!stream->error)
        stream->error = native;
    stream->failure = native;
    stream->failed = true;
}

static void notify(struct stream *s)
{
    publish_stream(s, s->owner, s->handle);
}

bool lume_stream_busy(void)
{
    for (unsigned i = 0; i < sizeof(busy_views) / sizeof(busy_views[0]); ++i)
        if (busy_views[i])
            return true;
    return false;
}

bool lume_stream_needs_poll(void)
{
    if (lume_owner_retire_pending(&retired_owners))
        return true;
    for (unsigned i = 0; i < sizeof(polling_views) / sizeof(polling_views[0]); ++i)
        if (polling_views[i])
            return true;
    return false;
}

static struct stream *allocate(unsigned owner)
{
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        if (!streams[i].owner)
        {
            struct stream *s = &streams[i];
            *s = (struct stream){0};
            s->owner = owner;
            if (!++sequence)
                ++sequence;
            s->handle = sequence;
            return s;
        }
    return 0;
}

static void failed(void *context, err_t error)
{
    struct stream *s = context;
    s->pcb = 0;
    if (error == ERR_CLSD && s->connected)
        s->eof = true;
    else
        stream_failure(s, error);
    notify(s);
}

static err_t sent(void *context, struct tcp_pcb *pcb, u16_t bytes)
{
    struct stream *s = context;
    (void)pcb;
    (void)bytes;
    notify(s);
    return ERR_OK;
}

static err_t received_owned(void *context, struct tcp_pcb *pcb, struct pbuf *p, err_t error)
{
    (void)pcb;
    struct stream *s = context;
    if (stream_closing(s))
    {
        if (p)
            pbuf_free(p);
        return ERR_OK;
    }
    if (!p)
    {
        s->eof = true;
        notify(s);
        return ERR_OK;
    }
    if (error != ERR_OK || p->tot_len > STREAM_RECEIVE_BYTES - s->count)
        return ERR_MEM;
    unsigned capacity = s->data_pages * STREAM_PAGE_BYTES;
    if (p->tot_len > capacity - s->count)
    {
        unsigned pages = (s->count + p->tot_len + STREAM_PAGE_BYTES - 1) / STREAM_PAGE_BYTES;
        unsigned doubled = s->data_pages * 2;
        if (doubled > STREAM_RECEIVE_BYTES / STREAM_PAGE_BYTES)
            doubled = STREAM_RECEIVE_BYTES / STREAM_PAGE_BYTES;
        unsigned preferred = pages > doubled ? pages : doubled;
        if (!receive_buffer(s, preferred) && (preferred == pages || !receive_buffer(s, pages)))
            return ERR_MEM;
        capacity = s->data_pages * STREAM_PAGE_BYTES;
    }
    for (struct pbuf *q = p; q; q = q->next)
    {
        if (!q->len)
            continue;
        unsigned end = (s->first + s->count) % capacity;
        unsigned first = q->len < capacity - end ? q->len : capacity - end;
        lume_worker_copy(s->data + end, q->payload, first);
        lume_worker_copy(s->data, (const unsigned char *)q->payload + first, q->len - first);
        s->count += q->len;
    }
    pbuf_free(p);
    notify(s);
    /* Advertise space only after userspace consumes these bytes. */
    return ERR_OK;
}

static err_t received(void *context, struct tcp_pcb *pcb, struct pbuf *p, err_t error)
{
    ++protocol_active;
    err_t result = received_owned(context, pcb, p, error);
    --protocol_active;
    return result;
}

static err_t connected(void *context, struct tcp_pcb *pcb, err_t error)
{
    (void)pcb;
    struct stream *s = context;
    if (error == ERR_OK)
        s->connected = true;
    else
        stream_failure(s, error);
    notify(s);
    return ERR_OK;
}

static void close_stream(struct stream *s)
{
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        if (streams[i].pending == s)
        {
            streams[i].pending = 0;
            notify(&streams[i]);
        }
    if (s->pending)
        close_stream(s->pending);
    if (s->udp)
        udp_remove(s->udp);
    if (s->pcb)
    {
        tcp_arg(s->pcb, 0);
        if (s->listening)
            tcp_accept(s->pcb, 0);
        else
        {
            tcp_recv(s->pcb, 0);
            tcp_err(s->pcb, 0);
            tcp_sent(s->pcb, 0);
        }
        if (tcp_close(s->pcb) != ERR_OK)
            tcp_abort(s->pcb);
    }
    release_receive_buffer(s);
    unsigned owner = s->owner, handle = s->handle;
    *s = (struct stream){0};
    publish_stream(s, owner, handle);
}

static err_t accepted(void *context, struct tcp_pcb *pcb, err_t error)
{
    struct stream *listener = context;
    if (error != ERR_OK || listener->pending)
        return ERR_MEM;
    struct stream *s = allocate(listener->owner);
    if (!s)
        return ERR_MEM;
    s->pcb = pcb;
    s->connected = true;
    s->peer = pcb->remote_ip;
    s->peer_port = pcb->remote_port;
    tcp_arg(pcb, s);
    tcp_recv(pcb, received);
    tcp_err(pcb, failed);
    tcp_sent(pcb, sent);
    listener->pending = s;
    notify(listener);
    return ERR_OK;
}

static void datagram_owned(void *context, struct udp_pcb *pcb, struct pbuf *p,
                           const ip_addr_t *address, u16_t port)
{
    (void)pcb;
    struct stream *s = context;
    if (stream_closing(s))
    {
        pbuf_free(p);
        return;
    }
    if (p->tot_len <= LUME_IO_BYTES && s->packets < STREAM_PACKET_COUNT &&
        (!s->connected || (ip_addr_cmp(address, &s->peer) && port == s->peer_port)))
    {
        if (!s->connected)
        {
            s->peer = *address;
            s->peer_port = port;
            s->connected = true;
        }
        unsigned slot = (s->packet_first + s->packets) % STREAM_PACKET_COUNT;
        s->packet_count[slot] = p->tot_len;
        pbuf_copy_partial(p, s->data + slot * LUME_IO_BYTES, p->tot_len, 0);
        ++s->packets;
        notify(s);
    }
    pbuf_free(p);
}

static void datagram(void *context, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *address,
                     u16_t port)
{
    ++protocol_active;
    datagram_owned(context, pcb, p, address, port);
    --protocol_active;
}

void lume_stream_release(unsigned pid)
{
    lume_icmp_release(pid);
    if (!pid || pid > LUME_TASK_LIMIT)
        return;
    (void)lume_owner_retire(&retired_owners, pid);
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        if (stream_views[i].owner == pid)
        {
            lume_socket_stream_notify(pid, stream_views[i].handle);
            lume_tasks_stream_notify(pid, stream_views[i].handle);
        }
}

void lume_stream_reap(void)
{
    for (unsigned word = 0; word < LUME_RETIREMENT_WORDS; ++word)
    {
        uint32_t owners = lume_owner_retire_take(&retired_owners, word);
        if (!owners)
            continue;
        for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        {
            unsigned owner = streams[i].owner;
            if (owner && (owner - 1) / 32u == word &&
                (owners & (UINT32_C(1) << ((owner - 1) % 32u))))
            {
                streams[i].closing = true;
                retirement_pending = true;
                publish_stream(streams + i, 0, 0);
            }
        }
    }
    if (!retirement_pending || protocol_active)
        return;
    retirement_pending = false;
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        if (streams[i].owner && streams[i].closing)
            close_stream(&streams[i]);
}

struct send_payload
{
    lume_stream_payload_copy copy;
    void *context;
    unsigned char *data;
    struct stream *stream;
    int error;
};

static err_t prepare_send(void *context, u16_t bytes)
{
    struct send_payload *payload = context;
    payload->error = stream_closing(payload->stream)
                         ? -LUME_EBADF
                         : payload->copy(payload->context, payload->data, bytes);
    if (!payload->error && stream_closing(payload->stream))
        payload->error = -LUME_EBADF;
    return payload->error ? ERR_ABRT : ERR_OK;
}

static int stream_request_owned(unsigned pid, unsigned op, struct lume_stream_request *r,
                                bool nonblocking, unsigned options, struct send_payload *payload)
{
    if (op >= LUME_ICMP_ECHO_START && op <= LUME_ICMP_ECHO_CLOSE)
        return lume_icmp_call(pid, op, r);
    if (!pid || r->version != LUME_IO_VERSION || r->reserved || r->count > LUME_IO_BYTES ||
        op > LUME_DATAGRAM_LISTEN)
        return -LUME_EINVAL;
    struct stream *s = 0;
    if (op == LUME_STREAM_CONNECT || op == LUME_STREAM_CONNECT_ASYNC || op == LUME_STREAM_LISTEN ||
        op == LUME_DATAGRAM_CONNECT || op == LUME_DATAGRAM_LISTEN)
    {
        bool listening = op == LUME_STREAM_LISTEN || op == LUME_DATAGRAM_LISTEN;
        bool local = r->address[0] == 127 || (listening && !r->address[0] && !r->address[1] &&
                                              !r->address[2] && !r->address[3]);
        if (!r->port || r->port > 65535 || (!listening && !r->address[0]) || r->address[0] >= 224)
            return -LUME_EINVAL;
        if (!lume_net_start())
            return -LUME_ENETDOWN;
        if (!local && (!netif_default || !netif_is_link_up(netif_default) ||
                       ip4_addr_isany_val(*netif_ip4_addr(netif_default))))
            return -LUME_EINVAL;
        if (!(s = allocate(pid)))
            return -LUME_ENOMEM;
        ip_addr_t address;
        IP_ADDR4(&address, r->address[0], r->address[1], r->address[2], r->address[3]);
        if (op == LUME_DATAGRAM_CONNECT || op == LUME_DATAGRAM_LISTEN)
        {
            if (!receive_buffer(s, STREAM_PACKET_COUNT * LUME_IO_BYTES / STREAM_PAGE_BYTES))
            {
                close_stream(s);
                return -LUME_ENOMEM;
            }
            s->udp = udp_new();
            err_t result = s->udp ? (listening ? udp_bind(s->udp, &address, (u16_t)r->port)
                                               : udp_connect(s->udp, &address, (u16_t)r->port))
                                  : ERR_MEM;
            if (result != ERR_OK)
            {
                close_stream(s);
                return result == ERR_MEM ? -LUME_ENOMEM : -LUME_EBUSY;
            }
            s->connected = !listening;
            s->peer = address;
            s->peer_port = (u16_t)r->port;
            udp_recv(s->udp, datagram, s);
            r->handle = s->handle;
            return 0;
        }
        if (!(s->pcb = tcp_new()))
        {
            close_stream(s);
            return -LUME_ENOMEM;
        }
        if (options & 1)
            tcp_nagle_disable(s->pcb);
        if (options & 2)
            ip_set_option(s->pcb, SOF_KEEPALIVE);
        if (options & 4)
            ip_set_option(s->pcb, SOF_REUSEADDR);
        if (listening)
        {
            err_t error = tcp_bind(s->pcb, &address, (u16_t)r->port);
            if (error == ERR_OK)
            {
                struct tcp_pcb *pcb = tcp_listen_with_backlog_and_err(s->pcb, 1, &error);
                if (pcb)
                    s->pcb = pcb;
            }
            if (error != ERR_OK)
            {
                close_stream(s);
                return -LUME_EBUSY;
            }
            s->listening = true;
            tcp_arg(s->pcb, s);
            tcp_accept(s->pcb, accepted);
            r->handle = s->handle;
            return 0;
        }
        tcp_arg(s->pcb, s);
        tcp_err(s->pcb, failed);
        tcp_recv(s->pcb, received);
        tcp_sent(s->pcb, sent);
        err_t connect_error = tcp_connect(s->pcb, &address, (u16_t)r->port, connected);
        if (connect_error != ERR_OK)
        {
            close_stream(s);
            return -(int)socket_error(connect_error, false);
        }
        r->handle = s->handle;
        if (op == LUME_STREAM_CONNECT_ASYNC)
            return 0;
        uint32_t start = lume_clock_millis();
        while (!s->connected && !s->failed && !stream_closing(s) &&
               (uint32_t)(lume_clock_millis() - start) < 5000)
        {
            lume_net_poll();
            if (!s->connected && !s->failed && !stream_closing(s))
                stream_pause();
        }
        if (!s->connected || s->failed || stream_closing(s))
        {
            int failure = s->failure ? -(int)s->failure : -LUME_ETIMEDOUT;
            close_stream(s);
            return failure;
        }
        r->handle = s->handle;
        return 0;
    }
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        if (streams[i].owner == pid && streams[i].handle == r->handle &&
            !stream_closing(streams + i))
            s = &streams[i];
    if (!s)
        return -LUME_EBADF;
    if (op == LUME_STREAM_CLOSE)
    {
        close_stream(s);
        return 0;
    }
    if (op == LUME_STREAM_POLL)
    {
        unsigned flags = 0;
        if (s->count || s->packets || s->eof || s->pending)
            flags |= LUME_STREAM_READABLE;
        if (s->connected && !s->failed && !s->write_closed &&
            (s->udp || (s->pcb && tcp_sndbuf(s->pcb))))
            flags |= LUME_STREAM_WRITABLE;
        if (s->failed)
            flags |= LUME_STREAM_ERROR;
        if (s->eof)
            flags |= LUME_STREAM_HANGUP;
        r->count = flags;
        return (int)flags;
    }
    lume_net_poll();
    if (stream_closing(s))
        return -LUME_EBADF;
    if (op == LUME_STREAM_ACCEPT)
    {
        if (!s->listening)
            return -LUME_EINVAL;
        if (!s->pending)
            return -LUME_EAGAIN;
        struct stream *child = s->pending;
        s->pending = 0;
        r->handle = child->handle;
        memcpy(r->address, &ip_2_ip4(&child->peer)->addr, 4);
        r->port = child->peer_port;
        return 0;
    }
    if (op == LUME_STREAM_SHUTDOWN_WRITE)
    {
        if (s->udp || s->listening || !s->connected || !s->pcb || s->failed)
            return -LUME_EIO;
        if (!s->write_closed && tcp_shutdown(s->pcb, 0, 1) != ERR_OK)
            return -LUME_EAGAIN;
        s->write_closed = true;
        notify(s);
        return 0;
    }
    if (s->listening || (op != LUME_STREAM_SEND && op != LUME_STREAM_RECEIVE))
        return -LUME_EINVAL;
    if (s->udp)
    {
        if (payload)
            return -LUME_EINVAL;
        if (op == LUME_STREAM_RECEIVE)
        {
            if (!s->packets)
                return -LUME_EAGAIN;
            unsigned slot = s->packet_first;
            unsigned n = r->count < s->packet_count[slot] ? r->count : s->packet_count[slot];
            lume_worker_copy(r->data, s->data + slot * LUME_IO_BYTES, n);
            memcpy(r->address, &ip_2_ip4(&s->peer)->addr, 4);
            r->port = s->peer_port;
            r->count = n;
            s->packet_first = (slot + 1) % STREAM_PACKET_COUNT;
            --s->packets;
            return (int)n;
        }
        if (!s->connected || r->count > 1472)
            return -LUME_EINVAL;
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)r->count, PBUF_RAM);
        if (!p)
            return -LUME_EAGAIN;
        err_t error = pbuf_take(p, r->data, (u16_t)r->count);
        if (error == ERR_OK)
            error = udp_sendto(s->udp, p, &s->peer, s->peer_port);
        pbuf_free(p);
        return error == ERR_OK ? (int)r->count : -LUME_EAGAIN;
    }
    if (!r->count)
        return 0;
    uint32_t start = lume_clock_millis();
    if (op == LUME_STREAM_RECEIVE)
    {
        while (!nonblocking && !s->count && !s->eof && !s->failed && !stream_closing(s) &&
               (uint32_t)(lume_clock_millis() - start) < 5000)
        {
            lume_net_poll();
            if (!s->count && !s->eof && !s->failed && !stream_closing(s))
                stream_pause();
        }
        if (stream_closing(s))
            return -LUME_EBADF;
        if (!s->count)
            return s->failed ? -(int)s->failure : s->eof ? 0 : -LUME_EAGAIN;
        unsigned n = r->count < s->count ? r->count : s->count;
        unsigned capacity = s->data_pages * STREAM_PAGE_BYTES;
        unsigned first = n < capacity - s->first ? n : capacity - s->first;
        lume_worker_copy(r->data, s->data + s->first, first);
        lume_worker_copy(r->data + first, s->data, n - first);
        s->first = (s->first + n) % capacity;
        s->count -= n;
        if (s->pcb)
            tcp_recved(s->pcb, (u16_t)n);
        r->count = n;
        return (int)n;
    }
    if (s->failed)
        return -(int)s->failure;
    if (s->write_closed)
        return -LUME_EPIPE;
    if (!s->connected)
        return -LUME_ENOTCONN;
    while (!nonblocking && s->pcb && !s->failed && !stream_closing(s) && !tcp_sndbuf(s->pcb) &&
           (uint32_t)(lume_clock_millis() - start) < 5000)
    {
        lume_net_poll();
        if (s->pcb && !s->failed && !stream_closing(s) && !tcp_sndbuf(s->pcb))
            stream_pause();
    }
    if (stream_closing(s))
        return -LUME_EBADF;
    if (!s->pcb || s->failed)
        return s->failure ? -(int)s->failure : -LUME_EPIPE;
    unsigned n = r->count < tcp_sndbuf(s->pcb) ? r->count : tcp_sndbuf(s->pcb);
    if (!n)
        return -LUME_EAGAIN;
    err_t queued;
    if (payload)
    {
        payload->stream = s;
        queued = tcp_write_prepared(s->pcb, r->data, (u16_t)n, prepare_send, payload);
        if (payload->error)
            return payload->error;
    }
    else
        queued = tcp_write(s->pcb, r->data, (u16_t)n, TCP_WRITE_FLAG_COPY);
    if (queued != ERR_OK)
        return -LUME_EAGAIN;
    (void)tcp_output(s->pcb);
    return (int)n;
}

struct stream_operation
{
    unsigned pid, op, options;
    struct lume_stream_request *request;
    struct send_payload *payload;
    bool nonblocking;
    int result;
};

static void stream_operation(void *context)
{
    struct stream_operation *operation = context;
    lume_stream_reap();
    ++protocol_active;
    operation->result =
        stream_request_owned(operation->pid, operation->op, operation->request,
                             operation->nonblocking, operation->options, operation->payload);
    --protocol_active;
    lume_stream_publish();
}

static int stream_request(unsigned pid, unsigned op, struct lume_stream_request *request,
                          bool nonblocking, unsigned options)
{
    struct stream_operation operation = {
        .pid = pid, .op = op, .options = options, .request = request, .nonblocking = nonblocking};
    lume_worker_domain(stream_operation, &operation);
    return operation.result;
}

int lume_stream_send_from(unsigned pid, struct lume_stream_request *request,
                          lume_stream_payload_copy copy, void *context)
{
    struct send_payload payload = {.copy = copy, .context = context, .data = request->data};
    struct stream_operation operation = {.pid = pid,
                                         .op = LUME_STREAM_SEND,
                                         .request = request,
                                         .payload = &payload,
                                         .nonblocking = true};
    lume_worker_domain(stream_operation, &operation);
    return operation.result;
}

int lume_stream_call(unsigned pid, unsigned op, struct lume_stream_request *request)
{
    return stream_request(pid, op, request, false, 0);
}

int lume_stream_nowait(unsigned pid, unsigned op, struct lume_stream_request *request)
{
    if (op == LUME_STREAM_POLL)
    {
        if (!pid || request->version != LUME_IO_VERSION || request->reserved ||
            request->count > LUME_IO_BYTES)
            return -LUME_EINVAL;
        if (owner_retired(pid))
            return -LUME_EBADF;
        for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
            if (stream_views[i].owner == pid && stream_views[i].handle == request->handle)
            {
                request->count = stream_views[i].flags;
                return (int)request->count;
            }
        return -LUME_EBADF;
    }
    return stream_request(pid, op, request, true, 0);
}

int lume_stream_progress(unsigned pid, unsigned op, struct lume_stream_request *request,
                         bool started, bool *pending)
{
    *pending = false;
    int result;
    if (op == LUME_STREAM_CONNECT)
    {
        if (!started)
        {
            result = stream_request(pid, LUME_STREAM_CONNECT_ASYNC, request, true, 0);
            if (result)
                return result;
        }
        else
            lume_net_poll();
        result = -LUME_EIO;
    }
    else
    {
        result = stream_request(pid, op, request, true, 0);
        if (result != -LUME_EAGAIN)
            return result;
    }
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
    {
        struct stream *s = &streams[i];
        if (s->owner != pid || s->handle != request->handle || stream_closing(s))
            continue;
        if (op == LUME_STREAM_CONNECT)
        {
            if (s->failed || !s->pcb)
                return s->failure ? -(int)s->failure : -LUME_EPIPE;
            if (s->connected)
                return 0;
            *pending = true;
        }
        else if (!s->udp && !s->listening && request->count)
        {
            if (op == LUME_STREAM_RECEIVE)
                *pending = !s->count && !s->eof && !s->failed;
            else if (op == LUME_STREAM_SEND)
                *pending =
                    s->pcb && s->connected && !s->failed && !s->write_closed && !tcp_sndbuf(s->pcb);
        }
        return result;
    }
    return -LUME_EBADF;
}

int lume_stream_socket_create(unsigned pid, unsigned op, struct lume_stream_request *request,
                              unsigned options)
{
    return stream_request(pid, op, request, true, options);
}

int lume_stream_socket_error(unsigned owner, unsigned handle, unsigned *error, bool *pending)
{
    if (!owner || !handle || !error || !pending)
        return -LUME_EINVAL;
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
    {
        struct stream *stream = &streams[i];
        if (stream->owner != owner || stream->handle != handle)
            continue;
        *error = stream->error;
        *pending = !stream->listening && !stream->connected && !stream->failed && !stream->eof &&
                   stream->pcb;
        stream->error = 0;
        return 0;
    }
    return -LUME_EBADF;
}

int lume_stream_socket_options(unsigned owner, unsigned handle, unsigned options)
{
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        if (streams[i].owner == owner && streams[i].handle == handle && streams[i].pcb)
        {
            struct tcp_pcb *pcb = streams[i].pcb;
            if (streams[i].listening)
                return -LUME_EINVAL;
            if (options & 1)
                tcp_nagle_disable(pcb);
            else
                tcp_nagle_enable(pcb);
            if (options & 2)
                ip_set_option(pcb, SOF_KEEPALIVE);
            else
                ip_reset_option(pcb, SOF_KEEPALIVE);
            if (options & 4)
                ip_set_option(pcb, SOF_REUSEADDR);
            else
                ip_reset_option(pcb, SOF_REUSEADDR);
            return 0;
        }
    return -LUME_EBADF;
}

int lume_stream_socket_local(unsigned owner, unsigned handle, unsigned char address[4],
                             unsigned *port)
{
    for (unsigned i = 0; i < LUME_NET_STREAM_LIMIT; ++i)
        if (streams[i].owner == owner && streams[i].handle == handle && streams[i].pcb)
        {
            memcpy(address, &ip_2_ip4(&streams[i].pcb->local_ip)->addr, 4);
            *port = streams[i].pcb->local_port;
            return 0;
        }
    return -LUME_EBADF;
}

unsigned lume_stream_connections(struct lume_net_connection *rows, unsigned capacity)
{
    static const unsigned states[] = {7, 10, 2, 3, 1, 4, 5, 8, 11, 9, 6};
    unsigned count = 0;
    for (unsigned i = 0; i < sizeof(streams) / sizeof(streams[0]); ++i)
    {
        const struct stream *stream = &streams[i];
        if (!stream->owner || (!stream->pcb && !stream->udp) || count == capacity)
            continue;
        struct lume_net_connection *row = &rows[count++];
        *row = (struct lume_net_connection){.owner = stream->owner, .handle = stream->handle};
        if (stream->udp)
        {
            const struct udp_pcb *pcb = stream->udp;
            row->protocol = 17;
            row->state = pcb->remote_port ? 1 : 7;
            memcpy(row->local, &ip_2_ip4(&pcb->local_ip)->addr, 4);
            memcpy(row->remote, &ip_2_ip4(&pcb->remote_ip)->addr, 4);
            row->local_port = pcb->local_port;
            row->remote_port = pcb->remote_port;
            for (unsigned n = 0; n < stream->packets; ++n)
                row->receive_bytes +=
                    stream->packet_count[(stream->packet_first + n) % STREAM_PACKET_COUNT];
        }
        else
        {
            const struct tcp_pcb *pcb = stream->pcb;
            row->protocol = 6;
            row->state =
                (unsigned)pcb->state < sizeof(states) / sizeof(*states) ? states[pcb->state] : 7;
            memcpy(row->local, &ip_2_ip4(&pcb->local_ip)->addr, 4);
            row->local_port = pcb->local_port;
            if (!stream->listening)
            {
                memcpy(row->remote, &ip_2_ip4(&pcb->remote_ip)->addr, 4);
                row->remote_port = pcb->remote_port;
                row->receive_bytes = stream->count;
                /* The lwIP send accessor clamps free space to 16 bits. */
                row->send_bytes = TCP_SND_BUF - pcb->snd_buf;
            }
        }
    }
    return count;
}
