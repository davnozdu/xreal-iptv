/* iptv.c — IPTV-сервер для очков XREAL One Pro.
 *
 * Один статический бинарник на aarch64: разбирает M3U (файл или http/https),
 * тянет XMLTV-программу, отдаёт нативному порталу xreal_plex тот же XML, что и
 * Plex/xtorr (/library/sections, /library/metadata/...), и проксирует HLS так,
 * что плеер очков получает обычный http://127.0.0.1:8131/live/<id>.m3u8.
 *
 * Зачем прокси: libavformat очков не умеет TLS, а провайдер отдаёт подписанные
 * ссылки на сегменты; заодно кэш сегментов в ОЗУ и подкачка следующих.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "net.h"
#include "miniz.h"

#ifndef XREAL_IPTV_CONF
#define XREAL_IPTV_CONF "/usrdata/opt/var/iptv.conf"
#endif
#ifndef IPTV_LOG
#define IPTV_LOG "/usrdata/iptv/iptv.log"
#endif

#define MAX_CH 6000
#define EPG_MAX 6
#define PAGE_MAX 24
#define BODY_MAX (512 * 1024)
static long seg_cache_max = 64L * 1024 * 1024;
#define SEG_CACHE_MAX ((long)seg_cache_max)
#define SEG_MAX_KEEP (16 * 1024 * 1024)
#define PLAYLIST_MAX (4 * 1024 * 1024)
#define EPG_TEXT_MAX (256 * 1024 * 1024)

struct channel {
    char id[12];
    char name[128];
    char group[64];
    char url[600];
    char logo[512];
    char epgid[32];
    unsigned hash;
    unsigned char has_epg;
};

struct prog {
    long long start, stop;   /* UTC, секунды */
    int off;                 /* смещение XMLTV в минутах (для показа) */
    char title[84];
    char desc[124];
};

struct config {
    char m3u[1024];          /* файл, папка или http(s)-ссылка */
    char m3u_dir[512];
    char epg[1024];
    int port, sport;
    int refresh_h, epg_h;
    char dir[256];
    char state[256];
};

static int epg_now_wanted;

static struct config cfg = {
    .m3u = "/media_data/iptv", .epg = "http://epg.one/epg.xml", .port = 8130, .sport = 8131,
    .refresh_h = 6, .epg_h = 12, .dir = "/usrdata/iptv", .state = "/usrdata/iptv/cache",
};

static struct channel *chans;
static int chan_n;
static struct prog *epgs;
static unsigned char *epg_n;

/* Keep channel indices stable from lookup to XML generation. Lock order:
 * catalog_lock, then data_lock. Do not hold either across network I/O. */
static pthread_mutex_t catalog_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t data_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int running = 1;
static _Atomic time_t m3u_loaded_at, epg_loaded_at;
static char m3u_source[600];     /* что реально прочитано: файл или URL */
static time_t m3u_source_mtime;
static long m3u_source_size;

/* избранное и недавние — индексы каналов */
static int favs[MAX_CH], fav_n;
static int recents[64], recent_n;

/* ---------------------------------------------------------------- утилиты */

static void logf_(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char ts[32];
    strftime(ts, sizeof ts, "%m-%d %H:%M:%S", &tm);
    fprintf(stderr, "[%s] %s\n", ts, line);
    FILE *f = fopen(IPTV_LOG, "a");
    if (f) { fprintf(f, "[%s] %s\n", ts, line); fclose(f); }
}

static long long ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static uint32_t fnv(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static void copy_str(char *dst, size_t cap, const char *src) {
    if (!src) { dst[0] = 0; return; }
    snprintf(dst, cap, "%s", src);
}

static void trim(char *s) {
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
}

static void mkdir_p(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

static void xml_esc(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; p && *p && o + 8 < cap; p++) {
        const char *rep = NULL;
        switch (*p) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&apos;"; break;
        default: {
            unsigned char c = (unsigned char)*p;
            if (c < 32 && c != '\t' && c != '\n') continue;
            int need = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
            if (o + (size_t)need + 1 >= cap) { out[o] = 0; return; }
            out[o++] = *p;
            for (int k = 1; k < need; k++) out[o++] = *++p;
            continue;
        }
        }
        size_t n = strlen(rep);
        memcpy(out + o, rep, n);
        o += n;
    }
    out[o] = 0;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < cap; p++) {
        if (*p == '%') {
            int a = hexval((unsigned char)p[1]), b = hexval((unsigned char)p[2]);
            if (a >= 0 && b >= 0) { out[o++] = (char)(a * 16 + b); p += 2; continue; }
        }
        if (*p == '+') { out[o++] = ' '; continue; }
        out[o++] = *p;
    }
    out[o] = 0;
}

static void url_encode(const char *in, char *out, size_t cap) {
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') out[o++] = (char)*p;
        else { out[o++] = '%'; out[o++] = hex[*p >> 4]; out[o++] = hex[*p & 15]; }
    }
    out[o] = 0;
}

static void b64url_enc(const char *in, char *out, size_t cap) {
    static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const unsigned char *p = (const unsigned char *)in;
    size_t len = strlen(in), o = 0;
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = p[i] << 16;
        if (i + 1 < len) v |= p[i + 1] << 8;
        if (i + 2 < len) v |= p[i + 2];
        if (o + 4 >= cap) break;
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = i + 1 < len ? tbl[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? tbl[v & 63] : '=';
    }
    out[o] = 0;
}

static int b64url_dec(const char *in, char *out, size_t cap) {
    int map[256];
    for (int i = 0; i < 256; i++) map[i] = -1;
    const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    for (int i = 0; i < 64; i++) map[(unsigned char)tbl[i]] = i;
    unsigned v = 0;
    int bits = 0;
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (*p == '=') break;
        int d = map[*p];
        if (d < 0) continue;
        v = (v << 6) | (unsigned)d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o + 1 >= cap) return -1;
            out[o++] = (char)((v >> bits) & 0xFF);
        }
    }
    out[o] = 0;
    return (int)o;
}

/* ------------------------------------------------------- разбор имён EPG */
/* Те же три ступени, что в Smotrim (lib/backend/epg.dart): точная, с
 * сохранением страны, свободная. Сдвиг +N сохраняется отдельным суффиксом. */

static int is_cyr_lower_start(unsigned char c) { return c == 0xD0 || c == 0xD1; }

static void utf8_lower(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
        unsigned c = *p;
        if (c == 0xD0 && p[1] == 0x81) {      /* Ё -> е */
            out[o++] = (char)0xD0; out[o++] = (char)0xB5; p++;
            continue;
        }
        if (c == 0xD0 && p[1] >= 0x90 && p[1] <= 0x9F) {
            out[o++] = (char)0xD0; out[o++] = (char)(p[1] + 0x20); p++;
            continue;
        }
        if (c >= 'A' && c <= 'Z') { out[o++] = (char)(c + 32); continue; }
        out[o++] = (char)c;
    }
    out[o] = 0;
}

static const char *QUAL_TOKENS[] = { "hd","uhd","fhd","4k","2k","sd","hevc","h265","h264","fps",
                                     "orig","original","backup","raw","50","60", NULL };
static const char *COUNTRY_TOKENS[] = { "uk","us","usa","fr","de","nl","pl","ua","ru","it","es","tr",
                                        "ge","az","by","kz","am","il","uz","tj","md","ro","pt","gb",
                                        "at","ch","be","se","no","fi","dk","cz","sk","hu","gr","rs",
                                        "hr","bg","ee","lv","lt", NULL };

static int in_list(const char *tok, const char *const *list) {
    for (int i = 0; list[i]; i++) if (!strcmp(tok, list[i])) return 1;
    return 0;
}

/* Разбивает имя на токены, выкидывая содержимое (...), знаки и служебные
 * слова. Возвращает сдвиг в часах (по токену +N / -N). */
static int name_key(const char *name, int keep_country, char *out, size_t cap, int with_punct) {
    char low[256];
    utf8_lower(name, low, sizeof low);
    /* убрать ( ... ) */
    char nop[256];
    size_t o = 0;
    int depth = 0;
    for (const char *p = low; *p && o + 1 < sizeof nop; p++) {
        if (*p == '(') { depth++; continue; }
        if (*p == ')') { if (depth) depth--; continue; }
        if (!depth) nop[o++] = *p;
    }
    nop[o] = 0;
    int shift = 0;
    /* токены */
    char tok[64];
    int tl = 0;
    o = 0;
    for (const unsigned char *p = (const unsigned char *)nop; ; p++) {
        int alnum = (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') ||
                    (*p >= 0x80);
        if (alnum || (*p == '+' || *p == '-')) {
            if (tl < (int)sizeof tok - 1) tok[tl++] = (char)*p;
            continue;
        }
        if (tl) {
            tok[tl] = 0;
            int is_shift = (tok[0] == '+' || tok[0] == '-') && tok[1] >= '0' && tok[1] <= '9';
            if (is_shift) shift = atoi(tok);
            else if (!in_list(tok, QUAL_TOKENS) && (keep_country || !in_list(tok, COUNTRY_TOKENS))) {
                if (o && with_punct && o + 1 < cap) out[o++] = ' ';
                size_t n = strlen(tok);
                if (o + n + 2 < cap) { memcpy(out + o, tok, n); o += n; }
            }
            tl = 0;
        }
        if (!*p) break;
    }
    out[o] = 0;
    return shift;
}

static void key_exact(const char *name, char *out, size_t cap) {
    char k[256];
    int shift = name_key(name, 1, k, sizeof k, 0);
    if (!k[0]) { out[0] = 0; return; }
    if (shift) snprintf(out, cap, "=%s@%d", k, shift);
    else snprintf(out, cap, "=%s", k);
}

static void key_regional(const char *name, char *out, size_t cap) {
    char k[256];
    int shift = name_key(name, 1, k, sizeof k, 0);
    if (!k[0]) { out[0] = 0; return; }
    if (shift) snprintf(out, cap, "~%s@%d", k, shift);
    else snprintf(out, cap, "~%s", k);
}

static void key_loose(const char *name, char *out, size_t cap) {
    char k[256];
    int shift = name_key(name, 0, k, sizeof k, 0);
    if (!k[0]) { out[0] = 0; return; }
    if (shift) snprintf(out, cap, "%s@%d", k, shift);
    else snprintf(out, cap, "%s", k);
}

/* ------------------------------------------------------------------ каналы */

struct hash_ent { unsigned hash; int idx; char key[96]; };
static struct hash_ent *name_tab;
static int name_tab_n;

static unsigned name_hash(const char *key) { return fnv(key) | 1u; }

static void name_tab_build(void) {
    if (name_tab) free(name_tab);
    name_tab_n = 16384;
    name_tab = calloc((size_t)name_tab_n, sizeof(*name_tab));
    if (!name_tab) return;
    for (int i = 0; i < chan_n; i++) {
        char keys[4][256];
        int kn = 0;
        key_exact(chans[i].name, keys[kn], sizeof keys[0]); kn++;
        key_regional(chans[i].name, keys[kn], sizeof keys[0]); kn++;
        key_loose(chans[i].name, keys[kn], sizeof keys[0]); kn++;
        for (int k = 0; k < kn; k++) {
            if (!keys[k][0]) continue;
            unsigned h = name_hash(keys[k]);
            for (int s = 0; s < name_tab_n; s++) {
                int slot = (int)((h + (unsigned)s) % (unsigned)name_tab_n);
                if (!name_tab[slot].key[0]) {
                    name_tab[slot].hash = h;
                    name_tab[slot].idx = i;
                    copy_str(name_tab[slot].key, sizeof name_tab[slot].key, keys[k]);
                    break;
                }
            }
        }
    }
}

static void name_tab_free(void) { free(name_tab); name_tab = NULL; name_tab_n = 0; }

/* -1 = нет; иначе индекс и tier (0 точный, 1 страна, 2 свободный) */
static int name_tab_find(const char *key, int *tier) {
    if (!name_tab || !key[0]) return -1;
    unsigned h = name_hash(key);
    for (int s = 0; s < name_tab_n; s++) {
        int slot = (int)((h + (unsigned)s) % (unsigned)name_tab_n);
        if (!name_tab[slot].key[0]) return -1;
        if (name_tab[slot].hash == h && !strcmp(name_tab[slot].key, key)) {
            int t = key[0] == '=' ? 0 : key[0] == '~' ? 1 : 2;
            if (tier) *tier = t;
            return name_tab[slot].idx;
        }
    }
    return -1;
}

/* При активном DP-входе пул 6 занят media_service, и 1080p не помещается в MMZ
 * (AR_ERR_VDEC_NOMEM). Тогда для HD/UHD-канала берём его SD-двойника с тем же
 * названием без пометки, если он есть в плейлисте. */
static int dp_input_active(void) {
    FILE *f = fopen("/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps", "r");
    if (!f) return 0;
    int fps = 0;
    if (fscanf(f, "%d", &fps) != 1) fps = 0;
    fclose(f);
    return fps > 0;
}

static void strip_hd(const char *name, char *out, size_t size) {
    copy_str(out, size, name);
    trim(out);
    size_t l = strlen(out);
    const char *suffixes[] = { " UHD", " HD 50", " HD", " UHD orig", " HD orig" };
    for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++) {
        size_t sl = strlen(suffixes[i]);
        if (l > sl && !strcmp(out + l - sl, suffixes[i])) {
            out[l - sl] = 0;
            l -= sl;
            break;
        }
    }
    trim(out);
}

static const char *stream_url_for(int idx) {
    static char url[600];
    copy_str(url, sizeof url, chans[idx].url);
    if (!dp_input_active()) return url;
    char base[128];
    strip_hd(chans[idx].name, base, sizeof base);
    if (!strcmp(base, chans[idx].name)) return url;      /* уже SD */
    for (int i = 0; i < chan_n; i++) {
        if (i == idx) continue;
        char b2[128];
        strip_hd(chans[i].name, b2, sizeof b2);
        if (strcmp(b2, chans[i].name) == 0 && !strcasecmp(b2, base)) {
            copy_str(url, sizeof url, chans[i].url);
            logf_("поток: %s -> SD %s", chans[idx].name, chans[i].name);
            return url;
        }
    }
    return url;
}

static int chan_by_id(const char *id) {
    for (int i = 0; i < chan_n; i++) if (!strcmp(chans[i].id, id)) return i;
    return -1;
}

static void favorites_load(void);
static void recents_load(void);

static int parse_m3u(const char *text) {
    struct channel *nc = calloc(MAX_CH, sizeof(*nc));
    if (!nc) return -1;
    int n = 0;
    char line[1024];
    size_t ll = 0;
    char cur_name[128] = "", cur_group[64] = "", cur_id[32] = "", cur_logo[512] = "";
    long long t_start = ms_now();
    int lines = 0;

    for (const char *p = text; ; p++) {
        char ch = *p;
        if (ch == '\r') continue;
        if (ch != '\n' && ch) {
            if (ll < sizeof line - 1) line[ll++] = ch;
            continue;
        }
        line[ll] = 0;
        ll = 0;
        lines++;
        trim(line);
        if (!line[0]) { if (!ch) break; else continue; }
        if (!strncasecmp(line, "#EXTINF", 7)) {
            char *comma = strchr(line, ',');
            if (comma) { copy_str(cur_name, sizeof cur_name, comma + 1); trim(cur_name); }
            char *id = strstr(line, "tvg-id=\"");
            if (id) {
                id += 8;
                size_t l = strcspn(id, "\"");
                if (l < sizeof cur_id) { memcpy(cur_id, id, l); cur_id[l] = 0; }
            } else cur_id[0] = 0;
            char *logo = strstr(line, "tvg-logo=");
            if (logo) {
                logo += 9;
                if (*logo == '\"' || *logo == '\'') {
                    char quote = *logo++;
                    size_t l = strcspn(logo, quote == '\"' ? "\"" : "'");
                    if (l < sizeof cur_logo) { memcpy(cur_logo, logo, l); cur_logo[l] = 0; }
                }
            } else cur_logo[0] = 0;
        } else if (!strncasecmp(line, "#EXTGRP:", 8)) {
            copy_str(cur_group, sizeof cur_group, line + 8);
            trim(cur_group);
        } else if (line[0] == '#') {
            /* прочее */
        } else if (!strncmp(line, "http://", 7) || !strncmp(line, "https://", 8)) {
            if (cur_name[0] && n < MAX_CH) {
                struct channel *c = &nc[n];
                snprintf(c->id, sizeof c->id, "c%08x", fnv(line) & 0xffffffffu);
                copy_str(c->name, sizeof c->name, cur_name);
                copy_str(c->group, sizeof c->group, cur_group[0] ? cur_group : "без группы");
                copy_str(c->url, sizeof c->url, line);
                if (!strncmp(cur_logo, "http://", 7) || !strncmp(cur_logo, "https://", 8))
                    copy_str(c->logo, sizeof c->logo, cur_logo);
                copy_str(c->epgid, sizeof c->epgid, cur_id);
                c->hash = fnv(c->name);
                n++;
                cur_name[0] = cur_group[0] = cur_id[0] = cur_logo[0] = 0;
            }
        }
        if (!ch) break;
    }
    if (!n) {
        logf_("плейлист: каналов не найдено");
        free(nc);
        return -1;
    }
    pthread_mutex_lock(&catalog_lock);
    pthread_mutex_lock(&data_lock);
    int changed = n != chan_n;
    for (int i = 0; !changed && i < n; i++)
        changed = strcmp(nc[i].id, chans[i].id) != 0;
    if (changed) {
        /* The old guide is indexed by position, not channel ID. */
        free(epgs);
        free(epg_n);
        epgs = NULL;
        epg_n = NULL;
        epg_loaded_at = 0;
    } else if (epg_n) {
        for (int i = 0; i < n; i++) nc[i].has_epg = epg_n[i] > 0;
    }
    free(chans);
    chans = nc;
    chan_n = n;
    pthread_mutex_unlock(&data_lock);
    if (changed) {
        favorites_load();
        recents_load();
    }
    pthread_mutex_unlock(&catalog_lock);
    logf_("плейлист: %d каналов, строк %d, разбор %lld мс", n, lines, ms_now() - t_start);
    name_tab_build();
    return 0;
}

static void save_playlist_cache(void) {
    char path[512];
    snprintf(path, sizeof path, "%s/playlist.tsv", cfg.state);
    char tmp[520];
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    pthread_mutex_lock(&data_lock);
    for (int i = 0; i < chan_n; i++)
        fprintf(f, "%s\t%s\t%s\t%s\t%s\t%s\n", chans[i].id, chans[i].group, chans[i].name,
                chans[i].epgid[0] ? chans[i].epgid : "-", chans[i].url, chans[i].logo[0] ? chans[i].logo : "-");
    pthread_mutex_unlock(&data_lock);
    fclose(f);
    rename(tmp, path);
}

static int load_playlist_cache(void) {
    char path[512];
    snprintf(path, sizeof path, "%s/playlist.tsv", cfg.state);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    struct channel *nc = calloc(MAX_CH, sizeof(*nc));
    if (!nc) { fclose(f); return -1; }
    int n = 0;
    char line[2200];
    while (n < MAX_CH && fgets(line, sizeof line, f)) {
        trim(line);
        char *save = NULL;
        char *id = strtok_r(line, "\t", &save);
        char *grp = strtok_r(NULL, "\t", &save);
        char *nm = strtok_r(NULL, "\t", &save);
        char *eid = strtok_r(NULL, "\t", &save);
        char *url = strtok_r(NULL, "\t", &save);
        char *logo = strtok_r(NULL, "\t", &save);
        if (!id || !nm || !url) continue;
        struct channel *c = &nc[n++];
        copy_str(c->id, sizeof c->id, id);
        copy_str(c->group, sizeof c->group, grp ? grp : "");
        copy_str(c->name, sizeof c->name, nm);
        copy_str(c->epgid, sizeof c->epgid, (eid && strcmp(eid, "-")) ? eid : "");
        copy_str(c->url, sizeof c->url, url);
        if (logo && strcmp(logo, "-") && (!strncmp(logo, "http://", 7) || !strncmp(logo, "https://", 8)))
            copy_str(c->logo, sizeof c->logo, logo);
        c->hash = fnv(c->name);
    }
    fclose(f);
    if (!n) { free(nc); return -1; }
    pthread_mutex_lock(&data_lock);
    free(chans);
    chans = nc;
    chan_n = n;
    pthread_mutex_unlock(&data_lock);
    name_tab_build();
    logf_("кэш плейлиста: %d каналов", n);
    return 0;
}

static int is_url(const char *s) {
    return !strncmp(s, "http://", 7) || !strncmp(s, "https://", 8);
}

static int playlist_ext(const char *name) {
    size_t n = strlen(name);
    if (n > 4 && !strcasecmp(name + n - 4, ".m3u")) return 1;
    if (n > 5 && !strcasecmp(name + n - 5, ".m3u8")) return 1;
    return 0;
}

/* Новейший .m3u/.m3u8 в папке. Кладёте новый файл — сервер берёт его сам. */
static int find_in_dir(const char *dir, char *out, size_t cap, time_t *mtime, long *size) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    char best[600] = "";
    time_t best_t = 0;
    long best_sz = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !playlist_ext(e->d_name)) continue;
        char path[900];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!best[0] || st.st_mtime > best_t ||
            (st.st_mtime == best_t && st.st_size > best_sz)) {
            snprintf(best, sizeof best, "%s", path);
            best_t = st.st_mtime;
            best_sz = (long)st.st_size;
        }
    }
    closedir(d);
    if (!best[0]) return -1;
    copy_str(out, cap, best);
    if (mtime) *mtime = best_t;
    if (size) *size = best_sz;
    return 0;
}

/* Выбрать источник: URL из конфига, конкретный файл или новейший в папке. */
static int pick_source(char *out, size_t cap, time_t *mtime, long *size) {
    if (is_url(cfg.m3u)) {
        copy_str(out, cap, cfg.m3u);
        if (mtime) *mtime = 0;
        if (size) *size = 0;
        return 0;
    }
    if (cfg.m3u[0] && playlist_ext(cfg.m3u)) {
        struct stat st;
        if (stat(cfg.m3u, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
        copy_str(out, cap, cfg.m3u);
        if (mtime) *mtime = st.st_mtime;
        if (size) *size = (long)st.st_size;
        return 0;
    }
    if (cfg.m3u[0]) return find_in_dir(cfg.m3u, out, cap, mtime, size);
    return find_in_dir(cfg.m3u_dir[0] ? cfg.m3u_dir : "/media_data/iptv", out, cap, mtime, size);
}

static int fetch_playlist(void) {
    char src[600];
    time_t mt = 0;
    long sz = 0;
    if (pick_source(src, sizeof src, &mt, &sz) != 0) {
        logf_("плейлист: в папке %s нет .m3u/.m3u8 (жду файл)",
             cfg.m3u_dir[0] ? cfg.m3u_dir : "/media_data/iptv");
        return -1;
    }
    long long t0 = ms_now();
    logf_("плейлист: читаю %s", src);
    char *body = malloc(PLAYLIST_MAX);
    if (!body) return -1;
    int n = -1;
    if (is_url(src)) {
        n = http_get_all(src, body, PLAYLIST_MAX, 30000);
    } else {
        FILE *f = fopen(src, "r");
        if (f) {
            n = (int)fread(body, 1, PLAYLIST_MAX - 1, f);
            fclose(f);
            body[n > 0 ? n : 0] = 0;
        }
    }
    if (n <= 0) { logf_("плейлист: ошибка чтения %s (%d)", src, n); free(body); return -1; }
    long long t1 = ms_now();
    int parsed = parse_m3u(body);
    long long t2 = ms_now();
    free(body);
    logf_("плейлист: %d КБ, чтение %lld мс, разбор %lld мс", n / 1024, t1 - t0, t2 - t1);
    if (parsed != 0) return -1;
    pthread_mutex_lock(&catalog_lock);
    copy_str(m3u_source, sizeof m3u_source, src);
    pthread_mutex_unlock(&catalog_lock);
    m3u_source_mtime = mt;
    m3u_source_size = sz;
    long long t3 = ms_now();
    save_playlist_cache();
    logf_("плейлист: кэш записан за %lld мс", ms_now() - t3);
    m3u_loaded_at = time(NULL);
    return 0;
}

/* --------------------------------------------------------- избранное/недавние */

static void list_load(const char *name, int *arr, int *cnt, int max) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", cfg.state, name);
    FILE *f = fopen(path, "r");
    *cnt = 0;
    if (!f) return;
    char line[32];
    while (*cnt < max && fgets(line, sizeof line, f)) {
        trim(line);
        int i = chan_by_id(line);
        if (i >= 0) {
            int dup = 0;
            for (int k = 0; k < *cnt; k++) if (arr[k] == i) { dup = 1; break; }
            if (!dup) arr[(*cnt)++] = i;
        }
    }
    fclose(f);
}

static void list_save(const char *name, const int *arr, int cnt) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", cfg.state, name);
    char tmp[520];
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    pthread_mutex_lock(&data_lock);
    for (int i = 0; i < cnt; i++) fprintf(f, "%s\n", chans[arr[i]].id);
    pthread_mutex_unlock(&data_lock);
    fclose(f);
    rename(tmp, path);
}

static void favorites_load(void) { list_load("favorites.txt", favs, &fav_n, MAX_CH); }
static void favorites_save(void) { list_save("favorites.txt", favs, fav_n); }
static void recents_load(void) { list_load("recent.txt", recents, &recent_n, 64); }
static void recents_save(void) { list_save("recent.txt", recents, recent_n); }

static int is_fav(int idx) {
    for (int i = 0; i < fav_n; i++) if (favs[i] == idx) return 1;
    return 0;
}

static void fav_toggle(int idx, int on) {
    int pos = -1;
    for (int i = 0; i < fav_n; i++) if (favs[i] == idx) { pos = i; break; }
    if (on && pos < 0 && fav_n < MAX_CH) favs[fav_n++] = idx;
    if (!on && pos >= 0) {
        memmove(favs + pos, favs + pos + 1, (size_t)(fav_n - pos - 1) * sizeof(int));
        fav_n--;
    }
    favorites_save();
}

static void recent_add(int idx) {
    int pos = -1;
    for (int i = 0; i < recent_n; i++) if (recents[i] == idx) { pos = i; break; }
    if (pos == 0) return;
    if (pos > 0) {
        memmove(recents + 1, recents, (size_t)pos * sizeof(int));
    } else {
        if (recent_n < 64) recent_n++;
        memmove(recents + 1, recents, (size_t)(recent_n - 1) * sizeof(int));
    }
    recents[0] = idx;
    recents_save();
}

/* --------------------------------------------------------------------- EPG */

static long long days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long long)era * 146097 + (long long)doe - 719468;
}

/* "20261204123000 +0300" -> UTC секунды + смещение в минутах */
static int parse_xmltv_time(const char *s, long long *utc, int *off_min) {
    int Y = 0, M = 0, D = 0, h = 0, m = 0, sec = 0;
    if (sscanf(s, "%4d%2d%2d%2d%2d%2d", &Y, &M, &D, &h, &m, &sec) < 6) return -1;
    int off = 0;
    const char *sp = strchr(s, ' ');
    if (sp) {
        int sign = sp[1] == '-' ? -1 : 1;
        int oh = 0, om = 0;
        if (sscanf(sp + 1, "%*c%2d%2d", &oh, &om) >= 1) off = sign * (oh * 60 + om);
    }
    long long days = days_from_civil(Y, (unsigned)M, (unsigned)D);
    *utc = days * 86400 + h * 3600 + m * 60 + sec - off * 60;
    if (off_min) *off_min = off;
    return 0;
}

static void fmt_time(long long utc, int off_min, char *out, size_t cap) {
    time_t t = (time_t)(utc + off_min * 60);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, cap, "%H:%M", &tm);
}

struct epg_ctx {
    struct prog *newepg;
    unsigned char *newn;
    int prog_started;
    /* текущий <channel> */
    int in_channel;
    char ch_id[32];
    char dn[8][100];
    int dn_n;
    /* текущий <programme> */
    int in_programme;
    char pr_ch[32];
    long long pr_start, pr_stop;
    int pr_off;
    char pr_title[84], pr_desc[124];
    /* текст */
    char text[200];
    int text_len;
    int text_on;      /* 1 display-name, 2 title, 3 desc */
    /* тег */
    char tag[2200];
    int tag_len;
    int in_tag;
    int overflow;
    /* epgid -> каналы */
    struct { char id[32]; int idx; } *map;
    int map_n;
};

static void epg_finish_channel(struct epg_ctx *c) {
    if (!c->ch_id[0] || !c->dn_n) return;
    int best = 99;
    for (int i = 0; i < c->dn_n; i++) {
        char keys[4][256];
        int kn = 0;
        key_exact(c->dn[i], keys[kn], sizeof keys[0]); kn++;
        key_regional(c->dn[i], keys[kn], sizeof keys[0]); kn++;
        key_loose(c->dn[i], keys[kn], sizeof keys[0]); kn++;
        for (int k = 0; k < kn; k++) {
            int tier = 9;
            int idx = name_tab_find(keys[k], &tier);
            if (idx >= 0 && tier < best) {
                best = tier;
                pthread_mutex_lock(&data_lock);
                copy_str(chans[idx].epgid, sizeof chans[idx].epgid, c->ch_id);
                pthread_mutex_unlock(&data_lock);
            }
        }
    }
}

static int cmp_map(const void *a, const void *b) {
    const struct { char id[32]; int idx; } *x = a, *y = b;
    return strcmp(x->id, y->id);
}

static void epg_build_map(struct epg_ctx *c) {
    pthread_mutex_lock(&data_lock);
    c->map = malloc((size_t)chan_n * sizeof(*c->map));
    c->map_n = 0;
    if (c->map) {
        for (int i = 0; i < chan_n; i++) {
            if (!chans[i].epgid[0]) continue;
            copy_str(c->map[c->map_n].id, sizeof c->map[c->map_n].id, chans[i].epgid);
            c->map[c->map_n].idx = i;
            c->map_n++;
        }
    }
    pthread_mutex_unlock(&data_lock);
    if (c->map_n) qsort(c->map, (size_t)c->map_n, sizeof(*c->map), cmp_map);
}

static void epg_finish_programme(struct epg_ctx *c) {
    if (!c->pr_ch[0] || !c->pr_title[0] || !c->pr_stop) return;
    long long now = (long long)time(NULL);
    if (c->pr_stop < now - 3600) return;
    if (!c->map) epg_build_map(c);
    if (!c->map || !c->map_n) return;
    /* бинарный поиск по epgid */
    int lo = 0, hi = c->map_n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int cmp = strcmp(c->map[mid].id, c->pr_ch);
        if (cmp < 0) lo = mid + 1;
        else if (cmp > 0) hi = mid - 1;
        else {
            int i = mid;
            while (i > 0 && !strcmp(c->map[i - 1].id, c->pr_ch)) i--;
            for (; i < c->map_n && !strcmp(c->map[i].id, c->pr_ch); i++) {
                int idx = c->map[i].idx;
                if (c->newn[idx] >= EPG_MAX) continue;
                struct prog *p = &c->newepg[(size_t)idx * EPG_MAX + c->newn[idx]];
                p->start = c->pr_start;
                p->stop = c->pr_stop;
                p->off = c->pr_off;
                copy_str(p->title, sizeof p->title, c->pr_title);
                copy_str(p->desc, sizeof p->desc, c->pr_desc);
                c->newn[idx]++;
            }
            return;
        }
    }
}

static void epg_text_flush(struct epg_ctx *c) {
    if (!c->text_on || !c->text_len) { c->text_len = 0; return; }
    c->text[c->text_len] = 0;
    /* простые XML-сущности */
    char dec[200];
    size_t o = 0;
    for (const char *p = c->text; *p && o + 1 < sizeof dec; p++) {
        if (*p == '&') {
            if (!strncmp(p, "&amp;", 5)) { dec[o++] = '&'; p += 4; continue; }
            if (!strncmp(p, "&lt;", 4)) { dec[o++] = '<'; p += 3; continue; }
            if (!strncmp(p, "&gt;", 4)) { dec[o++] = '>'; p += 3; continue; }
            if (!strncmp(p, "&quot;", 6)) { dec[o++] = '"'; p += 5; continue; }
            if (!strncmp(p, "&apos;", 6)) { dec[o++] = '\''; p += 5; continue; }
            if (!strncmp(p, "&#", 2)) {
                char *end;
                long v = strtol(p + 2, &end, 10);
                if (*end == ';' && v > 0 && v < 0x10000) {
                    if (v < 0x80) dec[o++] = (char)v;
                    else if (v < 0x800) {
                        dec[o++] = (char)(0xC0 | (v >> 6));
                        dec[o++] = (char)(0x80 | (v & 0x3F));
                    } else {
                        dec[o++] = (char)(0xE0 | (v >> 12));
                        dec[o++] = (char)(0x80 | ((v >> 6) & 0x3F));
                        dec[o++] = (char)(0x80 | (v & 0x3F));
                    }
                    p = end;
                    continue;
                }
            }
        }
        dec[o++] = *p;
    }
    dec[o] = 0;
    if (c->text_on == 1) {
        if (c->dn_n < 8) copy_str(c->dn[c->dn_n++], sizeof c->dn[0], dec);
    } else if (c->text_on == 2) {
        if (!c->pr_title[0]) copy_str(c->pr_title, sizeof c->pr_title, dec);
    } else if (c->text_on == 3) {
        if (!c->pr_desc[0]) copy_str(c->pr_desc, sizeof c->pr_desc, dec);
    }
    c->text_len = 0;
    c->text_on = 0;
}

static int attr_get(const char *tag, const char *name, char *out, size_t cap) {
    size_t n = strlen(name);
    const char *p = tag;
    while ((p = strchr(p, ' '))) {
        p++;
        if (!strncasecmp(p, name, n) && p[n] == '=') {
            p += n + 1;
            char q = *p;
            if (q != '"' && q != '\'') return 0;
            p++;
            size_t l = strcspn(p, q == '"' ? "\"" : "'");
            if (l >= cap) l = cap - 1;
            memcpy(out, p, l);
            out[l] = 0;
            return 1;
        }
    }
    return 0;
}

static void epg_tag(struct epg_ctx *c) {
    c->tag[c->tag_len] = 0;
    const char *t = c->tag;
    while (*t == ' ' || *t == '\t' || *t == '\n' || *t == '\r') t++;
    int closing = 0;
    if (*t == '/') { closing = 1; t++; }
    char name[32];
    size_t nl = 0;
    while (*t && !isspace((unsigned char)*t) && *t != '/' && nl + 1 < sizeof name) name[nl++] = *t++;
    name[nl] = 0;
    int selfclose = 0;
    if (c->tag_len && c->tag[c->tag_len - 1] == '/') selfclose = 1;

    if (!strcmp(name, "channel")) {
        if (closing) {
            epg_finish_channel(c);
            c->in_channel = 0;
            c->ch_id[0] = 0;
            c->dn_n = 0;
        } else {
            c->in_channel = 1;
            c->ch_id[0] = 0;
            c->dn_n = 0;
            attr_get(t, "id", c->ch_id, sizeof c->ch_id);
        }
    } else if (!strcmp(name, "display-name")) {
        if (closing) epg_text_flush(c);
        else { c->text_on = 1; c->text_len = 0; }
    } else if (!strcmp(name, "programme")) {
        if (closing) {
            epg_finish_programme(c);
            c->in_programme = 0;
        } else {
            c->in_programme = 1;
            c->prog_started = 1;
            c->pr_ch[0] = c->pr_title[0] = c->pr_desc[0] = 0;
            c->pr_start = c->pr_stop = 0;
            c->pr_off = 0;
            char v[48];
            attr_get(t, "channel", c->pr_ch, sizeof c->pr_ch);
            if (attr_get(t, "start", v, sizeof v)) parse_xmltv_time(v, &c->pr_start, &c->pr_off);
            if (attr_get(t, "stop", v, sizeof v)) parse_xmltv_time(v, &c->pr_stop, NULL);
        }
    } else if (!strcmp(name, "title")) {
        if (closing) epg_text_flush(c);
        else if (c->in_programme) { c->text_on = 2; c->text_len = 0; }
    } else if (!strcmp(name, "desc")) {
        if (closing) epg_text_flush(c);
        else if (c->in_programme) { c->text_on = 3; c->text_len = 0; }
    }
    (void)selfclose;
}

static void epg_feed(struct epg_ctx *c, const char *buf, int len) {
    for (int i = 0; i < len; i++) {
        char ch = buf[i];
        if (c->in_tag) {
            if (ch == '>') {
                c->tag[c->tag_len] = 0;
                if (!c->overflow) epg_tag(c);
                c->in_tag = 0;
                c->tag_len = 0;
                c->overflow = 0;
            } else if (c->tag_len < (int)sizeof c->tag - 1) {
                c->tag[c->tag_len++] = ch;
            } else {
                c->overflow = 1;
            }
        } else if (ch == '<') {
            epg_text_flush(c);
            c->in_tag = 1;
            c->tag_len = 0;
            c->overflow = 0;
        } else if (c->text_on) {
            if (c->text_len < (int)sizeof c->text - 1) c->text[c->text_len++] = ch;
        }
    }
}

/* gzip: заголовок разбираем сами, дальше tinfl */
struct gz {
    int header_done;
    unsigned char head[1024];
    int head_len;
    tinfl_decompressor d;
    unsigned char dict[32768];
    size_t dict_ofs;
};

static int gz_header(struct gz *g, const unsigned char *in, int len, int *used) {
    while (g->head_len < (int)sizeof g->head && g->head_len < len) g->head[g->head_len++] = in[g->head_len];
    if (g->head_len < 10) return 0;
    if (g->head[0] != 0x1f || g->head[1] != 0x8b) return -1;
    int flags = g->head[3];
    int pos = 10;
    if (flags & 4) {
        if (pos + 2 > g->head_len) return 0;
        int xlen = g->head[pos] | (g->head[pos + 1] << 8);
        pos += 2 + xlen;
    }
    if (flags & 8) { while (pos < g->head_len && g->head[pos]) pos++; pos++; }
    if (flags & 16) { while (pos < g->head_len && g->head[pos]) pos++; pos++; }
    if (flags & 2) pos += 2;
    if (pos > g->head_len) return 0;
    *used = pos;
    return 1;
}


/* Разбор EPG из потока. Возврат 0 = ok. */

static int gz_header_parse(const unsigned char *h, int len, int *used) {
    if (len < 10) return 0;
    if (h[0] != 0x1f || h[1] != 0x8b) return -1;
    int flags = h[3];
    int pos = 10;
    if (flags & 4) {
        if (pos + 2 > len) return 0;
        int xlen = h[pos] | (h[pos + 1] << 8);
        pos += 2 + xlen;
    }
    if (flags & 8) { while (pos < len && h[pos]) pos++; pos++; }
    if (flags & 16) { while (pos < len && h[pos]) pos++; pos++; }
    if (flags & 2) pos += 2;
    if (pos > len) return 0;
    *used = pos;
    return 1;
}

static void gz_feed(struct gz *g, const unsigned char *in, int len, struct epg_ctx *c) {
    int ofs = 0;
    while (ofs < len) {
        size_t in_bytes = (size_t)(len - ofs);
        size_t out_bytes = 32768 - g->dict_ofs;
        tinfl_status st = tinfl_decompress(&g->d, in + ofs, &in_bytes, g->dict,
                                           g->dict + g->dict_ofs, &out_bytes,
                                           TINFL_FLAG_HAS_MORE_INPUT);
        ofs += (int)in_bytes;
        if (out_bytes) epg_feed(c, (char *)g->dict + g->dict_ofs, (int)out_bytes);
        g->dict_ofs = (g->dict_ofs + out_bytes) & 32767u;
        if (st < 0) return;
        if (st == TINFL_STATUS_DONE) return;
        if (!in_bytes && !out_bytes) return;
    }
}

static void save_epg_cache(void);

static int fetch_epg(void) {
    if (!cfg.epg[0]) return -1;
    logf_("EPG: читаю %s", cfg.epg);
    struct hstream s;
    struct hresp r;
    if (http_open(cfg.epg, NULL, 240000, &s, &r) != 0) { logf_("EPG: нет ответа"); return -1; }
    int gz = r.gzip || strstr(cfg.epg, ".gz") != NULL;
    struct epg_ctx *c = calloc(1, sizeof(*c));
    if (!c) { http_close(&s); return -1; }
    c->newepg = calloc((size_t)chan_n * EPG_MAX, sizeof(struct prog));
    c->newn = calloc((size_t)chan_n ? (size_t)chan_n : 1, 1);
    unsigned char *buf = malloc(65536);
    struct gz *g = gz ? calloc(1, sizeof(*g)) : NULL;
    if (!c->newepg || !c->newn || !buf || (gz && !g)) {
        http_close(&s); free(buf); free(g); free(c->newepg); free(c->newn); free(c); return -1;
    }
    if (g) tinfl_init(&g->d);
    long long total = 0;
    int complete = 0;
    for (;;) {
        int n = http_read(&s, buf, 65536);
        if (n <= 0) { complete = n == 0; break; }
        total += n;
        if (!gz) { epg_feed(c, (char *)buf, n); }
        else if (!g->header_done) {
            int room = (int)sizeof g->head - g->head_len;
            int take = n < room ? n : room;
            memcpy(g->head + g->head_len, buf, (size_t)take);
            g->head_len += take;
            int used = 0;
            int h = gz_header_parse(g->head, g->head_len, &used);
            if (h < 0) { logf_("EPG: не gzip"); break; }
            if (h == 0) continue;
            g->header_done = 1;
            gz_feed(g, g->head + used, g->head_len - used, c);
            if (take < n) gz_feed(g, buf + take, n - take, c);
        } else {
            gz_feed(g, buf, n, c);
        }
        if (total > EPG_TEXT_MAX) break;
    }
    http_close(&s);
    free(buf);
    free(g);
    int have = 0;
    if (complete && c->prog_started) {
        for (int i = 0; i < chan_n; i++) if (c->newn[i]) { have++; }
    }
    if (have > 0) {
        pthread_mutex_lock(&data_lock);
        free(epgs);
        free(epg_n);
        epgs = c->newepg;
        epg_n = c->newn;
        for (int i = 0; i < chan_n; i++) chans[i].has_epg = epg_n[i] > 0;
        pthread_mutex_unlock(&data_lock);
        c->newepg = NULL;
        c->newn = NULL;
        epg_loaded_at = time(NULL);
        logf_("EPG: готово, %lld КБ, каналов с программой: %d", total / 1024, have);
        save_epg_cache();
    } else {
        logf_("EPG: разбор не удался (%lld КБ)", total / 1024);
    }
    free(c->newepg);
    free(c->newn);
    free(c->map);
    free(c);
    return have > 0 ? 0 : -1;
}

/* кэш программы: индекс канала проверяем по id (плейлист мог смениться) */
static void save_epg_cache(void) {
    char path[512], tmp[520];
    snprintf(path, sizeof path, "%s/epg.tsv", cfg.state);
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    pthread_mutex_lock(&data_lock);
    if (epgs && epg_n) {
        for (int i = 0; i < chan_n; i++) {
            for (int k = 0; k < epg_n[i]; k++) {
                struct prog *p = &epgs[(size_t)i * EPG_MAX + k];
                fprintf(f, "%d\t%s\t%lld\t%lld\t%d\t%s\t%s\n", i, chans[i].id,
                        p->start, p->stop, p->off, p->title, p->desc);
            }
        }
    }
    pthread_mutex_unlock(&data_lock);
    fclose(f);
    rename(tmp, path);
}

static void load_epg_cache(void) {
    char path[512];
    snprintf(path, sizeof path, "%s/epg.tsv", cfg.state);
    FILE *f = fopen(path, "r");
    if (!f) return;
    struct prog *ne = calloc((size_t)chan_n * EPG_MAX, sizeof(*ne));
    unsigned char *nn = calloc((size_t)chan_n ? (size_t)chan_n : 1, 1);
    if (!ne || !nn) { fclose(f); free(ne); free(nn); return; }
    char line[600];
    int loaded = 0;
    long long now = (long long)time(NULL);
    while (fgets(line, sizeof line, f)) {
        trim(line);
        char *save = NULL;
        char *sidx = strtok_r(line, "\t", &save);
        char *id = strtok_r(NULL, "\t", &save);
        char *sst = strtok_r(NULL, "\t", &save);
        char *sen = strtok_r(NULL, "\t", &save);
        char *soff = strtok_r(NULL, "\t", &save);
        char *ttl = strtok_r(NULL, "\t", &save);
        char *dsc = strtok_r(NULL, "\t", &save);
        if (!sidx || !sst || !sen || !ttl) continue;
        int i = atoi(sidx);
        if (i < 0 || i >= chan_n) continue;
        if (id && strcmp(id, chans[i].id)) continue;
        if (nn[i] >= EPG_MAX) continue;
        long long stop = atoll(sen);
        if (stop < now - 1800) continue;
        struct prog *p = &ne[(size_t)i * EPG_MAX + nn[i]];
        p->start = atoll(sst);
        p->stop = stop;
        p->off = soff ? atoi(soff) : 0;
        copy_str(p->title, sizeof p->title, ttl);
        copy_str(p->desc, sizeof p->desc, dsc ? dsc : "");
        nn[i]++;
        loaded++;
    }
    fclose(f);
    if (loaded) {
        pthread_mutex_lock(&data_lock);
        free(epgs); free(epg_n);
        epgs = ne; epg_n = nn;
        for (int i = 0; i < chan_n; i++) chans[i].has_epg = epg_n[i] > 0;
        pthread_mutex_unlock(&data_lock);
        epg_loaded_at = time(NULL);
        logf_("кэш EPG: %d передач", loaded);
    } else {
        free(ne); free(nn);
    }
}

/* вызывать под data_lock */
static int epg_now_locked(int ci, long long now) {
    if (!epgs || !epg_n || ci < 0 || ci >= chan_n) return -1;
    for (int k = 0; k < epg_n[ci]; k++) {
        struct prog *p = &epgs[(size_t)ci * EPG_MAX + k];
        if (p->start <= now && now < p->stop) return k;
    }
    return -1;
}

static int epg_next_locked(int ci, long long now) {
    if (!epgs || !epg_n || ci < 0 || ci >= chan_n) return -1;
    int best = -1;
    long long best_start = 0;
    for (int k = 0; k < epg_n[ci]; k++) {
        struct prog *p = &epgs[(size_t)ci * EPG_MAX + k];
        if (p->start > now && (best < 0 || p->start < best_start)) { best = k; best_start = p->start; }
    }
    return best;
}

/* ------------------------------------------------------------ HLS и кэш */

struct seg_ent {
    char url[600];
    unsigned char *data;
    int len, capacity, readers;
    time_t at;
};

#define SEG_SLOTS 64
static struct seg_ent segs[SEG_SLOTS];
static long seg_bytes;
static pthread_mutex_t seg_lock = PTHREAD_MUTEX_INITIALIZER;

/* A reader pins its slot across send(), never the entire cache lock. */
static struct seg_ent *seg_acquire(const char *url) {
    struct seg_ent *hit = NULL;
    pthread_mutex_lock(&seg_lock);
    time_t now = time(NULL);
    for (int i = 0; i < SEG_SLOTS; i++) {
        struct seg_ent *e = &segs[i];
        if (e->data && now - e->at <= 180 && !strcmp(e->url, url)) {
            e->readers++;
            hit = e;
            break;
        }
    }
    pthread_mutex_unlock(&seg_lock);
    return hit;
}

static void seg_release(struct seg_ent *e) {
    pthread_mutex_lock(&seg_lock);
    e->readers--;
    pthread_mutex_unlock(&seg_lock);
}

static void seg_drop(struct seg_ent *e) {
    seg_bytes -= e->capacity;
    free(e->data);
    memset(e, 0, sizeof *e);
}

/* Takes ownership, including when all slots are busy. */
static void seg_put(const char *url, unsigned char *data, int len, int capacity) {
    if (len <= 0 || len > capacity || capacity > SEG_MAX_KEEP || capacity > SEG_CACHE_MAX || strlen(url) >= sizeof segs[0].url) {
        free(data);
        return;
    }
    struct seg_ent *slot = NULL;
    pthread_mutex_lock(&seg_lock);
    for (int i = 0; i < SEG_SLOTS; i++) {
        struct seg_ent *e = &segs[i];
        if (!e->data && !slot) slot = e;
        if (e->data && !strcmp(e->url, url)) {
            if (e->readers) goto done;
            seg_drop(e);
            slot = e;
            break;
        }
    }
    while (!slot || seg_bytes + capacity > SEG_CACHE_MAX) {
        struct seg_ent *oldest = NULL;
        for (int i = 0; i < SEG_SLOTS; i++) {
            struct seg_ent *e = &segs[i];
            if (e->data && !e->readers && (!oldest || e->at < oldest->at)) oldest = e;
        }
        if (!oldest) goto done;
        seg_drop(oldest);
        slot = oldest;
    }
    slot->data = data;
    slot->len = len;
    slot->at = time(NULL);
    copy_str(slot->url, sizeof slot->url, url);
    slot->capacity = capacity;
    seg_bytes += capacity;
    data = NULL;
done:
    pthread_mutex_unlock(&seg_lock);
    free(data);
}

/* Unknown-length segments grow on demand. Never store a partial segment. */
static void collect_segment(unsigned char **mem, int *cap, int *total, const unsigned char *buf, int n) {
    if (!*mem) return;
    if (n > SEG_MAX_KEEP - *total || n > SEG_CACHE_MAX - *total) goto discard;
    if (*total + n > *cap) {
        int size = *cap * 2;
        if (size < *total + n) size = *total + n;
        if (size > SEG_MAX_KEEP) size = SEG_MAX_KEEP;
        if (size > SEG_CACHE_MAX) size = (int)SEG_CACHE_MAX;
        unsigned char *next = realloc(*mem, (size_t)size);
        if (!next) goto discard;
        *mem = next;
        *cap = size;
    }
    memcpy(*mem + *total, buf, (size_t)n);
    *total += n;
    return;
discard:
    free(*mem);
    *mem = NULL;
}

/* live-плейлисты: короткий кэш, чтобы плеер не дёргал провайдера чаще раза в 1.5 с */
struct live_ent { char ch[12]; char url[600]; char *text; int len; time_t at; };
static struct live_ent lives[8];
static pthread_mutex_t live_lock = PTHREAD_MUTEX_INITIALIZER;

static int live_cached(const char *ch, const char *url, char *out, size_t cap) {
    int len = -1;
    pthread_mutex_lock(&live_lock);
    for (int i = 0; i < 8; i++) {
        if (lives[i].text && !strcmp(lives[i].ch, ch) && !strcmp(lives[i].url, url) &&
            time(NULL) - lives[i].at <= 2) {
            if ((size_t)lives[i].len < cap) {
                len = lives[i].len;
                memcpy(out, lives[i].text, (size_t)len + 1);
            }
            break;
        }
    }
    pthread_mutex_unlock(&live_lock);
    return len;
}

static void live_store(const char *ch, const char *url, const char *text, int len) {
    pthread_mutex_lock(&live_lock);
    int slot = 0;
    long long oldest = 0;
    for (int i = 0; i < 8; i++) {
        if (!lives[i].text) { slot = i; break; }
        if (!lives[i].ch[0] || strcmp(lives[i].ch, ch) == 0) { slot = i; break; }
        if ((long long)lives[i].at < oldest || !oldest) { oldest = lives[i].at; slot = i; }
    }
    free(lives[slot].text);
    lives[slot].text = malloc((size_t)len + 1);
    if (lives[slot].text) {
        memcpy(lives[slot].text, text, (size_t)len);
        lives[slot].text[len] = 0;
        lives[slot].len = len;
        copy_str(lives[slot].ch, sizeof lives[slot].ch, ch);
        copy_str(lives[slot].url, sizeof lives[slot].url, url);
        lives[slot].at = time(NULL);
    }
    pthread_mutex_unlock(&live_lock);
}

/* подкачка сегментов в фоне */
static char pf_q[8][600];
static int pf_n;
static pthread_mutex_t pf_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pf_cond = PTHREAD_COND_INITIALIZER;

static void prefetch(const char *url) {
    struct seg_ent *cached = seg_acquire(url);
    if (cached) { seg_release(cached); return; }
    pthread_mutex_lock(&pf_lock);
    if (pf_n < 8) {
        int dup = 0;
        for (int i = 0; i < pf_n; i++) if (!strcmp(pf_q[i], url)) dup = 1;
        if (!dup) {
            copy_str(pf_q[pf_n], sizeof pf_q[0], url);
            pf_n++;
            pthread_cond_signal(&pf_cond);
        }
    }
    pthread_mutex_unlock(&pf_lock);
}

static void *prefetch_thread(void *arg) {
    (void)arg;
    unsigned char *buf = malloc(65536);
    if (!buf) return NULL;
    for (;;) {
        char url[600] = "";
        pthread_mutex_lock(&pf_lock);
        while (running && pf_n == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 2;
            pthread_cond_timedwait(&pf_cond, &pf_lock, &ts);
        }
        if (!running) { pthread_mutex_unlock(&pf_lock); break; }
        copy_str(url, sizeof url, pf_q[0]);
        memmove(pf_q[0], pf_q[1], (size_t)(pf_n - 1) * sizeof pf_q[0]);
        pf_n--;
        pthread_mutex_unlock(&pf_lock);
        struct hstream s;
        struct hresp r;
        if (http_open(url, NULL, 25000, &s, &r) != 0) continue;
        int cap = r.length > 0 && r.length <= SEG_MAX_KEEP ? (int)r.length : 65536;
        unsigned char *mem = r.status == 200 && r.length <= SEG_MAX_KEEP && r.length <= SEG_CACHE_MAX
                           ? malloc((size_t)cap) : NULL;
        int total = 0;
        while (mem) {
            int n = http_read(&s, buf, 65536);
            if (n == 0) { seg_put(url, mem, total, cap); mem = NULL; break; }
            if (n < 0) break;
            collect_segment(&mem, &cap, &total, buf, n);
        }
        free(mem);
        http_close(&s);
    }
    free(buf);
    return NULL;
}

static int is_master(const char *body) { return strstr(body, "#EXT-X-STREAM-INF") != NULL; }

/* Переписать URI="..." внутри строки тега. kind: 0 сегмент, 1 ключ, 2 плейлист */
static int rewrite_uri_attr(const char *line, int kind, char *out, size_t cap) {
    const char *p = strstr(line, "URI=\"");
    if (!p) { snprintf(out, cap, "%s", line); return 0; }
    size_t pre = (size_t)(p - line) + 5;
    const char *v = p + 5;
    size_t vl = strcspn(v, "\"");
    char url[600];
    if (vl >= sizeof url) vl = sizeof url - 1;
    memcpy(url, v, vl);
    url[vl] = 0;
    char enc[900], path[1000];
    b64url_enc(url, enc, sizeof enc);
    const char *file = kind == 1 ? "key.bin" : kind == 2 ? "play.m3u8" : "seg.ts";
    snprintf(path, sizeof path, "/%s/%s?u=%s", kind == 1 ? "key" : kind == 2 ? "live" : "seg", file, enc);
    snprintf(out, cap, "%.*s%s\"%s", (int)pre, line, path, v + vl + 1);
    return 1;
}

static int rewrite_hls(const char *base, const char *body, char *out, size_t cap) {
    size_t o = 0;
    const char *p = body;
    int master = is_master(body);
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char line[1200];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        p = e ? e + 1 : p + strlen(p);
        char clean[1200];
        copy_str(clean, sizeof clean, line);
        size_t cl = strlen(clean);
        while (cl && (clean[cl - 1] == '\r' || clean[cl - 1] == ' ')) clean[--cl] = 0;
        char res[2200] = "";
        if (clean[0] == '#') {
            if (!strncmp(clean, "#EXT-X-KEY:", 11) || !strncmp(clean, "#EXT-X-SESSION-KEY:", 19)) {
                rewrite_uri_attr(clean, 1, res, sizeof res);
            } else if (!strncmp(clean, "#EXT-X-MAP:", 11)) {
                rewrite_uri_attr(clean, 0, res, sizeof res);
            } else if (!strncmp(clean, "#EXT-X-MEDIA:", 13)) {
                rewrite_uri_attr(clean, 2, res, sizeof res);
            } else {
                copy_str(res, sizeof res, clean);
            }
        } else if (clean[0]) {
            char abs[900];
            url_resolve(base, clean, abs, sizeof abs);
            char enc[1200];
            b64url_enc(abs, enc, sizeof enc);
            int pl = strstr(abs, ".m3u8") != NULL || master;
            snprintf(res, sizeof res, "/%s/%s?u=%s", pl ? "live" : "seg", pl ? "play.m3u8" : "seg.ts", enc);
        }
        size_t rl = strlen(res);
        if (o + rl + 2 >= cap) break;
        memcpy(out + o, res, rl);
        o += rl;
        out[o++] = '\n';
    }
    out[o] = 0;
    return (int)o;
}

/* ------------------------------------------------------------ HTTP-сервер */

static int send_all(int fd, const void *data, size_t len) {
    const char *p = data;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) { p += n; len -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static void respond(int fd, int status, const char *ctype, const char *extra,
                    const char *body, int len) {
    char head[1024];
    const char *reason = status == 200 ? "OK" : status == 206 ? "Partial Content" :
                         status == 401 ? "Unauthorized" : status == 404 ? "Not Found" :
                         status == 503 ? "Service Unavailable" : "Bad Gateway";
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
                     "Access-Control-Allow-Origin: *\r\n%sConnection: close\r\n\r\n",
                     status, reason, ctype, len, extra ? extra : "");
    send_all(fd, head, (size_t)n);
    if (body && len) send_all(fd, body, (size_t)len);
}

struct reqline {
    char method[8];
    char path[1024];
    char query[1024];
    char range[64];
    int head_only;
};

static int parse_request(const char *raw, struct reqline *q) {
    memset(q, 0, sizeof(*q));
    char line[1200];
    const char *e = strstr(raw, "\r\n");
    size_t len = e ? (size_t)(e - raw) : strlen(raw);
    if (len >= sizeof line) return -1;
    memcpy(line, raw, len);
    line[len] = 0;
    char ver[16];
    if (sscanf(line, "%7s %1023s %15s", q->method, q->path, ver) < 2) return -1;
    if (strcmp(q->method, "GET") && strcmp(q->method, "HEAD")) return -1;
    q->head_only = !strcmp(q->method, "HEAD");
    char *qm = strchr(q->path, '?');
    if (qm) { *qm = 0; copy_str(q->query, sizeof q->query, qm + 1); }
    /* Range ищем без учёта регистра */
    for (const char *p = e ? e + 2 : NULL; p && *p; ) {
        if (!strncasecmp(p, "Range:", 6)) {
            const char *v = p + 6;
            while (*v == ' ') v++;
            size_t l = strcspn(v, "\r\n");
            if (l >= sizeof q->range) l = sizeof q->range - 1;
            memcpy(q->range, v, l);
            q->range[l] = 0;
            break;
        }
        const char *nl = strstr(p, "\r\n");
        p = nl ? nl + 2 : NULL;
    }
    return 0;
}

static int qs_get(const char *query, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    const char *p = query;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char *v = p + kl + 1;
            size_t n = strcspn(v, "&");
            char tmp[1200];
            if (n >= sizeof tmp) n = sizeof tmp - 1;
            memcpy(tmp, v, n);
            tmp[n] = 0;
            url_decode(tmp, out, cap);
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

static int page_arg(const char *query, const char *key, int def) {
    char v[32];
    if (!qs_get(query, key, v, sizeof v) || !v[0]) return def;
    char *end;
    long n = strtol(v, &end, 10);
    return *end || n < 0 || n > INT32_MAX ? def : (int)n;
}

/* ------------------------------------------------------------ портал (XML) */

static int group_list(char groups[][64], int *counts, int max) {
    int n = 0;
    for (int i = 0; i < chan_n && n < max; i++) {
        int found = -1;
        for (int k = 0; k < n; k++) if (!strcmp(groups[k], chans[i].group)) { found = k; break; }
        if (found < 0) {
            copy_str(groups[n], 64, chans[i].group);
            counts[n] = 1;
            n++;
        } else counts[found]++;
    }
    return n;
}

static void utf8_cut(char *s, size_t max_bytes) {
    size_t n = strlen(s);
    if (n <= max_bytes) return;
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    s[cut] = 0;
}

static void channel_sub_locked(int i, char *out, size_t cap) {
    long long now = (long long)time(NULL);
    char t1[8] = "", t2[8] = "";
    int a = epg_now_locked(i, now), b = epg_next_locked(i, now);
    if (a >= 0) {
        struct prog *p = &epgs[(size_t)i * EPG_MAX + a];
        fmt_time(p->start, p->off, t1, sizeof t1);
        snprintf(out, cap, "%s · %s %s", chans[i].group, t1, p->title);
        if (b >= 0) {
            struct prog *q = &epgs[(size_t)i * EPG_MAX + b];
            fmt_time(q->start, q->off, t2, sizeof t2);
            size_t l = strlen(out);
            snprintf(out + l, cap - l, " · далее %s %s", t2, q->title);
        }
        utf8_cut(out, 150);
    } else {
        snprintf(out, cap, "%s", chans[i].group);
    }
}

/* Список каналов по индексам. Возврат длины тела. */
static int list_channels(char *body, const int *idx, int total, int start, int count) {
    size_t o = 0;
    if (start > total) start = total;
    if (count > total - start) count = total - start;
    o += (size_t)snprintf(body + o, BODY_MAX - o,
                          "<MediaContainer size=\"%d\" totalSize=\"%d\">\n", count, total);
    pthread_mutex_lock(&data_lock);
    for (int k = start; k < total && k < start + count; k++) {
        int i = idx[k];
        char sub[160], title[300], sum[600], thumb[32] = "";
        channel_sub_locked(i, sub, sizeof sub);
        xml_esc(chans[i].name, title, sizeof title);
        xml_esc(sub, sum, sizeof sum);
        if (chans[i].logo[0]) snprintf(thumb, sizeof thumb, "/thumb/%s", chans[i].id);
        if (is_fav(i)) {
            char star[340];
            snprintf(star, sizeof star, "★ %s", title);
            copy_str(title, sizeof title, star);
        }
        o += (size_t)snprintf(body + o, BODY_MAX - o,
                              "<Video ratingKey=\"%s\" type=\"movie\" title=\"%s\" summary=\"%s\" thumb=\"%s\"/>\n",
                              chans[i].id, title, sum, thumb);
        if (o > BODY_MAX - 2048) break;
    }
    pthread_mutex_unlock(&data_lock);
    snprintf(body + o, BODY_MAX - o, "</MediaContainer>\n");
    return (int)strlen(body);
}

static int build_now(char *body, int start, int count) {
    int *idx = malloc((size_t)chan_n * sizeof(int) + 8);
    if (!idx) return 0;
    int n = 0;
    long long now = (long long)time(NULL);
    pthread_mutex_lock(&data_lock);
    for (int i = 0; i < chan_n; i++) if (epg_now_locked(i, now) >= 0) idx[n++] = i;
    pthread_mutex_unlock(&data_lock);
    int r = list_channels(body, idx, n, start, count);
    free(idx);
    return r;
}

static int build_all(char *body, const char *group, int start, int count) {
    if (!group[0]) {
        char (*groups)[64] = malloc(sizeof(char[64]) * 256);
        int counts[256];
        if (!groups) return 0;
        pthread_mutex_lock(&data_lock);
        int n = group_list(groups, counts, 256);
        pthread_mutex_unlock(&data_lock);
        size_t o = 0;
        int shown = 0;
        int page = start < n ? n - start : 0;
        if (page > count) page = count;
        o += (size_t)snprintf(body + o, BODY_MAX - o,
                              "<MediaContainer size=\"%d\" totalSize=\"%d\">\n", page, n);
        for (int i = 0; i < n; i++) {
            if (i < start) continue;
            if (shown >= count) break;
            char g[300], key[400], title[400];
            xml_esc(groups[i], g, sizeof g);
            url_encode(groups[i], key, sizeof key);
            snprintf(title, sizeof title, "%s · %d", g, counts[i]);
            o += (size_t)snprintf(body + o, BODY_MAX - o,
                                  "<Directory key=\"/library/sections/all/all?group=%s\" type=\"show\" title=\"%s\"/>\n",
                                  key, title);
            shown++;
        }
        snprintf(body + o, BODY_MAX - o, "</MediaContainer>\n");
        free(groups);
        return (int)strlen(body);
    }
    int *idx = malloc((size_t)chan_n * sizeof(int) + 8);
    if (!idx) return 0;
    int n = 0;
    pthread_mutex_lock(&data_lock);
    for (int i = 0; i < chan_n; i++) if (!strcmp(chans[i].group, group)) idx[n++] = i;
    pthread_mutex_unlock(&data_lock);
    int r = list_channels(body, idx, n, start, count);
    free(idx);
    return r;
}

static int build_details(char *body, const char *key, int play) {
    int i = chan_by_id(key);
    if (i < 0) return 0;
    char title[300], details[300], t1[8], t2[8], thumb[32] = "";
    char esc_t[1200], esc_s[6000];
    char summary[2600];
    pthread_mutex_lock(&data_lock);
    xml_esc(chans[i].name, title, sizeof title);
    if (chans[i].logo[0]) snprintf(thumb, sizeof thumb, "/thumb/%s", chans[i].id);
    xml_esc(chans[i].group, details, sizeof details);
    long long now = (long long)time(NULL);
    int a = epg_now_locked(i, now), b = epg_next_locked(i, now);
    char line1[600] = "", line2[400] = "";
    if (a >= 0) {
        struct prog *p = &epgs[(size_t)i * EPG_MAX + a];
        char t3[8];
        fmt_time(p->start, p->off, t1, sizeof t1);
        fmt_time(p->stop, p->off, t3, sizeof t3);
        snprintf(line1, sizeof line1, "Сейчас: %s–%s %s.%s%s", t1, t3, p->title,
                 p->desc[0] ? " " : "", p->desc);
    }
    if (b >= 0) {
        struct prog *q = &epgs[(size_t)i * EPG_MAX + b];
        fmt_time(q->start, q->off, t2, sizeof t2);
        snprintf(line2, sizeof line2, "Далее: %s %s", t2, q->title);
    }
    char host[200] = "", tmp[700];
    copy_str(tmp, sizeof tmp, chans[i].url);
    char *p = strstr(tmp, "://");
    if (p) { p += 3; size_t l = strcspn(p, "/:"); if (l < sizeof host) { memcpy(host, p, l); host[l] = 0; } }
    snprintf(summary, sizeof summary, "%s\n%s\n\nГруппа: %s\nИсточник: %s%s",
             line1, line2, chans[i].group, host, play ? "\nПоток: HLS через прокси" : "");
    utf8_cut(summary, sizeof summary - 1);
    xml_esc(summary, esc_s, sizeof esc_s);
    int fid = is_fav(i);
    pthread_mutex_unlock(&data_lock);
    char part[300] = "";
    if (play) snprintf(part, sizeof part,
                       "<Media id=\"1\"><Part id=\"1\" key=\"http://127.0.0.1:%d/live/%s.m3u8\"/></Media>",
                       cfg.sport, key);
    snprintf(body, BODY_MAX,
             "<MediaContainer size=\"1\"><Video ratingKey=\"%s\" type=\"movie\" title=\"%s\" "
             "summary=\"%s\" details=\"группа %s\" favorite=\"%d\" duration=\"0\" thumb=\"%s\">%s</Video></MediaContainer>\n",
             key, title, esc_s, details, fid, thumb, part);
    (void)esc_t;
    return (int)strlen(body);
}

static int build_children(char *body, const char *key, int start, int count) {
    int i = chan_by_id(key);
    if (i < 0) return 0;
    size_t o = 0;
    pthread_mutex_lock(&data_lock);
    int n = epg_n && epg_n[i] ? epg_n[i] : 0;
    /* ближайшие к «сейчас» — в конце; показываем все, начиная с текущей */
    int first = 0;
    long long now = (long long)time(NULL);
    while (first < n && epgs[(size_t)i * EPG_MAX + first].stop <= now) first++;
    int total = n - first;
    if (start > total) start = total;
    if (count > total - start) count = total - start;
    first += start;
    o += (size_t)snprintf(body + o, BODY_MAX - o,
                          "<MediaContainer size=\"%d\" totalSize=\"%d\">\n", count, total);
    for (int k = first; k < first + count; k++) {
        struct prog *p = &epgs[(size_t)i * EPG_MAX + k];
        char t1[8], t2[8], title[200], esc_t[400], esc_s[400];
        fmt_time(p->start, p->off, t1, sizeof t1);
        fmt_time(p->stop, p->off, t2, sizeof t2);
        snprintf(title, sizeof title, "%s–%s  %s", t1, t2, p->title);
        xml_esc(title, esc_t, sizeof esc_t);
        xml_esc(p->desc[0] ? p->desc : chans[i].name, esc_s, sizeof esc_s);
        o += (size_t)snprintf(body + o, BODY_MAX - o,
                              "<Video ratingKey=\"p%s_%lld\" type=\"clip\" title=\"%s\" summary=\"%s\"/>\n",
                              chans[i].id, p->start, esc_t, esc_s);
        if (o > BODY_MAX - 2048) break;
    }
    pthread_mutex_unlock(&data_lock);
    snprintf(body + o, BODY_MAX - o, "</MediaContainer>\n");
    return (int)strlen(body);
}

static int build_program(char *body, const char *key) {
    if (key[0] != 'p') return 0;
    const char *us = strrchr(key, '_');
    if (!us) return 0;
    long long start = atoll(us + 1);
    char cid[20];
    size_t l = (size_t)(us - key - 1);
    if (l >= sizeof cid) return 0;
    memcpy(cid, key + 1, l);
    cid[l] = 0;
    int i = chan_by_id(cid);
    if (i < 0) return 0;
    int found = -1;
    pthread_mutex_lock(&data_lock);
    for (int k = 0; epg_n && k < epg_n[i]; k++)
        if (epgs[(size_t)i * EPG_MAX + k].start == start) { found = k; break; }
    if (found < 0) { pthread_mutex_unlock(&data_lock); return 0; }
    struct prog *p = &epgs[(size_t)i * EPG_MAX + found];
    char t1[8], t2[8], esc_t[300], esc_s[600], summary[600];
    fmt_time(p->start, p->off, t1, sizeof t1);
    fmt_time(p->stop, p->off, t2, sizeof t2);
    snprintf(summary, sizeof summary, "%s–%s · %s\n%s", t1, t2, chans[i].name,
             p->desc[0] ? p->desc : "Описание недоступно.");
    xml_esc(p->title, esc_t, sizeof esc_t);
    xml_esc(summary, esc_s, sizeof esc_s);
    pthread_mutex_unlock(&data_lock);
    snprintf(body, BODY_MAX,
             "<MediaContainer size=\"1\"><Video ratingKey=\"%s\" type=\"clip\" title=\"%s\" "
             "summary=\"%s\" duration=\"0\"></Video></MediaContainer>\n", key, esc_t, esc_s);
    return (int)strlen(body);
}

static int build_search(char *body, const char *query, int start, int count) {
    char q[256];
    utf8_lower(query, q, sizeof q);
    if (!q[0]) return 0;
    int *idx = malloc((size_t)chan_n * sizeof(int) + 8);
    if (!idx) return 0;
    int n = 0;
    pthread_mutex_lock(&data_lock);
    for (int i = 0; i < chan_n; i++) {
        char low[256];
        utf8_lower(chans[i].name, low, sizeof low);
        if (strstr(low, q)) idx[n++] = i;
    }
    pthread_mutex_unlock(&data_lock);
    int r = list_channels(body, idx, n, start, count);
    free(idx);
    return r;
}

static int build_sections(char *body) {
    size_t o = 0;
    o += (size_t)snprintf(body + o, BODY_MAX - o, "<MediaContainer size=\"4\">\n");
    o += (size_t)snprintf(body + o, BODY_MAX - o, "<Directory key=\"/library/sections/fav/all\" type=\"movie\" title=\"Избранное\"/>\n");
    o += (size_t)snprintf(body + o, BODY_MAX - o, "<Directory key=\"/library/sections/recent/all\" type=\"movie\" title=\"Недавние\"/>\n");
    o += (size_t)snprintf(body + o, BODY_MAX - o, "<Directory key=\"/library/sections/now/all\" type=\"movie\" title=\"Сейчас в эфире\"/>\n");
    o += (size_t)snprintf(body + o, BODY_MAX - o, "<Directory key=\"/library/sections/all/all\" type=\"show\" title=\"Все каналы\"/>\n");
    snprintf(body + o, BODY_MAX - o, "</MediaContainer>\n");
    return (int)strlen(body);
}

static int portal_dispatch(char *body, const char *path, const char *query, int sport) {
    int start = page_arg(query, "X-Plex-Container-Start", 0);
    int count = page_arg(query, "X-Plex-Container-Size", PAGE_MAX);
    if (count > PAGE_MAX) count = PAGE_MAX;
    body[0] = 0;
    if (!strcmp(path, "/") || !strcmp(path, "/status") || !strcmp(path, "/identity")) {
        if (!strcmp(path, "/status")) {
            int with_epg = 0;
            pthread_mutex_lock(&data_lock);
            for (int i = 0; i < chan_n; i++) if (chans[i].has_epg) with_epg++;
            pthread_mutex_unlock(&data_lock);
            snprintf(body, BODY_MAX,
                     "{\"channels\":%d,\"epg_channels\":%d,\"favorites\":%d,\"recent\":%d,"
                     "\"playlist\":\"%s\",\"source\":\"%s\",\"epg\":\"%s\",\"m3u_loaded\":%ld,\"epg_loaded\":%ld}\n",
                     chan_n, with_epg, fav_n, recent_n, cfg.m3u, m3u_source, cfg.epg,
                     (long)m3u_loaded_at, (long)epg_loaded_at);
            return 200;
        }
        snprintf(body, BODY_MAX, "<MediaContainer machineIdentifier=\"xreal-iptv\" signedIn=\"1\" configured=\"1\"/>\n");
    } else if (!strcmp(path, "/library/sections")) {
        build_sections(body);
    } else if (!strncmp(path, "/library/sections/", 18)) {
        /* клиент просит и /library/sections/fav, и /library/sections/fav/all */
        const char *sec = path + 18;
        char id[32];
        copy_str(id, sizeof id, sec);
        char *slash = strchr(id, '/');
        if (slash) *slash = 0;
        if (!strcmp(id, "fav") || !strcmp(id, "favorites")) {
            list_channels(body, favs, fav_n, start, count);
        } else if (!strcmp(id, "recent") || !strcmp(id, "recentlyAdded")) {
            list_channels(body, recents, recent_n, start, count);
        } else if (!strcmp(id, "now")) {
            build_now(body, start, count);
        } else if (!strcmp(id, "all")) {
            char group[128] = "";
            qs_get(query, "group", group, sizeof group);
            build_all(body, group, start, count);
        } else {
            return 404;
        }
    } else if (!strcmp(path, "/hubs/continueWatching/items")) {
        list_channels(body, recents, recent_n, start, count);
    } else if (!strcmp(path, "/library/recentlyAdded")) {
        list_channels(body, recents, recent_n, start, count);
    } else if (!strncmp(path, "/library/metadata/", 18)) {
        const char *key = path + 18;
        char k[64];
        copy_str(k, sizeof k, key);
        char *slash = strchr(k, '/');
        if (slash) {
            *slash = 0;
            if (!strcmp(slash + 1, "children")) { build_children(body, k, start, count); return 200; }
            return 404;
        }
        int play = 0;
        char pv[8];
        if (qs_get(query, "play", pv, sizeof pv)) play = !strcmp(pv, "1");
        if (k[0] == 'p') {
            if (!build_program(body, k)) return 404;
            return 200;
        }
        if (!build_details(body, k, play)) return 404;
        if (play) {
            int i = chan_by_id(k);
            if (i >= 0) recent_add(i);
        }
        return 200;
    } else if (!strcmp(path, "/search") || !strcmp(path, "/hubs/search")) {
        char q[256] = "";
        if (!qs_get(query, "query", q, sizeof q)) qs_get(query, "q", q, sizeof q);
        build_search(body, q, start, count);
    } else if (!strcmp(path, "/fav")) {
        char id[16] = "", on[8] = "";
        qs_get(query, "id", id, sizeof id);
        qs_get(query, "on", on, sizeof on);
        int i = chan_by_id(id);
        if (i >= 0) fav_toggle(i, !strcmp(on, "1"));
        snprintf(body, BODY_MAX, "<MediaContainer size=\"1\" favorite=\"%d\"/>\n", i >= 0 && is_fav(i));
    } else if (!strcmp(path, "/:/timeline")) {
        snprintf(body, BODY_MAX, "<MediaContainer size=\"0\"/>\n");
    } else if (!strcmp(path, "/video/:/transcode/universal/stop")) {
        snprintf(body, BODY_MAX, "<MediaContainer size=\"0\"/>\n");
    } else {
        (void)sport;
        return 404;
    }
    return 200;
}

/* ------------------------------------------------------------ поток (HLS) */

/* Все сегменты из свежего плейлиста — в фоновую подкачку: плеер не должен ждать
 * сеть на границе сегмента (это те самые короткие подвисания картинки). */
static void prefetch_playlist_segments(const char *text) {
    char segs_local[6][600];
    int n = 0;
    const char *p = text;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l > 12 && !strncmp(p, "/seg/", 5)) {
            const char *q = strstr(p, "?u=");
            if (q && q < p + l) {
                char enc[560];
                size_t el = (size_t)(p + l - (q + 3));
                if (el < sizeof enc) {
                    memcpy(enc, q + 3, el);
                    enc[el] = 0;
                    char dec[600];
                    if (b64url_dec(enc, dec, sizeof dec) > 0) {
                        copy_str(segs_local[n % 6], sizeof segs_local[0], dec);
                        n++;
                    }
                }
            }
        }
        p = e ? e + 1 : NULL;
    }
    for (int k = 0; k < (n < 6 ? n : 6); k++)
        if (segs_local[k][0]) prefetch(segs_local[k]);
}

static int live_text(const char *ch, const char *url, char *out, size_t cap) {
    int len = live_cached(ch, url, out, cap);
    if (len >= 0) {
        prefetch_playlist_segments(out);
        return len;
    }
    char *body = malloc(262144);
    if (!body) return -1;
    int n = http_get_all(url, body, 262144, 15000);
    if (n <= 0) { free(body); return -1; }
    int r = rewrite_hls(url, body, out, cap);
    free(body);
    if (r > 0) {
        live_store(ch, url, out, r);
        prefetch_playlist_segments(out);
    }
    return r;
}

static void serve_segment(int fd, const char *url, const char *range, int head_only) {
    struct seg_ent *cached = range[0] ? NULL : seg_acquire(url);
    if (cached) {
        char extra[160] = "";
        snprintf(extra, sizeof extra, "Accept-Ranges: bytes\r\n");
        respond(fd, 200, "video/mp2t", extra, (const char *)cached->data, cached->len);
        seg_release(cached);
        return;
    }
    struct hstream s;
    struct hresp r;
    char extra_hdr[128] = "";
    if (range[0]) snprintf(extra_hdr, sizeof extra_hdr, "Range: %s\r\n", range);
    int orc = http_open(url, extra_hdr, 30000, &s, &r);
    if (orc != 0) {
        logf_("seg: open %d (%s)", orc, url);
        respond(fd, 502, "text/plain", NULL, "stream error", 12);
        return;
    }
    char head[512];
    const char *ctype = r.ctype[0] ? r.ctype : "video/mp2t";
    char length[64] = "", content_range[128] = "";
    if (r.length >= 0) snprintf(length, sizeof length, "Content-Length: %lld\r\n", r.length);
    if (r.content_range[0]) snprintf(content_range, sizeof content_range, "Content-Range: %s\r\n", r.content_range);
    int hn = snprintf(head, sizeof head,
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nAccept-Ranges: bytes\r\n%s%sConnection: close\r\n\r\n",
                      r.status, r.status == 206 ? "Partial Content" : "OK", ctype, length, content_range);
    if (hn <= 0 || hn >= (int)sizeof head || send_all(fd, head, (size_t)hn) || head_only) {
        http_close(&s);
        return;
    }
    unsigned char *buf = malloc(65536);
    if (!buf) { http_close(&s); return; }
    int cap = r.length > 0 && r.length <= SEG_MAX_KEEP ? (int)r.length : 65536;
    unsigned char *mem = !range[0] && r.status == 200 && r.length <= SEG_MAX_KEEP && r.length <= SEG_CACHE_MAX
                       ? malloc((size_t)cap) : NULL;
    int total = 0;
    for (;;) {
        int n = http_read(&s, buf, 65536);
        if (n == 0) {
            if (mem) seg_put(url, mem, total, cap);
            mem = NULL;
            break;
        }
        if (n < 0 || send_all(fd, buf, (size_t)n)) break;
        collect_segment(&mem, &cap, &total, buf, n);
    }
    free(mem);
    free(buf);
    http_close(&s);
}

static void serve_key(int fd, const char *url, int head_only) {
    char key[64];
    int n = http_get_all(url, key, sizeof key - 1, 15000);
    if (n < 0) { respond(fd, 502, "text/plain", NULL, "key error", 9); return; }
    respond(fd, 200, "application/octet-stream", NULL, key, n);
    (void)head_only;
}

static void serve_logo(int fd, const char *path, int head_only) {
    char id[16];
    const char *p = path + 7;
    size_t n = strcspn(p, "/?");
    if (!n || n >= sizeof id) { respond(fd, 404, "text/plain", NULL, "no logo", 7); return; }
    memcpy(id, p, n); id[n] = 0;
    char url[512] = "";
    pthread_mutex_lock(&data_lock);
    int i = chan_by_id(id);
    if (i >= 0) copy_str(url, sizeof url, chans[i].logo);
    pthread_mutex_unlock(&data_lock);
    if (!url[0]) { respond(fd, 404, "text/plain", NULL, "no logo", 7); return; }
    char *data = malloc(512 * 1024);
    if (!data) { respond(fd, 503, "text/plain", NULL, "mem", 3); return; }
    int got = http_get_all(url, data, 512 * 1024, 4000);
    if (got <= 0) respond(fd, 502, "text/plain", NULL, "logo error", 10);
    else respond(fd, 200, "application/octet-stream", "Cache-Control: public, max-age=86400\r\n", data, got);
    free(data);
    (void)head_only;
}

static void stream_dispatch(int fd, struct reqline *q) {
    char enc[1200], u[600];
    if (!strncmp(q->path, "/live", 5) && qs_get(q->query, "u", enc, sizeof enc)) {
        if (b64url_dec(enc, u, sizeof u) <= 0) { respond(fd, 400, "text/plain", NULL, "bad url", 7); return; }
        char *body = malloc(262144);
        if (!body) { respond(fd, 503, "text/plain", NULL, "mem", 3); return; }
        int n = live_text("v", u, body, 262144);
        if (n <= 0) { respond(fd, 502, "text/plain", NULL, "playlist error", 14); free(body); return; }
        respond(fd, 200, "application/vnd.apple.mpegurl", NULL, body, n);
        free(body);
        return;
    }
    if (!strncmp(q->path, "/live/", 6) && !qs_get(q->query, "u", enc, sizeof enc)) {
        char id[16];
        const char *p = q->path + 6;
        size_t l = strcspn(p, ".");
        if (l >= sizeof id) { respond(fd, 404, "text/plain", NULL, "no", 2); return; }
        memcpy(id, p, l);
        id[l] = 0;
        char base[600];
        pthread_mutex_lock(&data_lock);
        int i = chan_by_id(id);
        if (i >= 0) copy_str(base, sizeof base, stream_url_for(i));
        pthread_mutex_unlock(&data_lock);
        if (i < 0) { respond(fd, 404, "text/plain", NULL, "no channel", 10); return; }
        char *body = malloc(262144);
        if (!body) { respond(fd, 503, "text/plain", NULL, "mem", 3); return; }
        int n = live_text(id, base, body, 262144);
        if (n <= 0) {
            respond(fd, 502, "text/plain", NULL, "playlist error", 14);
            free(body);
            return;
        }
        respond(fd, 200, "application/vnd.apple.mpegurl", NULL, body, n);
        free(body);
        return;
    }
    if (!strncmp(q->path, "/seg", 4) && qs_get(q->query, "u", enc, sizeof enc)) {
        if (b64url_dec(enc, u, sizeof u) <= 0) { respond(fd, 400, "text/plain", NULL, "bad url", 7); return; }
        serve_segment(fd, u, q->range, q->head_only);
        return;
    }
    if (!strncmp(q->path, "/key", 4) && qs_get(q->query, "u", enc, sizeof enc)) {
        if (b64url_dec(enc, u, sizeof u) <= 0) { respond(fd, 400, "text/plain", NULL, "bad url", 7); return; }
        serve_key(fd, u, q->head_only);
        return;
    }
    if (!strcmp(q->path, "/status")) {
        char body[256];
        pthread_mutex_lock(&catalog_lock);
        int n = snprintf(body, sizeof body, "{\"channels\":%d,\"favorites\":%d}", chan_n, fav_n);
        pthread_mutex_unlock(&catalog_lock);
        respond(fd, 200, "application/json", NULL, body, n);
        return;
    }
    respond(fd, 404, "text/plain", NULL, "not found", 9);
}

/* --------------------------------------------------------- рабочие потоки */

static void *refresh_thread(void *arg) {
    (void)arg;
    int first = 1;
    for (;;) {
        int wait_s = first ? 2 : 60;
        first = 0;
        for (int s = 0; s < wait_s && running; s++) sleep(1);
        if (!running) break;
        time_t now = time(NULL);
        int due = !m3u_loaded_at || now - m3u_loaded_at > cfg.refresh_h * 3600;
        if (!due && !is_url(cfg.m3u)) {
            /* папка: новый или изменённый файл подхватываем сразу */
            char f[600];
            time_t mt = 0;
            long sz = 0;
            if (pick_source(f, sizeof f, &mt, &sz) == 0) {
                if (!m3u_source[0] || strcmp(f, m3u_source) || mt != m3u_source_mtime || sz != m3u_source_size) {
                    logf_("плейлист: папка изменилась (%s)", f);
                    due = 1;
                }
            }
        }
        if (due) fetch_playlist();
        if (!cfg.epg[0]) continue;
        if (!epg_loaded_at || now - epg_loaded_at > cfg.epg_h * 3600) {
            fetch_epg();
        }
    }
    return NULL;
}

/* после нового EPG индексы каналов прежние; ничего не делаем, но оставим хук */

/* Read only complete headers. One deadline covers all fragments. */
static int read_http_header(int fd, char *buf, size_t cap, int timeout_ms) {
    long long deadline = ms_now() + timeout_ms;
    size_t n = 0;
    while (n + 1 < cap) {
        long long left = deadline - ms_now();
        if (left <= 0) break;
        struct pollfd p = { fd, POLLIN, 0 };
        int ready = poll(&p, 1, (int)left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;
        ssize_t r = recv(fd, buf + n, cap - n - 1, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        size_t start = n > 3 ? n - 3 : 0;
        n += (size_t)r;
        buf[n] = 0;
        char *end = strstr(buf + start, "\r\n\r\n");
        if (end) { end[4] = 0; return 0; }
    }
    return -1;
}

static void *conn_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval timeout = { .tv_sec = 10 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    char raw[9216];
    struct reqline q;
    if (read_http_header(fd, raw, sizeof raw, 5000) == 0 && parse_request(raw, &q) == 0) {
        if (q.head_only && !strncmp(q.path, "/seg", 4)) q.head_only = 0;
        if (!strncmp(q.path, "/thumb/", 7)) {
            serve_logo(fd, q.path, q.head_only);
        } else
        /* порт определяем по пути: /live,/seg,/key — поток */
        if (!strncmp(q.path, "/live", 5) || !strncmp(q.path, "/seg", 4) || !strncmp(q.path, "/key", 4)) {
            stream_dispatch(fd, &q);
        } else {
            char *body = malloc(BODY_MAX);
            if (body) {
                pthread_mutex_lock(&catalog_lock);
                int status = portal_dispatch(body, q.path, q.query, cfg.sport);
                pthread_mutex_unlock(&catalog_lock);
                const char *ct = status == 200 && q.path[0] == '/' && strstr(q.path, "status") ?
                                 "application/json" : "text/xml; charset=utf-8";
                respond(fd, status, ct, NULL, body, (int)strlen(body));
                free(body);
            } else respond(fd, 503, "text/plain", NULL, "mem", 3);
        }
    }
    close(fd);
    return NULL;
}


/* ------------------------------------------------------------------- main */

static void on_signal(int sig) { (void)sig; running = 0; }

static void cfg_value(const char *key, const char *v, char *dst, size_t cap) {
    if (!strcmp(key, "M3U") || !strcmp(key, "PLAYLIST")) copy_str(dst, cap, v);
    else if (!strcmp(key, "EPG") || !strcmp(key, "EPG_URL")) copy_str(dst, cap, v);
}

static void cfg_load(void) {
    const char *path = getenv("XREAL_IPTV_CONF");
    if (!path || !*path) path = XREAL_IPTV_CONF;
    FILE *f = fopen(path, "r");
    if (!f) { logf_("конфига нет: %s (беру умолчания)", path); return; }
    char line[1400];
    while (fgets(line, sizeof line, f)) {
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line, *val = eq + 1;
        trim(key);
        trim(val);
        if (!strcmp(key, "M3U") || !strcmp(key, "PLAYLIST")) copy_str(cfg.m3u, sizeof cfg.m3u, val);
        else if (!strcmp(key, "M3U_DIR")) copy_str(cfg.m3u_dir, sizeof cfg.m3u_dir, val);
        else if (!strcmp(key, "EPG") || !strcmp(key, "EPG_URL")) copy_str(cfg.epg, sizeof cfg.epg, val);
        else if (!strcmp(key, "PORT")) cfg.port = atoi(val);
        else if (!strcmp(key, "STREAM_PORT")) cfg.sport = atoi(val);
        else if (!strcmp(key, "REFRESH_H")) cfg.refresh_h = atoi(val);
        else if (!strcmp(key, "EPG_REFRESH_H")) cfg.epg_h = atoi(val);
        else if (!strcmp(key, "SEG_CACHE_MB")) {
            int mb = atoi(val);
            if (mb >= 4 && mb <= 96) seg_cache_max = (long)mb * 1024 * 1024;
        }
        else if (!strcmp(key, "DIR")) copy_str(cfg.dir, sizeof cfg.dir, val);
        else if (!strcmp(key, "CACHE")) copy_str(cfg.state, sizeof cfg.state, val);
    }
    fclose(f);
    logf_("конфиг: m3u=%s epg=%s port=%d/%d", cfg.m3u, cfg.epg, cfg.port, cfg.sport);
}

static int listen_on(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                              .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(fd, 32) < 0) {
        logf_("порт %d: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--portal") && i + 1 < argc) cfg.port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--stream") && i + 1 < argc) cfg.sport = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--m3u") && i + 1 < argc) copy_str(cfg.m3u, sizeof cfg.m3u, argv[++i]);
        else if (!strcmp(argv[i], "--epg") && i + 1 < argc) copy_str(cfg.epg, sizeof cfg.epg, argv[++i]);
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc) copy_str(cfg.dir, sizeof cfg.dir, argv[++i]);
        else if (!strcmp(argv[i], "--config") && i + 1 < argc) setenv("XREAL_IPTV_CONF", argv[++i], 1);
        else if (!strcmp(argv[i], "--epg-now")) epg_now_wanted = 1;
    }
    cfg_load();
    if (!strcmp(cfg.state, "/usrdata/iptv/cache") && strcmp(cfg.dir, "/usrdata/iptv"))
        snprintf(cfg.state, sizeof cfg.state, "%s/cache", cfg.dir);
    mkdir_p(cfg.dir);
    mkdir_p(cfg.state);
    {
        char path[512];
        snprintf(path, sizeof path, "%s/iptv.pid", cfg.dir);
        FILE *f = fopen(path, "w");
        if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
    }
    logf_("старт: portal %d, stream %d", cfg.port, cfg.sport);

    if (load_playlist_cache() != 0) {
        logf_("кэша плейлиста нет — загружу в фоне");
    } else {
        /* запомним, из какого файла собран кэш, чтобы заметить новый в папке */
        {
            char f[600];
            time_t mt = 0;
            long sz = 0;
            if (pick_source(f, sizeof f, &mt, &sz) == 0) {
                copy_str(m3u_source, sizeof m3u_source, f);
                m3u_source_mtime = mt;
                m3u_source_size = sz;
            }
        }
        /* кэш есть: обновим в фоне, если старый */
        struct stat st;
        char path[512];
        snprintf(path, sizeof path, "%s/playlist.tsv", cfg.state);
        if (stat(path, &st) == 0) m3u_loaded_at = st.st_mtime;
    }
    favorites_load();
    recents_load();
    load_epg_cache();
    if (epg_now_wanted && cfg.epg[0]) fetch_epg();

    int lp = listen_on(cfg.port);
    int ls = listen_on(cfg.sport);
    if (lp < 0 || ls < 0) return 1;

    pthread_t th;
    if (pthread_create(&th, NULL, refresh_thread, NULL) == 0) pthread_detach(th);
    if (pthread_create(&th, NULL, prefetch_thread, NULL) == 0) pthread_detach(th);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);

    while (running) {
        struct pollfd p[2] = { { lp, POLLIN, 0 }, { ls, POLLIN, 0 } };
        if (poll(p, 2, 800) <= 0) continue;
        for (int k = 0; k < 2; k++) {
            if (!(p[k].revents & POLLIN)) continue;
            int fd = accept(p[k].fd, NULL, NULL);
            if (fd < 0) continue;
            pthread_t t;
            if (pthread_create(&t, &attr, conn_thread, (void *)(intptr_t)fd) == 0) pthread_detach(t);
            else close(fd);
        }
    }
    logf_("останов");
    close(lp);
    close(ls);
    {
        char path[512];
        snprintf(path, sizeof path, "%s/iptv.pid", cfg.dir);
        unlink(path);
    }
    return 0;
}
