# TODO

## Publish / release

- [ ] **push the react_prefix implementation to origin/main** (filed
      2026-10-22, blocks lume SSR relay reproducibility). The
      configurable SSR relay prefix — `-P` flag, `react_prefix` config
      field, reserved-path exclusion (`0b43aa6 feat(react): configurable
      relay prefix (-P) + reserved-path exclusion`, plus the follow-up
      `47320af feat(fcgi): forward Accept-Encoding and If-None-Match to
      the relay backend`) — exists only on the local `win-local-chain`
      branch. lume's `lang/bridge.c` already reads `cfg.react_prefix`,
      so any consumer build (history SSR Dockerfile) fails against a
      fresh clone whose submodule is pinned to `195cfaf` (no such
      field). Cherry-pick `0b43aa6` (and `47320af`) to main — or push
      the chain — then the lume repo can commit its submodule gitlink
      and history's SSR image becomes buildable on other machines / CI.
      Remember the P8 sequence rule: push agent-httpd BEFORE the host
      repo commit (a dangling gitlink reds every CI job).

## Verified behavior notes

- [ ] With `react_prefix = "/"`, the relay must hand every non-reserved
      page path (root `/`, deep paths like `/dynasty/:id`, `/search/:q`)
      to the SSR backend while `/api/*`, `/assets/*`, `/js/*`,
      `/cgi-bin`, `/health`, `/metrics`, `/login`, `/logout` stay
      native. Verified on history (2026-10-22): home + `/dynasty/1` +
      `/search/唐` all return 200 through the relay. Keep this behavior
      pinned when the prefix boundary logic changes.
