# Changelog

All notable changes to agent-httpd are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/), and versions aim at
[SemVer](https://semver.org/).

Entries start at 0.12.1, when this file appeared; anything earlier lives in
`git log v0.12.1`. The `Release` workflow asserts that the newest heading here
matches the tag being published, so a tag cut without an entry fails instead of
shipping a version nobody can look up.

## [Unreleased]

### Fixed

- **`/evidence` 只读普通文件，符号链接与目录不再可读。** 记录读取原来用
  `fopen()`，它会跟随符号链接：能写证据目录的流水线只要放一个
  `<run_id>.json -> /etc/passwd`，这个"审计端点不是文件服务器"的承诺就被绕过了，
  把 worker 有权限读到的任意文件按 `application/json` 送出去；名字是
  `x.json` 的**目录**也照样回 200 + 空正文。现在 `open()` 带 `O_NOFOLLOW`
  （平台有才带），并对同一个 fd 做 `fstat` 要求 `S_ISREG`，大小也从该 fd 取，
  避免 stat/open 竞态。索引侧同样 `lstat`：非普通文件既不列出也不可读，索引与
  单条读取对"什么是证据"口径一致。冒烟新增 3 条（符号链接 404、目录型记录 404、
  索引不列非普通文件），换回旧实现实测分别是 200 / 200 / 列出，能抓住。

- **两个运维端点的响应带 `Cache-Control: no-store`。** 审计链是快照不是文档：
  前面挂一层共享缓存，昨天的记录就会当今天的返回，而 200 + 成功形状的正文不会让
  缓存有任何理由跳过。`/evidence`（索引与单条，所有分支）与 `/metrics` 都标上。
  冒烟新增 3 条断言。

### Fixed

- **过 128 条时保留的是最新的 128 条，不再是目录碰巧先返回的 128 条。**
  旧实现先按 readdir 顺序填满表、再排序，于是"选谁"也依赖目录顺序：APFS / ext4
  这种哈希目录下，审计链会丢掉最新的 run、留着最旧的。现在边读边按名字降序插入
  （`run-YYYYMMDD-HHMMSS` 前缀让名字序等于时间序），满表时只有比表内最小名更新
  的记录才挤掉它，仍是 O(N×128) 的定长表。冒烟新增 4 条断言：200 条记录必须
  `truncated:true` + 128 条 + 首条 `run-2026-199` + 末条 `run-2026-072`；
  换回旧选择逻辑实测首条变成 `run-2026-198`、末条 `run-2026-000`，即新断言
  确实能抓住这个缺陷。

### Added

- **`/evidence` read-only audit endpoint** (Verified Execution). Surfaces the
  lume-verified-exec execution-evidence chain over HTTP:
  `GET /evidence` lists records (newest first), `GET /evidence/<run_id>` serves
  the full JSON record. The directory is opt-in via `LUME_EVIDENCE_DIR`; unset
  answers `configured:false` so the server never hard-depends on a mounted demo
  tree. GET/HEAD only (writer methods 405), behind the same rate-limit/auth
  gates as `/metrics`. `run_id` is validated as a single safe filename
  component (`[A-Za-z0-9._-]`, no `..`, no `/`) — an audit endpoint, not a file
  server, so there is no path traversal and no subdirectory recursion.
  Index entries advertise the `run_id` without the `.json` suffix, so an entry
  pasted straight back into `GET /evidence/<run_id>` resolves; the names go
  through the JSON escaper, and an over-long path is refused instead of
  silently truncated. The index echoes the mount's leaf name as `dir_name`
  rather than the absolute path: the server's directory layout is not the
  client's business, and the leaf is enough to tell two mounts apart. A listing
  that hits the 128-record cap now says `"truncated":true` instead of looking
  like a complete audit trail.

## [0.13.2] - 2026-12-18

### Fixed

- **发版不再可能给同一个 tag 留下两个 Release 对象。** 矩阵腿各自
  `gh release create ... || true`，同时通过守卫时 GitHub 两个都接受（lume-core
  v0.16.8 就多出一个空 Release）。创建移到独立 `release-init` job（仅 tag、
  `contents: write`），腿只上传；`build` 改 `needs: [verify, release-init]` 并显式
  `if`，PR 上仍会跑。`finalize` 增加只读断言：该 tag 的 Release 必须恰好一个。

### Changed

- **GitHub Release 页面的正文改成 `CHANGELOG.md` 里对应那一节。** 与 lume-core /
  lume 同一处改动：`--generate-notes` 只列 commit，而本仓的更新说明全写在
  CHANGELOG.md 里，Release 页面只剩一行 `Full Changelog`。新增
  `scripts/release-notes.py`（按 tag 抽小节，查不到就输出空并回退到
  `--generate-notes`；`--prev` 给出 compare 链接的基准版本），`release.yml` 改用
  `--notes-file`，`make check` 顺带断言最新版本标题能抽出非空正文。

### Added

- **`make privacy-audit` — the history scan, with the five excused blobs
  written down.** See the Fixed entry below for why the file exists and what it
  excuses. The target is not part of `check` or `test`: it walks all 887 objects
  in the database and answers a question about published history, not about the
  tree someone is about to commit. Run it before a release or after a scrub.

- **`make check` — the fast leg — and CI now actually runs the lint pass.**
  `make lint` landed in 0.13.1 but no workflow invoked it, so the stricter
  flags were only enforced on machines where someone remembered to type it.
  macOS and Ubuntu smoke now run `make check` (lint under Apple clang and
  under the runner's GCC respectively, since glibc's headers warn where
  Apple clang stays silent), and `check` is the same entry point name
  `lume` and `lume-core` already expose: source-only changes run `check`,
  the full `test` stays the thing that starts a real server.

  While adding the steps, the workflow header was also wrong: it announced
  "Six jobs" and then described five, omitting `ubuntu-fuzz` (libFuzzer over
  the parser, the ASan+LSan suite, and the `LD_PRELOAD` body-OOM regression).
  The missing paragraph is now there, and the permissions note says six.

### Changed

- **`TODO.md` 写明了勾选约定，并新增 `make todo`。** `[x]` 表示已关闭（落地或明确
  不做，推理保留），未勾选才表示本仓待办；这个文件 37 条全关闭已有一段时间，但
  约定只存在于每个条目的正文里。现在顶部有一行说明，`make todo` 打印未勾选队列
  （当前为空）。

### Fixed

- **The privacy guard was a year-stale copy, so this repo's gate was weaker
  than the sibling repos'.** `scripts/check-repo-privacy.py` is carried by
  `lume`, `lume-core` and `agent-httpd`; the two siblings had moved on to the
  `--all --baseline` form (blob-id baseline, five self-test rules) while this
  copy still had the older four-rule version and no way to audit history. The
  pattern set was byte-identical, so HEAD findings did not change — what changed
  is that the audit is possible at all, and that all three files are
  byte-identical again.

  Running the audit for the first time surfaced the expected class of finding:
  five older versions of `deploy/init-mcp-venvs.sh` and
  `deploy/run-local-container.sh` naming a private workspace in a path. Those
  blobs are in public history, so removing them would take a force-push (not
  done, by policy). They are recorded in
  `scripts/privacy-historical-baseline.txt` by full blob id — content-hashed, so
  a *new* leak is a new id and cannot hide behind an entry — and the audit is
  green with "5 recorded historical blob(s) excused" printed on every run.

  The first draft of that baseline file spelled the workspace name out in its
  own explanatory comment, and `make privacycheck` flagged it immediately: the
  guard scans untracked worktree files too. Correct behaviour, and worth
  recording as evidence the self-test is not decorative.

- **The smoke suite no longer reports runner load as a bug.** Instance
  readiness waited 30 x 0.2s (6s), but an instance with an LLM base configured
  spends up to its 10s llm-router sync budget before it opens the listener;
  measured 4.2s on an idle machine, so a loaded CI runner overran the window
  mid-sync. That surfaced as "chat PSE instance up" failing plus the three PSE
  assertions behind it -- four failures, one slow start, zero defects. The
  window is now 20s (still breaks on the first answer).

  Each failed `check` also emits a `::error::` annotation when running under
  Actions, because the job log needs a token to read: a red smoke run used to
  leave "Process completed with exit code 2" and nothing else retrievable.

## [0.13.1] - 2026-12-13

### Changed

- **`-Wshadow` and `-Wstrict-prototypes` are now in `CFLAGS`,** matching the bar
  `lume-core` and the `lume` host tree already hold. Two renames were needed and
  both were worth it: `src/cgi/fastcgi.c` had an inner `size_t n` shadowing the
  URI length, and the `left -= (long)n` two lines below it only read as "bytes
  read" *because* of the shadow — the compiler was the last reader who could
  tell the two `n`s apart. `src/core/framework.c` had a loop variable `c`
  shadowing `agenthttpd_config c`.

  Behaviour is unchanged (the shadowed `n` was the intended one at every use);
  what changed is that the next one cannot slip in. `make lint` is a
  syntax-only pass over all 36 TUs using the same `CFLAGS`, ~1s instead of a
  rebuild. gcc 12 on Linux and clang on macOS are both clean.

### Fixed

- **`pool_reap()` is declared in `src/httpd.h`.** `event.c` calls it on every
  event-loop tick, but the prototype only ever lived in `internal.h`, so the
  public umbrella header was missing a symbol the tree itself calls. Invisible
  until the warning bar moved up: an `-Werror` build then failed with
  implicit-function-declaration.

## [0.13.0] - 2026-12-12

### Added

- **Workers grow on demand**, so one long job can no longer starve the API;
  `WORKER_MAX_REQUESTS` recycles workers between requests, and slow-queue
  depth, wait high-water mark and the 503 count are exposed in metrics.
- **Large file bodies stream from the master loop** instead of occupying a
  worker for the duration of a download.
- **Resumable SSE chat journals**: events persist per chat so a client that
  reconnects continues where it stopped; an explicit cancel stops the stream,
  and a midstream failure reports an error frame rather than a silent
  truncation.
- **MCP path guard**: file paths are confined to the project root
  (case-insensitive component matching) and common credential files plus
  `config.json` are denied — including for direct tool calls, which previously
  bypassed the guard.
- `LUME_SQLITE_ROW_CAP` makes the SQL row cap configurable.

### Fixed

- The CORS allowlist moved into its own translation unit, so single-file tests
  link again (`test-db-smoke` needed `pii_crypt.c` as well).
- The smoke suite tolerates `id:` lines when joining SSE chat deltas; with
  resumable reconnects every event carries one, and flattening them into the
  body broke the demo-engine and UTF-8 checks.
- `WORKER_MAX_REQUESTS` is read before the base workers fork, where it used to
  be read too late to apply.

## [0.12.3] - 2026-11-11

### Added

- **Framework-layer PII field encryption** shared across sqlite, mysql and
  postgres, with the policy loaded on the read path too and INSERTs attributed
  correctly when they mix placeholders and literals.
- CORS and server-header controls, stdio serving, and configurable redirect
  phrases.

### Fixed

- The body tail that was not copied into the `MAX_RESPONSE_SIZE` buffer is now
  streamed instead of dropped.
- DNS is primed in the master before forking, rather than per worker through
  curl.
- Privacy guard: scans staged and worktree files and no longer trips the older
  treecheck by tripping over its own source; CI gained the byte-level HEAD-blob
  check (`make privacycheck`).
- Dropped references to an unpublished sibling repo.

## [0.12.2] - 2026-11-05

### Added

- Per-request `system` field (task soul) injected as `system_extra`.

### Fixed

- **Security**: CGI child processes get an fd/environment whitelist, and
  `X-Forwarded-For` is read at the right offset — the previous parse could be
  shifted by a client-supplied header.
- CI declares least-privilege permissions, pins actions to commit SHAs, and
  gives every job a `timeout-minutes`.

## [0.12.1] - 2026-11-05

### Added

- Per-request model override in chat (the free/paid switch in the demo UI).
- Request bodies beyond the 64 KiB buffer spool to a tempfile instead of
  growing memory.

### Fixed

- **Security**: `session_id_new` draws 16 bytes of OS entropy and fails closed
  when it cannot.
- Body-OOM: `g_body_spool_bytes` moved into `http_parse.c`, which also fixed a
  `test-unit` link failure.
- Login rate-limit branch dereferenced the response with `.` instead of `->`,
  so `retry_after` was written through a bad pointer.
- `tools_api.c` was missing `internal.h`, leaving `request_is_same_origin`
  implicitly declared.
- CI: `test-db-smoke` gained the `tools_register` stub, the ubuntu-db job uses
  the runner's preset MySQL credentials, and the React SSR CGI is warmed before
  the smoke run to stop three flaky failures.