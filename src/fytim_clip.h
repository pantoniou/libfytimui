/*
 * fytim_clip.h - read the clipboard of a terminal: kitty OSC 5522 (internal).
 *
 * The request is one OSC string. The terminal answers with a sequence of OSC
 * strings: a status, the data of each type in base64 chunks, and an end. This
 * file builds the request and folds the answer into one buffer. It reads and
 * writes no terminal: the caller sends the request and feeds each payload.
 *
 * The answer is input from a terminal, and a program on the other end of a
 * remote shell can send it: the data is bounded by the limit of the request,
 * and a string that does not follow the protocol ends the transfer.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef FYTIM_CLIP_H
#define FYTIM_CLIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The longest type name taken, and the same for the one asked for. */
#define FYTIM_CLIP_MIME_MAX 127

enum fytim_clip_status {
    FYTIM_CLIP_PENDING = 0,  /* the answer goes on */
    FYTIM_CLIP_OK,           /* the data of the type is held */
    FYTIM_CLIP_DENIED,       /* the terminal, or the user, refused (EPERM) */
    FYTIM_CLIP_UNSUPPORTED,  /* the terminal has no such protocol (ENOSYS) */
    FYTIM_CLIP_TOO_BIG,      /* more than the limit of the request */
    FYTIM_CLIP_EMPTY,        /* the answer ended with no data of the type */
    FYTIM_CLIP_FAILED        /* any other error, or a broken answer */
};

struct fytim_clip {
    bool   active;                       /* a request is outstanding */
    char   want[FYTIM_CLIP_MIME_MAX + 1];
    size_t max;                          /* the most data bytes kept */
    bool   take;                         /* the current DATA is of @want */
    uint8_t *data;                       /* the bytes so far, malloc'd */
    size_t len, cap;
    char   carry[4];                     /* base64 characters not yet a quad */
    size_t ncarry;
    bool   padded;                       /* the last quad ended the data */
    bool   got;                          /* some DATA of @want came */
    enum fytim_clip_status status;
};

void fytim_clip_init(struct fytim_clip *c);
void fytim_clip_fini(struct fytim_clip *c);

/*
 * Start a read of @mime of at most @max bytes. On success @c is active, and
 * *out is a malloc'd string, *out_len bytes long, for the terminal. Returns 0,
 * -1 for a bad argument or a request already outstanding, -2 for no memory.
 */
int fytim_clip_begin(struct fytim_clip *c, const char *mime, size_t max,
                     char **out, size_t *out_len);

/* Drop the request and what it holds. The late answer is then ignored. */
void fytim_clip_cancel(struct fytim_clip *c);

/*
 * Take the payload of one OSC 5522 string, the text after "5522;". A string
 * while no request is outstanding is ignored. Returns the status: PENDING
 * while the answer goes on, else the request ended and is no longer active.
 */
enum fytim_clip_status fytim_clip_feed(struct fytim_clip *c, const char *p,
                                       size_t len);

/* Give up the data of an OK answer: malloc'd, *len bytes. Resets @c. */
uint8_t *fytim_clip_take(struct fytim_clip *c, size_t *len);

#endif /* FYTIM_CLIP_H */
