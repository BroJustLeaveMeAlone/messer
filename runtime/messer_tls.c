/*
 * TLS for Messer's net module, on mbedTLS (runtime/vendor/mbedtls).
 *
 * Compiled with mbedTLS into the TLS library (build/messer_tls.o and
 * build/libmesser_mbedtls.a), which the compiler links only into programs that
 * use the network. Loading it fills msr_tls_hook (declared in messer_rt.h),
 * so the runtime itself never refers to mbedTLS: programs without TLS
 * neither link it nor wait for it to compile.
 *
 * The runtime gives a connected socket; this file does the handshake,
 * checks the certificate against the system's trusted roots (the Windows
 * certificate store, the usual CA bundle files on Linux, /etc/ssl/cert.pem on
 * macOS; SSL_CERT_FILE or a ca_file instead) and reads and writes through
 * the socket with timeouts. Errors are written to err as a sentence.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/gcm.h"
#include "mbedtls/md.h"
#include "mbedtls/pkcs5.h"
#include "mbedtls/net_sockets.h" /* its error codes only (MBEDTLS_NET_C is off) */
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <wincrypt.h>
typedef SOCKET tls_sock;
static int sock_err(void) { return WSAGetLastError(); }
#define SOCK_WOULD_BLOCK(e) ((e) == WSAEWOULDBLOCK)
#define SOCK_INTR(e) 0
#define POLL WSAPoll
#elif defined(__wasi__)
/* WebAssembly: the runner's sockets (messer_wasi_net.h); built without
   them (MSR_WN_NO_HOST) for programs that only hash and encrypt */
#include <pthread.h>
#include "messer_wasi_net.h"
typedef int tls_sock;
static int sock_err(void) { return msr_wn_errno(); }
#define SOCK_WOULD_BLOCK(e) ((e) == MSR_WN_EWOULDBLOCK)
#define SOCK_INTR(e) 0
#define POLL msr_wn_poll
#define pollfd msr_wn_pollfd
#define POLLIN MSR_WN_POLLIN
#define POLLOUT MSR_WN_POLLOUT
#define send msr_wn_send
#define recv msr_wn_recv
#else
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
typedef int tls_sock;
static int sock_err(void) { return errno; }
#define SOCK_WOULD_BLOCK(e) ((e) == EAGAIN || (e) == EWOULDBLOCK)
#define SOCK_INTR(e) ((e) == EINTR)
#define POLL poll
#endif
#ifdef __wasi__
#include <unistd.h> /* getentropy */
/* mbedTLS's randomness in WebAssembly (MBEDTLS_ENTROPY_HARDWARE_ALT in
   messer_tls_config.h): WASI's random_get, at most 256 bytes a call */
int mbedtls_hardware_poll(void *data, unsigned char *out, size_t len, size_t *olen) {
    (void)data;
    *olen = 0;
    while (*olen < len) {
        size_t n = len - *olen > 256 ? 256 : len - *olen;
        if (getentropy(out + *olen, n) != 0) return -1;
        *olen += n;
    }
    return 0;
}
#include "mbedtls/platform_time.h"
#include <time.h>
mbedtls_ms_time_t mbedtls_ms_time(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) return (mbedtls_ms_time_t)time(NULL) * 1000;
    return (mbedtls_ms_time_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
#endif
#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

/* the same struct as in messer_rt.h (keep them in step) */
typedef struct msr_tls_api {
    void *(*client)(intptr_t sock, const char *host, const char *ca_file, int verify, int64_t timeout_ms, char *err, size_t errn);
    void *(*server_conf)(const char *cert_file, const char *key_file, char *err, size_t errn);
    void *(*server)(void *conf, intptr_t sock, int64_t timeout_ms, char *err, size_t errn);
    int (*read)(void *c, char *buf, int n, int64_t timeout_ms, char *err, size_t errn);
    int (*write)(void *c, const char *buf, int n, int64_t timeout_ms, char *err, size_t errn);
    void (*close)(void *c);
    void (*free_conf)(void *conf);
    int (*handshake)(void *c, int64_t timeout_ms, char *err, size_t errn);
} msr_tls_api;
extern msr_tls_api *msr_tls_hook;

typedef struct {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf; /* a client's own; a server's is shared (sconf) */
    mbedtls_x509_crt ca;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context entropy;
    tls_sock sock;
    int64_t timeout_ms;
    int timed_out;
    int own_conf;
    void *server; /* a server's connection: the sconf_t it holds a count on */
} conn_t;

/* a TLS server's settings, counted: the listener holds one count and each
   connection another, so closing the listener while connections still run
   (or still wait for their handshake) frees nothing they use */
typedef struct {
    mbedtls_ssl_config conf;
    mbedtls_x509_crt cert;
    mbedtls_pk_context key;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context entropy;
    int refs;
} sconf_t;
static void sconf_release(sconf_t *s);

/* ---- once: PSA crypto and the system's trusted roots ---- */

#ifdef _WIN32
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
#else
static pthread_once_t once = PTHREAD_ONCE_INIT;
#endif
static int psa_ok;
static mbedtls_x509_crt roots; /* read-only once loaded: shared by every connection */
static int nroots;
static char roots_from[600];

#ifndef _WIN32
static const char *const ROOT_FILES[] = {
    "/etc/ssl/certs/ca-certificates.crt", /* Debian, Ubuntu, Arch, Alpine */
    "/etc/pki/tls/certs/ca-bundle.crt",   /* Fedora, RHEL */
    "/etc/ssl/ca-bundle.pem",             /* openSUSE */
    "/etc/pki/tls/cacert.pem",
    "/etc/ssl/cert.pem",                  /* macOS, Alpine, BSD */
    "/usr/local/etc/openssl/cert.pem",
    NULL,
};
#endif

static void load_roots(void) {
    psa_ok = psa_crypto_init() == PSA_SUCCESS;
    mbedtls_x509_crt_init(&roots);
    const char *env = getenv("SSL_CERT_FILE");
    if (env && *env) {
        if (mbedtls_x509_crt_parse_file(&roots, env) >= 0) nroots = 1;
        snprintf(roots_from, sizeof roots_from, "%s (SSL_CERT_FILE)", env);
        return;
    }
#ifdef _WIN32
    HCERTSTORE store = CertOpenSystemStoreA(0, "ROOT");
    if (store) {
        PCCERT_CONTEXT c = NULL;
        while ((c = CertEnumCertificatesInStore(store, c)) != NULL)
            if (mbedtls_x509_crt_parse_der(&roots, c->pbCertEncoded, c->cbCertEncoded) == 0) nroots++;
        CertCloseStore(store, 0);
    }
    snprintf(roots_from, sizeof roots_from, "the Windows certificate store");
#else
    for (int i = 0; ROOT_FILES[i]; i++) {
        FILE *f = fopen(ROOT_FILES[i], "rb");
        if (!f) continue;
        fclose(f);
        if (mbedtls_x509_crt_parse_file(&roots, ROOT_FILES[i]) >= 0 && roots.version != 0) {
            nroots = 1;
            snprintf(roots_from, sizeof roots_from, "%s", ROOT_FILES[i]);
            return;
        }
    }
#if defined(__wasi__) && !defined(MSR_WN_NO_HOST)
    /* none of those (Windows, say): the runner's, which are Node.js's and the system's */
    int32_t cap = 1 << 20, n = 0;
    char *pem = malloc((size_t)cap + 1);
    if (pem && (n = msr_wn_host(MSR_WN_ROOTS, 0, 0, 0, NULL, 0, pem, cap)) > 0 && n <= cap) {
        pem[n] = 0;
        if (mbedtls_x509_crt_parse(&roots, (const unsigned char *)pem, (size_t)n + 1) >= 0 && roots.version != 0) {
            nroots = 1;
            snprintf(roots_from, sizeof roots_from, "the runner's (Node.js's and the system's)");
            free(pem);
            return;
        }
    }
    free(pem);
#endif
    snprintf(roots_from, sizeof roots_from, "the system (no CA bundle found: set SSL_CERT_FILE)");
#endif
}
#ifdef _WIN32
static BOOL CALLBACK init_cb(PINIT_ONCE o, PVOID p, PVOID *c) {
    (void)o, (void)p, (void)c;
    load_roots();
    return TRUE;
}
static void init(void) { InitOnceExecuteOnce(&once, init_cb, NULL, NULL); }
#else
static void init(void) { pthread_once(&once, load_roots); }
#endif

/* ---- reading and writing the socket, with timeouts ---- */

static int wait_sock(tls_sock s, int for_write, int64_t ms) {
    struct pollfd p;
    memset(&p, 0, sizeof p);
    p.fd = s;
    p.events = for_write ? POLLOUT : POLLIN;
    for (;;) {
        int r = POLL(&p, 1, ms < 0 ? -1 : (int)(ms > 2000000000 ? 2000000000 : ms));
        if (r < 0 && SOCK_INTR(sock_err())) continue;
        return r;
    }
}
static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    conn_t *c = ctx;
    int w = wait_sock(c->sock, 1, c->timeout_ms);
    if (w == 0) {
        c->timed_out = 1;
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    int n = (int)send(c->sock, (const char *)buf, (int)(len > (1u << 30) ? (1u << 30) : len), SEND_FLAGS);
    if (n >= 0) return n;
    int e = sock_err();
    if (SOCK_WOULD_BLOCK(e) || SOCK_INTR(e)) return MBEDTLS_ERR_SSL_WANT_WRITE;
    return MBEDTLS_ERR_NET_SEND_FAILED;
}
static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    conn_t *c = ctx;
    int w = wait_sock(c->sock, 0, c->timeout_ms);
    if (w == 0) {
        c->timed_out = 1;
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    int n = (int)recv(c->sock, (char *)buf, (int)(len > (1u << 30) ? (1u << 30) : len), 0);
    if (n >= 0) return n; /* 0: the other side closed */
    int e = sock_err();
    if (SOCK_WOULD_BLOCK(e) || SOCK_INTR(e)) return MBEDTLS_ERR_SSL_WANT_READ;
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

/* an mbedTLS error as a sentence */
static void say(char *err, size_t errn, const char *what, int code) {
    char m[200];
    mbedtls_strerror(code, m, sizeof m);
    snprintf(err, errn, "%s: %s", what, m);
}

static void verify_text(conn_t *c, const char *host, char *err, size_t errn) {
    uint32_t flags = mbedtls_ssl_get_verify_result(&c->ssl);
    char why[512] = "";
    if (flags & MBEDTLS_X509_BADCERT_EXPIRED) snprintf(why, sizeof why, "it has expired");
    else if (flags & MBEDTLS_X509_BADCERT_FUTURE) snprintf(why, sizeof why, "it isn't valid yet");
    else if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) snprintf(why, sizeof why, "it's for a different name");
    else if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED)
        snprintf(why, sizeof why, "nothing trusted signed it (trusted roots: %s)", roots_from);
    else if (flags & MBEDTLS_X509_BADCERT_REVOKED) snprintf(why, sizeof why, "it was revoked");
    else {
        mbedtls_x509_crt_verify_info(why, sizeof why, "", flags);
        size_t n = strlen(why);
        while (n && (why[n - 1] == '\n' || why[n - 1] == ' ')) why[--n] = '\0';
        for (char *p = why; *p; p++)
            if (*p == '\n') *p = ';';
    }
    snprintf(err, errn, "the certificate for %s isn't trusted: %s", host, why);
}

static void conn_free(conn_t *c) {
    mbedtls_ssl_free(&c->ssl);
    if (c->own_conf) mbedtls_ssl_config_free(&c->conf);
    mbedtls_x509_crt_free(&c->ca);
    mbedtls_ctr_drbg_free(&c->drbg);
    mbedtls_entropy_free(&c->entropy);
    if (c->server) sconf_release(c->server);
    free(c);
}

static int handshake(conn_t *c, const char *host, char *err, size_t errn) {
    int r;
    while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (c->timed_out && !host[0]) snprintf(err, errn, "a client took too long over its TLS handshake");
        else if (c->timed_out) snprintf(err, errn, "timed out during the TLS handshake with %s", host);
        else if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) verify_text(c, host, err, errn);
        else say(err, errn, host[0] ? "the TLS handshake failed" : "a client's TLS handshake failed", r);
        return 0;
    }
    return 1;
}

/* ---- the hooks ---- */

static void *tls_client(intptr_t sock, const char *host, const char *ca_file, int verify, int64_t timeout_ms, char *err, size_t errn) {
    init();
    if (!psa_ok) {
        snprintf(err, errn, "TLS couldn't start (no random numbers from the system)");
        return NULL;
    }
    conn_t *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, errn, "out of memory");
        return NULL;
    }
    c->sock = (tls_sock)sock;
    c->timeout_ms = timeout_ms;
    c->own_conf = 1;
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    mbedtls_x509_crt_init(&c->ca);
    mbedtls_ctr_drbg_init(&c->drbg);
    mbedtls_entropy_init(&c->entropy);
    int r = mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, &c->entropy, (const unsigned char *)"messer", 6);
    if (r) {
        say(err, errn, "TLS couldn't start", r);
        conn_free(c);
        return NULL;
    }
    mbedtls_x509_crt *trust = &roots;
    if (ca_file && *ca_file) {
        r = mbedtls_x509_crt_parse_file(&c->ca, ca_file);
        if (r < 0) {
            snprintf(err, errn, "can't read the certificates in '%s'", ca_file);
            conn_free(c);
            return NULL;
        }
        trust = &c->ca;
    } else if (verify && !nroots) {
        snprintf(err, errn, "no trusted certificates found in %s", roots_from);
        conn_free(c);
        return NULL;
    }
    mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    mbedtls_ssl_conf_min_tls_version(&c->conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_authmode(&c->conf, verify ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_ca_chain(&c->conf, trust, NULL);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->drbg);
    r = mbedtls_ssl_setup(&c->ssl, &c->conf);
    if (!r) r = mbedtls_ssl_set_hostname(&c->ssl, host); /* the name checked, and sent (SNI) */
    if (r) {
        say(err, errn, "TLS couldn't start", r);
        conn_free(c);
        return NULL;
    }
    mbedtls_ssl_set_bio(&c->ssl, c, bio_send, bio_recv, NULL);
    if (!handshake(c, host, err, errn)) {
        conn_free(c);
        return NULL;
    }
    return c;
}

static void *tls_server_conf(const char *cert_file, const char *key_file, char *err, size_t errn) {
    init();
    sconf_t *s = calloc(1, sizeof *s);
    if (!s || !psa_ok) {
        snprintf(err, errn, "TLS couldn't start");
        free(s);
        return NULL;
    }
    mbedtls_ssl_config_init(&s->conf);
    mbedtls_x509_crt_init(&s->cert);
    mbedtls_pk_init(&s->key);
    mbedtls_ctr_drbg_init(&s->drbg);
    mbedtls_entropy_init(&s->entropy);
    int r = mbedtls_ctr_drbg_seed(&s->drbg, mbedtls_entropy_func, &s->entropy, (const unsigned char *)"messer-server", 13);
    if (!r && mbedtls_x509_crt_parse_file(&s->cert, cert_file) != 0) {
        snprintf(err, errn, "can't read the certificate in '%s'", cert_file);
        r = -1;
    }
    if (!r && mbedtls_pk_parse_keyfile(&s->key, key_file, NULL, mbedtls_ctr_drbg_random, &s->drbg) != 0) {
        snprintf(err, errn, "can't read the private key in '%s'", key_file);
        r = -1;
    }
    if (!r) {
        mbedtls_ssl_config_defaults(&s->conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
        mbedtls_ssl_conf_min_tls_version(&s->conf, MBEDTLS_SSL_VERSION_TLS1_2);
        mbedtls_ssl_conf_rng(&s->conf, mbedtls_ctr_drbg_random, &s->drbg);
        r = mbedtls_ssl_conf_own_cert(&s->conf, &s->cert, &s->key);
        if (r) say(err, errn, "the certificate and key don't go together", r);
    }
    if (r) {
        mbedtls_ssl_config_free(&s->conf);
        mbedtls_x509_crt_free(&s->cert);
        mbedtls_pk_free(&s->key);
        mbedtls_ctr_drbg_free(&s->drbg);
        mbedtls_entropy_free(&s->entropy);
        free(s);
        return NULL;
    }
    s->refs = 1;
    return s;
}

static void sconf_release(sconf_t *s) {
    if (!s || __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    mbedtls_ssl_config_free(&s->conf);
    mbedtls_x509_crt_free(&s->cert);
    mbedtls_pk_free(&s->key);
    mbedtls_ctr_drbg_free(&s->drbg);
    mbedtls_entropy_free(&s->entropy);
    free(s);
}
static void tls_free_conf(void *p) { sconf_release(p); }

/* The server's drbg is shared by its connections, which may be on different
   threads: mbedTLS's ctr_drbg locks itself when built with threads. This
   only sets the connection up: its handshake (tls_handshake) runs later, on
   the thread that serves the connection, so a client that connects and says
   nothing holds up only its own thread. */
static void *tls_server(void *conf, intptr_t sock, int64_t timeout_ms, char *err, size_t errn) {
    sconf_t *s = conf;
    conn_t *c = calloc(1, sizeof *c);
    if (!c) {
        snprintf(err, errn, "out of memory");
        return NULL;
    }
    c->sock = (tls_sock)sock;
    c->timeout_ms = timeout_ms;
    mbedtls_ssl_init(&c->ssl);
    mbedtls_x509_crt_init(&c->ca);
    mbedtls_ctr_drbg_init(&c->drbg);
    mbedtls_entropy_init(&c->entropy);
    __atomic_add_fetch(&s->refs, 1, __ATOMIC_ACQ_REL);
    c->server = s;
    int r = mbedtls_ssl_setup(&c->ssl, &s->conf);
    if (r) {
        say(err, errn, "TLS couldn't start", r);
        conn_free(c);
        return NULL;
    }
    mbedtls_ssl_set_bio(&c->ssl, c, bio_send, bio_recv, NULL);
    return c;
}
/* a server connection's handshake: 1 done, 0 failed (err says why) */
static int tls_handshake(void *p, int64_t timeout_ms, char *err, size_t errn) {
    conn_t *c = p;
    c->timeout_ms = timeout_ms;
    c->timed_out = 0;
    return handshake(c, "", err, errn);
}

/* > 0: bytes read; 0: the other side closed; -1: failed (err says why) */
static int tls_read(void *p, char *buf, int n, int64_t timeout_ms, char *err, size_t errn) {
    conn_t *c = p;
    c->timeout_ms = timeout_ms;
    c->timed_out = 0;
    for (;;) {
        int r = mbedtls_ssl_read(&c->ssl, (unsigned char *)buf, (size_t)n);
        if (r >= 0) return r;
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
#ifdef MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
        if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue; /* TLS 1.3: not data */
#endif
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
        if (c->timed_out) snprintf(err, errn, "timed out");
        else say(err, errn, "reading failed", r);
        return -1;
    }
}

static int tls_write(void *p, const char *buf, int n, int64_t timeout_ms, char *err, size_t errn) {
    conn_t *c = p;
    c->timeout_ms = timeout_ms;
    c->timed_out = 0;
    int done = 0;
    while (done < n) {
        int r = mbedtls_ssl_write(&c->ssl, (const unsigned char *)buf + done, (size_t)(n - done));
        if (r >= 0) {
            done += r;
            continue;
        }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (c->timed_out) snprintf(err, errn, "timed out");
        else say(err, errn, "writing failed", r);
        return -1;
    }
    return done;
}

static void tls_close(void *p) {
    conn_t *c = p;
    if (!c) return;
    c->timeout_ms = 1000; /* a goodbye to the other side, if it's still listening */
    mbedtls_ssl_close_notify(&c->ssl);
    conn_free(c);
}

static msr_tls_api api = {tls_client, tls_server_conf, tls_server, tls_read, tls_write, tls_close, tls_free_conf, tls_handshake};

/* ---- hash and crypto (lib/hash.msr, lib/crypto.msr) ----
   The same struct as in messer_rt.h. Algorithms: 0 MD5, 1 SHA-1, 2 SHA-224,
   3 SHA-256, 4 SHA-384, 5 SHA-512, 6 SHA3-256, 7 SHA3-512. */
typedef struct msr_crypto_api {
    int (*digest)(int alg, const unsigned char *d, size_t n, unsigned char *out);
    int (*hmac)(int alg, const unsigned char *k, size_t kn, const unsigned char *d, size_t n, unsigned char *out);
    int (*pbkdf2)(int alg, const unsigned char *pw, size_t pn, const unsigned char *salt, size_t sn, unsigned iterations,
                  unsigned char *out, size_t outn);
    int (*seal)(const unsigned char *key, const unsigned char *iv, const unsigned char *pt, size_t n, unsigned char *ct_tag);
    int (*open)(const unsigned char *key, const unsigned char *iv, const unsigned char *ct_tag, size_t n, unsigned char *pt);
} msr_crypto_api;
extern msr_crypto_api *msr_crypto_hook;

static const mbedtls_md_info_t *md_of(int alg) {
    static const mbedtls_md_type_t types[] = {MBEDTLS_MD_MD5,    MBEDTLS_MD_SHA1,   MBEDTLS_MD_SHA224,   MBEDTLS_MD_SHA256,
                                              MBEDTLS_MD_SHA384, MBEDTLS_MD_SHA512, MBEDTLS_MD_SHA3_256, MBEDTLS_MD_SHA3_512};
    return alg >= 0 && alg < 8 ? mbedtls_md_info_from_type(types[alg]) : NULL;
}
/* the digest's size, or -1 */
static int c_digest(int alg, const unsigned char *d, size_t n, unsigned char *out) {
    const mbedtls_md_info_t *mi = md_of(alg);
    return mi && mbedtls_md(mi, d, n, out) == 0 ? (int)mbedtls_md_get_size(mi) : -1;
}
static int c_hmac(int alg, const unsigned char *k, size_t kn, const unsigned char *d, size_t n, unsigned char *out) {
    const mbedtls_md_info_t *mi = md_of(alg);
    return mi && mbedtls_md_hmac(mi, k, kn, d, n, out) == 0 ? (int)mbedtls_md_get_size(mi) : -1;
}
static int c_pbkdf2(int alg, const unsigned char *pw, size_t pn, const unsigned char *salt, size_t sn, unsigned iterations,
                    unsigned char *out, size_t outn) {
    const mbedtls_md_info_t *mi = md_of(alg);
    return mi && mbedtls_pkcs5_pbkdf2_hmac_ext(mbedtls_md_get_type(mi), pw, pn, salt, sn, iterations, (uint32_t)outn, out) == 0 ? 0 : -1;
}
/* AES-256-GCM: n bytes of pt -> n bytes of ciphertext and a 16-byte tag */
static int c_seal(const unsigned char *key, const unsigned char *iv, const unsigned char *pt, size_t n, unsigned char *ct_tag) {
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    int rc = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) rc = mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, n, iv, 12, NULL, 0, pt, ct_tag, 16, ct_tag + n);
    mbedtls_gcm_free(&g);
    return rc == 0 ? 0 : -1;
}
/* -1: the key is wrong or the data was changed (the tag doesn't match) */
static int c_open(const unsigned char *key, const unsigned char *iv, const unsigned char *ct_tag, size_t n, unsigned char *pt) {
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    int rc = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) rc = mbedtls_gcm_auth_decrypt(&g, n, iv, 12, NULL, 0, ct_tag + n, 16, ct_tag, pt);
    mbedtls_gcm_free(&g);
    return rc == 0 ? 0 : -1;
}
static msr_crypto_api capi = {c_digest, c_hmac, c_pbkdf2, c_seal, c_open};

__attribute__((constructor)) static void messer_tls_register(void) {
    msr_tls_hook = &api;
    msr_crypto_hook = &capi;
}
