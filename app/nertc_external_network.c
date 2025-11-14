/*  nertc_external_network.c  */
#include "nertc_external_network.h"
#include <rtdevice.h>
#include <dfs_posix.h>
#include <string.h>
#include <stdio.h>
#include <rtdbg.h>

#define TAG         "NeRtcExternalNetwork"
#define TCP_RECV_EVT (1<<0)
#define UDP_RECV_EVT (1<<1)

/* ---------- 内部上下文 ---------- */
typedef struct {
    nertc_sdk_ext_net_handle_t ops;          /* 对外函数表 */
    rt_event_t  tcp_evt;
    rt_event_t  udp_evt;
    rt_mutex_t  tcp_mtx;
    rt_mutex_t  udp_mtx;
    rt_uint8_t *tcp_buf;
    rt_size_t   tcp_len;
    rt_size_t   tcp_cap;
    struct {
        rt_uint8_t *data;
        rt_size_t   len;
    } udp_node[16];
    rt_uint8_t  udp_head, udp_tail;
    int         udp_timeout_ms;
} nertc_enet_t;

static nertc_enet_t *g_inst = RT_NULL;

/* ---------- 工具 ---------- */
static inline void _lock(rt_mutex_t m)   { rt_mutex_take(m, RT_WAITING_FOREVER); }
static inline void _unlock(rt_mutex_t m) { rt_mutex_release(m); }

#include <webclient.h>

typedef struct {
    struct webclient_session *session;
    int                       status_code;
    char                     *body;          /* 一次性读完保存 */
    size_t                    body_len;
} http_impl_t;

typedef struct {
    int  fd;                 /* socket 描述符 */
} tcp_impl_t;

typedef struct {
    int  fd;                    /* socket 描述符 */
    struct sockaddr_in peer;    /* 记录“已连接”对端地址 */
    int  timeout_ms;            /* 接收超时，由 set_socket_opt_udp 设置 */
} udp_impl_t;

static void *http_create(void)
{
    http_impl_t *h = rt_calloc(1, sizeof(http_impl_t));
    if (!h) return RT_NULL;
    h->session = webclient_session_create(1024);
    if (!h->session) {
        rt_free(h);
        return RT_NULL;
    }
    rt_kprintf("nertc_external_network http_create success\n");
    return h;
}

static void http_destroy(void *handle)
{
    if (!handle) return;
    http_impl_t *h = (http_impl_t *)handle;
    if (h->session) webclient_close(h->session);
    if (h->body)    rt_free(h->body);
    rt_free(h);
}

static void http_set_header(void *handle, const char *key, const char *value)
{
    if (!handle || !key || !value) return;
    http_impl_t *h = (http_impl_t *)handle;
    webclient_header_fields_add(h->session, "%s: %s\r\n", key, value);
}

static int http_open(void *handle, const char *method,
                     const char *url, const char *content, size_t length)
{
    if (!handle || !url || !method) return 0;
    http_impl_t *h = (http_impl_t *)handle;

    /* 如果有正文，先补头 */
    if (content && length > 0) {
        webclient_header_fields_add(h->session, "Content-Length: %d\r\n", length);
        /* 缺省表单格式，也可外部通过 set_header 覆盖 */
        webclient_header_fields_add(h->session,
                                    "Content-Type: application/x-www-form-urlencoded\r\n");
    }

    int resp = 0;
    if (rt_strcasecmp(method, "POST") == 0)
        resp = webclient_post(h->session, url, content, length);
    else
        resp = webclient_get(h->session, url);

    if (resp < 0) {
        rt_kprintf("webclient_%s failed %d", method, resp);
        return 0;
    }

    h->status_code = h->session->resp_status;

    /* 一次性把 body 读完 */
    h->body_len = webclient_content_length_get(h->session);
    if (h->body_len) {
        h->body = rt_malloc(h->body_len + 1);
        if (h->body) {
            int total = 0, rd;
            while (total < (int)h->body_len) {
                rd = webclient_read(h->session,
                                    (char *)h->body + total,
                                    h->body_len - total);
                if (rd <= 0) break;
                total += rd;
            }
            h->body[total] = '\0';
            h->body_len = total;
        }
    }
    return 1;   /* success */
}

static void http_close(void *handle)
{
    /* webclient 的 close 由 destroy 统一做，这里空即可 */
}

static int http_status(void *handle)
{
    if (!handle) return -1;
    return ((http_impl_t *)handle)->status_code;
}

static const char *http_resp_hdr(void *handle, const char *key)
{
    /* webclient 未直接提供“按 key 取响应头”接口，先返回空串 */
    return "";
}

static size_t http_body_len(void *handle)
{
    if (!handle) return 0;
    return ((http_impl_t *)handle)->body_len;
}

static size_t http_body(void *handle, char *buffer, size_t buf_sz)
{
    if (!handle || !buffer) return 0;
    http_impl_t *h = (http_impl_t *)handle;
    size_t cp = h->body_len > buf_sz ? buf_sz : h->body_len;
    memcpy(buffer, h->body, cp);
    return cp;
}

/* ---------- tcp_create ---------- */
static void *tcp_create(void)
{
    tcp_impl_t *t = rt_calloc(1, sizeof(tcp_impl_t));
    if (!t) return RT_NULL;
    t->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (t->fd < 0) {
        rt_free(t);
        return RT_NULL;
    }
    return t;
}

/* ---------- tcp_destroy ---------- */
static void tcp_destroy(void *handle)
{
    if (!handle) return;
    tcp_impl_t *t = (tcp_impl_t *)handle;
    if (t->fd >= 0) closesocket(t->fd);
    rt_free(t);
}

/* ---------- tcp_set_opt ---------- */
static void tcp_set_opt(void *handle, int timeout_ms, int nonblock)
{
    if (!handle) return;
    tcp_impl_t *t = (tcp_impl_t *)handle;
    int fd = t->fd;

    /* 超时 */
    if (timeout_ms > 0) {
        struct timeval tv = { .tv_sec  = timeout_ms / 1000,
                              .tv_usec = (timeout_ms % 1000) * 1000 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }

    /* 非阻塞 */
    if (nonblock) {
        int flag = 1;
        ioctl(fd, FIONBIO, &flag);
    }
}

/* ---------- tcp_connect ---------- */
static int tcp_connect(void *handle, const char *host, int port)
{
    if (!handle || !host) return 0;
    tcp_impl_t *t = (tcp_impl_t *)handle;

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    inet_aton(host, &addr.sin_addr);          /* 先用简单方式，后续可 gethostbyname */

    return connect(t->fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 ? 1 : 0;
}

/* ---------- tcp_disconnect ---------- */
static void tcp_disconnect(void *handle)
{
    if (!handle) return;
    tcp_impl_t *t = (tcp_impl_t *)handle;
    closesocket(t->fd);
    t->fd = -1;        /* 防止重复关闭 */
}

/* ---------- tcp_send ---------- */
static int tcp_send(void *handle, const char *data, size_t len)
{
    if (!handle || !data) return -1;
    tcp_impl_t *t = (tcp_impl_t *)handle;
    return send(t->fd, data, len, 0);
}

/* ---------- tcp_recv ---------- */
static int tcp_recv(void *handle, char *buf, size_t buf_sz)
{
    if (!handle || !buf) return -1;
    tcp_impl_t *t = (tcp_impl_t *)handle;
    int rx = recv(t->fd, buf, buf_sz, 0);
    return rx < 0 ? -1 : rx;      /* 返回 -1 表示出错，>=0 为实际字节数 */
}

/* ---------- udp_create ---------- */
static void *udp_create(void)
{
    udp_impl_t *u = rt_calloc(1, sizeof(udp_impl_t));
    if (!u) return RT_NULL;
    u->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (u->fd < 0) {
        rt_free(u);
        return RT_NULL;
    }
    u->timeout_ms = 5000;          /* 默认 5 s */
    return u;
}

/* ---------- udp_destroy ---------- */
static void udp_destroy(void *handle)
{
    if (!handle) return;
    udp_impl_t *u = (udp_impl_t *)handle;
    if (u->fd >= 0) closesocket(u->fd);
    rt_free(u);
}

/* ---------- udp_set_socket_opt ---------- */
static void udp_set_opt(void *handle, int timeout_ms, int nonblock)
{
    if (!handle) return;
    udp_impl_t *u = (udp_impl_t *)handle;
    u->timeout_ms = timeout_ms;

    struct timeval tv = { .tv_sec  = timeout_ms / 1000,
                          .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(u->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (nonblock) {
        int flag = 1;
        ioctl(u->fd, FIONBIO, &flag);
    }
}

/* ---------- udp_connect ---------- */
static int udp_connect(void *handle, const char *host, int port)
{
    if (!handle || !host) return 0;
    udp_impl_t *u = (udp_impl_t *)handle;

    u->peer.sin_family = AF_INET;
    u->peer.sin_port   = htons(port);
    inet_aton(host, &u->peer.sin_addr);   /* 简易方式，后续可 gethostbyname */

    /* 打印对端 IP 和端口 */
    char ip_str[30];
    inet_ntop(AF_INET, &u->peer.sin_addr, ip_str, sizeof(ip_str));
    rt_kprintf("UDP connecting to %s:%d\n", ip_str, ntohs(u->peer.sin_port));

    /* lwIP 允许 connect UDP，后续可直接 send/recv */
    return connect(u->fd, (struct sockaddr *)&u->peer, sizeof(u->peer)) == 0 ? 1 : 0;
}

/* ---------- udp_disconnect ---------- */
static void udp_disconnect(void *handle)
{
    if (!handle) return;
    udp_impl_t *u = (udp_impl_t *)handle;
    /* 重新初始化为 0，表示“未连接” */
    memset(&u->peer, 0, sizeof(u->peer));
}

/* ---------- udp_send ---------- */
static int udp_send(void *handle, const char *data, size_t len)
{
    if (!handle || !data) return -1;
    udp_impl_t *u = (udp_impl_t *)handle;

    /* 使用 sendto 发送数据 */
    int sent = sendto(u->fd, data, len, 0,
                     (struct sockaddr *)&u->peer, sizeof(u->peer));
    
    /* 打印发送信息 */
    if (sent >= 0) {
        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &u->peer.sin_addr, ip_str, sizeof(ip_str));
        // printf("[UDP] send --> %s:%d | %ld bytes\n", 
        //        ip_str, ntohs(u->peer.sin_port), len);
    } else {
        printf("[UDP] sendto error, errno = %d\n", errno);
    }
    
    return sent;
}

/* ---------- udp_recv ---------- */
static int udp_recv(void *handle, char *buf, size_t buf_sz)
{
    if (!handle || !buf) return -1;
    udp_impl_t *u = (udp_impl_t *)handle;

    struct sockaddr_in from_addr;
    socklen_t fromlen = sizeof(from_addr);
    
    /* 使用 recvfrom 接收数据 */
    int ret = recvfrom(u->fd, buf, buf_sz, 0,
                     (struct sockaddr *)&from_addr, &fromlen);

    return ret;
}

/* ============================================================
 *                   单例初始化
 * ============================================================ */
static void _enet_ops_init(nertc_enet_t *thiz)
{
    thiz->ops.create_http          = http_create;
    thiz->ops.destroy_http         = http_destroy;
    thiz->ops.set_header           = http_set_header;
    thiz->ops.open                 = http_open;
    thiz->ops.close                = http_close;
    thiz->ops.get_status_code      = http_status;
    thiz->ops.get_response_header  = http_resp_hdr;
    thiz->ops.get_body_length      = http_body_len;
    thiz->ops.get_body             = http_body;

    thiz->ops.create_tcp           = tcp_create;
    thiz->ops.set_socket_opt_tcp   = tcp_set_opt;
    thiz->ops.destroy_tcp          = tcp_destroy;
    thiz->ops.connect_tcp          = tcp_connect;
    thiz->ops.disconnect_tcp       = tcp_disconnect;
    thiz->ops.send_tcp             = tcp_send;
    thiz->ops.recv_tcp             = tcp_recv;

    thiz->ops.create_udp           = udp_create;
    thiz->ops.set_socket_opt_udp   = udp_set_opt;
    thiz->ops.destroy_udp          = udp_destroy;
    thiz->ops.connect_udp          = udp_connect;
    thiz->ops.disconnect_udp       = udp_disconnect;
    thiz->ops.send_udp             = udp_send;
    thiz->ops.recv_udp             = udp_recv;
}

nertc_sdk_ext_net_handle_t *nertc_external_network_get_handle(void)
{
    if (g_inst) return &g_inst->ops;

    g_inst = rt_calloc(1, sizeof(*g_inst));
    RT_ASSERT(g_inst);

    g_inst->tcp_evt = rt_event_create("tcp_evt", RT_IPC_FLAG_FIFO);
    g_inst->udp_evt = rt_event_create("udp_evt", RT_IPC_FLAG_FIFO);
    g_inst->tcp_mtx = rt_mutex_create("tcp_mtx", RT_IPC_FLAG_FIFO);
    g_inst->udp_mtx = rt_mutex_create("udp_mtx", RT_IPC_FLAG_FIFO);
    RT_ASSERT(g_inst->tcp_evt && g_inst->udp_evt &&
              g_inst->tcp_mtx && g_inst->udp_mtx);

    g_inst->udp_timeout_ms = 5000;
    _enet_ops_init(g_inst);
    printf("NeRtcExternalNetwork singleton ready\n");
    return &g_inst->ops;
}

void nertc_external_network_destroy(void)
{
    if (!g_inst) return;
    rt_event_delete(g_inst->tcp_evt);
    rt_event_delete(g_inst->udp_evt);
    rt_mutex_delete(g_inst->tcp_mtx);
    rt_mutex_delete(g_inst->udp_mtx);
    rt_free(g_inst->tcp_buf);
    /* 释放 UDP 节点 */
    while (g_inst->udp_head != g_inst->udp_tail) {
        rt_free(g_inst->udp_node[g_inst->udp_head].data);
        g_inst->udp_head = (g_inst->udp_head + 1) % 16;
    }
    rt_free(g_inst);
    g_inst = RT_NULL;
}