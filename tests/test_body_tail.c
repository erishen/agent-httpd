/* Regression test for the MAX_RESPONSE_SIZE body tail (commit 1708ce2).
 *
 * build_response() copies at most MAX_RESPONSE_SIZE-1 bytes of a body into
 * the caller's raw buffer. The rest has to be sent by the caller through
 * stream_body_tail(). Before 1708ce2 nobody did, so every dynamic response
 * larger than ~256KB went out with a truthful Content-Length and a
 * truncated body: a JSON endpoint answered 261519 of 507446 bytes and the
 * client's parser failed mid-string, while a 14.5MB download arrived as
 * 256KB. Nothing in the suite covered this path, which is why it shipped.
 *
 * Two contracts are asserted here:
 *   1. build_response() reports body_sent < body_length for an oversized
 *      body (so no caller may assume the buffer holds everything).
 *   2. stream_body_tail() delivers the whole tail, byte-exact, on both a
 *      blocking socket (wait_ms = 0, worker path) and a non-blocking socket
 *      (wait_ms > 0, event-loop path) while the reader drains slowly.
 *
 * The receiver runs on a thread because the socket buffer is far smaller
 * than the body: a writer that sends before anyone reads would block. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>

#include "httpd.h"

/* The two externs http_resp.c pulls in; same stubs as test_resp_headers.c so
 * this TU links without a live server. */
char g_csp[256];
void read_file_into_response(const char *file_path, HttpResponse *response) {
    (void)file_path;
    response->body = NULL;
    response->body_length = 0;
}

#define BIG_BODY (3 * 1024 * 1024) /* ~12x MAX_RESPONSE_SIZE */

static int failures;

static void check(int cond, const char *what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

/* Fill with a position-dependent pattern so a tail sent from the wrong
 * offset, or a chunk repeated twice, cannot pass by luck. */
static char pattern_at(size_t i) { return (char)('a' + (int)(i % 26)); }

typedef struct {
    int fd;
    char *out;
    size_t len;
    size_t got;
} Reader;

static void *reader_main(void *arg) {
    Reader *r = (Reader *)arg;
    while (r->got < r->len) {
        ssize_t n = recv(r->fd, r->out + r->got, r->len - r->got, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break; /* peer closed or errored: short read is reported by caller */
        }
        r->got += (size_t)n;
        /* Small pause so the writer really does hit a full socket buffer and
         * exercises the EAGAIN/poll branch instead of one lucky big send. */
        if ((r->got & 0xFFFF) < 4096) usleep(200);
    }
    return NULL;
}

/* Drive one tail-send on a socketpair with the given blocking mode. */
static void run_tail_case(const char *label, int nonblocking, int wait_ms) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        printf("FAIL: socketpair (%s)\n", label);
        failures++;
        return;
    }
    if (nonblocking) {
        int fl = fcntl(sv[0], F_GETFL, 0);
        fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);
    }

    char *body = malloc(BIG_BODY);
    char *recvd = malloc(BIG_BODY);
    if (!body || !recvd) {
        printf("FAIL: malloc (%s)\n", label);
        failures++;
        free(body);
        free(recvd);
        close(sv[0]);
        close(sv[1]);
        return;
    }
    for (size_t i = 0; i < BIG_BODY; i++) body[i] = pattern_at(i);

    /* The offset build_response() would have left off at: everything the raw
     * buffer could not hold. Start a little before the cap on purpose - the
     * exact split depends on header length, which is not what this test
     * measures. */
    size_t from = MAX_RESPONSE_SIZE - 4096;

    Reader r = {sv[1], recvd, BIG_BODY - from, 0};
    pthread_t th;
    pthread_create(&th, NULL, reader_main, &r);
    size_t sent = stream_body_tail(sv[0], body, BIG_BODY, from, wait_ms);
    pthread_join(th, NULL);
    close(sv[0]);
    close(sv[1]);

    size_t expect = BIG_BODY - from;
    /* The return value is the absolute offset reached (callers assign it
     * straight back to body_sent), so a complete send equals body_length. */
    if (sent != BIG_BODY) {
        printf("FAIL: %s stream_body_tail stopped at %zu of %d\n",
               label, sent, BIG_BODY);
        failures++;
    }
    if (r.got != expect) {
        printf("FAIL: %s reader got %zu of %zu bytes\n", label, r.got, expect);
        failures++;
    } else if (memcmp(recvd, body + from, expect) != 0) {
        printf("FAIL: %s tail bytes differ from the source body\n", label);
        failures++;
    } else {
        printf("ok: %s delivered %zu bytes byte-exact\n", label, expect);
    }

    free(body);
    free(recvd);
}

int main(void) {
    /* 1. The bounded copy must never claim to hold an oversized body. */
    HttpResponse resp;
    memset(&resp, 0, sizeof resp);
    resp.status_code = 200;
    strcpy(resp.status_text, "OK");
    strcpy(resp.content_type, "application/json");
    resp.body = malloc(BIG_BODY);
    if (!resp.body) {
        printf("FAIL: malloc body\n");
        return 1;
    }
    memset(resp.body, 'x', BIG_BODY);
    resp.body_length = BIG_BODY;

    char *raw = calloc(1, MAX_RESPONSE_SIZE);
    if (!raw) {
        printf("FAIL: malloc raw\n");
        free(resp.body);
        return 1;
    }
    int raw_len = 0;
    int body_sent = build_response(&resp, 0, 0, raw, &raw_len);

    check(raw_len <= MAX_RESPONSE_SIZE, "raw_len stays inside MAX_RESPONSE_SIZE");
    check(body_sent < (int)resp.body_length,
          "build_response reports a partial body for an oversized response");
    check(body_sent > 0, "build_response still copies the in-buffer part");
    printf("ok: build_response copied %d of %d body bytes (cap %d)\n",
           body_sent, resp.body_length, MAX_RESPONSE_SIZE);

    free(raw);
    free(resp.body);

    /* 2. The tail path delivers the rest, in both socket modes. */
    run_tail_case("blocking socket (worker path)", 0, 0);
    run_tail_case("non-blocking socket (event loop)", 1, 5000);

    /* 3. Nothing to stream when the offset is already past the end. */
    {
        int sv[2];
        socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
        char small[16] = "0123456789abcde";
        size_t same = stream_body_tail(sv[0], small, 16, 16, 0);
        check(same == 16, "stream_body_tail at end-of-body is a no-op");
        close(sv[0]);
        close(sv[1]);
    }

    if (failures) {
        printf("FAILED: %d assertion(s)\n", failures);
        return 1;
    }
    printf("PASS: large-body tail contracts hold\n");
    return 0;
}
