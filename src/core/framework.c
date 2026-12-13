/* Framework layer: the public embedding API declared in src/agenthttpd.h.
 *
 * Three pieces live here:
 *   1. The custom-route table + dispatch hook (called from process_request
 *      before the built-in CGI/static gate).
 *   2. The exec-tool wrapper (fork + /bin/sh + JSON over pipes), following
 *      the same child-reaping discipline as tools.c's fetch tool.
 *   3. agenthttpd_run(): the full startup sequence that used to live in
 *      main.c — config defaults, signal installation, registry/agent
 *      initialization, socket creation, worker pool or fork-per-connection
 *      accept loop. main.c now just parses argv into an agenthttpd_config
 *      and calls this.
 */

#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>
#include <netdb.h>   /* getaddrinfo / freeaddrinfo: weak warmup fallback */
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "internal.h"
#include "agenthttpd.h"
#include "agent.h"
#include "llm.h"
#include "mcp.h"
#include "metrics.h"
#include "minijson.h"
#include "router.h"
#include "stdio_serve.h"

/* lume 的 TLS 预热钩子(可选)。弱定义在文件末尾, 与 lume 一起链接时由
 * lang/builtins_http.c 的强定义覆盖。这里前置声明, 否则 -Wimplicit-
 * function-declaration 会报错(C99 起不允许隐式声明)。 */
int lume_http_warmup(void);
#include "session.h"
#include "skills.h"
#include "tools.h"

/* ---- configuration globals (moved from main.c; extern in internal.h) ---- */

char g_web_root_real[PATH_MAX];
char g_views_real[PATH_MAX];
char g_cgi_bin_real[PATH_MAX];
int g_server_port = 0;
int g_no_directory_listing = 0;
int g_spa_fallback = 0; /* SPA history-mode fallback (read by static.c) */
int g_vite_upstream_port = 0;
char g_react_sock[MAX_PATH_SIZE];
char g_react_prefix[MAX_PATH_SIZE] = "/react"; /* URL prefix owned by the React relay */
char g_csp[256]; /* config CSP policy; "" = built-in default (http_resp.c) */
char g_allowed_hosts[2048]; /* Host allowlist (CSV); "" = accept any Host */

/* Does `path` fall under the React relay prefix (g_react_prefix)? Matches the
 * prefix exactly, or the prefix followed by '/' or '?' (a query keeps the
 * relay: the FCGI backend splits it). A configurable prefix lets a site own
 * its real root paths ("/") instead of being confined to "/react".
 *
 * Prefix "/" is special-cased: it matches every path (the relay owns the
 * whole URL space; API paths etc. are still served earlier by DSL routes and
 * the static fallthrough order in http.c). */
int is_react_prefix_path(const char *path) {
    const char *pfx = g_react_prefix[0] ? g_react_prefix : "/react";
    size_t n = strlen(pfx);
    if (strcmp(pfx, "/") == 0) return 1; /* matches everything */
    if (strncmp(path, pfx, n) != 0) return 0;
    return path[n] == '\0' || path[n] == '/' || path[n] == '?';
}

/* Paths the React relay must NOT swallow when it owns "/" (or a prefix that
 * would otherwise covering them): the DSL API space, framework built-ins, and
 * docroot static roots are served by lume itself, not the SSR backend. Only
 * consulted when the relay prefix is broader than these segments; with the
 * default "/react" prefix none of them collide anyway. */
int is_react_reserved_path(const char *path) {
    static const char *const prefixed[] = {
        "/api/", "/assets/", "/js/",
    };
    static const char *const exact[] = {
        "/api", "/assets", "/js",
        "/cgi-bin", "/health", "/metrics",
        "/login", "/logout", "/favicon.ico",
    };
    for (size_t i = 0; i < sizeof(prefixed) / sizeof(prefixed[0]); i++) {
        if (strncmp(path, prefixed[i], strlen(prefixed[i])) == 0) return 1;
    }
    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++) {
        size_t n = strlen(exact[i]);
        if (strncmp(path, exact[i], n) == 0 &&
            (path[n] == '\0' || path[n] == '/' || path[n] == '?')) {
            return 1;
        }
    }
    return 0;
}
/* g_log_fp is defined in http.c alongside the log writers. */
char g_log_path[MAX_PATH_SIZE];

/* ---- custom routes ---- */

/* Mirrors lang/lume.h MAX_AL_ROUTES (128). The host lume DSL registers every
 * route {} through this table, so it must not be the smaller half of the
 * pair: a 35-route server.lume died at registration #33 with "failed to
 * register route GET /api/texts/:name" while the VM side happily kept 128. */
#define FRAMEWORK_ROUTES_MAX 256

typedef struct {
    char method[16];
    char path[MAX_PATH_SIZE];
    int (*fn)(HttpRequest *request, HttpResponse *response);
} FrameworkRoute;

static FrameworkRoute g_routes[FRAMEWORK_ROUTES_MAX];
static int g_route_count = 0;
static int g_framework_started = 0; /* registration closes when run() begins */

int agenthttpd_route(const char *method, const char *path,
                     int (*fn)(HttpRequest *request, HttpResponse *response)) {
    if (!method || !path || !fn) return -1;
    if (g_framework_started) return -1;
    if (g_route_count >= FRAMEWORK_ROUTES_MAX) return -1;
    FrameworkRoute *r = &g_routes[g_route_count];
    if (strlen(method) >= sizeof(r->method) ||
        utf8_valid_prefix(path, MAX_PATH_SIZE) != strlen(path)) {
        return -1;
    }
    strcpy(r->method, method);
    strcpy(r->path, path);
    r->fn = fn;
    g_route_count++;
    return 0;
}

/* Route pattern kinds, in dispatch priority order:
 *   0 = literal (exact path match)
 *   1 = dynamic (":name" segments; captured into the request)
 *   2 = prefix ("*" suffix, unchanged)
 * The priority is what keeps a literal route such as /api/me from being
 * shadowed by a dynamic one like /api/:id. */
static int route_kind(const char *pattern) {
    size_t plen = strlen(pattern);
    if (plen && pattern[plen - 1] == '*') return 2;
    if (memchr(pattern, ':', plen)) return 1;
    return 0;
}

/* Exact match, or prefix match when the pattern ends with '*'. The request
 * path may still carry a query string (see the /health check in
 * process_request), so comparison stops at '?'.
 *
 * Dynamic ':name' segments match exactly one path segment (never '/'),
 * are URL-decoded, and are captured into request->path_param_* — literals
 * and captures may be mixed in a single pattern ("/api/stage/:id/quiz").
 * A literal pattern that also equals the path short-circuits before any
 * segment walk; captures are only written for patterns that actually match. */
static int route_path_matches(const char *pattern, const char *path,
                              HttpRequest *request) {
    char clean[MAX_PATH_SIZE];
    const char *q = strchr(path, '?');
    size_t n = q ? (size_t)(q - path) : strlen(path);
    if (n >= sizeof(clean)) return 0;
    memcpy(clean, path, n);
    clean[n] = '\0';
    size_t plen = strlen(pattern);
    if (plen && pattern[plen - 1] == '*') {
        return strncmp(clean, pattern, plen - 1) == 0;
    }
    if (strcmp(clean, pattern) == 0) return 1;
    if (!memchr(pattern, ':', plen)) return 0;

    /* Segment-wise match with capture. */
    const char *pp = pattern, *cp = clean;
    int got = 0;
    for (;;) {
        const char *pe = strchr(pp, '/');
        const char *ce = strchr(cp, '/');
        size_t pl = pe ? (size_t)(pe - pp) : strlen(pp);
        size_t cl = ce ? (size_t)(ce - cp) : strlen(cp);
        if (pl > 1 && pp[0] == ':' && request &&
            request->path_param_count < HTTP_PATH_PARAMS_MAX) {
            size_t nlen = pl - 1;
            if (nlen >= HTTP_PATH_PARAM_NAME_MAX) nlen = HTTP_PATH_PARAM_NAME_MAX - 1;
            memcpy(request->path_param_names[request->path_param_count], pp + 1, nlen);
            request->path_param_names[request->path_param_count][nlen] = '\0';
            char seg[HTTP_PATH_PARAM_VALUE_MAX];
            size_t sl = cl >= sizeof seg - 1 ? sizeof seg - 1 : cl;
            memcpy(seg, cp, sl);
            seg[sl] = '\0';
            char decoded[HTTP_PATH_PARAM_VALUE_MAX];
            url_decode(decoded, seg);
            strncpy(request->path_param_values[request->path_param_count],
                    decoded, HTTP_PATH_PARAM_VALUE_MAX - 1);
            request->path_param_values[request->path_param_count]
                [HTTP_PATH_PARAM_VALUE_MAX - 1] = '\0';
            request->path_param_count++;
            got++;
        } else if (pl == cl && strncmp(pp, cp, pl) == 0) {
            got++;
        } else {
            return 0;
        }
        if (!pe && !ce) return got > 0; /* both ended: matched iff captured */
        if (!pe || !ce) return 0;        /* segment count mismatch */
        pp = pe + 1;
        cp = ce + 1;
    }
}

/* Match-only probe, same priority order as dispatch. Used by built-in
 * endpoints that must yield to an explicit framework route (/health).
 * Captures run against a scratch request so dynamic patterns stay
 * matchable; the caller's path_param arrays are untouched. */
int framework_route_matches(HttpRequest *request) {
    HttpRequest scratch;
    memset(&scratch, 0, sizeof scratch);
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < g_route_count; i++) {
            const FrameworkRoute *r = &g_routes[i];
            if (strcmp(r->method, "*") != 0 &&
                strcmp(r->method, request->method) != 0 &&
                !(strcmp(request->method, "HEAD") == 0 &&
                  strcmp(r->method, "GET") == 0)) {
                continue;
            }
            if (route_kind(r->path) != pass) continue;
            if (route_path_matches(r->path, request->path, &scratch)) return 1;
        }
    }
    return 0;
}

/* Returns 1 when a registered route handled the request (response filled),
 * 0 when nothing matched (or the handler fell through with -1).
 * Three passes in priority order: literal, then dynamic, then prefix. */
int framework_route_dispatch(HttpRequest *request, HttpResponse *response) {
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < g_route_count; i++) {
            const FrameworkRoute *r = &g_routes[i];
            /* HEAD falls through to GET routes (RFC 9110 9.3.2): the handler
             * runs, build_response drops the body but keeps Content-Length. */
            if (strcmp(r->method, "*") != 0 &&
                strcmp(r->method, request->method) != 0 &&
                !(strcmp(request->method, "HEAD") == 0 &&
                  strcmp(r->method, "GET") == 0)) {
                continue;
            }
            if (route_kind(r->path) != pass) continue;
            request->path_param_count = 0; /* captures are per-try */
            if (!route_path_matches(r->path, request->path, request)) continue;
            return r->fn(request, response) == 0 ? 1 : 0;
        }
    }
    return 0;
}

/* ---- exec tools ---- */

#define TOOL_EXEC_OUT_MAX (256 * 1024)

static void exec_tool_run(void *data, const char *args_json,
                          const char *session_id, sbuf *out) {
    (void)session_id;
    const char *command = (const char *)data;
    int in_pipe[2], out_pipe[2];

    if (pipe(in_pipe) < 0) {
        sb_str(out, "error: pipe failed");
        return;
    }
    if (pipe(out_pipe) < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        sb_str(out, "error: pipe failed");
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        sb_str(out, "error: fork failed");
        return;
    }
    if (pid == 0) {
        /* Child: stdin = args JSON, stdout+stderr = result stream. */
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        /* Same scrub as the MCP / CGI children: third-party tool code must
         * never see the LLM credentials. */
        unsetenv("LLM_API_KEY");
        unsetenv("LLM_API_URL");
        unsetenv("LLM_MODEL");
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }

    /* Parent: feed the arguments, then drain the result to EOF. */
    close(in_pipe[0]);
    close(out_pipe[1]);
    size_t args_len = args_json ? strlen(args_json) : 0;
    size_t sent = 0;
    while (sent < args_len) {
        ssize_t w = write(in_pipe[1], args_json + sent, args_len - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            break; /* EPIPE: the tool exited without reading stdin — fine */
        }
        sent += (size_t)w;
    }
    close(in_pipe[1]);

    char *buf = NULL;
    size_t blen = 0;
    char chunk[4096];
    int truncated = 0;
    for (;;) {
        ssize_t r = read(out_pipe[0], chunk, sizeof chunk);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        if (blen + (size_t)r > TOOL_EXEC_OUT_MAX) {
            size_t take = TOOL_EXEC_OUT_MAX - blen;
            char *nb = realloc(buf, blen + take + 1);
            if (!nb) { truncated = 1; break; }
            buf = nb;
            memcpy(buf + blen, chunk, take);
            blen += take;
            truncated = 1;
            break; /* keep draining below, but stop buffering */
        }
        char *nb = realloc(buf, blen + (size_t)r + 1);
        if (!nb) { truncated = 1; break; }
        buf = nb;
        memcpy(buf + blen, chunk, (size_t)r);
        blen += (size_t)r;
    }
    /* Drain to EOF so the child is never blocked on a full pipe. */
    while (read(out_pipe[0], chunk, sizeof chunk) > 0) {
    }
    close(out_pipe[0]);

    int status = 0;
    pid_t reaped;
    do {
        reaped = waitpid(pid, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    /* SIGCHLD is SIG_IGN process-wide (main.c / agenthttpd_run): the kernel
     * reaps the child as it exits and waitpid() comes back ECHILD with
     * `status` untouched. Only trust the exit code when we actually reaped
     * (same guard as tools.c / agent.c / cgi.c). */
    int code_known = (reaped == pid) && WIFEXITED(status);
    int code = code_known ? WEXITSTATUS(status) : -1;

    if (!buf || blen == 0) {
        if (code == 127) sb_str(out, "error: command not found");
        else if (code_known && code != 0) sb_str(out, "error: exit code ");
        else sb_str(out, "(no output)");
        if (code_known && code != 0 && code != 127) {
            char tail[16];
            snprintf(tail, sizeof tail, "%d", code);
            sb_str(out, tail);
        }
        free(buf);
        return;
    }
    buf[blen] = '\0';
    sb_str(out, buf);
    if (truncated) sb_str(out, "\n[output truncated]");
    if (code_known && code != 0) {
        char tail[64];
        snprintf(tail, sizeof tail, "\n[exit code %d]", code);
        sb_str(out, tail);
    }
    free(buf);
}

int agenthttpd_tool_exec(const char *name, const char *desc,
                         const char *params_json, const char *command) {
    if (!command) return -1;
    return agenthttpd_tool(name, desc, params_json, exec_tool_run,
                           (void *)command);
}

int agenthttpd_tool(const char *name, const char *desc, const char *params_json,
                    ToolFn fn, void *data) {
    if (g_framework_started) return -1;
    return tools_register(name, desc, params_json, fn, data);
}

/* ---- lifecycle ---- */

/* Session retention: prune transcripts older than SESSION_TTL_DAYS
 * (default 30, 0 disables the sweep). Memory (memory.json) is never
 * pruned — it is the long-lived fact store. */
static double session_ttl_days(void) {
    const char *e = getenv("SESSION_TTL_DAYS");
    if (!e || !*e) return 30.0;
    double d = atof(e);
    return d > 0 ? d : 30.0;
}

static void *session_prune_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(24 * 60 * 60);
        session_prune_old(session_ttl_days());
    }
    return NULL;
}

/* Fork-per-connection: accept one connection on `listen_fd` and hand it to a
 * fresh child. The child closes both listeners (and the FastCGI listener) so
 * they are not inherited into the per-connection process, then serves the
 * connection to completion. `listen_fd` is server_fd (IPv4) or server_fd6. */
static void accept_fork_handler(int listen_fd, int server_fd, int server_fd6,
                                int fcgi_fd) {
    struct sockaddr_storage client_addr;
    socklen_t client_len = sizeof(client_addr);
    int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
    if (client_fd < 0) {
        if (errno != EINTR) perror("accept");
        return;
    }
    fflush(stdout); /* don't clone the parent's buffered banner */
    pid_t pid = fork();
    if (pid == 0) {
        close(server_fd);
        if (server_fd6 >= 0) close(server_fd6);
        if (fcgi_fd >= 0) close(fcgi_fd);
        handle_client(client_fd, (const struct sockaddr *)&client_addr, client_len);
        exit(0);
    } else if (pid > 0) {
        close(client_fd);
    } else {
        perror("fork");
        close(client_fd);
    }
}

int agenthttpd_run(const agenthttpd_config *cfg) {
    agenthttpd_config c;
    memset(&c, 0, sizeof(c));
    if (cfg) c = *cfg;
    if (c.port <= 0) c.port = DEFAULT_PORT;
    if (c.workers < 0 || c.workers > FDPASS_MAX_N) c.workers = DEFAULT_WORKERS;
    if (!c.docroot) c.docroot = WEB_ROOT;
    if (!c.cgi_bin) c.cgi_bin = CGI_BIN;
    if (!c.access_log) c.access_log = LOG_FILE;
    if (!c.auth_realm) c.auth_realm = DEFAULT_AUTH_REALM;

    /* stdio transport: claim stdout for the protocol FIRST, before any
     * startup diagnostic below is printed. Everything else (the warmup
     * note, the agent's token-pipe line) then goes to stderr and the frame
     * stream stays clean. */
    if (c.stdio_mode) stdio_claim_stdout();

    g_server_port = c.port;
    g_no_directory_listing = c.no_directory_listing ? 1 : 0;
    g_spa_fallback = c.spa ? 1 : 0;
    g_vite_upstream_port = c.vite_upstream_port;
    if (c.react_socket) {
        strncpy(g_react_sock, c.react_socket, sizeof(g_react_sock) - 1);
    }
    if (c.react_prefix) {
        /* Normalize: strip a trailing slash so "/react/" and "/react" agree
         * (except the bare "/", which must stay as-is). */
        strncpy(g_react_prefix, c.react_prefix, sizeof(g_react_prefix) - 1);
        size_t rp = strlen(g_react_prefix);
        while (rp > 1 && g_react_prefix[rp - 1] == '/') {
            g_react_prefix[--rp] = '\0';
        }
    }
    if (c.csp && c.csp[0]) {
        /* A CR/LF in the policy would split the response header (header
         * injection): refuse the whole value and keep the default policy. */
        if (strpbrk(c.csp, "\r\n") == NULL) {
            set_str(g_csp, sizeof(g_csp), c.csp);
        } else {
            fprintf(stderr, "agenthttpd: csp policy contains CR/LF - ignored\n");
        }
    }
    /* allow timeout overrides from the environment (used by the test-suite) */
    g_request_timeout_seconds = env_int("REQUEST_TIMEOUT_SECONDS", g_request_timeout_seconds);
    g_cgi_timeout_seconds = env_int("CGI_TIMEOUT_SECONDS", g_cgi_timeout_seconds);
    g_cgi_body_tmp_threshold = env_int("CGI_BODY_TMP_THRESHOLD", g_cgi_body_tmp_threshold);
    /* Body spool bytes are not a timeout/rate, so env_int's 86400 ceiling
     * does not apply: parse explicitly, bounded to 1 GiB (int range). */
    {
        const char *bs = getenv("MAX_BODY_SPOOL_BYTES");
        if (bs && *bs) {
            char *end = NULL;
            long v = strtol(bs, &end, 10);
            if (end != bs && v >= 0 && v <= (1L << 30)) {
                g_body_spool_bytes = (int)v;
            }
        }
    }
    {
        const char *bd = getenv("BODY_SPOOL_DIR");
        if (bd && bd[0]) set_str(g_body_tmp_dir, sizeof(g_body_tmp_dir), bd);
    }
    g_rate_limit_rps = c.rate_limit_rps;
    g_rate_limit_rps = env_int("RATE_LIMIT_RPS", g_rate_limit_rps);
    /* Host allowlist: config field wins, else the ALLOWED_HOSTS env (the
     * server binary's knob; the lume bridge can pass server{ allowed_hosts
     * = ... } once wired). Empty = accept any Host (historical default). A
     * malformed entry is ignored at match time, never a startup error. */
    {
        const char *ah = c.allowed_hosts;
        if (!ah || !ah[0]) ah = getenv("ALLOWED_HOSTS");
        if (ah) set_str(g_allowed_hosts, sizeof(g_allowed_hosts), ah);
    }
    /* Trusted reverse-proxy subnets for X-Forwarded-For-aware rate limiting.
     * Must be set before the worker pool forks (rate_limit_init + workers
     * inherit the parsed table). Unset = trust nobody. */
    {
        const char *tp = getenv("RATE_LIMIT_TRUSTED_PROXIES");
        if (tp) rate_limit_set_trusted_proxies(tp);
    }
    snprintf(g_log_path, sizeof(g_log_path), "%s", c.access_log);

    if (c.htpasswd) {
        strncpy(g_auth_file, c.htpasswd, sizeof(g_auth_file) - 1);
        if (load_htpasswd(g_auth_file) < 0) {
            return 1;
        }
    }
    /* Auth is on (htpasswd, or session cookies via AUTH_SESSION_FILE) but the
     * per-IP request limiter is disabled: password guessing on /login is then
     * slowed only by the per-(user,ip) login limiter, and Basic-auth traffic
     * is not volume-throttled at all. The operator should set a non-zero
     * -l / RATE_LIMIT_RPS; the README documents this as the recommended
     * default. */
    if (g_rate_limit_rps <= 0 &&
        (c.htpasswd || (getenv("AUTH_SESSION_FILE") != NULL))) {
        fprintf(stderr,
                "agenthttpd: warning: auth is enabled but rate limiting is off "
                "(-l 0 / RATE_LIMIT_RPS unset); password guesses on /login are "
                "throttled only by the per-(user,ip) login limiter\n");
    }
    strncpy(g_auth_realm, c.auth_realm, sizeof(g_auth_realm) - 1);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    if (!realpath(c.docroot, g_web_root_real)) {
        strncpy(g_web_root_real, c.docroot, sizeof(g_web_root_real) - 1);
    }
    /* Optional pages root under the document root ("views"): page URLs are
     * served from here first, then the document root picks up whatever they
     * lack (shared bundles etc.). It is a docroot subdirectory, so an
     * absolute-ish "hub" just means <docroot>/hub. Empty = feature off. */
    g_views_real[0] = '\0';
    if (c.views && c.views[0]) {
        char views_full[MAX_PATH_SIZE];
        if (c.views[0] == '/') {
            snprintf(views_full, sizeof(views_full), "%s", c.views);
        } else {
            snprintf(views_full, sizeof(views_full), "%s/%s",
                     g_web_root_real, c.views);
        }
        if (!realpath(views_full, g_views_real)) {
            strncpy(g_views_real, views_full, sizeof(g_views_real) - 1);
        }
    }
    if (!realpath(c.cgi_bin, g_cgi_bin_real)) {
        strncpy(g_cgi_bin_real, c.cgi_bin, sizeof(g_cgi_bin_real) - 1);
    }

    g_log_fp = fopen(g_log_path, "a");
    if (!g_log_fp) {
        /* 常见原因是日志目录不存在(默认 ./logs/):mkdir -p 建中间目录
         * 后重试一次,避免每次启动都打 warning 且丢访问日志。 */
        char tmp[1024];
        if (strlen(g_log_path) < sizeof tmp) {
            strcpy(tmp, g_log_path);
            /* p, not c: the enclosing scope already has `agenthttpd_config c`, and
             * -Wshadow is on tree-wide. */
            for (char *p = tmp + 1; *p; p++) {
                if (*p == '/') {
                    *p = '\0';
                    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) break;
                    *p = '/';
                }
            }
        }
        g_log_fp = fopen(g_log_path, "a");
    }
    if (!g_log_fp) {
        fprintf(stderr, "warning: cannot open access log %s (continuing without logging)\n",
                g_log_path);
    } else {
        /* Access log holds client IPs + full URLs; keep it private. */
        (void)fchmod(fileno(g_log_fp), 0600);
    }

    /* Rate limiter shared memory must exist before any worker is forked. */
    rate_limit_init();
    login_limiter_init();
    /* Metrics table likewise: master + workers share one mmap. */
    metrics_init();
    /* Agent chat token semaphore likewise: created here so every worker /
     * forked handler inherits the pipe fds. */
    agent_init();
    /* ---- 预热出站 TLS, 必须早于**第一个线程** ----
     *
     * macOS 的 libobjc 有一道 fork 闸门: 若父进程在 fork 之前已经让别的
     * 线程碰过 Objective-C 运行时, 子进程再碰就会 abort:
     *   "+[NSString initialize] may have been in progress in another thread
     *    when fork() was called ... Crashing instead."
     * 而进程首次解析外部主机名会走到系统解析器/配置链, 正是这条链。
     * 于是"在 worker 里第一次解析外部名字"必崩, 且只在首次出现、
     * 纯 HTTP 控制路径不受影响 —— 极难定位。2026-11-07 A/B: 只预热
     * localhost 仍崩(走 /etc/hosts), 只做一次外部名字解析即全绿,
     * 与是否做 TLS 握手无关。
     *
     * 位置很关键: 必须放在下面 pthread_create(session_prune_thread) 之**前**。
     * 放在 fork 之前但线程之后是不够的 —— 那时 fork 安全性已经破坏了。
     *
     * 弱符号: 本库不依赖 lume 的 lang 实现。独立构建(只编 agent-httpd 可执行
     * 文件)时没有这个符号 —— 用"弱定义 + 非弱声明"的写法, 让链接器在两种
     * 情况下都满意: 定义了弱版本兜底, 若 lume 里提供了强符号则自动覆盖。
     *
     * 只用 `extern ... __attribute__((weak))` 声明是不够的: clang 仍会报
     * "symbol(s) not found"(实测), 因为它对"仅弱声明、无任何定义"不产符号。 */
    {
        /* 有弱定义兜底(见文件末尾), 所以直接调用即可, 不需要判空 ——
         * `if (lume_http_warmup)` 这种函数名当指针用的写法在 C 里是错的。 */
        int wr = lume_http_warmup();
        if (wr != 0 && wr != 1) {
            fprintf(stderr, "warning: TLS warmup failed (https egress may "
                            "break under prefork on macOS)\n");
        }
    }

    /* Startup hygiene: drop session transcripts older than 30 days, then
     * keep doing it daily for the lifetime of the process. */
    session_prune_old(session_ttl_days());
    pthread_t prune_tid;
    if (pthread_create(&prune_tid, NULL, session_prune_thread, NULL) == 0) {
        pthread_detach(prune_tid);
    }
    /* Optional llm-router catalog sync (no-op when LLM_API_URL is not a
     * router), then the tool registry + skill index + MCP servers. All
     * pre-fork, so the live proxies are inherited by workers. */
    router_sync_all();
    skills_init();
    tools_init();
    mcp_init();
    /* Proxy tools for the router's builtin catalog; after the local
     * registry exists so local builtins win name collisions. */
    router_register_tools();

    /* Registration closes here: routes and tools are pre-fork snapshots. */
    g_framework_started = 1;

    /* stdio transport: no listener at all. The parent process drives the
     * host over stdin/stdout, so there is no port to pick, no port to
     * collide with, and no "Connection refused" to survive. Everything above
     * (route/tool registration, the agent loop, the tool registry) is the
     * same code path the HTTP listener uses — only the carrier differs. */
    if (c.stdio_mode) {
        int rc = agenthttpd_stdio_serve();
        if (g_log_fp) fclose(g_log_fp);
        return rc;
    }

    int server_fd = create_server_socket(c.bind_host, c.port);
    if (server_fd < 0) {
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }
    /* IPv6 is best-effort: a host without a usable v6 stack (or a bind_host
     * that is an IPv4 literal) just serves v4. */
    int server_fd6 = create_server_socket6(c.bind_host, c.port);
    if (server_fd6 < 0) {
        fprintf(stderr, "IPv6 listener unavailable: serving IPv4 only\n");
    }
    int fcgi_fd = -1;
    if (c.fcgi_socket) {
        fcgi_fd = create_fastcgi_listener(c.fcgi_socket);
        if (fcgi_fd < 0) {
            close(server_fd);
            if (server_fd6 >= 0) close(server_fd6);
            if (g_log_fp) fclose(g_log_fp);
            return 1;
        }
    }

    if (g_vite_upstream_port > 0) {
        fprintf(stderr,
                "WARNING: dev Vite proxy is ENABLED (upstream 127.0.0.1:%d).\n"
                "It serves raw development sources and framework internals.\n"
                "This mode is for local development only - never expose this\n"
                "instance to a public network while -v is active.\n",
                g_vite_upstream_port);
    }
    printf("AgentHTTPD server started on port %d\n", c.port);
    printf("Listening: IPv4 %s:%d%s\n", c.bind_host ? c.bind_host : "0.0.0.0",
           c.port, server_fd6 >= 0 ? " + IPv6 [::]" : " (IPv6 unavailable)");
    /* Privacy guard: an instance bound to a non-loopback address with no
     * Basic Auth is reachable by any host that can reach the port — /chat,
     * /dsl and the SQL data behind them included. Warn once at startup;
     * localhost-only binds and auth-enabled configs stay silent. */
    {
        const char *bind = c.bind_host ? c.bind_host : "0.0.0.0";
        int loopback = (strcmp(bind, "127.0.0.1") == 0 ||
                        strcmp(bind, "localhost") == 0 ||
                        strcmp(bind, "::1") == 0 ||
                        strcmp(bind, "::") == 0);
        if (!loopback && (!c.htpasswd || !c.htpasswd[0])) {
            fprintf(stderr,
                    "WARNING: listening on %s without Basic Auth "
                    "(htpasswd unset).\n"
                    "Anyone who can reach this port can read /chat, /dsl "
                    "and SQL data, and trigger writes.\n"
                    "For public deploys set htpasswd = env(\"HTPASSWD_FILE\") "
                    "or terminate with nginx Basic Auth.\n", bind);
        }
    }
    printf("Web root: %s\n", g_web_root_real);
    printf("CGI bin: %s\n", g_cgi_bin_real);
    printf("Log file: %s\n", g_log_path);

    /* (TLS warmup 已在上方 agent_init 之后、创建任何线程之前调用 ——
     * 71984e20 曾在此处重复调用 lume_http_warmup(), 既重复拨号 probe,
     * 又落在 session_prune_thread 之后, 违背"必须早于第一个线程"的
     * 前提, 已删除。) */

    int workers = c.workers;
    int pool_mode = 0;
    if (workers > 0 && start_worker_pool(workers, server_fd) < 0) {
        fprintf(stderr, "worker pool failed, falling back to fork-per-connection\n");
        workers = 0;
    } else if (workers > 0) {
        pool_mode = 1;
    }
    if (pool_mode) {
        printf("Model: master event loop + %d slow-path workers\n", workers);
    } else {
        printf("Model: fork-per-connection\n");
    }
    printf("Press Ctrl+C to stop\n\n");

    if (pool_mode) {
        /* Fast requests are served in the master's event loop; CGI / chat /
         * /react-relay / body-carrying requests go to the worker pool. */
        event_loop(server_fd, server_fd6, fcgi_fd);
    } else {
    while (g_server_running) {
        struct timeval tv;
        fd_set rfds;
        int nfds = server_fd + 1;

        if (g_reopen_log) {
            if (g_log_fp) fclose(g_log_fp);
            g_log_fp = fopen(g_log_path, "a");
            g_reopen_log = 0;
        }

        if (g_resync) {
            g_resync = 0;
            /* SIGHUP reload: pull the router catalog again and rebuild the
             * skill index + MCP tool registry. In fork-per-connection mode
             * every child forked afterwards inherits the fresh state. */
            printf("Catalog resync (SIGHUP): router sync + index rebuild...\n");
            fflush(stdout);
            router_sync_all();
            skills_init();
            mcp_init();
            printf("Catalog resync done: %d skill(s), %d tool(s), %d mcp server(s).\n",
                   skills_count(), tools_count(), mcp_server_count());
            if (workers > 0) {
                printf("note: prefork workers keep their startup catalog; "
                       "restart to refresh them\n");
            }
            fflush(stdout);
        }

        FD_ZERO(&rfds);
        FD_SET(server_fd, &rfds);
        if (server_fd6 >= 0) {
            FD_SET(server_fd6, &rfds);
            if (server_fd6 >= nfds) nfds = server_fd6 + 1;
        }
        if (fcgi_fd >= 0) {
            FD_SET(fcgi_fd, &rfds);
            if (fcgi_fd >= nfds) nfds = fcgi_fd + 1;
        }
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        if (select(nfds, &rfds, NULL, NULL, &tv) < 0) {
            if (errno == EINTR) continue;
            perror("select");
            continue;
        }
        /* workers > 0 never reaches this loop: pool_mode dispatches through
         * event_loop() above, which owns the slow-path queue and hands fds to
         * the prefork pool. This select() loop only serves the
         * fork-per-connection model. (Do not reinstate a pool branch here:
         * token_r is O_NONBLOCK, so the blocking pool_claim_slot() contract
         * would have to be honoured via poll() — see worker.c.) */
        if (FD_ISSET(server_fd, &rfds)) {
            accept_fork_handler(server_fd, server_fd, server_fd6, fcgi_fd);
        }
        if (server_fd6 >= 0 && FD_ISSET(server_fd6, &rfds)) {
            accept_fork_handler(server_fd6, server_fd, server_fd6, fcgi_fd);
        }
        if (fcgi_fd >= 0 && FD_ISSET(fcgi_fd, &rfds)) {
            struct sockaddr_un client_sa;
            socklen_t client_len = sizeof(client_sa);
            int client_fd = accept(fcgi_fd, (struct sockaddr *)&client_sa, &client_len);
            if (client_fd < 0) {
                if (errno != EINTR) perror("fcgi accept");
                continue;
            }
            fflush(stdout);
            pid_t pid = fork();
            if (pid == 0) {
                close(fcgi_fd);
                close(server_fd);
                if (server_fd6 >= 0) close(server_fd6);
                fastcgi_handle_connection(client_fd);
                exit(0);
            } else if (pid > 0) {
                close(client_fd);
            } else {
                perror("fcgi fork");
                close(client_fd);
            }
        }
    }
    }

    printf("\nShutting down server...\n");
    pool_shutdown();
    close(server_fd);
    if (server_fd6 >= 0) close(server_fd6);
    if (fcgi_fd >= 0) {
        close(fcgi_fd);
        if (c.fcgi_socket) unlink(c.fcgi_socket);
    }
    if (g_log_fp) fclose(g_log_fp);

    return 0;
}

/* 兜底: 独立构建 agent-httpd 时用它; 与 lume 一起链接时由
 * lang/builtins_http.c 的强定义覆盖。
 *
 * **必须真的做点事**, 不能只 return 1。实测踩过: 独立构建的 agent-httpd
 * (比如给 scanner 配的那个) 里 lume_http_warmup 是空实现, 于是预热没发生,
 * 第一次 TLS 出站在 worker 里触发, 撞上 macOS 的 libobjc fork 闸门:
 *   "+[NSString initialize] may have been in progress in another thread
 *    when fork() was called ... Crashing instead."
 * 表现为 agent 进程直接挂掉, 对端连接被拒。
 *
 * 2026-11-07 一版曾 fork + exec `curl https://example.com --max-time 3`,
 * 想让子进程替父进程完成 TLS 初始化。三个问题: ① 它本身就是一次启动期
 * HTTPS 出站, 与 warmup「不产生 egress」的前提相反; ② 最坏阻塞 3 秒;
 * ③ 初始化发生在 exec 之后的子进程里, 父进程自己从未解析过外部名字 ——
 * 而 host 侧 A/B 证明根因恰恰是**父进程首次解析外部主机名**。
 *
 * 现在与 `lang/builtins_http.c` 的强定义用同一个修复: 在 master 进程里
 * 做一次外部名字解析, 结果立即丢弃。不连接、不 fork、不产生 egress,
 * 也没有 3 秒上限。解析失败(离线)同样算跑过这一轮 —— 预热的目标是
 * 「别在 worker 里首次初始化」, 不是「必须连通」。 */
__attribute__((weak)) int lume_http_warmup(void) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    (void)getaddrinfo("example.com", "443", &hints, &res);
    if (res) freeaddrinfo(res);
    return 0;
}
