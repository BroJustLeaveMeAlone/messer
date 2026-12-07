/*
 * Sockets for WebAssembly programs (messer build --wasm).
 *
 * WASI preview 1 can't open connections, so Messer's runner
 * (runtime/messer_wasi.mjs) gives the program sockets itself, through one
 * imported function, messer.net: the program's thread waits while the
 * runner's main thread does the work with Node.js's net and dgram. Such a
 * program runs under that runner only.
 *
 * Below is the part of the BSD socket API the runtime (messer_rt.h) and the
 * TLS glue (messer_tls.c) use, on top of it. A socket is a number the runner
 * hands out; an address is "ip port" text, as the runner reads it; errors
 * are this file's own MSR_WN_E* codes (EPIPE keeps its usual 32).
 */
#ifndef MESSER_WASI_NET_H
#define MESSER_WASI_NET_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef MSR_WN_NO_HOST /* no sockets: every call fails (the TLS glue of programs without the network) */
static inline int32_t msr_wn_host(int32_t op, int32_t a, int32_t b, int32_t c, const void *in, int32_t inlen, void *out, int32_t outcap) {
    (void)op, (void)a, (void)b, (void)c, (void)in, (void)inlen, (void)out, (void)outcap;
    return -12; /* MSR_WN_EOTHER */
}
#else
__attribute__((import_module("messer"), import_name("net"))) int32_t msr_wn_host(int32_t op, int32_t a, int32_t b, int32_t c,
                                                                                    const void *in, int32_t inlen, void *out,
                                                                                    int32_t outcap);
#endif

/* the runner's operations (the same numbers are in messer_wasi.mjs) */
enum {
    MSR_WN_SOCKET = 1, MSR_WN_CONNECT, MSR_WN_BIND, MSR_WN_LISTEN, MSR_WN_ACCEPT, MSR_WN_SEND, MSR_WN_RECV,
    MSR_WN_SENDTO, MSR_WN_RECVFROM, MSR_WN_CLOSE, MSR_WN_SHUTDOWN, MSR_WN_SOCKNAME, MSR_WN_PEERNAME,
    MSR_WN_RESOLVE, MSR_WN_POLL, MSR_WN_SOERROR, MSR_WN_NODELAY, MSR_WN_ROOTS
};
/* errors */
enum {
    MSR_WN_EWOULDBLOCK = 1, MSR_WN_EINPROGRESS, MSR_WN_EADDRINUSE, MSR_WN_ETIMEDOUT, MSR_WN_ECONNREFUSED,
    MSR_WN_ECONNRESET, MSR_WN_EACCES, MSR_WN_EHOSTUNREACH, MSR_WN_ENETUNREACH, MSR_WN_ENOTCONN, MSR_WN_ENOTFOUND,
    MSR_WN_EOTHER, MSR_WN_EADDRNOTAVAIL, MSR_WN_EPIPE = 32
};
#define MSR_WN_AF_INET 2
#define MSR_WN_AF_INET6 10
#define MSR_WN_POLLIN 1
#define MSR_WN_POLLOUT 4

#ifdef _REENTRANT
static _Thread_local int msr_wn_err;
#else
static int msr_wn_err;
#endif

struct msr_wn_addr { /* the family first, as in a sockaddr */
    uint16_t family;
    uint16_t port;
    char ip[60];
};
struct msr_wn_addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    size_t ai_addrlen;
    char *ai_canonname;
    struct msr_wn_addr *ai_addr;
    struct msr_wn_addrinfo *ai_next;
};
struct msr_wn_pollfd {
    int fd;
    short events, revents;
};

static inline int msr_wn_ret(int32_t r) {
    if (r >= 0) return r;
    msr_wn_err = -r;
    return -1;
}
static inline int msr_wn_errno(void) { return msr_wn_err; }

static inline int msr_wn_socket(int family, int type, int protocol) {
    (void)protocol;
    return msr_wn_ret(msr_wn_host(MSR_WN_SOCKET, family == MSR_WN_AF_INET6 ? 6 : 4, type, 0, NULL, 0, NULL, 0));
}
/* "ip port" */
static inline int msr_wn_text(const void *sa, char *buf, size_t n) {
    const struct msr_wn_addr *a = sa;
    return snprintf(buf, n, "%s %u", a->ip, (unsigned)a->port);
}
static inline int msr_wn_connect(int s, const void *sa, int len) {
    (void)len;
    char t[80];
    int n = msr_wn_text(sa, t, sizeof t);
    return msr_wn_ret(msr_wn_host(MSR_WN_CONNECT, s, 0, 0, t, n, NULL, 0));
}
static inline int msr_wn_bind(int s, const void *sa, int len) {
    (void)len;
    char t[80];
    int n = msr_wn_text(sa, t, sizeof t);
    return msr_wn_ret(msr_wn_host(MSR_WN_BIND, s, 0, 0, t, n, NULL, 0));
}
static inline int msr_wn_listen(int s, int backlog) { return msr_wn_ret(msr_wn_host(MSR_WN_LISTEN, s, backlog, 0, NULL, 0, NULL, 0)); }
static inline int msr_wn_accept(int s, void *sa, int *len) {
    (void)sa, (void)len;
    return msr_wn_ret(msr_wn_host(MSR_WN_ACCEPT, s, 0, 0, NULL, 0, NULL, 0));
}
static inline int msr_wn_send(int s, const char *buf, int n, int flags) {
    (void)flags;
    return msr_wn_ret(msr_wn_host(MSR_WN_SEND, s, 0, 0, buf, n, NULL, 0));
}
static inline int msr_wn_recv(int s, char *buf, int n, int flags) {
    (void)flags;
    return msr_wn_ret(msr_wn_host(MSR_WN_RECV, s, 0, 0, NULL, 0, buf, n));
}
static inline int msr_wn_sendto(int s, const char *buf, int n, int flags, const void *sa, int len) {
    (void)flags, (void)len;
    char *in = malloc((size_t)n + 80);
    if (!in) return msr_wn_ret(-MSR_WN_EOTHER);
    int tl = msr_wn_text(sa, in, 80);
    memcpy(in + tl, buf, (size_t)n);
    int r = msr_wn_ret(msr_wn_host(MSR_WN_SENDTO, s, tl, 0, in, tl + n, NULL, 0));
    free(in);
    return r;
}
static inline void msr_wn_parse(const char *t, void *sa) {
    struct msr_wn_addr *a = sa;
    memset(a, 0, sizeof *a);
    const char *sp = strrchr(t, ' ');
    size_t n = sp ? (size_t)(sp - t) : strlen(t);
    if (n >= sizeof a->ip) n = sizeof a->ip - 1;
    memcpy(a->ip, t, n);
    a->port = sp ? (uint16_t)atoi(sp + 1) : 0;
    a->family = strchr(a->ip, ':') ? MSR_WN_AF_INET6 : MSR_WN_AF_INET;
}
/* the sender's "ip port" comes in the first 64 bytes, then the packet */
static inline int msr_wn_recvfrom(int s, char *buf, int n, int flags, void *sa, int *len) {
    (void)flags;
    char *out = malloc((size_t)n + 64);
    if (!out) return msr_wn_ret(-MSR_WN_EOTHER);
    int r = msr_wn_ret(msr_wn_host(MSR_WN_RECVFROM, s, 0, 0, NULL, 0, out, n + 64));
    if (r >= 0) {
        out[63] = 0;
        if (sa) msr_wn_parse(out, sa);
        if (len) *len = (int)sizeof(struct msr_wn_addr);
        memcpy(buf, out + 64, (size_t)r);
    }
    free(out);
    return r;
}
static inline int msr_wn_close(int s) { return msr_wn_ret(msr_wn_host(MSR_WN_CLOSE, s, 0, 0, NULL, 0, NULL, 0)); }
static inline int msr_wn_shutdown(int s) { return msr_wn_ret(msr_wn_host(MSR_WN_SHUTDOWN, s, 0, 0, NULL, 0, NULL, 0)); }
static inline int msr_wn_name(int op, int s, void *sa, int *len) {
    char t[80];
    int r = msr_wn_ret(msr_wn_host(op, s, 0, 0, NULL, 0, t, (int32_t)sizeof t - 1));
    if (r < 0) return -1;
    t[r] = 0;
    msr_wn_parse(t, sa);
    if (len) *len = (int)sizeof(struct msr_wn_addr);
    return 0;
}
static inline int msr_wn_getsockname(int s, void *sa, int *len) { return msr_wn_name(MSR_WN_SOCKNAME, s, sa, len); }
static inline int msr_wn_getpeername(int s, void *sa, int *len) { return msr_wn_name(MSR_WN_PEERNAME, s, sa, len); }

/* the runner answers one address a line: "4 1.2.3.4" or "6 ::1" */
static inline int msr_wn_getaddrinfo(const char *host, const char *serv, const struct msr_wn_addrinfo *hints,
                                     struct msr_wn_addrinfo **res) {
    *res = NULL;
    char out[4096];
    int passive = hints && (hints->ai_flags & 1);
    int r = msr_wn_host(MSR_WN_RESOLVE, passive, 0, 0, host ? host : "", host ? (int32_t)strlen(host) : 0, out, (int32_t)sizeof out - 1);
    if (r < 0) {
        msr_wn_ret(r);
        return 1;
    }
    out[r] = 0;
    struct msr_wn_addrinfo **tail = res;
    for (char *line = out; *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        if (line[0] && line[1] == ' ') {
            struct msr_wn_addrinfo *a = calloc(1, sizeof *a);
            struct msr_wn_addr *sa = calloc(1, sizeof *sa);
            if (!a || !sa) break;
            sa->family = line[0] == '6' ? MSR_WN_AF_INET6 : MSR_WN_AF_INET;
            sa->port = serv ? (uint16_t)atoi(serv) : 0;
            snprintf(sa->ip, sizeof sa->ip, "%s", line + 2);
            a->ai_family = sa->family;
            a->ai_socktype = hints ? hints->ai_socktype : 1;
            a->ai_addrlen = sizeof *sa;
            a->ai_addr = sa;
            *tail = a;
            tail = &a->ai_next;
        }
        if (!end) break;
        line = end + 1;
    }
    return *res ? 0 : 1;
}
static inline void msr_wn_freeaddrinfo(struct msr_wn_addrinfo *a) {
    while (a) {
        struct msr_wn_addrinfo *next = a->ai_next;
        free(a->ai_addr);
        free(a);
        a = next;
    }
}
static inline int msr_wn_getnameinfo(const void *sa, int len, char *host, unsigned long hn, char *serv, unsigned long sn, int flags) {
    (void)len, (void)flags;
    const struct msr_wn_addr *a = sa;
    if (host && hn) snprintf(host, hn, "%s", a->ip);
    if (serv && sn) snprintf(serv, sn, "%u", (unsigned)a->port);
    return 0;
}
static inline int msr_wn_poll(struct msr_wn_pollfd *fds, unsigned long n, int ms) {
    int32_t in[64], out[32];
    if (n > 32) n = 32;
    for (unsigned long i = 0; i < n; i++) {
        in[2 * i] = fds[i].fd;
        in[2 * i + 1] = fds[i].events;
    }
    int r = msr_wn_ret(msr_wn_host(MSR_WN_POLL, (int32_t)n, ms, 0, in, (int32_t)(8 * n), out, (int32_t)(4 * n)));
    for (unsigned long i = 0; i < n; i++) fds[i].revents = r >= 0 ? (short)out[i] : 0;
    return r;
}
static inline int msr_wn_getsockopt(int s, int level, int opt, char *val, int *len) {
    (void)level, (void)opt;
    int e = msr_wn_host(MSR_WN_SOERROR, s, 0, 0, NULL, 0, NULL, 0);
    if (val && len && *len >= (int)sizeof(int)) memcpy(val, &e, sizeof e);
    return 0;
}
static inline int msr_wn_setsockopt(int s, int level, int opt, const char *val, int len) {
    (void)val, (void)len;
    if (level == 6 && opt == 1) msr_wn_host(MSR_WN_NODELAY, s, 0, 0, NULL, 0, NULL, 0); /* TCP_NODELAY */
    return 0;
}
static inline const char *msr_wn_strerror(int e) {
    switch (e) {
    case MSR_WN_ECONNREFUSED: return "connection refused";
    case MSR_WN_ECONNRESET: return "connection reset by the other side";
    case MSR_WN_ETIMEDOUT: return "timed out";
    case MSR_WN_EADDRINUSE: return "address already in use";
    case MSR_WN_EACCES: return "permission denied";
    case MSR_WN_EHOSTUNREACH: return "no route to host";
    case MSR_WN_ENETUNREACH: return "network unreachable";
    case MSR_WN_ENOTCONN: return "not connected";
    case MSR_WN_EADDRNOTAVAIL: return "address not available";
    case MSR_WN_EPIPE: return "the other side closed the connection";
    default: return "network error";
    }
}
#endif
