/* Native C LLM chat endpoint — POST/GET /react/api/chat.
 *
 * This module is the endpoint shell: route predicate, request parsing
 * ({message, history?}), the offline demo engine and the LLM_*
 * .env
 * configuration (see also AGENT_* tuning in agent.h). The heavy lifting lives in sibling modules:
 *   - src/agent/agent.c  ReAct loop + tool_calls streaming + fork-curl upstream
 *   - src/agent/tools.c  built-in tool registry
 *   - src/http/chatio.c SSE transport primitives
 *   - src/core/minijson.c  sbuf + tolerant JSON reader
 * mirroring the old react-ssr/server/chat.ts contract (which remains the
 * make-dev/HMR implementation):
 *
 *   1. LLM_API_KEY set  -> agent_run() drives the multi-round tool loop.
 *      TLS stays curl's problem: the server itself still links nothing
 *      beyond libc (project rule: no OpenSSL).
 *   2. no key           -> local demo engine pacing a canned reply
 *      word-by-word, so the streaming path works offline with no
 *      credentials. This is a teaching server; the demo must not require
 *      a key.
 *
 * SSE envelope (identical to the node backend's, so the page is unchanged):
 *   data: {"t":"delta","d":"<text>"}\n\n   incremental tokens
 *   data: {"t":"note","d":"<text>"}\n\n    one-off status line (rounds and
 *                                          tool traces ride this)
 *   data: {"t":"error","d":"<text>"}\n\n   fatal, stream ends after this
 *   data: {"t":"done"}\n\n                 terminal marker
 *
 * The handler streams head + body itself and marks response->handled;
 * handle_client only logs (body_length doubles as the bytes-sent counter)
 * and closes — SSE is close-delimited, so no keep-alive. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <dirent.h>

#include "internal.h"
#include "llm.h"
#include "agent.h"
#include "pse.h"
#include "skills.h"
#include "session.h"
#include "sqlite_tool.h"
#include "stdio_serve.h"

#define CHAT_DEFAULT_TIMEOUT 60

/* ------------------------------------------------------------------ */
/* Request body: {message, history?, sessionId?}                       */
/* ------------------------------------------------------------------ */

static int chat_parse_body(const char *body, ChatRequest *cr) {
    memset(cr, 0, sizeof *cr);
    if (!body) return -1;
    const char *p = jws(body);
    if (*p != '{') return -1;
    p++;
    for (;;) {
        p = jws(p);
        if (*p == '}') return 0;
        char key[32];
        if (!jread_string(&p, key, sizeof key)) return -1;
        p = jws(p);
        if (*p != ':') return -1;
        p = jws(p + 1);
        if (strcmp(key, "message") == 0) {
            if (!jread_string(&p, cr->message, sizeof cr->message)) return -1;
        } else if (strcmp(key, "rounds") == 0) {
            /* optional per-request round cap (0/absent = server default) */
            int v = 0;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (v < 1 || v > 64) return -1;
            cr->n_rounds = v;
        } else if (strcmp(key, "tools") == 0) {
            /* optional per-request tool allow-list: only these tools are
             * exposed to the model this turn (schema filtered in agent.c) */
            if (*p != '[') return -1;
            p++;
            cr->n_tools = 0;
            for (;;) {
                p = jws(p);
                if (*p == ']') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                if (*p != '"') return -1;
                if (cr->n_tools >= AGENT_MAX_TOOL_FILTER) return -1;
                if (!jread_string(&p, cr->tools[cr->n_tools],
                                  AGENT_TOOL_NAME_MAX + 1)) return -1;
                cr->n_tools++;
                p = jws(p);
                if (*p == ',') p++;
            }
        } else if (strcmp(key, "history") == 0) {
            if (*p != '[') return -1;
            p++;
            for (;;) {
                p = jws(p);
                if (*p == ']') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }
                if (*p != '{') return -1;
                p++;
                char role[16] = "";
                char content[AGENT_HISTORY_MAX_CHARS + 1] = "";
                int have_role = 0, have_content = 0;
                for (;;) {
                    p = jws(p);
                    if (*p == '}') {
                        p++;
                        break;
                    }
                    char hk[32];
                    if (!jread_string(&p, hk, sizeof hk)) return -1;
                    p = jws(p);
                    if (*p != ':') return -1;
                    p = jws(p + 1);
                    if (strcmp(hk, "role") == 0) {
                        if (!jread_string(&p, role, sizeof role)) return -1;
                        have_role = 1;
                    } else if (strcmp(hk, "content") == 0) {
                        if (!jread_string(&p, content, sizeof content)) return -1;
                        have_content = 1;
                    } else if (jskip_value(&p) != 0) {
                        return -1;
                    }
                    p = jws(p);
                    if (*p == ',') p++;
                }
                if (have_role && have_content &&
                    (strcmp(role, "user") == 0 || strcmp(role, "assistant") == 0)) {
                    /* node parity: keep the LAST AGENT_MAX_HISTORY entries */
                    if (cr->n_history == AGENT_MAX_HISTORY) {
                        memmove(cr->h_role[0], cr->h_role[1],
                                (AGENT_MAX_HISTORY - 1) * sizeof cr->h_role[0]);
                        memmove(cr->h_content[0], cr->h_content[1],
                                (AGENT_MAX_HISTORY - 1) * sizeof cr->h_content[0]);
                        cr->n_history--;
                    }
                    strcpy(cr->h_role[cr->n_history], role);
                    strcpy(cr->h_content[cr->n_history], content);
                    cr->n_history++;
                }
                p = jws(p);
                if (*p == ',') p++;
            }
        } else if (strcmp(key, "streamId") == 0) {
            if (!jread_string(&p, cr->stream_id, sizeof cr->stream_id)) return -1;
            for (const char *q = cr->stream_id; *q; q++) {
                if (!isalnum((unsigned char)*q) && *q != '-' && *q != '_') return -1;
            }
        } else if (strcmp(key, "after") == 0) {
            int v = 0, n = 0;
            while (*p >= '0' && *p <= '9') {
                if (v > 100000000) return -1;
                v = v * 10 + (*p - '0'); p++; n++;
            }
            if (!n) return -1;
            cr->after = v;
        } else if (strcmp(key, "cancel") == 0) {
            /* Explicit stop: {"streamId":"<id>","cancel":true}. No model call,
             * no SSE; the gateway marks the stream so the live writer aborts. */
            if (strncmp(p, "true", 4) == 0) {
                cr->cancel = 1;
                p += 4;
            } else if (strncmp(p, "false", 5) == 0) {
                p += 5;
            } else {
                return -1;
            }
        } else if (strcmp(key, "model") == 0) {
            /* optional per-request model override (capped; validated against
             * LLM_ALLOWED_MODELS at upstream call time in agent_round). */
            if (!jread_string(&p, cr->model, sizeof cr->model)) return -1;
        } else if (strcmp(key, "system") == 0) {
            /* optional per-request system prompt (business task soul). Appended
             * as system_extra downstream so it rides with the default agent
             * prompt; sized AGENT_SYSTEM_MAX to hold any SOUL.md without
             * truncation (souls currently top out ~5.6KB). */
            if (!jread_string(&p, cr->system, sizeof cr->system)) return -1;
        } else if (jskip_value(&p) != 0) {
            return -1;
        }
        p = jws(p);
        if (*p == ',') {
            p++;
        } else if (*p == '}') {
            return 0;
        } else {
            return -1;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Engine 2: local demo (no credentials needed)                        */
/* ------------------------------------------------------------------ */

static void chat_sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* One token = a word run or a whitespace run, so joins stay lossless
 * (node kept whitespace tokens for the same reason). */
static size_t chat_token_len(const char *p) {
    if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        return strspn(p, " \t\n\r");
    return strcspn(p, " \t\n\r");
}

static int starts_with_word(const char *m, const char *w) {
    size_t n = strlen(w);
    if (strncmp(m, w, n) != 0) return 0;
    return !isalpha((unsigned char)m[n]);
}

static int is_question(const char *m, const char *trimmed) {
    size_t n = strlen(trimmed);
    if (n > 0 && trimmed[n - 1] == '?') return 1;
    static const char *const stems[] = {
        "what", "why", "how", "when", "who", "where", "which",
        "can", "could", "does", "do", "is", "are", "tell", NULL,
    };
    for (int i = 0; stems[i]; i++) {
        if (starts_with_word(m, stems[i])) return 1;
    }
    return 0;
}

static void canned_reply(const char *message, char *buf, size_t bufsz) {
    char m[AGENT_MAX_MESSAGE + 1];
    size_t j = 0;
    for (size_t i = 0; message[i] && j < sizeof m - 1; i++) {
        m[j++] = (char)tolower((unsigned char)message[i]);
    }
    m[j] = '\0';

    char trimmed[AGENT_MAX_MESSAGE + 1];
    snprintf(trimmed, sizeof trimmed, "%s", message);
    trim_whitespace(trimmed);

    if (starts_with_word(m, "hi") || starts_with_word(m, "hello") ||
        starts_with_word(m, "hey") || starts_with_word(m, "yo")) {
        snprintf(buf, bufsz, "%s",
            "Hello! This reply is generated locally by agent-httpd's C demo engine — no external "
            "calls. It is streamed token-by-token over SSE straight from the server process, "
            "exactly like a real LLM reply would be. Ask me about the server, or set "
            "LLM_API_KEY to talk to a real model.");
        return;
    }
    if (strstr(m, "agent-httpd") || strstr(m, "server")) {
        snprintf(buf, bufsz, "%s",
            "agent-httpd is a ~3,000-line teaching HTTP server in C: keep-alive, a prefork worker "
            "pool with SCM_RIGHTS fd passing, FastCGI client+server, ETag/304, sendfile with "
            "Range/206, per-IP rate limiting and graceful drain. This chat page now rides the "
            "server's native SSE handler in src/agent/llm.c — the model call is forked curl, the "
            "envelope is written by C.");
        return;
    }
    if (strstr(m, "stream") || strstr(m, "sse")) {
        snprintf(buf, bufsz, "%s",
            "The stream works like this: the browser POSTs to /react/api/chat, the C server "
            "forks curl against the OpenAI-compatible endpoint, re-emits each upstream delta "
            "as a text/event-stream event, and the page reads them with fetch + ReadableStream. "
            "Tokens appear one by one because every delta is flushed the moment it arrives.");
        return;
    }
    if (is_question(m, trimmed)) {
        snprintf(buf, bufsz, "%s",
            "Good question — but I am the offline demo engine, so my answer is canned: I detect "
            "questions, echo a bit of structure, and pace the words to demonstrate streaming. "
            "Try asking about agent-httpd, streaming or SSE — those I know. For real answers, "
            "set LLM_API_KEY and LLM_MODEL.");
        return;
    }
    int words = 0;
    for (const char *w = trimmed; *w; w += chat_token_len(w)) {
        if (*w != ' ' && *w != '\t') words++;
    }
    char echo[96];
    /* Bound the copy so the result always fits: 80 bytes of message plus a
     * 3-byte ellipsis need 84 of the 96 available. The old unbounded %s made
     * GCC warn that the output could be truncated (it can prove 'message' is
     * long), and the unconditional echo[80]='\0' afterwards cut the ellipsis
     * back off anyway — now the marker actually shows. */
    snprintf(echo, sizeof echo, "%.80s%s", message,
             strlen(message) > 80 ? "..." : "");
    snprintf(buf, bufsz,
             "You said: \"%s\" — %d words received. As the demo engine I mostly mirror and pace; "
             "ask about agent-httpd, streaming or SSE, or plug in a real model via LLM_API_KEY.",
             echo, words);
}

static void demo_reply(ChatOut *out, const char *message) {
    sse_event(out, "note",
              "demo engine (set LLM_API_KEY + LLM_MODEL for a real model)");
    if (!out->ok) return;

    char reply[1400];
    canned_reply(message, reply, sizeof reply);

    static int seeded = 0;
    if (!seeded) {
        srand((unsigned)(time(NULL) ^ (getpid() << 8)));
        seeded = 1;
    }

    const char *p = reply;
    while (*p && out->ok) {
        /* Emit 1-2 tokens per tick, drawing the step ONCE so slice size and
         * increment always agree (node had the same single-draw rule). */
        int step = (rand() % 5 < 2) ? 2 : 1;
        const char *start = p;
        for (int k = 0; k < step && *p; k++) {
            p += chat_token_len(p);
        }
        size_t span = (size_t)(p - start);
        char tok[1536];
        if (span >= sizeof tok) span = sizeof tok - 1;
        memcpy(tok, start, span);
        tok[span] = '\0';
        sse_event(out, "delta", tok);
        if (*p) chat_sleep_ms(28);
    }
}

/* ------------------------------------------------------------------ */
/* Configuration + entry points                                        */
/* ------------------------------------------------------------------ */

/* .env loader, same convention as the node side (make dev loads it with
 * --env-file-if-exists). Used for LLM_* / AGENT_* chat config plus the
 * llm-router sync's MCP_FS_ROOT; a variable already present in the
 * environment — even empty — wins, so tests can force the demo engine next
 * to a real .env. */
void llm_env_init(void) {
    static int loaded = 0;
    if (loaded) return;
    loaded = 1;
    FILE *f = fopen(".env", "r");
    if (!f) return;
    char linebuf[512];
    while (fgets(linebuf, sizeof linebuf, f)) {
        char *s = linebuf;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || *s == '\0' || *s == '\n') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *val = eq + 1;
        trim_whitespace(s);
        trim_whitespace(val);
        size_t n = strlen(val);
        if (n >= 2 && ((val[0] == '"' && val[n - 1] == '"') ||
                       (val[0] == '\'' && val[n - 1] == '\''))) {
            val[n - 1] = '\0';
            val++;
        }
        setenv(s, val, 0);
    }
    fclose(f);
}

static const char *llm_env_or(const char *name, const char *dflt) {
    const char *v = getenv(name);
    return (v && *v) ? v : dflt;
}

int llm_is_chat_route(const char *path, const char *method) {
    if (strncmp(path, "/react/api/chat", 16) != 0) return 0;
    if (path[16] != '\0' && path[16] != '?') return 0;
    /* M4: POST-only. A GET (or any other verb) reaches this endpoint via a
     * cross-site <img>/<form>/<link> and is a CSRF vector for a state-changing
     * call; reject it at the route level so it is never dispatched. */
    return strcmp(method, "POST") == 0;
}

int llm_is_pse_route(const char *path, const char *method) {
    if (strncmp(path, "/react/api/pse", 15) != 0) return 0;
    if (path[15] != '\0' && path[15] != '?') return 0;
    /* Same CSRF guard as the chat route: a state-changing LLM call must be
     * POST and same-origin (chat_origin_ok re-checks in the handler). */
    return strcmp(method, "POST") == 0;
}

/* M4: CSRF / cross-origin guard. The chat endpoint triggers an LLM call and
 * may write session memory, so a cross-site browser request is abuse. The
 * framework's same-origin gate (process_request, http_route.c) already runs
 * before this handler for every POST; the check is repeated here
 * (fail-closed) with the same verdict so a future non-POST entry path or a
 * direct library call cannot skip it. `request_is_same_origin` chain:
 * Sec-Fetch-Site -> Origin vs Host -> SameSite=Lax fallback (non-browser
 * clients with neither header stay allowed). */
static int chat_origin_ok(const HttpRequest *request) {
    return request_is_same_origin(request);
}

/* ---- resumable SSE: event log + replay ---------------------------------
 * The browser can lose its socket while the model is still producing. Every
 * event is appended to /tmp/lume-chat-<id>.sse before it is written to the
 * client, so a reconnect can replay events after Last-Event-ID. The id is
 * server-minted (128-bit) and only used as a filename after charset
 * validation in chat_parse_body(). Logs are best-effort: a failure disables
 * resume for that stream but never aborts the answer. */

#define CHAT_RESUME_MAX_MS 300000
#define CHAT_LOG_TTL_S 3600

/* Best-effort sweep of stale replay logs. Active logs are appended on every
 * event, so their mtime stays fresh; a stream that lives longer than the TTL
 * is already beyond LUME_STREAM_TIMEOUT and cannot be resumed anyway. */
static void chat_cleanup_logs(void) {
    DIR *d = opendir("/tmp");
    if (!d) return;
    time_t now = time(NULL);
    struct dirent *e;
    char path[160];
    struct stat st;
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n < 16 || strncmp(e->d_name, "lume-chat-", 10) != 0) continue;
        int is_sse = (strcmp(e->d_name + n - 4, ".sse") == 0);
        int is_cancel = (n >= 18 && strcmp(e->d_name + n - 7, ".cancel") == 0);
        if (!is_sse && !is_cancel) continue;
        snprintf(path, sizeof path, "/tmp/%s", e->d_name);
        if (stat(path, &st) == 0 && st.st_mtime > 0 &&
            now - st.st_mtime > CHAT_LOG_TTL_S) unlink(path);
    }
    closedir(d);
}

static void chat_make_stream_id(char out[40]) {
    unsigned char b[16];
    int got = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, b, sizeof b);
        if (n == (ssize_t)sizeof b) got = 1;
        close(fd);
    }
    if (!got) {
        unsigned long long t = (unsigned long long)time(NULL);
        for (int i = 0; i < (int)sizeof b; i++) {
            b[i] = (unsigned char)((t >> ((i % 8) * 8)) + i * 37 + (unsigned)getpid());
        }
    }
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02x", b[i]);
    snprintf(out, 40, "rt-%s", hex);
}

static int chat_open_log(ChatOut *out, const char *id) {
    if (!id || !id[0]) return -1;
    chat_cleanup_logs();
    snprintf(out->stream_id, sizeof out->stream_id, "%s", id);
    snprintf(out->log_path, sizeof out->log_path, "/tmp/lume-chat-%s.sse", id);
    snprintf(out->cancel_path, sizeof out->cancel_path,
             "/tmp/lume-chat-%s.cancel", id);
    out->log_fd = open(out->log_path,
                       O_CREAT | O_EXCL | O_WRONLY | O_APPEND
#ifdef O_NOFOLLOW
                       | O_NOFOLLOW
#endif
                       , 0600);
    return out->log_fd >= 0 ? 0 : -1;
}

/* Create the explicit-stop marker. O_NOFOLLOW + 0600 keeps another local
 * user from pre-creating a symlink under our random id. */
static int chat_write_cancel(const char *id) {
    if (!id || !id[0]) return -1;
    char path[128];
    snprintf(path, sizeof path, "/tmp/lume-chat-%s.cancel", id);
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC
#ifdef O_NOFOLLOW
                  | O_NOFOLLOW
#endif
                  , 0600);
    if (fd < 0) return -1;
    close(fd);
    return 0;
}

static int chat_cancel_marker(const char *id) {
    if (!id || !id[0]) return 0;
    char path[128];
    snprintf(path, sizeof path, "/tmp/lume-chat-%s.cancel", id);
    return access(path, F_OK) == 0;
}

/* Reply to a replay of a stream the user explicitly stopped. */
static void chat_cancel_reply(int fd, int after) {
    char out[192];
    snprintf(out, sizeof out,
             "id: %d\ndata: {\"t\":\"error\",\"d\":\"stream canceled\"}\n\n"
             "id: %d\ndata: {\"t\":\"done\"}\n\n",
             after + 1, after + 2);
    net_write_all(fd, out, strlen(out));
}

/* Replay an existing log. `after` is the last id the client already has.
 * Blocks until done or timeout; the live writer appends while we tail. */
static void chat_replay(const char *id, int after, int client_fd) {
    if (!id || !id[0]) return;
    if (chat_cancel_marker(id)) {
        chat_cancel_reply(client_fd, after);
        return;
    }
    char path[128];
    snprintf(path, sizeof path, "/tmp/lume-chat-%s.sse", id);
    int rfd;
#ifdef O_NOFOLLOW
    rfd = open(path, O_RDONLY | O_NOFOLLOW);
#else
    rfd = open(path, O_RDONLY);
#endif
    FILE *f = rfd >= 0 ? fdopen(rfd, "r") : NULL;
    if (!f) {
        if (rfd >= 0) close(rfd);
        static const char expired[] =
            "id: 0\ndata: {\"t\":\"error\",\"d\":\"stream expired\"}\n\n"
            "id: 1\ndata: {\"t\":\"done\"}\n\n";
        net_write_all(client_fd, expired, sizeof expired - 1);
        return;
    }
    long deadline = (long)time(NULL) * 1000 + CHAT_RESUME_MAX_MS;
    int cur = -1, include = 0, done = 0;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    for (;;) {
        if (!done && chat_cancel_marker(id)) {
            chat_cancel_reply(client_fd, cur >= 0 ? cur : after);
            done = 1;
            break;
        }
        if ((n = getline(&line, &cap, f)) >= 0) {
            if (strncmp(line, "id: ", 4) == 0) {
                cur = atoi(line + 4);
                include = cur > after;
            }
            if (include && net_write_all(client_fd, line, (size_t)n) != 0) {
                free(line);
                fclose(f);
                return;
            }
            if (strstr(line, "\"t\":\"done\"")) {
                /* getline consumed data line but not the blank separator; a
                 * replay must end on \n\n or EventSource holds the event. */
                if (include) net_write_all(client_fd, "\n", 1);
                done = 1;
                break;
            }
            continue;
        }
        if (done) break;
        clearerr(f);
        if ((long)time(NULL) * 1000 >= deadline) break;
        struct timespec ts = {0, 100 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    free(line);
    fclose(f);
    if (!done) {
        char tail[160];
        snprintf(tail, sizeof tail,
                 "id: %d\ndata: {\"t\":\"error\",\"d\":\"resume timeout\"}\n\n"
                 "id: %d\ndata: {\"t\":\"done\"}\n\n",
                 cur + 1, cur + 2);
        net_write_all(client_fd, tail, strlen(tail));
    }
}

/* Small non-SSE reply used by the explicit-cancel branch. The normal
 * serializer (http_resp.c) frees response->body after sending. */
static void chat_json_reply(HttpResponse *response, int status,
                            const char *status_text, const char *body) {
    response->status_code = status;
    strcpy(response->status_text, status_text);
    strcpy(response->content_type, "application/json");
    response->body = strdup(body ? body : "");
    response->body_length = response->body ? (int)strlen(response->body) : 0;
}

int llm_handle_chat(const HttpRequest *request, HttpResponse *response,
                    int client_fd) {
    /* M4: reject cross-origin / non-POST before any generation or memory
     * write. Return a normal (non-SSE) response so the caller serializes it
     * instead of the streaming path. */
    if (strcmp(request->method, "POST") != 0) {
        response->status_code = 405;
        strcpy(response->status_text, "Method Not Allowed");
        return 0;
    }
    if (!chat_origin_ok(request)) {
        response->status_code = 403;
        strcpy(response->status_text, "Forbidden");
        return 0;
    }

    ChatOut out;
    memset(&out, 0, sizeof out);
    out.fd = client_fd;
    out.ok = 1;
    out.log_fd = -1;

    /* Parse first so an explicit stop can answer with a normal JSON response
     * instead of opening an SSE stream it would never use. */
    ChatRequest *cr = malloc(sizeof *cr);
    int parsed = cr ? chat_parse_body(request->body, cr) : -1;
    if (cr && parsed == 0 && cr->cancel) {
        if (!cr->stream_id[0]) {
            chat_json_reply(response, 400, "Bad Request",
                            "{\"ok\":false,\"error\":\"streamId required\"}");
        } else if (chat_write_cancel(cr->stream_id) != 0) {
            chat_json_reply(response, 500, "Internal Server Error",
                            "{\"ok\":false,\"error\":\"cancel failed\"}");
        } else {
            chat_json_reply(response, 200, "OK", "{\"ok\":true}");
        }
        free(cr);
        return 0;
    }

    /* HTTP response head (status line + headers). The stdio transport has no
     * HTTP envelope at all — the client reads SSE frames off a pipe — so the
     * head is skipped there; writing it would inject a status line into the
     * frame stream. */
    if (!g_stdio_mode) {
        size_t head_len = strlen(CHAT_SSE_HEAD);
        if (net_write_all(client_fd, CHAT_SSE_HEAD, head_len) == 0) {
            out.bytes += (int)head_len;
        } else {
            out.ok = 0;
        }
    }

    if (!cr) {
        sse_event(&out, "error", "out of memory");
    } else if (parsed != 0) {
        sse_event(&out, "error", "request body must be JSON: {message, history?}");
    } else {
        /* Reconnect: replay the logged tail instead of starting a new
         * generation. This is transport resume only; an upstream model
         * break is already recorded as an error event and stays final. */
        if (cr->stream_id[0]) {
            chat_replay(cr->stream_id, cr->after, client_fd);
            free(cr);
            response->status_code = 200;
            strcpy(response->status_text, "OK");
            strcpy(response->content_type, "text/event-stream");
            response->handled = 1;
            return 0;
        }
        char sid[40] = "";
        chat_make_stream_id(sid);
        if (chat_open_log(&out, sid) == 0) {
            sse_event(&out, "meta", sid);
        }
        trim_whitespace(cr->message);
        if (!cr->message[0]) {
            sse_event(&out, "error", "empty message");
        } else {
            /* optional top-level sessionId: turns on Memory (transcript +
             * fact store) for this request */
            const char *sidv = jfind_value(request->body, "sessionId");
            if (sidv && *sidv == '"') {
                if (jread_string(&sidv, cr->session_id,
                                 sizeof cr->session_id)) {
                    /* ids must be server-minted hex tokens; anything else is
                     * path traversal on the sessions dir, fail-closed */
                    if (cr->session_id[0] &&
                        !session_id_valid(cr->session_id)) {
                        sse_event(&out, "error", "sessionId rejected");
                        cr->session_id[0] = '\0';
                    }
                } else {
                    sse_event(&out, "error",
                              "sessionId must be a JSON string");
                }
            }
            llm_env_init();
            const char *key = llm_env_or("LLM_API_KEY", "");
            if (key[0]) {
                Session sess;
                memset(&sess, 0, sizeof sess);
                if (cr->session_id[0]) {
                    session_load(cr->session_id, &sess);
                    /* replay the transcript when the client sent no
                     * explicit history (node restores sessions on refresh) */
                    if (cr->n_history == 0) {
                        for (int i = 0; i < sess.n_msgs &&
                                        cr->n_history < AGENT_MAX_HISTORY; i++) {
                            strcpy(cr->h_role[cr->n_history], sess.msgs[i].role);
                            strcpy(cr->h_content[cr->n_history],
                                   sess.msgs[i].content);
                            cr->n_history++;
                        }
                    }
                }
                /* skills index + session memory ride along as system_extra;
                 * LLM_SYSTEM_EXTRA is an env injection point so deployments can
                 * append per-scenario guidance (schema, data discipline, etc.) */
                sbuf extra = {0};
                const char *idx = skills_index_text();
                if (idx && idx[0]) {
                    sb_str(&extra, idx);
                    sb_str(&extra, "\n\n");
                }
                const char *sys_extra_env = getenv("LLM_SYSTEM_EXTRA");
                if (sys_extra_env && sys_extra_env[0]) {
                    sb_str(&extra, sys_extra_env);
                    sb_str(&extra, "\n\n");
                }
                /* native SQLite: introspected schema + data discipline ride
                 * along whenever SQLITE_DB is configured (cached by mtime) */
                const char *sqlite_extra = sqlite_system_extra();
                if (sqlite_extra && sqlite_extra[0]) {
                    sb_str(&extra, sqlite_extra);
                    sb_str(&extra, "\n\n");
                }
                session_render_extra(&sess, &extra);
                /* per-request system prompt (business task soul injected by the
                 * sidecar from SOULS_DIR). Appended as system_extra so it rides
                 * with the default agent system prompt, matching resolve-studio's
                 * task systemPrompt injection (agent.ts:394). Empty when the
                 * request carried no "system" field. */
                if (cr->system[0]) {
                    sb_str(&extra, "\n\n---\n");
                    sb_str(&extra, cr->system);
                }
                const char *extra_s = extra.p ? extra.p : "";
                out.cap_on = cr->session_id[0] ? 1 : 0;
                /* /react/api/pse always runs the PSE orchestrator; the plain
                 * chat route runs PSE only when PSE_ENABLED=true, else the
                 * single-agent ReAct loop. */
                int is_pse_route = (strncmp(request->path, "/react/api/pse", 15) == 0);
                if (is_pse_route || pse_enabled()) {
                    pse_run(&out, cr, extra_s);
                } else {
                    agent_run(&out, cr, extra_s);
                }
                /* persist transcript so the next request sees this turn; reload first
                 * so facts written mid-run (remember tool) survive the
                 * atomic overwrite */
                if (cr->session_id[0] && out.ok && out.cap.p && out.cap.len) {
                    session_load(cr->session_id, &sess);
                    session_append(&sess, "user", cr->message);
                    session_append(&sess, "assistant", out.cap.p);
                    session_save(&sess);
                }
                free(extra.p);
            } else {
                demo_reply(&out, cr->message);
            }
        }
    }
    free(cr);

    if (out.ok || out.log_fd >= 0) sse_event(&out, "done", NULL);
    if (out.log_fd >= 0) {
        close(out.log_fd);
        out.log_fd = -1;
    }

    /* handle_client's handled path logs status_code + body_length and
     * closes the connection (SSE is close-delimited). */
    response->status_code = 200;
    strcpy(response->status_text, "OK");
    strcpy(response->content_type, "text/event-stream");
    response->body_length = out.bytes;
    response->handled = 1;
    return 0;
}
