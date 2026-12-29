# 261223-k4d — Architecture Review Record

**Stage:** post-execution diff review (PR gate) of the D-CRDT-01 correction
**Reviewed base:** SuperGenius `develop` @ `0df2655b0592c7bc738cba99bad7f0aa8f1922de`
**Reviewed head:** `53d8b3401` (`fix/dcrdt01-restart-write-priority`). First reviewed at
`28c9971ef` on 2026-12-23; re-reviewed on 2026-12-29 after two independent reviews. The
three later commits (`f3573b182`, `a25ed9816`, `53d8b3401`) change tests and comments only
— production behaviour is unchanged since `28c9971ef`.
**Reviewed paths:** `src/crdt/impl/crdt_heads.cpp`, `src/crdt/crdt_heads.hpp`,
`test/src/crdt/crdt_heads_test.cpp`, `test/src/crdt/crdt_priority_delta_keys_test.cpp`
(the planning files in this directory carry no executable effect)
**Dates:** 2026-12-23, 2026-12-29

## Verdict

**REVIEW INCOMPLETE as a formal gate — on provenance only.** The technical checks below
found no blocking issue. The architecture-review skill also requires proof that the rules
and skills applied were the centrally approved revision, and that proof is not available
here (see "Provenance"). Execution was authorised directly by the owner (ruling D-CRDT-01,
option 1); clearing the provenance half before merge is the owner's call.

## Traced boundaries

- `CrdtHeads::Write` / `CrdtHeads::GetKey` are the only writers of a persisted head key;
  `CrdtHeads::PrimeCache` is the only reader. The fix keeps writer and reader in one
  module and makes the reader the exact inverse of the writer.
- `CrdtDatastore::CreateDAGNode` consumes the heads cache to set a delta's priority;
  `CrdtDatastore::UpdateCRDTHeads` maintains it at run time. Neither changed.
- `GlobalDB::Init` constructs `CrdtDatastore` (and with it `CrdtHeads`) over the reopened
  RocksDB; no ordering dependency on topic registration.

## Findings

### Correctness of the parse

A head key is `namespaceKey_.ChildString( topic ).ChildString( cid )`. `ChildString`
inserts `/` unless the child is empty or already starts with one, and the `HierarchicalKey`
constructor strips one trailing `/`. A CID string never contains `/`. Shapes traced through
those functions and `PrimeCache`:

| Topic written | Key after the namespace | Read back as topic / cid | vs before |
|---|---|---|---|
| `topic` | `topic/<cid>` | `topic` / `<cid>` | identical (first == last) |
| `gcs/membership/replication` | `gcs/membership/replication/<cid>` | same | was `gcs` / unparsable — head dropped |
| `a//b` | `a//b/<cid>` | `a//b` / `<cid>` | was dropped as `a`; now exact |
| `a/b/<cid-like segment>` | `a/b/<cid-like>/<cid>` | `a/b/<cid-like>` / `<cid>` | only the last separator can read this |
| `topic/` (trailing) | `topic/<cid>` — the constructor strips the trailing `/` | `topic` / `<cid>` | unchanged: collides with `topic` on disk |
| `/topic` (leading) | `topic/<cid>` — the topic's own `/` is the separator | `topic` / `<cid>` | unchanged: differs from the in-session topic |
| `//topic` | `//topic/<cid>` | `/topic` / `<cid>` | unchanged asymmetry |
| empty, or `/` | `/<cid>` | — (`malformed key`) | unchanged: never reloads |

Only the first two rows are exercised by tests (a single-segment and a nested topic); the
rest are traced, not run. The change handles every shape it set out to. The three
non-round-tripping shapes are properties of the persisted key, identical before and after;
no caller in this repository writes them, and none was demonstrated. They are recorded as
residuals, not fixed here.

**Correction (2026-12-29).** The 2026-12-23 version of this table showed `topic/` as
persisting to `topic//<cid>` and reloading exactly. That was wrong — it missed the
constructor's trailing-slash strip — and was caught by the independent review below.

### Consequences of restoring heads

- Priorities after a reopen continue from the persisted height instead of restarting at 1.
  That is the behaviour the `height + 1` design already has for single-segment topics.
- A store written by older code may hold several heads for one multi-segment topic: each
  headless reopen added one (height 1) and never replaced the previous (height N). They all
  reload now, and the next write links every live head as a parent — the existing rule for
  concurrent heads.
- **Not repaired by this fix, and worth a release note.** Writes that were dropped while
  heads were being lost stay dropped. Bug-window nodes carry no parent link, so the DAG
  stays forked until a later write merges the branches, and peers pulling from an upgraded
  node see both branches until then.

### What the change does not touch

Persisted layout, priority or conflict-resolution policy, tombstones, deduplication, the
DAG or wire formats, startup scans and their cost, and every build or gate file. None of
the mechanisms the ruling prohibits was introduced.

### Tests

The regression drives the production path: real `GlobalDB::Put`/`Get` over a real RocksDB
store and libp2p host, shut down and reopened on the same path. Two matched controls
(single-segment topic with a restart; multi-segment topic without one) pass before and
after the fix, so the three failing cases isolate reopen + topic shape.

What each case proves, precisely:

- `TestHeadsReloadRestoresNestedTopics` (unit) — the nested head reloads, the flat one is
  unchanged, and the topic is not reconstructed as a prefix.
- `RepeatedReopenCyclesKeepAdvancingPriorityOnNestedTopic` — the **data-loss symptom**. It
  writes the key twice before the first reopen, so the stored priority is 2 and a reopened
  store that lost its heads publishes the next write at priority 1, which loses.
- `OverwriteAfterReopenAdvancesPriorityOnNestedTopic` — the head and its height reload and
  the priority advances. Its value check alone would pass without the fix: with one prior
  write the persisted priority is 1, the headless reopen also writes at 1, and the
  tie-break stores the new value. The head and priority assertions are the signal.

Test scaffolding: no new copy of the single-node fixture; the reopen capability was added
to the one in `crdt_priority_delta_keys_test.cpp`, and the single-reopen scenario is one
shared helper behind two tests.

## Independent review (2026-12-29)

An unanchored reviewer was given the code and the commit range, and told not to read this
directory. Verdict: no blocker; the production change is correct and minimal; it
independently traced each new case to fail at `0e9d2b39f` and pass at `28c9971ef`.

| Finding | Response |
|---|---|
| Raw `GlobalDB*` held across the reopen in the cycle test — valid only because nothing dereferenced it in between | `f3573b182`: the db is resolved on every use |
| The single-reopen case's comment and failure message overstated what it proves | `f3573b182`: corrected in the test and recorded above |
| `ReadValue` is fatal only inside the helper, so a failed read let the caller continue | `f3573b182`: called under `ASSERT_NO_FATAL_FAILURE` |
| A failed `GlobalDB::New` returned silently; a failed reopen surfaced only as a node count | `f3573b182`: `ADD_FAILURE()` with the base path |
| Unreachable guards after a preceding `ASSERT`; stale file and fixture docs | `f3573b182` |
| Two near-identical tests | `f3573b182`: one shared scenario, test names kept |
| Five-line incident narrative at the split; `GetKey` doc silent on `/` in topics | `a25ed9816`: narrative trimmed, rule stated in the `GetKey` contract |
| Error in this record's topic-shape table | corrected above |
| Bug-window stores are not repaired; needs a release note | recorded above; no code change possible in this diff |
| `PrimeCache()`'s result is discarded — the second enabler of the bug class | pre-existing; recorded as a residual, not in this diff's scope |
| Suggested a `TEST_P` over the topic | not taken: it would rename cases already cited in the commit history |

The restructured tests were re-checked against the pre-fix source, swapped in transiently
and restored byte-identically: 3 cases fail, 2 controls pass.

## GSD code review (2026-12-29)

Critical 0, Warning 0, Info 4 — recorded in 261223-k4d-REVIEW.md. It independently traced
each regression case to a named failing assertion without the fix, and confirmed that the
reopen is lifetime-safe: `stopAll()` joins the CRDT workers and drops the only `GlobalDB`
owner before the store is reopened, and no reference survives a reopen. Three Info findings
are addressed by `53d8b3401`; the fourth (the writer normalises leading and trailing
slashes on a topic) is pre-existing and listed under Residuals.

How it was dispatched: the repository's `/gsd-code-review` command takes a GSD phase of the
current project, which this quick task in another repository does not have. The reviewer
agent that command spawns was dispatched directly, with the file scope given explicitly.
That is a substitute for the command, not the command; the owner decides whether it
satisfies the pre-PR gate.

One note from that review, confirmed against the source: the priority comparison lives in
the batch overload of `CrdtSet::SetValue` (`impl/crdt_set.cpp:596`). This tree has no
`StageAddElement`; the first two commit messages use that name for it.

## Verification performed

At `53d8b3401` (macOS Debug, local): build of the changed tree with 0 errors and 0
warnings; `crdt_test` 65/65; `globaldb_integration_test` 32/32; the five reopen cases
fully green on 12/12 repeat runs.

At `28c9971ef` (same production behaviour): the complete OSX test set as CI invokes it —
147/148. The failure is `price_manager_test`, whose binary does not link the changed
library and which passed 20/20 in isolation and 3/3 as a suite.

Cross-repository, against libraries built from `28c9971ef`: A/B at the consumer's failing
revision, and the consumer's full suite (15/15) — see 261223-k4d-SUMMARY.md.

`clang-format` on the added lines of all four files: clean.

## Verification not performed

- `clang-tidy`: no binary on this machine.
- SuperGenius CI (OSX / Linux / Windows, Debug and Release): not triggered — no PR exists.
- Linux and Windows locally: not available.
- The complete tree at `53d8b3401`: not re-run. The later commits change no object code,
  and the two CRDT suites were re-run in full.
- The raw logs of the 2026-12-23 runs were purged from `/tmp` by the system; the figures
  above are as observed at the time.

## Provenance

Checked 2026-12-23 with the GeniusDevAgent tooling (local checkout @ `edd3c87`):

- `gda.py rules check <repo>` → `AGENTS.md not found` — this repository has no shared
  rules block to verify.
- `gda.py gsd check <repo>` → `gsd: configuration differs; run gsd configure`.

Nothing was reconfigured: that is a policy change requiring the project owner. Until a
trusted source confirms the approved revision, the formal gate cannot be marked complete.

## Owner-approved authority

Ruling D-CRDT-01 (option 1), recorded verbatim in GCS at
`.planning/workstreams/app/phases/04.1-room-session-service/04.1-D-CRDT-01-OWNER-RULING.md`:
authorises this investigation and "the smallest demonstrated root-cause correction in
SuperGenius, on a dedicated branch with separate planning, commits, regression tests and
review". It requires a further ruling if consensus, conflict-resolution policy, the
persistent schema or wire compatibility would change; none does.
