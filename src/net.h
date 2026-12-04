#ifndef IPTV_NET_H
#define IPTV_NET_H

#include <stddef.h>
#include <stdint.h>

/* Один HTTP/HTTPS-запрос (GET) с потоковым чтением тела.
 * HTTPS — BearSSL с проверкой цепочки по вшитым корням; на очках нет libssl. */

struct hstream {
    int fd;
    int tls;
    int chunked;
    int eof;
    long long remaining;          /* Content-Length, -1 если неизвестен */
    long long deadline;
    void *ssl;                    /* br_ssl_client_context* */
    void *x509;                   /* br_x509_minimal_context* */
    void *ioc;                    /* br_sslio_context* */
    unsigned char *iobuf;
    unsigned char stash[8192];
    int stash_len, stash_pos;
    long long chunk_left;
    int chunk_done;
    int chunk_crlf;
};

struct hresp {
    int status;
    long long length;             /* -1 неизвестно */
    int chunked;
    int gzip;
    char ctype[80];
    char location[600];
    char content_range[80];
};

/* Открывает запрос; extra_headers — дополнительные строки ("Range: ...\r\n").
 * Возврат 0 = ok (в т.ч. 206), -1 = сеть/TLS, -2 = не-GET-статус после редиректов. */
int http_open(const char *url, const char *extra_headers, int timeout_ms,
              struct hstream *s, struct hresp *r);
/* Читает до len байт тела; 0 = конец, -1 = ошибка/обрыв/таймаут. */
int http_read(struct hstream *s, void *buf, int len);
void http_close(struct hstream *s);

/* Скачать всё тело в память (NUL в конце); cap — предел, больше = -2. */
int http_get_all(const char *url, char *out, size_t cap, int timeout_ms);

/* Абсолютный URL из base и относительной ссылки (для плейлистов). */
void url_resolve(const char *base, const char *ref, char *out, size_t cap);

#endif
