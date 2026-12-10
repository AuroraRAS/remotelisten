/*
 * main.c - TCP reverse listener/forwarder using libuv
 *
 * Build (CMake):
 *   cmake -S . -B build && cmake --build build
 *
 * Build (direct):
 *   gcc -std=c11 -Wall -Wextra -Wpedantic main.c hmac_sha256.c -luv -o remotelisten
 *
 * Authentication Protocol (Mutual PSK Challenge-Response, HMAC-SHA256):
 *   1. Listener -> Forwarder (36 bytes): "RL01" || server_nonce[32]
 *   2. Forwarder -> Listener (68 bytes): "RL01" || client_nonce[32] || client_mac[32]
 *        client_mac = HMAC-SHA256(secret, "remotelisten-v1-fwd" || server_nonce || client_nonce)
 *   3. Listener -> Forwarder:
 *        Fail (1 byte):  0x00 (then close)
 *        OK  (33 bytes): 0x01 || server_mac[32]
 *        server_mac = HMAC-SHA256(secret, "remotelisten-v1-lst" || client_nonce || server_nonce)
 *
 * Pairing Protocol (per client session, after mutual authentication):
 *   0x01 (HANDSHAKE_REQ)  Listener  -> Forwarder : Request target server connection
 *   0x02 (HANDSHAKE_OK)   Forwarder -> Listener  : Target server connected, stream data
 *   0x03 (HANDSHAKE_FAIL) Forwarder -> Listener  : Target server connection failed, close pair
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

#include "hmac_sha256.h"

/* --- Protocol & Tuning Constants --- */
#define HANDSHAKE_REQ  0x01u
#define HANDSHAKE_OK   0x02u
#define HANDSHAKE_FAIL 0x03u

#define AUTH_MAGIC                 "RL01"
#define AUTH_MAGIC_LEN             4u
#define AUTH_NONCE_LEN             32u
#define AUTH_MAC_LEN               SHA256_DIGEST_LEN
#define AUTH_STATUS_FAIL           0x00u
#define AUTH_STATUS_OK             0x01u
#define AUTH_SERVER_CHALLENGE_LEN  (AUTH_MAGIC_LEN + AUTH_NONCE_LEN)
#define AUTH_CLIENT_RESPONSE_LEN   (AUTH_MAGIC_LEN + AUTH_NONCE_LEN + AUTH_MAC_LEN)
#define AUTH_SERVER_ACK_LEN        (1u + AUTH_MAC_LEN)
#define AUTH_DOMAIN_FWD            "remotelisten-v1-fwd"
#define AUTH_DOMAIN_LST            "remotelisten-v1-lst"

#define BACKLOG               SOMAXCONN
#define WRITE_HIGH_WATERMARK  (256u * 1024u)
#define WRITE_LOW_WATERMARK   (64u * 1024u)
#define DEFAULT_POOL_SIZE     4u
#define MAX_POOL_SIZE         1024u
#define DEFAULT_MAX_IDLE      1024u
#define MAX_IDLE_LIMIT        4096u
#define DEFAULT_PRE_READ_LIMIT (64u * 1024u)
#define MAX_PENDING_AUTH      256u
#define BACKOFF_INITIAL_MS    100u
#define BACKOFF_MAX_MS        10000u
#define STABLE_CONNECTION_MS  10000u
#define AUTH_TIMEOUT_MS       10000u
#define HANDSHAKE_TIMEOUT_MS  15000u
#define CONNECT_TIMEOUT_MS    15000u
#define MAX_SECRET_LEN        4096u
#define ALLOC_MAX_SIZE        65536u

/* --- Configuration --- */
typedef struct {
    /* common */
    unsigned int keepalive;
    uint8_t     *secret;
    size_t       secret_len;
    bool         is_listener;
    bool         raw;

    /* listener-side */
    const char  *listen_ip;
    unsigned int client_port;
    unsigned int forwarder_port;
    unsigned int max_idle;
    unsigned int pre_read_limit;

    /* forwarder-side */
    const char  *listener_ip;
    unsigned int listener_port;
    const char  *server_ip;
    unsigned int server_port;
    unsigned int pool_size;
} config_t;

/* --- Connection Roles & States --- */
typedef enum {
    ROLE_L_CLIENT,
    ROLE_L_FWD_AUTH,
    ROLE_L_FWD_IDLE,
    ROLE_L_FWD_PAIRED,
    ROLE_F_LISTENER,
    ROLE_F_SERVER
} role_e;

typedef enum {
    HS_NONE,
    HS_L_WAIT_AUTH,
    HS_L_WAIT_FWD_ACK,
    HS_F_WAIT_AUTH_CHALLENGE,
    HS_F_WAIT_AUTH_ACK,
    HS_F_WAIT_REQ,
    HS_F_WAIT_SRV_CONN
} hs_state_e;

typedef enum {
    POOL_NONE,
    POOL_CONNECTING,
    POOL_IDLE,
    POOL_ESTABLISHED
} pool_state_e;

struct async_connect;

typedef struct conn_ctx {
    uv_tcp_t            *handle;
    role_e               role;
    hs_state_e           hs;
    pool_state_e         pool_state;
    uv_stream_t         *peer;
    config_t            *cfg;

    bool                 reading;
    bool                 read_paused_for_write;
    bool                 read_paused_for_preread;
    bool                 read_eof;
    bool                 write_shutdown_sent;
    bool                 write_shutdown_done;
    bool                 counted_pending_auth;
    bool                 closing;

    uint8_t              auth_buf[AUTH_CLIENT_RESPONSE_LEN];
    size_t               auth_buf_len;
    uint8_t              server_nonce[AUTH_NONCE_LEN];
    uint8_t              client_nonce[AUTH_NONCE_LEN];

    char                *pending_data;
    size_t               pending_len;
    size_t               pending_capacity;
    /* A small read can retain its entire allocation until the write completes. */
    size_t               retained_write_bytes;

    uv_timer_t          *timer;
    struct async_connect *pending_connect;
    uint64_t             established_at;

    /* Listener FIFO idle queue */
    struct conn_ctx     *idle_prev;
    struct conn_ctx     *idle_next;
    bool                 in_idle_queue;

    /* Global live connection list */
    struct conn_ctx     *all_prev;
    struct conn_ctx     *all_next;
    bool                 in_all_list;
} conn_ctx_t;

typedef struct {
    uv_write_t req;
    uv_buf_t   buf;
    char      *alloc_base;
    size_t     alloc_len;
    bool       close_on_complete;
} write_req_t;

typedef void (*async_connect_cb)(uv_tcp_t *handle, int status, void *user_data);

typedef struct async_connect {
    uv_loop_t            *loop;
    uv_getaddrinfo_t      gai_req;
    uv_connect_t          conn_req;
    uv_timer_t            timer;
    struct addrinfo      *res;
    struct addrinfo      *cur;
    size_t                addresses_remaining;
    uint64_t              deadline;
    uv_tcp_t             *tcp_handle;
    async_connect_cb      cb;
    void                 *user_data;
    bool                  gai_in_flight;
    bool                  connect_in_flight;
    bool                  timer_alive;
    bool                  finished;
    int                   last_err;
    struct async_connect *prev;
    struct async_connect *next;
    bool                  in_list;
} async_connect_t;

typedef struct {
    uv_tcp_t   *fwd_listener;
    uv_tcp_t   *client_listener;
    conn_ctx_t *idle_head;
    conn_ctx_t *idle_tail;
    size_t      idle_count;
    size_t      pending_auth_count;
    bool        stopping;
} listener_mgr_t;

typedef struct {
    uv_timer_t   reconnect_timer;
    bool         timer_init;
    size_t       pool_size;
    size_t       connecting_count;
    size_t       idle_count;
    size_t       established_count;
    unsigned int consecutive_failures;
    bool         stopping;
} forwarder_mgr_t;

/* --- Global Process State --- */
static config_t         g_cfg;
static listener_mgr_t   g_listener;
static forwarder_mgr_t  g_fwd;
static uv_signal_t      g_sigint;
static uv_signal_t      g_sigterm;
static bool             g_sigint_init = false;
static bool             g_sigterm_init = false;
static int              g_exit_code = EXIT_SUCCESS;
static conn_ctx_t      *g_all_conns_head = NULL;
static conn_ctx_t      *g_all_conns_tail = NULL;
static async_connect_t *g_all_connects_head = NULL;
static async_connect_t *g_all_connects_tail = NULL;

/* --- Forward Declarations --- */
static void forward_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf);
static void close_conn(conn_ctx_t *ctx);
static void close_pair(uv_stream_t *stream);
static void forwarder_replenish(uv_loop_t *loop);
static void forwarder_on_failure(void);
static void async_connect_cancel(async_connect_t *attempt);
static void stop_process(void);

/* --- Logging & Helpers --- */
static void log_uv_error(int errcode, const char *msg) {
    if (errcode != 0) {
        fprintf(stderr, "Error: %s: %s (%s)\n", msg, uv_strerror(errcode), uv_err_name(errcode));
    }
}

static const char *role_name(role_e role) {
    switch (role) {
    case ROLE_L_CLIENT:     return "listener:client";
    case ROLE_L_FWD_AUTH:   return "listener:fwd_auth";
    case ROLE_L_FWD_IDLE:   return "listener:fwd_idle";
    case ROLE_L_FWD_PAIRED: return "listener:fwd_paired";
    case ROLE_F_LISTENER:   return "forwarder:listener";
    case ROLE_F_SERVER:     return "forwarder:server";
    default:                return "unknown";
    }
}

static void on_handle_closed_free_handle(uv_handle_t *handle) {
    free(handle);
}

static void safe_close_bare(uv_handle_t *handle, uv_close_cb cb) {
    if (handle != NULL && !uv_is_closing(handle)) {
        uv_close(handle, cb);
    }
}

static void close_tcp(uv_tcp_t *handle, uv_close_cb cb, bool reset) {
    if (!uv_is_closing((uv_handle_t *)handle) &&
        (!reset || uv_tcp_close_reset(handle, cb) != 0)) {
        uv_close((uv_handle_t *)handle, cb);
    }
}

static void configure_tcp_socket(uv_tcp_t *handle, unsigned int keepalive) {
    if (handle == NULL) {
        return;
    }
    int rc = uv_tcp_nodelay(handle, 1);
    if (rc != 0) {
        log_uv_error(rc, "uv_tcp_nodelay");
    }
    if (keepalive > 0) {
        rc = uv_tcp_keepalive(handle, 1, keepalive);
        if (rc != 0) {
            log_uv_error(rc, "uv_tcp_keepalive");
        }
    }
}

static void compute_auth_mac(const config_t *cfg, const char *domain,
                             const uint8_t nonce1[AUTH_NONCE_LEN],
                             const uint8_t nonce2[AUTH_NONCE_LEN],
                             uint8_t out[AUTH_MAC_LEN]) {
    hmac_sha256_ctx_t hctx;
    hmac_sha256_init(&hctx, cfg->secret, cfg->secret_len);
    hmac_sha256_update(&hctx, (const uint8_t *)domain, strlen(domain));
    hmac_sha256_update(&hctx, nonce1, AUTH_NONCE_LEN);
    hmac_sha256_update(&hctx, nonce2, AUTH_NONCE_LEN);
    hmac_sha256_final(&hctx, out);
}

/* --- Global Connection & Idle Queue Tracking --- */
static void all_conns_add(conn_ctx_t *ctx) {
    if (ctx->in_all_list) {
        return;
    }
    ctx->all_prev = g_all_conns_tail;
    ctx->all_next = NULL;
    if (g_all_conns_tail != NULL) {
        g_all_conns_tail->all_next = ctx;
    } else {
        g_all_conns_head = ctx;
    }
    g_all_conns_tail = ctx;
    ctx->in_all_list = true;
}

static void all_conns_remove(conn_ctx_t *ctx) {
    if (!ctx->in_all_list) {
        return;
    }
    if (ctx->all_prev != NULL) {
        ctx->all_prev->all_next = ctx->all_next;
    } else {
        g_all_conns_head = ctx->all_next;
    }
    if (ctx->all_next != NULL) {
        ctx->all_next->all_prev = ctx->all_prev;
    } else {
        g_all_conns_tail = ctx->all_prev;
    }
    ctx->all_prev = NULL;
    ctx->all_next = NULL;
    ctx->in_all_list = false;
}

/* Takes ownership of the handle even if context allocation fails. */
static conn_ctx_t *new_conn(uv_tcp_t *handle, config_t *cfg, role_e role) {
    conn_ctx_t *ctx = calloc(1, sizeof(conn_ctx_t));
    if (ctx == NULL) {
        perror("calloc failed for connection context");
        close_tcp(handle, on_handle_closed_free_handle, cfg->raw);
        return NULL;
    }

    ctx->handle = handle;
    ctx->role = role;
    ctx->cfg = cfg;
    handle->data = ctx;
    all_conns_add(ctx);
    configure_tcp_socket(handle, cfg->keepalive);
    return ctx;
}

static void link_peers(conn_ctx_t *a, conn_ctx_t *b) {
    a->peer = (uv_stream_t *)b->handle;
    b->peer = (uv_stream_t *)a->handle;
}

static void idle_push_back(conn_ctx_t *ctx) {
    if (ctx->in_idle_queue) {
        return;
    }
    ctx->idle_prev = g_listener.idle_tail;
    ctx->idle_next = NULL;
    if (g_listener.idle_tail != NULL) {
        g_listener.idle_tail->idle_next = ctx;
    } else {
        g_listener.idle_head = ctx;
    }
    g_listener.idle_tail = ctx;
    ctx->in_idle_queue = true;
    g_listener.idle_count++;
}

static void idle_remove(conn_ctx_t *ctx) {
    if (!ctx->in_idle_queue) {
        return;
    }
    if (ctx->idle_prev != NULL) {
        ctx->idle_prev->idle_next = ctx->idle_next;
    } else {
        g_listener.idle_head = ctx->idle_next;
    }
    if (ctx->idle_next != NULL) {
        ctx->idle_next->idle_prev = ctx->idle_prev;
    } else {
        g_listener.idle_tail = ctx->idle_prev;
    }
    ctx->idle_prev = NULL;
    ctx->idle_next = NULL;
    ctx->in_idle_queue = false;
    if (g_listener.idle_count > 0) {
        g_listener.idle_count--;
    }
}

static conn_ctx_t *idle_pop_front(void) {
    conn_ctx_t *ctx = g_listener.idle_head;
    if (ctx != NULL) {
        idle_remove(ctx);
    }
    return ctx;
}

/* --- Connection Timers & Close Lifecycle --- */
static void conn_stop_timer(conn_ctx_t *ctx) {
    if (ctx->timer != NULL) {
        uv_timer_t *t = ctx->timer;
        ctx->timer = NULL;
        t->data = NULL;
        uv_timer_stop(t);
        safe_close_bare((uv_handle_t *)t, on_handle_closed_free_handle);
    }
}

static void on_conn_timeout(uv_timer_t *timer) {
    conn_ctx_t *ctx = timer->data;
    if (ctx == NULL || ctx->closing) {
        return;
    }
    fprintf(stderr, "[%s] Timeout in state hs=%d. Closing connection.\n",
            role_name(ctx->role), (int)ctx->hs);
    if (ctx->peer != NULL) {
        close_pair((uv_stream_t *)ctx->handle);
    } else {
        close_conn(ctx);
    }
}

static int conn_start_timer(conn_ctx_t *ctx, uint64_t timeout_ms) {
    conn_stop_timer(ctx);
    if (ctx->handle == NULL) {
        return UV_EINVAL;
    }
    uv_timer_t *t = malloc(sizeof(uv_timer_t));
    if (t == NULL) {
        return UV_ENOMEM;
    }
    int rc = uv_timer_init(uv_handle_get_loop((uv_handle_t *)ctx->handle), t);
    if (rc != 0) {
        free(t);
        return rc;
    }
    t->data = ctx;
    rc = uv_timer_start(t, on_conn_timeout, timeout_ms, 0);
    if (rc != 0) {
        t->data = NULL;
        uv_close((uv_handle_t *)t, on_handle_closed_free_handle);
        return rc;
    }
    ctx->timer = t;
    return 0;
}

static void on_closed(uv_handle_t *handle) {
    free(handle->data);
    free(handle);
}

static void discard_pending_data(conn_ctx_t *ctx) {
    free(ctx->pending_data);
    ctx->pending_data = NULL;
    ctx->pending_len = 0;
    ctx->pending_capacity = 0;
}

static void close_conn_internal(conn_ctx_t *ctx, bool reset) {
    if (ctx == NULL || ctx->closing) {
        return;
    }
    ctx->closing = true;
    ctx->reading = false;

    uv_loop_t *loop = (ctx->handle != NULL)
        ? uv_handle_get_loop((uv_handle_t *)ctx->handle)
        : uv_default_loop();

    conn_stop_timer(ctx);

    if (ctx->pending_connect != NULL) {
        async_connect_t *attempt = ctx->pending_connect;
        ctx->pending_connect = NULL;
        async_connect_cancel(attempt);
    }

    discard_pending_data(ctx);

    idle_remove(ctx);

    if (ctx->counted_pending_auth) {
        ctx->counted_pending_auth = false;
        if (g_listener.pending_auth_count > 0) {
            g_listener.pending_auth_count--;
        }
    }

    all_conns_remove(ctx);

    if (ctx->peer != NULL) {
        uv_stream_t *peer = ctx->peer;
        ctx->peer = NULL;
        if (peer->data != NULL) {
            conn_ctx_t *peer_ctx = peer->data;
            if (peer_ctx->peer == (uv_stream_t *)ctx->handle) {
                peer_ctx->peer = NULL;
            }
        }
    }

    /* libuv cannot reset a stream on which uv_shutdown has been requested. */
    if (ctx->handle != NULL) {
        close_tcp(ctx->handle, on_closed, reset && !ctx->write_shutdown_sent);
    }

    pool_state_e pstate = ctx->pool_state;
    ctx->pool_state = POOL_NONE;
    switch (pstate) {
    case POOL_CONNECTING:
        if (g_fwd.connecting_count > 0) {
            g_fwd.connecting_count--;
        }
        if (!g_fwd.stopping) {
            forwarder_on_failure();
        }
        break;
    case POOL_IDLE:
        if (g_fwd.idle_count > 0) {
            g_fwd.idle_count--;
        }
        if (!g_fwd.stopping) {
            forwarder_on_failure();
        }
        break;
    case POOL_ESTABLISHED:
        g_fwd.established_count--;
        if (g_fwd.stopping) {
            break;
        }
        if (ctx->cfg->raw && reset) {
            if (uv_now(loop) - ctx->established_at >= STABLE_CONNECTION_MS) {
                g_fwd.consecutive_failures = 0;
            }
            forwarder_on_failure();
        } else {
            if (ctx->cfg->raw) {
                g_fwd.consecutive_failures = 0;
            }
            forwarder_replenish(loop);
        }
        break;
    case POOL_NONE:
    default:
        break;
    }
}

static void close_conn(conn_ctx_t *ctx) {
    close_conn_internal(ctx, false);
}

static void close_pair(uv_stream_t *stream) {
    if (stream == NULL) {
        return;
    }
    if (stream->data == NULL) {
        safe_close_bare((uv_handle_t *)stream, on_handle_closed_free_handle);
        return;
    }
    conn_ctx_t *ctx = stream->data;
    uv_stream_t *peer = ctx->peer;
    ctx->peer = NULL;

    conn_ctx_t *peer_ctx = peer != NULL ? peer->data : NULL;
    if (peer_ctx != NULL) {
        peer_ctx->peer = NULL;
    }

    /* Preserve FIN for a drained relay and propagate terminal errors as resets. */
    bool reset = ctx->cfg->raw &&
        !(peer_ctx != NULL && ctx->write_shutdown_done && peer_ctx->write_shutdown_done);

    /* Release the raw slot only after both sockets have been closed. */
    if (ctx->cfg->raw && ctx->pool_state == POOL_ESTABLISHED && peer_ctx != NULL) {
        conn_ctx_t *slot = ctx;
        ctx = peer_ctx;
        peer_ctx = slot;
    }
    close_conn_internal(ctx, reset);
    close_conn_internal(peer_ctx, reset);
    if (peer != NULL && peer_ctx == NULL) {
        safe_close_bare((uv_handle_t *)peer, on_handle_closed_free_handle);
    }
}

/* --- Reading Helpers --- */
static void alloc_cb(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf) {
    conn_ctx_t *ctx = handle->data;
    size_t sz = suggested_size;
    if (sz == 0) {
        sz = 4096u;
    } else if (sz > ALLOC_MAX_SIZE) {
        sz = ALLOC_MAX_SIZE;
    }
    if (ctx->cfg->raw && ctx->role == ROLE_L_FWD_IDLE) {
        size_t remaining = ctx->cfg->pre_read_limit - ctx->pending_len;
        if (sz > remaining) {
            sz = remaining;
        }
    }
    buf->base = malloc(sz);
    if (buf->base == NULL) {
        perror("malloc failed in alloc_cb");
        buf->len = 0;
        return;
    }
    buf->len = sz;
}

static int start_reading(conn_ctx_t *ctx) {
    if (ctx == NULL || ctx->closing || ctx->handle == NULL ||
        uv_is_closing((uv_handle_t *)ctx->handle)) {
        return UV_EINVAL;
    }
    if (ctx->reading || ctx->read_eof || ctx->read_paused_for_write ||
        ctx->read_paused_for_preread) {
        return 0;
    }
    int rc = uv_read_start((uv_stream_t *)ctx->handle, alloc_cb, forward_read);
    if (rc == 0) {
        ctx->reading = true;
    } else {
        log_uv_error(rc, "uv_read_start");
    }
    return rc;
}

static void stop_reading(conn_ctx_t *ctx) {
    if (ctx == NULL || !ctx->reading || ctx->handle == NULL ||
        uv_is_closing((uv_handle_t *)ctx->handle)) {
        return;
    }
    uv_read_stop((uv_stream_t *)ctx->handle);
    ctx->reading = false;
}

/* --- Zero-Copy & Buffered Write Helpers --- */
static void after_write(uv_write_t *req, int status) {
    write_req_t *wr = (write_req_t *)req;
    uv_stream_t *dest = req->handle;
    bool close_on_complete = wr->close_on_complete;
    size_t alloc_len = wr->alloc_len;

    free(wr->alloc_base);
    free(wr);

    if (dest == NULL || uv_is_closing((uv_handle_t *)dest)) {
        return;
    }

    conn_ctx_t *dest_ctx = dest->data;
    dest_ctx->retained_write_bytes -= alloc_len;

    if (status < 0) {
        if (status != UV_ECANCELED) {
            log_uv_error(status, "write failed");
        }
        close_pair(dest);
        return;
    }

    if (close_on_complete) {
        close_pair(dest);
        return;
    }

    if (dest_ctx->peer != NULL && !uv_is_closing((uv_handle_t *)dest_ctx->peer)) {
        conn_ctx_t *src_ctx = dest_ctx->peer->data;
        if (src_ctx != NULL && src_ctx->read_paused_for_write && !src_ctx->closing &&
            src_ctx->hs == HS_NONE &&
            dest_ctx->retained_write_bytes <= WRITE_LOW_WATERMARK) {
            src_ctx->read_paused_for_write = false;
            if (start_reading(src_ctx) != 0) {
                close_pair((uv_stream_t *)src_ctx->handle);
            }
        }
    }
}

static int stream_write_owned(conn_ctx_t *dest_ctx, char *alloc_base, size_t alloc_len,
                              char *data, size_t len, bool close_on_complete) {
    uv_stream_t *dest = (uv_stream_t *)dest_ctx->handle;
    if (dest == NULL || uv_is_closing((uv_handle_t *)dest) || len == 0) {
        free(alloc_base);
        return UV_EINVAL;
    }
    if (dest_ctx->closing || dest_ctx->write_shutdown_sent) {
        free(alloc_base);
        return UV_EPIPE;
    }

    write_req_t *wr = malloc(sizeof(write_req_t));
    if (wr == NULL) {
        perror("malloc failed for write_req_t");
        free(alloc_base);
        close_pair(dest);
        return UV_ENOMEM;
    }

    wr->alloc_base = alloc_base;
    wr->alloc_len = alloc_len;
    wr->buf = uv_buf_init(data, (unsigned int)len);
    wr->close_on_complete = close_on_complete;

    int rc = uv_write(&wr->req, dest, &wr->buf, 1, after_write);
    if (rc != 0) {
        log_uv_error(rc, "uv_write failed synchronously");
        free(wr->alloc_base);
        free(wr);
        close_pair(dest);
        return rc;
    }
    dest_ctx->retained_write_bytes += alloc_len;
    return 0;
}

static int stream_write_copy(conn_ctx_t *dest_ctx, const void *data, size_t len,
                             bool close_on_complete) {
    uv_stream_t *dest = (uv_stream_t *)dest_ctx->handle;
    if (dest == NULL || uv_is_closing((uv_handle_t *)dest) || len == 0) {
        return UV_EINVAL;
    }
    char *copy = malloc(len);
    if (copy == NULL) {
        perror("malloc failed for write buffer");
        close_pair(dest);
        return UV_ENOMEM;
    }
    memcpy(copy, data, len);
    return stream_write_owned(dest_ctx, copy, len, copy, len, close_on_complete);
}

static int forward_data(conn_ctx_t *src, char *alloc_base, size_t alloc_len,
                        char *data, size_t len) {
    conn_ctx_t *dest = src->peer->data;
    int rc = stream_write_owned(dest, alloc_base, alloc_len, data, len, false);
    if (rc != 0) {
        if (!src->closing) {
            close_pair((uv_stream_t *)src->handle);
        }
    } else if (dest->retained_write_bytes >= WRITE_HIGH_WATERMARK) {
        src->read_paused_for_write = true;
        stop_reading(src);
    }
    return rc;
}

static int flush_pending_data(conn_ctx_t *src) {
    if (src->pending_len == 0) {
        return 0;
    }
    char *data = src->pending_data;
    size_t len = src->pending_len;
    size_t capacity = src->pending_capacity;
    src->pending_data = NULL;
    src->pending_len = 0;
    src->pending_capacity = 0;
    return forward_data(src, data, capacity, data, len);
}

static bool start_relay(conn_ctx_t *a, conn_ctx_t *b) {
    if (start_reading(a) != 0 || start_reading(b) != 0) {
        close_pair((uv_stream_t *)a->handle);
        return false;
    }
    return true;
}

/* --- Reusable Dual-Stack Async Connect Helper (P1-7) --- */
static void all_connects_add(async_connect_t *attempt) {
    if (attempt->in_list) {
        return;
    }
    attempt->prev = g_all_connects_tail;
    attempt->next = NULL;
    if (g_all_connects_tail != NULL) {
        g_all_connects_tail->next = attempt;
    } else {
        g_all_connects_head = attempt;
    }
    g_all_connects_tail = attempt;
    attempt->in_list = true;
}

static void all_connects_remove(async_connect_t *attempt) {
    if (!attempt->in_list) {
        return;
    }
    if (attempt->prev != NULL) {
        attempt->prev->next = attempt->next;
    } else {
        g_all_connects_head = attempt->next;
    }
    if (attempt->next != NULL) {
        attempt->next->prev = attempt->prev;
    } else {
        g_all_connects_tail = attempt->prev;
    }
    attempt->prev = NULL;
    attempt->next = NULL;
    attempt->in_list = false;
}

static void maybe_free_connect_attempt(async_connect_t *attempt) {
    if (attempt == NULL) {
        return;
    }
    if (!attempt->gai_in_flight && !attempt->connect_in_flight && !attempt->timer_alive) {
        all_connects_remove(attempt);
        if (attempt->res != NULL) {
            uv_freeaddrinfo(attempt->res);
            attempt->res = NULL;
            attempt->cur = NULL;
        }
        free(attempt);
    }
}

static void on_connect_timer_closed(uv_handle_t *handle) {
    async_connect_t *attempt = handle->data;
    if (attempt != NULL) {
        attempt->timer_alive = false;
        maybe_free_connect_attempt(attempt);
    }
}

static void stop_connect_timer(async_connect_t *attempt) {
    if (attempt->timer_alive && !uv_is_closing((uv_handle_t *)&attempt->timer)) {
        uv_timer_stop(&attempt->timer);
        uv_close((uv_handle_t *)&attempt->timer, on_connect_timer_closed);
    }
}

static void async_connect_finish(async_connect_t *attempt, uv_tcp_t *handle, int status) {
    if (attempt->finished) {
        if (handle != NULL) {
            safe_close_bare((uv_handle_t *)handle, on_handle_closed_free_handle);
        }
        return;
    }
    attempt->finished = true;
    all_connects_remove(attempt);
    stop_connect_timer(attempt);

    if (attempt->gai_in_flight) {
        uv_cancel((uv_req_t *)&attempt->gai_req);
    }
    if (attempt->tcp_handle != NULL) {
        safe_close_bare((uv_handle_t *)attempt->tcp_handle, on_handle_closed_free_handle);
        attempt->tcp_handle = NULL;
    }
    if (attempt->res != NULL) {
        uv_freeaddrinfo(attempt->res);
        attempt->res = NULL;
        attempt->cur = NULL;
    }

    async_connect_cb cb = attempt->cb;
    void *ud = attempt->user_data;
    attempt->cb = NULL;
    attempt->user_data = NULL;

    if (cb != NULL) {
        cb(handle, status, ud);
    } else if (handle != NULL) {
        safe_close_bare((uv_handle_t *)handle, on_handle_closed_free_handle);
    }

    maybe_free_connect_attempt(attempt);
}

static void async_connect_cancel(async_connect_t *attempt) {
    attempt->cb = NULL;
    attempt->user_data = NULL;
    async_connect_finish(attempt, NULL, UV_ECANCELED);
}

static void on_async_tcp_connected(uv_connect_t *req, int status);

static void on_connect_timeout(uv_timer_t *timer) {
    async_connect_t *attempt = timer->data;
    if (attempt->tcp_handle != NULL && attempt->cur != NULL &&
        uv_now(attempt->loop) < attempt->deadline) {
        /* The connect callback advances after libuv cancels this request. */
        safe_close_bare((uv_handle_t *)attempt->tcp_handle, on_handle_closed_free_handle);
        return;
    }
    async_connect_finish(attempt, NULL, UV_ETIMEDOUT);
}

static void try_next_addr(async_connect_t *attempt) {
    while (attempt->cur != NULL) {
        uint64_t now = uv_now(attempt->loop);
        if (now >= attempt->deadline) {
            async_connect_finish(attempt, NULL, UV_ETIMEDOUT);
            return;
        }

        /* Divide the remaining time so one unresponsive address cannot exhaust it. */
        uint64_t delay = (attempt->deadline - now) / attempt->addresses_remaining;
        const struct sockaddr *addr = attempt->cur->ai_addr;
        attempt->cur = attempt->cur->ai_next;
        attempt->addresses_remaining--;

        uv_tcp_t *h = malloc(sizeof(uv_tcp_t));
        if (h == NULL) {
            async_connect_finish(attempt, NULL, UV_ENOMEM);
            return;
        }
        int rc = uv_tcp_init(attempt->loop, h);
        if (rc != 0) {
            free(h);
            attempt->last_err = rc;
            continue;
        }
        rc = uv_timer_start(&attempt->timer, on_connect_timeout, delay > 0 ? delay : 1, 0);
        if (rc != 0) {
            uv_close((uv_handle_t *)h, on_handle_closed_free_handle);
            async_connect_finish(attempt, NULL, rc);
            return;
        }
        attempt->conn_req.data = attempt;
        rc = uv_tcp_connect(&attempt->conn_req, h, addr, on_async_tcp_connected);
        if (rc != 0) {
            uv_close((uv_handle_t *)h, on_handle_closed_free_handle);
            attempt->last_err = rc;
            continue;
        }
        attempt->tcp_handle = h;
        attempt->connect_in_flight = true;
        return;
    }

    async_connect_finish(attempt, NULL,
                         attempt->last_err != 0 ? attempt->last_err : UV_ECONNREFUSED);
}

static void on_async_tcp_connected(uv_connect_t *req, int status) {
    async_connect_t *attempt = req->data;
    uv_tcp_t *h = attempt->tcp_handle;
    attempt->tcp_handle = NULL;
    attempt->connect_in_flight = false;

    if (attempt->finished) {
        maybe_free_connect_attempt(attempt);
        return;
    }

    if (uv_is_closing((uv_handle_t *)h)) {
        status = UV_ETIMEDOUT;
    }
    if (status == 0) {
        async_connect_finish(attempt, h, 0);
        return;
    }

    safe_close_bare((uv_handle_t *)h, on_handle_closed_free_handle);
    attempt->last_err = status;
    try_next_addr(attempt);
}

static void on_async_gai_resolved(uv_getaddrinfo_t *req, int status, struct addrinfo *res) {
    async_connect_t *attempt = req->data;
    attempt->gai_in_flight = false;

    if (attempt->finished) {
        if (res != NULL) {
            uv_freeaddrinfo(res);
        }
        maybe_free_connect_attempt(attempt);
        return;
    }

    if (status != 0 || res == NULL) {
        if (res != NULL) {
            uv_freeaddrinfo(res);
        }
        async_connect_finish(attempt, NULL, status != 0 ? status : UV_EAI_NONAME);
        return;
    }

    attempt->res = res;
    attempt->cur = res;
    for (const struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        attempt->addresses_remaining++;
    }
    try_next_addr(attempt);
}

static async_connect_t *async_connect_start(uv_loop_t *loop, const char *host,
                                            unsigned int port, uint64_t timeout_ms,
                                            async_connect_cb cb, void *user_data) {
    async_connect_t *attempt = calloc(1, sizeof(async_connect_t));
    if (attempt == NULL) {
        return NULL;
    }
    attempt->loop = loop;
    attempt->cb = cb;
    attempt->user_data = user_data;

    int rc = uv_timer_init(loop, &attempt->timer);
    if (rc != 0) {
        log_uv_error(rc, "uv_timer_init (async_connect)");
        free(attempt);
        return NULL;
    }
    attempt->timer.data = attempt;
    attempt->timer_alive = true;

    uv_update_time(loop);
    attempt->deadline = uv_now(loop) + timeout_ms;
    rc = uv_timer_start(&attempt->timer, on_connect_timeout, timeout_ms, 0);
    if (rc != 0) {
        log_uv_error(rc, "uv_timer_start (async_connect)");
        uv_close((uv_handle_t *)&attempt->timer, on_connect_timer_closed);
        return NULL;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", port);

    attempt->gai_req.data = attempt;
    attempt->gai_in_flight = true;
    all_connects_add(attempt);

    rc = uv_getaddrinfo(loop, &attempt->gai_req, on_async_gai_resolved, host, port_str, &hints);
    if (rc != 0) {
        log_uv_error(rc, "uv_getaddrinfo");
        attempt->gai_in_flight = false;
        attempt->finished = true;
        all_connects_remove(attempt);
        stop_connect_timer(attempt);
        maybe_free_connect_attempt(attempt);
        return NULL;
    }
    return attempt;
}

/* --- Forwarder: Target Server Connection --- */
static void send_server_connect_failure(conn_ctx_t *listener_ctx) {
    discard_pending_data(listener_ctx);
    uint8_t fail_sig = HANDSHAKE_FAIL;
    if (stream_write_copy(listener_ctx, &fail_sig, 1, true) != 0) {
        close_conn(listener_ctx);
    }
}

static void on_server_connected(uv_tcp_t *server_handle, int status, void *user_data) {
    conn_ctx_t *listener_ctx = user_data;

    if (listener_ctx == NULL || listener_ctx->closing || listener_ctx->handle == NULL ||
        uv_is_closing((uv_handle_t *)listener_ctx->handle)) {
        if (server_handle != NULL) {
            safe_close_bare((uv_handle_t *)server_handle, on_handle_closed_free_handle);
        }
        return;
    }

    listener_ctx->pending_connect = NULL;

    if (status != 0 || server_handle == NULL) {
        log_uv_error(status, "Failed to connect to target server");
        send_server_connect_failure(listener_ctx);
        return;
    }

    conn_ctx_t *server_ctx = new_conn(server_handle, listener_ctx->cfg, ROLE_F_SERVER);
    if (server_ctx == NULL) {
        send_server_connect_failure(listener_ctx);
        return;
    }

    link_peers(listener_ctx, server_ctx);
    listener_ctx->hs = HS_NONE;

    printf("[forwarder] Connected to server %s:%u (handle %p)\n",
           listener_ctx->cfg->server_ip, listener_ctx->cfg->server_port,
           (void *)server_handle);

    uint8_t ok_sig = HANDSHAKE_OK;
    if (stream_write_copy(listener_ctx, &ok_sig, 1, false) != 0) {
        return;
    }

    if (flush_pending_data(listener_ctx) != 0 || !start_relay(server_ctx, listener_ctx)) {
        return;
    }

    printf("[forwarder] Streaming started between listener and server.\n");
}

static void start_server_connect(conn_ctx_t *listener_ctx) {
    uv_loop_t *loop = uv_handle_get_loop((uv_handle_t *)listener_ctx->handle);
    printf("[forwarder] Attempting connection to server %s:%u...\n",
           listener_ctx->cfg->server_ip, listener_ctx->cfg->server_port);

    async_connect_t *attempt = async_connect_start(
        loop, listener_ctx->cfg->server_ip, listener_ctx->cfg->server_port,
        CONNECT_TIMEOUT_MS, on_server_connected, listener_ctx);

    if (attempt == NULL) {
        send_server_connect_failure(listener_ctx);
        return;
    }
    listener_ctx->pending_connect = attempt;
}

/* --- Half-Close Shutdown Callback (P1-3) --- */
static void on_shutdown(uv_shutdown_t *req, int status) {
    uv_stream_t *stream = req->handle;
    free(req);

    if (stream == NULL || uv_is_closing((uv_handle_t *)stream) || stream->data == NULL) {
        return;
    }
    if (status < 0) {
        if (status != UV_ECANCELED) {
            log_uv_error(status, "uv_shutdown failed");
        }
        close_pair(stream);
        return;
    }

    conn_ctx_t *ctx = stream->data;
    ctx->write_shutdown_done = true;

    conn_ctx_t *peer_ctx = (ctx->peer != NULL) ? ctx->peer->data : NULL;
    if (peer_ctx == NULL) {
        if (ctx->read_eof) {
            close_conn(ctx);
        }
    } else if (ctx->write_shutdown_done && peer_ctx->write_shutdown_done) {
        close_pair(stream);
    }
}

/* uv_shutdown sends FIN after all writes already submitted to the peer. */
static int propagate_eof(conn_ctx_t *src) {
    conn_ctx_t *dest = src->peer->data;
    int rc;
    if (dest == NULL || dest->closing || uv_is_closing((uv_handle_t *)src->peer)) {
        rc = UV_EPIPE;
    } else if (dest->write_shutdown_sent) {
        return 0;
    } else {
        uv_shutdown_t *req = malloc(sizeof(uv_shutdown_t));
        if (req == NULL) {
            rc = UV_ENOMEM;
        } else {
            rc = uv_shutdown(req, src->peer, on_shutdown);
            if (rc == 0) {
                dest->write_shutdown_sent = true;
                return 0;
            }
            free(req);
        }
    }
    log_uv_error(rc, "failed to propagate EOF");
    close_pair((uv_stream_t *)src->handle);
    return rc;
}

/* --- Forwarder Pool Management (P1-1) --- */
static void forwarder_on_paired(conn_ctx_t *ctx) {
    if (ctx->pool_state == POOL_IDLE) {
        ctx->pool_state = POOL_ESTABLISHED;
        if (g_fwd.idle_count > 0) {
            g_fwd.idle_count--;
        }
        g_fwd.established_count++;
        if (!g_fwd.stopping) {
            forwarder_replenish(uv_handle_get_loop((uv_handle_t *)ctx->handle));
        }
    }
}

static void forwarder_connect_failed(void) {
    g_fwd.connecting_count--;
    forwarder_on_failure();
}

static void on_fwd_connected_to_listener(uv_tcp_t *listener_handle, int status, void *user_data) {
    (void)user_data;

    if (g_fwd.stopping) {
        if (g_fwd.connecting_count > 0) {
            g_fwd.connecting_count--;
        }
        if (listener_handle != NULL) {
            safe_close_bare((uv_handle_t *)listener_handle, on_handle_closed_free_handle);
        }
        return;
    }

    if (status != 0 || listener_handle == NULL) {
        log_uv_error(status, "failed to connect to listener");
        forwarder_connect_failed();
        return;
    }

    conn_ctx_t *ctx = new_conn(listener_handle, &g_cfg, ROLE_F_LISTENER);
    if (ctx == NULL) {
        forwarder_connect_failed();
        return;
    }

    ctx->hs = HS_F_WAIT_AUTH_CHALLENGE;
    ctx->pool_state = POOL_CONNECTING;

    if (conn_start_timer(ctx, AUTH_TIMEOUT_MS) != 0 || start_reading(ctx) != 0) {
        close_conn(ctx);
        return;
    }

    printf("[forwarder] Connected to listener %s:%u (handle %p). Authenticating...\n",
           g_cfg.listener_ip, g_cfg.listener_port, (void *)listener_handle);
}

static void on_raw_listener_connected(uv_tcp_t *handle, int status, void *user_data) {
    conn_ctx_t *server = user_data;
    server->pending_connect = NULL;

    if (status != 0 || handle == NULL) {
        log_uv_error(status, "failed to connect to listener");
        close_conn_internal(server, true);
        return;
    }

    conn_ctx_t *listener = new_conn(handle, &g_cfg, ROLE_F_LISTENER);
    if (listener == NULL) {
        close_conn_internal(server, true);
        return;
    }

    link_peers(server, listener);
    server->pool_state = POOL_ESTABLISHED;
    server->established_at = uv_now(uv_handle_get_loop((uv_handle_t *)handle));
    g_fwd.connecting_count--;
    g_fwd.established_count++;

    if (start_relay(server, listener)) {
        printf("[forwarder] Raw relay established.\n");
    }
}

static void on_raw_server_connected(uv_tcp_t *handle, int status, void *user_data) {
    (void)user_data;
    if (status != 0 || handle == NULL) {
        log_uv_error(status, "Failed to connect to target server");
        forwarder_connect_failed();
        return;
    }

    conn_ctx_t *server = new_conn(handle, &g_cfg, ROLE_F_SERVER);
    if (server == NULL) {
        forwarder_connect_failed();
        return;
    }

    /* This slot stays reserved during the second dial. */
    server->pool_state = POOL_CONNECTING;
    printf("[forwarder] Attempting connection to listener %s:%u...\n",
           g_cfg.listener_ip, g_cfg.listener_port);
    server->pending_connect = async_connect_start(
        uv_handle_get_loop((uv_handle_t *)handle), g_cfg.listener_ip, g_cfg.listener_port,
        CONNECT_TIMEOUT_MS, on_raw_listener_connected, server);
    if (server->pending_connect == NULL) {
        close_conn_internal(server, true);
    }
}

static void forwarder_start_one_connect(uv_loop_t *loop) {
    if (g_fwd.stopping) {
        return;
    }
    const char *host = g_cfg.raw ? g_cfg.server_ip : g_cfg.listener_ip;
    unsigned int port = g_cfg.raw ? g_cfg.server_port : g_cfg.listener_port;
    printf("[forwarder] Attempting connection to %s %s:%u...\n",
           g_cfg.raw ? "server" : "listener", host, port);
    g_fwd.connecting_count++;

    async_connect_t *attempt = async_connect_start(
        loop, host, port, CONNECT_TIMEOUT_MS,
        g_cfg.raw ? on_raw_server_connected : on_fwd_connected_to_listener, NULL);
    if (attempt == NULL) {
        forwarder_connect_failed();
    }
}

static void forwarder_replenish(uv_loop_t *loop) {
    if (g_fwd.stopping) {
        return;
    }
    if (g_fwd.timer_init && uv_is_active((uv_handle_t *)&g_fwd.reconnect_timer)) {
        return;
    }
    while (!g_fwd.stopping &&
           g_fwd.connecting_count + (g_cfg.raw ? g_fwd.established_count : g_fwd.idle_count)
               < g_fwd.pool_size) {
        forwarder_start_one_connect(loop);
        if (g_fwd.timer_init && uv_is_active((uv_handle_t *)&g_fwd.reconnect_timer)) {
            break;
        }
    }
}

static void on_reconnect_timer(uv_timer_t *timer) {
    if (g_fwd.stopping) {
        return;
    }
    forwarder_replenish(timer->loop);
}

static void forwarder_on_failure(void) {
    if (g_fwd.stopping || !g_fwd.timer_init) {
        return;
    }
    if (uv_is_active((uv_handle_t *)&g_fwd.reconnect_timer)) {
        return;
    }

    unsigned int shift = g_fwd.consecutive_failures;
    if (shift > 7u) {
        shift = 7u;
    }
    uint64_t base_delay = (uint64_t)BACKOFF_INITIAL_MS << shift;
    if (base_delay > BACKOFF_MAX_MS) {
        base_delay = BACKOFF_MAX_MS;
    }

    if (g_fwd.consecutive_failures < 32u) {
        g_fwd.consecutive_failures++;
    }

    uint32_t rnd = 0;
    if (uv_random(NULL, NULL, &rnd, sizeof(rnd), 0, NULL) != 0) {
        rnd = (uint32_t)uv_hrtime();
    }
    /* Jitter in range [0.75, 1.25] of base_delay */
    uint64_t half_span = base_delay / 4u;
    uint64_t delay_ms = base_delay;
    if (half_span > 0) {
        uint64_t offset = (uint64_t)rnd % (2u * half_span + 1u);
        delay_ms = base_delay - half_span + offset;
    }
    if (delay_ms < 10u) {
        delay_ms = 10u;
    }

    printf("[forwarder] Scheduling reconnect in %llu ms (attempt %u).\n",
           (unsigned long long)delay_ms, g_fwd.consecutive_failures);
    int rc = uv_timer_start(&g_fwd.reconnect_timer, on_reconnect_timer, delay_ms, 0);
    if (rc != 0) {
        log_uv_error(rc, "uv_timer_start (reconnect)");
        g_exit_code = EXIT_FAILURE;
        stop_process();
    }
}

/* --- Core Protocol & Zero-Copy Forwarding Read Loop --- */
static void preread_idle(conn_ctx_t *ctx, const uv_buf_t *buf, size_t len) {
    if (ctx->pending_data == NULL) {
        ctx->pending_capacity = ctx->cfg->pre_read_limit;
        ctx->pending_data = malloc(ctx->pending_capacity);
        if (ctx->pending_data == NULL) {
            perror("malloc failed for pre-read buffer");
            free(buf->base);
            close_pair((uv_stream_t *)ctx->handle);
            return;
        }
    }
    memcpy(ctx->pending_data + ctx->pending_len, buf->base, len);
    free(buf->base);
    ctx->pending_len += len;

    if (ctx->pending_len == ctx->cfg->pre_read_limit) {
        ctx->read_paused_for_preread = true;
        stop_reading(ctx);
    }
}

static void forward_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
    conn_ctx_t *ctx = stream->data;
    if (ctx == NULL || ctx->closing) {
        free(buf->base);
        if (ctx == NULL) {
            safe_close_bare((uv_handle_t *)stream, on_handle_closed_free_handle);
        }
        return;
    }

    if (nread == 0) {
        free(buf->base);
        return;
    }

    bool raw_idle = ctx->cfg->raw && ctx->role == ROLE_L_FWD_IDLE;
    if (nread < 0) {
        free(buf->base);
        ctx->reading = false;

        if (nread == UV_EOF && ctx->hs == HS_NONE && (raw_idle || ctx->peer != NULL)) {
            printf("[%s] Connection read EOF (half-close).\n", role_name(ctx->role));
            ctx->read_eof = true;
            if (!raw_idle) {
                propagate_eof(ctx);
            }
            return;
        }

        if (nread == UV_EOF) {
            printf("[%s] Connection closed by peer (EOF).\n", role_name(ctx->role));
        } else {
            log_uv_error((int)nread, "read error");
        }
        close_pair(stream);
        return;
    }

    size_t total = (size_t)nread;
    if (raw_idle) {
        preread_idle(ctx, buf, total);
        return;
    }
    size_t offset = 0;

    while (offset < total) {
        if (ctx->role == ROLE_L_FWD_IDLE) {
            fprintf(stderr, "[listener] Unexpected %zu bytes from idle forwarder %p. Closing.\n",
                    total - offset, (void *)stream);
            free(buf->base);
            close_conn(ctx);
            return;
        }

        if (ctx->hs == HS_L_WAIT_AUTH) {
            size_t need = AUTH_CLIENT_RESPONSE_LEN - ctx->auth_buf_len;
            size_t avail = total - offset;
            size_t take = (avail < need) ? avail : need;
            memcpy(ctx->auth_buf + ctx->auth_buf_len, buf->base + offset, take);
            ctx->auth_buf_len += take;
            offset += take;

            if (ctx->auth_buf_len < AUTH_CLIENT_RESPONSE_LEN) {
                continue;
            }

            if (memcmp(ctx->auth_buf, AUTH_MAGIC, AUTH_MAGIC_LEN) != 0) {
                fprintf(stderr, "[listener] Forwarder %p invalid auth magic. Rejecting.\n",
                        (void *)stream);
                stop_reading(ctx);
                uint8_t fail = AUTH_STATUS_FAIL;
                if (stream_write_copy(ctx, &fail, 1, true) != 0) {
                    close_conn(ctx);
                }
                free(buf->base);
                return;
            }

            const uint8_t *cli_nonce = ctx->auth_buf + AUTH_MAGIC_LEN;
            const uint8_t *cli_mac = cli_nonce + AUTH_NONCE_LEN;
            uint8_t expected_mac[AUTH_MAC_LEN];
            compute_auth_mac(ctx->cfg, AUTH_DOMAIN_FWD, ctx->server_nonce, cli_nonce, expected_mac);
            int bad_mac = ct_memcmp(cli_mac, expected_mac, AUTH_MAC_LEN);
            secure_zero(expected_mac, sizeof(expected_mac));

            if (bad_mac != 0) {
                fprintf(stderr, "[listener] Forwarder %p authentication failed. Rejecting.\n",
                        (void *)stream);
                stop_reading(ctx);
                uint8_t fail = AUTH_STATUS_FAIL;
                if (stream_write_copy(ctx, &fail, 1, true) != 0) {
                    close_conn(ctx);
                }
                free(buf->base);
                return;
            }

            if (g_listener.idle_count >= ctx->cfg->max_idle) {
                fprintf(stderr, "[listener] Max idle forwarders (%u) reached. Rejecting %p.\n",
                        ctx->cfg->max_idle, (void *)stream);
                stop_reading(ctx);
                uint8_t fail = AUTH_STATUS_FAIL;
                if (stream_write_copy(ctx, &fail, 1, true) != 0) {
                    close_conn(ctx);
                }
                free(buf->base);
                return;
            }

            conn_stop_timer(ctx);
            if (ctx->counted_pending_auth) {
                ctx->counted_pending_auth = false;
                if (g_listener.pending_auth_count > 0) {
                    g_listener.pending_auth_count--;
                }
            }

            uint8_t ack[AUTH_SERVER_ACK_LEN];
            ack[0] = AUTH_STATUS_OK;
            compute_auth_mac(ctx->cfg, AUTH_DOMAIN_LST, cli_nonce, ctx->server_nonce, ack + 1);
            ctx->auth_buf_len = 0;

            if (stream_write_copy(ctx, ack, sizeof(ack), false) != 0) {
                free(buf->base);
                return;
            }

            ctx->role = ROLE_L_FWD_IDLE;
            ctx->hs = HS_NONE;
            idle_push_back(ctx);
            printf("[listener] Forwarder %p authenticated and added to idle queue (idle=%zu).\n",
                   (void *)stream, g_listener.idle_count);
            continue;
        }

        if (ctx->hs == HS_F_WAIT_AUTH_CHALLENGE) {
            size_t need = AUTH_SERVER_CHALLENGE_LEN - ctx->auth_buf_len;
            size_t avail = total - offset;
            size_t take = (avail < need) ? avail : need;
            memcpy(ctx->auth_buf + ctx->auth_buf_len, buf->base + offset, take);
            ctx->auth_buf_len += take;
            offset += take;

            if (ctx->auth_buf_len < AUTH_SERVER_CHALLENGE_LEN) {
                continue;
            }

            if (memcmp(ctx->auth_buf, AUTH_MAGIC, AUTH_MAGIC_LEN) != 0) {
                fprintf(stderr, "[forwarder] Invalid listener challenge magic. Closing.\n");
                free(buf->base);
                close_conn(ctx);
                return;
            }

            memcpy(ctx->server_nonce, ctx->auth_buf + AUTH_MAGIC_LEN, AUTH_NONCE_LEN);
            if (uv_random(NULL, NULL, ctx->client_nonce, AUTH_NONCE_LEN, 0, NULL) != 0) {
                fprintf(stderr, "[forwarder] uv_random failed generating client nonce.\n");
                free(buf->base);
                close_conn(ctx);
                return;
            }

            uint8_t resp[AUTH_CLIENT_RESPONSE_LEN];
            memcpy(resp, AUTH_MAGIC, AUTH_MAGIC_LEN);
            memcpy(resp + AUTH_MAGIC_LEN, ctx->client_nonce, AUTH_NONCE_LEN);
            compute_auth_mac(ctx->cfg, AUTH_DOMAIN_FWD, ctx->server_nonce, ctx->client_nonce,
                             resp + AUTH_MAGIC_LEN + AUTH_NONCE_LEN);

            ctx->auth_buf_len = 0;
            ctx->hs = HS_F_WAIT_AUTH_ACK;

            if (stream_write_copy(ctx, resp, sizeof(resp), false) != 0) {
                free(buf->base);
                return;
            }
            continue;
        }

        if (ctx->hs == HS_F_WAIT_AUTH_ACK) {
            if (ctx->auth_buf_len == 0) {
                uint8_t status_byte = (uint8_t)buf->base[offset];
                if (status_byte == AUTH_STATUS_FAIL) {
                    fprintf(stderr, "[forwarder] Listener rejected authentication.\n");
                    free(buf->base);
                    close_conn(ctx);
                    return;
                }
                if (status_byte != AUTH_STATUS_OK) {
                    fprintf(stderr, "[forwarder] Unexpected auth status 0x%02X.\n", status_byte);
                    free(buf->base);
                    close_conn(ctx);
                    return;
                }
            }

            size_t need = AUTH_SERVER_ACK_LEN - ctx->auth_buf_len;
            size_t avail = total - offset;
            size_t take = (avail < need) ? avail : need;
            memcpy(ctx->auth_buf + ctx->auth_buf_len, buf->base + offset, take);
            ctx->auth_buf_len += take;
            offset += take;

            if (ctx->auth_buf_len < AUTH_SERVER_ACK_LEN) {
                continue;
            }

            uint8_t expected_srv_mac[AUTH_MAC_LEN];
            compute_auth_mac(ctx->cfg, AUTH_DOMAIN_LST, ctx->client_nonce, ctx->server_nonce,
                             expected_srv_mac);
            int bad_mac = ct_memcmp(ctx->auth_buf + 1, expected_srv_mac, AUTH_MAC_LEN);
            secure_zero(expected_srv_mac, sizeof(expected_srv_mac));
            ctx->auth_buf_len = 0;

            if (bad_mac != 0) {
                fprintf(stderr, "[forwarder] Listener server MAC verification failed.\n");
                free(buf->base);
                close_conn(ctx);
                return;
            }

            conn_stop_timer(ctx);
            ctx->hs = HS_F_WAIT_REQ;

            if (ctx->pool_state == POOL_CONNECTING) {
                ctx->pool_state = POOL_IDLE;
                if (g_fwd.connecting_count > 0) {
                    g_fwd.connecting_count--;
                }
                g_fwd.idle_count++;
                if (g_fwd.idle_count == g_fwd.pool_size) {
                    g_fwd.consecutive_failures = 0;
                    uv_timer_stop(&g_fwd.reconnect_timer);
                }
            }
            printf("[forwarder] Mutual authentication succeeded (handle %p). Ready.\n",
                   (void *)stream);
            continue;
        }

        if (ctx->hs == HS_L_WAIT_FWD_ACK) {
            uint8_t sig = (uint8_t)buf->base[offset++];
            conn_stop_timer(ctx);
            ctx->hs = HS_NONE;

            if (sig != HANDSHAKE_OK) {
                fprintf(stderr, "[listener] Forwarder handshake failed (0x%02X). Closing pair.\n",
                        sig);
                free(buf->base);
                close_pair(stream);
                return;
            }

            if (ctx->peer == NULL || ctx->peer->data == NULL) {
                fprintf(stderr, "[listener] Client peer missing after handshake OK.\n");
                free(buf->base);
                close_pair(stream);
                return;
            }

            conn_ctx_t *client_ctx = ctx->peer->data;
            client_ctx->hs = HS_NONE;
            printf("[listener] Forwarder handshake OK. Starting client stream read.\n");
            if (start_reading(client_ctx) != 0) {
                free(buf->base);
                close_pair(stream);
                return;
            }
            continue;
        }

        if (ctx->hs == HS_F_WAIT_REQ) {
            uint8_t sig = (uint8_t)buf->base[offset++];
            if (sig != HANDSHAKE_REQ) {
                fprintf(stderr, "[forwarder] Expected HANDSHAKE_REQ (0x01), got 0x%02X.\n", sig);
                free(buf->base);
                close_conn(ctx);
                return;
            }

            printf("[forwarder] Received HANDSHAKE_REQ (0x01) on handle %p.\n", (void *)stream);
            stop_reading(ctx);
            ctx->hs = HS_F_WAIT_SRV_CONN;
            forwarder_on_paired(ctx);

            size_t rem = total - offset;
            if (rem > 0) {
                ctx->pending_data = malloc(rem);
                if (ctx->pending_data == NULL) {
                    perror("malloc failed for pipelined handshake bytes");
                    free(buf->base);
                    close_conn(ctx);
                    return;
                }
                memcpy(ctx->pending_data, buf->base + offset, rem);
                ctx->pending_len = rem;
                ctx->pending_capacity = rem;
            }
            free(buf->base);
            start_server_connect(ctx);
            return;
        }

        if (ctx->hs == HS_NONE && ctx->peer != NULL) {
            forward_data(ctx, buf->base, buf->len, buf->base + offset, total - offset);
            return;
        }

        fprintf(stderr, "[%s] Discarding %zu bytes in unexpected state (hs=%d).\n",
                role_name(ctx->role), total - offset, (int)ctx->hs);
        free(buf->base);
        return;
    }

    free(buf->base);
}

/* --- Listener: Accept New Connections --- */
static void on_listener_new_conn(uv_stream_t *server_stream, int status) {
    if (status < 0) {
        log_uv_error(status, "new connection error");
        return;
    }
    if (g_listener.stopping) {
        return;
    }

    role_e listener_role = (role_e)(uintptr_t)server_stream->data;
    uv_loop_t *loop = uv_handle_get_loop((uv_handle_t *)server_stream);
    config_t *cfg = uv_loop_get_data(loop);

    uv_tcp_t *conn_handle = malloc(sizeof(uv_tcp_t));
    if (conn_handle == NULL) {
        perror("malloc failed for new connection handle");
        /* Leaving the connection pending in libuv would stall the listening socket. */
        g_exit_code = EXIT_FAILURE;
        stop_process();
        return;
    }
    int rc = uv_tcp_init(loop, conn_handle);
    if (rc != 0) {
        log_uv_error(rc, "uv_tcp_init (new conn)");
        free(conn_handle);
        g_exit_code = EXIT_FAILURE;
        stop_process();
        return;
    }
    rc = uv_accept(server_stream, (uv_stream_t *)conn_handle);
    if (rc != 0) {
        log_uv_error(rc, "uv_accept failed");
        uv_close((uv_handle_t *)conn_handle, on_handle_closed_free_handle);
        return;
    }

    if (listener_role == ROLE_L_FWD_IDLE && cfg->raw &&
        g_listener.idle_count >= cfg->max_idle) {
        fprintf(stderr, "[listener] Max idle forwarders (%u) reached. Rejecting %p.\n",
                cfg->max_idle, (void *)conn_handle);
        close_tcp(conn_handle, on_handle_closed_free_handle, true);
        return;
    }

    if (listener_role == ROLE_L_FWD_IDLE && !cfg->raw &&
        g_listener.pending_auth_count >= MAX_PENDING_AUTH) {
        fprintf(stderr, "[listener] Too many pending auth connections (%zu). Dropping.\n",
                g_listener.pending_auth_count);
        uv_close((uv_handle_t *)conn_handle, on_handle_closed_free_handle);
        return;
    }

    conn_ctx_t *conn_ctx = new_conn(conn_handle, cfg, listener_role);
    if (conn_ctx == NULL) {
        return;
    }

    if (listener_role == ROLE_L_FWD_IDLE) {
        if (cfg->raw) {
            if (start_reading(conn_ctx) != 0) {
                close_pair((uv_stream_t *)conn_handle);
                return;
            }
            idle_push_back(conn_ctx);
            printf("[listener] Raw forwarder %p added to idle queue (idle=%zu).\n",
                   (void *)conn_handle, g_listener.idle_count);
            return;
        }

        conn_ctx->role = ROLE_L_FWD_AUTH;
        conn_ctx->hs = HS_L_WAIT_AUTH;
        conn_ctx->counted_pending_auth = true;
        g_listener.pending_auth_count++;

        if (uv_random(NULL, NULL, conn_ctx->server_nonce, AUTH_NONCE_LEN, 0, NULL) != 0) {
            fprintf(stderr, "[listener] uv_random failed generating server nonce.\n");
            close_conn(conn_ctx);
            return;
        }

        uint8_t challenge[AUTH_SERVER_CHALLENGE_LEN];
        memcpy(challenge, AUTH_MAGIC, AUTH_MAGIC_LEN);
        memcpy(challenge + AUTH_MAGIC_LEN, conn_ctx->server_nonce, AUTH_NONCE_LEN);

        if (stream_write_copy(conn_ctx, challenge, sizeof(challenge), false) != 0) {
            return;
        }
        if (conn_start_timer(conn_ctx, AUTH_TIMEOUT_MS) != 0 || start_reading(conn_ctx) != 0) {
            close_conn(conn_ctx);
            return;
        }
        printf("[listener] Forwarder %p connected; challenge sent.\n", (void *)conn_handle);
    } else {
        conn_ctx_t *fwd_ctx = idle_pop_front();
        if (fwd_ctx == NULL) {
            fprintf(stderr, "[listener] No idle forwarder available for client %p. Closing.\n",
                    (void *)conn_handle);
            close_conn(conn_ctx);
            return;
        }

        printf("[listener] Client %p paired with idle forwarder %p.\n",
               (void *)conn_handle, (void *)fwd_ctx->handle);

        link_peers(conn_ctx, fwd_ctx);
        fwd_ctx->role = ROLE_L_FWD_PAIRED;

        if (cfg->raw) {
            fwd_ctx->read_paused_for_preread = false;
            if (flush_pending_data(fwd_ctx) != 0 ||
                (fwd_ctx->read_eof && propagate_eof(fwd_ctx) != 0)) {
                return;
            }
            start_relay(conn_ctx, fwd_ctx);
            return;
        }

        fwd_ctx->hs = HS_L_WAIT_FWD_ACK;

        if (conn_start_timer(fwd_ctx, HANDSHAKE_TIMEOUT_MS) != 0) {
            close_pair((uv_stream_t *)conn_handle);
            return;
        }

        uint8_t req_sig = HANDSHAKE_REQ;
        if (stream_write_copy(fwd_ctx, &req_sig, 1, false) != 0) {
            return;
        }
        if (start_reading(fwd_ctx) != 0) {
            close_pair((uv_stream_t *)conn_handle);
        }
    }
}

/* --- Listener: Dual-Stack Bind & Startup --- */
static int bind_listener_socket(uv_loop_t *loop, const struct sockaddr *addr,
                                role_e role, uv_tcp_t **out_handle) {
    uv_tcp_t *handle = malloc(sizeof(uv_tcp_t));
    if (handle == NULL) {
        return UV_ENOMEM;
    }
    int rc = uv_tcp_init(loop, handle);
    if (rc != 0) {
        free(handle);
        return rc;
    }
    handle->data = (void *)(uintptr_t)role;

    rc = uv_tcp_bind(handle, addr, 0);
    if (rc == 0) {
        rc = uv_listen((uv_stream_t *)handle, BACKLOG, on_listener_new_conn);
    }
    if (rc != 0) {
        uv_close((uv_handle_t *)handle, on_handle_closed_free_handle);
        return rc;
    }

    *out_handle = handle;
    return 0;
}

static int start_listener(config_t *cfg, uv_loop_t *loop) {
    struct addrinfo hints = {
        .ai_flags = AI_PASSIVE,
        .ai_family = AF_UNSPEC,
        .ai_socktype = SOCK_STREAM,
        .ai_protocol = IPPROTO_TCP
    };
    uv_getaddrinfo_t gai_req = {0};
    int rc = uv_getaddrinfo(loop, &gai_req, NULL, cfg->listen_ip, NULL, &hints);
    if (rc != 0) {
        log_uv_error(rc, "uv_getaddrinfo (listener bind)");
        return -1;
    }

    int last_err = UV_EADDRNOTAVAIL;
    unsigned int last_port = cfg->forwarder_port;
    for (struct addrinfo *ai = gai_req.addrinfo; ai != NULL; ai = ai->ai_next) {
        in_port_t *port;
        if (ai->ai_family == AF_INET) {
            port = &((struct sockaddr_in *)ai->ai_addr)->sin_port;
        } else if (ai->ai_family == AF_INET6) {
            port = &((struct sockaddr_in6 *)ai->ai_addr)->sin6_port;
        } else {
            continue;
        }

        uv_tcp_t *forwarders = NULL;
        last_port = cfg->forwarder_port;
        *port = htons((uint16_t)last_port);
        last_err = bind_listener_socket(loop, ai->ai_addr, ROLE_L_FWD_IDLE, &forwarders);
        if (last_err != 0) {
            continue;
        }

        last_port = cfg->client_port;
        *port = htons((uint16_t)last_port);
        last_err = bind_listener_socket(loop, ai->ai_addr, ROLE_L_CLIENT,
                                        &g_listener.client_listener);
        if (last_err == 0) {
            g_listener.fwd_listener = forwarders;
            break;
        }
        uv_close((uv_handle_t *)forwarders, on_handle_closed_free_handle);
    }
    if (gai_req.addrinfo != NULL) {
        uv_freeaddrinfo(gai_req.addrinfo);
    }

    if (last_err != 0) {
        fprintf(stderr, "[listener] Failed to bind %s:%u.\n", cfg->listen_ip, last_port);
        log_uv_error(last_err, "failed to bind/listen");
        return -1;
    }

    printf("[listener] Listening for Forwarders on %s:%u\n",
           cfg->listen_ip, cfg->forwarder_port);
    printf("[listener] Listening for Clients on %s:%u\n",
           cfg->listen_ip, cfg->client_port);
    printf("[listener] Ready (max_idle=%u).\n", cfg->max_idle);
    return 0;
}

/* --- Signal Handling & Graceful Shutdown (Both Modes) --- */
static void close_signal_handles(void) {
    if (g_sigint_init) {
        uv_signal_stop(&g_sigint);
        safe_close_bare((uv_handle_t *)&g_sigint, NULL);
        g_sigint_init = false;
    }
    if (g_sigterm_init) {
        uv_signal_stop(&g_sigterm);
        safe_close_bare((uv_handle_t *)&g_sigterm, NULL);
        g_sigterm_init = false;
    }
}

static void stop_process(void) {
    close_signal_handles();

    if (g_cfg.is_listener) {
        g_listener.stopping = true;
        if (g_listener.fwd_listener != NULL) {
            safe_close_bare((uv_handle_t *)g_listener.fwd_listener, on_handle_closed_free_handle);
            g_listener.fwd_listener = NULL;
        }
        if (g_listener.client_listener != NULL) {
            safe_close_bare((uv_handle_t *)g_listener.client_listener, on_handle_closed_free_handle);
            g_listener.client_listener = NULL;
        }
    } else {
        g_fwd.stopping = true;
        if (g_fwd.timer_init) {
            uv_timer_stop(&g_fwd.reconnect_timer);
            safe_close_bare((uv_handle_t *)&g_fwd.reconnect_timer, NULL);
            g_fwd.timer_init = false;
        }
    }

    while (g_all_conns_head != NULL) {
        close_conn_internal(g_all_conns_head, g_cfg.raw);
    }

    while (g_all_connects_head != NULL) {
        async_connect_cancel(g_all_connects_head);
    }
}

static void on_signal(uv_signal_t *handle, int signum) {
    (void)handle;
    if (g_listener.stopping || g_fwd.stopping) {
        return;
    }
    printf("\nReceived signal %d. Shutting down...\n", signum);
    stop_process();
}

static int init_signals(uv_loop_t *loop) {
    int rc = uv_signal_init(loop, &g_sigint);
    if (rc != 0) {
        log_uv_error(rc, "uv_signal_init (SIGINT)");
        return -1;
    }
    g_sigint_init = true;
    rc = uv_signal_start(&g_sigint, on_signal, SIGINT);
    if (rc != 0) {
        log_uv_error(rc, "uv_signal_start (SIGINT)");
        close_signal_handles();
        return -1;
    }
    uv_unref((uv_handle_t *)&g_sigint);

    rc = uv_signal_init(loop, &g_sigterm);
    if (rc != 0) {
        log_uv_error(rc, "uv_signal_init (SIGTERM)");
        close_signal_handles();
        return -1;
    }
    g_sigterm_init = true;
    rc = uv_signal_start(&g_sigterm, on_signal, SIGTERM);
    if (rc != 0) {
        log_uv_error(rc, "uv_signal_start (SIGTERM)");
        close_signal_handles();
        return -1;
    }
    uv_unref((uv_handle_t *)&g_sigterm);
    return 0;
}

/* --- CLI Parsing & Secret Loading --- */
static void print_usage(FILE *out, const char *prog) {
    fprintf(out,
            "Usage (requires two running processes):\n\n"
            "  Listener Process:\n"
            "    %s -l --listen-ip <ip|host> --client-port <port> --forwarder-port <port>\n"
            "       [--secret <key> | --secret-file <path> | --raw] [--keepalive <sec>] [--max-idle <N>]\n"
            "       [--pre-read-limit <bytes>] (raw listener only)\n\n"
            "  Forwarder Process:\n"
            "    %s -f --listener-ip <ip|host> --listener-port <port> --server-ip <ip|host> --server-port <port>\n"
            "       [--secret <key> | --secret-file <path> | --raw] [--keepalive <sec>] [--pool-size <N>]\n\n"
            "Environment:\n"
            "  REMOTELISTEN_SECRET  Pre-shared secret fallback in authenticated mode (the default).\n\n"
            "Raw Mode (enable on both processes):\n"
            "  No peer authentication or remotelisten framing. Use a trusted or externally secured network.\n"
            "  --pool-size is the maximum number of concurrent sessions, including pre-connected slots.\n"
            "  --pre-read-limit accepts 1 to %u bytes per idle forwarder (default %u).\n\n"
            "Defaults:\n"
            "  --keepalive %u, --pool-size %u (max %u), --max-idle %u (max %u)\n\n",
            prog, prog, WRITE_HIGH_WATERMARK, DEFAULT_PRE_READ_LIMIT,
            15u, DEFAULT_POOL_SIZE, MAX_POOL_SIZE,
            DEFAULT_MAX_IDLE, MAX_IDLE_LIMIT);
}

static bool parse_uint_range(const char *str, unsigned int min_val,
                             unsigned int max_val, unsigned int *out) {
    if (str == NULL || str[0] < '0' || str[0] > '9') {
        return false;
    }
    char *endptr = NULL;
    errno = 0;
    unsigned long val = strtoul(str, &endptr, 10);
    if (errno != 0 || endptr == str || *endptr != '\0' ||
        val < min_val || val > max_val) {
        return false;
    }
    *out = (unsigned int)val;
    return true;
}

static bool load_secret_string(const char *s, config_t *cfg) {
    if (s == NULL) {
        return false;
    }
    size_t len = strlen(s);
    if (len == 0 || len > MAX_SECRET_LEN) {
        fprintf(stderr, "Error: Secret must be between 1 and %u bytes.\n", MAX_SECRET_LEN);
        return false;
    }
    cfg->secret = malloc(len);
    if (cfg->secret == NULL) {
        perror("malloc failed for secret");
        return false;
    }
    memcpy(cfg->secret, s, len);
    cfg->secret_len = len;
    return true;
}

static bool load_secret_file(const char *path, config_t *cfg) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "Error: Unable to open secret file '%s': %s\n",
                path, strerror(errno));
        return false;
    }

    /* Read one byte past the longest valid file, including its optional CRLF. */
    uint8_t buf[MAX_SECRET_LEN + 3u];
    size_t nread = fread(buf, 1, sizeof(buf), fp);
    int f_err = ferror(fp);
    fclose(fp);

    if (nread > 0 && buf[nread - 1] == '\n') {
        nread--;
    }
    if (nread > 0 && buf[nread - 1] == '\r') {
        nread--;
    }

    if (f_err != 0) {
        fprintf(stderr, "Error: Failed reading secret file '%s'.\n", path);
    } else if (nread > MAX_SECRET_LEN) {
        fprintf(stderr, "Error: Secret file exceeds %u bytes.\n", MAX_SECRET_LEN);
    } else if (nread == 0) {
        fprintf(stderr, "Error: Secret file '%s' is empty.\n", path);
    } else {
        cfg->secret = malloc(nread);
        if (cfg->secret == NULL) {
            perror("malloc failed for secret");
        } else {
            memcpy(cfg->secret, buf, nread);
            cfg->secret_len = nread;
        }
    }
    secure_zero(buf, sizeof(buf));
    return cfg->secret != NULL;
}

typedef enum {
    CLI_ERROR,
    CLI_HELP,
    CLI_RUN
} cli_result_t;

static cli_result_t parse_cli(int argc, char **argv, config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->keepalive = 15u;
    cfg->pool_size = DEFAULT_POOL_SIZE;
    cfg->max_idle = DEFAULT_MAX_IDLE;
    cfg->pre_read_limit = DEFAULT_PRE_READ_LIMIT;

    int mode_flag = 0; /* 0=none, 1=listener, 2=forwarder */
    const char *secret_arg = NULL;
    const char *secret_file_arg = NULL;
    bool used_listener_opt = false;
    bool used_forwarder_opt = false;
    bool used_pre_read_limit = false;

    enum {
        OPT_LISTEN_IP = 256,
        OPT_CLIENT_PORT,
        OPT_FORWARDER_PORT,
        OPT_MAX_IDLE,
        OPT_LISTENER_IP,
        OPT_LISTENER_PORT,
        OPT_SERVER_IP,
        OPT_SERVER_PORT,
        OPT_SECRET_FILE,
        OPT_RAW,
        OPT_PRE_READ_LIMIT
    };

    static const struct option long_opts[] = {
        {"help",           no_argument,       0, 'h'},
        {"keepalive",      required_argument, 0, 'k'},
        {"secret",         required_argument, 0, 's'},
        {"secret-file",    required_argument, 0, OPT_SECRET_FILE},
        {"raw",            no_argument,       0, OPT_RAW},
        {"pool-size",      required_argument, 0, 'p'},
        {"listen-ip",      required_argument, 0, OPT_LISTEN_IP},
        {"listen-host",    required_argument, 0, OPT_LISTEN_IP},
        {"client-port",    required_argument, 0, OPT_CLIENT_PORT},
        {"forwarder-port", required_argument, 0, OPT_FORWARDER_PORT},
        {"max-idle",       required_argument, 0, OPT_MAX_IDLE},
        {"pre-read-limit", required_argument, 0, OPT_PRE_READ_LIMIT},
        {"listener-ip",    required_argument, 0, OPT_LISTENER_IP},
        {"listener-host",  required_argument, 0, OPT_LISTENER_IP},
        {"listener-port",  required_argument, 0, OPT_LISTENER_PORT},
        {"server-ip",      required_argument, 0, OPT_SERVER_IP},
        {"server-host",    required_argument, 0, OPT_SERVER_IP},
        {"server-port",    required_argument, 0, OPT_SERVER_PORT},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "lfhk:s:p:", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'h':
            print_usage(stdout, argv[0]);
            return CLI_HELP;
        case 'l':
            if (mode_flag != 0) {
                fprintf(stderr, "Error: Cannot use -l and -f together.\n");
                return CLI_ERROR;
            }
            mode_flag = 1;
            cfg->is_listener = true;
            break;
        case 'f':
            if (mode_flag != 0) {
                fprintf(stderr, "Error: Cannot use -l and -f together.\n");
                return CLI_ERROR;
            }
            mode_flag = 2;
            cfg->is_listener = false;
            break;
        case 'k':
            if (!parse_uint_range(optarg, 0u, UINT_MAX, &cfg->keepalive)) {
                fprintf(stderr, "Error: Invalid keepalive value '%s'.\n", optarg);
                return CLI_ERROR;
            }
            break;
        case 's':
            secret_arg = optarg;
            break;
        case OPT_SECRET_FILE:
            secret_file_arg = optarg;
            break;
        case OPT_RAW:
            cfg->raw = true;
            break;
        case 'p':
            used_forwarder_opt = true;
            if (!parse_uint_range(optarg, 1u, MAX_POOL_SIZE, &cfg->pool_size)) {
                fprintf(stderr, "Error: --pool-size must be between 1 and %u.\n",
                        MAX_POOL_SIZE);
                return CLI_ERROR;
            }
            break;
        case OPT_LISTEN_IP:
            used_listener_opt = true;
            cfg->listen_ip = optarg;
            break;
        case OPT_CLIENT_PORT:
            used_listener_opt = true;
            if (!parse_uint_range(optarg, 1u, 65535u, &cfg->client_port)) {
                fprintf(stderr, "Error: Invalid --client-port '%s'.\n", optarg);
                return CLI_ERROR;
            }
            break;
        case OPT_FORWARDER_PORT:
            used_listener_opt = true;
            if (!parse_uint_range(optarg, 1u, 65535u, &cfg->forwarder_port)) {
                fprintf(stderr, "Error: Invalid --forwarder-port '%s'.\n", optarg);
                return CLI_ERROR;
            }
            break;
        case OPT_MAX_IDLE:
            used_listener_opt = true;
            if (!parse_uint_range(optarg, 1u, MAX_IDLE_LIMIT, &cfg->max_idle)) {
                fprintf(stderr, "Error: --max-idle must be between 1 and %u.\n",
                        MAX_IDLE_LIMIT);
                return CLI_ERROR;
            }
            break;
        case OPT_PRE_READ_LIMIT:
            used_listener_opt = true;
            used_pre_read_limit = true;
            if (!parse_uint_range(optarg, 1u, WRITE_HIGH_WATERMARK, &cfg->pre_read_limit)) {
                fprintf(stderr, "Error: --pre-read-limit must be between 1 and %u bytes.\n",
                        WRITE_HIGH_WATERMARK);
                return CLI_ERROR;
            }
            break;
        case OPT_LISTENER_IP:
            used_forwarder_opt = true;
            cfg->listener_ip = optarg;
            break;
        case OPT_LISTENER_PORT:
            used_forwarder_opt = true;
            if (!parse_uint_range(optarg, 1u, 65535u, &cfg->listener_port)) {
                fprintf(stderr, "Error: Invalid --listener-port '%s'.\n", optarg);
                return CLI_ERROR;
            }
            break;
        case OPT_SERVER_IP:
            used_forwarder_opt = true;
            cfg->server_ip = optarg;
            break;
        case OPT_SERVER_PORT:
            used_forwarder_opt = true;
            if (!parse_uint_range(optarg, 1u, 65535u, &cfg->server_port)) {
                fprintf(stderr, "Error: Invalid --server-port '%s'.\n", optarg);
                return CLI_ERROR;
            }
            break;
        case '?':
        default:
            print_usage(stderr, argv[0]);
            return CLI_ERROR;
        }
    }

    if (optind < argc) {
        fprintf(stderr, "Error: Unexpected positional argument '%s'.\n", argv[optind]);
        return CLI_ERROR;
    }

    if (mode_flag == 0) {
        fprintf(stderr, "Error: Must specify either -l (listener) or -f (forwarder).\n");
        print_usage(stderr, argv[0]);
        return CLI_ERROR;
    }

    if (cfg->is_listener && used_forwarder_opt) {
        fprintf(stderr, "Error: Forwarder-only options cannot be used with -l.\n");
        return CLI_ERROR;
    }
    if (!cfg->is_listener && used_listener_opt) {
        fprintf(stderr, "Error: Listener-only options cannot be used with -f.\n");
        return CLI_ERROR;
    }
    if (used_pre_read_limit && !cfg->raw) {
        fprintf(stderr, "Error: --pre-read-limit requires --raw.\n");
        return CLI_ERROR;
    }

    if (cfg->is_listener) {
        if (cfg->listen_ip == NULL || cfg->listen_ip[0] == '\0' ||
            cfg->client_port == 0 || cfg->forwarder_port == 0) {
            fprintf(stderr, "Error: Listener requires --listen-ip, --client-port, and --forwarder-port.\n");
            return CLI_ERROR;
        }
        if (cfg->client_port == cfg->forwarder_port) {
            fprintf(stderr, "Error: --client-port and --forwarder-port cannot be equal.\n");
            return CLI_ERROR;
        }
    } else {
        if (cfg->listener_ip == NULL || cfg->listener_ip[0] == '\0' ||
            cfg->server_ip == NULL || cfg->server_ip[0] == '\0' ||
            cfg->listener_port == 0 || cfg->server_port == 0) {
            fprintf(stderr, "Error: Forwarder requires --listener-ip, --listener-port, --server-ip, and --server-port.\n");
            return CLI_ERROR;
        }
    }

    if (secret_arg != NULL && secret_file_arg != NULL) {
        fprintf(stderr, "Error: Cannot use --secret and --secret-file together.\n");
        return CLI_ERROR;
    }
    if (cfg->raw) {
        return CLI_RUN;
    }

    if (secret_arg != NULL) {
        if (!load_secret_string(secret_arg, cfg)) {
            return CLI_ERROR;
        }
    } else if (secret_file_arg != NULL) {
        if (!load_secret_file(secret_file_arg, cfg)) {
            return CLI_ERROR;
        }
    } else {
        const char *env_secret = getenv("REMOTELISTEN_SECRET");
        if (env_secret == NULL || env_secret[0] == '\0') {
            fprintf(stderr, "Error: Authentication secret required (--secret, --secret-file, or REMOTELISTEN_SECRET).\n");
            return CLI_ERROR;
        }
        if (!load_secret_string(env_secret, cfg)) {
            return CLI_ERROR;
        }
    }

    return CLI_RUN;
}

/* --- Main Entry Point --- */
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);

    cli_result_t cli_result = parse_cli(argc, argv, &g_cfg);
    if (cli_result != CLI_RUN) {
        return cli_result == CLI_HELP ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    uv_loop_t *loop = uv_default_loop();
    if (loop == NULL) {
        fprintf(stderr, "Error: Failed to initialize default event loop.\n");
        secure_zero(g_cfg.secret, g_cfg.secret_len);
        free(g_cfg.secret);
        return EXIT_FAILURE;
    }
    uv_loop_set_data(loop, &g_cfg);

    if (init_signals(loop) != 0) {
        g_exit_code = EXIT_FAILURE;
    } else if (g_cfg.is_listener) {
        if (start_listener(&g_cfg, loop) != 0) {
            g_exit_code = EXIT_FAILURE;
        }
    } else {
        g_fwd.pool_size = g_cfg.pool_size;
        int rc = uv_timer_init(loop, &g_fwd.reconnect_timer);
        if (rc != 0) {
            log_uv_error(rc, "uv_timer_init (reconnect)");
            g_exit_code = EXIT_FAILURE;
        } else {
            g_fwd.timer_init = true;
            printf("[forwarder] Starting with pool_size=%zu.\n", g_fwd.pool_size);
            forwarder_replenish(loop);
        }
    }

    if (g_exit_code == EXIT_SUCCESS) {
        printf("Starting event loop...\n");
        int run_status = uv_run(loop, UV_RUN_DEFAULT);
        printf("Event loop finished (run_status=%d).\n", run_status);
    }

    stop_process();
    uv_run(loop, UV_RUN_DEFAULT);
    int close_status = uv_loop_close(loop);
    if (close_status != 0) {
        log_uv_error(close_status, "uv_loop_close");
        g_exit_code = EXIT_FAILURE;
    }

    secure_zero(g_cfg.secret, g_cfg.secret_len);
    free(g_cfg.secret);
    g_cfg.secret = NULL;
    g_cfg.secret_len = 0;

    printf("Exiting (close_status=%d).\n", close_status);
    return g_exit_code;
}
