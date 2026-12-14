/*
 * test_fytim_clip.c - the answer of a terminal to a read of its clipboard.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "fytim_clip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if(!(cond)) {                                                       \
            ++failures;                                                     \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                   \
    } while(0)

#define S(x) (x), strlen(x)
/* "image/png" and "text/plain" in base64 */
#define PNG_B64 "aW1hZ2UvcG5n"
#define TXT_B64 "dGV4dC9wbGFpbg=="

static enum fytim_clip_status feed(struct fytim_clip *c, const char *s)
{
    return fytim_clip_feed(c, S(s));
}

static void begin(struct fytim_clip *c, size_t max)
{
    char *req;
    size_t n;

    fytim_clip_init(c);
    CHECK(fytim_clip_begin(c, "image/png", max, &req, &n) == 0);
    free(req);
}

static void test_request_bytes(void)
{
    struct fytim_clip c;
    char *req;
    size_t n;

    fytim_clip_init(&c);
    CHECK(fytim_clip_begin(&c, "image/png", 10, &req, &n) == 0);
    CHECK(n == strlen("\x1b]5522;type=read;" PNG_B64 "\x1b\\"));
    CHECK(!memcmp(req, "\x1b]5522;type=read;" PNG_B64 "\x1b\\", n));
    free(req);
    /* one at a time, and no bad argument starts one */
    CHECK(fytim_clip_begin(&c, "image/png", 10, &req, &n) == -1);
    fytim_clip_cancel(&c);
    CHECK(fytim_clip_begin(&c, "", 10, &req, &n) == -1);
    CHECK(fytim_clip_begin(&c, "image/png", 0, &req, &n) == -1);
    fytim_clip_fini(&c);
}

static void test_one_chunk(void)
{
    struct fytim_clip c;
    uint8_t *d;
    size_t n;

    begin(&c, 100);
    CHECK(feed(&c, "type=read:status=OK") == FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DATA:mime=" PNG_B64 ";aGVsbG8=") ==
          FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DONE") == FYTIM_CLIP_OK);
    CHECK(!c.active);
    d = fytim_clip_take(&c, &n);
    CHECK(d && n == 5 && !memcmp(d, "hello", 5));
    free(d);
    fytim_clip_fini(&c);
}

/* A chunk need not end on a quad of base64, and the type may be left out of
 * the later chunks. */
static void test_split_inside_a_quad(void)
{
    struct fytim_clip c;
    uint8_t *d;
    size_t n;

    begin(&c, 100);
    CHECK(feed(&c, "type=read:status=OK") == FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DATA:mime=" PNG_B64 ";aGV") ==
          FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DATA;sbG8=") == FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DONE") == FYTIM_CLIP_OK);
    d = fytim_clip_take(&c, &n);
    CHECK(d && n == 5 && !memcmp(d, "hello", 5));
    free(d);
    fytim_clip_fini(&c);
}

static void test_other_type_is_skipped(void)
{
    struct fytim_clip c;
    uint8_t *d;
    size_t n;

    begin(&c, 100);
    CHECK(feed(&c, "type=read:status=DATA:mime=" TXT_B64 ";dGV4dA==") ==
          FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DATA:mime=" PNG_B64 ";UE5H") ==
          FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DONE") == FYTIM_CLIP_OK);
    d = fytim_clip_take(&c, &n);
    CHECK(d && n == 3 && !memcmp(d, "PNG", 3));
    free(d);
    fytim_clip_fini(&c);
}

static void test_no_data_is_empty(void)
{
    struct fytim_clip c;

    begin(&c, 100);
    CHECK(feed(&c, "type=read:status=DATA:mime=" TXT_B64 ";dGV4dA==") ==
          FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DONE") == FYTIM_CLIP_EMPTY);
    CHECK(fytim_clip_take(&c, NULL) == NULL);
    fytim_clip_fini(&c);
}

static void test_errors(void)
{
    static const struct { const char *s; enum fytim_clip_status st; } t[] = {
        { "type=read:status=EPERM", FYTIM_CLIP_DENIED },
        { "type=read:status=ENOSYS", FYTIM_CLIP_UNSUPPORTED },
        { "type=read:status=EBUSY", FYTIM_CLIP_FAILED },
        { "type=read:status=EIO", FYTIM_CLIP_FAILED },
        { "type=read:status=what", FYTIM_CLIP_FAILED },
    };
    struct fytim_clip c;
    size_t i;

    for(i = 0; i < sizeof t / sizeof t[0]; i++){
        begin(&c, 100);
        CHECK(feed(&c, t[i].s) == t[i].st);
        CHECK(!c.active);
        fytim_clip_fini(&c);
    }
}

static void test_limit(void)
{
    struct fytim_clip c;

    begin(&c, 4);
    CHECK(feed(&c, "type=read:status=DATA:mime=" PNG_B64 ";aGVsbG8=") ==
          FYTIM_CLIP_TOO_BIG);
    CHECK(!c.active);
    CHECK(c.data == NULL);
    fytim_clip_fini(&c);
    /* the limit is in decoded bytes: five fit in five */
    begin(&c, 5);
    CHECK(feed(&c, "type=read:status=DATA:mime=" PNG_B64 ";aGVsbG8=") ==
          FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DONE") == FYTIM_CLIP_OK);
    fytim_clip_fini(&c);
}

static void test_broken_answers(void)
{
    static const char *bad[] = {
        "type=read:status=DATA:mime=" PNG_B64 ";a!GV",        /* not base64 */
        "type=read:status=DATA:mime=" PNG_B64 ";aG==bG8=",   /* data after = */
        "type=read:status=DATA:mime=" PNG_B64 ";aGVsbG8=aGVs", /* after end */
        "type=read:status=DATA:mime=****;aGVs",              /* bad type */
    };
    struct fytim_clip c;
    size_t i;

    for(i = 0; i < sizeof bad / sizeof bad[0]; i++){
        begin(&c, 100);
        CHECK(feed(&c, bad[i]) == FYTIM_CLIP_FAILED);
        CHECK(!c.active);
        fytim_clip_fini(&c);
    }
    /* a cut quad at the end */
    begin(&c, 100);
    CHECK(feed(&c, "type=read:status=DATA:mime=" PNG_B64 ";aGV") ==
          FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "type=read:status=DONE") == FYTIM_CLIP_FAILED);
    fytim_clip_fini(&c);
}

static void test_ignored(void)
{
    struct fytim_clip c;

    /* nothing asked for: nothing is taken, and nothing breaks */
    fytim_clip_init(&c);
    CHECK(feed(&c, "type=read:status=DONE") == FYTIM_CLIP_PENDING);
    CHECK(!c.active);
    /* a string that is not an answer to a read */
    begin(&c, 100);
    CHECK(feed(&c, "type=write:status=DONE") == FYTIM_CLIP_PENDING);
    CHECK(feed(&c, "") == FYTIM_CLIP_PENDING);
    CHECK(c.active);
    /* a cancel drops a late answer */
    fytim_clip_cancel(&c);
    CHECK(feed(&c, "type=read:status=DONE") == FYTIM_CLIP_PENDING);
    fytim_clip_fini(&c);
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    { "request_bytes", test_request_bytes },
    { "one_chunk", test_one_chunk },
    { "split_inside_a_quad", test_split_inside_a_quad },
    { "other_type_is_skipped", test_other_type_is_skipped },
    { "no_data_is_empty", test_no_data_is_empty },
    { "errors", test_errors },
    { "limit", test_limit },
    { "broken_answers", test_broken_answers },
    { "ignored", test_ignored },
};

int main(int argc, char **argv)
{
    size_t i;

    if(argc > 1 && strcmp(argv[1], "--list") == 0){
        for(i = 0; i < sizeof cases / sizeof cases[0]; i++)
            printf("%s\n", cases[i].name);
        return 0;
    }
    for(i = 0; i < sizeof cases / sizeof cases[0]; i++){
        if(argc > 1 && strcmp(argv[1], cases[i].name) != 0) continue;
        printf("== %s\n", cases[i].name);
        cases[i].fn();
    }
    return failures ? 1 : 0;
}
