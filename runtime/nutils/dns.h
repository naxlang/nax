#ifndef NAX_RUNTIME_NUTILS_DNS_H_
#define NAX_RUNTIME_NUTILS_DNS_H_
#include "runtime/nutils/string.h"
#include "runtime/processor.h"
#include "runtime/uv_compat.h"

typedef struct {
    char *host;
    struct addrinfo *res;
} dns_ctx_t;

static inline void on_dns_resolved_cb(uv_getaddrinfo_t *req, int status, struct addrinfo *res) {
    coroutine_t *co = req->data;
    DEBUGF("[on_dns_resolved_cb] co: %p, status: %d", co, status);

    if (status < 0) {
        rti_co_throw(co, rti_uv_errset(status));
    }

    dns_ctx_t *ctx = co->data;
    ctx->res = res;
    co_ready(co);
}

void uv_async_getaddrinfo_register(uv_getaddrinfo_t *req, dns_ctx_t *ctx) {
    DEBUGF("[uv_async_getaddrinfo_register] host is %s, co=%p", ctx->host, req->data);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC; // IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM; // TCP

    int result = uv_getaddrinfo(&global_loop, req, on_dns_resolved_cb, ctx->host, NULL, &hints);
    if (result) {
        DEBUGF("[uv_async_getaddrinfo_register] uv_getaddrinfo failed: %s, co=%p", uv_strerror(result), req->data);
        rti_co_throw(req->data, rti_uv_errset(result));
        co_ready(req->data);
        return;
    }
}

n_errable_vec_t rt_uv_dns_lookup(n_string_t host) {
    n_processor_t *p = processor_get();
    coroutine_t *co = coroutine_get();

    DEBUGF("[rt_uv_dns_lookup] start, host is %s, co=%p", (char *) rt_string_ref(&host), co);

    dns_ctx_t *ctx = mallocz(sizeof(dns_ctx_t));
    ctx->host = string_to_cstr(&host);

    uv_getaddrinfo_t *req = malloc(sizeof(uv_getaddrinfo_t));
    req->data = co;
    co->data = ctx;

    global_waiting_send(uv_async_getaddrinfo_register, req, ctx, 0);
    free(req);

    // Only now: the collector does not look at ctx, and would free what the list holds while the coroutine waits.
    n_vec_t ips = rt_vec_cap(string_rtype.hash, 0);
    for (struct addrinfo *current = ctx->res; current != NULL; current = current->ai_next) {
        char addr[INET6_ADDRSTRLEN] = {'\0'};
        if (current->ai_family == AF_INET) {
            uv_ip4_name((struct sockaddr_in *) current->ai_addr, addr, sizeof(addr));
        } else if (current->ai_family == AF_INET6) {
            uv_ip6_name((struct sockaddr_in6 *) current->ai_addr, addr, sizeof(addr));
        } else {
            continue;
        }

        n_string_t ip = rt_string_new((n_anyptr_t) addr);
        rt_vec_push(&ips, string_rtype.hash, &ip);
    }

    uv_freeaddrinfo(ctx->res);
    free(ctx->host);
    free(ctx);
    return rti_errable_vec(ips);
}

#endif //NAX_RUNTIME_NUTILS_DNS_H_
