---
phase: 261223-k4d-crdt-heads-reopen-multi-segment-topics
reviewed: 2026-12-29T20:09:19Z
depth: standard
files_reviewed: 4
files_reviewed_list:
  - src/crdt/impl/crdt_heads.cpp
  - src/crdt/crdt_heads.hpp
  - test/src/crdt/crdt_heads_test.cpp
  - test/src/crdt/crdt_priority_delta_keys_test.cpp
findings:
  critical: 0
  warning: 0
  info: 4
  total: 4
status: issues_found
---

# Code Review: D-CRDT-01 — CrdtHeads reload of multi-segment topics

**Reviewed:** 2026-12-29T20:09:19Z
**Depth:** standard (per-file, language-specific, with call-chain tracing into the writer and merge paths)
**Files Reviewed:** 4
**Status:** issues_found (Info only — no Critical, no Warning)

## Scope

| File | Change |
|---|---|
| `src/crdt/impl/crdt_heads.cpp` | `PrimeCache()` persisted-head-key parse: `rel.find('/')` → `rel.rfind('/')`, plus the two comments around the parse |
| `src/crdt/crdt_heads.hpp` | Doxygen above `GetKey`: three lines stating the topic may contain `/` |
| `test/src/crdt/crdt_heads_test.cpp` | New case `CrdtHeadsTest.TestHeadsReloadRestoresNestedTopics` |
| `test/src/crdt/crdt_priority_delta_keys_test.cpp` | `SingleNodeCollection::addNode(freshPath)` + `ADD_FAILURE` on `GlobalDB::New` error, `stopAll()`, dtor → `stopAll()`; `MakeStartedNode(topic)`, `AttachTopic`, `ReopenStartedNode`, `PutValue`, `ReadValue`, `HeadHeight`, `AssertOverwriteAfterReopen`; constants `kNestedTopic`, `kFirstWritePriority`, `kPriorityStepPerWrite`, `kRestartCycles`, `kSiblingTopicWritesPerCycle`; four new cases |

Context read to judge the change: `src/crdt/hierarchical_key.hpp`, `src/crdt/impl/hierarchical_key.cpp`, `src/crdt/impl/crdt_datastore.cpp` (`CreateDAGNode`, `ProcessJobIteration`, `UpdateCRDTHeads`, `PutKey`, `AddDAGNode`, `WaitForJob`, `New`, constructor, `CancelAndCloseNow`, `WaitForWorkersToExit`), `src/crdt/impl/crdt_set.cpp` (`CreateDeltaToAdd`, `GetPriority`, `SetPriority`, both `SetValue` overloads, `Merge`), `src/crdt/globaldb/globaldb.cpp` (`New`, `Init`, `ShutdownNow`, `Start`, `Put`, `Get`, `AddBroadcastTopic`, `AddListenTopic`, `GetKeyPriority`, `GetCRDTHeadHeight`), `test/testutil/globaldb_node_shutdown.hpp`, `test/src/crdt/globaldb_erase_test.cpp` (pattern source), `AgentDocs/AGENT_MISTAKES.md`, `CLAUDE.md`.

Note: the task listed `CrdtSet::StageAddElement` as context; no such function exists in this tree. The priority comparison it describes lives in the `SetValue(batch, ...)` overload at `crdt_set.cpp:596-667`, which is what I traced.

Note: `primitives/cid/cid.hpp` is not present in this worktree (uninitialized submodule), so the "a CID string never contains `/`" invariant could not be confirmed from source. It is consistent with the multibase encodings ipfs-lite uses (base58btc for CIDv0, base32 lower for CIDv1; neither alphabet has `/`), and the new unit test implicitly pins it for CIDv1 — a `/` inside the CID string would split inside the CID and fail the reload.

## Assessment

### Production change — correct and minimal (verified by reading)

**Writer shapes.** `GetKey` (`crdt_heads.cpp:52-64`) produces `/<ns>/h/<topic>/<cid>` via `namespaceKey_.ChildString(topic).ChildString(cidStr)`. Tracing every topic shape through `HierarchicalKey` (`hierarchical_key.cpp:7-33`):

| Topic shape | Persisted `rel` | old `find` | new `rfind` | Change |
|---|---|---|---|---|
| single segment `foo` | `foo/<cid>` | topic `foo`, cid `<cid>` — loaded | identical | none |
| multi segment `gcs/membership/replication` | `gcs/membership/replication/<cid>` | topic `gcs`, cid `membership/replication/<cid>` → `CID::fromString` fails → **dropped** | topic `gcs/membership/replication`, cid `<cid>` → loaded | **intended fix** |
| multi segment whose tail looks like a CID `gcs/Qm…` | `gcs/Qm…/<cid>` | dropped (cid invalid) | loaded correctly | intended fix |
| double slash inside `gcs//foo` | `gcs//foo/<cid>` | dropped | topic `gcs//foo` — round-trips | intended fix |
| empty topic | (never written: `GetLinksToFetch` records no destination, `UpdateCRDTHeads` logs "untracked head") | n/a | n/a | none |
| zero separators in `rel` | `<cid>` | `npos` → warn + skip | `npos` → warn + skip | none |

The only behavioural delta is "nested-topic heads are loaded instead of silently dropped". Nothing else changes. The two new comments (`crdt_heads.cpp:306-308`, `320-322`) are accurate: the dropped-head consequence "next write is assigned priority 1 and loses to the value already persisted" is exactly what `SetValue` does — `CreateDAGNode` (`crdt_datastore.cpp:2159-2162`) derives height from `heads_->GetList(topics)`, an empty cache yields height 1, and `SetValue(batch,…)` returns `false` at `crdt_set.cpp:625-628` when `aPriority < GetPriority(key)`, so the value is never stored. The header Doxygen addition (`crdt_heads.hpp:61-63`) preserves every existing `@param`/`@return` (M009) and matches the `.cpp` comment.

One pre-existing gap in the same writer is recorded as IN-04 below; it is not introduced or fixed by this diff.

### Tests — discrimination, lifetime, flakiness (verified by reading)

**`CrdtHeadsTest.TestHeadsReloadRestoresNestedTopics`** (`crdt_heads_test.cpp:155-208`) — fails without the fix, passes with it:
- Without fix, the `nested/restart/topic/<cid2>` key is dropped entirely (invalid CID → `continue` before any `cache_` insert), so `IsHead(cid2, nestedTopic)` (line 200) is `false`, `GetHeadHeight` (201) is `0`, and `GetLength()` (207) is `1`. All three fail.
- `IsHead(cid1, flatTopic)` (197) passes under both implementations — correct as a control.
- Deterministic: single-threaded RocksDB, no network, no sleeps. The first store handle is fully released at the end of the `183-190` scope (all three `shared_ptr` copies die) before `rocksdb::create` reopens at 193. Matches the existing two cases' `removeAllWithRetry` + `rocksdb::create` pattern; the on-disk leftover directory is covered by `.gitignore:150` (`supergenius_*/`).

**`OverwriteAfterReopenAdvancesPriorityOnNestedTopic`** (via `AssertOverwriteAfterReopen`, `crdt_priority_delta_keys_test.cpp:270-301`) — fails without the fix at line 287 first (`HeadHeight(reopened, first_cid, kNestedTopic)` returns `0`, expected `1`), and again at 298 (second write lands at priority 1 by the equal-priority value tie-break at `crdt_set.cpp:632-643`, so `priority_after == 1`, expected `2`) and 300. With the fix: head restored at 1, second write at 2, head height 2. The doc comment at 265-269 correctly explains why the value check alone is non-discriminating.

**`OverwriteAfterReopenAdvancesPriorityOnSingleSegmentTopic`** — control; passes with and without the fix (single-segment key parses identically). Justified: it proves the reopen harness itself is sound so a nested-topic failure is attributable to the topic shape.

**`SameSessionOverwriteAdvancesPriorityOnNestedTopic`** — control; passes with and without the fix. Justified: isolates the reopen as the variable.

**`RepeatedReopenCyclesKeepAdvancingPriorityOnNestedTopic`** (465-524) — fails without the fix at line 514 with the actual data-loss symptom: stored priority is 2 after two first-session writes, the reopened store writes at priority 1, `SetValue` returns `false` (`1 < 2`), and `ReadValue` still returns `"session-one"` ≠ `"cycle-1"`. Lines 518-519 and 520 also fail (priority stays 2; new head recorded at height 1). With the fix each cycle advances 2→3→4→5 and every assertion holds.

**Lifetime across reopen.** `ReopenStartedNode` (223-231) → `stopAll()` → `stopGlobalDBNode(node.db, node.pubsub)` (`globaldb_node_shutdown.hpp:13-31`) → `ShutdownNow()` joins every CRDT worker (`WaitForWorkersToExit` waits on all three futures; the rebroadcast thread's `self` strong ref dies with the lambda), then `db.reset()`. Nothing else owns the `GlobalDB` — `ShutdownNow` never releases `m_dagSyncer`, but that member dies with the `GlobalDB` object, taking the `IpfsRocksDb` → `rocksdb::DB` chain with it, so the RocksDB `LOCK` is released before `addNode(dbName, false)` reopens. `nodes_.clear()` then drops the pubsub. Every reference is re-resolved after each reopen: `db` (275) is not touched after 283; `reopened` (285) is taken fresh; the `Repeated…` lambda (473) re-resolves on every call; `first_cid`/`next_cid` are values, not references. No dangling pointer or reference across the reopen, and no M003-style vector-element capture (`front().db` is dereferenced to the heap `GlobalDB`, not to the vector slot).

**Flakiness.** No `sleep_for` in the tests. `Put` is synchronous (`AddDAGNode` → `WaitForJob` returns only after `UpdateCRDTHeads` and the `COMPLETED` mark at `crdt_datastore.cpp:1600-1619`). Priorities are deterministic on a fresh store (height 1, +1 per write). Port `0` gives each new host an ephemeral port. Every failure mode identified (lock not released, `GlobalDB::New` error) surfaces as a loud `ASSERT_EQ(size, 1)` failure, not a hang. I found no timing assumption in the new tests.

**AGENT_MISTAKES / C++ rules.** All new numeric quantities are named `constexpr` (M012). No reformatting outside the changed regions is visible (M002). Doxygen preserved and extended (M009, M017). The new helpers are documented with `///` including `@param`. `Node` remains move-only; `SingleNodeCollection` is held by `unique_ptr` so the user-declared destructor suppressing implicit moves is harmless. `.message()` on `globaldb_ret.error()` is legal (see IN-02) — M004 does not apply.

## Critical Issues

None.

## Warnings

None.

## Info

### IN-01: Two guard assertions in the reload unit test cannot fail under either implementation

**File:** `test/src/crdt/crdt_heads_test.cpp:204-205`
**Verified:** by reading the code.
**Issue:** `EXPECT_EQ( reopened.IsHead( cid2, "nested" ), false )` and `EXPECT_EQ( reopened.IsHead( cid2, "nested/restart" ), false )` are true with the old `find` parse as well: the old split puts `restart/topic/<cid2>` into the CID part, `CID::fromString` rejects it (`crdt_heads.cpp:339-344`) and `continue`s before any `cache_` insert, so no prefix entry is ever created. The assertions document intent but detect neither the regression nor any variant of it.
**Why it matters:** only that a reader may believe they are load-bearing. Harmless.
**Fix:** keep as documentation, or make them exercise the per-topic path, e.g. `EXPECT_OUTCOME_EQ( reopened.GetLength( nestedTopic ), 1 );` (valid with the fix because `GetLength(topic)` uses `cache_.at(topic)`).

### IN-02: `ADD_FAILURE()` on the `GlobalDB::New` error path omits the error

**File:** `test/src/crdt/crdt_priority_delta_keys_test.cpp:138`
**Verified:** by reading the code.
**Issue:** `ADD_FAILURE() << "GlobalDB::New failed for " << basePath;` reports only the path. `GlobalDB::New` returns `outcome::result<std::shared_ptr<GlobalDB>>` with the default `std::error_code` error type (`globaldb.hpp:59`), so the error text is available and is exactly what is needed when a reopen fails (e.g. RocksDB `LOCK` still held, `IO_ERROR` after the 30×100 ms retry loop in `Init`).
**Fix:**
```cpp
ADD_FAILURE() << "GlobalDB::New failed for " << basePath << ": " << globaldb_ret.error().message();
```

### IN-03: Sibling-topic writes do not exercise what their comment claims

**File:** `test/src/crdt/crdt_priority_delta_keys_test.cpp:318-320` (constant doc), `:490` (loop comment)
**Verified:** by reading the code.
**Issue:** The comments say the `kTopic` writes give the store "nontrivial DAG heights outside the topic under test". `CreateDAGNode` derives the next height from `heads_->GetList(topics)` (`crdt_datastore.cpp:2159-2162`), and `GetList` filters strictly by topic (`crdt_heads.cpp:267-270`), so sibling heights never feed the nested topic's priority. The writes are still useful — they populate `PrimeCache` with a mix of single-segment and nested keys so the `rfind` parse is exercised on both shapes in one store — but the stated rationale overstates what is tested.
**Fix:** reword both comments to the mixed-shape rationale (e.g. "sibling-topic writes seed single-segment heads alongside the nested one so each reopen parses both key shapes").

### IN-04: Topic strings are not round-tripped by the writer (pre-existing, not introduced by this change)

**File:** `src/crdt/impl/crdt_heads.cpp:52-64` (`GetKey`), `src/crdt/impl/hierarchical_key.cpp:7-22` (normalisation), consumer at `crdt_heads.cpp:318-331`
**Verified:** by reading the code. Relevance to current callers: suspected (no caller in the reviewed scope uses such spellings).
**Issue:** `GetKey` builds the persisted key through `HierarchicalKey(std::string)`, which prepends a missing leading `/` and strips one trailing `/`. A topic spelled `"gcs/foo/"` or `"/gcs/foo"` is cached in memory under the caller's spelling but persisted under the normalised one. `PrimeCache` now parses the persisted key correctly, yet restores it under `"gcs/foo"` — a different cache key than the live session used — so `IsHead`/`GetList` miss it after restart, height resets to 1, and the same lost-write symptom recurs for that topic. The `rfind` change neither causes nor fixes this, and the behaviour is identical before and after the diff.
**Fix (separate change, only if such spellings are possible):** derive both the cache key and the persisted key from one normalised topic string (e.g. normalise once where `Add`/`Replace` insert into `cache_`, or make `GetKey` the single source for both), and add a reload case for a trailing-slash topic.

## Summary

The production change is correct for every topic shape the writer can produce, has no unintended behavioural delta, and is documented accurately in both the header and the implementation. All three discriminating tests (the unit reload case and the two nested-topic restart cases) fail without the fix at specific, identifiable assertions and pass with it; the two control cases are justified as controls. The reopen harness releases the RocksDB lock and all worker threads synchronously before reopening, holds no dangling references across the reopen, and contains no timing assumptions. **Critical: 0 · Warning: 0 · Info: 4 · Total: 4**

---

_Reviewed: 2026-12-29T20:09:19Z_
_Reviewer: Claude (gsd-code-reviewer)_
_Depth: standard_

---

## Disposition (implementer, 2026-12-29)

| Finding | Disposition |
|---|---|
| IN-01 | Kept as documentation; the comment now says the two guards hold whether the head reloaded or was dropped. The per-topic `GetLength` alternative was not taken: `cache_.at()` throws for an absent topic, so the RED state would fail by exception rather than by assertion. |
| IN-02 | Fixed — start failures now report the error text. |
| IN-03 | Fixed — the constant doc, the loop comment and the test doc now state the mixed-shape rationale and that heights are per topic. |
| IN-04 | Not changed. Pre-existing, no caller writes these spellings, and outside the authorised correction; recorded under Residuals in the summary as a follow-up candidate. |

IN-01 to IN-03 are in commit `53d8b3401`.

Two notes on the review's context notes:

- `CrdtSet::StageAddElement`: confirmed — the reviewer is right that no such function
  exists in this tree. The name came from upstream and appears in the first two commit
  messages; the planning records now name the batch overload of `CrdtSet::SetValue`.
- `primitives/cid/cid.hpp` is not in a submodule of this repository. It is a thirdparty
  header, `thirdparty/build/<platform>/<config>/ipfs-lite-cpp/include/primitives/cid/cid.hpp`.
  The unanchored review traced the codec itself: CIDv1 encodes base32 lower, CIDv0 base58,
  and neither alphabet contains `/`.
