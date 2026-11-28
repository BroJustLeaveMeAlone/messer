/*
 * Messer's changes to mbedTLS's default configuration (runtime/vendor/mbedtls,
 * built with MBEDTLS_USER_CONFIG_FILE pointing here).
 *  - threads: connections on different threads share the PSA key store, so
 *    mbedTLS locks it (pthreads everywhere; mingw-w64 has them too);
 *  - no mbedTLS sockets: messer_tls.c reads and writes Messer's own sockets;
 *  - TLS 1.2 and 1.3 only (the default; nothing older exists in 3.6).
 */
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD
#undef MBEDTLS_NET_C
#undef MBEDTLS_TIMING_C
#undef MBEDTLS_SSL_DTLS_HELLO_VERIFY
#undef MBEDTLS_SSL_DTLS_ANTI_REPLAY
#undef MBEDTLS_SSL_DTLS_CLIENT_PORT_REUSE
#undef MBEDTLS_SSL_DTLS_CONNECTION_ID
#undef MBEDTLS_SSL_PROTO_DTLS
#undef MBEDTLS_SSL_COOKIE_C
#undef MBEDTLS_SSL_TICKET_C
#undef MBEDTLS_SSL_CACHE_C
