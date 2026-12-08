# PII key custody — operator runbook (2026-12-07)

Scope: the transparent field-encryption hooks in `src/agent/pii_crypt.c`
and `src/agent/db_layer.c`. The code encrypts and decrypts; **key custody
is an operator responsibility**. This document is the runbook for it.

## Key material

| Variable | Meaning |
|---|---|
| `LUME_PII_COLUMNS` | comma-separated `table.column` pairs that are encrypted at rest |
| `LUME_PII_SECRET` | current key: 32 bytes as 64 hex chars |
| `LUME_PII_KEY_ID` | current key id, default `1` |
| `LUME_PII_SECRET_PREV` | previous key, used for decryption only during rotation |
| `LUME_PII_KEY_ID_PREV` | id of the previous key (the id written into old tokens) |

Tokens have the shape `lume1.<key-id>.<base64url(nonce‖ciphertext‖tag)>`.
AAD binds a value to its `table:column`, so a ciphertext cannot be moved
to another column. `pii_crypt.c` accepts one previous key; older keys must
be re-written before a second rotation.

Keys live in `.env` / the host secrets manager, never in Git, and never in
a committed fixture. `.env.example` documents the variable names only.

## Backup

Before enabling `LUME_PII_COLUMNS` on a new deployment, back up the
current key together with a database snapshot: a key lost without a
snapshot is harmless, but a snapshot kept without its key is unrecoverable
ciphertext. Store the key in the secret manager's versioned history (or an
encrypted offline copy) and record which `LUME_PII_KEY_ID` it belongs to.
Record the backup location in the operational log without ever recording
the key value itself.

## Rotation

1. Create a new 32-byte key and a fresh, unused key id (e.g. `2`). Keep the
   retired key and its id in the secret manager.
2. Deploy with the new `LUME_PII_SECRET` / `LUME_PII_KEY_ID` and the old key
   in `LUME_PII_SECRET_PREV` / `LUME_PII_KEY_ID_PREV`. New writes use the
   new id; reads accept both. Verify with a row written under the old id
   and one written under the new id.
3. Re-encrypt stored rows in the background under the new id (one-shot CLI
   or own migration job). This is the only step that retires old ciphertext;
   do not skip it.
4. Once no row carries the old id, remove `LUME_PII_SECRET_PREV` /
   `LUME_PII_KEY_ID_PREV` from the deployment and keep the retired key in
   backup only.

The rotation invariants are pinned by `tests/test_pii_crypt.c` (tamper,
relocation, rotation, fail-closed) and by `make db-e2e` in
`lume-fastapi-web` against real MariaDB / PostgreSQL.

## Retirement

A retired key is never reused and never deleted from backups while any
database snapshot may still contain tokens with its id. When the retention
window for those snapshots has passed, the key can be destroyed according
to the same policy that governs the snapshots. Until then,
`LUME_PII_SECRET_PREV` is only a decryption input — never a write key.

## Failure modes to expect

- Missing or malformed `LUME_PII_SECRET` → fail-closed; writes are refused
  instead of falling back to cleartext.
- Legacy plaintext rows pass through unchanged; they are not errors and
  must be migrated separately if the policy requires encryption at rest.
- INSERTs into a PII table without a column list or with inline literals
  are refused, because the hook cannot attribute values to columns.

No code change is required for custody; this runbook closes the remaining
P3 key-management item without adding a DSL tool or a key-generation CLI.
