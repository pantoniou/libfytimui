/*
 * fytim_clip.c - read the clipboard of a terminal: kitty OSC 5522 (internal).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fytim_clip.h"

#include <stdlib.h>
#include <string.h>

static const char b64_chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_val(unsigned char c)
{
    if(c >= 'A' && c <= 'Z') return c - 'A';
    if(c >= 'a' && c <= 'z') return c - 'a' + 26;
    if(c >= '0' && c <= '9') return c - '0' + 52;
    if(c == '+') return 62;
    if(c == '/') return 63;
    return -1;
}

void fytim_clip_init(struct fytim_clip *c)
{
    memset(c, 0, sizeof *c);
}

static void clip_reset_(struct fytim_clip *c)
{
    free(c->data);
    memset(c, 0, sizeof *c);
}

void fytim_clip_fini(struct fytim_clip *c)
{
    if(c) clip_reset_(c);
}

void fytim_clip_cancel(struct fytim_clip *c)
{
    if(c) clip_reset_(c);
}

int fytim_clip_begin(struct fytim_clip *c, const char *mime, size_t max,
                     char **out, size_t *out_len)
{
    static const char head[] = "\x1b]5522;type=read;";
    size_t n, i, j, hl = sizeof head - 1;
    char *buf;

    if(!c || !mime || !out || !out_len || !max || c->active) return -1;
    n = strlen(mime);
    if(!n || n > FYTIM_CLIP_MIME_MAX) return -1;
    buf = malloc(hl + (n + 2) / 3 * 4 + 3);
    if(!buf) return -2;
    memcpy(buf, head, hl);
    j = hl;
    for(i = 0; i < n; i += 3){
        unsigned v = (unsigned char)mime[i] << 16;

        if(i + 1 < n) v |= (unsigned char)mime[i + 1] << 8;
        if(i + 2 < n) v |= (unsigned char)mime[i + 2];
        buf[j++] = b64_chars[(v >> 18) & 63];
        buf[j++] = b64_chars[(v >> 12) & 63];
        buf[j++] = i + 1 < n ? b64_chars[(v >> 6) & 63] : '=';
        buf[j++] = i + 2 < n ? b64_chars[v & 63] : '=';
    }
    buf[j++] = 0x1b;
    buf[j++] = '\\';
    clip_reset_(c);
    memcpy(c->want, mime, n);
    c->max = max;
    c->active = true;
    *out = buf;
    *out_len = j;
    return 0;
}

/* Decode a whole base64 string into @dst (@cap bytes); its length, or -1. */
static int b64_whole_(const char *s, size_t n, char *dst, size_t cap)
{
    size_t i, o = 0;
    int q[4], k, pad;

    if(n % 4) return -1;
    for(i = 0; i < n; i += 4){
        pad = 0;
        for(k = 0; k < 4; k++){
            if(s[i + k] == '='){
                if(i + 4 != n || k < 2) return -1;
                pad++;
                q[k] = 0;
            } else if(pad || (q[k] = b64_val((unsigned char)s[i + k])) < 0){
                return -1;
            }
        }
        if(o + 3 > cap) return -1;
        dst[o++] = (char)((q[0] << 2) | (q[1] >> 4));
        if(pad < 2) dst[o++] = (char)((q[1] << 4) | (q[2] >> 2));
        if(pad < 1) dst[o++] = (char)((q[2] << 6) | q[3]);
    }
    return (int)o;
}

static bool push_(struct fytim_clip *c, const uint8_t *b, size_t n,
                  enum fytim_clip_status *st)
{
    if(n > c->max - c->len){
        *st = FYTIM_CLIP_TOO_BIG;
        return false;
    }
    if(c->len + n > c->cap){
        size_t ncap = c->cap ? c->cap : 4096;
        uint8_t *nb;

        while(ncap < c->len + n) ncap *= 2;
        nb = realloc(c->data, ncap);
        if(!nb){
            *st = FYTIM_CLIP_FAILED;
            return false;
        }
        c->data = nb;
        c->cap = ncap;
    }
    memcpy(c->data + c->len, b, n);
    c->len += n;
    return true;
}

/* Fold @n base64 characters of data into the buffer. */
static enum fytim_clip_status data_(struct fytim_clip *c, const char *s,
                                    size_t n)
{
    enum fytim_clip_status st = FYTIM_CLIP_FAILED;
    size_t i;

    for(i = 0; i < n; i++){
        c->carry[c->ncarry++] = s[i];
        if(c->padded) return FYTIM_CLIP_FAILED;
        if(c->ncarry == 4){
            char o[3];
            int w = b64_whole_(c->carry, 4, o, sizeof o);

            if(w < 0) return FYTIM_CLIP_FAILED;
            if(w < 3) c->padded = true;
            c->ncarry = 0;
            if(!push_(c, (const uint8_t *)o, (size_t)w, &st)) return st;
        }
    }
    return FYTIM_CLIP_PENDING;
}

static enum fytim_clip_status finish_(struct fytim_clip *c,
                                      enum fytim_clip_status st)
{
    if(st == FYTIM_CLIP_OK && !c->len) st = FYTIM_CLIP_EMPTY;
    c->active = false;
    c->status = st;
    if(st != FYTIM_CLIP_OK){
        free(c->data);
        c->data = NULL;
        c->len = c->cap = 0;
    }
    return st;
}

enum fytim_clip_status fytim_clip_feed(struct fytim_clip *c, const char *p,
                                       size_t len)
{
    const char *semi, *meta_end, *m, *e, *data;
    char status[16] = "", mime[FYTIM_CLIP_MIME_MAX + 1];
    bool is_read = false, has_mime = false;
    size_t data_len, klen;
    int w;

    if(!c || !c->active || !p) return FYTIM_CLIP_PENDING;
    semi = memchr(p, ';', len);
    meta_end = semi ? semi : p + len;
    data = semi ? semi + 1 : p + len;
    data_len = (size_t)(p + len - data);

    for(m = p; m <= meta_end; m = e + 1){
        const char *v;

        e = memchr(m, ':', (size_t)(meta_end - m));
        if(!e) e = meta_end;
        v = memchr(m, '=', (size_t)(e - m));
        if(v){
            klen = (size_t)(v - m);
            v++;
            if(klen == 4 && !memcmp(m, "type", 4))
                is_read = (size_t)(e - v) == 4 && !memcmp(v, "read", 4);
            else if(klen == 6 && !memcmp(m, "status", 6)){
                if((size_t)(e - v) >= sizeof status) return finish_(c, FYTIM_CLIP_FAILED);
                memcpy(status, v, (size_t)(e - v));
                status[e - v] = 0;
            } else if(klen == 4 && !memcmp(m, "mime", 4)){
                w = b64_whole_(v, (size_t)(e - v), mime, FYTIM_CLIP_MIME_MAX);
                if(w < 0) return finish_(c, FYTIM_CLIP_FAILED);
                mime[w] = 0;
                has_mime = true;
            }
        }
        if(e == meta_end) break;
    }
    if(!is_read) return FYTIM_CLIP_PENDING;       /* not an answer to a read */

    if(!strcmp(status, "OK")) return FYTIM_CLIP_PENDING;
    if(!strcmp(status, "DATA")){
        if(has_mime){
            if(c->ncarry) return finish_(c, FYTIM_CLIP_FAILED);
            c->take = !strcmp(mime, c->want);
            c->padded = false;
        }
        if(!c->take) return FYTIM_CLIP_PENDING;
        c->got = true;
        w = (int)data_(c, data, data_len);
        return w == FYTIM_CLIP_PENDING ? FYTIM_CLIP_PENDING :
               finish_(c, (enum fytim_clip_status)w);
    }
    if(!strcmp(status, "DONE")){
        if(c->ncarry) return finish_(c, FYTIM_CLIP_FAILED);
        return finish_(c, c->got ? FYTIM_CLIP_OK : FYTIM_CLIP_EMPTY);
    }
    if(!strcmp(status, "EPERM")) return finish_(c, FYTIM_CLIP_DENIED);
    if(!strcmp(status, "ENOSYS")) return finish_(c, FYTIM_CLIP_UNSUPPORTED);
    return finish_(c, FYTIM_CLIP_FAILED);
}

uint8_t *fytim_clip_take(struct fytim_clip *c, size_t *len)
{
    uint8_t *d;

    if(!c || c->status != FYTIM_CLIP_OK || !c->data) return NULL;
    d = c->data;
    if(len) *len = c->len;
    c->data = NULL;
    clip_reset_(c);
    return d;
}
