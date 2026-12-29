---
phase: quick-261223-k4d
plan: 261223-k4d
subsystem: crdt
tags: [crdt, heads, globaldb, priority, reopen, persistence]

# Dependency graph
requires: []
provides:
  - "CrdtHeads reloads the persisted heads of topics whose names span several key segments"
  - "A write issued after reopening a store gets the next priority on every topic, so it is never dropped in favour of a value persisted before the shutdown"
affects:
  - "GlobalDB consumers that replicate on '/'-delimited topics (for example GCS: gcs/membership/replication)"

# Tech tracking
tech-stack:
  added: []
  patterns:
    - "A persisted key is read back by the rule it was written with: the CID is the final segment, the topic everything before it"

key-files:
  created:
    - .planning/quick/261223-k4d-crdt-heads-reopen-multi-segment-topics/261223-k4d-PLAN.md
    - .planning/quick/261223-k4d-crdt-heads-reopen-multi-segment-topics/261223-k4d-SUMMARY.md
    - .planning/quick/261223-k4d-crdt-heads-reopen-multi-segment-topics/261223-k4d-ARCHITECTURE-REVIEW.md
    - .planning/quick/261223-k4d-crdt-heads-reopen-multi-segment-topics/261223-k4d-REVIEW.md
  modified:
    - src/crdt/impl/crdt_heads.cpp
    - src/crdt/crdt_heads.hpp
    - test/src/crdt/crdt_heads_test.cpp
    - test/src/crdt/crdt_priority_delta_keys_test.cpp

key-decisions:
  - "Split the persisted head key at the LAST separator: no persisted-layout, priority, conflict-resolution, tombstone, deduplication or wire change; single-segment topics reload identically"
  - "Regression lives with the existing real-store priority tests plus one CrdtHeads unit case, rather than a third copy of the single-node fixture; the single-reopen scenario is one shared helper behind two tests"
  - "Empty-named, leading-slash and trailing-slash topics keep their existing reload behaviour (unchanged by this fix; see Residuals)"

patterns-established: []

requirements-completed: [quick-261223-k4d-crdt-heads-reopen]

# Metrics
duration: not measured (recorded by hand across two sessions)
completed: 2026-12-29
---

# Quick Task 261223-k4d: heads of multi-segment topics survive a store reopen

**A write issued after reopening a persisted GlobalDB store is no longer dropped on topics
whose names contain '/'** — `CrdtHeads::PrimeCache` now reads the persisted head key at its
last separator, so every head reloads and the next write gets the next height instead of 1.

Owner authority: ruling D-CRDT-01 (option 1), recorded verbatim in GCS at
`.planning/workstreams/app/phases/04.1-room-session-service/04.1-D-CRDT-01-OWNER-RULING.md`.
Provenance, the ruled trace and the isolation matrix are in 261223-k4d-PLAN.md.

## Defect

`CrdtHeads` persists a head at `<namespace>/<topic>/<cid>`. `PrimeCache()` split that key at
the FIRST `/`, which is right only for a single-segment topic. For `gcs/membership/replication`
it read topic `gcs` and CID `membership/replication/<cid>`, failed `CID::fromString`, and
skipped the head (warn-logged; the constructor discards the result). With no heads,
`CreateDAGNode` — which sets a delta's priority to max head height + 1 — gave the next write
priority 1. Against a value persisted at priority >= 2 that write lost the priority
comparison in `CrdtSet::SetValue` (the batch overload, `impl/crdt_set.cpp:596`) and never
landed, while `Put` still returned success: COMPLETED means the job was processed, not that
the element won.

(Naming: the first two commit messages call that function `StageAddElement`, upstream's
name. In this tree it is the batch overload of `CrdtSet::SetValue`. The commits are left as
cited.)

Found by the GCS real-adapter leave regression (GCS 04.1-05, CR-02).

## Change

| Commit | Content |
|---|---|
| `0e9d2b39f` | Regression (RED on `0df2655b0`): one CrdtHeads unit case, three real-store cases, plus the reopen capability on the existing single-node fixture |
| `28c9971ef` | Correction: `find( '/' )` -> `rfind( '/' )` in `CrdtHeads::PrimeCache` |
| `f3573b182` | Review response, tests only: one shared single-reopen scenario, no `GlobalDB*` held across a reopen, an accurate account of what each case proves, failures that stop the caller |
| `a25ed9816` | Review response, comments only: the key rule stated once, in the `GetKey` contract |
| `53d8b3401` | GSD code review response, tests only: start-failure text, an accurate comment on the sibling-topic writes, prefix guards marked as documentation |

Production diff: one token and its comments. Production behaviour is unchanged after
`28c9971ef`.

## Review

Two independent reviews, neither anchored on the implementer's notes.

**Unanchored review (2026-12-29).** No blocker; it independently traced each new case to
fail before the fix and pass after. Its findings, all in the tests and comments, are
addressed by `f3573b182` and `a25ed9816`; the full table is in
261223-k4d-ARCHITECTURE-REVIEW.md. It also caught an error in this task's own
architecture-review record (the trailing-slash row of the topic-shape table), since
corrected.

**GSD code review (2026-12-29) — Critical 0, Warning 0, Info 4.** Recorded in
261223-k4d-REVIEW.md; three Info findings are addressed by `53d8b3401`, the fourth is
pre-existing and listed under Residuals. How it was dispatched: the repository's
`/gsd-code-review` command is bound to a GSD phase in the current project and cannot be
pointed at this quick task, so the reviewer agent that command spawns was dispatched
directly with the file scope given explicitly.

## Verification

| Check | Result |
|---|---|
| Regression before the fix (`0df2655b0`) | 3 FAIL / 2 controls PASS / 6 pre-existing PASS |
| Regression after the fix | 11 / 11 |
| Final tests against the pre-fix source (swapped in transiently, restored byte-identically), at `f3573b182` | 3 FAIL / 2 controls PASS — the restructured tests still pin the fix |
| `crdt_test` (12 suites), at `53d8b3401` | 65 / 65 |
| `globaldb_integration_test` (6 suites), at `53d8b3401` | 32 / 32 |
| New cases, repeat runs, at `53d8b3401` | 12 / 12 fully green |
| Complete OSX test set, as CI invokes it (`ctest -j 36 -C Debug -LE requires_foundry`), built out-of-tree at `28c9971ef` | **147 / 148**, 1234.93 s; not re-run at `53d8b3401` (no production change since) |
| `clang-format` on changed lines | clean (whole-file runs rejected: clang-format 23.1.5 also reformats untouched lines) |
| `clang-tidy` | **NOT RUN — no clang-tidy binary on this machine** |

The one failure is `price_manager_test` /
`LocalPriceManagerTest.ConcurrentGetQuotesAcrossThreadsAllResolve`, an 8-thread smoke test
against a synthetic price source. It does not link the changed library (zero references to
`libcrdt_heads`, `libcrdt_datastore` or `libcrdt_globaldb`; no `PrimeCache` symbol in the
binary), and it passed 20/20 in isolation and 3/3 as a whole suite once the machine was not
running 36 tests at once: a load-sensitive flake that predates this change. It is reported,
not fixed, here.

## Cross-repository validation (GCS)

- A/B at the exact revision the failing lane ran (`f29102810`): `crdt_heads.cpp` recompiled
  with the main tree's own command, unmodified vs corrected, each relinked into throwaway
  GCS binaries — control FAILS the leave case, corrected PASSES all three CR-02 cases.
- Libraries built and installed from `28c9971ef` (version metadata `.28c9971ef`, Debug,
  macOS universal) and consumed by a separate GCS build through `-DSUPERGENIUS_BUILD_DIR`:
  GCS C++ ctest **14 / 14** and the Dart native-port leg **1 / 1** (executed, not skipped).

These are local Debug results. Release-lane evidence for OSX / Linux / Windows comes from
the approved dependency flow once this change is on `develop`.

## Residuals (observed, not changed)

- **Release note.** This fix does not repair stores written while heads were being lost:
  writes dropped in that window stay dropped, the nodes written in it have no parent link
  (the DAG stays forked until a later write merges the branches), and peers pulling from an
  upgraded node see both branches until then.
- The heads cache is primed in the `CrdtHeads` constructor and `PrimeCache()`'s result is
  discarded; a failed datastore query at open leaves the store headless with the same
  priority-reset symptom and no error. Second enabler of the bug class; out of this diff.
- The persisted head key cannot represent every topic string, before or after this fix: a
  leading `/` is merged into the separator and a trailing `/` is stripped, so the writer
  normalises `gcs/foo/` to `gcs/foo` on disk while the live session caches it as written —
  `gcs/foo/` collides with `gcs/foo`, and after this fix such a nested topic reloads under
  the normalised spelling. An empty topic name never reloads. No caller in this repository
  writes these shapes. The full table is in 261223-k4d-ARCHITECTURE-REVIEW.md.
- A store written by older code holds every head a headless reopen left behind; they all
  reload now, and the next write links them all as parents, as for any concurrent heads.
- `price_manager_test.ConcurrentGetQuotesAcrossThreadsAllResolve` is load-sensitive: it
  failed once under a 36-way parallel `ctest` and passes in isolation. Unrelated to this
  change (its binary does not link the CRDT libraries).
- Local build environment: `build/OSX/CMakeLists.txt` hard-codes
  `${THIRDPARTY_BUILD_DIR}/moltenvk/lib/libMoltenVK.a`, absent from the local thirdparty
  Debug tree; the full-tree run used a `/tmp` overlay that adds the missing link.
