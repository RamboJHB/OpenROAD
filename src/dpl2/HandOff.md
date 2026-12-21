# fillerRepair handoff

Use this guide to port the engine and verify the resulting placement
transactions. The [specification](../../docs/filler_vt_overlay_repair_spec.md)
defines the checker and search contracts. The implementation and test results
below refer to [21bf800f](https://github.com/RamboJHB/OpenROAD/commit/21bf800fbf1f5933fa3109fa4367f64dbee7add6).

## Choosing an entry point

| Operation | Entry point | Successful result |
| --- | --- | --- |
| Resize at the current origin | `isLegal(inst, master, changes)` | Filler records followed by one same-ID std Replace |
| Resize with optional relocation | `isLegal(inst, master, va, diameter, changes)` | Same transaction, with the accepted coordinates |
| Return location and orientation | `findLeg(instId, va, diameter, master, changes, rtOrient)` | Same transaction plus core-relative DBU coordinates and destination orientation |
| Pin-anchored insertion | `findLeg(pin, va, diameter, master, changes)` | Filler records followed by one named std Add |
| Standalone removal | Repair-capable checker with `cell == nullptr` and one std Delete | Filler records only. The caller includes the original std Delete once. |

`findLeg` returns `(-1, -1)` on failure. The Node-pointer overload delegates
to the LeafCellID path. The public DePlace API has no separate
`isLegalRemoval()`. For removal use the checker as described above or the
[test command](#test-command). Probes preserve any existing output prefix.
The prefix is outside the placement overlay. Independently probed changes
have no joint DRC validation.

### Resize and move

`isLegal` first tries a same-footprint replacement at the original
position. For a new footprint or a failed fast path it delegates to the
LeafCellID overload. Both paths use `findLegAtOrigin`. A temporary replacement
carries the original Node ID and LeafCellID. An insertion has no Node ID.
Keep the destination's `ccRecords` and `rtOrient` reference outputs.
The `[FRPORT]` comments in [DePlace.cpp](src/DePlace.cpp) and
[Place.cpp](src/Place.cpp) mark the relevant integration points.

Each candidate describes the **final layout**. `checkPixels` builds real
Deletes for the old std and intersecting editable fillers. FR fills exactly
the union of their sites minus the final target. A full standalone refill
of the old footprint is never a prerequisite for resize. This covers
partial and disjoint moves, size changes and one/two-row transitions.
The selected footprints must cover every target site. Reject unrelated
filler Deletes, unowned sites and final padding conflicts.

The origin and returned coordinates are core-relative DBU. Search rectangles
and optional voltage areas use absolute DBU. `diameter` is a nonnegative DBU
extension. Zero requires the original aligned position for a replacement.
Relocation tries up to 256 candidates per rectangle. Search uses a local Node
copy, validates the destination site stack and master symmetry, and publishes
changes and orientation only on success. The PinID path reads an external
UDM pin anchor. Missing physical terms fail the probe.

## Ownership and call sequence

1. Import the full master catalog, including masters without placed instances.
   Finalize filler settings and complete Network creation and Grid painting.
2. Call `initPlacementDRC()`. It refreshes Master and Node classification via
   `Network::updateFillerClassification` before constructing the checker.
   The default DePlace constructor does this after Grid initialization.
   Owners of the explicit `DePlace(PhysDesMgr*)` path must arrange the same setup.
3. Register the destination checkers. The local tree registers
   ImplantLayerChecker. It borrows Grid and Network and lazily creates one
   engine via `std::call_once`. The checker must outlive the engine.

```cpp
explicit FillerRepairEngine(const ipl::ImplantLayerChecker& checker);
bool isReady() const;
RepairOutcome repair(const ipl::CheckRequest& request) const;
```

For each request, the caller supplies the target identity and master through
`CheckRequest::cell` and its final placement through `x`, `y` and `orientation`.
Keep the old instances in Grid and Network until commit.

| Stage | Record ownership |
| --- | --- |
| Input overlay | Only real Deletes, with at most one old std. Staged Adds and Replaces are invalid. |
| Implant candidate validation | `checkPlaceWithOverlays` receives the original request plus candidate filler Adds and Replaces. The Delete list stays on the request. |
| FR result | Real filler Deletes exactly once, new fillers with their final masters, and effective surrounding filler Replaces. The caller owns the std operation. |
| Other registered checkers | For a non-null target, validate copies of the final filler result and the input Deletes. Rejection or editing either vector fails the probe. |
| DePlace transaction | Publish the full filler result and the std operation once. Pass the accepted batch to `commit` without adding any more Deletes. |

The ordinary `checkDRC` overload only checks. The two-vector overload runs
ImplantLayerChecker first regardless of registration order. Standalone removal
uses only this checker. A direct-legal target bypasses FR only when coverage
is exact and no real filler Delete needs to be published. Exact cover may
need surrounding swaps. Any released sites require a complete checked tiling.

### Commit and live placement

- Serialize commits and external edits against placement readers. Multiple
  read-only probes can share the engine. Each repair reads current Network
  Nodes and Grid occupancy through request-local caches. PlacementDRC shares
  one process-lifetime TBB arena.
- For a std Add, the caller first creates the UDM instance with the returned
  name and master. Commit resolves the real ID. Missing, ambiguous, fixed,
  wrong-master and already imported instances reject the batch.
- Std Add, Replace and Delete update Network and Grid only. Replace preserves
  the Node and DB ID. The caller maintains std UDM state and net connectivity.
  Runtime overlap checks use the live Node orientation and translate library
  shapes by the core-relative Node origin once.
- Filler Add, Replace and Delete synchronize UDM, Network and Grid. Replace
  preserves the std/filler classification. Commit checks final occupancy,
  padding, identity and feasibility before mutation. Callers own DRC checks.
- The next probe sees the committed placement through the same engine. Rebuild
  the checker and engine only when setup inputs such as masters, rules, site
  geometry or filler settings change. A new engine starts a new name sequence.

## Filler configuration and naming

`fillerSetting::addFillerCell` rejects unknown cells, skips
`LibCell::getDontUse()` entries and deduplicates physical library IDs in
input order. If no configured IDs resolve, the engine consults the Network
filler flags. Follow order defaults to enabled and ranks legal new-filler
choices. With it disabled, FR prefers the target VT when available.
`1:2` forbids horizontal contact between a one-site and a two-site filler
in either order on any shared row. The check covers new Adds against surviving
fillers and other Adds. It leaves existing pairs alone.

### Engine-local filler serial

A typical Add is `ECOFILLER_FILLER_REPAIR_6_814_W342_H1_2_C12524_F17`.
The [name format](../../docs/filler_vt_overlay_repair_spec.md#filler-names-and-serial-lifetime)
retains the configured prefix, geometry, zero-based tile index and anchor
Node ID. The final `_F17` identifies this Add within the live engine.

- The counter lives in `FillerRepairEngine::Impl`. No new public API, checker
  record, Network field or commit hook is needed. The two engine copies must
  stay synchronized.
- All threads share a 64-bit atomic counter. Each new candidate Add reserves a
  serial before checker evaluation. Alternate masters of the same Add reuse
  its name. Discarded probes create gaps. Commit, move and deletion never
  release a serial. Compare placement and master choices across probes
  separately from the generated name.
- The range is `1` through `18,446,744,073,709,551,615` (`2^64 - 1`).
  The next allocation fails with no solution. Enable `FR_VERBOSE=1` before
  engine construction to see `FillerSerialExhausted`. Swaps need no serial.
- **Uniqueness is per engine.** The counter is in memory. Reloading a design
  or replacing the engine restarts it. Pre-existing and externally created
  names can still collide. FR performs no UDM traversal for filler naming.
  The separate std Add paths can inspect live names. Pin insertion uses
  `DPL_STD_<row>_<column>_M<LibCellID-index>` with a collision suffix.

During migration, confirm that the destination rejects an occupied name in
the intended hierarchy before creating a cell. DePlace checks duplicate
names within a batch and calls `UnlChange_addCell::feasible()` for filler
Adds. Fake UDM checks live names there. Native UDM behavior is unverified.
A `createLeafCell` name-conflict assertion should prompt a check of the
existing owner/name and whether the engine was reconstructed.

## Files to migrate

Copy [`src/dpl2/src/fillerRepair2/`](src/fillerRepair2/) to the destination's
`src/dpl2/src/fillerRepair/`. It contains the engine, planner, retiler,
internal headers, CMake and two GoogleTest sources. The local harness checks
the shared implementation files against the exercised fillerRepair sources
and compiles the copy under its destination directory name.

| Destination touch point under `src/dpl2/` | Required integration |
| --- | --- |
| `src/drc/ImplantLayerChecker.h/.cpp` | CheckRequest, overlay validation/Add support, lazy engine dispatch and batch oracle |
| `src/drc/DRCChecker.h`, `src/PlacementDRC.h/.cpp` | Two-vector interface and publication only after every checker passes |
| `include/dpl2/DePlace.h`, `src/DePlace.cpp`, `src/Place.cpp` | Temporary-node probes, complete transaction assembly and commit |
| `src/dbToOpendp.cpp` | Full master import and checker initialization after Grid setup |
| `src/infrastructure/network.h/.cpp`, `src/infrastructure/Objects.h` | Stable IDs/maps, filler classification and CellChangeRecord wire |
| `src/infrastructure/Grid.h/.cpp` | Full site-stack orientation checks and Node-based runtime overlap geometry |
| `src/infrastructure/fillerSetting.h/.cpp` | Master filtering via `getDontUse()`, order, prefix and site-width pairs |
| `dpl2ui/testFillerRepairCmd.cc/.hh` | Optional direct checker/commit test command |
| `src/drc/ImplantLayerCheckerHelper.h/.cpp` | Required by the helper-based integration GoogleTest and dump replay |

Preserve existing destination checkers and registration. Exclude
`src/dpl2/local/`, `src/dpl2/test/local/`, fake UDM headers and build
directories. When updating an otherwise current port for the serial change,
the runtime delta is confined to `FillerRepairEngine.cpp`. Also copy the
updated `test/FillerRepairIntegrationTest.cpp` to run the concurrency test.

Connect the payload to the parent CMake target after defining `dpl2Lib`.

```cmake
add_subdirectory(src/dpl2/src/fillerRepair)
target_link_libraries(dpl2Lib PRIVATE dpl2::fillerRepair)
```

The payload compiles `RepairPlanner.cpp`, `FillerRetiler.cpp` and
`FillerRepairEngine.cpp` at C++20. If needed, define the parent-owned
`dpl2_filler_repair_deps` interface target first for UDM, infra, checker and
TBB include/link dependencies. With `UV_BUILD_TESTS`, the payload contributes
both test files as an object library to the destination's UNIT_TESTS
collection. The parent provides GoogleTest and its executable.

## Verification

The Linux run on 2026-12-18 used GCC 13.3, Debug and fake UDM at
`21bf800f`. These counts describe that run. The focused repetitions and
standalone integration runs reuse cases from the full suite.

| Check | Result |
| --- | --- |
| Full CTest | 516 passed, 0 failed, 0 skipped, 0 disabled |
| Migration integration executable | 84 passed with logging unset and 84 with `FR_VERBOSE=1` |
| Same-gap concurrent removal | 50 passes. Each run checked 8 threads × 32 probes × 2 Adds, all 512 serials distinct. |
| Shuffled commit and probe regressions | 4 tests × 30 passes. The ECO case ran 64 shrink, move and grow cycles per pass, with 192 commits. |

The [concurrency test](src/fillerRepair2/test/FillerRepairIntegrationTest.cpp)
issues uncommitted repairs against one shared engine. The
[resize and commit test](test/local/resize_move_test.cpp) moves the new
filler from column 10 to 12, grows the std cell over column 10 and shrinks
it again. The preceding filler is still live at 12. Each refill at 10 must
get a fresh name. The test checks Grid, Network and fake UDM after each
commit. [Command tests](test/local/commit_test.cpp) exercise failure cleanup
when a separate engine predicts a name already held by a UDM-only instance.

### Reproduce the run

Use the repository root with CMake 3.20 or newer, Ninja, a C++20 compiler,
GoogleTest, Boost, TBB and zlib. Build the default targets so the commit
executable and migration checks are included.

```bash
cmake -S src/dpl2/test -B build-fr-atomic -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DDPL2_TEST_USE_FAKE_UDM=ON
cmake --build build-fr-atomic --parallel 2
ctest --test-dir build-fr-atomic --output-on-failure -j2
```

Run the integration executable directly to select the log mode. The CTest
registration enables tracing for these tests.

```bash
unset FR_VERBOSE
build-fr-atomic/dpl2_filler_repair2_integration_test
FR_VERBOSE=1 build-fr-atomic/dpl2_filler_repair2_integration_test
build-fr-atomic/dpl2_filler_repair2_integration_test \
  --gtest_filter='FillerRepairConcurrencyTest.*' --gtest_repeat=50

filter='DePlaceResizeMove.ConcurrentProbesKeepFinalTransactionsRequestLocal'
filter+=':DePlaceResizeMove.RepeatedResizeCommitsKeepMovedFillerNamesUnique'
filter+=':FillerRetileCommit.GeneratedNameUsesTargetIdAndIgnoresUnrelatedNames'
filter+=':DePlaceResizeMove.FindLegByIdResizesAtOriginAndPreservesCallerPrefix'
build-fr-atomic/dpl2_commit_test --gtest_filter="$filter" \
  --gtest_shuffle --gtest_random_seed=1234 --gtest_repeat=30
```

Internal tests exercise the planner and retiler without the database.
Integration cases cover 50%, 75% and 90% occupancy, exact and non-exact
coverage, one/two-row refill, order and avoid patterns, and bounded failure.
Runtime cases exercise partial and disjoint moves, height changes, padding,
shifted cores, stale std UDM geometry, empty pin anchors and caller-prefix
isolation. They include a legal resize where a standalone refill would fail.
An optional ASan build uses `-DDPL2_ENABLE_ASAN=ON` in a separate build
directory. The counts above cover the Debug build only.

## Test command

**`test_filler_repair` changes placement on success.** Use a disposable
design. The examples assume a movable std cell `U1` and a valid replacement
master `M2H`. Run each example on its own copy.

```tcl
test_filler_repair -inst U1
test_filler_repair -inst U1 -master M2H -diameter 100
```

Omitting the master or passing `-master {}` requests full removal and refill.
A different-size master or explicit nonnegative `-diameter` selects resize.
`probeResize` checks final candidates through `legalCellInRect` with all
registered checkers. Diameter defaults to zero DBU. Non-search replacements,
removal and explicit filler overlays call ImplantLayerChecker directly.

Read `INPUT OVERLAY (SIMULATION ONLY)`, `FINAL FILLER CHANGES`,
`FINAL COMMIT TRANSACTION` and `COMMIT RESULT` in order. The command puts its
std action first and appends the complete filler result once. Its std Add
name uses `FR_TARGET_<DB-index>` plus any needed suffix. It creates that
instance in UDM before commit and removes it on rejection. An allocated
ID or tombstone may remain. Only the final commit result confirms mutation.

Detailed FR logging defaults to off. Unset, empty and `0` disable it.
`FR_VERBOSE=1` enables candidate diagnostics and old/new details including
IDs, names, masters, site widths and orientations. A new Add has no assigned
DB ID until commit. Checker and command messages are independent of FR traces.

## Remaining destination work and limits

- Verify native UDM Add, place and error handling, owner-scoped names,
  `CellChangeRecord` fields and IDs. Fake UDM lacks a logical net model.
  Stable Node, Pin and Edge references alone cannot establish size-cell
  port mapping and buffer connectivity.
- Exercise mixed commits and subsequent probes with the full destination
  checker set. Other checkers must validate both vectors without editing
  them. Standalone removal runs only ImplantLayerChecker.
- Provide a read/write barrier and coordinate caller-owned std UDM edits.
  Preflight rejects invalid batches before placement mutation. Unexpected
  exceptions after mutation have no rollback journal. Manage retained std
  instances in UDM, since std naming sees only Network and pending Adds.
- The local OpenROAD bridge updates a fake UDM projection. Persisting
  those changes to the source ODB block or `write_def` needs separate work.
- The site-stack adapter accepts ordered TechSite/orientation pairs.
  Map different native representations in `normalizeSitePattern` in Grid.cpp.
  Unknown patterns fail closed. The local OpenDB projection retains
  individual sites but loses explicit LEF patterns.
- A target cannot use whitespace. Final padding checks can reject a body-only
  tiling without exploring all padding-aware alternatives. The engine retains
  up to 16 tilings and explores up to 100,000 geometric states. Checker limits
  default to 512 candidates per planner window and 2048 per repair. Failure
  within those limits does not prove infeasibility.
- Profile large-design latency and shared TBB concurrency on destination
  workloads. Relocation can trigger a fresh repair for each candidate.
  The current shared arena uses 32 workers.
